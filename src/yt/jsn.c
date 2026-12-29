/* ViTube — n-challenge solver on QuickJS. See jsn.h. */
#include "yt/jsn.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <jansson.h>
#include <quickjs.h>

#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include "log.h"

/* The parser recurses with the nesting of the script, and a 2.7 MB player
 * nests deep: the work runs on a thread of its own with a stack to match,
 * and QuickJS is told a little less than that so it throws a RangeError
 * instead of overrunning it. */
#define JSN_THREAD_STACK (8 * 1024 * 1024)
#define JSN_JS_STACK (7 * 1024 * 1024)
/* The whole app has a 128 MB heap that video decoding needs too. A runtime
 * that grows past the limit fails cleanly with an out-of-memory error; one
 * that stays under KEEP stays loaded for the next video. */
#define JSN_MEMORY_LIMIT (72u * 1024u * 1024u)
#define JSN_KEEP_LIMIT (40u * 1024u * 1024u)
#define JSN_MAX_PLAYER_BYTES (8u * 1024u * 1024u)

/* The solver, run once per runtime. Kept in step with the version tested
 * against the real player in a browser with no DOM (2026-12-29, player
 * e03ac44d: class Aa, method Af, n "AbCdEfGhIjKlMnOp" -> "hopdyIK6lTaxU5"). */
static const char g_solver_js[] =
    "var __vt = (function (G) {\n"
    "  \"use strict\";\n"
    "  /* Anything the player reaches for that a bare JS engine lacks (document,\n"
    "   * navigator, localStorage ...): a function that returns itself for every\n"
    "   * property read, call and construction, so feature checks pass and\n"
    "   * nothing throws on the way to the end of the script. */\n"
    "  function stub() {\n"
    "    var p;\n"
    "    var f = function () { return p; };\n"
    "    p = new Proxy(f, {\n"
    "      get: function (t, k) {\n"
    "        if (typeof k === \"symbol\") {\n"
    "          if (k === Symbol.toPrimitive) return function () { return \"\"; };\n"
    "          if (k === Symbol.iterator) return function () { return [][Symbol.iterator](); };\n"
    "          return undefined;\n"
    "        }\n"
    "        if (k === \"toString\" || k === \"valueOf\") return function () { return \"\"; };\n"
    "        if (k === \"length\") return 0;\n"
    "        if (k === \"then\") return undefined;\n"
    "        if (k === \"prototype\") return t.prototype;\n"
    "        return p;\n"
    "      },\n"
    "      apply: function () { return p; },\n"
    "      construct: function () { return p; },\n"
    "      has: function () { return true; },\n"
    "      set: function () { return true; },\n"
    "      deleteProperty: function () { return true; }\n"
    "    });\n"
    "    return p;\n"
    "  }\n"
    "  var own = {};\n"
    "  var env = new Proxy(own, {\n"
    "    get: function (t, k) {\n"
    "      if (typeof k === \"symbol\") return k === Symbol.unscopables ? undefined : t[k];\n"
    "      if (Object.prototype.hasOwnProperty.call(t, k)) return t[k];\n"
    "      if (k === \"window\" || k === \"self\" || k === \"top\" || k === \"parent\" ||\n"
    "          k === \"frames\" || k === \"globalThis\") return env;\n"
    "      if (k in G) return G[k];\n"
    "      return stub();\n"
    "    },\n"
    "    set: function (t, k, v) { t[k] = v; return true; },\n"
    "    has: function (t, k) { return typeof k !== \"symbol\"; },\n"
    "    deleteProperty: function (t, k) { delete t[k]; return true; }\n"
    "  });\n"
    "\n"
    "  var ev = null, cls = null, method = null, src = null;\n"
    "  var TEST_N = \"AbCdEfGhIjKlMnOp\";\n"
    "  var TEST_URL = \"https://rr1---sn-abc.googlevideo.com/videoplayback?itag=18&n=\" +\n"
    "                 TEST_N + \"&sig=XYZ\";\n"
    "\n"
    "  function n_of(url) {\n"
    "    var m = /[?&]n=([^&]+)/.exec(url);\n"
    "    return m ? m[1] : null;\n"
    "  }\n"
    "\n"
    "  /* Runs the player inside `with (env)`, after planting a direct eval\n"
    "   * right at the top of its private scope: every name it declares is then\n"
    "   * reachable through ev(). Errors late in the script do not matter as\n"
    "   * long as the URL class and its helpers were set up before them. */\n"
    "  function load(source) {\n"
    "    src = source;\n"
    "    var marker = \"'use strict';\";\n"
    "    var at = source.indexOf(marker);\n"
    "    if (at < 0 || at > 200) throw new Error(\"player: no 'use strict' prologue\");\n"
    "    var hooked = source.slice(0, at + marker.length) +\n"
    "      \"__vtev=function(s){return eval(s)};\" +\n"
    "      source.slice(at + marker.length);\n"
    "    var late = null;\n"
    "    try {\n"
    "      (new G.Function(\"__env\", \"with(__env){\" + hooked + \"\\n}\")).call(env, env);\n"
    "    } catch (e) {\n"
    "      late = String(e);\n"
    "    }\n"
    "    ev = own.__vtev || null;\n"
    "    if (!ev) throw new Error(\"player: hook not reached (\" + late + \")\");\n"
    "    return late;\n"
    "  }\n"
    "\n"
    "  function try_class(name) {\n"
    "    var C;\n"
    "    try { C = ev(name); } catch (e) { return false; }\n"
    "    if (typeof C !== \"function\" || !C.prototype) return false;\n"
    "    var u;\n"
    "    try { u = new C(TEST_URL, true); } catch (e) { return false; }\n"
    "    var keys = Object.getOwnPropertyNames(C.prototype);\n"
    "    for (var j = 0; j < keys.length; j++) {\n"
    "      if (keys[j] === \"constructor\") continue;\n"
    "      var r;\n"
    "      try { r = u[keys[j]](); } catch (e) { continue; }\n"
    "      if (typeof r !== \"string\" || r.indexOf(\"videoplayback\") < 0) continue;\n"
    "      var n = n_of(r);\n"
    "      if (n && n !== TEST_N && n.indexOf(TEST_N) < 0 && n.length > 4) {\n"
    "        cls = name; method = keys[j];\n"
    "        return true;\n"
    "      }\n"
    "    }\n"
    "    return false;\n"
    "  }\n"
    "\n"
    "  /* The URL class: constructed with a stream URL, it rewrites n; one of its\n"
    "   * methods returns the URL as text. Its name and that method's change with\n"
    "   * every player build, so both are found by testing. The obfuscator emits\n"
    "   * the class as a two-argument dispatcher stub; if that shape ever\n"
    "   * changes, every two-argument function is tried instead. */\n"
    "  function discover() {\n"
    "    var seen = {}, names = [], m;\n"
    "    var re = /function ([A-Za-z_$][\\w$]*)\\(a,b\\)\\{return [A-Za-z_$][\\w$]*\\[[A-Za-z_$][\\w$]*\\[\\d+\\]\\]\\(this,/g;\n"
    "    while ((m = re.exec(src))) if (!seen[m[1]]) { seen[m[1]] = 1; names.push(m[1]); }\n"
    "    for (var i = 0; i < names.length; i++) if (try_class(names[i])) return \"strict\";\n"
    "    var re2 = /function ([A-Za-z_$][\\w$]*)\\(a,b\\)\\{/g, tried = 0;\n"
    "    while ((m = re2.exec(src)) && tried < 4000) {\n"
    "      if (seen[m[1]]) continue;\n"
    "      seen[m[1]] = 1; tried++;\n"
    "      if (try_class(m[1])) return \"broad\";\n"
    "    }\n"
    "    throw new Error(\"player: n transform not found (\" + names.length +\n"
    "                    \" candidates, \" + tried + \" broad)\");\n"
    "  }\n"
    "\n"
    "  function solve(urls) {\n"
    "    if (!cls) discover();\n"
    "    var C = ev(cls), out = [];\n"
    "    for (var i = 0; i < urls.length; i++) {\n"
    "      var r = null;\n"
    "      try {\n"
    "        r = new C(urls[i], true)[method]();\n"
    "        if (typeof r !== \"string\" || n_of(r) === n_of(urls[i])) r = null;\n"
    "      } catch (e) { r = null; }\n"
    "      out.push(r);\n"
    "    }\n"
    "    return out;\n"
    "  }\n"
    "\n"
    "  return {\n"
    "    load: load,\n"
    "    solve: solve,\n"
    "    info: function () { return cls ? cls + \".\" + method : \"?\"; }\n"
    "  };\n"
    "})(globalThis);\n";

static JSRuntime *g_rt;
static JSContext *g_ctx;
static char g_loaded_id[48];
static volatile int *g_cancel;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static int interrupt_cb(JSRuntime *rt, void *opaque) {
    (void)rt;
    (void)opaque;
    return g_cancel && *g_cancel;
}

static void log_exception(const char *what) {
    JSValue e = JS_GetException(g_ctx);
    const char *msg = JS_ToCString(g_ctx, e);
    vt_log("jsn: %s failed: %s", what, msg ? msg : "(no message)");
    if (msg) JS_FreeCString(g_ctx, msg);
    if (JS_IsObject(e)) {
        JSValue stack = JS_GetPropertyStr(g_ctx, e, "stack");
        const char *s = JS_IsUndefined(stack) ? NULL : JS_ToCString(g_ctx, stack);
        if (s && s[0]) vt_log_text("jsn: stack", s, strlen(s), 1024);
        if (s) JS_FreeCString(g_ctx, s);
        JS_FreeValue(g_ctx, stack);
    }
    JS_FreeValue(g_ctx, e);
}

static size_t memory_used(void) {
    JSMemoryUsage mu;
    JS_ComputeMemoryUsage(g_rt, &mu);
    return (size_t)mu.malloc_size;
}

static void release_locked(void) {
    if (g_ctx) JS_FreeContext(g_ctx);
    if (g_rt) JS_FreeRuntime(g_rt);
    g_ctx = NULL;
    g_rt = NULL;
    g_loaded_id[0] = '\0';
}

void yt_jsn_release(void) {
    pthread_mutex_lock(&g_lock);
    if (g_rt) vt_log("jsn: released player %s", g_loaded_id);
    release_locked();
    pthread_mutex_unlock(&g_lock);
}

/* Evaluates `code` as a global script; returns its value or JS_EXCEPTION
 * (already logged under `what`). */
static JSValue eval_global(const char *code, size_t len, const char *what) {
    JSValue v = JS_Eval(g_ctx, code, len, what, JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(v)) log_exception(what);
    return v;
}

static char *read_file(const char *path, size_t *len_out) {
    vt_io_lock();
    SceUID fd = sceIoOpen(path, SCE_O_RDONLY, 0);
    char *data = NULL;
    size_t len = 0;
    if (fd >= 0) {
        long long size = sceIoLseek(fd, 0, SCE_SEEK_END);
        sceIoLseek(fd, 0, SCE_SEEK_SET);
        if (size > 0 && size <= JSN_MAX_PLAYER_BYTES) {
            data = malloc((size_t)size + 1);
            if (data) {
                int got = sceIoRead(fd, data, (SceSize)size);
                if (got == (int)size) {
                    len = (size_t)size;
                    data[len] = '\0';
                } else {
                    free(data);
                    data = NULL;
                }
            }
        }
        sceIoClose(fd);
    }
    vt_io_unlock();
    *len_out = len;
    return data;
}

/* Fresh runtime with the solver and the player in it. */
static int load_player(const char *path, const char *id) {
    release_locked();
    unsigned long long t0 = vt_log_ms();
    size_t len = 0;
    char *src = read_file(path, &len);
    if (!src) {
        vt_log("jsn: cannot read %s", path);
        return -1;
    }
    g_rt = JS_NewRuntime();
    if (!g_rt) { free(src); return -1; }
    JS_SetMemoryLimit(g_rt, JSN_MEMORY_LIMIT);
    JS_SetMaxStackSize(g_rt, JSN_JS_STACK);
    JS_SetInterruptHandler(g_rt, interrupt_cb, NULL);
    g_ctx = JS_NewContext(g_rt);
    if (!g_ctx) { free(src); release_locked(); return -1; }

    JSValue v = eval_global(g_solver_js, sizeof g_solver_js - 1, "solver");
    if (JS_IsException(v)) { free(src); release_locked(); return -1; }
    JS_FreeValue(g_ctx, v);

    JSValue global = JS_GetGlobalObject(g_ctx);
    JS_SetPropertyStr(g_ctx, global, "__vt_src", JS_NewStringLen(g_ctx, src, len));
    free(src);
    unsigned long long t1 = vt_log_ms();
    static const char run[] = "__vt.load(__vt_src)";
    v = eval_global(run, sizeof run - 1, "player load");
    JS_SetPropertyStr(g_ctx, global, "__vt_src", JS_UNDEFINED);
    JS_FreeValue(g_ctx, global);
    if (JS_IsException(v)) { release_locked(); return -1; }
    /* A string here is an error the player threw after the hook was in
     * place: expected (it runs without a browser), and only worth noting. */
    if (JS_IsString(v)) {
        const char *late = JS_ToCString(g_ctx, v);
        vt_log("jsn: player stopped early (harmless if solving works): %s",
               late ? late : "?");
        if (late) JS_FreeCString(g_ctx, late);
    }
    JS_FreeValue(g_ctx, v);
    JS_RunGC(g_rt);
    snprintf(g_loaded_id, sizeof g_loaded_id, "%s", id);
    vt_log("jsn: player %s loaded: %u bytes, read %llu ms, run %llu ms, "
           "engine memory %u KB", id, (unsigned)len, t1 - t0,
           vt_log_ms() - t1, (unsigned)(memory_used() / 1024));
    return 0;
}

static int solve_locked(char **urls, int count, size_t url_cap) {
    json_t *arr = json_array();
    for (int i = 0; i < count; i++) json_array_append_new(arr, json_string(urls[i]));
    char *in = json_dumps(arr, JSON_COMPACT);
    json_decref(arr);
    if (!in) return -1;
    JSValue global = JS_GetGlobalObject(g_ctx);
    JS_SetPropertyStr(g_ctx, global, "__vt_urls", JS_NewString(g_ctx, in));
    free(in);
    unsigned long long t0 = vt_log_ms();
    static const char run[] =
        "JSON.stringify(__vt.solve(JSON.parse(__vt_urls)))";
    JSValue v = eval_global(run, sizeof run - 1, "solve");
    JS_SetPropertyStr(g_ctx, global, "__vt_urls", JS_UNDEFINED);
    JS_FreeValue(g_ctx, global);
    if (JS_IsException(v)) return -1;
    size_t out_len = 0;
    const char *out = JS_ToCStringLen(g_ctx, &out_len, v);
    JS_FreeValue(g_ctx, v);
    if (!out) return -1;
    json_t *res = json_loadb(out, out_len, 0, NULL);
    JS_FreeCString(g_ctx, out);
    int solved = 0;
    for (int i = 0; i < count; i++) {
        const char *r = json_string_value(json_array_get(res, (size_t)i));
        if (r && strlen(r) < url_cap) {
            memcpy(urls[i], r, strlen(r) + 1);
            solved++;
        }
    }
    json_decref(res);

    JSValue info = eval_global("__vt.info()", 11, "info");
    const char *s = JS_IsException(info) ? NULL : JS_ToCString(g_ctx, info);
    vt_log("jsn: solved %d of %d links in %llu ms (transform %s)", solved,
           count, vt_log_ms() - t0, s ? s : "?");
    if (s) JS_FreeCString(g_ctx, s);
    JS_FreeValue(g_ctx, info);
    return solved;
}

typedef struct {
    const char *path;
    const char *id;
    char **urls;
    int count;
    size_t url_cap;
    int result;
} JsnJob;

static void *jsn_thread(void *opaque) {
    JsnJob *job = opaque;
    job->result = -1;
    if (g_rt) JS_UpdateStackTop(g_rt);
    if (!g_ctx || strcmp(g_loaded_id, job->id) != 0) {
        if (load_player(job->path, job->id) < 0) return NULL;
    }
    /* count 0: only load the player, ahead of the first video. */
    job->result = job->count > 0
                ? solve_locked(job->urls, job->count, job->url_cap) : 0;
    size_t used = memory_used();
    if (job->result < 0 || used > JSN_KEEP_LIMIT) {
        vt_log("jsn: freeing the engine (%u KB in use%s)",
               (unsigned)(used / 1024), job->result < 0 ? ", solve failed" : "");
        release_locked();
    }
    return NULL;
}

static int run_job(const char *player_path, const char *player_id,
                   char **urls, int count, size_t url_cap,
                   volatile int *cancel) {
    pthread_mutex_lock(&g_lock);
    g_cancel = cancel;
    JsnJob job = { player_path, player_id, urls, count, url_cap, -1 };
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, JSN_THREAD_STACK);
    pthread_t thread;
    int r = pthread_create(&thread, &attr, jsn_thread, &job);
    pthread_attr_destroy(&attr);
    if (r == 0) {
        pthread_join(thread, NULL);
    } else {
        vt_log("jsn: cannot start the solver thread (%d)", r);
    }
    g_cancel = NULL;
    pthread_mutex_unlock(&g_lock);
    return job.result;
}

int yt_jsn_solve(const char *player_path, const char *player_id, char **urls,
                 int count, size_t url_cap, volatile int *cancel) {
    if (count <= 0) return 0;
    return run_job(player_path, player_id, urls, count, url_cap, cancel);
}

int yt_jsn_prepare(const char *player_path, const char *player_id) {
    return run_job(player_path, player_id, NULL, 0, 0, NULL);
}
