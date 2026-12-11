"""Writes a small random day file in the mdfeed binary format (for smoke tests and CI).

The real data comes from convert.py. This file only has to look like a feed: an exchange
snapshot first, then updates around a slowly moving mid price, grouped into exchange events.

    uv run python synthetic.py --out ../data/synthetic.bin --updates 2000000
"""

from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np

from mdformat import FLAG_END_OF_EVENT, FLAG_SNAPSHOT, RECORD, write_day_file


def make_stream(updates: int, levels: int, seed: int) -> np.ndarray:
    rng = np.random.default_rng(seed)
    out = np.zeros(updates, dtype=RECORD)

    # 1. Exchange snapshot: `levels` bids below the mid and `levels` asks above it.
    mid0 = 780_000  # ticks (78,000.0 USDT with a 0.1 tick)
    k = np.arange(levels)
    n_snap = 2 * levels
    out["side"][:n_snap] = np.tile([0, 1], levels)
    out["price"][:n_snap] = np.where(out["side"][:n_snap] == 0, mid0 - 1 - np.repeat(k, 2),
                                     mid0 + 1 + np.repeat(k, 2))
    out["qty"][:n_snap] = rng.integers(1, 5_000, n_snap)
    out["flags"][:n_snap] = FLAG_SNAPSHOT

    # 2. Updates: each one sets a level 1-60 ticks away from the mid on its own side, so the book
    #    never crosses; 30% of them remove a level (qty 0). One update in 10,000 is an ask far
    #    above the price (outside the book's array window), as in the real data.
    n = updates - n_snap
    side = rng.integers(0, 2, n)
    distance = rng.integers(1, 61, n)
    far = (side == 1) & (rng.random(n) < 1e-4)
    distance[far] = rng.integers(2_000_000, 3_000_000, far.sum())
    out["side"][n_snap:] = side
    out["price"][n_snap:] = np.where(side == 0, mid0 - distance, mid0 + distance)
    out["qty"][n_snap:] = np.where(rng.random(n) < 0.3, 0, rng.integers(1, 5_000, n))

    # 3. Sequence numbers, timestamps (about 5 updates per exchange event) and event flags.
    out["seq"] = np.arange(1, updates + 1)
    new_event = np.r_[True, rng.random(updates - 1) < 0.2]
    new_event[n_snap] = True  # the snapshot is one event
    new_event[1:n_snap] = False
    out["ts_us"] = 1_793_491_200_000_000 + np.cumsum(new_event) * 1_000
    end = np.r_[out["ts_us"][1:] != out["ts_us"][:-1], True]
    out["flags"] |= np.where(end, FLAG_END_OF_EVENT, 0).astype(np.uint8)
    return out


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--updates", type=int, default=1_000_000)
    parser.add_argument("--levels", type=int, default=500, help="snapshot levels per side")
    parser.add_argument("--seed", type=int, default=1)
    args = parser.parse_args()
    records = make_stream(args.updates, args.levels, args.seed)
    write_day_file(args.out, [records], symbol="SYNTHETIC")
    print(f"wrote {len(records):,} updates to {args.out}")


if __name__ == "__main__":
    main()
