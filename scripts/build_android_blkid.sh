#!/usr/bin/env bash
# Build the two AOSP shared libraries needed by mkfs.exfat, outside Soong.
set -euo pipefail

cc=${1:?usage: build_android_blkid.sh CLANG TARGET OUTPUT_DIR}
target=${2:?missing target}
out=${3:?missing output directory}
mkdir -p "$out"
cd "$out"

base=https://android.googlesource.com/platform/external/e2fsprogs
rev=ef148046cf58dc1009da35ed9edb7a7425e19f39
fetch() {
    curl --fail --silent --show-error --location --retry 3 --max-time 45 "$1"
}

# Only extract sources and headers. AOSP's own Android.bp files would
# otherwise be picked up by the exfatprogs validator.
for lib in uuid blkid; do
    mkdir -p "lib/$lib"
    fetch "$base/+archive/$rev/lib/$lib.tar.gz" |
        tar -xz -C "lib/$lib" --wildcards --no-wildcards-match-slash '*.c' '*.h'
done
for header in lib/config.h version.h; do
    fetch "$base/+/$rev/$header?format=TEXT" | base64 -d > "$header"
done

# Match the source lists from lib/{uuid,blkid}/Android.bp at the pinned revision.
flags=(--target="$target" -std=gnu11 -fPIC -shared -Ilib -Wl,--no-undefined)
"$cc" "${flags[@]}" -Wl,-soname,libext2_uuid.so -o libext2_uuid.so \
    lib/uuid/{clear,compare,copy,gen_uuid,isnull,pack,parse,unpack,unparse,uuid_time}.c
"$cc" "${flags[@]}" -Wl,-soname,libext2_blkid.so -o libext2_blkid.so \
    lib/blkid/{cache,dev,devname,devno,getsize,llseek,probe,read,resolve,save,tag,version}.c \
    -L. -lext2_uuid
