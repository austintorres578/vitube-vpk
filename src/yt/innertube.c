/* ViTube — InnerTube API (YouTube Android client). */
#include "yt/innertube.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jansson.h>

#include "log.h"
#include "net/http.h"
#include "yt/oauth.h"
#include "yt/parse.h"
#include "yt/jsn.h"
#include "yt/region.h"
#include "yt/tvplayer.h"
#include "ui/strings.h"

#define IT_BASE "https://youtubei.googleapis.com/youtubei/v1/"
/* The VISIONOS/HLS resolve goes to www.youtube.com instead, with an Origin
 * header — byte-for-byte what yt-dlp does, and that path stays out of the
 * LOGIN_REQUIRED reputation gate far more reliably than the bare googleapis
 * host does (measured 2026-08-28: googleapis flips to LOGIN_REQUIRED under
 * load where this one keeps answering). */
#define IT_WEB_BASE "https://www.youtube.com/youtubei/v1/"
#define IT_CLIENT_NAME "ANDROID"
#define IT_CLIENT_VERSION "21.26.364"
#define IT_CLIENT_NAME_ID "3"
#define IT_UA "com.google.android.youtube/21.26.364 (Linux; U; Android 11) gzip"

/* The TVHTML5 context matches the OAuth token's origin (YouTube on TV) —
 * personalized browse rejects the android context with HTTP 400, and on
 * 2026-12-29 so did player for ANDROID, IOS and VISIONOS: TVHTML5 is the
 * only client this token is honoured on.
 *
 * Two versions on purpose. Browse (home feed, subscriptions, channels) keeps
 * 7.20250120: it still browses fine at the end of 2026, and the parser is
 * written against the renderer shapes that version gets back — a newer one
 * may answer with layouts it does not know. A signed-in PLAYER call with it,
 * though, came back UNPLAYABLE "The page needs to be reloaded" (errorScreen
 * tag kabuki-reload-high-error), the answer YouTube gives a TV app it
 * considers out of date. IT_CLIENT_TV_CURRENT carries the current version
 * for player calls: INNERTUBE_CLIENT_VERSION from https://www.youtube.com/tv
 * fetched with a Cobalt user agent on 2026-12-29. Refresh it from there if
 * that error returns. */
#define IT_TV_VERSION "7.20250120.19.00"
#define IT_TV_UA "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/Version"
/* Fallback only: the version normally comes from the TV page at run time
 * (yt/tvplayer.c), so an update of the TV app does not break playback. */
#define IT_TV_CURRENT_VERSION "7.20261220.19.00"
#define IT_TV_CURRENT_UA YT_TVPLAYER_UA

/* VISIONOS is the client that hands out an HLS manifest, which is the only
 * way to 720p that this app can serve on its own: the playlist URIs are
 * already signed (no `n` parameter, so no JavaScript challenge to solve) and
 * the segments are plain MPEG-TS/H.264+AAC. It also needs no player JS at
 * all. Measured 2026-08-28. */
#define IT_VISION_VERSION "1.02"
#define IT_VISION_UA \
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) AppleWebKit/605.1.15 " \
    "(KHTML, like Gecko) Version/26.0 Safari/605.1.15"

/* iOS: measured 2026-12-29 from a network that the bot gate refuses for
 * every other anonymous client, this one still answered OK with plain
 * adaptive URLs (no cipher, no n parameter) — but those URLs stop serving
 * after the first ~3-5 MB without a PO token (HTTP 403). It is here for the
 * diagnostic probe, signed in and out, not as a playback route. */
#define IT_IOS_VERSION "20.10.4"
#define IT_IOS_UA \
    "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like " \
    "Mac OS X;)"

typedef enum {
    IT_CLIENT_ANDROID = 0,
    IT_CLIENT_TV,
    IT_CLIENT_VISIONOS,
    IT_CLIENT_IOS,
    IT_CLIENT_TV_CURRENT  /* TVHTML5 at the current version, for player */
} it_client_t;

/* fields filter: trims list responses from ~2 MB to a few hundred KB.
 * ONLY fields that exist on ALL of search/next/browse — a single unknown
 * name makes the API reject the whole request with HTTP 400
 * ("Error expanding 'fields' parameter"). Verified live 2026-08-27. */
#define IT_LIST_FIELDS "contents,continuationContents"

static char g_last_error[96];

/* The TV app version player calls go out with: the TV page's, once read
 * (resolve_tv_signed_in), the fallback until then. */
static char g_tv_current_version[32] = IT_TV_CURRENT_VERSION;

/* YouTube answers a player request from an unknown visitor with
 * LOGIN_REQUIRED — even from a residential IP — but every InnerTube response
 * carries a fresh visitorData in its responseContext. Echoing that back as
 * X-Goog-Visitor-Id on the next call is what turns LOGIN_REQUIRED into OK
 * (measured 2026-08-28). One 860-byte rejection per app start is enough to
 * seed it; from then on it rides along on every call. */
static char g_visitor_data[768];
static char g_visitor_header[832];

/* Cheap scan instead of parsing what can be a two-megabyte response: the
 * field sits in responseContext near the top and its value is plain
 * base64url with no escapes to unpick. */
static void harvest_visitor_data(const char *body) {
    if (!body) return;
    static const char VD_KEY[] = "\"visitorData\":\"";
    const char *key = strstr(body, VD_KEY);
    if (!key) return;
    /* sizeof-1 = the literal's length, so this can never drift off by a
     * character the way a hand-counted offset did (it was 16 for a 15-char
     * key, which lopped the first character off every visitor id and got
     * every VISIONOS request answered with LOGIN_REQUIRED). */
    const char *value = key + (sizeof VD_KEY - 1);
    const char *end = strchr(value, '"');
    if (!end || end == value) return;
    size_t len = (size_t)(end - value);
    if (len >= sizeof g_visitor_data) return;
    if (memcmp(g_visitor_data, value, len) == 0 && g_visitor_data[len] == '\0')
        return; /* unchanged */
    memcpy(g_visitor_data, value, len);
    g_visitor_data[len] = '\0';
    snprintf(g_visitor_header, sizeof g_visitor_header,
             "X-Goog-Visitor-Id: %s", g_visitor_data);
    vt_log("api: visitor id acquired (%u chars, starts %.8s...)",
           (unsigned)len, g_visitor_data);
}

/* --- request diagnostics --------------------------------------------------
 *
 * Everything below exists so a log pulled off the console says exactly what
 * was asked of YouTube and what it answered, without a rebuild. Secrets stay
 * out of it: the OAuth bearer token is never written, and the visitor id only
 * by its first characters (enough to see that it changed). */

static unsigned g_req_seq;

/* json_string_value() is NULL for a missing field; newlib's printf copes,
 * but the log should say so in words. */
#define LOGSTR(s) ((s) ? (s) : "(none)")

static const char *client_label(it_client_t client) {
    switch (client) {
    case IT_CLIENT_TV: return "TVHTML5";
    case IT_CLIENT_VISIONOS: return "VISIONOS";
    case IT_CLIENT_IOS: return "IOS";
    case IT_CLIENT_TV_CURRENT: return "TVHTML5/current";
    default: return "ANDROID";
    }
}

static void log_request_header(unsigned req, const char *header) {
    static const char AUTH[] = "Authorization:";
    static const char VISITOR[] = "X-Goog-Visitor-Id:";
    if (strncmp(header, AUTH, sizeof AUTH - 1) == 0) {
        vt_log("req#%u   %s <bearer token hidden, %u chars>", req, AUTH,
               (unsigned)strlen(header));
    } else if (strncmp(header, VISITOR, sizeof VISITOR - 1) == 0) {
        const char *value = header + sizeof VISITOR - 1;
        while (*value == ' ') value++;
        vt_log("req#%u   %s %.8s... (%u chars)", req, VISITOR, value,
               (unsigned)strlen(value));
    } else {
        vt_log("req#%u   %s", req, header);
    }
}

/* Appends "name=count" pieces describing one formats array: how many entries,
 * how many carry a plain url (playable here), how many only a cipher (need
 * YouTube's JavaScript, which this app cannot run). */
static void describe_formats(json_t *formats, char *out, size_t cap) {
    int total = 0, plain = 0, ciphered = 0;
    char itags[160] = "";
    size_t used = 0;
    size_t i;
    json_t *f;
    json_array_foreach(formats, i, f) {
        total++;
        if (json_object_get(f, "url")) plain++;
        else if (json_object_get(f, "signatureCipher") ||
                 json_object_get(f, "cipher")) ciphered++;
        int itag = (int)json_integer_value(json_object_get(f, "itag"));
        if (used + 8 < sizeof itags) {
            int w = snprintf(itags + used, sizeof itags - used, "%s%d",
                             used ? "," : "", itag);
            if (w > 0) used += (size_t)w;
        }
    }
    snprintf(out, cap, "%d (url=%d cipher=%d) itags=[%s]", total, plain,
             ciphered, itags);
}

/* Breaks a /player answer down: YouTube's verdict in full, and what kinds of
 * stream it handed out. A response that gave this app nothing it can play
 * is also saved whole, one file per client, so the parts not logged here
 * can still be looked at. */
static void log_player_response(unsigned req, it_client_t client,
                                const char *data, size_t len) {
    json_error_t err;
    json_t *root = data ? json_loadb(data, len, 0, &err) : NULL;
    if (!root) {
        vt_log("req#%u player: response is not JSON (%s)", req,
               data ? err.text : "no body");
        if (data) vt_log_text("player raw", data, len, 2048);
        return;
    }

    char keys[384] = "";
    size_t used = 0;
    const char *key;
    json_t *value;
    json_object_foreach(root, key, value) {
        int w = snprintf(keys + used, sizeof keys - used, "%s%s",
                         used ? "," : "", key);
        if (w < 0 || (size_t)w >= sizeof keys - used) break;
        used += (size_t)w;
    }
    vt_log("req#%u player: top-level keys [%s]", req, keys);

    json_t *ps = json_object_get(root, "playabilityStatus");
    const char *status = json_string_value(json_object_get(ps, "status"));
    char *ps_text = ps ? json_dumps(ps, JSON_COMPACT) : NULL;
    char label[64];
    snprintf(label, sizeof label, "req#%u playabilityStatus", req);
    vt_log_text(label, ps_text, ps_text ? strlen(ps_text) : 0, 8192);
    free(ps_text);

    json_t *vd = json_object_get(root, "videoDetails");
    if (vd) {
        vt_log("req#%u videoDetails: id=%s len=%ss live=%d liveContent=%d "
               "private=%d title=\"%.80s\"",
               req, LOGSTR(json_string_value(json_object_get(vd, "videoId"))),
               LOGSTR(json_string_value(json_object_get(vd, "lengthSeconds"))),
               json_is_true(json_object_get(vd, "isLive")),
               json_is_true(json_object_get(vd, "isLiveContent")),
               json_is_true(json_object_get(vd, "isPrivate")),
               LOGSTR(json_string_value(json_object_get(vd, "title"))));
    } else {
        vt_log("req#%u videoDetails: (none)", req);
    }

    json_t *sd = json_object_get(root, "streamingData");
    int playable = 0;
    /* Any stream link at all, playable here or not. Stream URLs carry the
     * console's public IP address, so a response that has any is never
     * saved to disk whole. */
    int has_links = 0;
    if (sd) {
        char progressive[224], adaptive[224];
        describe_formats(json_object_get(sd, "formats"), progressive,
                         sizeof progressive);
        describe_formats(json_object_get(sd, "adaptiveFormats"), adaptive,
                         sizeof adaptive);
        const char *hls =
            json_string_value(json_object_get(sd, "hlsManifestUrl"));
        vt_log("req#%u streamingData: expires=%ss hls=%d dash=%d sabr=%d",
               req,
               LOGSTR(json_string_value(
                   json_object_get(sd, "expiresInSeconds"))),
               hls != NULL, json_object_get(sd, "dashManifestUrl") != NULL,
               json_object_get(sd, "serverAbrStreamingUrl") != NULL);
        vt_log("req#%u   formats: %s", req, progressive);
        vt_log("req#%u   adaptiveFormats: %s", req, adaptive);
        playable = hls != NULL;
        size_t i;
        json_t *f;
        json_array_foreach(json_object_get(sd, "formats"), i, f)
            if (json_object_get(f, "url")) playable = 1;
        has_links = playable;
        json_array_foreach(json_object_get(sd, "adaptiveFormats"), i, f)
            if (json_object_get(f, "url")) has_links = 1;
    } else {
        vt_log("req#%u streamingData: (none)", req);
    }

    json_t *rc = json_object_get(root, "responseContext");
    const char *vdata = json_string_value(json_object_get(rc, "visitorData"));
    vt_log("req#%u responseContext: visitorData=%s%.8s%s (%u chars)", req,
           vdata ? "" : "(none)", vdata ? vdata : "", vdata ? "..." : "",
           vdata ? (unsigned)strlen(vdata) : 0u);

    vt_log("req#%u player verdict: client=%s status=%s playable_here=%d", req,
           client_label(client), status ? status : "(none)", playable);
    if (!has_links) {
        char name[64];
        snprintf(name, sizeof name, "last_player_fail_%s.json",
                 client == IT_CLIENT_VISIONOS ? "visionos"
                 : client == IT_CLIENT_TV ? "tv"
                 : client == IT_CLIENT_TV_CURRENT ? "tv_current"
                 : client == IT_CLIENT_IOS ? "ios" : "android");
        vt_log_save(name, data, len);
    }
    json_decref(root);
}

const char *yt_last_error(void) {
    return g_last_error;
}

static unsigned out_len(const http_buf_t *buf) {
    return buf ? (unsigned)buf->len : 0u;
}

static json_t *client_context(it_client_t client) {
    if (client == IT_CLIENT_VISIONOS)
        /* Field-for-field what yt-dlp sends for this client (userAgent inside
         * the context, timeZone/utcOffsetMinutes present): a bare context is
         * likelier to be waved into LOGIN_REQUIRED when this IP has been busy,
         * a complete one passes. */
        return json_pack("{s:{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:i}}",
            "client",
            "clientName", "VISIONOS",
            "clientVersion", IT_VISION_VERSION,
            "deviceMake", "Apple",
            "deviceModel", "RealityDevice17,1",
            "userAgent", IT_VISION_UA,
            "osName", "visionOS",
            "osVersion", "26.5.23O471",
            "hl", yt_region_hl(),
            "gl", yt_region_gl(),
            "timeZone", "UTC",
            "utcOffsetMinutes", 0);
    if (client == IT_CLIENT_IOS)
        return json_pack("{s:{s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s,s:s}}",
            "client",
            "clientName", "IOS",
            "clientVersion", IT_IOS_VERSION,
            "deviceMake", "Apple",
            "deviceModel", "iPhone16,2",
            "userAgent", IT_IOS_UA,
            "osName", "iPhone",
            "osVersion", "18.3.2.22D82",
            "hl", yt_region_hl(),
            "gl", yt_region_gl());
    if (client == IT_CLIENT_TV_CURRENT)
        return json_pack("{s:{s:s,s:s,s:s,s:s,s:s}}",
            "client",
            "clientName", "TVHTML5",
            "clientVersion", g_tv_current_version,
            "userAgent", IT_TV_CURRENT_UA,
            "hl", yt_region_hl(),
            "gl", yt_region_gl());
    if (client == IT_CLIENT_TV)
        return json_pack("{s:{s:s,s:s,s:s,s:s}}",
            "client",
            "clientName", "TVHTML5",
            "clientVersion", IT_TV_VERSION,
            "hl", yt_region_hl(),
            "gl", yt_region_gl());
    return json_pack("{s:{s:s,s:s,s:i,s:s,s:s,s:s,s:s,s:s}}",
        "client",
        "clientName", IT_CLIENT_NAME,
        "clientVersion", IT_CLIENT_VERSION,
        "androidSdkVersion", 30,
        "userAgent", IT_UA,
        "osName", "Android",
        "osVersion", "11",
        "hl", yt_region_hl(),
        "gl", yt_region_gl());
}

/* POST an InnerTube endpoint. body_extra is adopted (reference stolen).
 * with_auth attaches the OAuth token — only for personalized endpoints;
 * anonymous endpoints stay anonymous so playback never depends on a
 * possibly-stale token. */
static int it_call(const char *endpoint, const char *fields,
                   json_t *body_extra, int with_auth, it_client_t client,
                   volatile int *cancel, http_buf_t *out) {
    json_t *body = body_extra ? body_extra : json_object();
    json_object_set_new(body, "context", client_context(client));
    char *payload = json_dumps(body, JSON_COMPACT);
    json_decref(body);
    if (!payload) return -1;

    const char *base = client == IT_CLIENT_VISIONOS ? IT_WEB_BASE : IT_BASE;
    char url[512];
    if (fields && fields[0]) {
        char *escaped = http_escape(fields);
        snprintf(url, sizeof url, "%s%s?prettyPrint=false&fields=%s",
                 base, endpoint, escaped ? escaped : "");
        free(escaped);
    } else {
        snprintf(url, sizeof url, "%s%s?prettyPrint=false", base, endpoint);
    }

    const char *headers[8];
    char tv_version_header[64];
    int n = 0;
    if (client == IT_CLIENT_TV) {
        headers[n++] = "X-Youtube-Client-Name: 7";
        headers[n++] = "X-Youtube-Client-Version: " IT_TV_VERSION;
        headers[n++] = "User-Agent: " IT_TV_UA;
    } else if (client == IT_CLIENT_VISIONOS) {
        headers[n++] = "X-Youtube-Client-Name: 101";
        headers[n++] = "X-Youtube-Client-Version: " IT_VISION_VERSION;
        headers[n++] = "User-Agent: " IT_VISION_UA;
        headers[n++] = "Origin: https://www.youtube.com";
        if (g_visitor_header[0]) headers[n++] = g_visitor_header;
    } else if (client == IT_CLIENT_TV_CURRENT) {
        headers[n++] = "X-Youtube-Client-Name: 7";
        snprintf(tv_version_header, sizeof tv_version_header,
                 "X-Youtube-Client-Version: %s", g_tv_current_version);
        headers[n++] = tv_version_header;
        headers[n++] = "User-Agent: " IT_TV_CURRENT_UA;
    } else if (client == IT_CLIENT_IOS) {
        headers[n++] = "X-Youtube-Client-Name: 5";
        headers[n++] = "X-Youtube-Client-Version: " IT_IOS_VERSION;
        headers[n++] = "User-Agent: " IT_IOS_UA;
        if (g_visitor_header[0]) headers[n++] = g_visitor_header;
    } else {
        headers[n++] = "X-Youtube-Client-Name: " IT_CLIENT_NAME_ID;
        headers[n++] = "X-Youtube-Client-Version: " IT_CLIENT_VERSION;
        /* The android player call is the one that hits the "Sign in to
         * confirm you're not a bot" gate first, and it used to go out with no
         * visitor id at all, even when one had already been harvested from
         * the home feed. The id is what gets a player request past that gate
         * (see g_visitor_data), so it rides along here too. */
        if (g_visitor_header[0]) headers[n++] = g_visitor_header;
    }
    const char *auth = NULL;
    if (with_auth && yt_oauth_logged_in()) {
        auth = yt_oauth_authorization(cancel);
        /* Still signed in but no usable token: the refresh failed (or was
         * cancelled). Sending the personalised request anonymously instead
         * answered with an empty shell that the caller then presented as
         * "no subscriptions" under a signed-in top bar; a network error is
         * what happened, so report that. */
        if (!auth && yt_oauth_logged_in()) {
            vt_log("api %s: no access token, not sending anonymously",
                   endpoint);
            snprintf(g_last_error, sizeof g_last_error, "%s",
                     vt_str(S_ERR_AUTH_REFRESH));
            free(payload);
            return -1;
        }
    }
    if (auth) headers[n++] = auth;
    headers[n] = NULL;

    /* The request as sent, minus secrets (see log_request_header). */
    unsigned req = __sync_add_and_fetch(&g_req_seq, 1);
    vt_log("req#%u >>> %s %s (signed_in=%d auth_sent=%d visitor=%d)", req,
           client_label(client), endpoint, yt_oauth_logged_in(), auth != NULL,
           g_visitor_header[0] != 0);
    vt_log("req#%u   POST %s", req, url);
    if (client == IT_CLIENT_ANDROID)
        vt_log("req#%u   User-Agent: %s (client default)", req, IT_UA);
    for (int h = 0; h < n; h++) log_request_header(req, headers[h]);
    char label[48];
    snprintf(label, sizeof label, "req#%u   body", req);
    vt_log_text(label, payload, strlen(payload), 4096);

    unsigned long long started = vt_log_ms();
    long status = 0;
    int ret = http_post(url, "application/json", payload, strlen(payload),
                        headers, cancel, out, &status);
    unsigned long long took = vt_log_ms() - started;
    free(payload);
    if (ret < 0) {
        vt_log("req#%u <<< transport error %d (%s) after %llu ms%s", req, ret,
               http_error_string(ret), took,
               cancel && *cancel ? " [cancelled]" : "");
        snprintf(g_last_error, sizeof g_last_error, vt_str(S_ERR_TRANSPORT),
                 ret);
        return ret;
    }
    vt_log("req#%u <<< HTTP %ld, %u bytes, %llu ms", req, status, out_len(out),
           took);
    if (status != 200) {
        snprintf(label, sizeof label, "req#%u   error body", req);
        vt_log_text(label, out ? out->data : NULL, out_len(out), 8192);
        snprintf(g_last_error, sizeof g_last_error, vt_str(S_ERR_HTTP), status);
        return -1;
    }
    if (out) harvest_visitor_data(out->data);
    if (out && strcmp(endpoint, "player") == 0)
        log_player_response(req, client, out->data, out->len);
    g_last_error[0] = '\0';
    return 0;
}

static int it_list_call(const char *endpoint, json_t *body, int with_auth,
                        it_client_t client, volatile int *cancel,
                        yt_video_list_t *out) {
    http_buf_t buf = {0};
    int ret = it_call(endpoint, IT_LIST_FIELDS, body, with_auth, client,
                      cancel, &buf);
    if (ret == 0) {
        int count = yt_parse_video_list(buf.data, buf.len, out);
        vt_log("parse %s: %d videos, continuation=%d", endpoint, count,
               out->continuation[0] != '\0');
        if (count == 0)
            snprintf(g_last_error, sizeof g_last_error,
                     vt_str(S_ERR_EMPTY_RESPONSE), (unsigned)buf.len);
        ret = count >= 0 ? 0 : -1;
    }
    http_buf_free(&buf);
    return ret;
}

int yt_search(const char *query, volatile int *cancel, yt_video_list_t *out,
              yt_channel_list_t *out_channels) {
    /* Not it_list_call(): the search response carries channel results next to
     * the videos and both are pulled out of one parsed tree. IT_LIST_FIELDS
     * keeps them — every channel item lives under
     * contents.sectionListRenderer.contents[...] (verified live 2026-08-28).
     * It does strip frameworkUpdates, i.e. the live subscribed flag; that is
     * intentional. This call is anonymous, so the flag would read false for
     * every channel anyway, and asking for frameworkUpdates in the shared
     * fields filter inflates /next by ~1.5 MB. Whether the user subscribes to
     * a result is answered from the FEchannels list instead. */
    http_buf_t buf = {0};
    int ret = it_call("search", IT_LIST_FIELDS,
                      json_pack("{s:s}", "query", query), 0,
                      IT_CLIENT_ANDROID, cancel, &buf);
    if (ret == 0) {
        int count = yt_parse_search(buf.data, buf.len, out, out_channels);
        int channels = out_channels ? out_channels->count : 0;
        vt_log("parse search: %d videos, %d channels, continuation=%d", count,
               channels, out->continuation[0] != '\0');
        if (count == 0 && channels == 0)
            snprintf(g_last_error, sizeof g_last_error,
                     vt_str(S_ERR_EMPTY_RESPONSE), (unsigned)buf.len);
        ret = count >= 0 ? 0 : -1;
    }
    http_buf_free(&buf);
    return ret;
}

int yt_continue(const char *continuation, volatile int *cancel,
                yt_video_list_t *out) {
    return it_list_call("search",
                        json_pack("{s:s}", "continuation", continuation), 0,
                        IT_CLIENT_ANDROID, cancel, out);
}

int yt_related(const char *video_id, volatile int *cancel,
               yt_video_list_t *out) {
    return it_list_call("next", json_pack("{s:s}", "videoId", video_id), 0,
                        IT_CLIENT_ANDROID, cancel, out);
}

int yt_home_feed(volatile int *cancel, yt_video_list_t *out) {
    /* Two different feeds behind one call.
     *
     * Signed in, the TV client with the OAuth token returns the account's own
     * recommendations. Signed out it returns nothing usable: an anonymous
     * TVHTML5 browse answers with a ~2 KB shell holding a search bar and no
     * videos, and the android client answers with the consent/onboarding flow
     * instead of a feed — measured 2026-08-30, identical for gl=DE and gl=US
     * and unaffected by the usual consent cookies.
     *
     * VISIONOS is the one client that serves a real anonymous feed: ~75
     * videos as compactVideoRenderer, which the parser already handles. It
     * works for the same reason the HLS resolve does — www.youtube.com with
     * an Origin header and the harvested visitor id, rather than the bare
     * googleapis host that flips to LOGIN_REQUIRED. Its continuation token
     * is over 4 KB and does not fit YT_CONTINUATION_MAX, so the parser drops
     * it (see set_continuation) and this stays one page of ~60 rows — which
     * is what the Start tab shows anyway, since only search loads more.
     *
     * The anonymous call doubles as the fallback for a signed-in session
     * whose TV browse comes back empty, which is what a revoked or
     * reputation-gated token looks like from here. */
    if (yt_oauth_logged_in()) {
        int ret = it_list_call("browse",
                               json_pack("{s:s}", "browseId", "FEwhat_to_watch"),
                               1, IT_CLIENT_TV, cancel, out);
        if (ret == 0 && out->count > 0) return 0;
        if (cancel && *cancel) return ret;
        vt_log("home: tv feed empty (ret=%d), retrying anonymously", ret);
    }
    return it_list_call("browse",
                        json_pack("{s:s}", "browseId", "FEwhat_to_watch"), 0,
                        IT_CLIENT_VISIONOS, cancel, out);
}

int yt_subscriptions_feed(volatile int *cancel, yt_video_list_t *out) {
    if (!yt_oauth_logged_in()) return -2;
    /* The TV context matches the OAuth token; the android context is kept
     * as a fallback in case the TV path regresses. */
    int ret = it_list_call("browse",
                           json_pack("{s:s}", "browseId", "FEsubscriptions"),
                           1, IT_CLIENT_TV, cancel, out);
    /* Sorted explicitly: the stable sort is a no-op when YouTube already
     * returns the feed newest-first, and a real fix when the TV surface
     * groups it by channel or by shelf instead. */
    if (ret == 0 && out->count > 0) {
        yt_sort_newest_first(out);
        return 0;
    }
    vt_log("subs via tv client failed, trying android");
    ret = it_list_call("browse",
                       json_pack("{s:s}", "browseId", "FEsubscriptions"), 1,
                       IT_CLIENT_ANDROID, cancel, out);
    if (ret == 0) yt_sort_newest_first(out);
    return ret;
}

int yt_channel_list(volatile int *cancel, yt_channel_list_t *out) {
    if (!yt_oauth_logged_in()) return -2;
    http_buf_t buf = {0};
    int ret = it_call("browse", IT_LIST_FIELDS,
                      json_pack("{s:s}", "browseId", "FEchannels"), 1,
                      IT_CLIENT_TV, cancel, &buf);
    if (ret == 0) {
        int count = yt_parse_channel_list(buf.data, buf.len, out);
        /* Avatar count included so a blank-square report can be told apart
         * without a rebuild: "N channels, 0 with avatar" means extraction
         * broke, "N with avatar" plus blank squares means fetch or decode. */
        int with_avatar = 0;
        for (int i = 0; i < count; i++)
            if (out->items[i].avatar_url[0]) with_avatar++;
        vt_log("parse FEchannels: %d channels, %d with avatar", count,
               with_avatar);
        if (count == 0)
            snprintf(g_last_error, sizeof g_last_error,
                     vt_str(S_ERR_EMPTY_RESPONSE), (unsigned)buf.len);
        ret = count >= 0 ? 0 : -1;
    }
    http_buf_free(&buf);
    return ret;
}

int yt_channel_videos(const char *channel_id, volatile int *cancel,
                      yt_video_list_t *out, char *channel_title,
                      size_t channel_title_cap) {
    /* Browse the channel's *uploads playlist* ("UU" + the channel id's
     * suffix), not the channel itself. browseId=UC... returns the curated
     * channel home surface — featured playlists, "Beliebte Videos" (ordered
     * by view count), Shorts, past live streams — in editorial order, and
     * TVHTML5 ignores the Videos-tab "params" entirely (verified live
     * 2026-08-28: byte-for-byte the same 12-shelf response with and without
     * them). Collecting tiles in document order therefore produced the mix of
     * old and new the user reported, and the YT_LIST_MAX cap was reached
     * before the uploads shelf was ever visited. The uploads playlist is
     * strictly newest-first. */
    if (strncmp(channel_id, "UC", 2) != 0) return -1;
    char browse_id[YT_CHANNEL_ID_LEN + 4];
    snprintf(browse_id, sizeof browse_id, "VLUU%s", channel_id + 2);
    http_buf_t buf = {0};
    json_t *body = json_pack("{s:s}", "browseId", browse_id);
    int ret = it_call("browse", IT_LIST_FIELDS, body, 0, IT_CLIENT_TV, cancel,
                      &buf);
    if (ret == 0) {
        /* A playlist surface carries no channel header, so channel_title
         * stays empty and list_screen.c keeps the name it already has from
         * the subscriptions list. */
        int count = yt_parse_channel_page(buf.data, buf.len, out,
                                          channel_title, channel_title_cap);
        yt_sort_newest_first(out);
        vt_log("parse channel uploads: %d videos", count);
        ret = count >= 0 ? 0 : -1;
    }
    http_buf_free(&buf);
    return ret;
}

/* {"actions":[{"updateSubscribeButtonAction":{"subscribed":true,
 *              "channelId":"UC..."}}], ...} — the new state as YouTube sees
 * it. Returns 1/0, or -1 when the reply carried no such action. A reply
 * without it is NOT a failure: both reference clients ignore this body
 * entirely and treat HTTP 200 as the success signal. */
static int subscribe_echoed_state(const char *json, size_t len) {
    if (!json || !len) return -1;
    json_error_t err;
    json_t *root = json_loadb(json, len, 0, &err);
    if (!root) return -1;
    int state = -1;
    json_t *actions = json_object_get(root, "actions");
    size_t i;
    json_t *action;
    json_array_foreach(actions, i, action) {
        json_t *upd = json_object_get(action, "updateSubscribeButtonAction");
        if (upd) {
            state = json_is_true(json_object_get(upd, "subscribed")) ? 1 : 0;
            break;
        }
    }
    json_decref(root);
    return state;
}

/* Write to the account: subscribe to / unsubscribe from one channel.
 *
 * InnerTube accepts the plain OAuth Bearer token this app already holds for
 * these endpoints — no browser cookies and no SAPISIDHASH signature.
 * Verified against two independent clients built on the same "YouTube on TV"
 * device flow: SmartTube/MediaServiceCore ships the byte-identical client id
 * and secret from oauth.c and its captured request is Bearer + a TVHTML5
 * context + {"channelIds":[...]}; YouTube.js sets "Authorization: Bearer"
 * for every InnerTube request and offers SAPISIDHASH only as the cookie
 * alternative.
 *
 * The TV context is mandatory, not a preference — the android context has no
 * valid session for this token (see the note at the top of this file).
 *
 * "params" carries notification defaults and is channel-independent: these
 * two constants decode to six protobuf flag bytes with no channel id inside,
 * and YouTube.js sends exactly them for every channel. */
int yt_subscribe(const char *channel_id, int subscribe, volatile int *cancel) {
    if (!yt_oauth_logged_in()) return -2;
    if (strncmp(channel_id, "UC", 2) != 0) return -1;
    json_t *body = json_pack("{s:[s],s:s}",
                             "channelIds", channel_id,
                             "params", subscribe ? "EgIIAhgA" : "CgIIAhgA");
    http_buf_t buf = {0};
    /* fields=NULL: IT_LIST_FIELDS names contents/continuationContents, and a
     * fields name that does not exist on the response makes YouTube reject
     * the whole request with HTTP 400. */
    int ret = it_call(subscribe ? "subscription/subscribe"
                                : "subscription/unsubscribe",
                      NULL, body, 1, IT_CLIENT_TV, cancel, &buf);
    if (ret == 0)
        vt_log("subscribe %s %s: echoed state %d", channel_id,
               subscribe ? "on" : "off",
               subscribe_echoed_state(buf.data, buf.len));
    http_buf_free(&buf);
    return ret;
}

/* One VISIONOS player request for the HLS manifest. Returns 0 with url_out
 * filled, 1 when YouTube answered without a manifest (*login_required says
 * whether that answer was the LOGIN_REQUIRED gate), <0 from it_call on a
 * transport or HTTP failure. */
static int hls_attempt(const char *video_id, int with_auth,
                       volatile int *cancel, char *url_out, size_t url_cap,
                       int *login_required, const char *what) {
    *login_required = 0;
    json_t *body = json_pack(
        "{s:s,s:b,s:b,s:{s:{s:s}}}",
        "videoId", video_id,
        "contentCheckOk", 1,
        "racyCheckOk", 1,
        "playbackContext", "contentPlaybackContext",
        "html5Preference", "HTML5_PREF_WANTS");
    http_buf_t buf = {0};
    int ret = it_call("player", NULL, body, with_auth, IT_CLIENT_VISIONOS,
                      cancel, &buf);
    if (ret < 0) {
        http_buf_free(&buf);
        return ret;
    }
    json_error_t err;
    json_t *root = buf.data ? json_loads(buf.data, 0, &err) : NULL;
    const char *manifest = json_string_value(json_object_get(
        json_object_get(root, "streamingData"), "hlsManifestUrl"));
    const char *status = json_string_value(json_object_get(
        json_object_get(root, "playabilityStatus"), "status"));
    ret = 1;
    if (manifest && manifest[0]) {
        snprintf(url_out, url_cap, "%s", manifest);
        vt_log("hls %s: manifest ready (%s)", video_id, what);
        ret = 0;
    } else {
        vt_log("hls %s: no manifest, playability=%s (%s, resp=%u B)",
               video_id, status ? status : "?", what, out_len(&buf));
        *login_required = status && strcmp(status, "LOGIN_REQUIRED") == 0;
        /* YouTube's own words first ("Dieses Video ist privat", "Sign in to
         * confirm your age"), the status enum only as a fallback: the enum
         * is what the viewer used to see. */
        const char *why = json_string_value(json_object_get(
            json_object_get(root, "playabilityStatus"), "reason"));
        if (why && why[0])
            snprintf(g_last_error, sizeof g_last_error, "%s", why);
        else
            snprintf(g_last_error, sizeof g_last_error, "HLS: %s",
                     status ? status : vt_str(S_ERR_NO_STREAM_DATA));
    }
    if (root) json_decref(root);
    http_buf_free(&buf);
    return ret;
}

int yt_hls_manifest(const char *video_id, volatile int *cancel,
                    char *url_out, size_t url_cap) {
    if (!video_id || !url_out || url_cap == 0) return -1;
    url_out[0] = '\0';
    int login_required = 0;

    /* Retry exists only to seed the visitor id, and only when we start
     * without one: the very first player request a fresh process makes comes
     * back LOGIN_REQUIRED but carries the visitorData that it_call() latches
     * onto, so a second request with it attached goes through. Once a visitor
     * id already exists — and one usually does, since the direct-stream
     * resolve runs first and sets it — a LOGIN_REQUIRED is the datacenter/
     * reputation gate answering, not a missing id, and firing an identical
     * second request only pushes this IP further into that gate (measured
     * 2026-08-28: bursts of player calls flip VISIONOS to LOGIN_REQUIRED for
     * ~tens of seconds; a single call per video rides under it). So attempt
     * twice only when seeding, once otherwise. */
    int had_visitor = g_visitor_header[0] != 0;
    int attempts = had_visitor ? 1 : 2;
    for (int attempt = 0; attempt < attempts; attempt++) {
        char what[32];
        snprintf(what, sizeof what, "anonymous, attempt %d/%d", attempt + 1,
                 attempts);
        int ret = hls_attempt(video_id, 0, cancel, url_out, url_cap,
                              &login_required, what);
        if (ret == 0) return 0;
        if (ret < 0) return ret;
        if (cancel && *cancel) return -1;
        /* Only a first, seeding attempt is worth repeating; if it still did
         * not produce a visitor id, there is nothing new to send. */
        if (!g_visitor_header[0]) break;
    }

    /* No signed-in retry here: VISIONOS answers the TV device token with
     * HTTP 400 INVALID_ARGUMENT (measured 2026-12-29, every time). */
    (void)login_required;
    return -1;
}

/* Whether a stream URL still carries an n parameter. */
static int url_carries_n(const char *url) {
    const char *q = strchr(url, '?');
    for (const char *p = q; p; p = strchr(p + 1, '&'))
        if (p[1] == 'n' && p[2] == '=') return 1;
    return 0;
}

/* The value of a URL's n parameter ("" if none), cut to cap. */
static void url_n_value(const char *url, char *out, size_t cap) {
    out[0] = '\0';
    const char *q = strchr(url, '?');
    for (const char *p = q; p; p = strchr(p + 1, '&')) {
        if (p[1] != 'n' || p[2] != '=') continue;
        const char *v = p + 3;
        size_t n = strcspn(v, "&");
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = '\0';
        return;
    }
}

/* --- SABR -----------------------------------------------------------------
 * The TV client's HD formats come without URLs: they are served only over
 * SABR, YouTube's streaming protocol (media/sabr.c). What a session needs
 * is read from the same player response the 360p link came in. */

static pthread_mutex_t g_sabr_lock = PTHREAD_MUTEX_INITIALIZER;
static yt_sabr_t *g_sabr;   /* the latest video's, NULL if it had none */

static int b64_value(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

/* Standard or URL-safe base64, padding optional. Returns the length, <0 if
 * it does not fit or is not base64. */
static int b64_decode(const char *in, unsigned char *out, int cap) {
    int n = 0, bits = 0;
    unsigned acc = 0;
    for (; *in && *in != '='; in++) {
        int v = b64_value((unsigned char)*in);
        if (v < 0) return -1;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n >= cap) return -1;
            out[n++] = (unsigned char)(acc >> bits);
        }
    }
    return n;
}

static unsigned long long json_ull(json_t *obj, const char *key) {
    json_t *v = json_object_get(obj, key);
    if (json_is_string(v)) return strtoull(json_string_value(v), NULL, 10);
    if (json_is_integer(v)) return (unsigned long long)json_integer_value(v);
    return 0;
}

static void sabr_format(json_t *f, yt_sabr_format_t *out) {
    memset(out, 0, sizeof *out);
    out->itag = (int)json_integer_value(json_object_get(f, "itag"));
    out->width = (int)json_integer_value(json_object_get(f, "width"));
    out->height = (int)json_integer_value(json_object_get(f, "height"));
    out->fps = (int)json_integer_value(json_object_get(f, "fps"));
    out->last_modified = json_ull(f, "lastModified");
    out->content_length = (long long)json_ull(f, "contentLength");
    const char *x = json_string_value(json_object_get(f, "xtags"));
    if (x) snprintf(out->xtags, sizeof out->xtags, "%s", x);
}

/* Video candidates rank 30 fps and below over higher rates (twice the bits
 * for little gain on this screen, see vt_hls_pick), then by height. */
static int sabr_video_rank(const yt_sabr_format_t *f) {
    return (f->fps <= 30 ? 10000 : 0) + f->height;
}

/* A heap copy of the SABR description in a player response, or NULL when it
 * has none the console can play. */
static yt_sabr_t *sabr_from_player(const char *text, size_t len,
                                   const char *video_id) {
    json_error_t err;
    json_t *root = json_loadb(text, len, 0, &err);
    if (!root) return NULL;
    yt_sabr_t *s = NULL;
    json_t *sd = json_object_get(root, "streamingData");
    const char *url = json_string_value(
        json_object_get(sd, "serverAbrStreamingUrl"));
    json_t *mcc = json_object_get(json_object_get(root, "playerConfig"),
                                  "mediaCommonConfig");
    const char *cfg = json_string_value(json_object_get(
        json_object_get(mcc, "mediaUstreamerRequestConfig"),
        "videoPlaybackUstreamerConfig"));
    json_t *formats = json_object_get(sd, "adaptiveFormats");
    if (!url || !cfg || !json_is_array(formats) ||
        strlen(url) >= YT_URL_MAX) {
        vt_log("sabr %s: not offered (url=%d config=%d formats=%d)", video_id,
               url != NULL, cfg != NULL, json_is_array(formats));
        goto done;
    }
    s = calloc(1, sizeof *s);
    if (!s) goto done;
    snprintf(s->video_id, sizeof s->video_id, "%s", video_id);
    snprintf(s->url, sizeof s->url, "%s", url);
    s->config_len = b64_decode(cfg, s->config, sizeof s->config);
    s->client_name = 7;
    snprintf(s->client_version, sizeof s->client_version, "%s",
             g_tv_current_version);
    int have_audio = 0, audio_rank = -1;
    size_t i;
    json_t *f;
    json_array_foreach(formats, i, f) {
        const char *mime = json_string_value(json_object_get(f, "mimeType"));
        if (!mime) continue;
        if (!s->duration_ms)
            s->duration_ms = (int)json_ull(f, "approxDurationMs");
        if (strncmp(mime, "video/mp4", 9) == 0 && strstr(mime, "avc1")) {
            yt_sabr_format_t v;
            sabr_format(f, &v);
            if (v.height <= 0 || v.height > 720) continue;
            /* Insert by rank, one per height. */
            int dup = 0;
            for (int k = 0; k < s->video_count; k++)
                if (s->video[k].height == v.height &&
                    sabr_video_rank(&s->video[k]) >= sabr_video_rank(&v))
                    dup = 1;
            if (dup) continue;
            int at = s->video_count;
            while (at > 0 &&
                   sabr_video_rank(&s->video[at - 1]) < sabr_video_rank(&v))
                at--;
            if (at >= YT_SABR_VIDEO_MAX) continue;
            int last = s->video_count < YT_SABR_VIDEO_MAX ? s->video_count
                                                         : YT_SABR_VIDEO_MAX - 1;
            for (int k = last; k > at; k--) s->video[k] = s->video[k - 1];
            s->video[at] = v;
            if (s->video_count < YT_SABR_VIDEO_MAX) s->video_count++;
        } else if (strncmp(mime, "audio/mp4", 9) == 0 &&
                   strstr(mime, "mp4a.40.2")) {
            /* AAC-LC, 140 first; never the dynamic-range-compressed copy;
             * the default track of a dubbed video over its other
             * languages. */
            if (json_is_true(json_object_get(f, "isDrc"))) continue;
            json_t *track = json_object_get(f, "audioTrack");
            int is_default = !track ||
                json_is_true(json_object_get(track, "audioIsDefault"));
            int itag = (int)json_integer_value(json_object_get(f, "itag"));
            int rank = (is_default ? 2 : 0) + (itag == 140 ? 1 : 0);
            if (rank > audio_rank) {
                sabr_format(f, &s->audio);
                audio_rank = rank;
                have_audio = 1;
            }
        }
    }
    if (s->config_len <= 0 || s->video_count == 0 || !have_audio) {
        vt_log("sabr %s: nothing playable (config %d B, %d video, audio=%d)",
               video_id, s->config_len, s->video_count, have_audio);
        free(s);
        s = NULL;
        goto done;
    }
    vt_log("sabr %s: offered, video itag %d %dx%d@%d (+%d lower), audio itag "
           "%d, config %d B", video_id, s->video[0].itag, s->video[0].width,
           s->video[0].height, s->video[0].fps, s->video_count - 1,
           s->audio.itag, s->config_len);
done:
    json_decref(root);
    return s;
}

static void sabr_store(yt_sabr_t *s) {
    pthread_mutex_lock(&g_sabr_lock);
    free(g_sabr);
    g_sabr = s;
    pthread_mutex_unlock(&g_sabr_lock);
}

int yt_sabr_get(const char *video_id, yt_sabr_t *out) {
    int ret = -1;
    pthread_mutex_lock(&g_sabr_lock);
    if (g_sabr && video_id && strcmp(g_sabr->video_id, video_id) == 0) {
        *out = *g_sabr;
        ret = 0;
    }
    pthread_mutex_unlock(&g_sabr_lock);
    return ret;
}

void yt_prepare_playback(void) {
    if (!yt_oauth_logged_in()) return;
    yt_tvplayer_t tv;
    memset(&tv, 0, sizeof tv);
    unsigned long long t0 = vt_log_ms();
    if (yt_tvplayer_get(&tv, NULL) < 0 || !tv.have_js) {
        vt_log("prepare: no TV player script, the first video loads it");
        return;
    }
    snprintf(g_tv_current_version, sizeof g_tv_current_version, "%s",
             tv.client_version);
    int r = yt_jsn_prepare(tv.js_path, tv.player_id);
    vt_log("prepare: player %s %s in %llu ms", tv.player_id,
           r == 0 ? "ready" : "FAILED", vt_log_ms() - t0);
}

/* Signed in: the TV client at the current TV app version, with the current
 * player's signatureTimestamp. Measured 2026-12-29 on the console's network,
 * where ANDROID, IOS and VISIONOS all got "Sign in to confirm you're not a
 * bot": this was the one request answered OK. Its progressive link carries
 * an n challenge, solved with the same player (jsn.c); a link left unsolved
 * is refused by googlevideo with 403, so it is dropped rather than tried.
 * 0 with formats on success; <0 or no formats sends the caller on to the
 * other clients. */
static int resolve_tv_signed_in(const char *video_id, volatile int *cancel,
                                yt_stream_t *out) {
    yt_tvplayer_t tv;
    memset(&tv, 0, sizeof tv);
    if (yt_tvplayer_get(&tv, cancel) == 0 && tv.client_version[0])
        snprintf(g_tv_current_version, sizeof g_tv_current_version, "%s",
                 tv.client_version);
    if (cancel && *cancel) return -1;
    vt_log("resolve %s: signed-in TV route (client %s, player %s, sts=%d, "
           "script=%d)", video_id, g_tv_current_version,
           tv.player_id[0] ? tv.player_id : "?", tv.sts, tv.have_js);

    json_t *body = json_pack("{s:s,s:b,s:b}", "videoId", video_id,
                             "contentCheckOk", 1, "racyCheckOk", 1);
    if (tv.sts > 0)
        json_object_set_new(body, "playbackContext",
            json_pack("{s:{s:i}}", "contentPlaybackContext",
                      "signatureTimestamp", tv.sts));
    http_buf_t buf = {0};
    int ret = it_call("player", NULL, body, 1, IT_CLIENT_TV_CURRENT, cancel,
                      &buf);
    if (ret == 0) ret = yt_parse_player(buf.data, buf.len, out);
    yt_sabr_t *sabr = NULL;
    if (ret == 0 && !out->is_live && out->format_count > 0)
        sabr = sabr_from_player(buf.data, buf.len, video_id);
    http_buf_free(&buf);
    sabr_store(NULL);
    if (ret < 0 || (cancel && *cancel) || out->is_live ||
        out->format_count == 0) {
        free(sabr);
        return ret < 0 || (cancel && *cancel) ? -1 : 0;
    }

    /* The links with a challenge, and each one's n before solving: the
     * solver leaves a link it could not solve exactly as it was, so an
     * unchanged n means unsolved. */
    char *urls[YT_FORMATS_MAX + 1];
    int slot[YT_FORMATS_MAX + 1];
    char before[YT_FORMATS_MAX + 1][96];
    int with_n = 0;
    for (int i = 0; i < out->format_count; i++) {
        if (!url_carries_n(out->formats[i].url)) continue;
        url_n_value(out->formats[i].url, before[with_n], sizeof before[0]);
        slot[with_n] = i;
        urls[with_n++] = out->formats[i].url;
    }
    int sabr_at = -1;
    if (sabr && url_carries_n(sabr->url)) {
        url_n_value(sabr->url, before[with_n], sizeof before[0]);
        sabr_at = with_n;
        slot[with_n] = -1;
        urls[with_n++] = sabr->url;
    }
    if (with_n == 0) {
        sabr_store(sabr);
        return 0;
    }
    int solved = -1;
    if (tv.have_js)
        solved = yt_jsn_solve(tv.js_path, tv.player_id, urls, with_n,
                              YT_URL_MAX, cancel);
    int usable[YT_FORMATS_MAX];
    for (int i = 0; i < out->format_count; i++) usable[i] = 1;
    for (int j = 0; j < with_n; j++) {
        char now[96];
        url_n_value(urls[j], now, sizeof now);
        if (strcmp(now, before[j]) != 0) continue;
        if (j == sabr_at) {
            vt_log("sabr %s: n left unsolved, no HD", video_id);
            free(sabr);
            sabr = NULL;
        } else {
            usable[slot[j]] = 0;
        }
    }
    int keep = 0;
    for (int i = 0; i < out->format_count; i++) {
        if (!usable[i]) continue;
        if (keep != i) out->formats[keep] = out->formats[i];
        keep++;
    }
    vt_log("resolve %s: n challenge on %d link(s), solver returned %d, "
           "%d of %d formats kept", video_id, with_n, solved, keep,
           out->format_count);
    out->format_count = keep;
    out->selected = 0;
    sabr_store(sabr);
    return 0;
}

int yt_resolve_stream(const char *video_id, volatile int *cancel,
                      yt_stream_t *out) {
    sabr_store(NULL);  /* only ever the description of THIS resolve */
    if (yt_oauth_logged_in()) {
        int tv = resolve_tv_signed_in(video_id, cancel, out);
        if (cancel && *cancel) return -1;
        if (tv == 0 && (out->format_count > 0 || out->is_live)) return 0;
        vt_log("resolve %s: signed-in TV route gave no playable link "
               "(ret=%d, status=%s), trying the other clients", video_id, tv,
               out->playability);
    }
    /* Same seeding rule as yt_hls_manifest: a fresh process's first player
     * request comes back LOGIN_REQUIRED ("Sign in to confirm you're not a
     * bot") but carries the visitorData that it_call() latches onto. Repeat
     * once only in that case. With an id already attached, a LOGIN_REQUIRED
     * is the reputation gate itself, and hammering it makes it worse; the
     * player then tries the HLS route instead (see player_screen.c). */
    int had_visitor = g_visitor_header[0] != 0;
    int attempts = had_visitor ? 1 : 2;
    int ret = -1;
    for (int attempt = 0; attempt < attempts; attempt++) {
        json_t *body = json_pack("{s:s,s:b,s:b}",
                                 "videoId", video_id,
                                 "contentCheckOk", 1,
                                 "racyCheckOk", 1);
        http_buf_t buf = {0};
        ret = it_call("player", NULL, body, 0, IT_CLIENT_ANDROID, cancel,
                      &buf);
        if (ret == 0) ret = yt_parse_player(buf.data, buf.len, out);
        http_buf_free(&buf);
        if (ret < 0 || (cancel && *cancel)) return ret;
        if (out->format_count > 0 || out->is_live ||
            strcmp(out->playability, "LOGIN_REQUIRED") != 0)
            return ret;
        vt_log("resolve %s: LOGIN_REQUIRED (attempt %d/%d, visitor=%d)",
               video_id, attempt + 1, attempts, g_visitor_header[0] != 0);
        /* No id came back either: a repeat would send exactly the same
         * request. */
        if (!g_visitor_header[0]) break;
    }
    return ret;
}

/* --- one-shot playback probe ---------------------------------------------
 *
 * When a video cannot be played, this asks YouTube for it once more through
 * several clients, signed in and anonymous, and for every answer that hands
 * out links it checks whether those links really serve data: a short range
 * at the start AND one deep inside the file, because links issued without a
 * PO token answer the first few megabytes and then 403 (measured
 * 2026-12-29 on the iOS client). Everything lands in the log; nothing here
 * changes playback. Stream URLs carry the console's IP address, so only
 * their host is logged, never the URL itself. Runs once per app start. */

static int g_probe_done;

static void url_host(const char *url, char *out, size_t cap) {
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    size_t n = strcspn(p, "/?");
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n);
    out[n] = '\0';
}

/* GET one byte range; returns the HTTP status (0 on transport error). */
static long probe_range(unsigned req, const char *what, const char *url,
                        long long from, long long to, volatile int *cancel) {
    char range[64];
    snprintf(range, sizeof range, "Range: bytes=%lld-%lld", from, to);
    const char *headers[] = { range, NULL };
    http_buf_t buf = {0};
    long status = 0;
    char host[96];
    url_host(url, host, sizeof host);
    unsigned long long started = vt_log_ms();
    int ret = http_get(url, headers, cancel, &buf, &status);
    vt_log("probe#%u   %s @%s bytes %lld-%lld: %s HTTP %ld, %u bytes, %llu ms",
           req, what, host, from, to, ret < 0 ? http_error_string(ret) : "ok",
           ret < 0 ? 0L : status, out_len(&buf), vt_log_ms() - started);
    http_buf_free(&buf);
    return ret < 0 ? 0 : status;
}

/* The n-th (0-based) URI line of a playlist, copied into out. */
static int playlist_uri(const char *text, int index, char *out, size_t cap) {
    int seen = 0;
    const char *p = text;
    while (p && *p) {
        const char *end = strchr(p, '\n');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len && p[len - 1] == '\r') len--;
        if (len && p[0] != '#') {
            if (seen == index) {
                if (len >= cap) return -1;
                memcpy(out, p, len);
                out[len] = '\0';
                return 0;
            }
            seen++;
        }
        p = end ? end + 1 : NULL;
    }
    return -1;
}

static int playlist_uri_count(const char *text) {
    int n = 0;
    const char *p = text;
    while (p && *p) {
        const char *end = strchr(p, '\n');
        if (p[0] != '#' && p[0] != '\n' && p[0] != '\r') n++;
        p = end ? end + 1 : NULL;
    }
    return n;
}

/* Master playlist -> first variant -> one segment from its middle. */
static int probe_hls(unsigned req, const char *manifest, volatile int *cancel) {
    http_buf_t master = {0};
    long status = 0;
    int ret = http_get(manifest, NULL, cancel, &master, &status);
    vt_log("probe#%u   hls master: %s HTTP %ld, %u bytes", req,
           ret < 0 ? http_error_string(ret) : "ok", ret < 0 ? 0L : status,
           out_len(&master));
    int works = 0;
    char *variant = malloc(YT_URL_MAX);
    if (ret == 0 && status == 200 && master.data && variant &&
        playlist_uri(master.data, 0, variant, YT_URL_MAX) == 0) {
        http_buf_t media = {0};
        ret = http_get(variant, NULL, cancel, &media, &status);
        int segments = media.data ? playlist_uri_count(media.data) : 0;
        vt_log("probe#%u   hls variant: %s HTTP %ld, %u bytes, %d segments",
               req, ret < 0 ? http_error_string(ret) : "ok",
               ret < 0 ? 0L : status, out_len(&media), segments);
        char *segment = malloc(YT_URL_MAX);
        if (ret == 0 && status == 200 && segments > 0 && segment &&
            playlist_uri(media.data, segments / 2, segment, YT_URL_MAX) == 0) {
            long s = probe_range(req, "hls mid segment", segment, 0, 65535,
                                 cancel);
            works = s == 200 || s == 206;
        }
        free(segment);
        http_buf_free(&media);
    }
    free(variant);
    http_buf_free(&master);
    return works;
}

/* Best plain-URL format to test: H.264 video up to 720p, else anything. */
static json_t *pick_probe_format(json_t *sd, int want_audio) {
    json_t *best = NULL;
    int best_h = -1;
    const char *lists[] = { "formats", "adaptiveFormats" };
    for (int l = 0; l < 2; l++) {
        size_t i;
        json_t *f;
        json_array_foreach(json_object_get(sd, lists[l]), i, f) {
            if (!json_object_get(f, "url")) continue;
            const char *mime =
                json_string_value(json_object_get(f, "mimeType"));
            if (!mime) continue;
            if (want_audio) {
                if (strncmp(mime, "audio/mp4", 9) == 0) return f;
                continue;
            }
            if (strncmp(mime, "video/mp4", 9) != 0 || !strstr(mime, "avc1"))
                continue;
            int h = (int)json_integer_value(json_object_get(f, "height"));
            if (h <= 720 && h > best_h) {
                best = f;
                best_h = h;
            }
        }
    }
    return best;
}

static int probe_direct(unsigned req, json_t *sd, volatile int *cancel) {
    int works = 1, tested = 0;
    for (int audio = 0; audio < 2; audio++) {
        json_t *f = pick_probe_format(sd, audio);
        if (!f) {
            vt_log("probe#%u   no plain-URL %s format to test", req,
                   audio ? "audio/mp4" : "H.264 video");
            continue;
        }
        const char *url = json_string_value(json_object_get(f, "url"));
        const char *clen_s =
            json_string_value(json_object_get(f, "contentLength"));
        long long clen = clen_s ? atoll(clen_s) : 0;
        int itag = (int)json_integer_value(json_object_get(f, "itag"));
        char what[64];
        snprintf(what, sizeof what, "itag %d (%lld bytes) start", itag, clen);
        long head = probe_range(req, what, url, 0, 65535, cancel);
        /* Deep enough to be past the no-PO-token allowance (it ran out
         * between 3 and 5 MB in the 2026-12-29 measurement). */
        long long from = clen > 12000000LL ? 10000000LL
                       : clen > 131072 ? clen / 2 : 0;
        snprintf(what, sizeof what, "itag %d deep", itag);
        long deep = probe_range(req, what, url, from, from + 65535, cancel);
        tested++;
        if (!((head == 206 || head == 200) && (deep == 206 || deep == 200)))
            works = 0;
    }
    return tested && works;
}

typedef struct {
    const char *label;
    it_client_t client;
    int with_auth;
    /* signatureTimestamp to send in playbackContext, 0 = none. A real TV
     * player sends the one baked into its player JS, and YouTube issues its
     * signature ciphers for that player version. */
    int sts;
} probe_case_t;

/* %XX-decode src into out (also '+' -> ' '). */
static void percent_decode(const char *src, size_t len, char *out,
                           size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < cap; i++) {
        if (src[i] == '%' && i + 2 < len) {
            char hex[3] = { src[i + 1], src[i + 2], 0 };
            out[o++] = (char)strtol(hex, NULL, 16);
            i += 2;
        } else {
            out[o++] = src[i] == '+' ? ' ' : src[i];
        }
    }
    out[o] = '\0';
}

/* Whether a stream URL carries the throttling parameter n, which a client
 * must transform with the player JS's n function before using the URL. */
static int url_has_n(const char *url) {
    return strstr(url, "?n=") || strstr(url, "&n=");
}

/* Describes how the links in a streamingData object are protected: for each
 * list, how many carry n, and for the first ciphered entry, which fields
 * its signatureCipher holds. This decides what playback would need: plain
 * URLs without n need nothing; n alone needs the n function; a cipher needs
 * the signature function as well — both live in the player JS. */
static void describe_link_protection(unsigned req, json_t *sd) {
    const char *lists[] = { "formats", "adaptiveFormats" };
    for (int l = 0; l < 2; l++) {
        int with_n = 0, total = 0;
        int logged_cipher = 0;
        size_t i;
        json_t *f;
        json_array_foreach(json_object_get(sd, lists[l]), i, f) {
            total++;
            const char *url = json_string_value(json_object_get(f, "url"));
            const char *sc =
                json_string_value(json_object_get(f, "signatureCipher"));
            if (!sc) sc = json_string_value(json_object_get(f, "cipher"));
            if (url && url_has_n(url)) with_n++;
            if (!url && sc) {
                /* signatureCipher is itself a query string: s, sp, url. */
                char *decoded = malloc(YT_URL_MAX);
                const char *u = strstr(sc, "url=");
                if (decoded && u) {
                    size_t ulen = strcspn(u + 4, "&");
                    percent_decode(u + 4, ulen, decoded, YT_URL_MAX);
                    if (url_has_n(decoded)) with_n++;
                }
                if (!logged_cipher) {
                    const char *s = strstr(sc, "s=");
                    vt_log("req#%u   %s: first cipher itag=%d mime=%s "
                           "fields[s=%d sp=%s url=%d] s_len=%u url_has_n=%d",
                           req, lists[l],
                           (int)json_integer_value(json_object_get(f, "itag")),
                           LOGSTR(json_string_value(
                               json_object_get(f, "mimeType"))),
                           s != NULL,
                           strstr(sc, "sp=sig") ? "sig"
                           : strstr(sc, "sp=") ? "other" : "none",
                           u != NULL,
                           s ? (unsigned)strcspn(s + 2, "&") : 0u,
                           decoded && u ? url_has_n(decoded) : -1);
                    logged_cipher = 1;
                }
                free(decoded);
            }
        }
        if (total)
            vt_log("req#%u   %s: %d entries, %d carry the n parameter", req,
                   lists[l], total, with_n);
    }
}

void yt_player_probe(const char *video_id, volatile int *cancel) {
    if (g_probe_done || !video_id) return;
    g_probe_done = 1;
    int signed_in = yt_oauth_logged_in();
    /* The timestamp case uses the current player's value when it is known. */
    yt_tvplayer_t tvp;
    memset(&tvp, 0, sizeof tvp);
    int live_sts = yt_tvplayer_get(&tvp, cancel) == 0 ? tvp.sts : 0;
    vt_log("probe %s: ===== playback probe (signed_in=%d) =====", video_id,
           signed_in);
    /* 2026-12-29 run: VISIONOS, IOS and ANDROID all answered the TV token
     * with HTTP 400, and IOS anonymous with LOGIN_REQUIRED, so they are
     * gone. TVHTML5 is the one client that accepted the token (logged_in=1)
     * and only refused because its version was out of date. 20802 is the
     * signatureTimestamp of the TV player JS current on that date
     * (/s/player/e03ac44d/tv-player-ias.vflset). */
    static const probe_case_t cases[] = {
        { "TVHTML5 signed-in", IT_CLIENT_TV_CURRENT, 1, 0 },
        { "TVHTML5 signed+sts", IT_CLIENT_TV_CURRENT, 1, 20802 },
    };
    char summary[(int)(sizeof cases / sizeof cases[0])][128];
    int count = 0;
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        const probe_case_t *pc = &cases[c];
        if (cancel && *cancel) break;
        if (pc->with_auth && !signed_in) {
            snprintf(summary[count++], sizeof summary[0],
                     "%-20s skipped (not signed in)", pc->label);
            continue;
        }
        json_t *body;
        if (pc->client == IT_CLIENT_VISIONOS)
            body = json_pack("{s:s,s:b,s:b,s:{s:{s:s}}}", "videoId", video_id,
                             "contentCheckOk", 1, "racyCheckOk", 1,
                             "playbackContext", "contentPlaybackContext",
                             "html5Preference", "HTML5_PREF_WANTS");
        else if (pc->sts)
            body = json_pack("{s:s,s:b,s:b,s:{s:{s:i}}}", "videoId", video_id,
                             "contentCheckOk", 1, "racyCheckOk", 1,
                             "playbackContext", "contentPlaybackContext",
                             "signatureTimestamp", live_sts > 0 ? live_sts : pc->sts);
        else
            body = json_pack("{s:s,s:b,s:b}", "videoId", video_id,
                             "contentCheckOk", 1, "racyCheckOk", 1);
        vt_log("probe %s: --- case %s ---", video_id, pc->label);
        http_buf_t buf = {0};
        unsigned req = g_req_seq + 1; /* it_call numbers it next */
        int ret = it_call("player", NULL, body, pc->with_auth, pc->client,
                          cancel, &buf);
        if (ret < 0) {
            snprintf(summary[count++], sizeof summary[0],
                     "%-20s request failed (%s)", pc->label, g_last_error);
            http_buf_free(&buf);
            continue;
        }
        json_error_t err;
        json_t *root = buf.data ? json_loads(buf.data, 0, &err) : NULL;
        const char *status = json_string_value(json_object_get(
            json_object_get(root, "playabilityStatus"), "status"));
        json_t *sd = json_object_get(root, "streamingData");
        const char *hls =
            json_string_value(json_object_get(sd, "hlsManifestUrl"));
        int ciphered = 0, plain = 0;
        const char *lists[] = { "formats", "adaptiveFormats" };
        for (int l = 0; l < 2; l++) {
            size_t i;
            json_t *f;
            json_array_foreach(json_object_get(sd, lists[l]), i, f) {
                if (json_object_get(f, "url")) plain++;
                else if (json_object_get(f, "signatureCipher") ||
                         json_object_get(f, "cipher")) ciphered++;
            }
        }
        if (sd) describe_link_protection(req, sd);
        int hls_works = hls ? probe_hls(req, hls, cancel) : 0;
        int direct_works = plain ? probe_direct(req, sd, cancel) : 0;
        snprintf(summary[count++], sizeof summary[0],
                 "%-20s status=%s hls=%s direct=%s ciphered=%d -> %s",
                 pc->label, status ? status : "(none)",
                 hls ? (hls_works ? "WORKS" : "fails") : "none",
                 plain ? (direct_works ? "WORKS" : "fails") : "none",
                 ciphered,
                 hls_works || direct_works ? "PLAYABLE" : "no");
        if (root) json_decref(root);
        http_buf_free(&buf);
    }
    vt_log("probe %s: ===== summary =====", video_id);
    for (int i = 0; i < count; i++)
        vt_log("probe   %s", summary[i]);
    vt_log("probe %s: ===== end =====", video_id);
}
