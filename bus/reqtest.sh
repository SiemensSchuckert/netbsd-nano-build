#!/usr/bin/env bash
# reqtest.sh - verify that the build host has everything that is needed
# by the selected steps (BUILDIM_STEPS, set by buildim.sh; default: all).
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

STEPS_LIST="${BUILDIM_STEPS:-reqtest buk bul dtcomp fenv makeboot makeimg}"
want() { case " $STEPS_LIST " in *" $1 "*) return 0 ;; esac; return 1; }

MISSING_CMDS=()
MISSING_HDRS=()
MISSING_FILES=()
APT_PKGS=()

add_pkg() {
    local p
    for p in "${APT_PKGS[@]:-}"; do
        if [ "$p" = "$1" ]; then return 0; fi
    done
    APT_PKGS+=("$1")
}
need_cmd() {   # need_cmd COMMAND DEBIAN_PACKAGE
    if ! command -v "$1" >/dev/null 2>&1; then
        MISSING_CMDS+=("$1"); add_pkg "$2"
    fi
}
need_hdr() {   # need_hdr HEADER DEBIAN_PACKAGE
    if ! printf '#include <%s>\n' "$1" | gcc -E -x c - >/dev/null 2>&1; then
        MISSING_HDRS+=("$1"); add_pkg "$2"
    fi
}
need_file() {
    if [ ! -f "$1" ]; then MISSING_FILES+=("$1"); fi
}
need_dir() {
    if [ ! -d "$1" ]; then MISSING_FILES+=("$1/ (directory)"); fi
}
# need_file_unless FILE STEP : FILE must exist unless STEP (which makes it) runs
need_file_unless() {
    if want "$2"; then return 0; fi
    need_file "$1"
}

log "checking build host"
if [ -r /etc/os-release ]; then
    . /etc/os-release
    case "${ID:-}${ID_LIKE:-}" in
        *debian*|*ubuntu*) ;;
        *) warn "this host is not Debian/Ubuntu (${PRETTY_NAME:-unknown}); package hints may not apply" ;;
    esac
fi

# ---- general tools
need_cmd bash       bash
need_cmd git        git
need_cmd make       make
need_cmd gcc        build-essential
need_cmd curl       curl
need_cmd tar        tar
need_cmd gzip       gzip
need_cmd sed        sed
need_cmd awk        gawk
need_cmd grep       grep
need_cmd find       findutils
need_cmd nproc      coreutils
need_cmd stat       coreutils

# ---- buk: NetBSD kernel and boot stub
if want buk; then
    need_cmd g++     build-essential
    need_cmd flex    flex
    need_cmd bison   bison
    need_cmd patch   patch
    need_cmd "${NB_CROSS}as"      binutils-riscv64-linux-gnu
    need_cmd "${NB_CROSS}ld"      binutils-riscv64-linux-gnu
    need_cmd "${NB_CROSS}objcopy" binutils-riscv64-linux-gnu
    need_hdr zlib.h     zlib1g-dev
    need_hdr ncurses.h  libncurses-dev
    need_dir  "$NETBSD_DIR/$NB_PATCH_SRC"
    need_dir  "$NETBSD_DIR/$NB_PATCH_DIR"
    need_file "$NETBSD_DIR/$NB_BOOT_S"
fi

# ---- bul: NetBSD userland image
if want bul; then
    need_cmd gzip    gzip
    need_cmd makefs  makefs
    if [ "$(id -u)" -ne 0 ]; then need_cmd sudo sudo; fi
fi

# ---- dtcomp: device tree
if want dtcomp; then
    need_cmd dtc device-tree-compiler
    need_file "$NETBSD_DIR/$NETBSD_DTS"
fi

# ---- makeboot: bootloader and FAT partition
if want makeboot; then
    need_cmd python3    python3
    need_cmd dtc        device-tree-compiler
    need_cmd fdtget     device-tree-compiler
    need_file "$NETBSD_DIR/$NETBSD_DTS"
    need_cmd bison      bison
    need_cmd flex       flex
    need_cmd patch      patch
    need_cmd bc         bc
    need_cmd truncate   coreutils
    need_cmd mkimage    u-boot-tools      # boot.scr
    need_cmd mkenvimage u-boot-tools      # uboot.env
    need_cmd mkfs.vfat  dosfstools        # FAT32 boot partition
    need_cmd mcopy      mtools            # fill FAT image without root/mount
    need_cmd mdir       mtools
    if [ -z "${THEAD_TOOLCHAIN_URL:-}" ]; then
        need_cmd "${CROSS_COMPILE}gcc" gcc-riscv64-linux-gnu
    else
        need_cmd xz xz-utils
    fi
    # headers needed to build U-Boot host tools
    need_hdr openssl/evp.h   libssl-dev
    need_hdr uuid/uuid.h     uuid-dev
    need_hdr gnutls/gnutls.h libgnutls28-dev
    # files that are made by earlier steps
    need_file_unless "$NETBSD_DIR/$NETBSD_KERNEL" buk
    need_file_unless "$NETBSD_DIR/$NETBSD_LOADER" buk
    need_file_unless "$NETBSD_DIR/$NETBSD_DTB"    dtcomp
fi

# ---- makeimg: final image
if want makeimg; then
    need_cmd sfdisk   fdisk
    need_cmd truncate coreutils
    need_cmd dd       coreutils
    need_file_unless "$DISKDIR/$UPART_IMG"    makeboot
    need_file_unless "$DISKDIR/$USERLAND_IMG" bul
    need_file_unless "$BUK_DIR/tools/bin/nbdisklabel" buk
fi

FAIL=0
if [ "${#MISSING_CMDS[@]}" -gt 0 ]; then
    FAIL=1
    echo "Missing programs:" >&2
    printf '   %s\n' "${MISSING_CMDS[@]}" >&2
fi
if [ "${#MISSING_HDRS[@]}" -gt 0 ]; then
    FAIL=1
    echo "Missing header files:" >&2
    printf '   %s\n' "${MISSING_HDRS[@]}" >&2
fi
if [ "${#MISSING_FILES[@]}" -gt 0 ]; then
    FAIL=1
    echo "Missing input files:" >&2
    printf '   %s\n' "${MISSING_FILES[@]}" >&2
fi
if [ "$FAIL" -ne 0 ]; then
    if [ "${#APT_PKGS[@]}" -gt 0 ]; then
        echo >&2
        echo "On Debian/Ubuntu try:  sudo apt install ${APT_PKGS[*]}" >&2
    fi
    die "build host is not ready, see the list above"
fi

log "all requirements are present"
