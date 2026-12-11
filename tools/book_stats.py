"""Facts about the day that decide the order book's data structure (docs/DESIGN.md).

    uv run python book_stats.py --input ../data/BTCUSDT_2026-11-01.bin

Replays the day once (Numba, a plain array per side over the whole price range) and measures:
  * how far from the current best price of its side each update lands (in ticks),
  * how many updates fall outside the C++ book's array window (2^21 ticks around the first price),
  * how many price levels a side holds, and how far the next level is when the best one empties
    (the distance the C++ bitmap search has to cover).
Writes results/book_stats_<file name>.json.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path

import numba
import numpy as np

from mdformat import FLAG_SNAPSHOT, read_day_file

ROOT = Path(__file__).resolve().parents[1]
WINDOW_TICKS = 1 << 21  # OrderBook::Config::window_ticks in the C++ code
# distance buckets in ticks: [0], [1, 10), [10, 100), ... [10^6, inf)
EDGES = np.array([0, 1, 10, 100, 1_000, 10_000, 100_000, 1_000_000], dtype=np.int64)


@numba.njit(cache=True)
def replay(price, qty, side, flags, lo, levels, best, count, state, dist_hist, gap_hist, window_lo, window_hi, out):
    # state: [started, in_snapshot]; out: [outside_window, max_levels_bid, max_levels_ask, removals_of_best,
    #                                     max_gap_ticks, updates_applied]
    n = levels.shape[1]
    for i in range(len(price)):
        s = side[i]
        if flags[i] & 1:
            if state[1] == 0:  # first row of an exchange snapshot: empty book
                levels[:, :] = 0
                best[0], best[1] = -1, n
                count[0], count[1] = 0, 0
                state[0], state[1] = 1, 1
        else:
            state[1] = 0
            if state[0] == 0:
                continue
        p = price[i] - lo
        q = qty[i]
        out[5] += 1
        if p < window_lo[s] or p >= window_hi[s]:
            out[0] += 1
        b = best[s]
        if (s == 0 and b >= 0) or (s == 1 and b < n):
            d = abs(p - b)
            k = 0
            while k + 1 < len(dist_hist) and d >= EDGES[k + 1]:
                k += 1
            dist_hist[k] += 1
        old = levels[s, p]
        levels[s, p] = q
        if old == 0 and q != 0:
            count[s] += 1
            if count[s] > out[1 + s]:
                out[1 + s] = count[s]
        elif old != 0 and q == 0:
            count[s] -= 1
        if q != 0:
            if (s == 0 and p > best[0]) or (s == 1 and p < best[1]):
                best[s] = p
        elif p == best[s]:  # the best level emptied: walk to the next one
            out[3] += 1
            step = -1 if s == 0 else 1
            j = p + step
            while 0 <= j < n and levels[s, j] == 0:
                j += step
            best[s] = j
            if 0 <= j < n:
                gap = abs(j - p)
                if gap > out[4]:
                    out[4] = gap
                k = 0
                while k + 1 < len(gap_hist) and gap >= EDGES[k + 1]:
                    k += 1
                gap_hist[k] += 1


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--input", type=Path, required=True)
    parser.add_argument("--chunk-rows", type=int, default=1 << 22)
    args = parser.parse_args()

    header, rec = read_day_file(args.input)
    lo, hi = None, None
    first = [None, None]  # first price per side: where the C++ book centres its window
    for start in range(0, len(rec), args.chunk_rows):
        c = rec[start : start + args.chunk_rows]
        lo = int(c["price"].min()) if lo is None else min(lo, int(c["price"].min()))
        hi = int(c["price"].max()) if hi is None else max(hi, int(c["price"].max()))
        for s in (0, 1):
            if first[s] is None:
                idx = np.flatnonzero((c["side"] == s) & ((c["flags"] & FLAG_SNAPSHOT) != 0) & (c["qty"] > 0))
                if len(idx):
                    first[s] = int(c["price"][idx[0]])
    n = hi - lo + 1
    levels = np.zeros((2, n), np.uint32)
    best = np.array([-1, n], np.int64)
    count = np.zeros(2, np.int64)
    state = np.zeros(2, np.int64)
    dist_hist = np.zeros(len(EDGES), np.int64)
    gap_hist = np.zeros(len(EDGES), np.int64)
    window_lo = np.array([f - WINDOW_TICKS // 2 - lo for f in first], np.int64)
    window_hi = window_lo + WINDOW_TICKS
    out = np.zeros(6, np.int64)
    for start in range(0, len(rec), args.chunk_rows):
        c = rec[start : start + args.chunk_rows]
        replay(np.ascontiguousarray(c["price"]), np.ascontiguousarray(c["qty"]), np.ascontiguousarray(c["side"]),
               np.ascontiguousarray(c["flags"]), lo, levels, best, count, state, dist_hist, gap_hist,
               window_lo, window_hi, out)

    tick = header["tick_size_e9"] / 1e9
    labels = ["0"] + [f"{EDGES[k]}-{EDGES[k + 1] - 1}" for k in range(1, len(EDGES) - 1)] + [f">={EDGES[-1]}"]
    applied = int(out[5])
    result = {
        "updates": len(rec),
        "updates_applied": applied,
        "price_min_usdt": round(lo * tick, 1),
        "price_max_usdt": round(hi * tick, 1),
        "window_ticks": WINDOW_TICKS,
        "window_first_price_bid_usdt": round(first[0] * tick, 1),
        "window_first_price_ask_usdt": round(first[1] * tick, 1),
        "updates_outside_window": int(out[0]),
        "updates_outside_window_pct": 100 * int(out[0]) / applied,
        "levels_at_end_bid": int(count[0]),
        "levels_at_end_ask": int(count[1]),
        "levels_max_bid": int(out[1]),
        "levels_max_ask": int(out[2]),
        "distance_to_own_best_ticks_pct": {
            lab: 100 * int(v) / applied for lab, v in zip(labels, dist_hist, strict=True)
        },
        "best_level_emptied": int(out[3]),
        "gap_to_next_level_ticks_pct": {
            lab: 100 * int(v) / max(1, int(gap_hist.sum())) for lab, v in zip(labels, gap_hist, strict=True)
        },
        "gap_to_next_level_max_ticks": int(out[4]),
    }
    path = ROOT / "results" / f"book_stats_{args.input.stem}.json"
    path.parent.mkdir(exist_ok=True)
    path.write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
