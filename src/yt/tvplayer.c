/* ViTube — current TV client version and player script. See tvplayer.h. */
#include "yt/tvplayer.h"

#include <pthread.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "app.h"
#include "log.h"
#include "net/http.h"

#define TV_PAGE_URL "https://www.youtube.com/tv"
#define PLAYER_DIR VITUBE_DATA_DIR "/player"
#define PLAYER_JS PLAYER_DIR "/tv-player.js"
#define PLAYER_TXT PLAYER_DIR "/tv-player.txt"   /* "<id> <sts>\n" */
/* A failed page read is not retried on every video: once a minute is
 * plenty, and the callers fall back to the old route meanwhile. */
#define RETRY_MS 60000ULL

/* The startup preload (yt_prepare_playback) and a video's resolve may both
 * ask at once: one of them reads the page, the other waits for it. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static yt_tvplayer_t g_tv;
static int g_have;
static unsigned long long g_failed_at;

/* Copies the JSON string value that follows `key` (e.g.
 * "\"INNERTUBE_CLIENT_VERSION\":\"") into out. */
static int find_value(const char *text, const char *key, char *out,
                      size_t cap) {
    const char *p = strstr(text, key);
    if (!p) return -1;
    p += strlen(key);
    size_t n = 0;
    while (p[n] && p[n] != '"' && n + 1 < cap) n++;
    if (!n || p[n] != '"') return -1;
    memcpy(out, p, n);
    out[n] = '\0';
    return 0;
}

/* The TV player's script path, "/s/player/<id>/.../<name>.js": the first
 * one whose file name says tv-player, else the first .js under /s/player/. */
static int find_player_path(const char *text, char *path, size_t cap,
                            char *id, size_t id_cap) {
    path[0] = '\0';
    for (const char *p = strstr(text, "/s/player/"); p;
         p = strstr(p + 1, "/s/player/")) {
        size_t n = 0;
        while (p[n] && p[n] != '"' && p[n] != '\'' && p[n] != '\\' &&
               !isspace((unsigned char)p[n]) && n + 1 < cap)
            n++;
        if (n < 14 || strncmp(p + n - 3, ".js", 3) != 0) continue;
        int tv = 0;
        for (size_t i = 0; i + 9 <= n && !tv; i++)
            tv = memcmp(p + i, "tv-player", 9) == 0;
        if (!path[0] || tv) {
            memcpy(path, p, n);
            path[n] = '\0';
        }
        if (tv) break;
    }
    if (!path[0]) return -1;
    const char *s = path + strlen("/s/player/");
    size_t n = 0;
    while (s[n] && s[n] != '/' && n + 1 < id_cap) n++;
    if (!n) return -1;
    memcpy(id, s, n);
    id[n] = '\0';
    for (size_t i = 0; i < n; i++)
        if (!isalnum((unsigned char)id[i]) && id[i] != '_' && id[i] != '-')
            return -1;
    return 0;
}

static int find_sts(const char *js) {
    static const char *const keys[] = { "signatureTimestamp:", "sts:" };
    for (size_t k = 0; k < sizeof keys / sizeof *keys; k++) {
        for (const char *p = strstr(js, keys[k]); p;
             p = strstr(p + 1, keys[k])) {
            const char *d = p + strlen(keys[k]);
            if (isdigit((unsigned char)*d)) {
                int v = atoi(d);
                if (v > 10000 && v < 1000000) return v;
            }
        }
    }
    return 0;
}

static int read_cached(char *id, size_t id_cap, int *sts) {
    char buf[96] = {0};
    vt_io_lock();
    SceUID fd = sceIoOpen(PLAYER_TXT, SCE_O_RDONLY, 0);
    int got = -1;
    if (fd >= 0) {
        got = sceIoRead(fd, buf, sizeof buf - 1);
        sceIoClose(fd);
    }
    SceIoStat st;
    int js_ok = sceIoGetstat(PLAYER_JS, &st) >= 0 && st.st_size > 100000;
    vt_io_unlock();
    if (got <= 0 || !js_ok) return -1;
    char fmt[16];
    snprintf(fmt, sizeof fmt, "%%%us %%d", (unsigned)(id_cap - 1));
    if (sscanf(buf, fmt, id, sts) != 2) return -1;
    return 0;
}

static int write_file(const char *path, const void *data, size_t len) {
    vt_io_lock();
    sceIoMkdir(VITUBE_DATA_DIR, 0777);
    sceIoMkdir(PLAYER_DIR, 0777);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    int wrote = -1;
    if (fd >= 0) {
        wrote = sceIoWrite(fd, data, (SceSize)len);
        sceIoClose(fd);
    }
    vt_io_unlock();
    return wrote == (int)len ? 0 : -1;
}

/* Makes sure the script for g_tv.player_id is on the card. */
static void ensure_script(const char *path, volatile int *cancel) {
    char cached_id[32] = {0};
    int cached_sts = 0;
    if (read_cached(cached_id, sizeof cached_id, &cached_sts) == 0 &&
        strcmp(cached_id, g_tv.player_id) == 0) {
        g_tv.sts = cached_sts;
        g_tv.have_js = 1;
        vt_log("tvplayer: player %s cached, sts=%d", g_tv.player_id, g_tv.sts);
        return;
    }
    char url[256];
    snprintf(url, sizeof url, "https://www.youtube.com%s", path);
    http_buf_t buf = {0};
    long status = 0;
    unsigned long long t0 = vt_log_ms();
    int ret = http_get_download(url, cancel, &buf, &status);
    vt_log("tvplayer: download %s -> ret=%d HTTP %ld, %u bytes, %llu ms", path,
           ret, ret < 0 ? 0L : status, (unsigned)buf.len, vt_log_ms() - t0);
    if (ret < 0 || status != 200 || buf.len < 100000) {
        http_buf_free(&buf);
        return;
    }
    g_tv.sts = find_sts(buf.data);
    char txt[64];
    snprintf(txt, sizeof txt, "%s %d\n", g_tv.player_id, g_tv.sts);
    /* The id file last: a half-written script is never taken for whole. */
    vt_io_lock();
    sceIoRemove(PLAYER_TXT);
    vt_io_unlock();
    if (write_file(PLAYER_JS, buf.data, buf.len) == 0 &&
        write_file(PLAYER_TXT, txt, strlen(txt)) == 0) {
        g_tv.have_js = 1;
    } else {
        vt_log("tvplayer: could not save the script to %s", PLAYER_JS);
    }
    http_buf_free(&buf);
    vt_log("tvplayer: player %s saved=%d sts=%d", g_tv.player_id,
           g_tv.have_js, g_tv.sts);
}

static int get_locked(yt_tvplayer_t *out, volatile int *cancel) {
    if (g_have) {
        *out = g_tv;
        return 0;
    }
    if (g_failed_at && vt_log_ms() - g_failed_at < RETRY_MS) return -1;

    const char *headers[] = { "User-Agent: " YT_TVPLAYER_UA, NULL };
    http_buf_t page = {0};
    long status = 0;
    unsigned long long t0 = vt_log_ms();
    int ret = http_get(TV_PAGE_URL, headers, cancel, &page, &status);
    vt_log("tvplayer: GET %s -> ret=%d HTTP %ld, %u bytes, %llu ms",
           TV_PAGE_URL, ret, ret < 0 ? 0L : status, (unsigned)page.len,
           vt_log_ms() - t0);
    memset(&g_tv, 0, sizeof g_tv);
    char path[192];
    if (ret < 0 || status != 200 || !page.data ||
        find_value(page.data, "\"INNERTUBE_CLIENT_VERSION\":\"",
                   g_tv.client_version, sizeof g_tv.client_version) < 0) {
        vt_log("tvplayer: no client version on the TV page");
        http_buf_free(&page);
        g_failed_at = vt_log_ms();
        if (!g_failed_at) g_failed_at = 1;
        return -1;
    }
    int have_path = find_player_path(page.data, path, sizeof path,
                                     g_tv.player_id,
                                     sizeof g_tv.player_id) == 0;
    http_buf_free(&page);
    snprintf(g_tv.js_path, sizeof g_tv.js_path, "%s", PLAYER_JS);
    vt_log("tvplayer: client %s, player %s", g_tv.client_version,
           have_path ? g_tv.player_id : "(not found)");
    if (have_path && !(cancel && *cancel)) ensure_script(path, cancel);
    /* Without a script the version alone is still worth having, but the
     * page is asked again later to get the script after all. */
    g_have = g_tv.have_js;
    if (!g_have) {
        g_failed_at = vt_log_ms();
        if (!g_failed_at) g_failed_at = 1;
    }
    *out = g_tv;
    return 0;
}

int yt_tvplayer_get(yt_tvplayer_t *out, volatile int *cancel) {
    pthread_mutex_lock(&g_lock);
    int r = get_locked(out, cancel);
    pthread_mutex_unlock(&g_lock);
    return r;
}
