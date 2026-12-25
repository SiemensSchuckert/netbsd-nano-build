#!/usr/bin/env bash
# makeimg.sh - build the final 2-partition SD image and pack it:
#   partition 1: FAT32 boot partition   (diskp/upart.img)
#   partition 2: NetBSD userland        (diskp/netbsd-userland.img)
#   result:      licheerv/licheerv-n_e.tgz (contains licheerv-n_e.img)
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

BOOT="$DISKDIR/$UPART_IMG"
USERLAND="$DISKDIR/$USERLAND_IMG"
IMG="$WORKDIR/$FINAL_IMG_NAME"
ARCHIVE="$LICHEERV_DIR/$FINAL_ARCHIVE"
SEC=512

[ -f "$BOOT" ]     || die "boot partition image missing: $BOOT (run makeboot first)"
[ -f "$USERLAND" ] || die "NetBSD userland image missing: $USERLAND (run bul first)"
NBDISKLABEL="$BUK_DIR/tools/bin/nbdisklabel"
[ -x "$NBDISKLABEL" ] || die "nbdisklabel not found: $NBDISKLABEL (it is built by the buk step; run buk first)"
mkdir -p "$WORKDIR" "$DISKDIR" "$LICHEERV_DIR"

boot_secs=$(( ($(stat -c %s "$BOOT")     + SEC - 1) / SEC ))
user_secs=$(( ($(stat -c %s "$USERLAND") + SEC - 1) / SEC ))
p1_start=$ALIGN_SECTORS
p2_start=$(( (p1_start + boot_secs + ALIGN_SECTORS - 1) / ALIGN_SECTORS * ALIGN_SECTORS ))
total_secs=$(( p2_start + user_secs ))

log "partition 1: start=$p1_start sectors=$boot_secs  (type $BOOT_PART_TYPE)"
log "partition 2: start=$p2_start sectors=$user_secs  (type $USERLAND_PART_TYPE)"

rm -f "$IMG"
truncate -s $(( total_secs * SEC )) "$IMG"

sfdisk --quiet "$IMG" <<EOF
label: dos
unit: sectors

start=$p1_start, size=$boot_secs, type=$BOOT_PART_TYPE, bootable
start=$p2_start, size=$user_secs, type=$USERLAND_PART_TYPE
EOF

write_at() {   # write_at FILE START_SECTOR
    local off=$(( $2 * SEC ))
    if [ $(( off % 1048576 )) -eq 0 ]; then
        dd if="$1" of="$IMG" bs=1M seek=$(( off / 1048576 )) conv=notrunc status=none
    else
        dd if="$1" of="$IMG" bs=$SEC seek="$2" conv=notrunc status=none
    fi
}
log "writing partitions"
write_at "$BOOT"     "$p1_start"

cat > "$WORKDIR/userland-label.txt" <<EOF
type: ESDI
disk: licheerv
label: netbsd
flags:
bytes/sector: 512
sectors/track: 63
tracks/cylinder: 16
sectors/cylinder: 1008
cylinders: $(( total_secs / 1008 + 1 ))
total sectors: $total_secs
rpm: 3600
interleave: 1
trackskew: 0
cylinderskew: 0
headswitch: 0
track-to-track seek: 0
drivedata: 0

8 partitions:
 a:  $user_secs  $p2_start  4.2BSD  2048 16384 0
 c:  $user_secs  $p2_start  unused  0 0 0
 d:  $total_secs  0  unused  0 0 0
EOF

"$NBDISKLABEL" -M riscv -B le -R "$USERLAND" "$WORKDIR/userland-label.txt"

write_at "$USERLAND" "$p2_start"

log "partition table:"
sfdisk -l "$IMG" | sed 's/^/    /'

log "compressing -> $ARCHIVE"
rm -f "$ARCHIVE" "$ARCHIVE.part"
tar --sparse -czf "$ARCHIVE.part" -C "$WORKDIR" "$FINAL_IMG_NAME"
mv "$ARCHIVE.part" "$ARCHIVE"
log "done: $ARCHIVE"
log "flash:  tar -xzOf licheerv/$FINAL_ARCHIVE $FINAL_IMG_NAME | sudo dd of=/dev/sdX bs=4M status=progress conv=fsync"
