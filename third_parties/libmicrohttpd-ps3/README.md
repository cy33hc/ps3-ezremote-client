# libmicrohttpd 1.0.11 — PS3 port (build script + patches)

PS3 cross-build support for [GNU libmicrohttpd](https://www.gnu.org/software/libmicrohttpd/)
1.0.11 with the PS3DEV SDK (`powerpc64-ps3-elf-gcc` 13.2.0, PPU,
big-endian ELF64). **Hardware-verified**: the smoke-test server runs on a
real PS3 and answers HTTP requests.

## Files

| Path | What |
|---|---|
| `build-libmicrohttpd-ps3.sh` | patch + configure + build (+ install) script |
| `patches/0001-ps3-sockaddr-storage-tcp-nodelay-socketpair-hook.patch` | `mhd_sockets.h`: `sockaddr_storage`, `TCP_NODELAY`, socketpair hook |
| `patches/0002-ps3-socketpair-emulation-nonblocking.patch` | `mhd_sockets.c`: UDP-loopback socketpair emulation + `SO_NBIO` |
| `patches/0003-ps3-force-poll-backend.patch` | `daemon.c`: force the poll backend on PS3 |
| `compat/poll.h` | `#include <net/poll.h>` shim — enables the poll backend in configure |
| `examples/mhd_ps3_test.c` | minimal HTTP server; shows the required app pattern |

All source changes are guarded by `__lv2ppu__` (the macro the PS3DEV
compiler defines), so other platforms are unaffected.

## Build

```bash
source ~/bin/ps3.sh
./build-libmicrohttpd-ps3.sh ~/ps4projects/libmicrohttpd-1.0.11 --install
```

- `<source-dir>` is optional: the script falls back to
  `./libmicrohttpd-1.0.11`, `~/ps4projects/libmicrohttpd-1.0.11`, or
  extracting `~/ps4projects/libmicrohttpd-1.0.11.tar.gz`.
- `--install` copies `libmicrohttpd.a` and `microhttpd.h` into
  `$PS3DEV/portlibs/ppu` (override with `--prefix <dir>`).
- `--revert` undoes the patches; `--clean` removes `build-ps3/` first.
- Idempotent: already-applied patches are skipped.

## Using it in a PS3 homebrew project (e.g. ps3-ezremote-client)

Link with `-lmicrohttpd` (the project's `$(PORTLIBS)/include` and
`$(PORTLIBS)/lib` paths already cover it). Required in the app:

```c
#include <net/net.h>
#include <microhttpd.h>

int main (void)
{
  netInitialize ();            /* loads the sys_net module - MUST be first */
  signal (SIGPIPE, SIG_IGN);   /* no MSG_NOSIGNAL on PS3 */

  /* Use the poll backend.  The library force-upgrades to poll on PS3
     anyway, but MHD_USE_POLL_INTERNALLY makes it explicit. */
  daemon = MHD_start_daemon (MHD_USE_POLL_INTERNALLY, 28080,
                             NULL, NULL, &ahc, NULL, MHD_OPTION_END);
  ...
}
```

Packaging the app `.self` must go through the ppu_rules pipeline
(`strip → sprxlinker → make_self`); **`sprxlinker` is mandatory** — the SDK
libraries export their functions as `.opd`/stub descriptors, and skipping it
makes the app crash on its first SDK call, silently. A `ppu_rules` Makefile
does this automatically.

## Why the patches (all findings hardware-verified)

| Issue on PS3 | Fix in the patch set |
|---|---|
| No `socketpair()` / `pipe()` / `eventfd` in the SDK — libmicrohttpd needs one for ITC | UDP loopback "socketpair": two connected UDP sockets on `127.0.0.1` (verified: bind/connect/send/recv/poll all work on the console) |
| POSIX `socket()` returns huge tagged handles (`0x4000000F…`); `fd_set` is a bitmask, `FD_SET(handle)` writes out of bounds; the SDK's `select()` fails (`EINVAL`/`EBADF`) | Poll backend (`poll()` takes an explicit fd array and works with the handles); `compat/poll.h` shim makes configure enable it; `daemon.c` forces poll on `__lv2ppu__` |
| No `sockaddr_storage` in the SDK headers | RFC 2553 layout (128 B, 8-byte aligned, `ss_len`/`ss_family` at offsets 0/1 for the BSD sockaddr layout) — same as libsmb2's PS3 compat block |
| `fcntl()` fails on socket handles (`errno 88`); `SO_NBIO` works | Non-blocking set via `SO_NBIO` (plus a best-effort `fcntl` attempt) |
| No `netinet/tcp.h` | `TCP_NODELAY` defined as `1` (the stack accepts it; libsmb2 does the same) |
| No `MSG_NOSIGNAL` | Application must `signal (SIGPIPE, SIG_IGN)` |
| No GnuTLS for PS3 (upstream TLS is GnuTLS-only) | `--disable-https` |
| No IPv6 structs (`sockaddr_in6`) | IPv4 only — configure detects `HAVE_INET6` off |

## Hardware verification highlights (probe log)

```
P2 udp-bind-127 ret=0          UDP loopback bind works
P9 udp-send ret=1              ...
P10 udp-recv ret=1 byte='X'    UDP loopback data path works (ITC emulation)
P6 setsockopt-SO_NBIO ret=0    non-blocking via SO_NBIO works
P7 fcntl-F_GETFL errno=88      fcntl does NOT work on sockets
S1 select-null ret=-1 errno=22 select() rejects even an empty call
S2 poll-posix ret=1 revents=0x1 poll() WORKS with POSIX handles
T1..T7 tcp loopback            TCP socket API works
M1 MHD_start_daemon daemon=0x... daemon starts (poll backend)
                                curl -> HTTP/1.1 200 OK (repeated, stable)
```

## Configure flags used (see the script)

- `--host=powerpc64-ps3-elf`, `CC=powerpc64-ps3-elf-gcc`
- `CPPFLAGS/LDFLAGS`: SDK `ppu`/`portlibs` paths + `compat/` for `poll.h`
- `LIBS="-lnet -lsysmodule -lpthread"` (sockets need `sysModuleLoad`;
  `-lsysmodule`, PTE threads in `-lpthread`)
- `--enable-itc=socketpair mhd_cv_socketpair_usable=yes` (the link check
  cannot pass because `socketpair()` doesn't exist; the emulation never
  calls it)
- `--disable-doc --disable-examples --disable-tools --disable-curl --disable-https`
