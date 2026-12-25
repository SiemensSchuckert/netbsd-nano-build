#!/bin/sh

DEV=/dev/rdk0
RUNS=3
COUNT=25
total=0
i=1

printf '\nPlease wait...\n'

while [ "$i" -le "$RUNS" ]; do
    skip=$(( (i - 1) * COUNT ))

    # dd prints its statistics to stderr, so capture it with 2>&1
    out=$(LC_ALL=C dd if="$DEV" of=/dev/null bs=4m count="$COUNT" skip="$skip" 2>&1) || {
        echo "$out" >&2
        exit 1
    }

    # extract N from "... (N bytes/sec)"
    speed=${out##*\(}
    speed=${speed%% bytes/sec*}

    mb100=$((speed * 100 / 1048576))
    printf 'Run %d: %d.%02d MB/s\n' "$i" $((mb100 / 100)) $((mb100 % 100))

    total=$((total + speed))
    i=$((i + 1))
done

avg100=$((total / RUNS * 100 / 1048576))
printf 'Average: %d.%02d MB/s\n\n' $((avg100 / 100)) $((avg100 % 100))
