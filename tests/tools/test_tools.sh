#!/usr/bin/env bash
# Tests for walrus-shell and walrus-import, run as a user would.
#   tests/tools/test_tools.sh [build directory]
set -u
cd "$(dirname "$0")/../.."
build=${1:-build}
shell=$build/walrus-shell
import=$build/walrus-import
tmp=$(mktemp -d /tmp/walrus-test-tools-XXXXXX)
trap 'rm -rf "$tmp"' EXIT
checks=0 failed=0

# expect <what> <wanted> <got>
expect() {
    checks=$((checks + 1))
    if [ "$2" != "$3" ]; then
        failed=$((failed + 1))
        printf '  FAIL %s\n    wanted: %s\n    got:    %s\n' "$1" "$2" "$3"
    fi
}
# contains <what> <pattern> <text>
contains() {
    checks=$((checks + 1))
    if ! grep -qE -- "$2" <<<"$3"; then
        failed=$((failed + 1))
        printf '  FAIL %s\n    wanted a match for: %s\n    got: %s\n' "$1" "$2" "$3"
    fi
}
run() { "$shell" "$1" 2>&1; }

# ---------- shell ----------
db=$tmp/shell.db
got=$(run "$db" <<'IN'
put user:42 {"name":"Asha"}
put user:7 two words
put zebra stripes
get user:42
get nobody
del zebra
del zebra
scan user: user;
IN
)
expect "shell session" 'OK
OK
OK
{"name":"Asha"}
(not found)
OK
(not found)
user:42 {"name":"Asha"}
user:7 two words' "$got"

expect "changes are there next time" 'user:42 {"name":"Asha"}
user:7 two words' "$(run "$db" <<<'scan')"
expect "scan from" 'user:7 two words' "$(run "$db" <<<'scan user:7')"
contains ".tree" '^height 1 \| root page 1 \| 0 internal pages \| 1 leaves \| avg leaf fill [0-9]+% \| 2 keys$' "$(run "$db" <<<'.tree')"
contains ".stats" '^cache 2,048 frames \| hit rate [0-9.]+% \| evictions 0 \| dirty 0$' "$(run "$db" <<<'.stats')"
contains ".page" 'slot 0 .*user:42  \(15-byte value\)' "$(run "$db" <<<'.page 1')"
expect ".check" 'ok: 2 keys on 1 pages' "$(run "$db" <<<'.check')"
expect "stops at .exit" 'OK' "$(printf '.sync\n.exit\nput a b\n' | run "$db")"

expect "transactions" 'OK
OK
OK
two
rolled back 1 change
one
(not found)
OK
OK
OK
(not found)
committed 2 changes
t2 kept' "$(run "$tmp/txn.db" <<'IN'
put t1 one
begin
put t1 two
get t1
abort
get t1
get t2
begin
put t2 kept
del t1
del t1
commit
scan
IN
)"
got=$(printf 'begin\nbegin\nput t2 lost\n' | run "$tmp/txn.db"); status=$?
expect "second begin fails" 1 "$status"
expect "leaving undoes the open transaction" 'OK
a transaction is already open; commit or abort it first
OK
transaction not committed: rolled back 1 change' "$got"
expect "and it is undone" 't2 kept' "$(run "$tmp/txn.db" <<<'scan')"
contains ".stats log line" '^log 0\.0 MB since checkpoint \| commits 1 \| fsyncs [1-9]$' \
    "$(printf 'put x y\n.stats\n' | run "$tmp/txn.db")"

# A plain kill ends the shell but still closes the database properly.
mkfifo "$tmp/in"
"$shell" "$tmp/term.db" <"$tmp/in" >"$tmp/out" 2>&1 &
pid=$!
exec 8>"$tmp/in"
printf 'put a b\nbegin\nput a c\n' >&8
for _ in $(seq 1 200); do
    [ "$(stat -c %s "$tmp/term.db/walrus.wal" 2>/dev/null || echo 0)" -gt 32 ] && break
    sleep 0.05
done
kill -TERM "$pid"
exec 8>&-
wait "$pid"
expect "database is fine after a kill" 'a b' "$(run "$tmp/term.db" <<<'scan')"

for bad in 'nonsense' 'get' 'get a b' 'put onlykey' 'scan a b c' '.page x' '.page 999' 'commit' 'abort'; do
    got=$(run "$db" <<<"$bad"); status=$?
    expect "'$bad' fails" 1 "$status"
    checks=$((checks + 1)); [ -n "$got" ] || { failed=$((failed + 1)); echo "  FAIL '$bad' says nothing"; }
done
contains "long key" 'too large' "$(run "$db" <<<"get $(printf 'k%.0s' {1..65})")"
"$shell" "$tmp/no/such/dir" </dev/null >/dev/null 2>&1; expect "cannot open" 1 $?

# ---------- import ----------
db=$tmp/import.db
{
    echo 'key,value'
    echo 'plain,value'
    echo 'quoted,"a, ""b"", c"'
    echo '"key, too",x'
    echo 'empty,'
    echo ''
    printf 'crlf,line\r\n'
    echo 'plain,replaced'
    echo 'onecolumn'
    echo 'three,col,umns'
    echo 'open,"never closed'
    echo 'mid"quote,x'
    echo 'after,"quote"x'
    echo ',nokey'
    echo "$(printf 'k%.0s' {1..65}),x"
    echo "$(printf 'k%.0s' {1..64}),ok"
    echo "toolong,$(printf 'v%.0s' {1..1025})"
    printf 'last,no newline'
} >"$tmp/small.csv"
out=$("$import" "$db" "$tmp/small.csv" 2>"$tmp/err"); status=$?
expect "import works" 0 "$status"
contains "import summary" '^imported 8 rows in .* \| skipped 8 \| last committed line 18$' "$out"
contains "import count check" '^checked: 7 keys in the database, 7 new and 1 replaced$' "$out"
expect "bad lines are named" '9 10 11 12 13 14 15 17 ' "$(sed -n 's/^line \([0-9]*\) skipped.*/\1/p' "$tmp/err" | tr '\n' ' ')"
expect "imported rows" 'crlf line
empty 
key, too x
last no newline
plain replaced
quoted a, "b", c' "$(run "$db" <<<'scan' | grep -v kkkk)"

# A batch is 10,000 rows, so this makes three.
awk 'BEGIN { for (i = 1; i <= 25000; i++) printf "user%08d,value %d\n", i, i }' >"$tmp/big.csv"
db=$tmp/big.db
head -n 12000 "$tmp/big.csv" >"$tmp/part.csv"
out=$("$import" "$db" "$tmp/part.csv" 2>"$tmp/err")
contains "batches are reported" 'last committed line 10000$' "$(cat "$tmp/err")"
contains "first part" '^imported 12,000 rows .* last committed line 12,000$' "$out"
out=$("$import" --resume-from 12000 "$db" "$tmp/big.csv" 2>/dev/null)
contains "resume loads only the rest" '^imported 13,000 rows .* last committed line 25,000$' "$out"
contains "resume count check" '^checked: 25,000 keys in the database, 13,000 new and 0 replaced$' "$out"
contains "sorted import fills pages" 'avg leaf fill 9[0-9]% \| 25,000 keys' "$(run "$db" <<<'.tree')"

# Ctrl-C in the middle: what was read is saved, and resuming completes it.
db=$tmp/stop.db
mkfifo "$tmp/pipe"
"$import" "$db" "$tmp/pipe" >"$tmp/out" 2>"$tmp/err" &
pid=$!
exec 9>"$tmp/pipe"
head -n 10500 "$tmp/big.csv" >&9
for _ in $(seq 1 200); do grep -q 'line 10000' "$tmp/err" && break; sleep 0.05; done
kill -INT "$pid"
sed -n '10501p' "$tmp/big.csv" >&9 # wakes the reader, which then sees the signal
exec 9>&-
wait "$pid"; expect "interrupted import" 130 $?
line=$(sed -n 's/^interrupted; use --resume-from \([0-9]*\).*/\1/p' "$tmp/err")
out=$("$import" --resume-from "${line:-0}" "$db" "$tmp/big.csv" 2>/dev/null)
contains "resume after interrupt" '^checked: 25,000 keys in the database, [0-9,]+ new and 0 replaced$' "$out"

"$import" "$tmp/x.db" "$tmp/missing.csv" >/dev/null 2>&1; expect "missing file" 1 $?
"$import" --resume-from abc "$tmp/x.db" "$tmp/big.csv" >/dev/null 2>&1; expect "bad line number" 2 $?
"$import" >/dev/null 2>&1; expect "no arguments" 2 $?

echo "test_tools: $checks checks, $failed failed"
[ "$failed" -eq 0 ]
