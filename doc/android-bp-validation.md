# Android.bp lightweight validation

## Goal

The Android build system normally requires a large AOSP checkout and builds a
global module dependency graph.  exfatprogs uses only a small subset of Soong's
`Android.bp` syntax, so a full Android source tree is unnecessary for a quick
pre-release compile check.

The lightweight validator follows this pipeline:

1. Find the `Android.bp` files below the exfatprogs source tree.
2. Parse the supported `cc_*` modules and resolve their `defaults`, source files,
   header libraries, static libraries, and explicitly mapped shared libraries.
3. Generate a small Ninja build graph for the requested executable and its
   static dependencies.
4. Invoke Clang and `llvm-ar` through Ninja.
5. Fail on unsupported module types or properties instead of silently ignoring
   them.

This is intended to catch changes such as missing source files, invalid module
references, unsupported Blueprint properties, compilation failures, and link
failures.  It is not a complete replacement for a Soong build inside AOSP.

## Files

- `scripts/android_bp_to_ninja.py`: parses the supported Blueprint subset and
  generates `build.ninja`.
- `.github/workflows/android-integration.yml` runs the regression tests and
  builds six tools with the Android NDK on pushes to `master` and
  `exfat-next`. Manual builds run only on `exfat-next`.
- `scripts/build_android_blkid.sh` builds the AOSP shared libraries
  `libext2_uuid.so` and `libext2_blkid.so` for the same target as mkfs.

## Prerequisites for a local Linux check

On x86-64 Debian or Ubuntu:

```sh
sudo apt-get update
sudo apt-get install -y clang binutils ninja-build python3 file libblkid-dev
```

Run all commands below from the exfatprogs repository root.

Run the parser and incremental build tests with the host toolchain:

```sh
python3 -B scripts/test_android_bp_to_ninja.py
```

## Quick host-build validation

The examples write generated files to `android_out/` in the repository root.
Git may list this directory as untracked. Keep it out of your commits.

```sh
out="$PWD/android_out"

python3 scripts/android_bp_to_ninja.py \
  --root . \
  --out "$out" \
  --cc clang \
  --ar ar \
  --target x86_64-linux-gnu \
  --module fsck.exfat

ninja -f "$out/build.ninja" -v
file "$out/bin/fsck.exfat"
```

For `mkfs.exfat`, map the Soong shared-library name to the host `libblkid`
linker argument and provide its exported header directory:

```sh
out="$PWD/android_out"

python3 scripts/android_bp_to_ninja.py \
  --root . \
  --out "$out" \
  --cc clang \
  --shared-include libext2_blkid=/usr/include/blkid \
  --ar ar \
  --target x86_64-linux-gnu \
  --module mkfs.exfat \
  --shared-lib libext2_blkid=-lblkid

ninja -f "$out/build.ninja" -v
file "$out/bin/mkfs.exfat"
ldd "$out/bin/mkfs.exfat"
```

The generated Ninja file sets `builddir` to `android_out`, so `.ninja_log`,
`.ninja_deps`, objects, libraries, and binaries all remain below that directory.

## Android NDK validation

Set `ANDROID_NDK_HOME` to an installed NDK. The helper uses Bash, curl, GNU
tar and base64 to fetch the blkid and uuid subtrees and two headers from a
pinned AOSP e2fsprogs revision. The host libblkid cannot be linked into an
Android executable. All dependency sources and outputs stay in `android_out/`.

```sh
toolchain="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64"
out="$PWD/android_out"
deps="$out/e2fsprogs"
target=aarch64-linux-android24
bash scripts/build_android_blkid.sh "$toolchain/bin/clang" "$target" "$deps"

python3 scripts/android_bp_to_ninja.py \
  --root . \
  --out "$out" \
  --cc "$toolchain/bin/clang" \
  --ar "$toolchain/bin/llvm-ar" \
  --target "$target" \
  --shared-include "libext2_blkid=$deps/lib" \
  --shared-include "libext2_blkid=$deps/lib/blkid" \
  --shared-lib "libext2_blkid=$deps/libext2_blkid.so" \
  --module mkfs.exfat --module fsck.exfat --module dump.exfat --module tune.exfat \
  --module exfatlabel --module exfat2img

ninja -f "$out/build.ninja" -v
"$toolchain/bin/llvm-readelf" -d "$out/bin/mkfs.exfat" | grep -F '[libext2_blkid.so]'
"$toolchain/bin/llvm-readelf" -d "$deps/libext2_blkid.so" | grep -F '[libext2_uuid.so]'
for tool in mkfs.exfat fsck.exfat dump.exfat tune.exfat exfatlabel exfat2img; do
  "$toolchain/bin/llvm-readelf" --file-header "$out/bin/$tool"
done
```

Each ELF header should report AArch64. CI checks both dynamic dependencies
of the mkfs build chain. It does not run mkfs on a device. CI skips compiling
`defrag.exfat` because it calls `exfat_write_checksum_sector` with the old
argument list.

## Validating selected modules

`--module` may be repeated to generate rules for more than one executable:

```sh
out="$PWD/android_out"
python3 scripts/android_bp_to_ninja.py \
  --root . \
  --out "$out" \
  --cc clang \
  --ar ar \
  --target x86_64-linux-gnu \
  --module fsck.exfat \
  --module dump.exfat
```

If no `--module` option is supplied, the script attempts to generate all
supported buildable modules.  Explicit module selection is recommended for CI
because external Soong shared libraries must be mapped deliberately.

## Scope and limitations

- The parser intentionally supports only the `Android.bp` subset used by
  exfatprogs; it is not a general Blueprint or Soong implementation.
- Product variables, namespaces, generated sources, APEX packaging, and the
  complete Android module graph are outside its scope.
- Shared library names are checked across all modules. Names outside the NDK
  mappings and the known AOSP dependency `libext2_blkid` require an explicit
  `--shared-lib NAME=LINK_ARG` mapping. Use `--shared-include NAME=DIR` for
  each header directory exported by the library. Use an absolute path for a
  shared object so that Ninja relinks its consumers when it changes.
- A successful host build validates the graph and C compilation, but it does
  not prove Android ABI compatibility.  The NDK build in CI provides that
  additional check for the six selected binaries.
