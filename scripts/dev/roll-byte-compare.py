#!/usr/bin/env python3
"""Roll one real UTC day of one product with two sentinel-roll binaries and compare
the output. Proves that a replay change leaves real history untouched. Journals are
only read; both outputs are fresh directories under OUT_DIR, which must not be a
served or recorded root.

Usage: roll-byte-compare.py JOURNAL_ROOT OUT_DIR PRODUCT DAY BASE_BIN TIP_BIN ANCHOR_CHECK_BIN
  DAY is YYYY-MM-DD (UTC). Run from a checkout: sentinel-roll reads
  config/server_config.yaml there to refuse the live recording roots.
  ANCHOR_CHECK_BIN is the tip build's anchor_resume_check (tests/roller).
Output: OUT_DIR/PRODUCT/DAY/{base,tip}/ (roll output), {base,tip}.json (report),
  {base,tip}.log (stderr), anchors.txt, compare.txt and one summary line on stdout.

Both rolls hold the product writer lease, as the serving roller does, so the
checkpoint follows the recorder watermark. Every file except anchor sidecars must be byte-identical (HMC2 minutes, checkpoint,
locks), and both sides must write anchors at the same boundaries. Anchor bytes are
not compared: the base binary may write an older feed-state format. Instead every
tip anchor is checked with production code (anchor_resume_check): it must decode
(envelope, lengths, CRC), restore, and a roll resumed from it must write the next
anchor byte-identical to the continuous tip roll and the same minutes.
Exit: 0 same, 1 different, 2 usage or roll error.
"""
import datetime, filecmp, os, subprocess, sys
from pathlib import Path


def main():
    if len(sys.argv) != 8:
        print(__doc__, file=sys.stderr); return 2
    journal, out, product, day, base, tip, check = sys.argv[1:]
    real = os.path.realpath(out)
    if '/sentinel-data' in real or '/data/recording' in real:
        print('refusing output under a recorded or served root: ' + out, file=sys.stderr); return 2
    for b in (base, tip, check):
        if not os.access(b, os.X_OK): print('not executable: ' + b, file=sys.stderr); return 2
    if not Path(journal, product).is_dir(): print('no journal for %s under %s' % (product, journal), file=sys.stderr); return 2
    try:
        nxt = (datetime.date.fromisoformat(day) + datetime.timedelta(days=1)).isoformat()
    except ValueError:
        print('bad day: ' + day, file=sys.stderr); return 2
    work = Path(out, product, day)
    if work.exists(): print('already exists, remove it first: %s' % work, file=sys.stderr); return 2
    work.mkdir(parents=True)
    for side, binary in (('base', base), ('tip', tip)):
        (work / (side + '-logs')).mkdir()
        env = dict(os.environ, SENTINEL_LOG_DIR=str(work / (side + '-logs')))
        with open(work / (side + '.json'), 'w') as so, open(work / (side + '.log'), 'w') as se:
            r = subprocess.run(['nice', '-n', '10', binary, journal, str(work / side), '--products', product,
                                '--from', day, '--to', nxt, '--product-lease'], stdout=so, stderr=se, env=env)
        if r.returncode:
            print('%s %s roll failed side=%s (see %s)' % (product, day, side, work / (side + '.log')), file=sys.stderr); return 2
    files = sorted({str(p.relative_to(work / s)) for s in ('base', 'tip') for p in (work / s).rglob('*') if p.is_file()})
    counts = dict(files=len(files), identical=0, differ=0, only_base=0, only_tip=0, anchors=0, anchors_ok=0, anchors_bad=0)
    lines = []
    for f in files:
        a, b = work / 'base' / f, work / 'tip' / f
        if not a.exists(): counts['only_tip'] += 1; lines.append('only_tip ' + f); continue
        if not b.exists(): counts['only_base'] += 1; lines.append('only_base ' + f); continue
        if f.endswith('.anchor'): counts['anchors'] += 1; lines.append('anchor ' + f); continue
        if filecmp.cmp(a, b, shallow=False): counts['identical'] += 1; lines.append('same ' + f); continue
        counts['differ'] += 1; lines.append('DIFFERS ' + f)
    env = dict(os.environ, SENTINEL_LOG_DIR=str(work / 'tip-logs'))
    with open(work / 'anchors.txt', 'w') as so, open(work / 'anchors.log', 'w') as se:
        r = subprocess.run(['nice', '-n', '10', check, journal, str(work / 'tip'), str(work / 'anchor-work'), product, day],
                           stdout=so, stderr=se, env=env)
    checked = (work / 'anchors.txt').read_text().splitlines()
    counts['anchors_ok'] = sum(1 for l in checked if l.startswith('anchor_ok '))
    counts['anchors_bad'] = sum(1 for l in checked if l.startswith('ANCHOR_BAD '))
    lines += [l for l in checked if l.startswith('ANCHOR_BAD ')]
    if r.returncode not in (0, 1):
        lines.append('ANCHOR_CHECK_ERROR exit=%d (see %s)' % (r.returncode, work / 'anchors.log'))
    (work / 'compare.txt').write_text('\n'.join(lines) + '\n')
    same = (r.returncode == 0 and not (counts['differ'] or counts['only_base'] or counts['only_tip'] or counts['anchors_bad'])
            and counts['anchors_ok'] == counts['anchors'])
    print('%s %s %s result=%s' % (product, day, ' '.join('%s=%d' % kv for kv in counts.items()), 'SAME' if same else 'DIFF'))
    return 0 if same else 1


if __name__ == '__main__':
    sys.exit(main())
