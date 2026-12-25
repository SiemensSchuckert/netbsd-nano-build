#!/usr/bin/env bash
# fenv.sh - optional extra U-Boot environment variables.
#
# If netbsd/ube.txt exists it must contain one definition per line:
#     bsd_boot 'tftpboot 0x81000000 netbsd-boot.bin && go 0x81000000'
#     bsd_bootv2 'tftpboot 0x81000000 netbsd-bootv2.bin && go 0x81000000'
# (name, whitespace, value; the value may be wrapped in '...' or "...").
# Empty lines and lines starting with # are ignored.
# The result is written as name=value lines to working/ube.env, which makeboot
# adds to the U-Boot environment (these variables override the defaults).
. "$(dirname "${BASH_SOURCE[0]}")/common.sh"

SRC="$NETBSD_DIR/$UBE_FILE"
mkdir -p "$WORKDIR"
rm -f "$UBE_OUT"

if [ ! -f "$SRC" ]; then
    log "no $SRC, no extra U-Boot variables"
    exit 0
fi

tmp="$UBE_OUT.tmp"
: > "$tmp"
n=0; lineno=0
while IFS= read -r line || [ -n "$line" ]; do
    lineno=$((lineno + 1))
    line="${line%$'\r'}"
    line="${line#"${line%%[![:space:]]*}"}"            # trim leading blanks
    [ -n "$line" ] || continue
    case "$line" in '#'*) continue ;; esac

    name="${line%%[[:space:]]*}"
    value="${line#"$name"}"
    value="${value#"${value%%[![:space:]]*}"}"          # trim leading blanks
    value="${value%"${value##*[![:space:]]}"}"          # trim trailing blanks

    [[ "$name" =~ ^[A-Za-z_][A-Za-z0-9_.-]*$ ]] \
        || { rm -f "$tmp"; die "$SRC:$lineno: invalid variable name '$name'"; }
    if [ -z "$value" ]; then
        warn "$SRC:$lineno: '$name' has no value, skipped"
        continue
    fi
    if [ "${#value}" -ge 2 ]; then
        case "$value" in
            \'*\') value="${value:1:${#value}-2}" ;;
            \"*\") value="${value:1:${#value}-2}" ;;
        esac
    fi
    printf '%s=%s\n' "$name" "$value" >> "$tmp"
    n=$((n + 1))
done < "$SRC"

mv "$tmp" "$UBE_OUT"
log "$n variable(s) from $UBE_FILE:"
sed 's/^/    /' "$UBE_OUT"
