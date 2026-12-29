/* ViTube — in-app updates from the GitHub releases of the repository this
 * build came from (VITUBE_UPDATE_REPO). Every push to main publishes a
 * release tagged "build-<N>", N being the workflow run number that is also
 * compiled into the app as VITUBE_BUILD_NUMBER, so "newer" is simply a
 * larger N. Installing unpacks the release's ViTube.vpk over the app's own
 * folder (ux0:app/<title id>) and restarts. */
#ifndef VITUBE_UPDATE_H
#define VITUBE_UPDATE_H

typedef struct {
    int latest_build;          /* N of the newest release's "build-N" tag */
    long long vpk_size;        /* asset size as GitHub reports it */
    char tag[48];
    char vpk_url[1024];        /* browser_download_url of ViTube.vpk */
} vt_update_info_t;

/* This build's number; 0 for a local build (any release counts as newer). */
int vt_update_current_build(void);

/* Asks GitHub for the latest release. 0 and *out filled on success, <0 on
 * failure (see vt_update_last_error). Blocking; *cancel = 1 aborts. */
int vt_update_check(vt_update_info_t *out, volatile int *cancel);

/* Downloads info->vpk_url and installs it over the running app. 0 when every
 * file is in place; 1 when the console would not let the app replace its own
 * files and the package was saved to vt_update_saved_path() instead, for the
 * user to install with VitaShell; <0 on failure. Blocking; *cancel = 1
 * aborts before any file of the installed app is touched. */
int vt_update_install(const vt_update_info_t *info, volatile int *cancel);

/* Where vt_update_install puts the package when it returns 1. */
const char *vt_update_saved_path(void);

/* Restarts the app from its (new) eboot.bin. Only returns if that failed. */
void vt_update_relaunch(void);

/* Short reason for the last failure, for the toast ("" if none). */
const char *vt_update_last_error(void);

#endif
