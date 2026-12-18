"""Small independent v1 writer. No private package or network needed."""
import argparse
import hashlib
import json
from pathlib import Path
from struct import pack
import sys


def text(s):
    return pack("<H", len(s)) + s.encode()


def message(kind, body):
    sys.stdout.buffer.write(pack("<IB", len(body) + 1, kind) + body)


def unit(tag, body):
    message(2, pack("<BB", 0, tag) + body)


def frame(entry, index, seconds):
    ms = 1797120000000 + seconds * 1000
    pos = pack("<QQQ", entry, index, index * 123)
    head = pack("<BQQqQB", not index, 1, index, ms, (ms + 100) * 1000000, 1)
    rows = b"".join(pack("<BQqqq20sq", 31, oid, ms, price, size, bytes(20), 0)
                    for oid, price, size in [(1, 990, 100000), (2, 1010, -200000)])
    unit(3, pos + text("order_book") + head + text("first" if not index else "contiguous")
         + pack("<BI", 1, 2) + rows)


parser = argparse.ArgumentParser()
parser.add_argument("--list", type=Path, required=True)
parser.add_argument("--l4-root", type=Path, required=True)
args = parser.parse_args()
data = args.list.read_bytes()
mode = json.loads(data)["mode"]
digest = hashlib.sha256(data).digest()
if mode == "identity":
    root = args.list.parent / "out"
    cp = json.loads((root / "HL-BTC" / "roller.json").read_bytes())
    assert cp["complete"] is False and cp["inputListSha256"] == digest.hex()
    assert not list(root.rglob("*.hmc2"))
message(1, pack("<H", 1) + text('{"reader":"fixture"}') + (bytes(32) if mode == "digest" else digest))
for i, times in [(0, (3310, 3380)), (2, (3505, 3662))]:
    if i:
        unit(5, pack("<Q", 1))
    unit(1, pack("<Q", i))
    for j, t in enumerate(times):
        frame(i, j, t)
    unit(2, pack("<QQB", i, len(times), 0))
if mode != "truncated":
    message(3, pack("<BQ", 1, 2))
if mode == "trailing":
    sys.stdout.buffer.write(b"!")
if mode == "failure":
    sys.exit(13)
