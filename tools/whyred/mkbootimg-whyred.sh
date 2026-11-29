#!/bin/sh
# Pack a boot image for the Xiaomi Redmi Note 5 / Note 5 Pro (whyred).
#
# whyred's ABL uses the legacy Android boot header (v0), which has no DTB
# field.  The board DTB therefore has to be appended to the gzipped kernel
# inside the kernel section, exactly like the vendor and postmarketOS images
# do.  The DTB must carry qcom,msm-id and qcom,board-id so that the ABL
# selects it.
#
# Usage:
#   mkbootimg-whyred.sh Image.gz board.dtb initramfs.cpio.gz out.img [cmdline]
#
# Environment:
#   MKBOOTIMG   mkbootimg binary (default: mkbootimg from PATH)

set -eu

if [ $# -lt 4 ]; then
	sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'
	exit 1
fi

image=$1
dtb=$2
ramdisk=$3
out=$4
cmdline=${5:-console=tty0 loglevel=8}

for f in "$image" "$dtb" "$ramdisk"; do
	[ -f "$f" ] || { echo "missing: $f" >&2; exit 1; }
done

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Header v0: DTB appended to the kernel payload, not passed via --dtb.
cat "$image" "$dtb" > "$tmp/kernel-dtb"

"${MKBOOTIMG:-mkbootimg}" \
	--kernel "$tmp/kernel-dtb" \
	--ramdisk "$ramdisk" \
	--cmdline "$cmdline" \
	--base 0x00000000 \
	--kernel_offset 0x00008000 \
	--ramdisk_offset 0x01000000 \
	--second_offset 0x00f00000 \
	--tags_offset 0x00000100 \
	--pagesize 4096 \
	--header_version 0 \
	-o "$out"

size=$(wc -c < "$out")
echo "$out: $size bytes"
# Some ABL builds reject a single fastboot download larger than 6 MiB.
if [ "$size" -gt 6291456 ]; then
	echo "warning: larger than 6 MiB; some whyred ABL builds reject fastboot boot" >&2
fi
