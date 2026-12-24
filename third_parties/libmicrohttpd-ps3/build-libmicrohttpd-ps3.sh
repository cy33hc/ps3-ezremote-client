#!/usr/bin/env bash
# =============================================================================
# build-libmicrohttpd-ps3.sh
#
# Applies the PS3 port patches to a libmicrohttpd 1.0.11 source tree and
# cross-builds it with the PS3DEV toolchain (powerpc64-ps3-elf).
#
# Usage:
#   ./build-libmicrohttpd-ps3.sh [<source-dir>] [--prefix <dir>] [--install]
#                                [--revert] [--clean]
#
#   <source-dir>   libmicrohttpd 1.0.11 source tree (must contain configure
#                  and src/microhttpd). If omitted, the script tries
#                  ./libmicrohttpd-1.0.11, ~/ps4projects/libmicrohttpd-1.0.11,
#                  and extracting ~/ps4projects/libmicrohttpd-1.0.11.tar.gz
#                  into ./libmicrohttpd-1.0.11.
#   --prefix <dir> install prefix (default: $PS3DEV/portlibs/ppu)
#   --install      run `make install` after the build (libmicrohttpd.a +
#                  microhttpd.h into the prefix)
#   --revert       revert the patches and exit
#   --clean        remove the out-of-tree build directory before building
#
# Environment:
#   PSL1GHT / PS3DEV are required for the build. If unset, the script sources
#   ~/bin/ps3.sh when present. The script is idempotent: patches that are
#   already applied are skipped.
#
# Build notes (all hardware-verified on a real PS3):
#   - the SDK has no poll.h (only net/poll.h); compat/poll.h is a shim that
#     lets configure enable the poll backend (HAVE_POLL) - REQUIRED because
#     the SDK's select() is broken and POSIX socket handles (0x4000000F...)
#     cannot index fd_set bitmasks, while poll() works with them.
#   - the SDK has no socketpair()/pipe()/eventfd; the patches add a UDP
#     loopback socketpair emulation for libmicrohttpd's ITC.
#   - no GnuTLS for PS3 -> --disable-https.
#   - the SDK include/lib dirs are not on the compiler's default search path.
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_DIR="${SCRIPT_DIR}/patches"
COMPAT_DIR="${SCRIPT_DIR}/compat"

PATCH1="${PATCH_DIR}/0001-ps3-sockaddr-storage-tcp-nodelay-socketpair-hook.patch"
PATCH2="${PATCH_DIR}/0002-ps3-socketpair-emulation-nonblocking.patch"
PATCH3="${PATCH_DIR}/0003-ps3-force-poll-backend.patch"

SRC=""
PREFIX=""
DO_INSTALL=0
DO_REVERT=0
DO_CLEAN=0

usage() {
	sed -n '2,42p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' | sed '/^$/q'
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		-h|--help) usage; exit 0 ;;
		--revert) DO_REVERT=1 ;;
		--install) DO_INSTALL=1 ;;
		--clean) DO_CLEAN=1 ;;
		--prefix)
			[[ $# -ge 2 ]] || { echo "error: --prefix needs a directory" >&2; exit 1; }
			PREFIX="$2"; shift ;;
		-*) echo "error: unknown option '$1'" >&2; usage; exit 1 ;;
		*)
			if [[ -n "$SRC" ]]; then
				echo "error: only one source directory may be given" >&2
				exit 1
			fi
			SRC="$1" ;;
	esac
	shift
done

# --- locate the source tree --------------------------------------------------
if [[ -z "$SRC" ]]; then
	if [[ -f "./configure.ac" && -d "./src/microhttpd" ]]; then
		SRC="$PWD"
	elif [[ -d "./libmicrohttpd-1.0.11" ]]; then
		SRC="./libmicrohttpd-1.0.11"
	elif [[ -d "$HOME/ps4projects/libmicrohttpd-1.0.11" ]]; then
		SRC="$HOME/ps4projects/libmicrohttpd-1.0.11"
	elif [[ -f "$HOME/ps4projects/libmicrohttpd-1.0.11.tar.gz" ]]; then
		echo "Extracting libmicrohttpd-1.0.11.tar.gz into ./libmicrohttpd-1.0.11 ..."
		tar xzf "$HOME/ps4projects/libmicrohttpd-1.0.11.tar.gz"
		SRC="./libmicrohttpd-1.0.11"
	else
		echo "error: no libmicrohttpd source directory given/found" >&2
		usage
		exit 1
	fi
fi

if [[ ! -d "$SRC" ]]; then
	echo "error: '$SRC' is not a directory" >&2
	exit 1
fi
SRC="$(cd "$SRC" && pwd)"

for f in configure.ac src/microhttpd/mhd_sockets.h src/microhttpd/mhd_sockets.c src/microhttpd/daemon.c; do
	if [[ ! -f "$SRC/$f" ]]; then
		echo "error: '$SRC/$f' not found - is this a libmicrohttpd source tree?" >&2
		exit 1
	fi
done

for p in "$PATCH1" "$PATCH2" "$PATCH3"; do
	[[ -f "$p" ]] || { echo "error: missing patch file '$p'" >&2; exit 1; }
done
[[ -f "$COMPAT_DIR/poll.h" ]] || { echo "error: missing '$COMPAT_DIR/poll.h'" >&2; exit 1; }

command -v patch >/dev/null 2>&1 || { echo "error: 'patch' is not installed" >&2; exit 1; }

# --- PS3 environment ----------------------------------------------------------
if [[ -z "${PS3DEV:-}" ]]; then
	if [[ -f "$HOME/bin/ps3.sh" ]]; then
		echo "Sourcing $HOME/bin/ps3.sh for the PS3 environment..."
		# shellcheck disable=SC1090
		source "$HOME/bin/ps3.sh"
	fi
fi
if [[ -z "${PS3DEV:-}" ]]; then
	echo "error: PS3DEV is not set; source your PS3 environment first" >&2
	exit 1
fi
: "${PREFIX:=$PS3DEV/portlibs/ppu}"

# --- patch helpers -----------------------------------------------------------
have_patch1() { grep -q '__lv2ppu__' "$SRC/src/microhttpd/mhd_sockets.h"; }
have_patch2() { grep -q 'MHD_ps3_socket_pair_nblk_' "$SRC/src/microhttpd/mhd_sockets.c"; }
have_patch3() { grep -q '__lv2ppu__' "$SRC/src/microhttpd/daemon.c"; }

apply_patch() {
	local patch_file="$1" check_cmd="$2" name="$3"
	if eval "$check_cmd"; then
		echo "  [skip] ${name} (already applied)"
		return 0
	fi
	echo "  [apply] ${name}"
	if ! patch -d "$SRC" -p1 --forward --batch --no-backup-if-mismatch < "$patch_file"; then
		echo "error: failed to apply ${name}" >&2
		exit 1
	fi
	if ! eval "$check_cmd"; then
		echo "error: ${name} applied but verification marker is missing" >&2
		exit 1
	fi
}

revert_patch() {
	local patch_file="$1" check_cmd="$2" name="$3"
	if ! eval "$check_cmd"; then
		echo "  [skip] ${name} (not applied)"
		return 0
	fi
	echo "  [revert] ${name}"
	patch -d "$SRC" -p1 --reverse --batch --no-backup-if-mismatch < "$patch_file"
}

# --- run ---------------------------------------------------------------------
echo "libmicrohttpd source: $SRC"

if [[ $DO_REVERT -eq 1 ]]; then
	echo "Reverting libmicrohttpd PS3 patches..."
	revert_patch "$PATCH3" have_patch3 "force poll backend"
	revert_patch "$PATCH2" have_patch2 "socketpair emulation + non-blocking"
	revert_patch "$PATCH1" have_patch1 "sockaddr_storage / TCP_NODELAY / hook"
	echo "Done. Rebuild the library to restore the original (unusable on PS3) binary."
	exit 0
fi

echo "Applying libmicrohttpd PS3 patches..."
apply_patch "$PATCH1" have_patch1 "sockaddr_storage / TCP_NODELAY / socketpair hook (mhd_sockets.h)"
apply_patch "$PATCH2" have_patch2 "UDP-loopback socketpair emulation + SO_NBIO (mhd_sockets.c)"
apply_patch "$PATCH3" have_patch3 "force poll backend (daemon.c)"
echo "Patches applied successfully."

BUILD_DIR="$SRC/build-ps3"
if [[ $DO_CLEAN -eq 1 ]]; then
	rm -rf "$BUILD_DIR"
fi
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

# Cross-configure (out-of-tree).
#   --enable-itc=socketpair + mhd_cv_socketpair_usable=yes:
#       socketpair() itself does not exist in the SDK; the cache variable
#       pre-seeds the link check (the emulation never calls socketpair()).
#   compat/ on the include path: poll.h shim -> net/poll.h -> HAVE_POLL.
"$SRC/configure" \
	--host=powerpc64-ps3-elf \
	--prefix="$PREFIX" \
	CC=powerpc64-ps3-elf-gcc \
	CFLAGS="-O2" \
	CPPFLAGS="-I$COMPAT_DIR -I$PS3DEV/ppu/include -I$PS3DEV/portlibs/ppu/include" \
	LDFLAGS="-L$PS3DEV/ppu/lib -L$PS3DEV/portlibs/ppu/lib" \
	LIBS="-lnet -lsysmodule -lpthread" \
	--enable-itc=socketpair \
	mhd_cv_socketpair_usable=yes \
	--disable-doc --disable-examples --disable-tools --disable-curl --disable-https

make -j"$(nproc)"

if [[ $DO_INSTALL -eq 1 ]]; then
	make install
	echo "Installed libmicrohttpd.a + microhttpd.h into $PREFIX"
fi

echo "Done."
echo "  Build dir : $BUILD_DIR"
echo "  Library   : $BUILD_DIR/src/microhttpd/.libs/libmicrohttpd.a"
echo "  Prefix    : $PREFIX (use --install to install)"
