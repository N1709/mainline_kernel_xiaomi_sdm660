#!/bin/bash
# Pack a single static init into a gzipped cpio initramfs.
# usage: mkinitramfs-whyred.sh OUT INIT [EXTRADIR]
set -euo pipefail
out=$1; init=$2; extra=${3:-}
d=$(mktemp -d)
trap "rm -rf $d" EXIT
mkdir -p "$d"/dev "$d"/proc "$d"/sys "$d"/tmp
cp "$init" "$d"/init
chmod 755 "$d"/init
if [ -n "$extra" ]; then cp -a "$extra"/. "$d"/; fi
(cd "$d" && find . -print0 | cpio --null -o -H newc --owner 0:0 2>/dev/null | gzip -9) > "$out"
ls -l "$out"
