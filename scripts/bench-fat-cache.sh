#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Reproducer for the fsck FAT block cache benchmark.  It creates a
# deterministic 2 TiB sparse exFAT image (unless --image is given), runs
# fsck.exfat -n on it, and prints raw timing and I/O statistics as CSV.
#
# Example:
#   ./configure --enable-tests --enable-iostats
#   make -j$(nproc)
#   scripts/bench-fat-cache.sh --cold \
#       --fsck baseline=/path/to/upstream/fsck/fsck.exfat \
#       --fsck patched=./fsck/fsck.exfat
#
# Build variants for the slot/block-size sweep with:
#   make -C lib clean && make -C fsck clean
#   make -C lib CFLAGS="-O2 -DEXFAT_FAT_CACHE_MAX_SLOTS=512"
#   make -C fsck
set -euo pipefail

script_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root_dir=$(cd "$script_dir/.." && pwd)
work_dir=""
image=""
repeat=5
cold=0
keep=0
declare -a fsck_specs=()

usage()
{
	cat >&2 <<EOF
usage: $0 [options]
  --fsck LABEL=PATH   fsck.exfat binary to measure (repeatable; default:
                      patched=$root_dir/fsck/fsck.exfat)
  --image FILE        use an existing deterministic image instead of creating one
  --workdir DIR       working directory (default: mktemp -d)
  --repeat N          warm runs per binary (default: 5)
  --cold              also run after posix_fadvise(POSIX_FADV_DONTNEED)
  --keep              keep generated work directory and image
EOF
	exit 1
}

while [ $# -gt 0 ]; do
	case "$1" in
	--fsck)
		[ $# -ge 2 ] || usage
		fsck_specs+=("$2")
		shift 2
		;;
	--image)
		[ $# -ge 2 ] || usage
		image=$2
		shift 2
		;;
	--workdir)
		[ $# -ge 2 ] || usage
		work_dir=$2
		shift 2
		;;
	--repeat)
		[ $# -ge 2 ] || usage
		repeat=$2
		shift 2
		;;
	--cold)
		cold=1
		shift
		;;
	--keep)
		keep=1
		shift
		;;
	-h|--help)
		usage
		;;
	*)
		usage
		;;
	esac
done

if [ ${#fsck_specs[@]} -eq 0 ]; then
	if [ ! -x "$root_dir/fsck/fsck.exfat" ]; then
		echo "no fsck.exfat binary given and $root_dir/fsck/fsck.exfat not built" >&2
		exit 1
	fi
	fsck_specs+=("patched=$root_dir/fsck/fsck.exfat")
fi

cleanup()
{
	if [ "$keep" -eq 0 ] && [ -n "$work_dir" ] && [ -d "$work_dir" ]; then
		rm -rf "$work_dir"
	fi
}
trap cleanup EXIT

if [ -z "$work_dir" ]; then
	work_dir=$(mktemp -d)
fi
mkdir -p "$work_dir"

if [ -z "$image" ]; then
	image="$work_dir/fat-cache.img"
	mkfs=${MKFS_EXFAT:-"$root_dir/mkfs/mkfs.exfat"}
	if [ ! -x "$mkfs" ]; then
		echo "mkfs.exfat not found at $mkfs (set MKFS_EXFAT)" >&2
		exit 1
	fi
	truncate -s 2T "$image"
	"$mkfs" -q -P none -U 00112233-4455-6677-8899-aabbccddeeff \
		-i 0x12345678 -c 128K "$image"
	python3 "$script_dir/make-fat-cache-image.py" "$image"
fi

cc=${CC:-cc}
helper="$work_dir/libpreadcount.so"
"$cc" -shared -fPIC -O0 -o "$helper" "$script_dir/preadcount.c" -ldl

evict_cache()
{
	python3 - "$image" <<'PY'
import os
import sys
fd = os.open(sys.argv[1], os.O_RDONLY)
os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
os.close(fd)
PY
}

now_ns()
{
	date +%s%N
}

elapsed_s()
{
	awk -v a="$1" -v b="$2" 'BEGIN { printf "%.4f", (b - a) / 1000000000 }'
}

run_timed()
{
	local exe=$1 mode=$2 run=$3 label=$4
	local out="$work_dir/out.$$"
	local t0 t1 rc elapsed

	if [ "$mode" = cold ]; then
		evict_cache
	fi
	t0=$(now_ns)
	set +e
	"$exe" -n "$image" >"$out" 2>&1
	rc=$?
	set -e
	t1=$(now_ns)
	elapsed=$(elapsed_s "$t0" "$t1")
	if [ "$rc" -ne 0 ] || ! grep -q ': clean\.' "$out"; then
		echo "$label,$mode,$run,$elapsed,$rc,,,,,,failed"
		sed 's/^/  fsck: /' "$out" >&2
		rm -f "$out"
		exit 1
	fi
	echo "$label,$mode,$run,$elapsed,$rc,,,,,,clean"
	rm -f "$out"
}

measure()
{
	local exe=$1 label=$2
	local out="$work_dir/out.$$"
	local line calls bytes vmpeak vmhwm iobytes

	PREADCOUNT=1 LD_PRELOAD="$helper" "$exe" -n "$image" >/dev/null 2>"$out"
	line=$(grep '^PREADCOUNT ' "$out" | tail -1)
	calls=$(sed -n 's/.*calls=\([0-9][0-9]*\).*/\1/p' <<<"$line")
	bytes=$(sed -n 's/.*bytes=\([0-9][0-9]*\).*/\1/p' <<<"$line")
	vmpeak=$(sed -n 's/.*vmpeak_kb=\([0-9][0-9]*\).*/\1/p' <<<"$line")
	vmhwm=$(sed -n 's/.*vmhwm_kb=\([0-9][0-9]*\).*/\1/p' <<<"$line")

	EXFAT_PRINT_IOSTAT=1 "$exe" -n "$image" >"$out" 2>&1
	iobytes=$(awk '
		/^  read:/ {
			for (i = 1; i <= NF; i++)
				if ($i ~ /s$/) {
					print $(i + 1)
					exit
				}
		}' "$out")
	if ! grep -q ': clean\.' "$out"; then
		echo "$label,iostat,,,,,$iobytes,,,,"
		rm -f "$out"
		exit 1
	fi
	echo "$label,measure,1,,0,$calls,$bytes,$iobytes,$vmpeak,$vmhwm,clean"
	rm -f "$out"
}

header="label,mode,run,elapsed_s,rc,pread_calls,pread_bytes,"
header+="iostat_read_bytes,vmpeak_kb,vmhwm_kb,result"
echo "$header"
for spec in "${fsck_specs[@]}"; do
	label=${spec%%=*}
	exe=${spec#*=}
	if [ ! -x "$exe" ]; then
		echo "fsck binary not executable: $exe" >&2
		exit 1
	fi
	for ((run = 1; run <= repeat; run++)); do
		run_timed "$exe" warm "$run" "$label"
	done
	if [ "$cold" -eq 1 ]; then
		for ((run = 1; run <= repeat; run++)); do
			run_timed "$exe" cold "$run" "$label"
		done
	fi
	measure "$exe" "$label"
done
