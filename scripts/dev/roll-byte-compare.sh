#!/bin/sh
# Roll one real UTC day of one product with two sentinel-roll binaries and
# compare every output file byte for byte. Proves that a replay change leaves
# real history untouched. Journals are only read; both outputs are fresh
# directories under OUT_DIR, which must not be a served or recorded root.
#
# Usage: roll-byte-compare.sh JOURNAL_ROOT OUT_DIR PRODUCT DAY BASE_BIN TIP_BIN
#   DAY is YYYY-MM-DD (UTC). Run from a checkout: sentinel-roll reads
#   config/server_config.yaml there to refuse the live recording roots.
# Output: OUT_DIR/PRODUCT/DAY/{base,tip}/ (roll output), {base,tip}.json (roll
#   report), {base,tip}.log (stderr), compare.txt, and one summary line on stdout:
#   PRODUCT DAY files=N identical=N differ=N only_base=N only_tip=N anchors_differ=N result=SAME|DIFF
# Anchor sidecars (<product>/anchors/**) are a cache whose format may change on
# purpose; they are counted apart. Every other file must be identical.
# Exit: 0 same, 1 a non-anchor file differs or is missing, 2 usage or roll error.
set -eu

[ $# -eq 6 ] || { sed -n '2,16p' "$0" >&2; exit 2; }
journal=$1 out=$2 product=$3 day=$4 base=$5 tip=$6

case "$out" in
    /Volumes/T7/sentinel-data|/Volumes/T7/sentinel-data/*|*/sentinel-data/*|*/data/recording*)
        echo "refusing output under a recorded or served root: $out" >&2; exit 2 ;;
esac
for bin in "$base" "$tip"; do [ -x "$bin" ] || { echo "not executable: $bin" >&2; exit 2; }; done
[ -d "$journal/$product" ] || { echo "no journal for $product under $journal" >&2; exit 2; }
next=$(date -j -u -v+1d -f %Y-%m-%d "$day" +%Y-%m-%d 2>/dev/null) || { echo "bad day: $day" >&2; exit 2; }

work="$out/$product/$day"
if [ -e "$work" ]; then echo "already exists, remove it first: $work" >&2; exit 2; fi
mkdir -p "$work"

for side in base tip; do
    bin=$base; [ "$side" = tip ] && bin=$tip
    mkdir -p "$work/$side-logs"
    if ! SENTINEL_LOG_DIR="$work/$side-logs" nice -n 10 "$bin" "$journal" "$work/$side" \
            --products "$product" --from "$day" --to "$next" >"$work/$side.json" 2>"$work/$side.log"; then
        echo "$product $day roll failed side=$side (see $work/$side.log)" >&2; exit 2
    fi
done

(cd "$work/base" && find . -type f | LC_ALL=C sort) >"$work/base.files"
(cd "$work/tip" && find . -type f | LC_ALL=C sort) >"$work/tip.files"
files=0 same=0 differ=0 onlyBase=0 onlyTip=0 anchors=0
: >"$work/compare.txt"
for f in $(LC_ALL=C sort -u "$work/base.files" "$work/tip.files"); do
    files=$((files + 1))
    case "$f" in */anchors/*) anchor=1 ;; *) anchor=0 ;; esac
    if [ ! -f "$work/base/$f" ]; then onlyTip=$((onlyTip + 1)); echo "only_tip $f" >>"$work/compare.txt"; continue; fi
    if [ ! -f "$work/tip/$f" ]; then onlyBase=$((onlyBase + 1)); echo "only_base $f" >>"$work/compare.txt"; continue; fi
    if cmp -s "$work/base/$f" "$work/tip/$f"; then same=$((same + 1)); echo "same $f" >>"$work/compare.txt"
    elif [ $anchor -eq 1 ]; then anchors=$((anchors + 1)); echo "anchor_differs $f" >>"$work/compare.txt"
    else differ=$((differ + 1)); echo "DIFFERS $f $(cmp "$work/base/$f" "$work/tip/$f" 2>&1 | head -n 1)" >>"$work/compare.txt"
    fi
done
result=SAME
[ $differ -eq 0 ] && [ $onlyBase -eq 0 ] && [ $onlyTip -eq 0 ] || result=DIFF
echo "$product $day files=$files identical=$same differ=$differ only_base=$onlyBase only_tip=$onlyTip anchors_differ=$anchors result=$result"
[ "$result" = SAME ]
