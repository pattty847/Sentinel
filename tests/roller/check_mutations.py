#!/usr/bin/env python3
"""Run as python3 tests/roller/check_mutations.py while no other build uses build/mac-clang.
Every restoration writes fresh source, touches it and rebuilds (FM-132).
No logs/files beyond build products are written; output is a concise audit.
"""
import os
import sys
from pathlib import Path
import subprocess

os.environ['CCACHE_DISABLE'] = '1'
root = Path(__file__).resolve().parents[2]
os.chdir(root)
# Binaries run outside ctest get the paths ctest's ENVIRONMENT gives them (tests/support/TestPaths.hpp).
os.environ.setdefault('SENTINEL_SOURCE_DIR', str(root))
os.environ.setdefault('ROLLER_TEST_ROOT', str(root / 'build/mac-clang/tests/roller'))

def command(args, expected=0):
    p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if p.returncode != expected:
        print(p.stdout[-12000:], flush=True)
        raise RuntimeError(f'{args}: expected {expected}, got {p.returncode}')
    return p.stdout

# Binary target -> its directory under build/mac-clang/tests.
binaries = {'test_roller': 'roller', 'test_sequence_continuity': 'roller',
            'test_market_data_engine_sequence': 'marketdata', 'test_raw_capture': 'capture'}

def build(target='test_roller'):
    command(['cmake', '--build', '--preset', 'mac-clang', '-j', '4', '--target', target])

def test(name, expect_failure=False, target='test_roller'):
    output = command([f'build/mac-clang/tests/{binaries[target]}/{target}', '--gtest_filter=' + name], 1 if expect_failure else 0)
    if expect_failure and '[  FAILED  ]' not in output:
        raise RuntimeError('mutation failed outside the assertion harness')

review_mutations = [
 ('envelope boundary', 'libs/core/roller/Roller.cpp',
  'if (recorder && savedThrough >= end) break;',
  "if (recorder && input.record.time.systemNs / 1'000'000 >= end + latenessMs) break;",
  'Roller.CapturedHourBoundaryWaitsForCommittedWatermark'),
 ('range boundary', 'libs/core/roller/Roller.cpp',
  'feed.apply(input); applied = input.pos;',
  "if (input.record.time.systemNs / 1'000'000 >= end + 60'000) break; feed.apply(input); applied = input.pos;",
  'Roller.SilenceAcrossMidnightCommitsThePartialMinute'),
 ('unowned HMC2 root', 'libs/core/roller/Roller.cpp',
  'if (fs::exists(dir) && !fs::is_regular_file(dir/"roller.json"))', 'if (false)',
  'Roller.RefusesUnownedHmc2AndConfiguredRecorderRoots'),
 ('configured live root', 'libs/core/roller/RollCli.cpp',
  'if (dest.starts_with(live) || live.starts_with(dest))', 'if (false)',
  'Roller.RefusesUnownedHmc2AndConfiguredRecorderRoots'),
 ('sequence recovery', 'libs/core/marketdata/SequenceContinuity.cpp',
  'state_.predecessor = anchor;', ';',
  'Roller.SequenceErrorAllowsFollowingSnapshotWithoutTransportUp'),
 ('stop broadcast', 'libs/core/servermodel/BookRecorder.cpp',
  'space.notify_all();', 'space.notify_one();',
  'Roller.StopWakesBlockedProducerBeforeWorkerDrains'),
 ('large delta resume', 'libs/core/roller/Grid.cpp',
  'c.deterministicResume = true;', 'c.deterministicResume = false;',
  'Roller.RealJournalCrashResumeRestoresLargeDeltaBase'),
 ('delta histogram', 'libs/core/roller/Diff.cpp',
  'std::to_string(it->second.first-value.first)', 'std::to_string(value.first-it->second.first)',
  'Roller.DiffQualifiesMasksLateAndDetectsContent'),
 ('total TWAP delta', 'libs/core/roller/Diff.cpp',
  'const auto delta=totalB-totalA;', 'const auto delta=totalA-totalB;',
  'Roller.DiffQualifiesMasksLateAndDetectsContent'),
]
mutations = [
 ('superseding run', 'libs/core/roller/JournalReader.cpp',
  'files[i].superseded = i + 1 < files.size();', 'files[i].superseded = false;', 'Roller.PendingFramingDeferredUntilSealedOrSuperseded'),
 ('daily dry-run grid', 'libs/core/roller/Roller.cpp',
  'if (!gridReady)', 'if (!recorder)', 'Roller.DryRunAndEofDoNotInventTime'),
 ('derived grid', 'libs/core/roller/Grid.cpp',
  'tick = std::ceil(std::max(tick, quote) / quote - 1e-9) * quote;', 'tick = quote;', 'Roller.GridsAndClamping'),
 ('record position', 'libs/core/capture/RawCapture.cpp',
  'result.recordIndex = i;', 'result.recordIndex = 0;', 'Roller.ReaderVersionsPositionsAndOpenPolling'),
 ('pending tail', 'libs/core/capture/RawCapture.cpp',
  '!pendingTailAllowed && hasFollowingFraming', 'hasFollowingFraming', 'Roller.PendingFramingDeferredUntilSealedOrSuperseded'),
 ('record ticks', 'libs/core/roller/JournalFeed.cpp',
  'if (onTick) onTick(local);', 'if (false && onTick) onTick(local);', 'Roller.FeedFiltersProductsClocksAndLifecycle'),
 ('deterministic resume', 'libs/core/roller/Grid.cpp',
  'c.deterministicResume = true;', 'c.deterministicResume = false;', 'Roller.RunIdentityCrashResumeAndIdempotence'),
 ('checkpoint', 'libs/core/roller/Roller.cpp',
  'writeCheckpoint(cpPath,cp);', '// checkpoint disabled by mutation', 'Roller.RunIdentityCrashResumeAndIdempotence'),
 ('first checkpoint without root sync', 'libs/core/roller/Roller.cpp',
  '                prepareCheckpointDirectory();\n                needsDirectorySync = false;',
  '                fs::create_directories(cpPath.parent_path());\n                needsDirectorySync = false;',
  'Roller.FirstUnleasedCheckpointWaitsForProductDirectorySync'),
 ('first checkpoint before root sync', 'libs/core/roller/Roller.cpp',
  '                prepareCheckpointDirectory();\n                needsDirectorySync = false;',
  '                fs::create_directories(cpPath.parent_path());\n                writeCheckpoint(cpPath,cp);\n'
  '                prepareCheckpointDirectory();\n                needsDirectorySync = false;',
  'Roller.FirstUnleasedCheckpointWaitsForProductDirectorySync'),
 ('root sync before product directory', 'libs/core/roller/Roller.cpp',
  '        fs::create_directories(cpPath.parent_path());\n        int error = 0;\n'
  '        if (!persistence::syncDirectory(o.outputRoot, error))\n'
  '            throw std::runtime_error("shadow product directory sync failed");\n',
  '        int error = 0;\n        if (!persistence::syncDirectory(o.outputRoot, error))\n'
  '            throw std::runtime_error("shadow product directory sync failed");\n'
  '        fs::create_directories(cpPath.parent_path());\n',
  'Roller.FirstUnleasedCheckpointWaitsForProductDirectorySync'),
 ('dry run', 'libs/core/roller/Roller.cpp',
  'if (o.dryRun) return;', 'if (false) return;', 'Roller.DryRunAndEofDoNotInventTime'),
 ('blocking admission', 'libs/core/servermodel/BookRecorder.cpp',
  'space.wait(lock, ready);', 'if (!ready()) return;', 'Roller.BlockingQueueAdmitsAtomicOversizedSnapshot'),
 ('commit floor', 'libs/core/servermodel/BookRecorder.cpp',
  '<= cfg.commitFloorMs', '<= 0', 'Roller.CommitFloorAndCeiling'),
 ('lateness mask', 'libs/core/roller/Diff.cpp',
  'r.flags & ~recording::kLateEvents', 'r.flags', 'Roller.DiffQualifiesMasksLateAndDetectsContent'),
 ('timestamp fallback', 'libs/core/Cpp20Utils.hpp',
  'return fallback ? *fallback : std::chrono::system_clock::now();',
  'return std::chrono::system_clock::now();', 'Roller.FeedFiltersProductsClocksAndLifecycle'),
]
# Live ingest's sequence decision (MarketDataCoreEngine on SequenceContinuity)
# and its capture counters; the sixth field is the test binary.
engine = 'libs/core/marketdata/MarketDataCoreEngine.cpp'
live_mutations = [
 ('live transport-up start', engine,
  'if (up) { ++m_connection; m_continuity.connectionStart(); }', 'if (up) { ++m_connection; }',
  'EngineSequence.EveryRejectReasonReconnectsAndDeliversNothing', 'test_market_data_engine_sequence'),
 ('live reject reconnect', engine,
  '        reconnectNow(reason);\n        return;', '        return;',
  'EngineSequence.EveryRejectReasonReconnectsAndDeliversNothing', 'test_market_data_engine_sequence'),
 ('live judges every frame', engine,
  'if (decision.rejected()) {', 'if (false) {',
  'SequenceContinuityTable.LiveEngineDecidesLikeReplay', 'test_sequence_continuity'),
 ('live unanchored once', engine,
  'if (!m_reconnectedForUnanchored) {', 'if (true) {',
  'EngineSequence.SecondUnanchoredStartInARowIsKeptWithTheBookWithheldUntilAContinuingSnapshot',
  'test_market_data_engine_sequence'),
 ('live anchored start resets', engine,
  'm_reconnectedForUnanchored = false; // an anchored start', '// an anchored start',
  'EngineSequence.AnAnchoredStartResetsTheReconnectOnceMemory', 'test_market_data_engine_sequence'),
 ('live unanchored reconnect', engine,
  'if (reconnectAfter) reconnectNow(', 'if (false) reconnectNow(',
  'EngineSequence.UnanchoredStartReconnectsOnceThenASnapshotStartIsValid', 'test_market_data_engine_sequence'),
 ('live baseline start', engine,
  'else if (j.starting && j.decision.decision == Continuity::Decision::AcceptBaseline) {', 'else if (false) {',
  'EngineSequence.ANonZeroSnapshotStartIsAnAcceptedBaselineWithoutReconnect', 'test_market_data_engine_sequence'),
 ('live judges closing frames', engine,
  '        if (object.is_object()) judge(object);', '',
  'EngineSequence.FramesReadWhileClosingAreJudgedLikeReplayAndDeliverNothing', 'test_market_data_engine_sequence'),
 ('capture sequence rejects metric', 'libs/core/capture/CaptureMetrics.cpp',
  '[count]() -> Value { return double(count->load(std::memory_order_relaxed)); }', '[count]() -> Value { return 0.0; }',
  'CaptureTest.CaptureMetricsExposePerProductFeedQueueAndStoredFrames', 'test_raw_capture'),
]
mutations += review_mutations
if len(sys.argv) > 1:
    if sys.argv[1] == '--review': mutations = review_mutations
    elif sys.argv[1] == '--live': mutations = live_mutations
    else: mutations = [m for m in mutations + live_mutations if m[0] == sys.argv[1]]
    if not mutations: raise RuntimeError('unknown mutation')
else:
    mutations += live_mutations
build()
command(['ctest','--test-dir','build/mac-clang','-R','^Roller','--output-on-failure'])
for label, filename, before, after, case, *rest in mutations:
    target = rest[0] if rest else 'test_roller'
    build(target)
    path = Path(filename)
    original = path.read_text()
    if before not in original:
        raise RuntimeError('mutation seam missing: ' + label)
    try:
        path.write_text(original.replace(before,after))
        os.utime(path,None)
        build(target)
        test(case,True,target)
        print('FAIL-WITHOUT: ' + label + ' -> ' + case, flush=True)
    finally:
        path.write_text(original)
        os.utime(path,None)
        build(target)
    test(case,False,target)
    print('RESTORED PASS: ' + label, flush=True)
print(command(['ctest','--test-dir','build/mac-clang','-R','^Roller','--output-on-failure']), flush=True)
print(f'{len(mutations)}/{len(mutations)} mutations failed as expected; restored suites green',flush=True)
