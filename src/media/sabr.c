/* ViTube — HD over SABR. See sabr.h. */
#include "media/sabr.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <vita_https.h>

#include "log.h"
#include "yt/tvplayer.h"

#define TRACK_VIDEO 0
#define TRACK_AUDIO 1
#define SLOT_COUNT 48
/* What may be held per format. 720p runs about 1.4 MB per 5-second segment
 * (measured 2026-12-29), so the video budget is a minute of it; audio is
 * 160 KB per 10 seconds. */
#define VIDEO_BUDGET (20u * 1024u * 1024u)
#define AUDIO_BUDGET (4u * 1024u * 1024u)
/* Ask for more once less than this is held ahead of a cursor. The server
 * reads ahead about 15 s past the position it is told (its own
 * target_*_readahead_ms) and sends more than that: 21 s from a request at 0
 * (measured), so asking again with 10 s left never finds it with nothing
 * to send. */
#define READAHEAD_MS 10000
/* Below the decoder's own 60-second read watchdog. */
#define READ_TIMEOUT_US (40ULL * 1000000ULL)
#define OPEN_TIMEOUT_US (25ULL * 1000000ULL)
#define POLL_US 20000
#define IDLE_POLL_US 50000
#define PART_MAX (8u * 1024u * 1024u)
/* A reader starved while the server keeps answering without media. */
#define EMPTY_LIMIT 4
#define FAIL_LIMIT 3
#define CONTEXT_MAX 8
#define SIDX_MAX 20000

static char g_last_error[128];

static void set_last_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_error, sizeof g_last_error, fmt, ap);
    va_end(ap);
}

const char *vt_sabr_last_error(void) { return g_last_error; }

int vt_sabr_hd_available(void) { return 0; }

static uint64_t now_us(void) { return sceKernelGetProcessTimeWide(); }

/* --- protobuf, just enough to write requests and read replies ----------- */

typedef struct {
    unsigned char *data;
    size_t len, cap;
    int failed;
} pb_t;

static void pb_reserve(pb_t *b, size_t more) {
    if (b->failed || b->len + more <= b->cap) return;
    size_t cap = b->cap ? b->cap * 2 : 256;
    while (cap < b->len + more) cap *= 2;
    unsigned char *d = realloc(b->data, cap);
    if (!d) { b->failed = 1; return; }
    b->data = d;
    b->cap = cap;
}

static void pb_raw(pb_t *b, const void *data, size_t len) {
    pb_reserve(b, len);
    if (b->failed) return;
    memcpy(b->data + b->len, data, len);
    b->len += len;
}

static void pb_varint(pb_t *b, uint64_t v) {
    unsigned char tmp[10];
    int n = 0;
    do {
        unsigned char c = v & 0x7f;
        v >>= 7;
        tmp[n++] = c | (v ? 0x80 : 0);
    } while (v);
    pb_raw(b, tmp, n);
}

static void pb_uint(pb_t *b, int field, uint64_t v) {
    pb_varint(b, (uint64_t)field << 3);
    pb_varint(b, v);
}

static void pb_bytes(pb_t *b, int field, const void *data, size_t len) {
    pb_varint(b, ((uint64_t)field << 3) | 2);
    pb_varint(b, len);
    pb_raw(b, data, len);
}

static void pb_msg(pb_t *b, int field, const pb_t *m) {
    if (m->failed) b->failed = 1;
    pb_bytes(b, field, m->data, m->len);
}

static void pb_free(pb_t *b) {
    free(b->data);
    memset(b, 0, sizeof *b);
}

/* One field of a message: its number, and either a varint value or a
 * length-delimited payload. Returns 1 for a field, 0 at the end, -1 if the
 * data is malformed. */
typedef struct {
    int field;
    int wire;
    uint64_t value;
    const unsigned char *data;
    size_t len;
} pb_field_t;

static int pb_read_varint(const unsigned char **p, const unsigned char *end,
                          uint64_t *out) {
    uint64_t v = 0;
    int shift = 0;
    while (*p < end && shift < 64) {
        unsigned char c = *(*p)++;
        v |= (uint64_t)(c & 0x7f) << shift;
        if (!(c & 0x80)) { *out = v; return 0; }
        shift += 7;
    }
    return -1;
}

static int pb_next(const unsigned char **p, const unsigned char *end,
                   pb_field_t *f) {
    if (*p >= end) return 0;
    uint64_t key;
    if (pb_read_varint(p, end, &key) < 0) return -1;
    f->field = (int)(key >> 3);
    f->wire = (int)(key & 7);
    f->data = NULL;
    f->len = 0;
    f->value = 0;
    switch (f->wire) {
    case 0:
        return pb_read_varint(p, end, &f->value) < 0 ? -1 : 1;
    case 1:
        if (end - *p < 8) return -1;
        *p += 8;
        return 1;
    case 2: {
        uint64_t len;
        if (pb_read_varint(p, end, &len) < 0 || len > (uint64_t)(end - *p))
            return -1;
        f->data = *p;
        f->len = (size_t)len;
        *p += len;
        return 1;
    }
    case 5:
        if (end - *p < 4) return -1;
        f->value = (uint64_t)(*p)[0] | ((uint64_t)(*p)[1] << 8) |
                   ((uint64_t)(*p)[2] << 16) | ((uint64_t)(*p)[3] << 24);
        *p += 4;
        return 1;
    default:
        return -1;
    }
}

/* --- session state -------------------------------------------------------- */

typedef struct {
    int num;              /* segment number, 1-based; 0 = slot unused */
    unsigned char *data;
    uint32_t size;        /* allocated */
    uint32_t filled;      /* bytes received, from the start */
    int complete;
} seg_slot_t;

typedef struct {
    yt_sabr_format_t fmt;
    unsigned char *init;
    uint32_t init_size, init_cap;
    int init_done;
    /* From the sidx: count segments, segment i (0-based) at off[i] with
     * size sz[i], starting at ms[i]; ms[count] = the end. */
    int count;
    uint64_t *off;
    uint32_t *sz;
    uint32_t *ms;
    int64_t file_size;
    seg_slot_t slots[SLOT_COUNT];
    uint32_t held;        /* bytes in slots */
    uint32_t budget;
    int cur;              /* the segment a cursor is reading, 1-based */
    int blocked;          /* a cursor is waiting for data */
    unsigned received;
} track_t;

typedef struct {
    int type;
    unsigned char *value;
    int len;
    int active;
} sabr_context_t;

/* Where a media header's bytes go, for the response being read. */
typedef struct {
    int used;
    int track;            /* -1 = ignore */
    int seg;              /* 0 = the init segment */
} header_map_t;

struct VtSabrSession {
    pthread_mutex_t lock;
    pthread_t thread;
    int thread_started;
    volatile int stop;
    volatile int *cancel;
    int error;
    char error_text[96];

    char video_id[YT_VIDEO_ID_LEN];
    char *url;            /* YT_URL_MAX */
    unsigned char config[YT_SABR_CONFIG_MAX];
    int config_len;
    int client_name;
    char client_version[32];
    track_t tr[2];

    VitaHttpsClient *client;
    int rn;
    unsigned char *cookie;
    int cookie_len;
    sabr_context_t ctx[CONTEXT_MAX];
    int ctx_count;
    uint64_t backoff_until;
    uint64_t started;
    uint64_t bandwidth;   /* bytes per second, last response */
    int protection;       /* last stream protection status, 0 = none sent */
    int empty_run, fail_run;
    int target_readahead_ms;

    /* The response being parsed (worker thread only, outside the lock). */
    unsigned char vhdr[10];
    int vhdr_len;
    int in_part;
    uint32_t part_type, part_size, part_got;
    unsigned char *part;
    uint32_t part_cap;
    int parse_failed;
    header_map_t hdr[256];
    unsigned resp_segments;
    uint64_t resp_bytes;
    int redirected;
};

static track_t *track_for_itag(VtSabrSession *s, int itag) {
    if (itag == s->tr[TRACK_VIDEO].fmt.itag) return &s->tr[TRACK_VIDEO];
    if (itag == s->tr[TRACK_AUDIO].fmt.itag) return &s->tr[TRACK_AUDIO];
    return NULL;
}

static seg_slot_t *slot_find(track_t *t, int num) {
    for (int i = 0; i < SLOT_COUNT; i++)
        if (t->slots[i].num == num) return &t->slots[i];
    return NULL;
}

static int seg_complete(track_t *t, int num) {
    seg_slot_t *sl = slot_find(t, num);
    return sl && sl->complete;
}

static void slot_free(track_t *t, seg_slot_t *sl) {
    if (!sl->num) return;
    t->held -= sl->size;
    free(sl->data);
    memset(sl, 0, sizeof *sl);
}

/* Segment start in ms (num 1-based); the end for num = count + 1. */
static uint32_t seg_ms(const track_t *t, int num) {
    if (!t->count) return 0;
    if (num < 1) num = 1;
    if (num > t->count + 1) num = t->count + 1;
    return t->ms[num - 1];
}

/* Held contiguously from the cursor's segment on, in ms; UINT32_MAX when
 * that reaches the end of the file. */
static uint32_t held_ahead_ms(track_t *t, int *last_out) {
    int e = t->cur;
    while (e <= t->count && seg_complete(t, e)) e++;
    if (last_out) *last_out = e - 1;
    if (e > t->count) return UINT32_MAX;
    return seg_ms(t, e) - seg_ms(t, t->cur);
}

/* Room for a new segment of `size` bytes: evicts what is behind the cursor
 * first (oldest first), then what lies furthest ahead. NULL when even that
 * cannot make room; the segment is then not kept and gets asked for again. */
static seg_slot_t *slot_make_room(track_t *t, int num, uint32_t size) {
    for (;;) {
        seg_slot_t *free_slot = NULL;
        for (int i = 0; i < SLOT_COUNT && !free_slot; i++)
            if (!t->slots[i].num) free_slot = &t->slots[i];
        if (free_slot && t->held + size <= t->budget) return free_slot;
        seg_slot_t *victim = NULL;
        int best = 0;
        for (int i = 0; i < SLOT_COUNT; i++) {
            seg_slot_t *sl = &t->slots[i];
            if (!sl->num || !sl->complete || sl->num == t->cur) continue;
            /* Behind the cursor scores highest, the oldest most; ahead of
             * it, only beyond the segment being stored. */
            int score = sl->num < t->cur ? 100000 + (t->cur - sl->num)
                      : sl->num > num ? sl->num - num : 0;
            if (score > best) { best = score; victim = sl; }
        }
        if (!victim) return NULL;
        slot_free(t, victim);
    }
}

/* The sidx of the init segment: where every segment sits in the file. */
static int parse_sidx(track_t *t) {
    uint32_t p = 0;
    while (p + 8 <= t->init_size) {
        const unsigned char *b = t->init + p;
        uint32_t size = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                        ((uint32_t)b[2] << 8) | b[3];
        if (size < 8 || p + size > t->init_size) break;
        if (memcmp(b + 4, "sidx", 4) != 0) { p += size; continue; }
        const unsigned char *q = b + 8, *end = b + size;
#define RD32(x) (((uint32_t)(x)[0] << 24) | ((uint32_t)(x)[1] << 16) | \
                 ((uint32_t)(x)[2] << 8) | (x)[3])
        if (end - q < 12) return -1;
        int version = q[0];
        uint32_t timescale = RD32(q + 8);
        q += 12;
        uint64_t ept, first_offset;
        if (version == 0) {
            if (end - q < 8) return -1;
            ept = RD32(q);
            first_offset = RD32(q + 4);
            q += 8;
        } else {
            if (end - q < 16) return -1;
            ept = ((uint64_t)RD32(q) << 32) | RD32(q + 4);
            first_offset = ((uint64_t)RD32(q + 8) << 32) | RD32(q + 12);
            q += 16;
        }
        if (end - q < 4 || !timescale) return -1;
        int count = (q[2] << 8) | q[3];
        q += 4;
        if (count <= 0 || count > SIDX_MAX || end - q < 12 * count) return -1;
        t->off = calloc(count + 1, sizeof *t->off);
        t->sz = calloc(count, sizeof *t->sz);
        t->ms = calloc(count + 1, sizeof *t->ms);
        if (!t->off || !t->sz || !t->ms) return -1;
        uint64_t off = p + size + first_offset, time = ept;
        for (int i = 0; i < count; i++, q += 12) {
            uint32_t ref = RD32(q);
            if (ref & 0x80000000u) return -1; /* nested index: never seen */
            t->off[i] = off;
            t->sz[i] = ref & 0x7fffffffu;
            t->ms[i] = (uint32_t)(time * 1000 / timescale);
            off += t->sz[i];
            time += RD32(q + 4);
        }
#undef RD32
        t->off[count] = off;
        t->ms[count] = (uint32_t)(time * 1000 / timescale);
        t->count = count;
        t->file_size = (int64_t)off;
        return 0;
    }
    return -1;
}

static void fail_locked(VtSabrSession *s, const char *fmt, ...) {
    if (s->error) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->error_text, sizeof s->error_text, fmt, ap);
    va_end(ap);
    s->error = 1;
    vt_log("sabr %s: giving up: %s", s->video_id, s->error_text);
}

/* --- reading a reply ----------------------------------------------------- */

static void on_media_header(VtSabrSession *s, const unsigned char *d,
                            size_t n) {
    const unsigned char *p = d, *end = d + n;
    pb_field_t f;
    int id = -1, itag = 0, is_init = 0, seg = 0;
    uint64_t length = 0;
    while (pb_next(&p, end, &f) == 1) {
        switch (f.field) {
        case 1: id = (int)f.value; break;
        case 3: itag = (int)f.value; break;
        case 8: is_init = f.value != 0; break;
        case 9: seg = (int)f.value; break;
        case 14: length = f.value; break;
        case 13:
            if (!itag && f.data) {
                const unsigned char *q = f.data;
                pb_field_t g;
                while (pb_next(&q, f.data + f.len, &g) == 1)
                    if (g.field == 1) itag = (int)g.value;
            }
            break;
        default: break;
        }
    }
    if (id < 0 || id > 255) return;
    header_map_t *h = &s->hdr[id];
    h->used = 1;
    h->track = -1;
    h->seg = 0;
    track_t *t = track_for_itag(s, itag);
    if (!t || length > PART_MAX * 4) return;
    int ti = (int)(t - s->tr);
    if (is_init) {
        if (t->init_done) return;
        free(t->init);
        t->init_cap = length ? (uint32_t)length : 4096;
        t->init = malloc(t->init_cap);
        t->init_size = 0;
        if (!t->init) return;
        h->track = ti;
        return;
    }
    if (seg < 1) return;
    if (t->count && seg > t->count) return;
    seg_slot_t *sl = slot_find(t, seg);
    if (sl && sl->complete) return;            /* already held */
    if (sl) slot_free(t, sl);
    uint32_t size = (uint32_t)length;
    if (t->count && t->sz[seg - 1]) size = t->sz[seg - 1];
    if (!size) return;
    sl = slot_make_room(t, seg, size);
    if (!sl) return;
    sl->data = malloc(size);
    if (!sl->data) return;
    sl->num = seg;
    sl->size = size;
    sl->filled = 0;
    sl->complete = 0;
    t->held += size;
    h->track = ti;
    h->seg = seg;
}

static void on_media(VtSabrSession *s, const unsigned char *d, size_t n) {
    if (n < 1) return;
    header_map_t *h = &s->hdr[d[0]];
    if (!h->used || h->track < 0) return;
    track_t *t = &s->tr[h->track];
    d++;
    n--;
    s->resp_bytes += n;
    if (h->seg == 0) {
        if (t->init_size + n > t->init_cap) {
            uint32_t cap = t->init_cap * 2;
            while (cap < t->init_size + n) cap *= 2;
            unsigned char *g = realloc(t->init, cap);
            if (!g) { h->track = -1; return; }
            t->init = g;
            t->init_cap = cap;
        }
        memcpy(t->init + t->init_size, d, n);
        t->init_size += (uint32_t)n;
        return;
    }
    seg_slot_t *sl = slot_find(t, h->seg);
    if (!sl || sl->complete) return;
    if (sl->filled + n > sl->size) {
        /* Longer than the sidx said: this is not the file we think it is. */
        vt_log("sabr %s: itag %d segment %d overflows its %u bytes",
               s->video_id, t->fmt.itag, h->seg, sl->size);
        slot_free(t, sl);
        h->track = -1;
        return;
    }
    memcpy(sl->data + sl->filled, d, n);
    sl->filled += (uint32_t)n;
}

static void on_media_end(VtSabrSession *s, const unsigned char *d, size_t n) {
    if (n < 1) return;
    header_map_t *h = &s->hdr[d[0]];
    if (!h->used) return;
    h->used = 0;
    if (h->track < 0) return;
    track_t *t = &s->tr[h->track];
    if (h->seg == 0) {
        if (t->init_done) return;
        if (parse_sidx(t) < 0) {
            fail_locked(s, "itag %d: no usable index in its %u-byte init "
                        "segment", t->fmt.itag, t->init_size);
            return;
        }
        t->init_done = 1;
        vt_log("sabr %s: itag %d ready: %d segments, %lld bytes, %u ms",
               s->video_id, t->fmt.itag, t->count, (long long)t->file_size,
               t->ms[t->count]);
        if (t->fmt.content_length && t->fmt.content_length != t->file_size)
            vt_log("sabr %s: itag %d index says %lld bytes, the player "
                   "response %lld", s->video_id, t->fmt.itag,
                   (long long)t->file_size, t->fmt.content_length);
        return;
    }
    seg_slot_t *sl = slot_find(t, h->seg);
    if (!sl || sl->complete) return;
    if (sl->filled != sl->size) {
        vt_log("sabr %s: itag %d segment %d ended at %u of %u bytes",
               s->video_id, t->fmt.itag, h->seg, sl->filled, sl->size);
        slot_free(t, sl);
        return;
    }
    sl->complete = 1;
    t->received++;
    s->resp_segments++;
}

static void on_context_update(VtSabrSession *s, const unsigned char *d,
                              size_t n) {
    const unsigned char *p = d, *end = d + n;
    pb_field_t f;
    int type = -1, by_default = 0, keep_existing = 0;
    const unsigned char *value = NULL;
    size_t value_len = 0;
    while (pb_next(&p, end, &f) == 1) {
        if (f.field == 1) type = (int)f.value;
        else if (f.field == 3) { value = f.data; value_len = f.len; }
        else if (f.field == 4) by_default = f.value != 0;
        else if (f.field == 5) keep_existing = f.value == 2;
    }
    if (type < 0 || !value || !value_len) return;
    sabr_context_t *c = NULL;
    for (int i = 0; i < s->ctx_count; i++)
        if (s->ctx[i].type == type) c = &s->ctx[i];
    if (c && keep_existing) return;
    if (!c) {
        if (s->ctx_count >= CONTEXT_MAX) return;
        c = &s->ctx[s->ctx_count++];
        memset(c, 0, sizeof *c);
        c->type = type;
    }
    unsigned char *copy = malloc(value_len);
    if (!copy) return;
    memcpy(copy, value, value_len);
    free(c->value);
    c->value = copy;
    c->len = (int)value_len;
    if (by_default) c->active = 1;
}

static void on_context_policy(VtSabrSession *s, const unsigned char *d,
                              size_t n) {
    const unsigned char *p = d, *end = d + n;
    pb_field_t f;
    while (pb_next(&p, end, &f) == 1) {
        if (f.wire != 0) continue;
        for (int i = 0; i < s->ctx_count; i++) {
            if (s->ctx[i].type != (int)f.value) continue;
            if (f.field == 1) s->ctx[i].active = 1;
            else if (f.field == 2) s->ctx[i].active = 0;
            else if (f.field == 3) {
                free(s->ctx[i].value);
                s->ctx[i] = s->ctx[--s->ctx_count];
                break;
            }
        }
    }
}

static void on_part(VtSabrSession *s, uint32_t type, const unsigned char *d,
                    size_t n) {
    const unsigned char *p = d, *end = d + n;
    pb_field_t f;
    switch (type) {
    case 20: on_media_header(s, d, n); break;
    case 21: on_media(s, d, n); break;
    case 22: on_media_end(s, d, n); break;
    case 35: /* NEXT_REQUEST_POLICY */
        while (pb_next(&p, end, &f) == 1) {
            if (f.field == 2 && f.wire == 0)
                s->target_readahead_ms = (int)f.value;
            else if (f.field == 4 && f.wire == 0 && f.value)
                s->backoff_until = now_us() + f.value * 1000ULL;
            else if (f.field == 7 && f.data) {
                unsigned char *c = malloc(f.len ? f.len : 1);
                if (!c) break;
                memcpy(c, f.data, f.len);
                free(s->cookie);
                s->cookie = c;
                s->cookie_len = (int)f.len;
            }
        }
        break;
    case 42: { /* FORMAT_INITIALIZATION_METADATA, for the log */
        int itag = 0;
        uint64_t end_seg = 0, end_ms = 0;
        while (pb_next(&p, end, &f) == 1) {
            if (f.field == 2 && f.data) {
                const unsigned char *q = f.data;
                pb_field_t g;
                while (pb_next(&q, f.data + f.len, &g) == 1)
                    if (g.field == 1) itag = (int)g.value;
            } else if (f.field == 3) end_ms = f.value;
            else if (f.field == 4) end_seg = f.value;
        }
        vt_log("sabr %s: format itag %d: %llu segments, %llu ms", s->video_id,
               itag, (unsigned long long)end_seg, (unsigned long long)end_ms);
        break;
    }
    case 43: /* SABR_REDIRECT */
        while (pb_next(&p, end, &f) == 1)
            if (f.field == 1 && f.data && f.len > 8 && f.len < YT_URL_MAX) {
                memcpy(s->url, f.data, f.len);
                s->url[f.len] = '\0';
                s->redirected = 1;
                vt_log("sabr %s: redirected to another server", s->video_id);
            }
        break;
    case 44: { /* SABR_ERROR */
        char kind[64] = "";
        int code = 0;
        while (pb_next(&p, end, &f) == 1) {
            if (f.field == 1 && f.data) {
                size_t l = f.len < sizeof kind - 1 ? f.len : sizeof kind - 1;
                memcpy(kind, f.data, l);
                kind[l] = '\0';
            } else if (f.field == 2) code = (int)f.value;
        }
        fail_locked(s, "server error %s %d", kind, code);
        break;
    }
    case 46: /* RELOAD_PLAYER_RESPONSE */
        fail_locked(s, "the server asks for a new player response");
        break;
    case 57: on_context_update(s, d, n); break;
    case 58: /* STREAM_PROTECTION_STATUS */
        while (pb_next(&p, end, &f) == 1)
            if (f.field == 1) {
                int st = (int)f.value;
                if (st != s->protection)
                    vt_log("sabr %s: stream protection status %d",
                           s->video_id, st);
                s->protection = st;
            }
        break;
    case 59: on_context_policy(s, d, n); break;
    default: break;
    }
}

/* UMP's own varint: the first byte's leading ones give the length. */
static int ump_varint_len(unsigned char b) {
    return b < 0x80 ? 1 : b < 0xc0 ? 2 : b < 0xe0 ? 3 : b < 0xf0 ? 4 : 5;
}

static uint32_t ump_varint(const unsigned char *b, int n) {
    switch (n) {
    case 1: return b[0];
    case 2: return (b[0] & 0x3f) | ((uint32_t)b[1] << 6);
    case 3: return (b[0] & 0x1f) | ((uint32_t)b[1] << 5) |
                   ((uint32_t)b[2] << 13);
    case 4: return (b[0] & 0x0f) | ((uint32_t)b[1] << 4) |
                   ((uint32_t)b[2] << 12) | ((uint32_t)b[3] << 20);
    default: return (uint32_t)b[1] | ((uint32_t)b[2] << 8) |
                    ((uint32_t)b[3] << 16) | ((uint32_t)b[4] << 24);
    }
}

static size_t on_body(const void *data, size_t size, void *opaque) {
    VtSabrSession *s = opaque;
    const unsigned char *d = data;
    size_t left = size;
    while (left && !s->parse_failed) {
        if (!s->in_part) {
            s->vhdr[s->vhdr_len++] = *d++;
            left--;
            int l1 = ump_varint_len(s->vhdr[0]);
            if (s->vhdr_len <= l1) continue;
            int l2 = ump_varint_len(s->vhdr[l1]);
            if (s->vhdr_len < l1 + l2) continue;
            s->part_type = ump_varint(s->vhdr, l1);
            s->part_size = ump_varint(s->vhdr + l1, l2);
            s->vhdr_len = 0;
            s->part_got = 0;
            s->in_part = 1;
            if (s->part_size > PART_MAX) {
                vt_log("sabr %s: %u-byte part, not UMP?", s->video_id,
                       s->part_size);
                s->parse_failed = 1;
                break;
            }
            if (s->part_size > s->part_cap) {
                unsigned char *g = realloc(s->part, s->part_size);
                if (!g) { s->parse_failed = 1; break; }
                s->part = g;
                s->part_cap = s->part_size;
            }
        } else {
            uint32_t n = s->part_size - s->part_got;
            if (n > left) n = (uint32_t)left;
            memcpy(s->part + s->part_got, d, n);
            s->part_got += n;
            d += n;
            left -= n;
        }
        if (s->in_part && s->part_got == s->part_size) {
            pthread_mutex_lock(&s->lock);
            on_part(s, s->part_type, s->part, s->part_size);
            pthread_mutex_unlock(&s->lock);
            s->in_part = 0;
        }
    }
    return s->parse_failed ? 0 : size;
}

/* --- writing a request --------------------------------------------------- */

static void format_id(pb_t *b, int field, const yt_sabr_format_t *f) {
    pb_t m = {0};
    pb_uint(&m, 1, (uint64_t)f->itag);
    pb_uint(&m, 2, f->last_modified);
    if (f->xtags[0]) pb_bytes(&m, 3, f->xtags, strlen(f->xtags));
    pb_msg(b, field, &m);
    pb_free(&m);
}

/* What one track already holds from its cursor on, as a buffered range. */
static void buffered_range(pb_t *b, track_t *t) {
    if (!t->init_done || !seg_complete(t, t->cur)) return;
    int last;
    held_ahead_ms(t, &last);
    uint32_t start = seg_ms(t, t->cur), stop = seg_ms(t, last + 1);
    pb_t r = {0}, tr = {0};
    format_id(&r, 1, &t->fmt);
    pb_uint(&r, 2, start);
    pb_uint(&r, 3, stop - start);
    pb_uint(&r, 4, (uint64_t)t->cur);
    pb_uint(&r, 5, (uint64_t)last);
    pb_uint(&tr, 1, start);
    pb_uint(&tr, 2, stop - start);
    pb_uint(&tr, 3, 1000);
    pb_msg(&r, 6, &tr);
    pb_msg(b, 3, &r);
    pb_free(&r);
    pb_free(&tr);
}

static uint32_t request_position(VtSabrSession *s) {
    track_t *v = &s->tr[TRACK_VIDEO], *a = &s->tr[TRACK_AUDIO];
    if (!v->init_done || !a->init_done) return 0;
    if (v->blocked) return seg_ms(v, v->cur);
    if (a->blocked) return seg_ms(a, a->cur);
    /* The later of the two: both cursors are at or past the playhead, and
     * audio segments are twice as long, so the audio cursor's segment start
     * trails by up to 10 s. Sending the earlier one made the server think
     * its read-ahead was already met and answer with nothing, until video
     * ran dry (device log of 2026-12-29: video froze while audio played). */
    uint32_t pv = seg_ms(v, v->cur), pa = seg_ms(a, a->cur);
    return pv > pa ? pv : pa;
}

static void build_request(VtSabrSession *s, pb_t *req, uint32_t position) {
    const yt_sabr_format_t *vf = &s->tr[TRACK_VIDEO].fmt;
    const yt_sabr_format_t *af = &s->tr[TRACK_AUDIO].fmt;
    uint64_t elapsed = (now_us() - s->started) / 1000;

    pb_t caps = {0}, vc = {0}, ac = {0}, abr = {0};
    pb_uint(&vc, 1, 2);                 /* H.264 */
    pb_uint(&vc, 2, 1);
    pb_uint(&vc, 3, (uint64_t)vf->height);
    pb_uint(&vc, 4, (uint64_t)vf->width);
    pb_uint(&vc, 11, (uint64_t)(vf->fps > 0 ? vf->fps : 30));
    pb_uint(&ac, 1, 1);                 /* AAC */
    pb_uint(&ac, 2, 2);
    pb_msg(&caps, 1, &vc);
    pb_msg(&caps, 2, &ac);
    pb_uint(&caps, 5, 3);

    pb_uint(&abr, 16, (uint64_t)vf->height);
    pb_uint(&abr, 18, (uint64_t)vf->width);
    pb_uint(&abr, 19, (uint64_t)vf->height);
    pb_uint(&abr, 21, (uint64_t)vf->height);
    pb_uint(&abr, 23, s->bandwidth ? s->bandwidth : 500000);
    pb_uint(&abr, 28, position);
    pb_uint(&abr, 29, elapsed);
    pb_uint(&abr, 34, 2);
    pb_uint(&abr, 36, elapsed);
    pb_msg(&abr, 38, &caps);
    pb_uint(&abr, 39, elapsed);
    pb_uint(&abr, 40, 0);               /* audio and video */

    pb_msg(req, 1, &abr);
    for (int t = 0; t < 2; t++)
        if (s->tr[t].init_done) format_id(req, 2, &s->tr[t].fmt);
    for (int t = 0; t < 2; t++) buffered_range(req, &s->tr[t]);
    pb_bytes(req, 5, s->config, (size_t)s->config_len);
    format_id(req, 16, af);
    format_id(req, 17, vf);

    pb_t ctx = {0}, ci = {0};
    pb_uint(&ci, 16, (uint64_t)s->client_name);
    pb_bytes(&ci, 17, s->client_version, strlen(s->client_version));
    pb_msg(&ctx, 1, &ci);
    if (s->cookie && s->cookie_len) pb_bytes(&ctx, 3, s->cookie, s->cookie_len);
    for (int i = 0; i < s->ctx_count; i++) {
        if (!s->ctx[i].active) continue;
        pb_t c = {0};
        pb_uint(&c, 1, (uint64_t)s->ctx[i].type);
        pb_bytes(&c, 2, s->ctx[i].value, (size_t)s->ctx[i].len);
        pb_msg(&ctx, 5, &c);
        pb_free(&c);
    }
    for (int i = 0; i < s->ctx_count; i++)
        if (!s->ctx[i].active) pb_uint(&ctx, 6, (uint64_t)s->ctx[i].type);
    pb_msg(req, 19, &ctx);

    pb_free(&ctx);
    pb_free(&ci);
    pb_free(&caps);
    pb_free(&vc);
    pb_free(&ac);
    pb_free(&abr);
}

/* --- the worker ----------------------------------------------------------- */

static int needs_more(VtSabrSession *s) {
    for (int t = 0; t < 2; t++) {
        track_t *tr = &s->tr[t];
        if (!tr->init_done || tr->blocked) return 1;
        if (held_ahead_ms(tr, NULL) < READAHEAD_MS) return 1;
    }
    return 0;
}

static int any_blocked(VtSabrSession *s) {
    return s->tr[0].blocked || s->tr[1].blocked || !s->tr[0].init_done ||
           !s->tr[1].init_done;
}

static void unlock_sleep_lock(VtSabrSession *s, unsigned us) {
    pthread_mutex_unlock(&s->lock);
    sceKernelDelayThread(us);
    pthread_mutex_lock(&s->lock);
}

static void *worker(void *arg) {
    VtSabrSession *s = arg;
    char *url = malloc(YT_URL_MAX + 32);
    pthread_mutex_lock(&s->lock);
    if (!url) fail_locked(s, "out of memory");
    while (!s->stop && !s->error) {
        if (!needs_more(s)) {
            unlock_sleep_lock(s, IDLE_POLL_US);
            continue;
        }
        uint64_t now = now_us();
        if (now < s->backoff_until) {
            uint64_t wait = s->backoff_until - now;
            unlock_sleep_lock(s, wait > IDLE_POLL_US ? IDLE_POLL_US
                                                     : (unsigned)wait);
            continue;
        }
        uint32_t position = request_position(s);
        int blocked = any_blocked(s);
        int vcur = s->tr[0].cur, acur = s->tr[1].cur;
        pb_t req = {0};
        build_request(s, &req, position);
        snprintf(url, YT_URL_MAX + 32, "%s%srn=%d", s->url,
                 strchr(s->url, '?') ? "&" : "?", s->rn);
        s->rn++;
        memset(s->hdr, 0, sizeof s->hdr);
        s->vhdr_len = 0;
        s->in_part = 0;
        s->parse_failed = 0;
        s->resp_segments = 0;
        s->resp_bytes = 0;
        s->redirected = 0;
        pthread_mutex_unlock(&s->lock);

        int ret = -1;
        VitaHttpsResponse resp;
        memset(&resp, 0, sizeof resp);
        uint64_t t0 = now_us();
        if (!req.failed) {
            const char *headers[] = {
                "Content-Type: application/x-protobuf",
                "Accept: application/vnd.yt-ump",
                "Accept-Encoding: identity",
                NULL,
            };
            VitaHttpsRequest r = {
                .method = "POST",
                .url = url,
                .headers = headers,
                .body = req.data,
                .body_size = req.len,
                .write = on_body,
                .write_opaque = s,
                .cancel_flag = &s->stop,
            };
            ret = vita_https_perform(s->client, &r, &resp);
        }
        uint64_t ms = (now_us() - t0) / 1000;
        pb_free(&req);

        pthread_mutex_lock(&s->lock);
        /* Segments a cut-off reply left half-written are of no use. */
        for (int t = 0; t < 2; t++)
            for (int i = 0; i < SLOT_COUNT; i++)
                if (s->tr[t].slots[i].num && !s->tr[t].slots[i].complete)
                    slot_free(&s->tr[t], &s->tr[t].slots[i]);
        if (ms > 0 && s->resp_bytes > 64 * 1024)
            s->bandwidth = s->resp_bytes * 1000 / ms;
        vt_log("sabr %s: rn=%d at %u ms (video seg %d, audio seg %d%s) -> "
               "ret=%d HTTP %ld, %u segments, %llu KB, %llu ms, protection %d",
               s->video_id, s->rn - 1, position, vcur, acur,
               blocked ? ", waiting" : "", ret, resp.status_code,
               s->resp_segments, (unsigned long long)(s->resp_bytes / 1024),
               (unsigned long long)ms, s->protection);
        if (s->stop) break;
        if (ret < 0 || resp.status_code != 200) {
            if (++s->fail_run >= FAIL_LIMIT)
                fail_locked(s, "%d failed requests (ret=%d, HTTP %ld)",
                            s->fail_run, ret, resp.status_code);
            else
                s->backoff_until = now_us() + 1000000ULL * s->fail_run;
            continue;
        }
        s->fail_run = 0;
        if (s->resp_segments || s->redirected) {
            s->empty_run = 0;
            continue;
        }
        /* Nothing came. While a cursor waits, that is a refusal once it
         * repeats (protection status 3 is the server saying so); with
         * nobody waiting it only means the server holds us to its own
         * read-ahead, so wait a little before asking again. */
        if (blocked) {
            if (++s->empty_run >= EMPTY_LIMIT)
                fail_locked(s, "no media in %d replies (protection status %d)",
                            s->empty_run, s->protection);
        }
        if (s->backoff_until < now_us() + 1000000ULL)
            s->backoff_until = now_us() + (blocked ? 500000ULL : 2000000ULL);
    }
    pthread_mutex_unlock(&s->lock);
    free(url);
    return NULL;
}

/* --- the decoder's view: one seekable file per format -------------------- */

typedef struct {
    VtSabrSession *s;
    int track;
    int64_t pos;
} cursor_t;

static int cursor_read(void *opaque, void *buffer, size_t size) {
    cursor_t *c = opaque;
    VtSabrSession *s = c->s;
    track_t *t = &s->tr[c->track];
    uint64_t started = 0;
    int ret = -1;
    pthread_mutex_lock(&s->lock);
    for (;;) {
        if ((s->cancel && *s->cancel) || s->stop) break;
        if (t->init_done) {
            if (c->pos < (int64_t)t->init_size) {
                size_t n = (size_t)((int64_t)t->init_size - c->pos);
                if (n > size) n = size;
                memcpy(buffer, t->init + c->pos, n);
                c->pos += (int64_t)n;
                ret = (int)n;
                break;
            }
            if (c->pos >= t->file_size) { ret = 0; break; }
            int lo = 0, hi = t->count - 1;
            while (lo < hi) {
                int mid = (lo + hi + 1) / 2;
                if (t->off[mid] <= (uint64_t)c->pos) lo = mid;
                else hi = mid - 1;
            }
            if ((uint64_t)c->pos < t->off[lo]) {
                /* Between the index and the first segment: nothing there. */
                size_t n = (size_t)(t->off[lo] - (uint64_t)c->pos);
                if (n > size) n = size;
                memset(buffer, 0, n);
                c->pos += (int64_t)n;
                ret = (int)n;
                break;
            }
            t->cur = lo + 1;
            seg_slot_t *sl = slot_find(t, lo + 1);
            uint64_t in = (uint64_t)c->pos - t->off[lo];
            if (sl && sl->filled > in) {
                size_t n = sl->filled - (size_t)in;
                if (n > size) n = size;
                memcpy(buffer, sl->data + in, n);
                c->pos += (int64_t)n;
                ret = (int)n;
                break;
            }
        }
        if (s->error) break;
        uint64_t now = now_us();
        if (!started) started = now;
        if (now - started > READ_TIMEOUT_US) {
            vt_log("sabr %s: itag %d read at %lld waited %llu s, giving up",
                   s->video_id, t->fmt.itag, (long long)c->pos,
                   (unsigned long long)((now - started) / 1000000ULL));
            break;
        }
        t->blocked = 1;
        unlock_sleep_lock(s, POLL_US);
        t->blocked = 0;
    }
    pthread_mutex_unlock(&s->lock);
    return ret;
}

static int64_t cursor_seek(void *opaque, int64_t offset, int whence) {
    cursor_t *c = opaque;
    VtSabrSession *s = c->s;
    pthread_mutex_lock(&s->lock);
    int64_t size = s->tr[c->track].file_size, pos;
    switch (whence) {
    case 0: pos = offset; break;             /* SEEK_SET */
    case 1: pos = c->pos + offset; break;    /* SEEK_CUR */
    case 2: pos = size + offset; break;      /* SEEK_END */
    default: pos = -1; break;
    }
    if (pos >= 0) c->pos = pos;
    pthread_mutex_unlock(&s->lock);
    return pos >= 0 ? pos : -1;
}

static void cursor_close(void *opaque) { free(opaque); }

static int factory_open(VtSabrSession *s, int track,
                        VtDecoderStreamHandle *out) {
    cursor_t *c = calloc(1, sizeof *c);
    if (!c) return -1;
    c->s = s;
    c->track = track;
    memset(out, 0, sizeof *out);
    out->opaque = c;
    out->read = cursor_read;
    out->seek = cursor_seek;
    out->close = cursor_close;
    pthread_mutex_lock(&s->lock);
    out->size = s->tr[track].file_size;
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static int open_video(void *opaque, VtDecoderStreamHandle *out) {
    return factory_open(opaque, TRACK_VIDEO, out);
}

static int open_audio(void *opaque, VtDecoderStreamHandle *out) {
    return factory_open(opaque, TRACK_AUDIO, out);
}

VtDecoderStreamFactory vt_sabr_factory(VtSabrSession *s, int audio) {
    VtDecoderStreamFactory f = { s, audio ? open_audio : open_video };
    return f;
}

void vt_sabr_set_cancel(VtSabrSession *s, volatile int *cancel) {
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->cancel = cancel;
    pthread_mutex_unlock(&s->lock);
}

void vt_sabr_video_size(const VtSabrSession *s, int *w, int *h, int *fps) {
    *w = s->tr[TRACK_VIDEO].fmt.width;
    *h = s->tr[TRACK_VIDEO].fmt.height;
    *fps = s->tr[TRACK_VIDEO].fmt.fps > 0 ? s->tr[TRACK_VIDEO].fmt.fps : 30;
}

/* --- open / close --------------------------------------------------------- */

static void session_free(VtSabrSession *s) {
    if (s->client) vita_https_client_destroy(s->client);
    for (int t = 0; t < 2; t++) {
        for (int i = 0; i < SLOT_COUNT; i++) free(s->tr[t].slots[i].data);
        free(s->tr[t].init);
        free(s->tr[t].off);
        free(s->tr[t].sz);
        free(s->tr[t].ms);
    }
    for (int i = 0; i < s->ctx_count; i++) free(s->ctx[i].value);
    free(s->cookie);
    free(s->part);
    free(s->url);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

void vt_sabr_close(VtSabrSession *s) {
    if (!s) return;
    if (s->thread_started) {
        pthread_mutex_lock(&s->lock);
        s->stop = 1;
        pthread_mutex_unlock(&s->lock);
        pthread_join(s->thread, NULL);
    }
    vt_log("sabr %s: closed after %d requests (video %u, audio %u segments)",
           s->video_id, s->rn, s->tr[0].received, s->tr[1].received);
    session_free(s);
}

VtSabrSession *vt_sabr_open(const yt_sabr_t *info, int video_index,
                            volatile int *cancel) {
    g_last_error[0] = '\0';
    if (!info || video_index < 0 || video_index >= info->video_count) {
        set_last_error("no HD format");
        return NULL;
    }
    VtSabrSession *s = calloc(1, sizeof *s);
    if (!s) { set_last_error("out of memory"); return NULL; }
    pthread_mutex_init(&s->lock, NULL);
    s->url = malloc(YT_URL_MAX);
    if (!s->url) { session_free(s); set_last_error("out of memory"); return NULL; }
    snprintf(s->url, YT_URL_MAX, "%s", info->url);
    snprintf(s->video_id, sizeof s->video_id, "%s", info->video_id);
    memcpy(s->config, info->config, (size_t)info->config_len);
    s->config_len = info->config_len;
    s->client_name = info->client_name;
    snprintf(s->client_version, sizeof s->client_version, "%s",
             info->client_version);
    s->tr[TRACK_VIDEO].fmt = info->video[video_index];
    s->tr[TRACK_AUDIO].fmt = info->audio;
    s->tr[TRACK_VIDEO].budget = VIDEO_BUDGET;
    s->tr[TRACK_AUDIO].budget = AUDIO_BUDGET;
    s->tr[TRACK_VIDEO].cur = s->tr[TRACK_AUDIO].cur = 1;
    s->cancel = cancel;
    s->started = now_us();
    VitaHttpsClientConfig config = {
        .user_agent = YT_TVPLAYER_UA,
        .connect_timeout_ms = 10000,
        .request_timeout_ms = 90000,
        .low_speed_bytes_per_second = 2048,
        .low_speed_seconds = 20,
        .persistent_connection = 1,   /* the worker is its only user */
    };
    s->client = vita_https_client_create(&config);
    if (!s->client) {
        session_free(s);
        set_last_error("no HTTPS client");
        return NULL;
    }
    vt_log("sabr %s: opening video itag %d %dx%d@%d, audio itag %d",
           s->video_id, s->tr[0].fmt.itag, s->tr[0].fmt.width,
           s->tr[0].fmt.height, s->tr[0].fmt.fps, s->tr[1].fmt.itag);
    if (pthread_create(&s->thread, NULL, worker, s) != 0) {
        session_free(s);
        set_last_error("no worker thread");
        return NULL;
    }
    s->thread_started = 1;

    /* Ready once both files have their index and their first segment. */
    uint64_t t0 = now_us();
    int ok = 0;
    pthread_mutex_lock(&s->lock);
    for (;;) {
        track_t *v = &s->tr[TRACK_VIDEO], *a = &s->tr[TRACK_AUDIO];
        if (v->init_done && a->init_done && seg_complete(v, 1) &&
            seg_complete(a, 1)) { ok = 1; break; }
        if (s->error) {
            set_last_error("%s", s->error_text);
            break;
        }
        if (cancel && *cancel) { set_last_error("cancelled"); break; }
        if (now_us() - t0 > OPEN_TIMEOUT_US) {
            set_last_error("no media after %llu s",
                           (unsigned long long)(OPEN_TIMEOUT_US / 1000000ULL));
            break;
        }
        unlock_sleep_lock(s, POLL_US);
    }
    pthread_mutex_unlock(&s->lock);
    if (!ok) {
        vt_log("sabr %s: open failed: %s", s->video_id, g_last_error);
        vt_sabr_close(s);
        return NULL;
    }
    vt_log("sabr %s: open in %llu ms", s->video_id,
           (unsigned long long)((now_us() - t0) / 1000));
    return s;
}
