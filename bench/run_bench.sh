#!/usr/bin/env bash
# The whole benchmark: runs every experiment on every engine, then writes the
# numbers, the charts and a page of tables to bench/results/<label>-<date>/.
#
#   LABEL=laptop bench/run_bench.sh             # all of it, about 70 minutes
#   QUICK=1 bench/run_bench.sh                  # the same in small, a few minutes
#   DIR=/mnt/ssd/tmp bench/run_bench.sh         # on another disk
#   EXPERIMENTS="threads recovery" bench/run_bench.sh   # only some of them
#
# Every experiment starts from the same setting and changes one thing. DIR must be
# on the disk you want to measure: what a sync costs decides how fast durable
# writes are, and on a tmpfs it costs nothing.
#
# A disk is not equally fast all the time. So the engines take turns: each test is
# round 1 of every engine, then round 2 of every engine and so on, each round with
# another one first, and the median counts. Every run starts with a new database and
# lasts equally long.
set -euo pipefail

cd "$(dirname "$0")/.."
LABEL=${LABEL:-local}
DIR=${DIR:-build/bench-data}
EXPERIMENTS=${EXPERIMENTS:-"main threads slowdisk cache size recovery"}
if [ -n "${QUICK:-}" ]; then
    RUNS=${RUNS:-1} RUN_SECONDS=${RUN_SECONDS:-1} KEYS=100000 THREADS="1 4 16" SIZES="10000 100000"
    UPDATES="10000 50000" CACHES="1 16"
else
    RUNS=${RUNS:-3} RUN_SECONDS=${RUN_SECONDS:-5} KEYS=1000000 THREADS="1 2 4 8 16 32" SIZES="100000 1000000 10000000"
    UPDATES="60000 250000 1000000" CACHES="1 16 160"
fi

make -s build/walrus-bench
out="bench/results/${LABEL}-$(date +%Y-%m-%d)"
if [ -e "$out" ]; then # keep the earlier results
    n=2
    while [ -e "$out-$n" ]; do n=$((n + 1)); done
    out="$out-$n"
fi
mkdir -p "$out" "$DIR"
csv="$out/results.csv"

{
    echo "date:        $(date -Iseconds)"
    echo "kernel:      $(uname -srm)"
    echo "cpu:         $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')"
    echo "cpu threads: $(nproc)"
    echo "memory:      $(awk '/MemTotal/ {printf "%.1f GiB", $2/1048576}' /proc/meminfo)"
    echo "filesystem:  $(df -T "$DIR" | awk 'NR==2 {print $2 " on " $1}')"
    echo "engines:     $(build/walrus-bench --version), walrusdb $(git rev-parse --short HEAD 2>/dev/null || echo '?')"
    echo "compiler:    $(${CC:-cc} --version | head -1)"
    echo "settings:    keys=$KEYS seconds=$RUN_SECONDS runs=$RUNS threads=4 cache_mb=16 value_size=100 unless the experiment says otherwise"
} > "$out/machine.txt"
cat "$out/machine.txt"

# A failure does not stop the rest. Its reason is on the screen, and it is listed at the end.
failed=""
# bench <experiment> "<engines>" "<workloads>" [options that differ]
bench() {
    local name=$1 engines=$2 workloads=$3 e w r
    shift 3
    for w in $workloads; do
        for r in $(seq "$RUNS"); do
            [ "$r" = 1 ] || engines="${engines#* } ${engines%% *}" # another one goes first
            for e in $engines; do
                build/walrus-bench --experiment "$name" --engine "$e" --workload "$w" \
                    --run "$r" --seconds "$RUN_SECONDS" --keys "$KEYS" --threads 4 \
                    --cache-mb 16 --value-size 100 --dir "$DIR" --csv "$csv" "$@" | grep ' run ' ||
                    failed+="  $name: $e $w run $r $*"$'\n'
            done
        done
    done
}

all="sqlite leveldb walrusdb"
part=0
for x in $EXPERIMENTS; do
    part=$((part + 1))
    echo "== $x (part $part of $(wc -w <<<"$EXPERIMENTS"), $(date +%H:%M))"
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
                --sync-delay-us 1000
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
echo "To show these results in the README: bench/plot.py $out --readme"
