#!/usr/bin/env bash
# dtcomp.sh - compile the device tree: netbsd/licheerv-nano-e.dts -> .dtb
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

DTS="$NETBSD_DIR/$NETBSD_DTS"
DTB="$NETBSD_DIR/$NETBSD_DTB"

command -v dtc >/dev/null 2>&1 || die "dtc not found (sudo apt install device-tree-compiler)"
[ -f "$DTS" ] || die "device tree source not found: $DTS"

log "dtc $DTS -> $DTB"
dtc -I dts -O dtb -o "$DTB" "$DTS"
ls -l "$DTB"
