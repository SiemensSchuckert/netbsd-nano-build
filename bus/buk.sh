#!/usr/bin/env bash
# buk.sh - build the NetBSD riscv64 GENERIC64 kernel (netbsd.bin) and the boot
#          stub (netbsd-boot.bin). Results go to NETBSD_DIR.
#
#   working/buk/src       NetBSD source checkout
#   working/buk/obj       object directory
#   working/buk/tools     built tools (re-used on later runs)
#   working/buk/dest      destdir
#   working/buk/release   releasedir
#   netbsd/patch/src      copied over the fetched source (replacing files)
#   netbsd/patch/*.patch  every patch file is applied in name order from
#                         working/buk/ with: patch -p1 -i <file>
#
# Set REBUILD_TOOLS=1 in the environment to force rebuilding of the tools.
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

REBUILD_TOOLS="${REBUILD_TOOLS:-0}"
SRC="$BUK_DIR/src"
OBJ="$BUK_DIR/obj"
TOOLS="$BUK_DIR/tools"
DEST="$BUK_DIR/dest"
REL="$BUK_DIR/release"
TMPDIR="$BUK_DIR/tmp"
export TMPDIR

BJOBS="$JOBS"
case "$BJOBS" in ''|*[!0-9]*) BJOBS=2 ;; esac
if [ "$BJOBS" -le 1 ]; then BJOBS=2; fi
log "using -j$BJOBS"

# ---------------------------------------------------------------- deps
for cmd in git gcc g++ make flex bison patch \
           "${NB_CROSS}as" "${NB_CROSS}ld" "${NB_CROSS}objcopy"; do
    command -v "$cmd" >/dev/null 2>&1 || die "missing command: $cmd (run reqtest)"
done

PATCH_SRC_DIR="$NETBSD_DIR/$NB_PATCH_SRC"
PATCH_DIR="$NETBSD_DIR/$NB_PATCH_DIR"
BOOT_S="$NETBSD_DIR/$NB_BOOT_S"
[ -d "$PATCH_SRC_DIR" ] || die "$PATCH_SRC_DIR not found"
[ -d "$PATCH_DIR" ]     || die "$PATCH_DIR not found"
[ -f "$BOOT_S" ]        || die "$BOOT_S not found"

mkdir -p "$BUK_DIR" "$OBJ" "$TOOLS" "$DEST" "$REL" "$TMPDIR"

# ---------------------------------------------------------------- source
log "fetching NetBSD source ($NBSRC_BRANCH @ $NBSRC_COMMIT)"
if [ ! -d "$SRC/.git" ]; then
    mkdir -p "$SRC"
    git -C "$SRC" init -q
    git -C "$SRC" remote add origin "$NBSRC_REPO_URL"
fi

if ! git -C "$SRC" cat-file -e "${NBSRC_COMMIT}^{commit}" 2>/dev/null; then
    # cheap way first: shallow fetch of the exact commit
    if ! git -C "$SRC" fetch --depth 1 origin "$NBSRC_COMMIT"; then
        warn "direct fetch of the commit failed, fetching branch $NBSRC_BRANCH in full"
        git -C "$SRC" fetch origin "+refs/heads/${NBSRC_BRANCH}:refs/remotes/origin/${NBSRC_BRANCH}"
    fi
fi
git -C "$SRC" cat-file -e "${NBSRC_COMMIT}^{commit}" 2>/dev/null \
    || die "commit $NBSRC_COMMIT not found in $NBSRC_REPO_URL"

git -C "$SRC" checkout -q -f --detach "$NBSRC_COMMIT"
[ "$(git -C "$SRC" rev-parse HEAD)" = "$NBSRC_COMMIT" ] || die "checkout mismatch"

# ---------------------------------------------------------------- patches
log "resetting source tree to a clean state"
git -C "$SRC" reset -q --hard "$NBSRC_COMMIT"
git -C "$SRC" clean -fdq

log "copying $PATCH_SRC_DIR over the source tree"
cp -a "$PATCH_SRC_DIR/." "$SRC/"

log "applying patches from $PATCH_DIR"
npatch=0
while IFS= read -r p; do
    log "patch: $(basename "$p")"
    ( cd "$BUK_DIR" && patch --no-backup-if-mismatch -p1 -i "$p" </dev/null ) \
        || die "patch failed: $p"
    npatch=$((npatch + 1))
done < <(find "$PATCH_DIR" -maxdepth 1 -type f -name '*.patch' | LC_ALL=C sort)
[ "$npatch" -gt 0 ] || warn "no *.patch files found in $PATCH_DIR"

# ---------------------------------------------------------------- build
cd "$SRC"
BUILD=(./build.sh -U -m "$NB_ARCH" -j "$BJOBS" -V MKREPRO=yes -V MKREPRO_TIMESTAMP="$DATETS"
       -O "$OBJ" -T "$TOOLS" -D "$DEST" -R "$REL")

if [ "$REBUILD_TOOLS" -eq 1 ] || [ ! -x "$TOOLS/bin/nbmake-$NB_ARCH" ]; then
    log "building tools"
    "${BUILD[@]}" tools
else
    log "tools already built, skipping (REBUILD_TOOLS=1 forces a rebuild)"
fi

log "building kernel=$NB_KERNEL_CONF"
"${BUILD[@]}" "kernel=$NB_KERNEL_CONF"

# ---------------------------------------------------------------- locate kernel
KDIR="$OBJ/sys/arch/${NB_ARCH%64}/compile/$NB_KERNEL_CONF"
if [ ! -f "$KDIR/netbsd" ]; then
    found="$(find "$OBJ" -type f -name netbsd -path "*/compile/$NB_KERNEL_CONF/*" | head -n1)"
    [ -n "$found" ] || die "kernel image 'netbsd' not found under $OBJ"
    KDIR="$(dirname "$found")"
fi
log "kernel built: $KDIR/netbsd"

# ---------------------------------------------------------------- post-processing
mkdir -p "$NETBSD_DIR"
cd "$KDIR"

log "creating $NETBSD_DIR/$NETBSD_KERNEL"
"${NB_CROSS}objcopy" -O binary --gap-fill=0x00 \
    netbsd "$NETBSD_DIR/$NETBSD_KERNEL"

log "building boot stub (linked at $LOADER_ADDR)"
"${NB_CROSS}as" -march=rv64i_zifencei -o netbsd-boot.o "$BOOT_S"
"${NB_CROSS}ld" -Ttext="$LOADER_ADDR" -e _start -o netbsd-boot.elf netbsd-boot.o
"${NB_CROSS}objcopy" -O binary netbsd-boot.elf "$NETBSD_DIR/$NETBSD_LOADER"

log "done"
ls -l "$NETBSD_DIR/$NETBSD_KERNEL" "$NETBSD_DIR/$NETBSD_LOADER"
