#!/usr/bin/env bash
# bul.sh - build the NetBSD userland partition image (FFS) from base.tgz + etc.tgz
#          -> diskp/netbsd-userland.img
# Needs root (file ownership inside the image); re-runs itself through sudo.
if [ "$(id -u)" -ne 0 ]; then
    exec sudo -E bash "${BASH_SOURCE[0]}" "$@"
fi
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

OUT_IMG="$DISKDIR/$USERLAND_IMG"
IMG_SIZE="$USERLAND_IMG_SIZE"
WORK_DIR="$BUL_DIR"
SETS="$NB_SETS"

# ---------------------------------------------------------------- host tools
need_pkgs=()
command -v curl   >/dev/null || need_pkgs+=(curl)
command -v tar    >/dev/null || need_pkgs+=(tar)
command -v makefs >/dev/null || need_pkgs+=(makefs)
if [ "${#need_pkgs[@]}" -gt 0 ]; then
    log "installing host packages: ${need_pkgs[*]}"
    apt-get update
    apt-get install -y "${need_pkgs[@]}" ca-certificates
fi
command -v makefs >/dev/null || die "'makefs' (NetBSD makefs) is not available on this host; install or build it and re-run"

# ---------------------------------------------------------------- download
mkdir -p "$WORK_DIR" "$DISKDIR"
for s in $SETS; do
    if [ ! -s "$WORK_DIR/$s" ]; then
        log "downloading $s"
        curl -fL --retry 3 -o "$WORK_DIR/$s.part" "$NB_SETS_URL/$s"
        mv "$WORK_DIR/$s.part" "$WORK_DIR/$s"
    fi
    gzip -t "$WORK_DIR/$s"
done

# ---------------------------------------------------------------- extract
ROOT="$(mktemp -d -p "$WORK_DIR" rootfs.XXXXXX)"
trap 'rm -rf "$ROOT"' EXIT

for s in $SETS; do
    log "extracting $s"
    tar -xzpf "$WORK_DIR/$s" -C "$ROOT" --numeric-owner
done

# ---------------------------------------------------------------- helpers
ensure_nl() {   # make sure file exists and ends with a newline
    [ -e "$1" ] || : > "$1"
    if [ -s "$1" ] && [ -n "$(tail -c1 "$1")" ]; then echo >> "$1"; fi
}

set_conf() {    # set_conf FILE KEY VALUE  -> replaces any KEY=... line, appends KEY=VALUE
    local f="$1" k="$2" v="$3"
    ensure_nl "$f"
    sed -i "/^[[:space:]]*${k}=/d" "$f"
    printf '%s=%s\n' "$k" "$v" >> "$f"
}

append_line() { # append_line FILE LINE
    ensure_nl "$1"
    printf '%s\n' "$2" >> "$1"
}

ETC="$ROOT/etc"
VAR="$ROOT/var"

# ---------------------------------------------------------------- configuration
log "configuring system"

# /etc/pkg_install.conf
append_line "$ETC/pkg_install.conf" "PKG_PATH=${NB_PKG_PATH_URL}"

# /etc/rc.conf
set_conf "$ETC/rc.conf" rc_configured YES
set_conf "$ETC/rc.conf" resize_root NO
set_conf "$ETC/rc.conf" growdisk YES
set_conf "$ETC/rc.conf" hostname '"netbsd-rv"'
set_conf "$ETC/rc.conf" makemandb NO
set_conf "$ETC/rc.conf" no_swap YES
set_conf "$ETC/rc.conf" postfix NO
set_conf "$ETC/rc.conf" sshd YES
set_conf "$ETC/rc.conf" ntpd YES
set_conf "$ETC/rc.conf" ifconfig_awge0 '"up"'
set_conf "$ETC/rc.conf" '#dhcpcd_flags' '"awge0"'
set_conf "$ETC/rc.conf" ifconfig_usbg0 '"inet 169.254.0.1 netmask 255.255.0.0"'
set_conf "$ETC/rc.conf" dhcpcd YES
set_conf "$ETC/rc.conf" firstboot YES      # enables /etc/rc.d/firstboot (see below)

# /etc/daily.conf
set_conf "$ETC/daily.conf" run_makemandb NO
set_conf "$ETC/daily.conf" check_mailq NO

# /etc/weekly.conf
set_conf "$ETC/weekly.conf" rebuild_mandb NO
set_conf "$ETC/weekly.conf" rebuild_locatedb NO

# /var/cron/tabs/root
sed -i '/sendmail/ s/^[[:space:]]*[^#[:space:]]/#&/' "$VAR/cron/tabs/root"

# /etc/sysctl.conf
append_line "$ETC/sysctl.conf" "#"
append_line "$ETC/sysctl.conf" "#hw.gpioleds0.mode=activity"

# /etc/ntp.conf: extra servers, 'tinker panic' -> 0
append_line "$ETC/ntp.conf" "server 216.239.35.0 iburst"
append_line "$ETC/ntp.conf" "server 129.6.15.25 iburst"
if grep -Eq '^[[:space:]]*tinker[[:space:]]+panic' "$ETC/ntp.conf"; then
    sed -i -E 's/^([[:space:]]*tinker[[:space:]]+panic).*/\1 0/' "$ETC/ntp.conf"
else
    append_line "$ETC/ntp.conf" "tinker panic 0"
fi

# /etc/fstab (not shipped in etc.tgz; root fs is required for boot)
cat > "$ETC/fstab" <<EOF
${ROOT_DEV}	/		ffs	rw,noatime	1 1
ptyfs		/dev/pts	ptyfs	rw
#procfs		/proc		procfs	rw
tmpfs		/var/shm	tmpfs	rw,-m1777,-sram%25
EOF

cat > "$ETC/rc.d/growdisk" <<'EOF'
#!/bin/sh
# PROVIDE: growdisk
# REQUIRE: root
# BEFORE: fsck

. /etc/rc.subr
name=growdisk
rcvar=growdisk
start_cmd=growdisk_start
stop_cmd=:

growdisk_start()
{
    DISK=ld0
    PART=1
    ROOTPART=rdk0

    eval "$(fdisk -S $DISK)"
    eval id=\$PART${PART}ID start=\$PART${PART}START size=\$PART${PART}SIZE

    # only act if no later MBR partition is in use
    [ "$PART2SIZE" = 0 ] && [ "$PART3SIZE" = 0 ] || return 0

    new=$(( (DLSIZE - start) / 2048 * 2048 ))
    [ "$new" -le "$size" ] && return 0          # already full size

    # 1. grow the MBR partition
    fdisk -f -u -$PART -s ${id}/${start}/${new} $DISK || return 1

    # 2. grow disklabel a and c, only if a ends where c ends
    disklabel $DISK > /tmp/label.old || return 1
    awk '$1=="a:" {a=$2+$3} $1=="c:" {c=$2+$3} END {exit !(a==c)}' /tmp/label.old || return 1
    awk -v n=$new -v t=$DLSIZE -v e=$((start + new)) '
        /^sectors\/cylinder:/ {spc=$2}
        /^total sectors:/ {print "total sectors: " t; next}
        /^cylinders:/ {print "cylinders: " int(t/spc); next}
        $1=="a:" || $1=="d:" {$2=n}
        $1=="c:" {$2=e}
        {print}' /tmp/label.old > /tmp/label.new
    [ -s /tmp/label.new ] || return 1
    disklabel -R $DISK /tmp/label.new || return 1
    rm -f /tmp/label.old /tmp/label.new

    # 3. grow the filesystem
    echo "growdisk: expanding root partition..."
    sync
    dkctl ${DISK} synccache force
    mount -fru /
    dkctl ${DISK} makewedges
    resize_ffs -pvy /dev/${ROOTPART}
    fsck_ffs -fy /dev/${ROOTPART}
    sleep 1
    reboot
}

load_rc_config $name
run_rc_command "$1"
EOF
chmod 555 "$ETC/rc.d/growdisk"
chown 0:0 "$ETC/rc.d/growdisk"

cat > "$ETC/rc.d/cvusbtty" <<'EOF'
#!/bin/sh
#
# PROVIDE: cvusbtty
# REQUIRE: mountcritremote
# BEFORE:  LOGIN

$_rc_subr_loaded . /etc/rc.subr

name="cvusbtty"
start_cmd="cvusbtty_start"
stop_cmd=":"

cvusbtty_start()
{
    # The driver is registered only if it attached its tty, so mknod
    # by driver name fails when usbotg.tty is not enabled.
    rm -f /dev/ttyGS0
    if mknod -m 600 /dev/ttyGS0 c cvusbtty 0 2>/dev/null; then
	state=on
    else
	state=off
    fi

    # replace any ttyGS0 line in /etc/ttys
    tmp=$(mktemp /etc/ttys.XXXXXX) || return 1
    {
	grep -v '^ttyGS0[[:space:]]' /etc/ttys
	printf 'ttyGS0\t"/usr/libexec/getty Pc"\t\tvt100\t%s\n' "$state"
    } > "$tmp"

    if cmp -s "$tmp" /etc/ttys; then
	rm -f "$tmp"
    else
	chmod 644 "$tmp" && mv "$tmp" /etc/ttys
    fi
}

load_rc_config $name
run_rc_command "$1"
EOF
chmod 555 "$ETC/rc.d/cvusbtty"
chown 0:0 "$ETC/rc.d/cvusbtty"

# ---------------------------------------------------------------- first-boot script
# Runs once: creates user 'netbsd' (home dir, password 'rv') and runs 'certctl rehash'.
# The user is created here because NetBSD's passwd databases (pwd_mkdb/useradd)
# can't be generated on a Linux host. Password hash is made by the target's own pwhash.
cat > "$ETC/rc.d/firstboot" <<'EOF'
#!/bin/sh
#
# PROVIDE: firstboot
# REQUIRE: mountcritlocal
# BEFORE: LOGIN

$_rc_subr_loaded . /etc/rc.subr

name="firstboot"
rcvar=$name
start_cmd="firstboot_start"
stop_cmd=":"

firstboot_start()
{
    echo "First boot setup..."

    if ! id netbsd >/dev/null 2>&1; then
        useradd -m -G wheel -s /bin/sh -p "$(pwhash rv)" netbsd
    fi

    certctl rehash

    # run only once: drop the rc.conf switch and this script
    sed -i '/^firstboot=/d' /etc/rc.conf
    rm -f /etc/rc.d/firstboot
}

load_rc_config $name
run_rc_command "$1"
EOF
chmod 555 "$ETC/rc.d/firstboot"
chown 0:0 "$ETC/rc.d/firstboot"

# ---------------------------------------------------------------- build image
log "building $OUT_IMG ($IMG_SIZE)"
rm -f "$OUT_IMG"
makefs -t ffs -B le -s "$IMG_SIZE" \
    -o version=2,bsize=16384,fsize=2048 \
    "$OUT_IMG" "$ROOT"

# hand the result back to the user who started sudo
if [ -n "${SUDO_UID:-}" ]; then
    chown "$SUDO_UID:${SUDO_GID:-$SUDO_UID}" "$WORK_DIR"
    chown "$SUDO_UID:${SUDO_GID:-$SUDO_UID}" "$OUT_IMG"
    chown "$SUDO_UID:${SUDO_GID:-$SUDO_UID}" "$DISKDIR"
fi

log "done: $(readlink -f "$OUT_IMG")"
ls -lh "$OUT_IMG"
