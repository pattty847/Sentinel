#!/usr/bin/env python3
"""Run through build-queue.sh; prove the new CPU checks reject compiled regressions.

Mutations are applied together, each with its own expected failing behavior test.
The original files and a green build/test run are restored in finally. Metal
coverage is separate: run the new golden scenes natively with draw(4) suppressed.
"""
from pathlib import Path
import os
import subprocess

root = Path(__file__).resolve().parents[2]
changes = {
    'libs/gui/render/profile/ProfileGeometry.cpp': [
        ('uint32_t(category)', 'uint32_t(RowClass::Outside)'),
        ('return std::clamp((blockWidth - 2) / 4, 0.0, 1.0);', 'return 0;'),
        ('r < end; ++r', 'r < end; r += 2'),
        ('out.partial = !d.coverage.isComplete();', 'out.partial = false;')],
    'libs/gui/render/profile/ProfileState.cpp': [
        ('e.source == it->profile && e.measure == look.measure', 'false')],
    'libs/gui/chart/layers/ProfileLayer.cpp': [
        ('feed.setEnabled(presentation_.enabled);', 'feed.setEnabled(true);'),
        ('frame.context.surfaceBounds.intersected(frame.context.itemBounds)', 'QRectF(0, 0, 700, 400)')],
    'libs/gui/chart/feeds/ProfileFeed.cpp': [
        ('if (look_) look_->setMeasure(value);', '(void)value;')],
    'libs/gui/widgets/HeaderStripModel.cpp': [
        ('m_controlsMenu->addAction("Profiles (new)")', 'm_controlsMenu->addAction("Removed profiles")')],
    'libs/gui/mainwindow/AgentApiCodec.cpp': [
        ('{"profiles", LayerKind::Toggle', '{"removedProfiles", LayerKind::Toggle'),
        ('{"profileMeasure", LayerKind::ProfileLook', '{"removedMeasure", LayerKind::ProfileLook')],
}
expected = [
    'ProfileGeometry.StatisticsClassesStayFixedAtThreeZooms',
    'ProfileGeometry.SubpixelRowsConserveEveryRowsCoverage',
    'ProfileGeometry.PeriodGapFadesAndVolumeStaysContinuous',
    'ProfileGeometry.CommonBlockUnitAndPartialCoverage',
    'ProfileLayer.ClipsQuadAndSceneGraphToPricePane',
    'ProfileLayer.DefaultOffToggleOwnsFeedAndLazyContainer',
    'ProfileRenderer.VisibleOnlyAndRevisionCacheSurvivePanZoom',
    'ProfileSettings.AgentPortSwitchesMeasureAndReportsWithoutEnablingFeed',
    'ProfileControls.MenuOffersIndependentToggleAndBothMeasuresNextToTpo',
    'ProfileStreamControllerTest.LayerMeasureSwitchNeverFetchesOrFolds',
    'AgentApiProfiles.ValidatesAndDescribesLayerControls',
]
original = {root / name: (root / name).read_text() for name in changes}
build = ['cmake', '--build', '--preset', 'mac-clang', '--target', 'test_ProfileRenderer', 'test_ProfileData', 'test_AgentApiCodec']
test = ['ctest', '--test-dir', 'build/mac-clang', '-R', '^(ProfileRendererTests|ProfileDataTests|AgentApiCodecTests)$', '--output-on-failure']
def run(command, **kwargs):
    return subprocess.run(command, cwd=root, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kwargs)
def require_green(command):
    result = run(command)
    if result.returncode:
        print(result.stdout)
        raise RuntimeError('green build/check failed')
try:
    for name, edits in changes.items():
        path = root / name
        text = original[path]
        for before, after in edits:
            assert text.count(before) == 1, (name, before)
            text = text.replace(before, after)
        path.write_text(text)
    require_green(build)  # compile failures never count as killed mutants
    result = run(test, env=dict(os.environ, GTEST_FILTER=':'.join(expected)))
    missing = [name for name in expected if '[  FAILED  ] ' + name not in result.stdout]
    if not result.returncode or missing:
        print(result.stdout)
        raise RuntimeError('mutants survived: ' + ', '.join(missing))
    for name in expected:
        print('RED verified: ' + name, flush=True)
finally:
    for path, text in original.items():
        path.write_text(text)
    require_green(build)
    require_green(test)
    print('GREEN restored: ProfileRendererTests ProfileDataTests AgentApiCodecTests', flush=True)
