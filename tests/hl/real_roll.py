"""Optional real archive checks, through the build queue with hl on PYTHONPATH.
Run with the reader's Python -B, passing the build directory, pinned 2026-12-12
order_book inputlist.json (producer 32024) and a fresh scratch directory.
Only the scratch copies are segmented, relabelled and given a synthetic cutover.
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

import zstandard
from hl import pipe
from hl.reader import archive, evidence, identity, inputlist, output
from hl.tests.test_pipe import Decode

DAY, LATER, EP = "2026-12-12", "2026-12-14", "order_book"
DAY_HASH = "7501e8a049174c475616f757199ec9ada0b71de23e2b0df9cddd4d44d404acac"
START = 1797040800000  # 02:00 UTC
MINUTE = 60000


def frames(source):
    for kind, _, _, recv, payload in archive.iter_frames(source):
        assert kind == archive.FRAME
        yield recv, archive.HEADER.pack(recv, len(payload)) + payload


def segments(source):
    # Keep an uninterrupted prefix of the first snapshot's book. Skip
    # forward to the next snapshot to put the hole behind the cutoff.
    first, second = [], []
    for recv, raw in frames(source):
        if recv == 1_797_042_357_032_804_000:  # recovery snapshot
            return b"".join(first), b"".join(second), raw
        if 1_797_042_041_298_035_000 <= recv < 1_797_042_140_000_000_000:
            (first if recv < 1_797_042_070_000_000_000 else second).append(raw)
    raise AssertionError("missing pinned snapshots")


def write(root, day, hour, segment, data, pid=1):
    path = root / "BTC" / EP / day / f"{hour:02}.{pid}.{segment:04}.sealed.bin.zst"
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("xb") as f:
        f.write(zstandard.ZstdCompressor().compress(data))
    os.utime(path, (START // 1000,) * 2)


def boundaries(lst, root):
    # Inspect the independent decoder's view of actual wire gaps, including
    # the start of the second non-consecutive day (no placeholder between).
    marks = []
    for tag, data in pipe.units(inputlist.read_list(lst, EP, root)):
        if tag in (1, 5, 7):
            *gaps, (kind, index) = Decode(data).unit()
            if kind != "missing" or "segment" in lst["endpoints"][EP]["entries"][index]:
                marks.append((kind, [g[2] for g in gaps]))
    return marks


def check_boundaries(lst, root, case):
    start = ("start", [])
    gap = ("start", ["adjacency"])
    expected = [start]
    if case == "missing":
        expected.append(("missing", ["missing"]))
    if case == "clockless":
        expected.append(start)
    expected += [gap if case == "clockless" else start, start]
    if case == "cutover":
        expected.append(("cutover", ["cutover"]))
    expected += [start, start, gap]
    got = boundaries(lst, root)
    assert got == expected, (case, got, expected)


def check_coverage(build, out, case):
    report = subprocess.check_output([build / "tests/hl/hl_roll_coverage", out,
                                      str(START), str(START + 3600000)], text=True)
    coverage = {"near": [], "deep": []}
    for line in report.splitlines():
        layer, bucket, observed, flags = line.split()
        coverage[layer].append(((int(bucket) - START) // MINUTE, int(observed), int(flags)))
    # For both layers, minute offset -> observed ms and all persisted flags.
    # The split and the skip leave the last usable venues at :09.519 and :19.620.
    expected = [(20, 19742, 3)]
    if case in ("same", "cutover"):
        expected += [(21, MINUTE, 0), (22, 19620, 1)]
    else:
        expected += [(21, 9519, 1)]
    assert coverage == {"near": expected, "deep": expected}, (case, coverage)
    print(case, coverage, flush=True)


def manifest(root):
    return {p.relative_to(root): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in root.rglob("*") if p.is_file()}


def run(build, tmp, source):
    assert inputlist.digest(source) == DAY_HASH
    pins = inputlist.input_files(source, EP)
    first, second, recovery = segments(pins[2])
    following = next(frames(pins[3]))[1]
    recv, last = next(frames(pins[23]))
    assert (recv - evidence.day_ns(DAY)) // evidence.H == 23
    midnight = next(frames(pins[0]))[1]
    decoder = tmp / "decoder.json"
    decoder.write_text(json.dumps(identity.decoder_identity()))
    for case in ("same", "missing", "clockless", "cutover"):
        root = tmp / case / "input"
        plan = [(DAY, 0, "1")]
        write(root, DAY, 2, 0, first)
        if case == "clockless":
            write(root, DAY, 2, 1, b"")  # clean segment with no usable clock
        index = 2 if case in ("missing", "clockless") else 1
        write(root, DAY, 2, index, second)
        write(root, DAY, 2, index + 1, recovery)
        pid = 2 if case == "cutover" else 1
        if pid == 2:
            plan.append((DAY, 3, "2"))
        write(root, DAY, 3, 0, following, pid)
        # The first hour-23 receipt is clock-valid. Only the skipped day
        # can trigger the adjacency gap before the hour-00 file.
        write(root, DAY, 23, 0, last, pid)
        write(root, LATER, 0, 0, midnight, pid)
        lst = inputlist.build([DAY, LATER], EP, plan, l4_root=root)
        check_boundaries(lst, root, case)
        path = root.parent / "inputlist.json"
        path.write_bytes(inputlist.canonical(lst))
        cmd = [build / "apps/hl-roll/hl-roll", sys.executable, path, decoder, root]
        out = root.parent / "out"
        subprocess.run([*cmd, out], check=True)
        cp = json.loads((out / "HL-BTC/roller.json").read_bytes())
        assert cp["complete"] and cp["inputListSha256"] == inputlist.digest(lst)
        assert cp["committedThroughMs"] == START + 25 * MINUTE
        check_coverage(build, out, case)
        if case == "same":
            repeat = root.parent / "repeat"
            subprocess.run([*cmd, repeat], check=True)
            assert manifest(out) == manifest(repeat)


if __name__ == "__main__":
    build, path, tmp = map(Path, sys.argv[1:])
    output.refuse_under_protected(tmp, evidence.protected_roots(), "scratch")
    tmp.mkdir()
    run(build, tmp, inputlist.load(path))
