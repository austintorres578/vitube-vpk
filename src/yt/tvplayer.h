/* ViTube — the current YouTube TV app: its InnerTube client version, its
 * player script and that script's signatureTimestamp, all read from
 * https://www.youtube.com/tv. A signed-in TVHTML5 player request is honoured
 * only with a current version (an old one is answered "The page needs to be
 * reloaded") and only hands out links once it carries the signatureTimestamp
 * of a current player (measured 2026-12-29); the links' n challenge is then
 * solved with that same player (jsn.c). */
#ifndef VITUBE_YT_TVPLAYER_H
#define VITUBE_YT_TVPLAYER_H

/* The user agent the TV page and the TV client calls go out with. The page
 * serves the TV app only to a TV user agent. */
#define YT_TVPLAYER_UA \
    "Mozilla/5.0 (ChromiumStylePlatform) Cobalt/25.lts.30.1034943-gold " \
    "(unlike Gecko), Unknown_TV_Unknown_0/Unknown (Unknown, Unknown)"

typedef struct {
    char client_version[32];  /* INNERTUBE_CLIENT_VERSION, e.g. 7.20261220.19.00 */
    char player_id[32];       /* e.g. e03ac44d */
    int sts;                  /* signatureTimestamp; 0 if unknown */
    int have_js;              /* the script is on the memory card at js_path */
    char js_path[96];
} yt_tvplayer_t;

/* Fills *out. The page is read once per app start and the script is
 * downloaded only when its id changes (cached in ux0:data/ViTube/player).
 * Returns 0 when at least the client version is known, <0 otherwise. */
int yt_tvplayer_get(yt_tvplayer_t *out, volatile int *cancel);

#endif
