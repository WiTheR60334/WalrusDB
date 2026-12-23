#!/usr/bin/env bash
# Runs every walrus-bench workload against every engine and writes one CSV,
# plus a text file describing the machine, to bench/results/.
#
#   bench/run_bench.sh                 # defaults below
#   KEYS=1000000 OPS=50000 THREADS="1 8 32" bench/run_bench.sh
#   LABEL=laptop DIR=/mnt/ssd bench/run_bench.sh
#
# DIR must be on the disk you want to measure: fsync cost is what dominates
# durable writes, and a tmpfs /tmp makes fsync free.
set -euo pipefail

cd "$(dirname "$0")/.."
KEYS=${KEYS:-100000}
OPS=${OPS:-10000}
RUNS=${RUNS:-3}
THREADS=${THREADS:-"1 4"}
ENGINES=${ENGINES:-"all walrusdb-nogroup"}
CACHE_MB=${CACHE_MB:-16}
VALUE_SIZE=${VALUE_SIZE:-100}
DIR=${DIR:-build/bench-data}
LABEL=${LABEL:-baseline-$(uname -n | tr -c "A-Za-z0-9\n-" _)}

make -s build/walrus-bench
mkdir -p bench/results "$DIR"

stamp=$(date +%Y-%m-%d)
csv="bench/results/${LABEL}-${stamp}.csv"
info="bench/results/${LABEL}-${stamp}.machine.txt"
rm -f "$csv"

{
    echo "date:        $(date -Iseconds)"
    echo "kernel:      $(uname -srm)"
    echo "cpu:         $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ *//')"
    echo "cores:       $(nproc)"
    echo "memory:      $(awk '/MemTotal/ {printf "%.1f GiB", $2/1048576}' /proc/meminfo)"
    echo "data dir:    $DIR"
    echo "filesystem:  $(df -T "$DIR" | awk 'NR==2 {print $2 " on " $1}')"
    echo "engines:     $(build/walrus-bench --version)"
    echo "compiler:    $(${CC:-cc} --version | head -1)"
    echo "settings:    keys=$KEYS ops=$OPS runs=$RUNS threads=[$THREADS] cache_mb=$CACHE_MB value_size=$VALUE_SIZE"
} > "$info"
cat "$info"

for t in $THREADS; do
    for e in $ENGINES; do
        build/walrus-bench --keys "$KEYS" --ops "$OPS" --runs "$RUNS" --threads "$t" --engine "$e" \
            --cache-mb "$CACHE_MB" --value-size "$VALUE_SIZE" --dir "$DIR" --csv "$csv"
    done
done

echo
echo "wrote $csv and $info"
