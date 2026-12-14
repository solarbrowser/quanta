#!/usr/bin/env bash
# Runs each Octane 2 benchmark in its own process and reports score, wall time, peak RSS and whether the process crashed.
#   tools/bench/octane.sh QUANTA_BIN OCTANE_DIR OUT_DIR [benchmark ...]
# OCTANE_DIR is a checkout of https://github.com/chromium/octane. Each benchmark is base.js + its files + run.js's driver in one
# script, so the engine needs no load(). OUT_DIR gets <name>.js, <name>.out (stdout+stderr) and summary.tsv:
#   name  status  exit  seconds  rss_mb  scores
# status is ok, crash (killed by a signal), error (nonzero exit) or timeout. The script exits 1 when any benchmark did not finish ok.
set -uo pipefail
BIN=$1; OCT=$2; OUT=$3; shift 3
TIMEOUT=${OCTANE_TIMEOUT:-600}
mkdir -p "$OUT"
declare -A FILES=(
  [richards]="richards.js" [deltablue]="deltablue.js" [crypto]="crypto.js" [raytrace]="raytrace.js"
  [earley-boyer]="earley-boyer.js" [regexp]="regexp.js" [splay]="splay.js" [navier-stokes]="navier-stokes.js"
  [pdfjs]="pdfjs.js" [mandreel]="mandreel.js" [gbemu]="gbemu-part1.js gbemu-part2.js" [code-load]="code-load.js"
  [box2d]="box2d.js" [zlib]="zlib.js zlib-data.js" [typescript]="typescript.js typescript-input.js typescript-compiler.js"
)
ORDER=(richards deltablue crypto raytrace earley-boyer regexp splay navier-stokes pdfjs mandreel gbemu code-load box2d zlib typescript)
[ $# -gt 0 ] && ORDER=("$@")
if command -v gtimeout >/dev/null; then TO=gtimeout; elif command -v timeout >/dev/null; then TO=timeout; else TO=""; fi
case "$(uname)" in Darwin) TIMEFLAG=-l ;; *) TIMEFLAG=-v ;; esac
printf 'name\tstatus\texit\tseconds\trss_mb\tscores\n' > "$OUT/summary.tsv"
failed=0
for b in "${ORDER[@]}"; do
  js="$OUT/$b.js"
  {
    echo 'if (typeof print === "undefined") var print = function () { console.log(Array.prototype.join.call(arguments, " ")); };'
    cat "$OCT/base.js"
    for f in ${FILES[$b]}; do cat "$OCT/$f"; done
    sed -n '/^var success/,$p' "$OCT/run.js"
  } > "$js"
  start=$(date +%s.%N 2>/dev/null || date +%s)
  if [ -n "$TO" ]; then
    /usr/bin/time $TIMEFLAG $TO "$TIMEOUT" "$BIN" "$js" > "$OUT/$b.out" 2> "$OUT/$b.time"; code=$?
  else
    /usr/bin/time $TIMEFLAG "$BIN" "$js" > "$OUT/$b.out" 2> "$OUT/$b.time"; code=$?
  fi
  end=$(date +%s.%N 2>/dev/null || date +%s)
  secs=$(awk -v a="$start" -v b="$end" 'BEGIN{printf "%.2f", b-a}')
  # stderr of the engine lands in .time together with time's own report; keep it next to stdout.
  grep -v -E '^\s*[0-9]+\s+[a-z ]+$|^\s*(Command being timed|User time|System time|Percent of CPU|Elapsed|Average|Maximum resident|Major|Minor|Voluntary|Involuntary|Swaps|File system|Socket|Signals|Page size|Exit status|[0-9.]+ real)' "$OUT/$b.time" >> "$OUT/$b.out" || true
  case "$(uname)" in
    Darwin) rss=$(awk '/maximum resident set size/ {printf "%d", $1/1048576}' "$OUT/$b.time") ;;
    *)      rss=$(awk -F: '/Maximum resident/ {printf "%d", $2/1024}' "$OUT/$b.time") ;;
  esac
  if [ $code -eq 0 ] && grep -q '^Score' "$OUT/$b.out"; then status=ok
  elif [ $code -eq 124 ]; then status=timeout
  elif [ $code -gt 128 ] || grep -q -i -E 'segmentation fault|bus error|abort|illegal instruction|terminated by signal' "$OUT/$b.time"; then status=crash
  else status=error; fi
  [ "$status" = ok ] || failed=1
  scores=$(grep -E '^[A-Za-z0-9]+: ' "$OUT/$b.out" | grep -v '^Score' | tr '\n' ' ' | sed 's/ $//')
  printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$b" "$status" "$code" "$secs" "${rss:-?}" "$scores" | tee -a "$OUT/summary.tsv"
done
exit $failed
