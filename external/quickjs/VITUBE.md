# QuickJS (vendored)

The JavaScript engine ViTube uses to run YouTube's TV player script and solve
the `n` challenge on stream links (src/yt/jsn.c).

- Source: https://github.com/bellard/quickjs, commit
  f0fd61a8dcbd85ab6cacd6fb48bef919c0bb6930 (2026-12-28, VERSION 2026-06-04).
- License: MIT (LICENSE).
- Only the engine core is here: no quickjs-libc, no Intl/Temporal, no tools.

Changes for the Vita, all in quickjs.c:

1. `#include <fenv.h>` removed: nothing in the file uses it, and the header
   is not guaranteed in the Vita's newlib.
2. `__vita__` joins the Linux branch that includes `<malloc.h>`, so
   `malloc_usable_size` is declared (newlib provides it) and the runtime's
   memory accounting and limit work.
3. `CONFIG_ATOMICS` is off on `__vita__`: `Atomics.wait` needs pthread
   condition variables with `CLOCK_MONOTONIC` timeouts, and the player does
   not use Atomics.
4. `getTimezoneOffset` returns 0 on `__vita__`: newlib's `struct tm` has no
   `tm_gmtoff`. Dates run in UTC, which nothing in the player relies on.

5. A no-op `js_atomics_free_waiters` without `CONFIG_ATOMICS`: upstream
   defines it only with Atomics on but calls it from `JS_FreeRuntime` either
   way.
