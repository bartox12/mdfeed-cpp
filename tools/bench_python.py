"""Python/Numba baseline: the lob-microstructure-research replay kernel on the same day file.

    uv run python bench_python.py --input ../data/BTCUSDT_2026-11-01.bin --repeat 5

The same work as `replay_bench --mode throughput --top 3`: apply every update in file order and,
after the last update of each exchange timestamp, copy the 3 best levels per side. Same input (the
converted .bin), same chunk size, same machine. As in the C++ benchmark only the replay itself is
timed: building the kernel's input arrays from the records (the C++ side reads them straight from
the file) and the first call, which compiles the kernel, are not.
"""

from __future__ import annotations

import argparse
import json
import platform
import time
from pathlib import Path

import numba
import numpy as np

from lob_ladder import DEPTH_CHECK, DEPTH_OUT, Ladder, flush, replay_chunk
from mdformat import FLAG_END_OF_EVENT, FLAG_SNAPSHOT, read_day_file


def kernel_inputs(rec: np.ndarray, offset: int, lot: float) -> tuple[np.ndarray, ...]:
    """Records -> the arrays replay_chunk takes (as built from Parquet in lob-microstructure-research)."""
    return (
        np.ascontiguousarray(rec["ts_us"]),
        (rec["flags"] & FLAG_SNAPSHOT) != 0,
        rec["side"] == 0,
        rec["price"] - offset,
        rec["qty"] * lot,  # sizes in BTC as float64, like the Parquet column
    )


def empty_outputs(n: int) -> list[np.ndarray]:
    return [np.zeros(n, np.int64), np.zeros((n, DEPTH_OUT), np.int64), np.zeros((n, DEPTH_OUT)),
            np.zeros((n, DEPTH_OUT), np.int64), np.zeros((n, DEPTH_OUT))]


def no_checks() -> tuple[np.ndarray, list[np.ndarray]]:
    """No validation timestamps: the deep top-25 recording is switched off, as in a plain replay."""
    return np.zeros(0, np.int64), [np.zeros((0, DEPTH_CHECK), np.int64), np.zeros((0, DEPTH_CHECK)),
                                   np.zeros((0, DEPTH_CHECK), np.int64), np.zeros((0, DEPTH_CHECK))]


def one_pass(records: np.ndarray, lo: int, hi: int, lot: float, chunk_rows: int) -> tuple[float, float, int]:
    """Replays the whole day once. Returns (replay seconds, preparation seconds, rows written)."""
    ladder = Ladder.empty(lo, hi)
    check_ts, checks = no_checks()
    replay_s = prepare_s = 0.0
    rows = 0
    for start in range(0, len(records), chunk_rows):
        t0 = time.perf_counter()
        inputs = kernel_inputs(records[start : start + chunk_rows], ladder.offset, lot)
        out = empty_outputs(len(inputs[0]))
        t1 = time.perf_counter()
        rows += replay_chunk(*inputs, ladder.bid, ladder.ask, ladder.state, *out, check_ts, *checks)
        replay_s += time.perf_counter() - t1
        prepare_s += t1 - t0
    flush(ladder, check_ts, checks)  # the book after the very last timestamp
    return replay_s, prepare_s, rows + 1


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--repeat", type=int, default=5)
    parser.add_argument("--chunk-rows", type=int, default=1 << 22, help="same as replay_bench --chunk")
    parser.add_argument("--json", type=Path)
    args = parser.parse_args()

    header, records = read_day_file(args.input)
    lot = header["lot_size_e9"] / 1e9
    lo = hi = None
    events = 0
    for start in range(0, len(records), args.chunk_rows):  # one pass for the price range, as the original does
        chunk = records[start : start + args.chunk_rows]
        lo = int(chunk["price"].min()) if lo is None else min(lo, int(chunk["price"].min()))
        hi = int(chunk["price"].max()) if hi is None else max(hi, int(chunk["price"].max()))
        events += int(((chunk["flags"] & FLAG_END_OF_EVENT) != 0).sum())

    # Compile once on a few rows, outside the timing.
    warm = Ladder.empty(lo, hi)
    check_ts, checks = no_checks()
    inputs = kernel_inputs(records[:1000], warm.offset, lot)
    replay_chunk(*inputs, warm.bid, warm.ask, warm.state, *empty_outputs(1000), check_ts, *checks)
    flush(warm, check_ts, checks)
    del warm

    replay, prepare = [], []
    rows = 0
    for i in range(args.repeat):
        r, p, rows = one_pass(records, lo, hi, lot, args.chunk_rows)
        replay.append(r)
        prepare.append(p)
        print(f"pass {i + 1}/{args.repeat}: replay {r:.3f} s, preparing inputs {p:.3f} s", flush=True)
    median = float(np.median(replay))
    result = {
        "program": "bench_python (lob-microstructure-research Numba kernel)",
        "python": platform.python_version(),
        "numba": numba.__version__,
        "numpy": np.__version__,
        "messages": len(records),
        "events": events,
        "rows_written": rows,
        "top_levels_copied_per_event": DEPTH_OUT,
        "chunk_rows": args.chunk_rows,
        "ladder_ticks_per_side": hi - lo + 1 + 2 * 1000,
        "passes": args.repeat,
        "replay_seconds_per_pass": [round(x, 6) for x in replay],
        "replay_seconds_median": median,
        "replay_seconds_min": min(replay),
        "messages_per_second_median": len(records) / median,
        "ns_per_message_median": median * 1e9 / len(records),
        "prepare_inputs_seconds_median": float(np.median(prepare)),
    }
    if rows != events:
        raise SystemExit(f"the kernel wrote {rows} rows but the file has {events} events")
    text = json.dumps(result)
    print(text)
    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(text + "\n")


if __name__ == "__main__":
    main()
