# Unchanged copy of src/lob_research/ladder.py from lob-microstructure-research (commit 440f1a3),
# the Python/Numba order book that this project is compared with (bench_python.py). Only this
# comment was added. The C++ book must produce exactly the same output (validate.py).

"""Rebuild a price-level (L2) order book from Tardis `incremental_book_L2` updates.

Data structure: a *price ladder*. Prices on Binance BTCUSDT move in ticks of
0.1 USDT, so a price is an integer tick index and each side of the book is a
plain array indexed by tick:

    bid[i] = total size resting at price (offset + i) * tick on the bid side

An update is then a single array write, O(1). We also keep the index of the
best bid and best ask. They only need a scan when the best level is emptied,
and the scan stops at the next non-empty level, which is almost always one or
two ticks away.

The replay runs in Numba (compiled to machine code) because a day has ~80
million updates, and it processes the file in chunks so memory stays small.
The `state` array carries the book between chunks.

Output: one row per distinct exchange timestamp, the book *after* all updates
with that timestamp: best 3 levels per side (price and size).
"""

from __future__ import annotations

from dataclasses import dataclass

import numba
import numpy as np

TICK = 0.1
DEPTH_OUT = 3  # levels per side written for every event time
DEPTH_CHECK = 25  # levels per side recorded at validation times

# positions in the `state` array
BEST_BID, BEST_ASK, STARTED, IN_SNAPSHOT, PREV_TS, N_CROSSED, N_SKIPPED, VALIDATION_PTR = range(8)


@dataclass
class Ladder:
    offset: int  # tick number of array position 0
    bid: np.ndarray
    ask: np.ndarray
    state: np.ndarray

    @classmethod
    def empty(cls, min_tick: int, max_tick: int, margin: int = 1000) -> Ladder:
        n = max_tick - min_tick + 1 + 2 * margin
        state = np.zeros(8, dtype=np.int64)
        state[BEST_BID], state[BEST_ASK], state[PREV_TS] = -1, n, -1
        return cls(min_tick - margin, np.zeros(n), np.zeros(n), state)


@numba.njit(cache=True)
def _top(levels, best, step, k, n):
    """Indices and sizes of the first k non-empty levels walking from `best` by `step` (-1 bids, +1 asks)."""
    idx = np.full(k, -1, np.int64)
    size = np.zeros(k)
    j, found = best, 0
    while 0 <= j < n and found < k:
        if levels[j] > 0:
            idx[found] = j
            size[found] = levels[j]
            found += 1
        j += step
    return idx, size


@numba.njit(cache=True)
def _emit(bid, ask, state, ts, out_ts, out_bid_idx, out_bid_size, out_ask_idx, out_ask_size, k,
          check_ts, check_bid_idx, check_bid_size, check_ask_idx, check_ask_size):
    n = len(bid)
    out_ts[k] = ts
    bi, bs = _top(bid, state[BEST_BID], -1, out_bid_idx.shape[1], n)
    ai, as_ = _top(ask, state[BEST_ASK], 1, out_ask_idx.shape[1], n)
    out_bid_idx[k], out_bid_size[k], out_ask_idx[k], out_ask_size[k] = bi, bs, ai, as_
    if state[BEST_BID] >= 0 and state[BEST_ASK] < n and state[BEST_BID] >= state[BEST_ASK]:
        state[N_CROSSED] += 1
    # validation: record deeper levels at requested timestamps
    p = state[VALIDATION_PTR]
    while p < len(check_ts) and check_ts[p] < ts:
        p += 1  # requested time had no event of its own; skip it
    if p < len(check_ts) and check_ts[p] == ts:
        check_bid_idx[p], check_bid_size[p] = _top(bid, state[BEST_BID], -1, check_bid_idx.shape[1], n)
        check_ask_idx[p], check_ask_size[p] = _top(ask, state[BEST_ASK], 1, check_ask_idx.shape[1], n)
        p += 1
    state[VALIDATION_PTR] = p


@numba.njit(cache=True)
def replay_chunk(ts, is_snapshot, is_bid, idx, amount, bid, ask, state,
                 out_ts, out_bid_idx, out_bid_size, out_ask_idx, out_ask_size,
                 check_ts, check_bid_idx, check_bid_size, check_ask_idx, check_ask_size):
    """Apply one chunk of updates in file order. Returns how many output rows were written."""
    n = len(bid)
    k = 0
    for i in range(len(ts)):
        # A new timestamp: the previous one is complete, write the book as it stands.
        if ts[i] != state[PREV_TS] and state[PREV_TS] >= 0 and state[STARTED] == 1:
            _emit(bid, ask, state, state[PREV_TS], out_ts, out_bid_idx, out_bid_size, out_ask_idx,
                  out_ask_size, k, check_ts, check_bid_idx, check_bid_size, check_ask_idx, check_ask_size)
            k += 1
        state[PREV_TS] = ts[i]

        if is_snapshot[i]:
            if state[IN_SNAPSHOT] == 0:  # first row of a new snapshot: start from an empty book
                bid[:] = 0.0
                ask[:] = 0.0
                state[BEST_BID], state[BEST_ASK] = -1, n
                state[IN_SNAPSHOT], state[STARTED] = 1, 1
        else:
            state[IN_SNAPSHOT] = 0
            if state[STARTED] == 0:  # updates before the first snapshot cannot be applied
                state[N_SKIPPED] += 1
                continue

        p, a = idx[i], amount[i]
        if is_bid[i]:
            bid[p] = a
            if a > 0.0:
                if p > state[BEST_BID]:
                    state[BEST_BID] = p
            elif p == state[BEST_BID]:
                j = p - 1
                while j >= 0 and bid[j] == 0.0:
                    j -= 1
                state[BEST_BID] = j
        else:
            ask[p] = a
            if a > 0.0:
                if p < state[BEST_ASK]:
                    state[BEST_ASK] = p
            elif p == state[BEST_ASK]:
                j = p + 1
                while j < n and ask[j] == 0.0:
                    j += 1
                state[BEST_ASK] = j
    return k


def flush(ladder: Ladder, check_ts, check_arrays):
    """Write the book for the very last timestamp (no later row will trigger it)."""
    out = [np.zeros(1, np.int64), np.zeros((1, DEPTH_OUT), np.int64), np.zeros((1, DEPTH_OUT)),
           np.zeros((1, DEPTH_OUT), np.int64), np.zeros((1, DEPTH_OUT))]
    _emit(ladder.bid, ladder.ask, ladder.state, ladder.state[PREV_TS], *out, 0, check_ts, *check_arrays)
    return out


def _prices(idx: np.ndarray, offset: int) -> np.ndarray:
    """Tick indices -> prices; -1 (no level) -> NaN."""
    return np.where(idx >= 0, np.round((idx + offset) * TICK, 1), np.nan)


def rebuild(updates_path, out_path, check_timestamps: np.ndarray | None = None, chunk_rows: int = 10_000_000) -> dict:
    """Replay a whole day of updates and write the top of the book per event time to `out_path`.

    `check_timestamps` (sorted exchange timestamps, microseconds): at these times the top
    25 levels per side are also recorded and returned, to compare with Tardis snapshots.
    """
    import duckdb
    import polars as pl

    lo, hi = duckdb.execute(f"SELECT min(price), max(price) FROM read_parquet('{updates_path}')").fetchone()
    ladder = Ladder.empty(int(round(lo / TICK)), int(round(hi / TICK)))
    check_ts = np.asarray(check_timestamps if check_timestamps is not None else [], dtype=np.int64)
    m = len(check_ts)
    checks = [np.full((m, DEPTH_CHECK), -1, np.int64), np.zeros((m, DEPTH_CHECK)),
              np.full((m, DEPTH_CHECK), -1, np.int64), np.zeros((m, DEPTH_CHECK))]

    def frame(ts, bid_idx, bid_size, ask_idx, ask_size) -> pl.DataFrame:
        cols = {"timestamp": ts}
        for lvl in range(DEPTH_OUT):
            cols[f"bid_price_{lvl}"] = _prices(bid_idx[:, lvl], ladder.offset)
            cols[f"bid_size_{lvl}"] = bid_size[:, lvl]
            cols[f"ask_price_{lvl}"] = _prices(ask_idx[:, lvl], ladder.offset)
            cols[f"ask_size_{lvl}"] = ask_size[:, lvl]
        return pl.DataFrame(cols).with_columns(ts=pl.from_epoch("timestamp", time_unit="us"))

    parts, start, n_updates = [], 0, 0
    scan = pl.scan_parquet(updates_path)
    while True:
        chunk = scan.slice(start, chunk_rows).select(
            "timestamp", "is_snapshot", is_bid=pl.col("side") == "bid",
            idx=(pl.col("price") / TICK).round().cast(pl.Int64) - ladder.offset, amount="amount",
        ).collect()
        if chunk.height == 0:
            break
        n = chunk.height
        out = [np.zeros(n, np.int64), np.zeros((n, DEPTH_OUT), np.int64), np.zeros((n, DEPTH_OUT)),
               np.zeros((n, DEPTH_OUT), np.int64), np.zeros((n, DEPTH_OUT))]
        k = replay_chunk(
            chunk["timestamp"].to_numpy(), chunk["is_snapshot"].to_numpy(), chunk["is_bid"].to_numpy(),
            chunk["idx"].to_numpy(), chunk["amount"].to_numpy(), ladder.bid, ladder.ask, ladder.state,
            *out, check_ts, *checks,
        )
        parts.append(frame(*(a[:k] for a in out)))
        start += n
        n_updates += n
    parts.append(frame(*flush(ladder, check_ts, checks)))
    book = pl.concat(parts)
    book.write_parquet(out_path)

    check_frame = None
    if m:
        cols = {"timestamp": check_ts}
        for lvl in range(DEPTH_CHECK):
            cols[f"bid_price_{lvl}"] = _prices(checks[0][:, lvl], ladder.offset)
            cols[f"bid_amount_{lvl}"] = checks[1][:, lvl]
            cols[f"ask_price_{lvl}"] = _prices(checks[2][:, lvl], ladder.offset)
            cols[f"ask_amount_{lvl}"] = checks[3][:, lvl]
        check_frame = pl.DataFrame(cols)
    return {
        "updates": n_updates,
        "event_times": book.height,
        "crossed_event_times": int(ladder.state[N_CROSSED]),
        "updates_skipped_before_first_snapshot": int(ladder.state[N_SKIPPED]),
        "check": check_frame,
    }
