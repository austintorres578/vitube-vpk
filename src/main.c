/* ViTube — a native YouTube client for the PlayStation Vita.
 * GPL-3.0-only. Built on vita-https and vita-hw-decoder by spyro-98, and
 * on wiliwili's h264_vita FFmpeg backend. */
#include <pthread.h>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/rtc.h>

#include "app.h"
#include "log.h"
#include "store.h"
#include "media/vita_decoder.h"
#include "net/http.h"
#include "ui/list_screen.h"
#include "ui/strings.h"
#include "ui/thumbs.h"
#include "ui/touch.h"
#include "ui/ui.h"
#include "yt/hd_helper.h"
#include "yt/innertube.h"
#include "yt/oauth.h"
#include "yt/region.h"

/* Set by CMake (-DVITUBE_BUILD_ID=...); the GitHub workflow passes the commit
 * it built, so a log names the exact source it came from. */
#ifndef VITUBE_BUILD_ID
#define VITUBE_BUILD_ID "local"
#endif

/* Generous newlib heap: FFmpeg demux state, JSON trees and JPEG decode all
 * live here. ATTRIBUTE2=12 (memory expansion) makes room for it. */
unsigned int _newlib_heap_size_user = 128 * 1024 * 1024;

/* Padding that exists only to keep vita-elf-create working.
 *
 * That tool appends ~3.7 KB of SCE metadata to the end of the first LOAD
 * segment and aborts with "segment 1 overlaps" when the gap to the next
 * segment is smaller. The gap is whatever the code size happens to leave
 * below the next segment boundary, so with the default 4 KB pages only about
 * one code size in ten links at all — this project had simply been lucky
 * until an unrelated change left it 88 bytes short.
 *
 * Segments are aligned to 64 KB (see CMakeLists.txt) and this array pushes
 * the read-only segment just past a boundary, so the gap is a full 64 KB
 * rather than a leftover. That is headroom for roughly 60 KB of further code
 * growth; if the link ever fails this way again, enlarge this by 4 KB.
 *
 * It must stay referenced: --gc-sections together with -flto discards an
 * unused array even when it is marked "used", so main() reads a byte of it. */
const volatile char vt_segment_pad[4096] = { 1 };
/* Video lists live in FetchTask structs on the main thread's stack. */
unsigned int sceUserMainThreadStackSize = 2 * 1024 * 1024;

/* Startup preload of the TV player script (yt_prepare_playback): the first
 * video used to wait 25 s for it to load (measured 2026-12-29). It starts a
 * few seconds in, so the home feed gets the network and the CPU first. */
/* Written before the preload and removed after it: still there at the next
 * start means the preload took the app down, so that start skips it (and
 * removes the mark, so the one after tries again). */
#define PREPARE_MARK VITUBE_DATA_DIR "/prepare.running"

static void *prepare_thread(void *arg) {
    (void)arg;
    sceKernelDelayThread(4 * 1000 * 1000);
    vt_log("prepare: started");
    vt_io_lock();
    SceUID fd = sceIoOpen(PREPARE_MARK, SCE_O_WRONLY | SCE_O_CREAT |
                          SCE_O_TRUNC, 0666);
    if (fd >= 0) sceIoClose(fd);
    vt_io_unlock();
    yt_prepare_playback();
    vt_io_lock();
    sceIoRemove(PREPARE_MARK);
    vt_io_unlock();
    return NULL;
}

/* Joinable and with an explicit stack, like every other thread here that
 * sets attributes. Build 12 died at startup (2026-12-29) right where this
 * thread, then created detached from an attribute object with no stack
 * size, would make its first TLS request: most likely too small a stack.
 * Never joined: it ends on its own or with the process. */
static pthread_t g_prepare_thread;

static void start_prepare(void) {
    SceIoStat st;
    vt_io_lock();
    int unfinished = sceIoGetstat(PREPARE_MARK, &st) >= 0;
    if (unfinished) sceIoRemove(PREPARE_MARK);
    vt_io_unlock();
    if (unfinished) {
        vt_log("prepare: the last preload did not finish, skipped this time");
        return;
    }
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    if (pthread_create(&g_prepare_thread, &attr, prepare_thread, NULL) != 0)
        vt_log("prepare: cannot start the preload thread");
    pthread_attr_destroy(&attr);
}

int main(void) {
    if (vt_segment_pad[0] == 0) return 0; /* keeps the padding linked */
    sceIoMkdir(VITUBE_DATA_DIR, 0777);
    vt_log_init();
    {
        SceDateTime now;
        sceRtcGetCurrentClockLocalTime(&now);
        vt_log("ViTube " VITUBE_VERSION " start (build " VITUBE_BUILD_ID
               ", compiled " __DATE__ " " __TIME__ ")");
        vt_log("date %04d-%02d-%02d (console local time)", now.year,
               now.month, now.day);
    }

    if (vt_ui_init() < 0) {
        sceKernelExitProcess(0);
        return 0;
    }
    ui_touch_init();

    /* Before any request: every InnerTube context carries hl/gl, and asking
     * the memory card for them mid-request is not an option. */
    yt_region_load();
    /* After the region: VT_LANG_AUTO resolves against it. */
    vt_lang_load();
    vt_store_load();

    int network_ready = http_init() == 0;
    if (network_ready) {
        yt_oauth_load();
        /* One summary of everything that changes how YouTube answers, so a
         * log from someone else's console starts with the setup it ran in. */
        vt_log("context: signed_in=%d hd_pref=%d ui_lang=%s hl=%s gl=%s "
               "net_connected=%d wifi_signal=%d%%",
               yt_oauth_logged_in(), yt_hd_pref_get(),
               vt_lang_effective_label(), yt_region_hl(), yt_region_gl(),
               http_connected(), http_wifi_signal_percent());
        vt_thumbs_init();
        vt_decoder_init();
        if (yt_oauth_logged_in()) start_prepare();
        if (!http_connected())
            vt_ui_toast(vt_str(S_NO_NETWORK), vt_str(S_CONNECT_WIFI), 180);
        list_screen_run();
        vt_thumbs_term();
    } else {
        vt_ui_toast(vt_str(S_NET_INIT_FAILED), NULL, 240);
    }

    http_shutdown();
    ui_touch_term();
    vt_ui_term();
    sceKernelExitProcess(0);
    return 0;
}
