# tiny3D black-screen fix (GCC 13 / ps3dev toolchain)

Patch set + helper script for the tiny3D library used by PS3/PSL1GHT projects.

## Symptom

On the newer "ps3dev" SDK (GCC 13.2.0 / binutils 2.42, built from
ps3toolchain), PS3 homebrew that uses tiny3D renders a **black screen and
hangs** on the first frame. Even the stock tiny3D samples (`sprites2D`, etc.)
are affected, so it is a library/toolchain problem, not an application bug.

## Root cause

`lib/source/tiny3d.c: put_vertex()`

- tiny3D writes each vertex field with plain float/u32 stores. The vertex
  stride is 20 bytes (28 with texture).
- GCC 13 merges the 16-byte position copy into 8-byte `std`/`stdx` stores.
- Vertex 1 (and every later vertex) starts at a non-8-byte-aligned offset
  (20), and the Cell PPU faults on unaligned doubleword stores
  (byte/word stores at the same address are fine, which is why the crash
  appears only at the *second* flushed vertex).

`lib/source/mm.c: rsxtiny_MemAlign()`

- `gcmGetConfiguration()` can report the RSX local-memory base sign-extended
  to 64 bits (`0xFFFFFFFFC0000000`). tiny3D used that value verbatim as its
  heap pointer. It must be zero-extended to the real 32-bit effective
  address (`0xC0000000`).

## Fixes

| Patch | Effect |
|---|---|
| `0001-put-vertex-4-byte-stores.patch` | stores go through `volatile float*/u32*`, forcing 4-byte `stfs`/`stwx` stores (no unaligned 8-byte `std`) |
| `0002-rsx-heap-base-32bit.patch` | zero-extends the RSX heap base to 32 bits |

## Usage

Apply to any tiny3D source tree (a git checkout, a downloaded release, or the
copy ps3libraries extracts from `archives/tiny3d.tar.gz`):

```bash
# just patch the sources
./patch-tiny3d.sh /path/to/tiny3D

# patch, rebuild libtiny3d.a and install it into $PS3DEV/portlibs/ppu
source ~/bin/ps3.sh
./patch-tiny3d.sh /path/to/tiny3D --install

# undo
./patch-tiny3d.sh /path/to/tiny3D --revert
```

Notes:

- The script is idempotent — already-applied patches are skipped.
- `--build` runs `make -C <src>/lib`; `--install` (implies build) runs
  `make -C <src>/lib install`, which copies `libtiny3d.a` and the headers into
  `$PS3DEV/portlibs/ppu`.
- After installing, relink any projects that use tiny3D (e.g. `make clean &&
  make` in the project).
- Missing environment variables: the script sources `~/bin/ps3.sh` when
  `PSL1GHT` is unset.

## Typical recovery flow (rebuilt SDK / ps3libraries)

```bash
# ps3libraries keeps its extracted source in build/tiny3d
cd ~/ps4projects/ps3libraries/build/tiny3d
~/ps4projects/ps3-ezremote-client/third_parties/tiny3d-blackscreen-fix/patch-tiny3d.sh . --install
```
