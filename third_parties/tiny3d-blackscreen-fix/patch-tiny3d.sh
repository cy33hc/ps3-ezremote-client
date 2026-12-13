#!/usr/bin/env bash
# =============================================================================
# patch-tiny3d.sh
#
# Patches a tiny3D source tree to fix the black-screen / hang on PS3 with the
# GCC 13 "ps3dev" toolchain (ps3toolchain / ps3libraries builds).
#
# Bug:
#   tiny3D's put_vertex() copies 16-byte vertex data with plain float stores.
#   GCC 13 merges those into 8-byte `std`/`stdx` stores. tiny3D's vertex stride
#   is 20 bytes (28 with texture), so the second vertex's position is written
#   at a non-8-byte-aligned offset. The Cell PPU faults on unaligned
#   doubleword stores -> black screen / hang on the first frame.
#   Also, the RSX local-memory base returned by gcmGetConfiguration may be
#   sign-extended to 64 bits (0xFFFFFFFFC0000000); tiny3D must zero-extend it
#   to the real 32-bit effective address before using it as a heap pointer.
#
# Fixes (in order):
#   0001-put-vertex-4-byte-stores.patch  -> volatile float/u32 stores (stfs/stwx)
#   0002-rsx-heap-base-32bit.patch       -> zero-extend the RSX heap base
#
# Usage:
#   ./patch-tiny3d.sh <path-to-tiny3d> [--build] [--install]
#   ./patch-tiny3d.sh <path-to-tiny3d> --revert
#
#   <path-to-tiny3d>  tiny3D source tree (must contain lib/source/tiny3d.c)
#   --build           run `make` in lib/ after patching
#   --install         run `make install` (implies --build); installs the
#                     rebuilt libtiny3d.a into $PS3DEV/portlibs/ppu
#   --revert          undo the patches
#
# Environment:
#   PSL1GHT / PS3DEV are required for --build/--install. If unset, the script
#   sources ~/bin/ps3.sh when present.
#
# The script is idempotent: patches that are already applied are skipped.
# =============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_DIR="${SCRIPT_DIR}/patches"

PATCH1="${PATCH_DIR}/0001-put-vertex-4-byte-stores.patch"
PATCH2="${PATCH_DIR}/0002-rsx-heap-base-32bit.patch"

MARKER1='volatile float \*f_address_v'
MARKER2='(u32)(u64)heap_pointer'

SRC=""
DO_REVERT=0
DO_BUILD=0
DO_INSTALL=0

usage() {
	sed -n '2,40p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//' | sed '/^$/q'
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		-h|--help) usage; exit 0 ;;
		--revert) DO_REVERT=1 ;;
		--build) DO_BUILD=1 ;;
		--install) DO_BUILD=1; DO_INSTALL=1 ;;
		-*) echo "error: unknown option '$1'" >&2; usage; exit 1 ;;
		*)
			if [[ -n "$SRC" ]]; then
				echo "error: only one source directory may be given" >&2
				exit 1
			fi
			SRC="$1"
			;;
	esac
	shift
done

if [[ -z "$SRC" ]]; then
	if [[ -f "./lib/source/tiny3d.c" ]]; then
		SRC="$PWD"
	else
		echo "error: no tiny3D source directory given" >&2
		usage
		exit 1
	fi
fi

if [[ ! -d "$SRC" ]]; then
	echo "error: '$SRC' is not a directory" >&2
	exit 1
fi
SRC="$(cd "$SRC" && pwd)"

for f in lib/source/tiny3d.c lib/source/mm.c; do
	if [[ ! -f "$SRC/$f" ]]; then
		echo "error: '$SRC/$f' not found - is this a tiny3D source tree?" >&2
		exit 1
	fi
done

for p in "$PATCH1" "$PATCH2"; do
	[[ -f "$p" ]] || { echo "error: missing patch file '$p'" >&2; exit 1; }
done

command -v patch >/dev/null 2>&1 || { echo "error: 'patch' is not installed" >&2; exit 1; }

# --- helpers -----------------------------------------------------------------
have_marker1() { grep -q "$MARKER1" "$SRC/lib/source/tiny3d.c"; }
have_marker2() { grep -q "$MARKER2" "$SRC/lib/source/mm.c"; }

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
echo "tiny3D source: $SRC"

if [[ $DO_REVERT -eq 1 ]]; then
	echo "Reverting tiny3D black-screen fixes..."
	revert_patch "$PATCH2" have_marker2 "RSX heap base zero-extension"
	revert_patch "$PATCH1" have_marker1 "put_vertex 4-byte stores"
	echo "Done. Rebuild the library to restore the original (buggy) binary."
	exit 0
fi

echo "Applying tiny3D black-screen fixes..."
apply_patch "$PATCH1" have_marker1 "put_vertex 4-byte stores (unaligned std fix)"
apply_patch "$PATCH2" have_marker2 "RSX heap base zero-extension"
echo "Patches applied successfully."

if [[ $DO_BUILD -eq 1 ]]; then
	if [[ -z "${PSL1GHT:-}" ]]; then
		if [[ -f "$HOME/bin/ps3.sh" ]]; then
			echo "Sourcing $HOME/bin/ps3.sh for the PS3 environment..."
			source "$HOME/bin/ps3.sh"
		fi
	fi
	if [[ -z "${PSL1GHT:-}" ]]; then
		echo "error: PSL1GHT is not set; source your PS3 environment first" >&2
		exit 1
	fi

	echo "Rebuilding tiny3D (make clean && make)..."
	make -C "$SRC/lib" clean
	make -C "$SRC/lib" -j"$(nproc)"

	if [[ $DO_INSTALL -eq 1 ]]; then
		echo "Installing libtiny3d.a into ${PSL1GHT}/portlibs/ppu ..."
		make -C "$SRC/lib" install
		echo "Installed. Relink/recompile the projects that use tiny3D."
	fi
fi

echo "Done."
