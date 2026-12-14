#!/bin/bash
# Benchmark: yt-dlp ejs bundle (meriyah + astring + a YouTube player script).
#
# The script itself is not checked in (it embeds third-party player code); pass
# its path. Prints wall time (best of N), peak RSS and the output checksum, and
# with --icount also the instruction count under valgrind (needs a build that
# valgrind can run, e.g. -march=x86-64-v3 instead of -march=native).
#
#   tools/bench/code_beautiful.sh path/to/code_beautiful.js [runs] [--icount]
#
# Expected output md5: f86fe44e9954f6a740c4a7253fca0b6f
set -e
JS=${1:?usage: $0 code_beautiful.js [runs] [--icount]}
RUNS=${2:-5}
BIN=${QUANTA_BIN:-$(dirname "$0")/../../build/bin/quanta}
best=""; rss=0
for i in $(seq "$RUNS"); do
    out=$( { /usr/bin/time -f "%e %M" "$BIN" "$JS" > /tmp/quanta-bench.out; } 2>&1 | tail -1)
    t=${out% *}; m=${out#* }
    if [ -z "$best" ] || awk "BEGIN{exit !($t < $best)}"; then best=$t; fi
    [ "$m" -gt "$rss" ] && rss=$m
done
echo "wall (best of $RUNS): ${best}s"
echo "peak RSS: $((rss / 1024)) MB"
echo "output md5: $(md5sum < /tmp/quanta-bench.out | cut -d' ' -f1)"
if [ "$3" = "--icount" ]; then
    valgrind --tool=cachegrind --cache-sim=no --cachegrind-out-file=/dev/null \
        "$BIN" "$JS" 2>&1 >/dev/null | grep "I *refs"
fi
