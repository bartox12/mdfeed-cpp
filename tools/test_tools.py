"""Tests for the Python side: the binary layout and the Parquet -> binary conversion.

    uv run pytest
"""

from __future__ import annotations

import numpy as np
import polars as pl
import pytest

from convert import convert_chunks
from mdformat import FLAG_END_OF_EVENT, FLAG_SNAPSHOT, HEADER, RECORD, read_day_file, write_day_file
from synthetic import make_stream


def new_stats() -> dict:
    keys = ["rows", "snapshot_rows", "snapshot_blocks", "events", "removals_qty_0", "timestamp_decreases",
            "qty_lots_max", "max_tick_rounding_error", "max_lot_rounding_error"]
    stats = dict.fromkeys(keys, 0)
    stats.update(price_ticks_min=2**63 - 1, price_ticks_max=-(2**63))
    return stats


def as_parquet(records: np.ndarray, path) -> None:
    """The records as a Tardis-style Parquet file (prices in USDT, sizes in BTC), like lob-microstructure-research."""
    pl.DataFrame({
        "timestamp": records["ts_us"],
        "local_timestamp": records["ts_us"] + 5_000,
        "is_snapshot": (records["flags"] & FLAG_SNAPSHOT) != 0,
        "side": np.where(records["side"] == 0, "bid", "ask"),
        "price": np.round(records["price"] * 0.1, 1),
        "amount": np.round(records["qty"] * 0.001, 3),
    }).write_parquet(path)


def test_layout_matches_the_cpp_structs():
    # static_asserts in include/mdfeed/message.hpp: sizeof(BookUpdate) == 32, offsetof(price) == 16, ...
    assert RECORD.itemsize == 32 and HEADER.itemsize == 64
    assert RECORD.fields["price"][1] == 16 and RECORD.fields["qty"][1] == 24 and RECORD.fields["side"][1] == 28


def test_day_file_round_trip(tmp_path):
    records = make_stream(5_000, levels=50, seed=3)
    path = tmp_path / "day.bin"
    write_day_file(path, [records[:1234], records[1234:]], symbol="TEST")
    header, back = read_day_file(path)
    assert header["count"] == 5_000 and header["symbol"] == b"TEST"
    assert (np.asarray(back) == records).all()


@pytest.mark.parametrize("chunk_rows", [1, 777, 10_000])
def test_convert_gives_back_the_original_records(tmp_path, chunk_rows):
    # Chunk boundaries must not change anything, in particular the END_OF_EVENT flag of a chunk's last row.
    records = make_stream(3_000, levels=40, seed=1)
    as_parquet(records, tmp_path / "day.parquet")
    stats = new_stats()
    out = np.concatenate(list(convert_chunks(tmp_path / "day.parquet", 0.1, 0.001, chunk_rows, stats)))
    assert (out == records).all()
    assert stats["rows"] == 3_000
    assert stats["events"] == int(((records["flags"] & FLAG_END_OF_EVENT) != 0).sum())
    assert stats["snapshot_rows"] == 80 and stats["snapshot_blocks"] == 1


def test_convert_rejects_a_price_off_the_tick_grid(tmp_path):
    records = make_stream(100, levels=10, seed=2)
    as_parquet(records, tmp_path / "day.parquet")
    df = pl.read_parquet(tmp_path / "day.parquet").with_columns(pl.col("price") + 0.05)
    df.write_parquet(tmp_path / "bad.parquet")
    with pytest.raises(ValueError, match="not whole ticks"):
        list(convert_chunks(tmp_path / "bad.parquet", 0.1, 0.001, 50, new_stats()))
