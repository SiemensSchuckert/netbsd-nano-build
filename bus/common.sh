#!/usr/bin/env bash
# common.sh - sourced by the other scripts in bus/. Do not run directly.
set -euo pipefail

BUS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_ROOT="$(dirname "$BUS_DIR")"
BUILDIM_CONF="${BUILDIM_CONF:-$BUILD_ROOT/buildim.conf}"
[ -f "$BUILDIM_CONF" ] || { echo "ERROR: config not found: $BUILDIM_CONF" >&2; exit 1; }
# shellcheck source=/dev/null
. "$BUILDIM_CONF"

abspath() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *)  printf '%s\n' "$BUILD_ROOT/${1#./}" ;;
    esac
}

DATETS="$(date +%s)"
WORKDIR="$(abspath "$WORKDIR")"
DISKDIR="$(abspath "$DISKDIR")"
NETBSD_DIR="$(abspath "$NETBSD_DIR")"
LICHEERV_DIR="$(abspath "$LICHEERV_DIR")"
DL_DIR="$WORKDIR/downloads"
SUITE_DIR="$WORKDIR/sophgo-sg200x-debian"
BUK_DIR="$WORKDIR/buk"
BUL_DIR="$WORKDIR/bul"
UBE_OUT="$WORKDIR/ube.env"       # written by fenv, read by makeboot
ARGS_OUT="$WORKDIR/args_boot"    # written by makeboot, printed by buildim.sh
JOBS="${JOBS:-$(nproc)}"

log()  { printf '\033[0;34m[buildim]\033[0m %s\n' "$*"; }
warn() { printf '\033[0;33m[buildim] WARNING:\033[0m %s\n' "$*" >&2; }
die()  { printf '\033[0;31m[buildim] ERROR:\033[0m %s\n' "$*" >&2; exit 1; }

# git_fetch URL BRANCH COMMIT DIR [CLONE_OPTION]
# Clones once; re-uses an existing, complete clone.
git_fetch() {
    local url="$1" branch="$2" commit="$3" dir="$4" opt="${5:-}"
    local -a opts=()
    if [ -d "$dir" ] && [ -f "$dir/.bus-cloned" ]; then
        log "re-using $dir"
        return 0
    fi
    rm -rf "$dir" "$dir.tmp"
    mkdir -p "$(dirname "$dir")"
    if [ -n "$opt" ]; then opts=("$opt"); fi
    log "cloning $url ($branch)"
    git clone -q -b "$branch" "${opts[@]}" "$url" "$dir.tmp"
    if [ -n "$commit" ]; then
        if ! git -C "$dir.tmp" checkout -q "$commit" 2>/dev/null; then
            log "commit $commit not in shallow history, fetching more ..."
            git -C "$dir.tmp" fetch -q --unshallow || true
            git -C "$dir.tmp" checkout -q "$commit" \
                || die "cannot check out $commit in $url"
        fi
    fi
    touch "$dir.tmp/.bus-cloned"
    mv "$dir.tmp" "$dir"
}

# apply_patches TREE KIND   (KIND = u-boot | opensbi | fsbl)
# Same order as chip.mk: common, chip family, board.
apply_patches() {
    local tree="$1" kind="$2" d f
    shopt -s nullglob
    for d in "$SUITE_DIR/configs/common/patches/$kind" \
             "$SUITE_DIR/configs/chip/$CHIP_FAMILY/patches/$kind" \
             "$SUITE_DIR/configs/$BOARD/patches/$kind"; do
        [ -d "$d" ] || continue
        for f in "$d"/*.patch; do
            log "patch ($kind): ${f#"$SUITE_DIR"/}"
            (cd "$tree" && git apply --ignore-whitespace "$f") \
                || die "patch failed: $f"
        done
    done
    shopt -u nullglob
}

# setup_toolchain -> sets CROSS_COMPILE_PREFIX
setup_toolchain() {
    if [ -z "${THEAD_TOOLCHAIN_URL:-}" ]; then
        CROSS_COMPILE_PREFIX="$CROSS_COMPILE"
        return 0
    fi
    local tcdir="$WORKDIR/toolchain" tarball gcc
    tarball="$DL_DIR/$(basename "$THEAD_TOOLCHAIN_URL")"
    mkdir -p "$DL_DIR" "$tcdir"
    if [ ! -f "$tcdir/.ready" ]; then
        if [ ! -f "$tarball" ]; then
            log "downloading toolchain $THEAD_TOOLCHAIN_URL"
            curl -fL --retry 3 -o "$tarball.part" "$THEAD_TOOLCHAIN_URL"
            mv "$tarball.part" "$tarball"
        fi
        log "unpacking toolchain"
        tar -xf "$tarball" -C "$tcdir"
        touch "$tcdir/.ready"
    fi
    gcc="$(find "$tcdir" -type f -name "${THEAD_TOOLCHAIN_PREFIX}gcc" -print -quit)"
    [ -n "$gcc" ] || die "${THEAD_TOOLCHAIN_PREFIX}gcc not found inside $tarball"
    CROSS_COMPILE_PREFIX="${gcc%gcc}"
}
