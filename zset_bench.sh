#!/usr/bin/env bash
#
# zset_bench.sh — benchmark the skiplist vs the radix-tree zset backend
# (REDIS_ZSET_RADIX) on two datasets:
#   1. English words   (members = words from a remote word list)
#   2. Integers        (members = "int:<n>", lots of them)
#
# For each dataset x backend it reports: bulk-load throughput, ZADD rps,
# ZRANGE/ZREVRANGE rps (incl. WITHSCORES and large ranges), key memory and
# process used_memory, then diffs the full sorted output of the two backends
# to prove they agree.
#
# Usage:
#   ./zset_bench.sh                # full run (all words + 1,000,000 ints)
#   WORDS_LIMIT=50000 INT_COUNT=200000 ./zset_bench.sh   # quicker run
#
# Env knobs (all optional):
#   REDIS_DIR     repo root containing src/redis-server   (default: script dir)
#   WORDS_LIMIT   max words to load, 0 = all              (default: 0)
#   INT_COUNT     number of integer members               (default: 1000000)
#   PORT_SKIP / PORT_RADIX   server ports                 (default: 7901 / 7902)

set -uo pipefail

REDIS_DIR="${REDIS_DIR:-$(cd "$(dirname "$0")" && pwd)}"
WORDS_LIMIT="${WORDS_LIMIT:-1000000}"
INT_COUNT="${INT_COUNT:-1000000}"
PORT_SKIP="${PORT_SKIP:-7901}"
PORT_RADIX="${PORT_RADIX:-7902}"
WORDS_URL="https://raw.githubusercontent.com/asheshvidyut/words/refs/heads/main/words.txt"

SERVER="$REDIS_DIR/src/redis-server"
CLI="$REDIS_DIR/src/redis-cli"
BENCH="$HOME/bin/memtier_benchmark"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/zsetbench.XXXXXX")"

for bin in "$SERVER" "$CLI"; do
  [ -x "$bin" ] || { echo "ERROR: not found/executable: $bin (run 'make' in $REDIS_DIR)"; exit 1; }
done
command -v "$BENCH" >/dev/null || { echo "ERROR: not found: $BENCH (please install it)"; exit 1; }

cleanup() {
  "$CLI" -p "$PORT_SKIP"  shutdown nosave 2>/dev/null
  "$CLI" -p "$PORT_RADIX" shutdown nosave 2>/dev/null
  pkill -f "redis-server .*$PORT_SKIP"  2>/dev/null
  pkill -f "redis-server .*$PORT_RADIX" 2>/dev/null
  rm -rf "$WORK"
}
trap cleanup EXIT

rps() { awk '/^Totals/{print $2}'; }
now() { python3 -c 'import time;print(time.time())'; }

# ---- build datasets (one ZADD command per line, for redis-cli --pipe) --------
WORDS_RAW="$WORK/words.txt"
WORDS_CMDS="$WORK/words_cmds.txt"
INT_CMDS="$WORK/int_cmds.txt"

echo "Downloading word list ..."
if ! curl -fsSL "$WORDS_URL" -o "$WORDS_RAW"; then
  echo "ERROR: failed to download $WORDS_URL"; exit 1
fi
# random score per word; skip blank lines; optional limit
awk -v lim="$WORDS_LIMIT" '
BEGIN{srand(1)}
NF>0 { sub(/\r$/, "", $1); words[++count] = $1 }
END {
  n = 0
  for (cycle = 0; ; cycle++) {
    for (i = 1; i <= count; i++) {
      member = words[i]
      if (cycle > 0) member = member "-" cycle
      printf "ZADD words %d %s\n", int(rand()*1000000), member
      if (lim>0 && ++n >= lim) exit
      if (lim==0 && cycle==0 && i==count) exit
    }
  }
}' "$WORDS_RAW" > "$WORDS_CMDS"
WORDS_N=$(wc -l < "$WORDS_CMDS" | tr -d ' ')

echo "Generating $INT_COUNT integer members ..."
awk -v c="$INT_COUNT" 'BEGIN{srand(2); for(i=0;i<c;i++) printf "ZADD ints %d int:%d\n", int(rand()*10000000), i}' > "$INT_CMDS"

echo "Datasets: words=$WORDS_N  ints=$INT_COUNT"
echo

# ---- run one (dataset, backend) cell ----------------------------------------
# args: <flag 0|1> <port> <datadir> <cmds-file> <key> <dump-out>
run_cell() {
  local flag="$1" port="$2" dir="$3" cmds="$4" key="$5" dump="$6"
  rm -rf "$dir"; mkdir -p "$dir"
  REDIS_ZSET_RADIX="$flag" "$SERVER" --port "$port" --dir "$dir" \
      --save "" --appendonly no --logfile "$dir/server.log" --daemonize no &
  local pid=$!
  # wait for readiness
  for _ in $(seq 1 50); do "$CLI" -p "$port" ping >/dev/null 2>&1 && break; sleep 0.1; done

  local t0 t1 card mem used
  t0=$(now); "$CLI" -p "$port" --pipe < "$cmds" >/dev/null; t1=$(now)
  card=$("$CLI" -p "$port" zcard "$key")
  mem=$("$CLI" -p "$port" memory usage "$key" SAMPLES 0)
  used=$("$CLI" -p "$port" info memory | awk -F: '/^used_memory:/{print $2}' | tr -d '\r')

  printf "  bulk-load        : %d in %.2fs = %d inserts/s\n" \
      "$card" "$(echo "$t1-$t0" | bc -l)" "$(echo "($card)/($t1-$t0)" | bc)"
  printf "  MEMORY USAGE     : %s bytes (%.1f B/member)\n" "$mem" "$(echo "scale=2;$mem/$card" | bc -l)"
  printf "  used_memory      : %.1f MB\n" "$(echo "scale=2;$used/1048576" | bc -l)"
  printf "  ZADD (steady)    : %s rps\n" "$("$BENCH" -p "$port" -t 4 -c 50 --pipeline=16 --requests=1500 --key-minimum=1 --key-maximum=10000000 --key-pattern=R:R --command="ZADD bz __key__ int:__key__" --command-ratio=1 --hide-histogram | rps)"
  printf "  ZRANGE 0 99      : %s rps\n" "$("$BENCH" -p "$port" -t 4 -c 50 --pipeline=16 --requests=1500 --command="ZRANGE $key 0 99" --command-ratio=1 --hide-histogram | rps)"
  printf "  ZREVRANGE 0 99   : %s rps\n" "$("$BENCH" -p "$port" -t 4 -c 50 --pipeline=16 --requests=1500 --command="ZREVRANGE $key 0 99" --command-ratio=1 --hide-histogram | rps)"
  printf "  ZRANGE 0 999     : %s rps\n" "$("$BENCH" -p "$port" -t 4 -c 50 --pipeline=16 --requests=500 --command="ZRANGE $key 0 999" --command-ratio=1 --hide-histogram | rps)"
  printf "  ZRANGE 0 999 WS  : %s rps\n" "$("$BENCH" -p "$port" -t 4 -c 50 --pipeline=16 --requests=500 --command="ZRANGE $key 0 999 WITHSCORES" --command-ratio=1 --hide-histogram | rps)"

  "$CLI" -p "$port" zrange "$key" 0 -1 withscores > "$dump"
  "$CLI" -p "$port" shutdown nosave 2>/dev/null
  kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
}

bench_dataset() {
  local name="$1" cmds="$2" key="$3"
  echo "############################################################"
  echo "## DATASET: $name"
  echo "############################################################"
  echo "----- SKIPLIST (baseline) -----"
  run_cell 0 "$PORT_SKIP"  "$WORK/skip_$name"  "$cmds" "$key" "$WORK/dump_skip_$name.txt"
  echo "----- RADIX (REDIS_ZSET_RADIX=1) -----"
  run_cell 1 "$PORT_RADIX" "$WORK/radix_$name" "$cmds" "$key" "$WORK/dump_radix_$name.txt"
  echo -n "----- correctness ($name): "
  if diff -q "$WORK/dump_skip_$name.txt" "$WORK/dump_radix_$name.txt" >/dev/null; then
    echo "IDENTICAL OK -----"
  else
    echo "DIFFERENT FAIL -----"; diff "$WORK/dump_skip_$name.txt" "$WORK/dump_radix_$name.txt" | head
  fi
  echo
}

bench_dataset "words" "$WORDS_CMDS" "words"
bench_dataset "ints"  "$INT_CMDS"  "ints"
echo "Done."
