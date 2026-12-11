#!/usr/bin/env bash
# Every result in README.md comes from one of these steps. `scripts/run.sh all` runs everything; each
# step also runs on its own, e.g. `scripts/run.sh test`. Run it from the repository root.
#
#   build | test | asan   C++ build (release, warnings are errors) and unit tests (+ sanitizers)
#   pytest                lint and tests of the Python tools
#   data                  Parquet from ../lob-microstructure-research -> data/BTCUSDT_<date>.bin
#   stats                 facts about the day behind the data structure -> results/book_stats_*.json
#   bench                 C++ replay benchmark -> results/replay_*.json
#   bench-python          Numba baseline on the same file -> results/numba_baseline.json
#   validate              C++ book vs the Python project and Tardis -> results/validation_<date>.json
#   network               publisher + snapshot server + handler at 0%, 0.1%, 1% loss, paced at RATE updates/s,
#                         and once at full speed -> results/network_*
#
# Settings (environment variables): DATE, SYMBOL, LOB (path of lob-microstructure-research),
# BUILD (C++ build directory), PYTHON (how to run Python in tools/), REPEAT (benchmark passes),
# RATE (publisher pace in the network runs).
set -euo pipefail
cd "$(dirname "$0")/.."

DATE=${DATE:-2026-11-01}
SYMBOL=${SYMBOL:-BTCUSDT}
LOB=${LOB:-../lob-microstructure-research}
BUILD=${BUILD:-build/release}
PYTHON=${PYTHON:-uv run python}
REPEAT=${REPEAT:-5}
RATE=${RATE:-1000000}
DAY=data/${SYMBOL}_${DATE}.bin

machine() { mkdir -p results && bash scripts/machine_info.sh > results/machine.txt; }
absolute() { (cd "$1" && pwd); }  # the Python steps run in tools/, so they get absolute paths

step() {
  case $1 in
    build)
      cmake --preset release -DMDFEED_WERROR=ON
      cmake --build --preset release ;;
    test)
      step build
      ctest --preset release ;;
    asan)
      cmake --preset asan -DMDFEED_WERROR=ON
      cmake --build --preset asan
      ctest --preset asan ;;
    pytest)
      (cd tools && $PYTHON -m ruff check . && $PYTHON -m pytest -q) ;;
    data)
      lob=$(absolute "$LOB")
      (cd tools && $PYTHON convert.py --lob-dir "$lob" --date "$DATE" --symbol "$SYMBOL") ;;
    stats)
      (cd tools && $PYTHON book_stats.py --input "../$DAY") ;;
    bench)
      machine
      "$BUILD/replay_bench" --input "$DAY" --mode throughput --repeat "$REPEAT" --json results/replay_throughput.json
      "$BUILD/replay_bench" --input "$DAY" --mode throughput --top 3 --repeat "$REPEAT" \
        --json results/replay_throughput_top3.json
      "$BUILD/replay_bench" --input "$DAY" --mode update-latency --json results/replay_update_latency.json
      "$BUILD/replay_bench" --input "$DAY" --mode event-latency --json results/replay_event_latency.json ;;
    bench-python)
      machine
      (cd tools && $PYTHON bench_python.py --input "../$DAY" --repeat "$REPEAT" --json ../results/numba_baseline.json) ;;
    validate)
      lob=$(absolute "$LOB")
      bench=$(absolute "$BUILD")/replay_bench
      (cd tools && $PYTHON validate.py --lob-dir "$lob" --date "$DATE" --symbol "$SYMBOL" --replay-bench "$bench") ;;
    network)
      machine
      for drop in 0 0.001 0.01; do BUILD=$BUILD bash scripts/network.sh "$DAY" "$drop" --rate "$RATE"; done
      BUILD=$BUILD NAME=network_full_speed bash scripts/network.sh "$DAY" 0 ;;
    all)
      for s in test asan pytest data stats bench bench-python validate network; do step "$s"; done ;;
    *)
      sed -n '2,17p' "$0"
      exit 2 ;;
  esac
}

step "${1:-help}"
