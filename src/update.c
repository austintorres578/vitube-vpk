/* ViTube — in-app updates. See update.h. */
#include "update.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jansson.h>
#include <zlib.h>

#include <psp2/appmgr.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "app.h"
#include "log.h"
#include "net/http.h"

#ifndef VITUBE_BUILD_NUMBER
#define VITUBE_BUILD_NUMBER 0
#endif
#ifndef VITUBE_UPDATE_REPO
#define VITUBE_UPDATE_REPO "austintorres578/vitube-vpk"
#endif

/* Where the installed app lives. Must match VITA_TITLEID in CMakeLists.txt. */
#define VT_APP_DIR "ux0:app/" VITUBE_TITLE_ID
#define VT_ASSET_NAME "ViTube.vpk"
/* Generous ceilings that only stop a malformed archive: the 2.0 VPK holds a
 * dozen files and is about 4 MB. */
#define VT_MAX_ENTRIES 128
#define VT_MAX_VPK_BYTES (64u * 1024u * 1024u)
#define VT_MAX_ENTRY_BYTES (48u * 1024u * 1024u)

static char g_error[128];

static void set_error(const char *fmt, const char *detail) {
    snprintf(g_error, sizeof g_error, fmt, detail ? detail : "");
    vt_log("update: %s", g_error);
}

const char *vt_update_last_error(void) { return g_error; }

int vt_update_current_build(void) { return VITUBE_BUILD_NUMBER; }

/* --- release lookup ------------------------------------------------------ */

int vt_update_check(vt_update_info_t *out, volatile int *cancel) {
    memset(out, 0, sizeof *out);
    g_error[0] = '\0';
    static const char url[] =
        "https://api.github.com/repos/" VITUBE_UPDATE_REPO "/releases/latest";
    const char *headers[] = {
        "Accept: application/vnd.github+json",
        "X-GitHub-Api-Version: 2022-11-28",
        NULL
    };
    http_buf_t buf = {0};
    long status = 0;
    unsigned long long started = vt_log_ms();
    int ret = http_get(url, headers, cancel, &buf, &status);
    vt_log("update: GET %s -> ret=%d HTTP %ld, %u bytes, %llu ms", url, ret,
           ret < 0 ? 0L : status, (unsigned)buf.len, vt_log_ms() - started);
    if (ret < 0) {
        set_error("%s", http_error_string(ret));
        http_buf_free(&buf);
        return -1;
    }
    if (status != 200) {
        char code[24];
        snprintf(code, sizeof code, "HTTP %ld", status);
        /* 404 here means the repository has no release yet. */
        set_error("GitHub: %s", code);
        if (buf.data) vt_log_text("update: error body", buf.data, buf.len, 1024);
        http_buf_free(&buf);
        return -1;
    }
    json_error_t err;
    json_t *root = json_loadb(buf.data, buf.len, 0, &err);
    http_buf_free(&buf);
    if (!root) {
        set_error("bad reply (%s)", err.text);
        return -1;
    }
    const char *tag = json_string_value(json_object_get(root, "tag_name"));
    int build = 0;
    if (!tag || sscanf(tag, "build-%d", &build) != 1 || build <= 0) {
        set_error("unexpected release tag %s", tag ? tag : "(none)");
        json_decref(root);
        return -1;
    }
    snprintf(out->tag, sizeof out->tag, "%s", tag);
    out->latest_build = build;
    size_t i;
    json_t *asset;
    json_array_foreach(json_object_get(root, "assets"), i, asset) {
        const char *name = json_string_value(json_object_get(asset, "name"));
        const char *dl = json_string_value(
            json_object_get(asset, "browser_download_url"));
        if (name && dl && strcmp(name, VT_ASSET_NAME) == 0) {
            snprintf(out->vpk_url, sizeof out->vpk_url, "%s", dl);
            out->vpk_size =
                (long long)json_integer_value(json_object_get(asset, "size"));
            break;
        }
    }
    json_decref(root);
    vt_log("update: latest %s (build %d), this is build %d, asset %s "
           "(%lld bytes)", out->tag, out->latest_build, VITUBE_BUILD_NUMBER,
           out->vpk_url[0] ? "found" : "MISSING", out->vpk_size);
    if (!out->vpk_url[0]) {
        set_error("release %s has no " VT_ASSET_NAME, out->tag);
        return -1;
    }
    return 0;
}

/* --- zip reading -----------------------------------------------------------
 *
 * A VPK is a plain zip. Only what such an archive uses is supported: stored
 * and deflated entries, no encryption, no zip64. Sizes and offsets come from
 * the central directory, which is authoritative even when local headers
 * defer them to a data descriptor. */

static unsigned rd16(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}
static uint32_t rd32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

typedef struct {
    char name[160];
    unsigned method;
    uint32_t crc;
    uint32_t comp_size;
    uint32_t size;
    uint32_t local_offset;
} zip_entry_t;

/* Parses the central directory into entries; returns the count or <0. */
static int zip_list(const unsigned char *zip, size_t len, zip_entry_t *out,
                    int cap) {
    if (len < 22) return -1;
    /* End-of-central-directory record: last 22 bytes plus a comment of at
     * most 64 KB. */
    size_t scan_from = len > 22 + 65535 ? len - (22 + 65535) : 0;
    size_t eocd = (size_t)-1;
    for (size_t p = len - 22 + 1; p-- > scan_from;) {
        if (rd32(zip + p) == 0x06054b50u) { eocd = p; break; }
    }
    if (eocd == (size_t)-1) return -1;
    unsigned entries = rd16(zip + eocd + 10);
    uint32_t cd_size = rd32(zip + eocd + 12);
    uint32_t cd_off = rd32(zip + eocd + 16);
    if ((size_t)cd_off + cd_size > len || (int)entries > cap) return -1;
    size_t p = cd_off;
    int n = 0;
    for (unsigned e = 0; e < entries; e++) {
        if (p + 46 > len || rd32(zip + p) != 0x02014b50u) return -1;
        unsigned flags = rd16(zip + p + 8);
        unsigned name_len = rd16(zip + p + 28);
        unsigned extra_len = rd16(zip + p + 30);
        unsigned comment_len = rd16(zip + p + 32);
        if (p + 46 + name_len > len || name_len >= sizeof out[0].name)
            return -1;
        if (flags & 1u) return -1; /* encrypted */
        zip_entry_t *z = &out[n];
        memcpy(z->name, zip + p + 46, name_len);
        z->name[name_len] = '\0';
        z->method = rd16(zip + p + 10);
        z->crc = rd32(zip + p + 16);
        z->comp_size = rd32(zip + p + 20);
        z->size = rd32(zip + p + 24);
        z->local_offset = rd32(zip + p + 42);
        p += 46 + name_len + extra_len + comment_len;
        if (name_len && z->name[name_len - 1] == '/') continue; /* dir */
        n++;
    }
    return n;
}

/* Inflates (or copies) one entry into a fresh malloc'd buffer and checks its
 * CRC. Returns the buffer or NULL. */
static unsigned char *zip_read(const unsigned char *zip, size_t len,
                               const zip_entry_t *z) {
    size_t lh = z->local_offset;
    if (lh + 30 > len || rd32(zip + lh) != 0x04034b50u) return NULL;
    size_t data = lh + 30 + rd16(zip + lh + 26) + rd16(zip + lh + 28);
    if (data + z->comp_size > len || z->size > VT_MAX_ENTRY_BYTES) return NULL;
    unsigned char *out = malloc(z->size ? z->size : 1);
    if (!out) return NULL;
    if (z->method == 0) {
        if (z->comp_size != z->size) { free(out); return NULL; }
        memcpy(out, zip + data, z->size);
    } else if (z->method == 8) {
        z_stream zs;
        memset(&zs, 0, sizeof zs);
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) { free(out); return NULL; }
        zs.next_in = (Bytef *)(zip + data);
        zs.avail_in = z->comp_size;
        zs.next_out = out;
        zs.avail_out = z->size;
        int r = inflate(&zs, Z_FINISH);
        inflateEnd(&zs);
        if (r != Z_STREAM_END || zs.total_out != z->size) {
            free(out);
            return NULL;
        }
    } else {
        free(out);
        return NULL;
    }
    if ((uint32_t)crc32(0L, out, z->size) != z->crc) {
        free(out);
        return NULL;
    }
    return out;
}

/* Names that must not be written: anything escaping the app folder, and all
 * of sce_sys/. The system manages that folder (the console refused to create
 * a file in it, 0x8001000D = permission denied, measured 2026-12-29), and
 * nothing in it changes between builds: param.sfo carries the same version
 * and the icon is the same picture. */
static int entry_allowed(const char *name) {
    if (!name[0] || name[0] == '/' || strchr(name, ':') || strchr(name, '\\'))
        return 0;
    if (strstr(name, "..")) return 0;
    if (strncmp(name, "sce_sys/", 8) == 0) return 0;
    return 1;
}

/* The fallback when the console will not let the app replace its own files:
 * the downloaded package goes to the data folder, to install with VitaShell. */
#define VT_SAVED_VPK VITUBE_DATA_DIR "/ViTube.vpk"

static int write_file(const char *path, const unsigned char *data,
                      uint32_t size);

const char *vt_update_saved_path(void) { return VT_SAVED_VPK; }

static int save_vpk(const char *data, size_t len) {
    int r = write_file(VT_SAVED_VPK, (const unsigned char *)data,
                       (uint32_t)len);
    vt_log("update: saved the package to " VT_SAVED_VPK " for a manual "
           "install: %s", r == 0 ? "ok" : "FAILED");
    return r;
}

/* --- writing ----------------------------------------------------------- */

static void mkdirs_for(const char *path) {
    char dir[256];
    snprintf(dir, sizeof dir, "%s", path);
    for (char *p = dir + strlen("ux0:"); *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        sceIoMkdir(dir, 0777);
        *p = '/';
    }
}

static int write_file(const char *path, const unsigned char *data,
                      uint32_t size) {
    vt_io_lock();
    mkdirs_for(path);
    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC,
                          0777);
    int wrote = -1;
    if (fd >= 0) {
        wrote = size ? sceIoWrite(fd, data, size) : 0;
        sceIoClose(fd);
    }
    vt_io_unlock();
    if (wrote != (int)size) {
        vt_log("update: write %s failed (fd=%#x wrote=%d of %u)", path, fd,
               wrote, (unsigned)size);
        return -1;
    }
    return 0;
}

int vt_update_install(const vt_update_info_t *info, volatile int *cancel) {
    g_error[0] = '\0';
    if (!info || !info->vpk_url[0]) {
        set_error("%s", "no download link");
        return -1;
    }

    /* 1. Download the whole VPK into memory. */
    http_buf_t buf = {0};
    long status = 0;
    unsigned long long started = vt_log_ms();
    int ret = http_get_download(info->vpk_url, cancel, &buf, &status);
    vt_log("update: download %s -> ret=%d HTTP %ld, %u bytes, %llu ms",
           info->tag, ret, ret < 0 ? 0L : status, (unsigned)buf.len,
           vt_log_ms() - started);
    if (ret < 0 || status != 200 || !buf.data) {
        char why[48];
        if (ret < 0) snprintf(why, sizeof why, "%s", http_error_string(ret));
        else snprintf(why, sizeof why, "HTTP %ld", status);
        set_error("download failed: %s", why);
        http_buf_free(&buf);
        return -1;
    }
    if (buf.len > VT_MAX_VPK_BYTES ||
        (info->vpk_size > 0 && (long long)buf.len != info->vpk_size)) {
        set_error("%s", "download incomplete");
        http_buf_free(&buf);
        return -1;
    }
    if (cancel && *cancel) {
        http_buf_free(&buf);
        set_error("%s", "cancelled");
        return -1;
    }

    /* 2. Read the archive's table of contents. */
    zip_entry_t *entries = calloc(VT_MAX_ENTRIES, sizeof *entries);
    if (!entries) {
        http_buf_free(&buf);
        set_error("%s", "out of memory");
        return -1;
    }
    const unsigned char *zip = (const unsigned char *)buf.data;
    int count = zip_list(zip, buf.len, entries, VT_MAX_ENTRIES);
    int has_eboot = 0;
    for (int i = 0; i < count; i++)
        if (strcmp(entries[i].name, "eboot.bin") == 0) has_eboot = 1;
    vt_log("update: archive holds %d files, eboot.bin=%d", count, has_eboot);
    if (count <= 0 || !has_eboot) {
        set_error("%s", "not a ViTube package");
        free(entries);
        http_buf_free(&buf);
        return -1;
    }

    /* 3. Unpack every file next to its destination as <name>.new, checking
     *    each one's CRC. Nothing of the installed app has changed yet, so a
     *    failure here leaves it exactly as it was. */
    char path[256];
    int staged = 0;
    int refused = 0;   /* the console would not let us write a file */
    ret = 0;
    for (int i = 0; i < count && ret == 0; i++) {
        zip_entry_t *z = &entries[i];
        if (!entry_allowed(z->name)) {
            vt_log("update: skipping %s", z->name);
            z->name[0] = '\0';
            continue;
        }
        if (cancel && *cancel) { set_error("%s", "cancelled"); ret = -1; break; }
        unsigned char *data = zip_read(zip, buf.len, z);
        if (!data) {
            set_error("damaged file in package: %s", z->name);
            ret = -1;
            break;
        }
        snprintf(path, sizeof path, VT_APP_DIR "/%s.new", z->name);
        if (write_file(path, data, z->size) < 0) {
            set_error("could not write %s", z->name);
            refused = 1;
            ret = -1;
        } else {
            staged++;
        }
        free(data);
    }
    vt_log("update: staged %d files (ret=%d)", staged, ret);

    /* 4. Swap them in, eboot.bin last so a failure before it leaves the
     *    old program running against at worst a newer asset or two. From
     *    here on there is no cancelling. */
    int swapped = 0, failed = 0;
    for (int pass = 0; pass < 2 && ret == 0; pass++) {
        for (int i = 0; i < count; i++) {
            const zip_entry_t *z = &entries[i];
            if (!z->name[0]) continue;
            int is_eboot = strcmp(z->name, "eboot.bin") == 0;
            if (is_eboot != (pass == 1)) continue;
            char target[256], old[256];
            snprintf(target, sizeof target, VT_APP_DIR "/%s", z->name);
            snprintf(old, sizeof old, VT_APP_DIR "/%s.old", z->name);
            snprintf(path, sizeof path, VT_APP_DIR "/%s.new", z->name);
            /* The current file is moved aside rather than deleted: the
             * running eboot.bin may refuse deletion but not a rename, and a
             * failed swap can put the original back. */
            vt_io_lock();
            sceIoRemove(old);
            SceIoStat st;
            int had = sceIoGetstat(target, &st) >= 0;
            int r = had ? sceIoRename(target, old) : 0;
            if (r >= 0) {
                r = sceIoRename(path, target);
                if (r < 0 && had) sceIoRename(old, target);
                else if (had) sceIoRemove(old); /* may fail; harmless */
            }
            vt_io_unlock();
            if (r < 0) {
                vt_log("update: replacing %s failed (%#x)", z->name, r);
                failed++;
            } else {
                swapped++;
            }
        }
    }
    if (ret != 0) {
        /* Clean up what was staged; the installed app is untouched. */
        for (int i = 0; i < count; i++) {
            if (!entries[i].name[0]) continue;
            snprintf(path, sizeof path, VT_APP_DIR "/%s.new", entries[i].name);
            vt_io_lock();
            sceIoRemove(path);
            vt_io_unlock();
        }
    }
    free(entries);
    vt_log("update: swapped %d files, %d failed", swapped, failed);
    if (refused || failed) {
        /* The app may not replace its own files here: hand the package to
         * the user instead. Already-swapped assets are harmless either
         * way, the program itself (swapped last) is still the old one. */
        int saved = save_vpk(buf.data, buf.len);
        http_buf_free(&buf);
        if (saved == 0) return 1;
        set_error("%s", "could not save the package");
        return -1;
    }
    http_buf_free(&buf);
    if (ret != 0) return -1;
    vt_log("update: build %d installed over build %d", info->latest_build,
           VITUBE_BUILD_NUMBER);
    return 0;
}

void vt_update_relaunch(void) {
    vt_log("update: relaunching app0:eboot.bin");
    int r = sceAppMgrLoadExec("app0:eboot.bin", NULL, NULL);
    vt_log("update: relaunch failed (%#x)", r);
}
