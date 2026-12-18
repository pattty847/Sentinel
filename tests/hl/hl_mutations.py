"""Run inside one build-queue job with the HL sources clean. Require assertion failures."""
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
BUILD = ROOT / "build/mac-clang"
LIB = ROOT / "libs/core/hl"
RED = LIB / "L4Reducer.cpp"
PIPE = LIB / "Pipe.cpp"
HEADER = LIB / "Pipe.hpp"
CASES = [
    (RED, "if (f.snapshot) return false;", "", "Reducer.whole_frame"),
    (RED, "r.mask != Upsert", "false", "Reducer.whole_frame"),
    (RED, "!seen.insert(r.id).second", "false", "Reducer.whole_frame"),
    (RED, "!r.size ||", "false ||", "Reducer.whole_frame"),
    (RED, "p > 0 &&", "", "Reducer.whole_frame"),
    (RED, "&& std::llround(price(p) * 10.0) == p", "", "Reducer.price_round_trip_boundary"),
    (RED, "k.first > 0,", "k.first < 0,", "Reducer.price_round_trip_boundary"),
    (RED, "100'000.0", "10'000.0", "Reducer.price_round_trip_boundary"),
    (RED, "q > INT64_MAX - std::abs(r.size)) return false;", "q > INT64_MAX - std::abs(r.size)) continue;", "Reducer.checked_sums"),
    (RED, "orders_.clear();\n        levels_.clear();", "", "Reducer.touched_levels"),
    (RED, "else ++c.unknown;", "else ++c.known;", "Reducer.touched_levels"),
    (RED, "++c.low;", "++c.added;", "Reducer.touched_levels"),
    (RED, "total(key(old.price, old.size)) -= std::abs(old.size);", "", "Reducer.touched_levels"),
    (RED, "if (total) levels_", "if (true) levels_", "Reducer.touched_levels"),
    (RED, "if (!plan(f, out.batch))", "if (!plan(f, out.batch) || out.batch.empty())", "Reducer.touched_levels"),
    (RED, "(!f.snapshot && !usable_)", "false", "Reducer.whole_frame"),
    (RED, "!f.anchored", "false", "Reducer.usability"),
    (RED, "g.channel == \"order_book\"", "false", "Reducer.usability"),
    (RED, "u.tag >= Tag::Missing", "false", "Reducer.usability"),
    (RED, "u.status != FileStatus::Clean", "false", "Reducer.usability"),
    (PIPE, " && n <= MaxMessage", "", "Pipe.admission"),
    (PIPE, " && u.position.index == count_", "", "Pipe.admission"),
    (PIPE, "c.text() == expected_.decoder", "!c.text().empty()", "Pipe.admission"),
    (PIPE, "c.raw<32>() == expected_.digest", "(c.raw<32>(), true)", "Pipe.admission"),
    (PIPE, "entry_ == expected_.entries.size() &&", "", "Pipe.admission"),
    (PIPE, "catch (Incomplete&) {\n        state_ = State::Incomplete;",
     "catch (Incomplete&) {\n        state_ = State::Exhausted;", "Pipe.eof_without_end_refused"),
    (HEADER, " && exitStatus == 0", "", "Pipe.nonzero_exit_refused"),
    (HEADER, "state_ = State::Stopped;", "", "Pipe.stopped_is_not_complete"),
]


def run(test, green):
    subprocess.run(["cmake", "--build", "--preset", "mac-clang", "--target", "test_hl"],
                   cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
    p = subprocess.run([BUILD / "tests/hl/test_hl", "--gtest_filter=" + test], cwd=ROOT,
                       text=True, capture_output=True)
    expected = "[  PASSED  ] 1 test." if green else "[  FAILED  ] " + test
    if p.returncode != int(not green) or expected not in p.stdout:
        raise RuntimeError(p.stdout + p.stderr)


if __name__ == "__main__":
    if sys.argv[1:] == ["--check"]:
        for path, before, after, test in CASES:
            if path.read_text().count(before) != 1 or before == after:
                raise SystemExit(f"stale mutation in {path.name} for {test}: {before}")
        sys.exit(0)
    if sys.argv[1:]:
        raise SystemExit("expected --check or no arguments")
    if subprocess.check_output(["git", "status", "--porcelain", "--", "libs/core/hl"], cwd=ROOT):
        raise SystemExit("commit the library before mutating")
    for path, before, after, test in CASES:
        original = path.read_text()
        assert before in original, before
        try:
            path.write_text(original.replace(before, after, 1))
            run(test, False)
        finally:
            path.write_text(original)
        run(test, True)
        print("KILLED", test, before, flush=True)
    print(f"{len(CASES)} mutations killed and restored")
