#!/usr/bin/env bash
# buildim.sh - main script. Runs the scripts in ./bus in order.
#   ./buildim.sh              run everything
#   ./buildim.sh makeimg      run only the named step(s), e.g. "makeboot makeimg"
# Steps: reqtest buk bul dtcomp fenv makeboot makeimg
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STEPS=(reqtest buk bul dtcomp fenv makeboot makeimg)
[ "$#" -gt 0 ] && STEPS=("$@")

# reqtest only checks what the selected steps need
export BUILDIM_STEPS="${STEPS[*]}"

for step in "${STEPS[@]}"; do
    script="$ROOT/bus/$step.sh"
    [ -f "$script" ] || { echo "unknown step: $step" >&2; exit 2; }
    echo
    echo "=============== $step ==============="
    if ! bash "$script"; then
        echo
        echo "BUILD STOPPED: step '$step' failed." >&2
        exit 1
    fi
done

echo
(
    . "$ROOT/bus/common.sh"
    if [ -f "$ARGS_OUT" ]; then
        printf '\033[0;33mbootargs="%s"\033[0m\n' "$(cat "$ARGS_OUT")"
    else
        echo "ARGS_BOOT: not available (makeboot has not completed yet)"
    fi
)
echo
printf '\033[01;32mAll steps finished.\033[0m\n'
echo
