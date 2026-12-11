"""The mdfeed binary day file, seen from Python (must match include/mdfeed/message.hpp).

File = FileHeader (64 bytes) + `count` BookUpdate records (32 bytes each), little-endian.
"""

from __future__ import annotations

from collections.abc import Iterable
from pathlib import Path

import numpy as np

FILE_MAGIC = b"MDFBOOK1"
FLAG_SNAPSHOT = 1  # row of an exchange snapshot
FLAG_END_OF_EVENT = 2  # last update with this exchange timestamp

# struct BookUpdate: seq, ts_us, price, qty, side, flags, reserved (offsets as in the C++ code)
RECORD = np.dtype(
    {
        "names": ["seq", "ts_us", "price", "qty", "side", "flags", "reserved"],
        "formats": ["<u8", "<i8", "<i8", "<u4", "u1", "u1", "<u2"],
        "offsets": [0, 8, 16, 24, 28, 29, 30],
        "itemsize": 32,
    }
)

# struct FileHeader
HEADER = np.dtype(
    {
        "names": ["magic", "version", "record_size", "count", "tick_size_e9", "lot_size_e9", "symbol"],
        "formats": ["S8", "<u4", "<u4", "<u8", "<i8", "<i8", "S24"],
        "offsets": [0, 8, 12, 16, 24, 32, 40],
        "itemsize": 64,
    }
)
assert RECORD.itemsize == 32 and HEADER.itemsize == 64


def write_day_file(
    path: Path,
    chunks: Iterable[np.ndarray],
    symbol: str,
    tick_size_e9: int = 100_000_000,
    lot_size_e9: int = 1_000_000,
) -> int:
    """Writes the header and every chunk of records; returns the number of records."""
    path.parent.mkdir(parents=True, exist_ok=True)
    header = np.zeros(1, dtype=HEADER)
    header["magic"] = FILE_MAGIC
    header["version"] = 1
    header["record_size"] = RECORD.itemsize
    header["tick_size_e9"] = tick_size_e9
    header["lot_size_e9"] = lot_size_e9
    header["symbol"] = symbol.encode()[:23]
    count = 0
    with open(path, "wb") as f:
        f.write(header.tobytes())  # count is filled in at the end
        for chunk in chunks:
            if chunk.dtype != RECORD:
                raise TypeError(f"chunk has dtype {chunk.dtype}, expected RECORD")
            f.write(chunk.tobytes())
            count += len(chunk)
        header["count"] = count
        f.seek(0)
        f.write(header.tobytes())
    return count


def read_day_file(path: Path) -> tuple[np.void, np.memmap]:
    """Returns (header, records). The records are memory-mapped, not loaded."""
    header = np.fromfile(path, dtype=HEADER, count=1)
    if len(header) != 1 or header["magic"][0] != FILE_MAGIC or header["record_size"][0] != 32:
        raise ValueError(f"{path} is not an mdfeed day file")
    records = np.memmap(path, dtype=RECORD, mode="r", offset=HEADER.itemsize)
    if len(records) != header["count"][0]:
        raise ValueError(f"{path}: header says {header['count'][0]} records, file has {len(records)}")
    return header[0], records
