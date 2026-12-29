/* ViTube — solves the `n` challenge on YouTube stream links by running the
 * TV player script in QuickJS (external/quickjs).
 *
 * A stream link's `n` parameter is a challenge: googlevideo refuses the link
 * (HTTP 403) until it has been put through a transform that only exists
 * inside the player's obfuscated JavaScript. Instead of cutting that
 * function out (the obfuscation makes it unrecognisable), the whole player
 * runs in a sandbox with stand-ins for the browser, and its own URL class
 * rewrites the link — see the solver script in jsn.c. */
#ifndef VITUBE_YT_JSN_H
#define VITUBE_YT_JSN_H

#include <stddef.h>

/* Rewrites the n parameter of urls[0..count-1] in place, using the player
 * script at player_path (player_id identifies it, so a loaded player is
 * reused for the same id). Each urls[i] is a buffer of url_cap bytes; one
 * that could not be solved is left as it was. Returns how many were
 * rewritten, or <0 when the player could not be run at all. Blocking (the
 * first call per player takes seconds); *cancel = 1 aborts. */
int yt_jsn_solve(const char *player_path, const char *player_id, char **urls,
                 int count, size_t url_cap, volatile int *cancel);

/* Loads the player into the engine without solving anything, so the first
 * yt_jsn_solve for it is quick. A solve that arrives meanwhile waits for the
 * load and then uses it. 0 when the player is ready. Blocking. */
int yt_jsn_prepare(const char *player_path, const char *player_id);

/* Frees the JavaScript engine and the player loaded in it, if any. */
void yt_jsn_release(void);

#endif
