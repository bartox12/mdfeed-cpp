"""Convert one day of Tardis `incremental_book_L2` Parquet into the mdfeed binary day file.

    uv run python convert.py --lob-dir ../../lob-microstructure-research --date 2026-11-01

Input: the Parquet file written by lob-microstructure-research (`data/download.py`), one row per
price-level update in Tardis order (by local arrival time): timestamp (exchange, microseconds),
is_snapshot, side ("bid"/"ask"), price (USDT), amount (BTC, the new total size at that price).

Output: data/<symbol>_<date>.bin = FileHeader + one 32-byte BookUpdate per row (see
include/mdfeed/message.hpp and mdformat.py), and results/convert_<date>.json with counts.

Per row:
  seq    = row number + 1 (1, 2, 3, ...: the publisher's sequence number)
  ts_us  = exchange timestamp
  price  = price / tick, an integer number of ticks (checked: the rounding error must be ~0)
  qty    = amount / lot, an integer number of lots (checked the same way, and that it fits 32 bits)
  flags  = SNAPSHOT if is_snapshot; END_OF_EVENT if the next row has another timestamp (or there
           is no next row). That is the same "event" the Python replay uses: the book is read once
           all updates with one exchange timestamp are applied.
"""

from __future__ import annotations

import argparse
import json
import time
from datetime import date
from pathlib import Path

import numpy as np
import polars as pl

from mdformat import FLAG_END_OF_EVENT, FLAG_SNAPSHOT, RECORD, write_day_file

ROOT = Path(__file__).resolve().parents[1]
MAX_ROUNDING_ERROR = 1e-6  # in ticks or lots; anything larger means the tick/lot size is wrong


def convert_chunks(path: Path, tick: float, lot: float, chunk_rows: int, stats: dict):
    """Yields arrays of BookUpdate records, chunk by chunk, and fills `stats` along the way."""
    scan = pl.scan_parquet(path).select(
        "timestamp", "is_snapshot", "price", "amount", is_bid=pl.col("side") == "bid", is_ask=pl.col("side") == "ask"
    )
    total = scan.select(pl.len()).collect().item()
    start = 0
    prev_snapshot = False
    while start < total:
        # One extra row: END_OF_EVENT of our last row depends on the next row's timestamp.
        df = scan.slice(start, chunk_rows + 1).collect()
        n = min(chunk_rows, df.height, total - start)
        ts = df["timestamp"].to_numpy()
        snapshot = df["is_snapshot"].to_numpy()[:n]
        is_bid = df["is_bid"].to_numpy()[:n]
        is_ask = df["is_ask"].to_numpy()[:n]
        price = df["price"].to_numpy()[:n] / tick
        amount = df["amount"].to_numpy()[:n] / lot

        ticks = np.round(price)
        lots = np.round(amount)
        if not (is_bid ^ is_ask).all():
            raise ValueError(f"side is neither 'bid' nor 'ask' near row {start}")
        tick_err = float(np.abs(price - ticks).max())
        lot_err = float(np.abs(amount - lots).max())
        if tick_err > MAX_ROUNDING_ERROR or lot_err > MAX_ROUNDING_ERROR:
            raise ValueError(f"prices/sizes are not whole ticks/lots near row {start}: {tick_err=}, {lot_err=}")
        if lots.min() < 0 or lots.max() >= 2**32:
            raise ValueError(f"size does not fit uint32 near row {start}")

        next_ts = ts[1 : n + 1] if df.height > n else np.r_[ts[1:n], -1]  # -1: no next row at the very end
        end = ts[:n] != next_ts

        out = np.zeros(n, dtype=RECORD)
        out["seq"] = np.arange(start + 1, start + n + 1, dtype=np.uint64)
        out["ts_us"] = ts[:n]
        out["price"] = ticks.astype(np.int64)
        out["qty"] = lots.astype(np.uint32)
        out["side"] = is_ask.astype(np.uint8)  # Bid = 0, Ask = 1
        out["flags"] = np.where(snapshot, FLAG_SNAPSHOT, 0) | np.where(end, FLAG_END_OF_EVENT, 0)

        starts_snapshot = snapshot & ~np.r_[prev_snapshot, snapshot[:-1]]
        stats["rows"] += n
        stats["snapshot_rows"] += int(snapshot.sum())
        stats["snapshot_blocks"] += int(starts_snapshot.sum())
        stats["events"] += int(end.sum())
        stats["removals_qty_0"] += int((lots == 0).sum())
        stats["timestamp_decreases"] += int((np.diff(ts[: n + 1 if df.height > n else n]) < 0).sum())
        stats["price_ticks_min"] = min(stats["price_ticks_min"], int(ticks.min()))
        stats["price_ticks_max"] = max(stats["price_ticks_max"], int(ticks.max()))
        stats["qty_lots_max"] = max(stats["qty_lots_max"], int(lots.max()))
        stats["max_tick_rounding_error"] = max(stats["max_tick_rounding_error"], tick_err)
        stats["max_lot_rounding_error"] = max(stats["max_lot_rounding_error"], lot_err)
        prev_snapshot = bool(snapshot[-1])
        start += n
        print(f"  {start:>12,} / {total:,} rows", flush=True)
        yield out


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--lob-dir", type=Path, default=ROOT.parent / "lob-microstructure-research")
    parser.add_argument("--input", type=Path, help="Parquet file (default: from --lob-dir, --symbol, --date)")
    parser.add_argument("--date", type=date.fromisoformat, default=date(2026, 11, 1))
    parser.add_argument("--symbol", default="BTCUSDT")
    parser.add_argument("--tick", type=float, default=0.1, help="price tick in USDT (BTCUSDT perpetual: 0.1)")
    parser.add_argument("--lot", type=float, default=0.001, help="size step in BTC (BTCUSDT perpetual: 0.001)")
    parser.add_argument("--out", type=Path, help="default: data/<symbol>_<date>.bin")
    parser.add_argument("--chunk-rows", type=int, default=5_000_000)
    args = parser.parse_args()

    src = args.input or args.lob_dir / "data/parquet/incremental_book_L2" / args.symbol / f"{args.date}.parquet"
    out = args.out or ROOT / "data" / f"{args.symbol}_{args.date}.bin"
    stats = {
        "input": str(src.name),
        "output": str(out.name),
        "symbol": args.symbol,
        "date": str(args.date),
        "tick": args.tick,
        "lot": args.lot,
        "rows": 0,
        "snapshot_rows": 0,
        "snapshot_blocks": 0,
        "events": 0,
        "removals_qty_0": 0,
        "timestamp_decreases": 0,
        "price_ticks_min": 2**63 - 1,
        "price_ticks_max": -(2**63),
        "qty_lots_max": 0,
        "max_tick_rounding_error": 0.0,
        "max_lot_rounding_error": 0.0,
    }
    t0 = time.time()
    print(f"{src} -> {out}")
    count = write_day_file(
        out,
        convert_chunks(src, args.tick, args.lot, args.chunk_rows, stats),
        symbol=args.symbol,
        tick_size_e9=round(args.tick * 1e9),
        lot_size_e9=round(args.lot * 1e9),
    )
    assert count == stats["rows"]
    stats["bytes"] = out.stat().st_size
    print(f"done in {time.time() - t0:.0f} s")  # printed only, so reruns give the same JSON
    report = ROOT / "results" / f"convert_{args.date}.json"
    report.parent.mkdir(exist_ok=True)
    report.write_text(json.dumps(stats, indent=2) + "\n")
    print(json.dumps(stats, indent=2))


if __name__ == "__main__":
    main()
