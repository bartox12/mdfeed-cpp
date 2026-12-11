"""Check the C++ order book against the Python project and against Tardis's own book output.

    uv run python validate.py --lob-dir ../../lob-microstructure-research --date 2026-11-01

Runs `replay_bench --mode dump`, which replays the day file in C++ and writes the book after every
exchange event (the last update with each timestamp), then compares it with:

1. lob-microstructure-research's rebuilt book (data/derived/<symbol>_<date>_book.parquet): the best
   3 levels per side after *every* event, written by the Numba replay. Must match exactly.
2. Tardis `book_snapshot_25`, the top 25 levels per side as computed by Tardis from the same feed:
   all 25 levels at every 100th snapshot time (the same 20,714 times the Python project checks), and
   the top 3 levels at every snapshot time.
3. Tardis `quotes`: best bid and ask price and size after each change of the top of the book.

Prices and sizes are compared as whole ticks and lots. Writes results/validation_<date>.json and
exits with an error if anything differs.
"""

from __future__ import annotations

import argparse
import json
import subprocess
from datetime import date
from pathlib import Path

import numpy as np
import polars as pl

ROOT = Path(__file__).resolve().parents[1]
TOP = 3  # levels per side dumped for every event
DEPTH = 25  # levels per side at the sampled snapshot times


def to_ticks(values: np.ndarray, step: float) -> np.ndarray:
    """Float prices or sizes -> whole ticks or lots; a missing level (NaN) -> 0, as in the C++ dump."""
    return np.where(np.isnan(values), 0, np.round(values / step)).astype(np.int64)


def cpp_frame(path: Path, depth: int) -> pl.DataFrame:
    """A replay_bench dump: per row ts, seq, then depth x (bid price, bid qty, ask price, ask qty)."""
    raw = np.fromfile(path, dtype=np.int64).reshape(-1, 2 + 4 * depth)
    cols = {"timestamp": raw[:, 0], "cpp_seq": raw[:, 1]}
    for j, name in enumerate(value_columns(depth)):
        cols[name] = raw[:, 2 + j]
    return pl.DataFrame(cols)


def value_columns(depth: int) -> list[str]:
    """Names of the C++ columns (prefixed, so they never clash with the reference columns in a join)."""
    return [f"cpp_{n}_{k}" for k in range(depth) for n in ("bid_price", "bid_qty", "ask_price", "ask_qty")]


def reference_ticks(df: pl.DataFrame, depth: int, size_name: str, tick: float, lot: float) -> np.ndarray:
    """Columns bid_price_k, bid_<size>_k, ask_price_k, ask_<size>_k as an int matrix in the C++ layout."""
    out = []
    for k in range(depth):
        for side in ("bid", "ask"):
            out.append(to_ticks(df[f"{side}_price_{k}"].to_numpy(), tick))
            out.append(to_ticks(df[f"{side}_{size_name}_{k}"].to_numpy(), lot))
    return np.column_stack(out)


def compare(ours: np.ndarray, ref: np.ndarray, timestamps: np.ndarray, expected: int) -> dict:
    """Row-wise exact comparison; `expected` is how many rows should have been compared."""
    same = (ours == ref).all(axis=1)
    bad = timestamps[~same][:5].tolist()
    level1 = (ours[:, :4] == ref[:, :4]).all(axis=1)
    return {
        "compared": int(expected),
        "found": int(len(same)),
        "exact_match": int(same.sum()),
        "exact_match_pct": float(100 * same.sum() / expected) if expected else 0.0,
        "best_level_match_pct": float(100 * level1.sum() / expected) if expected else 0.0,
        "first_mismatch_timestamps": bad,
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--lob-dir", type=Path, default=ROOT.parent / "lob-microstructure-research")
    parser.add_argument("--date", type=date.fromisoformat, default=date(2026, 11, 1))
    parser.add_argument("--symbol", default="BTCUSDT")
    parser.add_argument("--input", type=Path, help="day file (default: data/<symbol>_<date>.bin)")
    parser.add_argument("--replay-bench", type=Path, default=ROOT / "build/release/replay_bench")
    parser.add_argument("--snapshot-every", type=int, default=100, help="full top-25 check at every n-th snapshot")
    parser.add_argument("--tick", type=float, default=0.1)
    parser.add_argument("--lot", type=float, default=0.001)
    args = parser.parse_args()

    tardis = args.lob_dir / "data" / "parquet"
    snap_path = tardis / "book_snapshot_25" / args.symbol / f"{args.date}.parquet"
    quotes_path = tardis / "quotes" / args.symbol / f"{args.date}.parquet"
    lob_book = args.lob_dir / "data" / "derived" / f"{args.symbol}_{args.date}_book.parquet"
    day_file = args.input or ROOT / "data" / f"{args.symbol}_{args.date}.bin"
    work = ROOT / "data" / "validation"
    work.mkdir(parents=True, exist_ok=True)
    report: dict = {"date": str(args.date), "symbol": args.symbol}

    # Snapshot times for the deep check: the same selection as lob-microstructure-research
    # (data/build_book.py). Several snapshots can share a timestamp; the last one is the state after all.
    ts = pl.read_parquet(snap_path, columns=["timestamp"]).with_row_index()
    last = ts.filter(pl.col("timestamp").is_last_distinct())
    rows = last["index"].gather_every(args.snapshot_every)
    sample = (
        pl.scan_parquet(snap_path).with_row_index().filter(pl.col("index").is_in(rows.implode())).drop("index").collect()
    )
    sample["timestamp"].to_numpy().astype(np.int64).tofile(work / "check_ts.bin")
    del ts

    # The C++ replay: top 3 after every event, top 25 at the sampled snapshot times.
    cmd = [
        str(args.replay_bench), "--input", str(day_file), "--mode", "dump",
        "--top", str(TOP), "--dump-top", str(work / "cpp_top3.bin"),
        "--check-ts", str(work / "check_ts.bin"), "--check-depth", str(DEPTH),
        "--check-out", str(work / "cpp_top25.bin"), "--json", str(work / "cpp_dump.json"),
    ]  # fmt: skip
    print(" ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    dump = json.loads((work / "cpp_dump.json").read_text())
    report["cpp_events"] = dump["events"]
    report["cpp_crossed_events"] = dump["crossed_events"]
    top3 = cpp_frame(work / "cpp_top3.bin", TOP)
    if top3["timestamp"].n_unique() != top3.height:
        raise SystemExit("an exchange timestamp occurs in two separate events: the joins below assume it does not")
    cols3 = value_columns(TOP)

    # 1. vs the Python project's book, event by event.
    if lob_book.exists():
        lob = pl.read_parquet(lob_book)
        same_times = lob.height == top3.height and (lob["timestamp"].to_numpy() == top3["timestamp"].to_numpy()).all()
        res = compare(top3.select(cols3).to_numpy(), reference_ticks(lob, TOP, "size", args.tick, args.lot),
                      top3["timestamp"].to_numpy(), lob.height) if same_times else {"same_event_times": False}
        report["python_project_top3_every_event"] = {"same_event_times": bool(same_times), **res}
        del lob
    else:
        report["python_project_top3_every_event"] = {"skipped": f"{lob_book} not found"}

    # 2a. vs Tardis snapshots: all 25 levels at every n-th snapshot time.
    top25 = cpp_frame(work / "cpp_top25.bin", DEPTH)
    joined = sample.join(top25, on="timestamp", how="inner")
    res = compare(joined.select(value_columns(DEPTH)).to_numpy(),
                  reference_ticks(joined, DEPTH, "amount", args.tick, args.lot),
                  joined["timestamp"].to_numpy(), sample.height)
    report["tardis_snapshots_top25_sampled"] = {"every_nth_snapshot": args.snapshot_every, **res}
    del sample, joined, top25

    # 2b. vs Tardis snapshots: top 3 levels at every snapshot time.
    snap_cols = ["timestamp"] + [f"{s}_{f}_{k}" for k in range(TOP) for s in ("bid", "ask")
                                 for f in ("price", "amount")]
    snaps = pl.read_parquet(snap_path, columns=snap_cols).filter(pl.col("timestamp").is_last_distinct())
    joined = snaps.join(top3, on="timestamp", how="inner")
    res = compare(joined.select(cols3).to_numpy(), reference_ticks(joined, TOP, "amount", args.tick, args.lot),
                  joined["timestamp"].to_numpy(), snaps.height)
    report["tardis_snapshots_top3_all"] = res
    del snaps, joined

    # 3. vs Tardis quotes: best bid/ask price and size (the last quote per timestamp).
    quotes = pl.read_parquet(quotes_path).unique("timestamp", keep="last").sort("timestamp")
    joined = quotes.join(top3.select("timestamp", *cols3[:4]), on="timestamp", how="inner")
    ref = np.column_stack([to_ticks(joined[c].to_numpy(), step) for c, step in
                           (("bid_price", args.tick), ("bid_amount", args.lot),
                            ("ask_price", args.tick), ("ask_amount", args.lot))])
    res = compare(joined.select(cols3[:4]).to_numpy(), ref, joined["timestamp"].to_numpy(), joined.height)
    report["tardis_quotes_best_bid_ask"] = {"quotes": quotes.height, **res}

    out = ROOT / "results" / f"validation_{args.date}.json"
    out.parent.mkdir(exist_ok=True)
    out.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    checks = [v for v in report.values() if isinstance(v, dict) and "exact_match_pct" in v]
    python = report["python_project_top3_every_event"]
    if (report["cpp_crossed_events"] != 0 or python.get("same_event_times") is False
            or any(c["exact_match_pct"] != 100.0 for c in checks)):
        raise SystemExit("validation FAILED")
    print("validation passed: every comparison matches exactly")


if __name__ == "__main__":
    main()
