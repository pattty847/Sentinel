"""Run alone in a build-queue job. Each listed witness must fail, then pass on restore."""
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "libs/core/hl/Delivery.hpp"
TESTS = ROOT / "tests/hl/test_delivery.cpp"
TARGET = "test_hl_delivery"
EXE = ROOT / "build/mac-clang/tests/hl" / TARGET
CASES = [
    ("skip empty batches", "else\n            recorder_.onUpdatesAt",
     "else if (!result.batch.empty())\n            recorder_.onUpdatesAt", "NoOpAnchorChangingDelays"),
    ("invalidate at venue time", "anchor_->local", "anchor_->venue", "NoOpAnchorChangingDelays"),
    ("start at receipt", "onSnapshotAt(Product, f.frameMs,", "onSnapshotAt(Product, local,", "PartialMinute"),
    ("keep delivering through table loss", "if (result.dropped) suspend();", "", "MissingMinute TableLoss"),
    ("shorten lateness by 1 ms", "latenessMs = 2'000", "latenessMs = 1'999", "RecoveryBeforeLateness"),
    ("tick on ignored frames", "const bool timeOk", "if (result.change == Result::Change::Ignored) "
     "recorder_.onTick(local);\n        const bool timeOk",
     "OutageWithoutRecovery IgnoredDeltaThenDelayedRecovery ZeroTicks"),
    ("resume with batch only", "toLevels(reducer_.levels())", "toLevels(result.batch)", "InvalidClockThenWholeBook"),
    ("ignore gaps while suspended", "const auto result", "if (!delivering_ && !unit.gaps.empty()) return;\n"
     "        const auto result", "InvalidClockThenSequenceBreak"),
    ("trust stale snapshots", "!delivering_ && f.frameMs", "!delivering_ && !f.snapshot && f.frameMs",
     "StaleRecovery StaleFirst"),
    ("reject exact forward limit", "f.frameMs <= local", "f.frameMs < local", "ForwardBoundary"),
    ("allow 1 ms too far forward", "local + 5'000", "local + 5'001", "ForwardBoundary"),
    ("reject exact start limit", "f.frameMs < earliestStart", "f.frameMs <= earliestStart", "StartBoundary"),
    ("allow 1 ms too late", "local - 10'000", "local - 10'001", "StartBoundary"),
    ("truncate receipt before lag check", " + (f.recvNs % 1'000'000 != 0)", "", "SubmillisecondReceipt"),
    ("cap continuous lag", "!delivering_ && f.frameMs", "f.frameMs", "ContiguousDelayedBurst"),
    ("allow regression", "(!anchor_ || f.frameMs >= anchor_->venue)", "true", "MidnightRegression"),
    ("trust invalid clock", "f.clockValid && ", "", "InvalidFirstClock InvalidClockThenWholeBook"),
    ("invalidate again in suspension", "if (!delivering_) return;", "if (!anchor_) return;", "RepeatedInvalidClocks"),
    ("remove forward bound", "f.frameMs <= local + 5'000 &&", "", "DayAhead"),
    ("require strictly increasing venue time", "f.frameMs >= anchor_", "f.frameMs > anchor_", "EqualVenueTimes"),
    ("obey precautionary wait", "if (!delivering_ || f.snapshot)",
     "if (!f.snapshot && !recorder_.snapshotWait(Product).reason.empty()) return;\n"
     "        if (!delivering_ || f.snapshot)", "PrecautionaryWaitThenRefill SnapshotWithoutMidpoint"),
    ("tick after delivery", "delivering_ = true;", "delivering_ = true; recorder_.onTick(local);", "ZeroTicks"),
    ("enable deep hours", "4., false", "4., true", "MinuteFilesOnly"),
]


def verify(names, green):
    subprocess.run(["cmake", "--build", "--preset", "mac-clang", "--target", TARGET, "-j", "4"],
                   cwd=ROOT, check=True)
    for name in names.split():
        test = "DeliveryTest." + name
        result = subprocess.run([EXE, "--gtest_filter=" + test], cwd=ROOT, text=True, capture_output=True)
        marker = ("[       OK ] " if green else "[  FAILED  ] ") + test
        if (result.returncode != int(not green) or marker not in result.stdout or
                (not green and "test_delivery.cpp:" not in result.stdout)):
            raise RuntimeError(result.stdout + result.stderr)


def main():
    original = SOURCE.read_text()
    witnesses = set()
    for label, before, after, names in CASES:
        if original.count(before) != 1 or before == after:
            raise SystemExit(f"stale mutation: {label}")
        witnesses.update(names.split())
    tests = set(re.findall(r"TEST\(DeliveryTest, (\w+)\)", TESTS.read_text()))
    if witnesses != tests:
        raise SystemExit(f"unmatched witnesses: {witnesses ^ tests}")
    if sys.argv[1:] == ["--check"]:
        return
    if sys.argv[1:]:
        raise SystemExit("expected --check or no arguments")
    if subprocess.check_output(["git", "status", "--porcelain", "--", SOURCE, TESTS], cwd=ROOT):
        raise SystemExit("commit delivery and its tests before mutating")
    for label, before, after, names in CASES:
        try:
            SOURCE.write_text(original.replace(before, after, 1))
            verify(names, False)
        finally:
            SOURCE.write_text(original)
            verify(names, True)
        print("KILLED", label, "by", names, flush=True)
    print(f"{len(CASES)} mutations killed and restored by {len(witnesses)} named tests")


if __name__ == "__main__":
    main()
