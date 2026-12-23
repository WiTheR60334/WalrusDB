#!/usr/bin/env bash
# The whole benchmark: runs every experiment on every engine, then writes the
# numbers, the charts and a page of tables to bench/results/<label>-<date>/.
#
#   LABEL=laptop bench/run_bench.sh             # all of it, half an hour to over an hour
#   QUICK=1 bench/run_bench.sh                  # the same in small, a few minutes
#   DIR=/mnt/ssd/tmp bench/run_bench.sh         # on another disk
#   EXPERIMENTS="threads recovery" bench/run_bench.sh   # only some of them
#
# Every experiment starts from the same setting and changes one thing. DIR must be
# on the disk you want to measure: what a sync costs decides how fast durable
# writes are, and on a tmpfs it costs nothing.
set -euo pipefail

cd "$(dirname "$0")/.."
LABEL=${LABEL:-local}
DIR=${DIR:-build/bench-data}
RUNS=${RUNS:-3}
MAX_SECONDS=${MAX_SECONDS:-5} # a run on a slow disk stops here, with fewer operations
EXPERIMENTS=${EXPERIMENTS:-"main threads slowdisk cache size recovery"}
if [ -n "${QUICK:-}" ]; then
    KEYS=100000 OPS=5000 SLOW_OPS=1000 THREADS="1 4 16" SIZES="10000 100000"
    UPDATES="10000 50000" CACHES="1 16"
else
    KEYS=1000000 OPS=50000 SLOW_OPS=5000 THREADS="1 2 4 8 16 32" SIZES="100000 1000000 10000000"
    UPDATES="60000 250000 1000000" CACHES="1 16 160"
fi

make -s build/walrus-bench
out="bench/results/${LABEL}-$(date +%Y-%m-%d)"
mkdir -p "$out" "$DIR"
csv="$out/results.csv"
rm -f "$csv"

{
    echo "date:        $(date -Iseconds)"
    echo "kernel:      $(uname -srm)"
    echo "cpu:         $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')"
    echo "cores:       $(nproc)"
    echo "memory:      $(awk '/MemTotal/ {printf "%.1f GiB", $2/1048576}' /proc/meminfo)"
    echo "filesystem:  $(df -T "$DIR" | awk 'NR==2 {print $2 " on " $1}')"
    echo "engines:     $(build/walrus-bench --version), walrusdb $(git rev-parse --short HEAD 2>/dev/null || echo '?')"
    echo "compiler:    $(${CC:-cc} --version | head -1)"
    echo "settings:    keys=$KEYS ops=$OPS runs=$RUNS threads=4 cache_mb=16 value_size=100 unless the experiment says otherwise; a run stops after $MAX_SECONDS s"
} > "$out/machine.txt"
cat "$out/machine.txt"

# A failure does not stop the rest. Its reason is on the screen, and it is listed at the end.
failed=""
# bench <experiment> "<engines>" "<workloads>" [options that differ]
bench() {
    local name=$1 engines=$2 workloads=$3 e w
    shift 3
    for w in $workloads; do
        for e in $engines; do
            build/walrus-bench --experiment "$name" --engine "$e" --workload "$w" --keys "$KEYS" \
                --ops "$OPS" --runs "$RUNS" --threads 4 --cache-mb 16 --value-size 100 \
                --max-seconds "$MAX_SECONDS" --dir "$DIR" --csv "$csv" "$@" | grep median ||
                failed+="  $name: $e $w $*"$'\n'
        done
    done
}

all="sqlite leveldb walrusdb"
for x in $EXPERIMENTS; do
    echo "== $x"
    case $x in
    main)
        bench main "$all" "readheavy balanced scan transfer bulkload" ;;
    threads)
        for t in $THREADS; do
            bench threads "$all walrusdb-nogroup" "readheavy balanced transfer" --threads "$t"
        done ;;
    slowdisk) # every sync takes 1 ms longer, about what an ordinary SSD needs
        for t in $THREADS; do
            bench slowdisk "$all walrusdb-nogroup" balanced --threads "$t" \
                --sync-delay-us 1000 --ops "$SLOW_OPS"
        done ;;
    cache)
        for c in $CACHES; do
            bench cache "$all walrusdb-lru" readheavy --cache-mb "$c"
        done ;;
    size)
        for n in $SIZES; do
            bench size "$all" readheavy --keys "$n"
        done ;;
    recovery)
        for u in $UPDATES; do
            bench recovery "$all walrusdb-nockpt" recovery --ops "$u"
        done ;;
    *)
        echo "unknown experiment $x" >&2
        exit 2 ;;
    esac
done

python3 bench/plot.py "$out"
if [ -n "$failed" ]; then
    printf 'These failed and are missing from the results:\n%s' "$failed" >&2
    exit 1
fi
