#!/usr/bin/env python3
"""Roll one real UTC day of one product with two sentinel-roll binaries and compare
every output file byte for byte. Proves that a replay change leaves real history
untouched. Journals are only read; both outputs are fresh directories under OUT_DIR,
which must not be a served or recorded root.

Usage: roll-byte-compare.py JOURNAL_ROOT OUT_DIR PRODUCT DAY BASE_BIN TIP_BIN
  DAY is YYYY-MM-DD (UTC). Run from a checkout: sentinel-roll reads
  config/server_config.yaml there to refuse the live recording roots.
Output: OUT_DIR/PRODUCT/DAY/{base,tip}/ (roll output), {base,tip}.json (report),
  {base,tip}.log (stderr), compare.txt and one summary line on stdout.

Every file must be byte-identical, with one permitted exception: a Coinbase anchor
sidecar whose base feed state is version 1 and tip feed state is version 3 (the
sequence validator state). Such a pair is decoded; every other anchor field and
section must be identical, and the two feed states must describe the same stream
(product, run, connection, receive clock, anchored, and the old sequence equal to
the new predecessor, or for a routed stream the predecessor at the last receipt's
end). Anything else fails. Exit: 0 same, 1 different, 2 usage or roll error.
"""
import datetime, filecmp, json, os, struct, subprocess, sys
from compression import zstd
from pathlib import Path


def cbor(b, i=0):
    ib = b[i]; mt, ai = ib >> 5, ib & 31; i += 1
    if mt == 7:
        simple = {20: False, 21: True, 22: None}
        if ai in simple: return simple[ai], i
        if ai == 25: return ('f16', bytes(b[i:i + 2])), i + 2
        if ai == 26: return struct.unpack('>f', b[i:i + 4])[0], i + 4
        if ai == 27: return struct.unpack('>d', b[i:i + 8])[0], i + 8
        raise ValueError('cbor simple %d' % ai)
    if ai < 24: v = ai
    else:
        n = {24: 1, 25: 2, 26: 4, 27: 8}[ai]; v = int.from_bytes(b[i:i + n], 'big'); i += n
    if mt == 0: return v, i
    if mt == 1: return -1 - v, i
    if mt == 2: return bytes(b[i:i + v]), i + v
    if mt == 3: return b[i:i + v].decode(), i + v
    if mt == 4:
        out = []
        for _ in range(v): x, i = cbor(b, i); out.append(x)
        return out, i
    if mt == 5:
        out = {}
        for _ in range(v): k, i = cbor(b, i); x, i = cbor(b, i); out[k] = x
        return out, i
    if mt == 6: return cbor(b, i)
    raise ValueError('cbor major %d' % mt)


def anchor(path):
    raw = path.read_bytes()
    if raw[:8] != b'SANCHR01': raise ValueError('magic')
    return cbor(zstd.decompress(raw[20:-4]))[0]


def anchor_problem(base, tip):
    """None when the pair differs only by the permitted feed-state format change."""
    try:
        a, b = anchor(base), anchor(tip)
    except Exception as e:
        return 'undecodable: %s' % e
    other = sorted(k for k in set(a) | set(b) if k != 'feed' and a.get(k) != b.get(k))
    if other: return 'anchor fields differ: %s' % other
    if a['feed'].get('version') != b['feed'].get('version'): return 'feed section version differs'
    fa, fb = cbor(a['feed']['bytes'])[0], cbor(b['feed']['bytes'])[0]
    other = sorted(k for k in set(fa) | set(fb) if k != 'feed' and fa.get(k) != fb.get(k))
    if other: return 'feed section fields differ: %s' % other
    oa, ob = fa['feed'], fb['feed']
    if oa.get('version') != 1 or ob.get('version') != 3: return 'feed state versions %s -> %s' % (oa.get('version'), ob.get('version'))
    same = [k for k in ('product', 'run', 'connection', 'lastLocal', 'anchored') if oa.get(k) != ob.get(k)]
    if same: return 'feed state fields differ: %s' % same
    c = ob.get('continuity') or {}
    pred, seq, nxt = c.get('predecessor'), oa.get('sequence'), c.get('nextReceipt')
    routed = nxt is not None and pred is not None and seq is not None and pred == nxt - 1 and pred >= seq
    if pred != seq and not routed: return 'sequence %s -> predecessor %s' % (seq, pred)
    return None


def main():
    if len(sys.argv) != 7:
        print(__doc__, file=sys.stderr); return 2
    journal, out, product, day, base, tip = sys.argv[1:]
    real = os.path.realpath(out)
    if '/sentinel-data' in real or '/data/recording' in real:
        print('refusing output under a recorded or served root: ' + out, file=sys.stderr); return 2
    for b in (base, tip):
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
                                '--from', day, '--to', nxt], stdout=so, stderr=se, env=env)
        if r.returncode:
            print('%s %s roll failed side=%s (see %s)' % (product, day, side, work / (side + '.log')), file=sys.stderr); return 2
    files = sorted({str(p.relative_to(work / s)) for s in ('base', 'tip') for p in (work / s).rglob('*') if p.is_file()})
    counts = dict(files=len(files), identical=0, differ=0, only_base=0, only_tip=0, anchors_feed_only=0, anchors_bad=0)
    lines = []
    for f in files:
        a, b = work / 'base' / f, work / 'tip' / f
        if not a.exists(): counts['only_tip'] += 1; lines.append('only_tip ' + f); continue
        if not b.exists(): counts['only_base'] += 1; lines.append('only_base ' + f); continue
        if filecmp.cmp(a, b, shallow=False): counts['identical'] += 1; lines.append('same ' + f); continue
        if f.endswith('.anchor'):
            problem = anchor_problem(a, b)
            if problem is None: counts['anchors_feed_only'] += 1; lines.append('anchor_feed_state_only ' + f); continue
            counts['anchors_bad'] += 1; lines.append('ANCHOR_DIFFERS %s %s' % (f, problem)); continue
        counts['differ'] += 1; lines.append('DIFFERS ' + f)
    (work / 'compare.txt').write_text('\n'.join(lines) + '\n')
    same = not (counts['differ'] or counts['only_base'] or counts['only_tip'] or counts['anchors_bad'])
    print('%s %s %s result=%s' % (product, day, ' '.join('%s=%d' % kv for kv in counts.items()), 'SAME' if same else 'DIFF'))
    return 0 if same else 1


if __name__ == '__main__':
    sys.exit(main())
