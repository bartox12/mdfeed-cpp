#!/usr/bin/env bash
# One network run: snapshot server + feed handler + publisher on this machine, for one drop rate.
# Afterwards the handler's book is checked against a replay of the file at every checkpoint.
#
#   scripts/network.sh data/BTCUSDT_2026-11-01.bin 0.001                 # 0.1% of packets dropped
#   scripts/network.sh data/BTCUSDT_2026-11-01.bin 0 --rate 2000000      # extra arguments go to the publisher
#   scripts/network.sh data/BTCUSDT_2026-11-01.bin 0 --unicast           # (and --unicast to the handler too)
#
# BUILD (default build/release), RESULTS (default results) and NAME (default network_drop_<rate>)
# can be set in the environment. Writes $RESULTS/$NAME/{publisher,handler,snapshot_server,verify}.json
# and the logs.
set -euo pipefail

DAY=$1
DROP=$2
shift 2  # what is left in "$@" goes to the publisher
BUILD=${BUILD:-build/release}
OUT=${RESULTS:-results}/${NAME:-network_drop_${DROP}}
mkdir -p "$OUT"
# No arrays and ${1+"$@"} instead of "$@": macOS ships bash 3.2, which with `set -u` treats an empty
# list of arguments as an unset variable.
UNICAST=""
for a in ${1+"$@"}; do
  if [[ $a == --unicast ]]; then UNICAST=--unicast; fi
done

SERVER=""
HANDLER=""
cleanup() { kill "$SERVER" "$HANDLER" 2>/dev/null || true; }
trap cleanup EXIT

"$BUILD/snapshot_server" --json "$OUT/snapshot_server.json" >/dev/null 2>"$OUT/snapshot_server.log" &
SERVER=$!
sleep 0.5
"$BUILD/handler" $UNICAST --checkpoints "$OUT/checkpoints.bin" --json "$OUT/handler.json" \
  >/dev/null 2>"$OUT/handler.log" &
HANDLER=$!
sleep 0.5

echo "publisher: drop rate $DROP ${*:-}"
"$BUILD/publisher" --input "$DAY" --drop-rate "$DROP" --json "$OUT/publisher.json" ${1+"$@"} >/dev/null
wait "$HANDLER"   # stops by itself after the end-of-session heartbeat, once it is in sync
HANDLER=""
kill -INT "$SERVER"
wait "$SERVER" || true
SERVER=""

# Rebuild the book from the file without any network and compare it at every checkpoint.
"$BUILD/replay_bench" --input "$DAY" --mode verify --checkpoints "$OUT/checkpoints.bin" \
  --json "$OUT/verify.json" >/dev/null
cat "$OUT/verify.json"
