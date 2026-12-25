#!/usr/bin/env bash
# makeboot.sh - build U-Boot (inside fip.bin) and create the FAT boot partition
#               ./diskp/upart.img
#
# The bootloader part follows the "fsbl" make target of
# github.com/scpcom/sophgo-sg200x-debian (configs/chip/sg200x/chip.mk):
#   U-Boot -> OpenSBI (embeds u-boot.dtb) -> FSBL (packs u-boot.bin + OpenSBI
#   into fip.bin).
# The directory layout below WORKDIR copies the /build layout used there.
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

mkdir -p "$WORKDIR" "$DL_DIR" "$DISKDIR"
SDK_CHIP="$(printf '%s' "$CHIP" | tr '[:lower:]' '[:upper:]')"
BOARD_DIR="$WORKDIR/board-$BOARD-$VARIANT"

# ---------------------------------------------------------------- inputs
check_inputs() {
    local f
    for f in "$NETBSD_KERNEL" "$NETBSD_LOADER" "$NETBSD_DTB"; do
        [ -f "$NETBSD_DIR/$f" ] || die "missing input file: $NETBSD_DIR/$f (run buk / dtcomp)"
    done
    local ksz lsz
    ksz=$(stat -c %s "$NETBSD_DIR/$NETBSD_KERNEL")
    lsz=$(stat -c %s "$NETBSD_DIR/$NETBSD_LOADER")
    if [ $((KERNEL_ADDR + ksz)) -gt $((LOADER_ADDR)) ]; then
        die "$NETBSD_KERNEL ($ksz bytes at $KERNEL_ADDR) overlaps $NETBSD_LOADER at $LOADER_ADDR"
    fi
    if [ $((LOADER_ADDR + lsz)) -gt $((DTB_ADDR)) ]; then
        die "$NETBSD_LOADER ($lsz bytes at $LOADER_ADDR) overlaps the DTB at $DTB_ADDR"
    fi
}

# ---------------------------------------------------------- boot arguments
# ARGS_BOOT = /chosen/bootargs of NETBSD_DTS, overridden/extended by NETBSD_ARGS
make_args() {
    local dts="$NETBSD_DIR/$NETBSD_DTS" dtb="$WORKDIR/args.dtb"
    local dtsargs="" props="" a b name
    local -a old=() new=() out=()
    local -A over=() used=()

    [ -f "$dts" ] || die "device tree source not found: $dts"
    dtc -q -I dts -O dtb -o "$dtb" "$dts" || die "cannot compile $dts"
    HAS_CHOSEN=0
    if props="$(fdtget -p "$dtb" /chosen 2>/dev/null)"; then
        HAS_CHOSEN=1
        if grep -qx bootargs <<<"$props"; then
            dtsargs="$(fdtget -t s "$dtb" /chosen bootargs)" \
                || die "cannot read bootargs from $dts"
        fi
    fi

    read -r -d '' -a old <<<"$dtsargs" || true
    read -r -d '' -a new <<<"${NETBSD_ARGS:-}" || true
    for a in "${new[@]}"; do over["${a%%=*}"]=1; done

    # keep the DTS order; overridden names are replaced where they were
    for a in "${old[@]}"; do
        name="${a%%=*}"
        if [ -z "${over[$name]:-}" ]; then
            out+=("$a")
        elif [ -z "${used[$name]:-}" ]; then
            for b in "${new[@]}"; do
                if [ "${b%%=*}" = "$name" ]; then out+=("$b"); fi
            done
            used["$name"]=1
        fi
    done
    # names that are only in NETBSD_ARGS go to the end
    for a in "${new[@]}"; do
        if [ -z "${used[${a%%=*}]:-}" ]; then out+=("$a"); fi
    done
    ARGS_BOOT="${out[*]}"

    # these characters would be interpreted by the U-Boot shell
    case "$ARGS_BOOT" in
        *[\"\$\\]*) die "boot arguments must not contain \" \$ or \\: $ARGS_BOOT" ;;
    esac
    log "ARGS_BOOT: $ARGS_BOOT"
}

# ------------------------------------------------------------- recipe repo
fetch_suite() {
    git_fetch "$SUITE_REPO_URL" "$SUITE_REPO_BRANCH" "$SUITE_REPO_COMMIT" \
              "$SUITE_DIR" "--depth=1"
    [ -d "$SUITE_DIR/configs/$BOARD" ] || die "board $BOARD not found in $SUITE_DIR/configs"
    [ -f "$SUITE_DIR/configs/$BOARD/$PARTITION_FILE" ] || die "$PARTITION_FILE missing for $BOARD"
    [ -f "$SUITE_DIR/scripts/python/mmap_conv.py" ] || die "scripts/python/mmap_conv.py missing in repository"

    # Builds with the fixed path /build.
    # Warn if its patches contain absolute /build paths.
    local hits
    hits="$(grep -rlE '^\+.*(=|[[:space:]]|"|:)/build/' \
            "$SUITE_DIR"/configs/common/patches/{u-boot,opensbi,fsbl} \
            "$SUITE_DIR"/configs/chip/"$CHIP_FAMILY"/patches/{u-boot,opensbi,fsbl} \
            "$SUITE_DIR"/configs/"$BOARD"/patches/{u-boot,opensbi,fsbl} 2>/dev/null || true)"
    if [ -n "$hits" ]; then
        warn "these patches seem to reference an absolute /build path:"
        printf '   %s\n' $hits >&2
        warn "if the build fails, run:  sudo ln -sfn '$WORKDIR' /build"
    fi
}

# ----------------------------------------------------------------- memmap
gen_memmap() {
    local isp=$((ION_SIZE - 4))
    [ "$isp" -gt 20 ] || die "ION_SIZE=$ION_SIZE is too small for this script"
    mkdir -p "$BOARD_DIR"
    cp "$SUITE_DIR/configs/$BOARD/memmap.py" "$BOARD_DIR/memmap.py"
    sed -i "s/ION_SIZE = .* . SIZE_1M/ION_SIZE = ${ION_SIZE} * SIZE_1M/g" "$BOARD_DIR/memmap.py"
    python3 "$SUITE_DIR/scripts/python/mmap_conv.py" --type h \
            "$BOARD_DIR/memmap.py" "$BOARD_DIR/cvi_board_memmap.h"
}

# -------------------------------------------------------------------- dts
copy_dts() {
    local dst="$1" f
    for f in "$SUITE_DIR/configs/common/dts/$CHIP"/* \
             "$SUITE_DIR/configs/common/dts/${CHIP}_riscv"/* \
             "$SUITE_DIR/configs/$BOARD/dts"/*; do
        [ -e "$f" ] || continue
        cp -r "$f" "$dst/"
    done
    for f in "$SUITE_DIR/configs/$BOARD/dts"/*.dts; do
        [ -e "$f" ] || continue
        f="$dst/$(basename "$f")"
        sed -i "s|max-frequency = <50000000>;|max-frequency = <${MMC_MAX_FREQUENCY}>;|g" "$f"
        [ "$MMC_MAX_FREQUENCY" -ge 50000000 ]  || sed -i '/sd-uhs-ddr50;/d'  "$f"
        [ "$MMC_MAX_FREQUENCY" -ge 100000000 ] || sed -i '/sd-uhs-sdr104;/d' "$f"
    done
}

set_make_opts() {
    UBOOT_OPTS=(
        ARCH=riscv
        BOARD="$UBOOT_FAMILY"
        CONFIG_USE_DEFAULT_ENV=y
        STORAGE_TYPE="$STORAGE_TYPE"
        CHIP="$UBOOT_CHIP"
        CVIBOARD="$UBOOT_BOARD"
        CROSS_COMPILE="$CROSS_COMPILE_PREFIX"
    )
    FSBL_OPTS=(
        "${UBOOT_OPTS[@]}"
        CHIP_ARCH="$CHIP"
        BOOT_CPU="$BOOT_CPU"
        DDR_CFG="$DDR_CFG"
        RTOS_ENABLE_FREERTOS=y
        BLCP_2ND_PATH="$WORKDIR/fsbl/blank.bin"
        LOADER_2ND_PATH="$WORKDIR/u-boot.bin"
    )
}

# ----------------------------------------------------------------- u-boot
build_uboot() {
    local d="$WORKDIR/u-boot"
    git_fetch "$UBOOT_REPO_URL" "$UBOOT_REPO_BRANCH" "$UBOOT_REPO_COMMIT" \
              "$d" "--shallow-since=$GIT_SHALLOW_SINCE"
    if [ ! -f "$d/.bus-patched" ]; then
        log "patching U-Boot"
        apply_patches "$d" u-boot
        copy_dts "$d/arch/riscv/dts"
        cp "$SUITE_DIR/configs/$BOARD/u-boot/cvitek.h"        "$d/include/cvitek.h"
        cp "$SUITE_DIR/configs/$BOARD/u-boot/cvi_board_init.c" "$d/board/$CHIP_VENDOR/cvi_board_init.c"
        cp -p "$BOARD_DIR/cvi_board_memmap.h" "$d/include/cvi_board_memmap.h"
        python3 "$SUITE_DIR/scripts/python/mkcvipart.py" \
                "$SUITE_DIR/configs/$BOARD/$PARTITION_FILE" "$d/include/"
        python3 "$SUITE_DIR/scripts/python/mk_imgHeader.py" \
                "$SUITE_DIR/configs/$BOARD/$PARTITION_FILE" "$d/include/"
        touch "$d/.bus-patched"
    fi

    log "configuring U-Boot"
    make -C "$d" -j"$JOBS" "${UBOOT_OPTS[@]}" clean
    cp "$SUITE_DIR/configs/$BOARD/u-boot/defconfig" "$d/configs/${BOARD}_defconfig"
    case "$VARIANT" in
        *kvm*) ;;
        *)  # no LCD / bootlogo support in the plain variant (same as chip.mk)
            sed -i -e '/^CONFIG_CMD_CVI_VO/d'  -e '/^CONFIG_DM_VIDEO/d' \
                   -e '/^CONFIG_CMD_VIDCONSOLE/d' -e '/^CONFIG_VIDEO/d' \
                   -e '/^CONFIG_DISPLAY_CVITEK_MIPI/d' -e '/^CONFIG_DISPLAY=/d' \
                   -e '/^CONFIG_BMP_/d' -e '/^CONFIG_BOOTLOGO/d' \
                   "$d/configs/${BOARD}_defconfig" ;;
    esac
    make -C "$d" -j"$JOBS" "${UBOOT_OPTS[@]}" "${BOARD}_defconfig"

    log "building U-Boot"
    make -C "$d" -j"$JOBS" "${UBOOT_OPTS[@]}"
    make -C "$d" -j"$JOBS" "${UBOOT_OPTS[@]}" u-boot-initial-env
    cp "$d/u-boot.bin" "$d/u-boot.dtb" "$d/u-boot-initial-env" "$WORKDIR/"
}

# ---------------------------------------------------------------- opensbi
build_opensbi() {
    local d="$WORKDIR/opensbi"
    git_fetch "$OPENSBI_REPO_URL" "$OPENSBI_REPO_BRANCH" "$OPENSBI_REPO_COMMIT" \
              "$d" "--shallow-since=$GIT_SHALLOW_SINCE"
    if [ ! -f "$d/.bus-patched" ]; then
        log "patching OpenSBI"
        apply_patches "$d" opensbi
        touch "$d/.bus-patched"
    fi
    log "building OpenSBI"
    (cd "$d" && CHIP_ARCH="$SDK_CHIP" make -j"$JOBS" ARCH=riscv \
        CROSS_COMPILE="$CROSS_COMPILE_PREFIX" OPENSBI_PATH="$d" \
        PLATFORM=generic FW_FDT_PATH="$WORKDIR/u-boot.dtb")
    cp "$d/build/platform/generic/firmware/fw_dynamic.bin" "$WORKDIR/"
}

# ------------------------------------------------------------------- fsbl
build_fsbl() {
    local d="$WORKDIR/fsbl"
    git_fetch "$FSBL_REPO_URL" "$FSBL_REPO_BRANCH" "$FSBL_REPO_COMMIT" \
              "$d" "--shallow-since=$GIT_SHALLOW_SINCE"
    if [ ! -f "$d/.bus-patched" ]; then
        log "patching FSBL"
        apply_patches "$d" fsbl
        cp -p "$BOARD_DIR/cvi_board_memmap.h" "$d/plat/$CHIP/include/cvi_board_memmap.h"
        printf '\163\000\120\020\157\360\337\377' > "$d/blank.bin"
        touch "$d/.bus-patched"
    fi
    log "building FSBL / fip.bin"
    (cd "$d" && OD_CLK_SEL=y make -j"$JOBS" "${FSBL_OPTS[@]}" clean)
    (cd "$d" && OD_CLK_SEL=y make -j"$JOBS" "${FSBL_OPTS[@]}")
    [ -f "$d/build/$CHIP/fip.bin" ] || die "fip.bin was not produced"
    cp "$d/build/$CHIP/fip.bin" "$WORKDIR/"
}

# ------------------------------------------------ u-boot environment + script
make_uboot_files() {
    local out="$WORKDIR/bootfiles"
    rm -rf "$out"; mkdir -p "$out"

    # boot script (runs on the board)
    {
        echo "# generated by makeboot.sh - NetBSD boot"
        echo 'echo "loading NetBSD"'
        echo 'run macinit'
        echo "fatload mmc 0:1 $KERNEL_ADDR $NETBSD_KERNEL"
        echo "fatload mmc 0:1 $LOADER_ADDR $NETBSD_LOADER"
        echo "fatload mmc 0:1 $DTB_ADDR $NETBSD_DTB"
        echo "fdt addr $DTB_ADDR"
        echo "fdt resize 0x1000"
        if [ "$HAS_CHOSEN" -eq 0 ]; then echo "fdt mknode / chosen"; fi
        echo 'if test -n "${nbootargs}"; then fdt set /chosen bootargs "${nbootargs}"; fi'
        echo 'if test -n "${local_mac_address}"; then fdt set /ethernet@4070000 local-mac-address "[${local_mac_address}]"; fi'
        echo "dcache flush && icache flush && go $LOADER_ADDR"
    } > "$out/boot.cmd"
    mkimage -A riscv -O linux -T script -C none -n "NetBSD boot" \
            -d "$out/boot.cmd" "$out/boot.scr" >/dev/null

    # environment: default env of the board; bootcmd/bootdelay are replaced and
    # the variables from ube.txt (fenv step) are added. Later definitions win.
    {
        echo "bootdelay=2"
        echo "bootcmd=fatload mmc 0:1 $BOOT_SCRIPT_ADDR boot.scr && source $BOOT_SCRIPT_ADDR"
        if [ -n "$ARGS_BOOT" ]; then echo "nbootargs=$ARGS_BOOT"; fi
        echo "tmpload=$DTB_ADDR"
        echo 'macinit=if test -z "${local_mac_address}"; then random ${tmpload} 6; setexpr.b b0 *${tmpload}; setexpr b0 ${b0} \\& 0xfc; setexpr b0 ${b0} \\| 0x2; mw.b ${tmpload} ${b0}; setenv mac; for i in 0 1 2 3 4 5; do setexpr a ${tmpload} + ${i}; setexpr.b x *${a}; setexpr x 0x100 + ${x}; setexpr x sub ^1 ""; setenv mac ${mac} ${x}; done; setenv local_mac_address ${mac}; setenv mac; setenv a; setenv x; setenv b0; setenv i; saveenv; fi'
        if [ -f "$UBE_OUT" ]; then cat "$UBE_OUT"; fi
    } | awk -F= '{ v[$1]=$0; if (!($1 in seen)) { seen[$1]=1; order[++n]=$1 } }
                 END { for (i = 1; i <= n; i++) print v[order[i]] }' > "$out/extra.env"

    awk -F= 'NR == FNR { drop[$1]=1; next } !($1 in drop)' \
        "$out/extra.env" "$WORKDIR/u-boot-initial-env" > "$out/env.txt"
    cat "$out/extra.env" >> "$out/env.txt"

    if [ -f "$UBE_OUT" ]; then log "extra U-Boot variables from $UBE_FILE added"; fi
    mkenvimage -s 0x20000 -o "$out/uboot.env" "$out/env.txt"
    BOOTFILES="$out"
}

# --------------------------------------------------------- FAT boot partition
make_fat() {
    local img="$DISKDIR/$UPART_IMG"
    mkdir -p "$DISKDIR"
    rm -f "$img"
    truncate -s "${BOOT_PART_SIZE_MB}M" "$img"
    mkfs.vfat -F 32 -n "$BOOT_LABEL" "$img" >/dev/null
    export MTOOLS_SKIP_CHECK=1
    mcopy -i "$img" \
        "$WORKDIR/fip.bin" \
        "$BOOTFILES/uboot.env" \
        "$BOOTFILES/boot.scr" \
        "$BOOTFILES/boot.cmd" \
        "$NETBSD_DIR/$NETBSD_KERNEL" \
        "$NETBSD_DIR/$NETBSD_LOADER" \
        "$NETBSD_DIR/$NETBSD_DTB" \
        ::/
    log "contents of $img:"
    mdir -i "$img" ::/
    printf '%s\n' "$ARGS_BOOT" > "$ARGS_OUT"
}

# ------------------------------------------------------------------- main
check_inputs
make_args
setup_toolchain
log "cross compiler prefix: $CROSS_COMPILE_PREFIX"
fetch_suite
gen_memmap
set_make_opts
build_uboot
build_opensbi
build_fsbl
make_uboot_files
make_fat
log "boot partition ready: $DISKDIR/$UPART_IMG"
