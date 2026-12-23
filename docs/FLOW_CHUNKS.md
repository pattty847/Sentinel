# Flow chunks

**Chunk codecs, parallel disk store, sealed flow serving, live seal/replay, client fetcher and footprint/CVD/footer integration implemented. One-second FHE1 fallback and server FHE1/FLD1 removal remain pending.**
The client reads sealed history through SCK1 chunks and provisional bars through `flow_bar` replay/live messages.
[MARKETDATA.md](MARKETDATA.md) documents the client and the temporary one-second history endpoint.
This spec replaces FLD1 and FHE1; step 4 also moves the heatmap onto the shared envelope.
Measurements are in section 12. They come from `flow_history_bench --lateness` and `--columnar`
(`tests/core/flow_history_bench.cpp`). Production byte codecs are in `libs/core/flow/FlowChunkCodec.*`,
`FlowChunkDecode.cpp`, `FlowDayFile.*`, and `FlowEpoch.*`, with row steps in `FlowRowStep.hpp` and
single-allocation decoded fields in `FlowChunk.hpp`. Golden bytes and validation tests are in
`tests/core/test_flow_chunk.cpp`. SCK1 transport and SHE1 dispatch are in `protocol/ChunkFrame.*`; `FlowChunkService` and the stream server serve sealed flow requests and availability. The parallel disk store is
`servermodel/FlowChunkStore.*`; it shares FlowStore's RAWL2 catalog, inventory, source
identity primitives and grid lookup. The offline `flow_chunk_diff` tool builds selected
days into scratch and compares their summary and rows against FLD1 (notables excluded).
Example: `flow_chunk_diff <raw-l2> <hmc2> <hmc2-flow> <scratch> BTC-USD 2026-11-20`.
The scratch root must be disjoint from all inputs. Each differing bar lists trade IDs
added or removed by the canonical scan; a legacy replay must reproduce the FLD1 bar
before that membership evidence is considered proven.

Decided rules this spec makes exact:
- RAWL2 is the only truth. Every flow file is a rebuildable index of it.
- A sealed bar is a deterministic function of the RAWL2 archive (the canonical hour scan, section 7). 1h and 1d
  bars are composed from sealed 1m bars only.
- History serves only sealed chunks. Live bars are a provisional preview that the sealed chunk replaces; they need
  not equal it.
- Sub-minute flow is never written to disk.

## 1. Units and primitives

One unit per quantity. Every price is in **price units**; rows are used only for row offsets.

| Quantity | Unit | Stored as | Source |
| --- | --- | --- | --- |
| Price, open, high, low, close | price units = price x `price_scale` | i64 | `price_scale` is at least 1 / quote increment (`roller/Grid.cpp:53`), so every trade price is an integer; conversion `recording::priceUnits` (`servermodel/RecordingCodec.hpp:89`) |
| Row | native row `floorDiv(price units, row_tick_units)` on the day's recorder grid; at step s (section 4) `floorDiv(native row, s)` | not stored | `flow/FlowBarBuilder.cpp:143` |
| Row offset | row - low row of its bar, at the chunk's step | u16, 0..65534 | `flow/FlowBar.hpp:21` (u16) |
| Low row | the row of `low` at the bar's step | derived | legacy FLD1 bars use step 1; wide bars may use a coarser step |
| Base volume | size x `base_scale` (10^decimals of `base_increment`) | i64, >= 0 | `flow/FlowScales.cpp:8-27` |
| Quote volume | price x size x `quote_scale` (10^8), rounded once per trade | i64, >= 0 | `flow/FlowBarBuilder.cpp:96-116` |
| Trade count | trades, unknown side included | u32 | |
| Time | ms since the Unix epoch, UTC | i64 | |

- VWAP (derived): `(quote_volume / quote_scale) / (base_volume / base_scale)` in quote currency per base unit;
  x `price_scale` for price units. Every bar has a trade, so `base_volume` > 0; a composed bucket with no bars
  has no VWAP.
- varint: unsigned LEB128, 7 bits per byte, low group first, at most 10 bytes, the tenth byte at most 1, no
  trailing 0x00 byte except for the value 0 itself (the FLB1 rule, `flow/FlowCodec.cpp:34-46`). zigzag varint:
  varint of `(v << 1) ^ (v >> 63)`. Decoders reject everything else.
- Fixed-width integers are little-endian. `str8` = u8 length, then bytes.

## 2. Chunk key

`(instrument_id, channel, level_ms, price_step, start_ms)`

| Field | Form | Rule |
| --- | --- | --- |
| `instrument_id` | `<venue>:<symbol>`, ASCII, at most 72 bytes | venue `coinbase` or `kalshi` (`InstrumentSpec.hpp:15-21`); symbol as the venue spells it, checked by `validateInstrumentId` (`InstrumentSpec.hpp:23-32`). Example `coinbase:BTC-USD`. Required in every new file, key and cache. |
| `channel` | string, at most 32 bytes | `flow.summary`, `flow.rows`, `trades.big`. Step 4 adds `book.near`, `book.deep`. |
| `level_ms` | i64 | 60000, 3600000 or 86400000 |
| `price_step` | u64 | native rows per stored row. `flow.rows`: the chunk's step, a power of two from 1 to 2^48, 1 unless a bar is too wide (section 4, Row step). 0 for channels without rows (`flow.summary`, `trades.big`). |
| `start_ms` | i64 | `heatmap::chunkStartOf(level, t)` (`heatmap/ChunkCodec.cpp:238-242`) |

| Level | Slots | Span | Alignment |
| --- | --- | --- | --- |
| 1m | 60 | 1 UTC hour | Unix-epoch hour |
| 1h | 24 | 1 UTC day | UTC midnight |
| 1d | 16 | 16 UTC days | whole 16-day spans after 2000-01-01 (`kDayChunkDays`, `heatmap/ChunkCodec.hpp:30`) |

`trades.big` uses the same levels; for it the level only selects the span (events are not bars).

Flow timeframes are the ones flow serves today: 1m multiples that divide a UTC day (MARKETDATA.md "Flow
history"). A composed bucket therefore never crosses midnight. `composeFlowBars` accepts constituent ticks
related by powers of two and uses the coarsest fitting step (`flow/FlowCompose.cpp:26-52`); it refuses different
price/base/quote scales or ticks without that relation (`ComposeStillRefusesMixedGrids`). Because composition
stays within one UTC day, a real day-grid change is not confused with a coarser row step. 1w is open item 9.

## 3. Envelope and availability

The binary envelope stays SHE1 exactly as today: `SHE1`, u16 version 1, u64 request id, then the inner frame
(`heatmap/ChunkCodec.cpp:458-464`). The decoder dispatches on the inner magic: `SHC1` (heatmap wire v3, until
step 4) or `SCK1` (this spec).

`SCK1` frame:

| # | Field | Type | Notes |
| --- | --- | --- | --- |
| 1 | magic | 4 bytes `SCK1` | |
| 2 | wire version | u16 = 2 | Version 1 is rejected; payload versions are unchanged. |
| 3 | kind | u8 | 1 chunk, 2 live, 3 not_modified, 4 error |
| 4 | state | u8 | 0 open, 1 sealed |
| 5 | `instrument_id` | str8 | |
| 6 | `channel` | str8 | |
| 7 | `level_ms` | i64 | |
| 8 | `price_step` | u64 | |
| 9 | `start_ms` | i64 | |
| 10 | `end_ms` | i64 | exclusive extent; `start + span` for kind 1 |
| 11 | `committed_through_ms` | i64 | equals `end_ms` when sealed |
| 12 | `revision` | u64 | 0 when sealed |
| 13 | `epoch` | u64 | of the instrument's epoch domain for the channel (section 7) |
| 14 | `content_hash` | u64 | FNV-1a 64 over fields 5-11, then field 15 (`payload_version`, u16), then the raw payload (the SHC1 FNV rule, `heatmap/ChunkCodec.cpp:58-66`). Kind, state, revision and epoch are outside it, so equal content in the same payload version has equal hashes across kinds and epochs. |
| 15 | `payload_version` | u16 | per channel; 1 here |
| 16 | codec | u8 | 0 raw, 1 zstd |
| 17 | raw length | u32 | at most 16 MiB |
| 18 | stored length | u32 | equals the remaining frame bytes |
| 19 | payload | bytes | defined by (channel, kind, payload version) |

- `not_modified` (3): fields 1-14. Sent only when the requester's `have_hash` equals the current chunk's content
  hash, which covers its payload version; field 14 echoes that hash, fields 11-13 are the current chunk's (so a
  client holding an older epoch takes the current one). A fenced key (section 7) answers `unavailable`, never
  `not_modified`.
  `error` (4): fields 1-9, u16 code, str8 message; codes as SHC1 (`heatmap/ChunkCodec.hpp:48-53`).
- `live` (2) frames and open chunks (state 0) exist only for channels whose availability levels carry
  `committed_through_ms` (the heatmap minute level). Each such channel defines its own kind 2 payload. Flow sends
  neither: flow history is sealed chunks only and flow live stays `flow_bar` (section 8).
- Limits and decoder checks as SHC1: frame and raw payload at most 16 MiB; the zstd content size is checked
  before allocation; every count is bounded by the remaining bytes before allocation.
- Codec: zstd level 1 when it shrinks the payload by at least 10%, otherwise raw (section 12). The server caches
  the finished frame.

Request (JSON): `{"type":"chunk_request","req":<u64>,"instrument":"coinbase:BTC-USD","channel":"flow.rows","level_ms":60000,"price_step":1,"starts":[<i64>...],"have_hash":["<16 hex>"|""...]}`.
1..64 starts, one binary reply each (chunk, not_modified or error); budgets, busy and the history pool as
`heatmap_chunk_request` (MARKETDATA.md "Heatmap chunk wire"). A flow key that is not sealed gets `unavailable`.
A `flow.rows` request names `price_step` 1; the reply carries the chunk at its stored step (section 4, Row step).

Availability (JSON) is a full snapshot per instrument that replaces the previous one, sent on subscribe and on
every change. Each channel's `epoch` is the instrument's current epoch for it:

```
{"type":"chunk_availability","instrument":"coinbase:BTC-USD","wire_version":2,
 "live_from_ms":<i64>,                                    // flow, section 7
 "channels":{"flow.rows":{"epoch":"<16 hex>","meta":{},"unrecorded_before_ms":<i64>|null,
   "levels":[{"level_ms":60000,"chunk_span_ms":3600000,"oldest_ms":..,"latest_ms":..,
              "sealed":[[<from>,<to>],...]}]}}}            // book levels add "committed_through_ms"
```

`chunk_availability_subscribe` replaces a session's interests with `instruments` (0..8 distinct ids;
empty unsubscribes all). Updates are coalesced to at most one per instrument per second per session.
Both channels and all three levels are always present. `oldest_ms`/`latest_ms` are sealed chunk starts,
null for an empty level. Before initialization, epoch is zero and ranges are empty. The cache default
is 64 MiB (`flow.chunk_cache_bytes`, CONFIG.md); readers and final queue admission recheck day versions
as well as epoch. A reply whose indexed day changed is retried once; a fenced key answers `unavailable`, and repeated concurrent change answers `busy`.

`sealed` lists every coalesced run of sealed chunk starts as half-open ranges, ascending. `meta` is
channel-specific; empty for flow.

Every flow channel requires `unrecorded_before_ms`, a nullable timestamp within the supported time
range. A value B proves that `[minimum supported time, B)` contains no recorded flow under this
archive snapshot. Both flow channels carry the same value. Null means unknown, including before
inventory refresh, after a failed refresh, or with an empty archive; it never means “never recorded.”
The boundary is the earliest candidate source day in a successfully refreshed nonempty inventory,
including the preceding day when a source opens within the first two receive-clock hours. This
protects midnight late trades and receive-clock rollback. Chunk coverage resolves the first day
more precisely; the scalar makes no claim about interior gaps, outages, or the oldest sealed chunk.

The source revision and proof participate in the availability fingerprint, including service-cache
lookup and the final publication check. A shared archive refresh that discovers earlier data
withdraws the old claim before chunk rebuilding. An inventory/catalog failure publishes unknown.
Client and server deploy together: SCK1 and availability require version 2, with no version 1 reader.

Heatmap mapping (step 4 moves the heatmap; flow uses SCK1 from step 3):

| Today (`heatmap/ChunkCodec.cpp:326-336`, `protocol/ChunkWire.hpp:137-164`) | SCK1 |
| --- | --- |
| `SHC1` version 3; `heatmap_chunk_request`, `heatmap_availability` | `SCK1` version 2; `chunk_request`, `chunk_availability`; the old ones are deleted |
| str8 symbol, str8 source `hmc2.near` | `instrument_id`; channel `book.near` (`book.deep`) |
| - | `price_step` 1; `epoch` (domains `book.near:<instrument_id>`, `book.deep:<instrument_id>`) |
| grid identity, `SizeScale`, column and entry counts | heatmap payload header |
| live `tailStartMs` after `end` | head of the `book.*` kind 2 payload |
| zstd level 3 always | codec 1 at level 3; payload bytes unchanged |
| availability `grids` (config hash, row tick, price scale, size floor, codes per octave) | `channels.book.*.meta.grids`, unchanged |
| per-level `oldest_ms`, `latest_ms`, `committed_through_ms` (1m: recorder minute cutoff; 1h, 1d: RollupStore built interval) | the same per level; `sealed` = `[oldest, committed_through)` in whole chunks |
| open 1m chunks with revision and committed-through | unchanged (state 0) |
| a running GUI never revalidates sealed chunks | revalidation when the instrument's domain epoch changes (open item 7) |

Step 4 parity tests compare decoded `SparseColumns`, the availability fields above and the live frames before
and after the move.

## 4. Payloads

### flow.summary and flow.rows

`flow.rows` = header + summary section + rows section. `flow.summary` = header + summary section: a byte prefix
of the `flow.rows` payload, cut by the server without re-encoding. A held `flow.rows` chunk answers a
`flow.summary` want. The slot count comes from the key (section 2), not the payload.

| Header field | Type | Meaning |
| --- | --- | --- |
| `grid_count` | u8 | 0 only when the chunk has no bars; 1 in 1m and 1h chunks (one UTC day has one grid, `flow/FlowCodec.cpp:169-175`); up to 16 in 1d chunks |
| grids | `grid_count` x 32 | i64 `row_tick_units`, i64 `price_scale`, i64 `base_scale`, i64 `quote_scale` |
| `run_count` | u8 | coverage runs |
| runs | `run_count` x 5 | u16 from slot, u16 to slot (exclusive), u8 status: 1 complete, 2 partial, 3 unrecorded. Ascending, contiguous, covering `[0, slots)` exactly. A building slot never appears: a chunk with one is not sealed and not encoded. |

Summary section, field-major (every value of one field, then the next). `n` = bars with trades.

| Field | Count | Encoding | Meaning |
| --- | --- | --- | --- |
| `n` | 1 | varint | at most the slot count |
| slot gap | n | varint | slot - previous slot - 1 (previous starts at -1); bar start = chunk start + slot x level |
| grid index | n, only if `grid_count` > 1 | u8 | |
| open | n | zigzag varint | open - previous bar's close (the first bar: open - 0) |
| up | n | varint | high - open |
| down | n | varint | open - low |
| close | n | varint | close - low |
| base, quote, buy, sell volume | n each | varint | buy = aggressor buys, sell = aggressor sells |
| count | n | varint | all trades |

Rows section:

| Field | Count | Encoding | Meaning |
| --- | --- | --- | --- |
| row count | n | varint | 1..65535 per bar |
| offset gap | rows | varint | offset - previous offset - 1 within the bar (the first row: its offset, 0) |
| bid volume, ask volume | rows each | varint | sell-aggressor and buy-aggressor base volume at the row |
| bid count, ask count | rows each | varint | |

Derived on read, never stored: low row, delta = buy - sell, unknown-side volume = base - buy - sell, maximum row
volume, VWAP (section 1). A row with zero volumes exists where only unknown-side trades printed
(`flow/FlowBarBuilder.cpp:189-201`).

The decoder rejects: anything section 1 rejects; a `price_step` in the key that is not a power of two from 1 to
2^48; runs that do not tile `[0, slots)` or carry an unknown status;
`n` above the slot count; slots not ascending or outside the span; a grid index out of range; a price outside
i64; `low <= 0`; `high < close`; `buy + sell > base`; a bar without rows; a bid sum other than sell or an ask
sum other than buy; known row counts above `count`; offsets not ascending or above 65534; a first offset other
than 0; a last offset other than the row of `high` - low row, on the bar's own grid at the key's step; trailing
bytes. A `complete` slot without a bar is an observed empty minute; `unrecorded` means no recording.

Golden bytes for one bar: `tests/core/test_flow_chunk.cpp`, `GoldenSpecBytes`.

### Row step

A bar spans at most 65,535 rows (last offset at most 65534), so its row count and offsets fit u16 everywhere,
FLB1 included. Nothing is rejected for its price range: a wider bar is stored at a coarser step.

- Steps are the powers of two from 1 to 2^48. Each divides the next, so rows re-bin exactly (row at step b =
  `floorDiv(row at step a, b / a)`); a 1-2-5 ladder would not (2 does not divide 5). 2^48 fits any i64 price range.
- A bar's step is the smallest step that is at least the step of every constituent it is composed from (as
  stored) and at which it spans at most 65,535 rows (a bar built from trades has no constituents).
- A chunk's step is the largest step of its bars (1 without bars); every bar in it is re-binned to that step.
  The summary section does not depend on it.
- Keys and serving: a stored `flow.rows` chunk's key and frame field 8 carry its step; the day file records it
  (section 5). The client requests `price_step` 1, keeps the reply under that key and decodes at field 8.
- Every composition follows this rule: 1h and 1d bars, the 16-day assembly, and live and client coarse buckets.
  A coarse bucket whose constituents have different steps is composed at the coarsest, or coarser if it needs it.
- One wide bar coarsens its whole chunk (an hour of 1m rows, a day of 1h rows, 16 days of 1d rows); per-bar steps
  would need a payload field, and no measured bar needs a step above 1 (section 12).
- Production rows follow this rule: `Row.offset` is u16 (`flow/FlowBar.hpp:21`), `FlowBarBuilder`
  retains trades that widen a bar and materializes at the smallest fitting step;
  `composeFlowBars` accepts power-of-two-related ticks and applies the same rule. FLB1 has no step field: a
  live bar at step s is sent with row tick `row_tick_units x s`, the same rows.

Production: `FlowRowStep.hpp::stepFor`, `FlowChunkCodec.cpp::rebin`; tests `WidestOffsetRoundTrips`, `WideBarTakesTheSmallestFittingStep`,
`SixteenDayAssemblyComposesAtTheCoarsestStep`.

### trades.big

The reserved FLC event slots store one UTC hour of **lossless accepted fills**, using version 1 `EEH1`
sections containing `EEP1` parts. Production codecs and the full byte contract are in
`flow/ExecutionEventCodec.*`; `ExecutionEventBuilder` consumes an injectable canonical accepted-fill scan.
Event production is not yet connected to the server store, wire or availability. Coarser event spans are not
implemented; any future composition must retain every fill without top-N reduction.

- Membership is the canonical hour scan's accepted trades, including its seal deadline (section 7), deduplication
  and grid/overflow rejection. Storage floor is zero: there is no `big_floor_quote` filter or sweep aggregation.
- Each fill retains its full nanosecond timestamp, trade-ID text, original IEEE-754 double price and base-size
  bits, and aggressor side (including unknown). Values are not rounded to flow units.
- Sort by exchange millisecond, numeric uint64 IDs before nonnumeric IDs, numeric value, then ID text, exactly as
  `FlowBarBuilder`. Equal keys preserve scan order, including anonymous fills. Nanoseconds do not change this order.
- Coverage records complete/partial/unrecorded for each of the 60 half-open minutes. Coverage and accepted-fill
  membership are independent, as in flow: an Unrecorded minute may contain accepted fills. For example, a first
  journal segment opening at 14:00:10 can deliver a subscribe snapshot with a 13:59:30 fill before the 14:05 seal
  deadline while hour 13 has Unrecorded source coverage. Complete with no fills means no accepted fills;
  missing/building/damaged input must not be converted to an empty Unrecorded section.

All fixed integers are little endian; varints use section 1's canonical unsigned LEB128.

| Structure | Layout |
| --- | --- |
| `EEH1` hour | magic `EEH1`; u16 version 1; u16 flags 0; u64 hour start ms; u64 total fill count; u32 part count; then each part as u32 byte length followed by its `EEP1` bytes |
| `EEP1` part | magic `EEP1`; u16 version 1; u16 flags 0; u64 hour start ms; u64 first fill ordinal; u64 total hour fill count; u32 part fill count; 60 u8 coverage statuses (1 complete, 2 partial, 3 unrecorded); u32 raw byte length; u32 zstd byte length; u32 raw CRC-32; one zstd frame; u32 part CRC-32 |

The part CRC covers its entire header and compressed frame. The raw CRC covers the decompressed columns.
Every part repeats the same hour key, total count and coverage. Parts must concatenate by ordinal from zero
without gaps or overlaps; even an empty hour has exactly one part. An ordinal boundary can split identical
timestamps or a sweep. All parts must be assembled before adopting the hour.

Decompressed columns, each with the part's fill count values, in this order:

| Column | Encoding |
| --- | --- |
| Exchange ms | unsigned varint delta, previous value initially hour start ms |
| Nanoseconds within ms | unsigned varint remainder, 0..999999; full timestamp = ms x 1000000 + remainder |
| Trade ID | varint common-prefix length against previous ID, varint suffix length, suffix bytes; previous ID initially empty |
| Price | varint of IEEE-754 double bits XOR previous bits, initially zero |
| Base size | varint of IEEE-754 double bits XOR previous bits, initially zero |
| Aggressor side | u8: 0 unknown, 1 buy, 2 sell |

Previous values reset at each part. The writer uses zstd level 3. Compressed bytes can vary with the zstd
version, so content comparisons must use semantic metadata plus either decoded fills or corresponding parts'
raw CRCs rather than section bytes.
The conservative raw bound is 48 bytes plus ID length per fill. Parts split at an 8 MiB bound; zstd's worst-case
size plus metadata fits below the 16 MiB envelope limit with 1024 bytes reserved for a future envelope.
Oversized hours retain every part, even when the whole section exceeds 16 MiB. A single identity too large for
one part, or a day beyond FLC's u32 file-size limit, fails explicitly instead of truncating fills.

## 5. Per-day file (replaces FLD1)

The UTC day file lives at `<flow_root>/<venue>/<symbol>/<YYYY-MM-DD>.flc`. The v2 builder
defaults to `<roller_shadow.dir>-flc2` so reverting the server can use the untouched v1
`<roller_shadow.dir>-flc` tree. An explicit `recording.flow_chunk_dir` still overrides the
default and triggers in-place rule migration there. The day codec remains
`FlowDayFile.cpp::encodeDayFile` and `parseDayFile`.

| Part | Layout |
| --- | --- |
| Header | `FLC1`; u16 version 1; u16 header length; u32 CRC-32 (IEEE) of the header with this field zeroed; str8 `instrument_id`; i64 day start; grid (32 bytes); u8 rule version; u32 seal window W (ms); u32 trades past their seal; u32 trades rejected by the builder; u32 receive-time regressions; u64 rule identity (section 7); u32 CRC-32 of the table |
| Table | 50 entries of 26 bytes: u32 offset, u32 summary length, u32 total length, u32 CRC-32 of the section, u8 state (0 absent, 1 sealed), u64 `sourcePrefix` (entries 0-23 use the v2 seal identity, entries 24-25 use 0, entries 26-49 keep the RAWL2 prefix), u8 step exponent k (a sealed flow entry's `price_step` is 2^k; 0 otherwise) |
| Sections | back to back in table order, starting right after the table |

| Entry | Content | Payload key |
| --- | --- | --- |
| 0-23 | `flow.rows` payload of hour h | (1m, hour start), 60 slots |
| 24 | `flow.rows` payload of the 1h chunk | (1h, day start), 24 slots |
| 25 | the day's 1d piece: a `flow.rows` payload with 1 slot | (1d, day start), 1 slot |
| 26-49 | `EEH1` lossless accepted-fill section of hour h | UTC hour start, 60 coverage minutes; bounded `EEP1` parts |

Coverage of a composed slot (a 1h slot from its 60 minutes, a 1d piece from its 24 hours): `complete` if all parts
are complete, `unrecorded` if all are unrecorded, otherwise `partial` (the FHE1 rule, MARKETDATA.md "Flow history").

- Validation on load: the header CRC; the table CRC; per entry, `state` 1 iff total length > 0, offset 0 iff empty,
  non-empty entries back to back from the end of the table, the section CRC; for a sealed flow entry (0-25) a summary
  length in `1..total`, k at most 48, the first summary-length bytes decode as a `flow.summary` payload and the whole
  section as a `flow.rows` payload of its key at step 2^k; for event and absent entries summary length 0 and
  k 0. Every sealed event section must decode as `EEH1` for its table hour, validating all part lengths,
  checksums, counts, ordering, coverage and ordinal continuity. Coverage does not restrict fill membership.
  The file ends at the last section.
  Any failure makes the whole file unreadable: its keys leave `sealed` and the day is rebuilt. Tests:
  `DayFileTableCorruptionIsRefused`, `DayFileTableRules`, `ExecutionEventTests`.
- The 16 MiB section cap applies to flow entries 0-25. Event sections 26-49 can exceed it because they contain
  individually bounded `EEP1` parts; the whole FLC file must fit its u32 offsets and lengths. Event validation
  retains at most one decoded part at a time. An empty-complete hour still has a sealed `EEH1` payload;
  an absent table entry has no payload and makes no coverage claim.
- Serving flow 1m and 1h: the section bytes are the payload (cut at the summary length for `flow.summary`), without
  decode or re-encode; field 8 is 2^k (0 for `flow.summary`).
- Serving the 16-day flow 1d chunk: assembled once from pieces, encoded and
  cached (`FlowChunkCodec.cpp::assembleDayChunk`):
  1. slot = (day - chunk start) / 1 day. A day with a sealed piece takes the piece's coverage status and bar. A day
     without a RAWL2 source is `unrecorded` only if it precedes the instrument's oldest RAWL2 day. A missing
     day after that floor may gain source data, so its 16-day chunk remains unsealed. Any present day without a
     sealed piece likewise leaves the chunk unsealed. This refusal is recomputed at startup.
  2. Grids in slot order of first use; a grid index per bar when there is more than one. The chunk's step is the
     largest piece step; bars of finer pieces are re-binned to it (section 4, Row step).
  3. Coverage runs from the slot statuses, equal neighbours merged.
  4. Encode with section 4 from scratch (the open deltas restart at the first bar).
- A flow hour section is written when the hour is sealed; entries 24 and 25 when all 24 hours are. Event sections
  can be written and read through `FlowDayFile`, but automatic event production and serving are not yet connected.
  An event section is a container of parts, not a single wire frame. The file is rewritten atomically
  (temp file, fsync, rename, directory fsync, as `atomicFile`,
  `servermodel/FlowStore.cpp`).
- Builder v2 writes `<date>.idgaps.json` beside each day. Version 2 of this rebuildable
  index records the RAWL2 prefix identity, first and last accepted trades and gaps between
  accepted runs in each hour. These bounds retain the sub-millisecond fraction. The index
  includes conflict minutes, nearest neighbour bounds, timing counters and pinned manifest
  hashes. For late duplicates it stores the accepting hours and their source identities,
  plus individual conflicts. Each entry has a 64-bit seal identity derived from its evidence
  and dependencies. Reuse requires a whole-document CRC, canonical encoding and agreement
  with the FLC table. The accepted journal execution list stays in memory.
- `<date>.flc.loc` is an optional, machine-specific position cache with its own whole-file CRC-32, bound to the
  checksummed day bytes. When a day depends on trade-fill files, the locator keeps a second
  copy of the distinct manifest pins. If the gap index is damaged, this copy can still block
  a downgrade or retry of a damaged pinned revision. It cannot authorize a fill or a seal.
  On a cached restart, acceptance rests on file size and mtime across the scan range and the
  seal-file prefix hash, not on a recomputed fingerprint. The saved boundary records are validated through RAWL2's
  ordinal/offset index. A missing or stale cache falls back to the canonical scan; it never makes a section servable.
- On macOS and Linux, rechecking a sealed hour can reuse its first RAWL2 cursor within one store instance.
  The first eligible file in current reader order must be the same superseded regular file that yielded that
  cursor. Its path, catalog header fields, device, inode, size and nanosecond mtime and ctime must still match.
  This evidence never enters `.flc.loc`. A hit skips the first block's CRC check for this probe, so corruption
  that leaves all metadata unchanged can escape detection until a real read, such as after restart.
- Flow sections are raw on disk: zstd 1 would shrink the measured flow files by 16-38% (section 12) but cost a
  decompression on every cold read. Event sections already contain independently compressed zstd parts.

## 6. In-memory FlowChunk

One decoded chunk is one allocation with per-field arrays, on the server and the client. `FlowBar` stays the
builder's working type (`flow/FlowBar.hpp:38-51`).

```cpp
struct FlowChunkKey { std::string instrument, channel; int64_t levelMs; uint64_t priceStep; int64_t startMs; };
struct CoverageRun { uint16_t fromSlot, toSlot; uint8_t status; };
struct FlowGrid { int64_t rowTickUnits, priceScale, baseScale, quoteScale; };
static_assert(sizeof(FlowGrid) == 32);
struct FlowRow { int64_t bidVol, askVol; uint32_t bidCount, askCount; };  // no offset, no padding
static_assert(sizeof(FlowRow) == 24 && alignof(FlowRow) == 8);

struct FlowChunk {                        // arrays are spans into one allocation, widest type first
    FlowChunkKey key; uint64_t epoch; uint16_t slots, bars; uint32_t rows;
    std::span<const FlowGrid> grids;
    std::span<const CoverageRun> coverage;
    std::span<const int64_t> open, high, low, close;          // price units, one per bar
    std::span<const int64_t> baseVol, quoteVol, buyVol, sellVol;
    std::span<const uint32_t> count;
    std::span<const uint32_t> rowBegin;                       // bars + 1; empty for flow.summary
    std::span<const uint16_t> slot;
    std::span<const uint8_t> grid;                            // empty when grids.size() == 1
    std::span<const FlowRow> row;                             // one per row
    std::span<const uint16_t> offset;                         // at key.priceStep
};
```

75 bytes per bar and 26 per row: a BTC 1m hour chunk (37.8 rows per bar on average) is about 63 KB. Rows stay
sparse: density is 0.75 for BTC 1m and 0.95-1.0 elsewhere (section 12); a dense layout would cost 22% more for
BTC 1m and save at most 8% elsewhere.

## 7. Seal, ownership, epoch

### Coinbase trade fills

The serving server reads Exchange sidecars from `trade-fill` beside the configured journal
directory. The default path is `/Volumes/T7/sentinel-data/trade-fill`. Only the server entry
point opts into a public Exchange worker. A standalone store reads local files only. An
offline test must opt into a fixture source explicitly. The root must be absolute and disjoint
from recordings, heatmap, rollup and flow stores.

The worker accepts newly detected gaps, prioritizes recent exchange times and shares the
two-request-per-second budget. A later submission can run while an earlier retry waits.
The normal store pass resubmits outstanding work for hourly retry and catch-up. The server
cancels waits and joins the worker at shutdown.

`trade_fill_backfill` is an explicit CMake target excluded from the default build. It consumes
`products[product].gap_list` from `flow_idgap_audit`. It never opens the recording paths in that report.
The server uses the same validation and publication code in process.

```sh
trade_fill_backfill --audit audit.json --output "$PWD/scratch" --fixtures replies.jsonl
```

Each archive line supplies `product`, inclusive missing-ID pair `gap`, exact `url`, HTTP `status`,
`cb_after`, raw string `body` and optionally `fetched_ms` (otherwise the archive's modification time).
Replay selects only listed gaps and requires the matching URL in page order. Fixture catalogs require
explicit `Source::Fixture` on read. To query the public Exchange API for the entire supplied audit,
replace `--fixtures replies.jsonl` with `--public` and use a separate output directory. Requests use no
credentials, start at most twice per second and prioritize the newest gaps. The JSON report counts
filled, gone and open IDs. Exit 0 means covered, 2 means gaps remain open and 1 indicates a tool error.

Each validated fetch writes `coinbase/<product>/<a>-<b>.r<N>.jsonl` below the output root. The bounds
`a` and `b` must match at UTC millisecond and binary64 precision. The tool flips maker to aggressor
side once and admits only interior trades. Each page descends strictly, its `CB-AFTER` equals its last ID
and the next request uses that cursor. A skipped ID, even across pages, stays open until two bracketed
observations at least ten minutes apart omit it. The second pins the first manifest. The origin, tool
version, bounds, request cursors, times, raw pages, `backfilled` trades and inclusive `gone` ID ranges
are covered by the JSONL SHA-256 in the matching `.manifest.json`. The writer syncs and publishes each
file exclusively, manifest last.

The catalog revalidates the evidence and chooses the highest valid numeric revision per pair. A required
manifest hash that cannot be verified fails the read. Across pairs, an observed fill overrides a gone
record and conflicting payloads stay open. Repeating a pass reuses covered ranges. A missing bound,
transport failure, HTTP 429 or server error retries after 30 seconds, 2 minutes and 10 minutes. Remaining
open gaps can be resubmitted on a later pass. A verified endpoint contradicts an earlier
gone record for that ID. That endpoint is evidence only. The ID stays open until a verified
interior fill or accepted journal copy resolves it.

### Seal rule

A sealed bar uses the canonical RAWL2 scan and the validated, pinned Coinbase sidecars. History
serves only sealed bars. Live bars, closing and live-final ones included, are a provisional preview: they follow the
same rule on what live saw, but nothing requires them to equal the sealed bar.

| Term | Definition |
| --- | --- |
| RAWL2 order | `JournalReader` order: files by (`run_started_system_ns`, run id, segment) (`roller/JournalReader.cpp:49,89`), records in file order |
| Canonical hour scan of hour h | read RAWL2 in that order from the first durable record with receive time >= h - 60 s, with a fresh `JournalFeed` (its trade-id window fills during the lead-in), until the first record with M >= h + 1 h + W |
| Watermark M(R) | the maximum receive time (`systemNs / 10^6`) over every record from the scan start through record R, all record kinds, R included |
| Journal membership | a trade of record R belongs to 1m bar `[s, s + 60 s)` iff its exchange time is in the bar and `M(R) < s + 60 s + W`; equality excludes |
| W | **300 s** (`flow.seal_window_ms`, written in the day file header) |

- The first pass computes accepted runs and gaps before any v2 publication. A missing ID
  touches every minute between its bounding trades, inclusive. A minute needs an accepted
  trade strictly before its start and another at or after its exclusive end for
  `complete`. Trades can share a timestamp, so a print at exactly the minute start
  cannot establish the left edge by itself. Empty hours and midnight
  can use the nearest contiguous indexed hours on either side. Unbounded edges, unresolved
  gaps, conflicting duplicates, ID resets over 100,000, time inversions over one second,
  arithmetic overflow and builder rejection leave the affected minutes `partial`.
  A reconnect with continuous IDs needs no repair. Recording boundaries keep `unrecorded`.
- The canonical result contains unique executions ordered by ascending numeric trade ID,
  the 60 minute statuses and the revision. Both hour aggregation and one-second replay
  consume that result. Each journal ID counts once at its exchange time. Only verified
  interior fills absent from all accepted runs can add executions. A disagreement between
  an accepted copy and a backfilled trade preserves the journal copy and marks both minutes
  partial, including across hours. A late copy arriving in a later hour is compared there.
  For duplicates without a fill record the worker compares the original journal fields,
  including the exact timestamp. It uses available trades or indexed bounds first, then
  groups unresolved IDs by accepting hour for a single scan of each required source.
  A change to either journal prefix invalidates the saved comparison.
- Product, ID, price, quantity and aggressor must agree. For a late-only WS copy the REST
  timestamp may be exactly one microsecond later in the same second. In that case the REST
  print counts once and `timing_differences` records the discrepancy. A bracket endpoint
  alone may differ by exactly one positive microsecond within the same millisecond. The
  journal time remains authoritative and `endpoint_timing_differences` records that case.
  Both checks use original UTC fractional digits in memory. The gap index retains sparse
  comparison outcomes so identical reconnect snapshots in later hours keep the original
  decision. If two WS copies disagree, including when one matches REST exactly and the
  other differs by one microsecond, the affected gap remains partial. An accepted journal
  print and a backfilled print must agree exactly.
- Changed inputs invalidate dependent hours. The worker rechecks inputs before publication.
  An unreadable or changed required pin makes dependent hours partial, even when an older
  revision validates. A new right bound can change coverage while leaving the admitted
  executions unchanged. The worker then re-encodes the section with its new coverage
  and reuses the prior payload data without replaying its trades. While a day grows,
  the worker withholds changed hours during composition and keeps unaffected hours
  available up to the atomic day replacement. A timed priority refresh reuses each
  unpublished hour's prepass after checking the original source and catalogue.
  A catalogue change during the check temporarily withholds sealed sections. After a
  stable check the worker can release unchanged sections without replay. Corrupt sections
  still require a rebuild.
- One-second requests reuse at most two sealed hour tapes with up to 500,000 executions
  each. Reuse checks the admission revision, seal identity and file witnesses from
  warmup through the terminal seal block. A changed file forces a fresh canonical scan.
  The worker drops replies built against a revision it has since withdrawn.
  If gap submission is enabled and the chunk service could not start, the server refuses
  second history with a terminal configuration error.
- Trades that miss their bar are counted (header, `sentinel_flow_late_trades_total`) and stay in RAWL2.
- Receive-time regressions (a record below M of its predecessor) are a diagnostic only: counted in the header and
  `sentinel_flow_receive_regressions_total`. They change neither coverage nor content.
- 1h and 1d bars are `flow::composeFlowBars` (`flow/FlowCompose.cpp:11-95`) of sealed 1m bars only, at the step
  section 4 gives them.

**Live.** The roller supplies each applied record’s receive maximum with the trade handoff.
The model records pending accepted-ID gaps. Reconnect snapshots have ten seconds of receive
time to close a gap. A transport loss immediately marks the disconnect interval lossy until
an accepted successor proves continuity or the missing IDs resolve. Provisional coverage
remains trusted for quiet observed minutes. Each loss or recovery advances the revision of
the affected minute and all retained seconds in it, including bars already closed.
Coarse live bars inherit incomplete sealed minutes, even when those minutes contain no
trades. A coverage-only correction advances the mixed bar's revision.
After an epoch change clears decoded days, the worker republishes still-valid retained
days to the model after verifying their section identities and checksums. This keeps
sealed hours available to forming bars after the model has pruned their live minutes.
The model keeps M per product, counts and drops a trade whose bar's seal
point is at or below M, and marks a bar final when M reaches the seal point. With one run and a monotone clock this
gives the sealed bar; after a clock step back, a capture restart or a retracted suffix it may not. When the store
seals an hour, the server compares each live-final 1m bar it still holds with the sealed bar (both are in the same
process): it compares the summary exactly and the rows re-binned by absolute row to the coarser of the two steps;
low row, offsets and maximum row volume are not compared directly; ticks not related by a power of two count as a mismatch.
A chunk can coarsen an otherwise equal minute because another minute in its hour is wide (section 4); that alone
must not increment `sentinel_flow_live_seal_mismatch_total{instrument}`. Summary or normalized-row differences
still count. The client replaces live bars with the sealed chunk in any case (section 8).

Fixtures (step 3 acceptance):
- Determinism: the same RAWL2 built in one pass, hour by hour and in reverse order gives identical bytes, including
  an archive with a backward clock step inside a run and a reordered, non-overlapping run (a restart after a clock
  step back whose run sorts earlier).
- Live: on archives without regressions the live finals equal the sealed bars after both are normalized to their
  common row step (trade in the record that first reaches the seal point; seal point in the next hourly file;
  reconnect snapshots resending trades after the seal point). The unit test
  `ChunkRowStepDoesNotCountAsLiveSealMismatch` covers an hour whose wide minute coarsens a narrower minute in the
  sealed chunk. On the reordered-run archive live may differ; the mismatch counter counts each differing bar.
- Replay: after several sealed hours inside the retention window, a 1m, 5m and 1h subscription replays only the
  buckets of unsealed hours (the barrier counts them); a 1d subscription replays its forming bucket.
- Coarse live composition: that forming 1d bucket, after the sealed hours have been pruned from live, equals the
  composition of those sealed hours and the retained live minutes; an hour neither sealed nor retained makes the
  bucket's coverage `building`.
- Rule change: a server started with a changed rule identity for one instrument (its big-trade floor) serves no
  old-rule day of it (nor `not_modified` for one) under its new epoch, rebuilds every day of it, and resumes after
  a crash mid-way with a new epoch; every other instrument keeps its epoch and serves throughout.

Why W = 300 s: across 48 days of AVAX, DOGE, PEPE and FARTCOIN, 15 s excluded 476 trades present in FLD1 and 60 s
still excluded 302. The latest arrived 272 s after its bar ended. Most came from Coinbase resends after reconnects;
others reflect publication delay (PEPE 2026-10-13 01:15 was about 59.5 s late). Five-minute sealing does not leave a
history gap because live retains the forming hours for six hours. BTC, ETH and SOL still need the all-days check.

The legacy FLD1 minute builder retains its run-level receive tail during migration.
The FLC1 builder and FHE1 second replay use the per-minute seal above.

### Ownership

Coarse live subscriptions require an adopted sealed-hour set for the instrument.
The session queues its `chunk_availability` push before adopting that set. With
no availability interest, or while a new interest's first push is pending,
`flow_live_subscribe` is refused with the requested `sub`, context
`flow_live_subscribe` and message `flow availability not ready`. Removing and
re-adding the interest creates a new state subject to the same requirement.
Removing an availability interest while its coarse live view remains subscribed
leaves the view's last adopted sealed set unchanged, with no further availability
updates: hours sealed later remain live-owned within the retention window, while
their content is still composed from disk. Today's GUI unsubscribes the flow view
before removing its availability interest.
One-second subscriptions do not require availability.

- History serves every sealed chunk, whether or not earlier hours are sealed. Availability lists the sealed runs.
- `live_from_ms` = UTC hour of (receive watermark - 60 s) - 6 h, today's retention bound
  (`servermodel/ServerDataModel.cpp:1152-1159`). Live keeps every 1m bucket at or after it and drops a bucket only
  when its hour is sealed on disk or it falls before `live_from_ms`.
- Live serves a bucket of a subscribed timeframe only while it intersects `[live_from_ms, now]` and has at least
  one 1m constituent whose hour is not sealed. A bucket whose minutes are all sealed comes from chunks only; live
  sends nothing more for it. Sealed means listed in the last availability the session was sent, so every bucket
  live leaves out is one the client can fetch. `live_from_ms` decides only retention and which buckets live
  serves, never where a bucket's content comes from. A bucket that live serves is composed per constituent 1m
  interval: the sealed bar where the hour is sealed; else the retained live bar; else nothing, and the bucket's
  coverage says `building` for that interval. So a forming 1d bucket takes its sealed hours from the store even
  when they are inside the retention window and live has already pruned them.
- The client draws a bucket from a held sealed chunk when it has one; else from live; else it is `building` (inside
  the recorded range) or `unrecorded`. Ownership never moves back into live: an unsealed hour before `live_from_ms`
  (a failed build, a store more than 6 h behind, newest-first recovery) stays `building` until it is sealed.
- A file that fails validation leaves `sealed` (its keys answer `unavailable`) and is rebuilt. A rebuild from the
  same RAWL2 gives the same bytes, so held copies stay valid.

### Epoch

An epoch names the rules and archive state behind sealed bytes, per instrument and domain: `flow:<instrument_id>`
(the instrument's `.flc` files: `flow.summary`, `flow.rows`, `trades.big`), and from step 4
`book.near:<instrument_id>` and `book.deep:<instrument_id>`. A rule change or repair for one instrument moves only
its epoch; every other instrument keeps its epoch, byte cache and held chunks.

- Rule identity, per instrument = FNV-1a 64 of every rule and config value that can change its sealed bytes:
  builder rule version, W, scale rule version, its big-trade floor, payload versions, and any later one. Each day
  file header records the identity it was built under. `FlowEpoch.cpp::ruleIdentity` serializes the current
  tuple as little-endian u8 builder version, u32 W, u8 scale version, u64 big-trade floor, then u16 payload
  versions for summary, rows and big trades, in that order.
- The corrected journal grid fallback needs no rule-identity change: a day whose grid differs passes through
  `FlowChunkStore::transition()`, and the archive audit's 12 sealed no-HMC2 days remain byte-equal.
- Coinbase sequence validation in journal replay (`SequenceContinuity`, `JournalFeed::tradeEntry`) needs no
  rule-identity change either. It decides recorded input differently from the replay before it only for a
  direct (v1) frame whose sequence is missing or above 2^53, or a sealed-hour scan that has to prime because no
  sequenced frame, transport-up or new run lies between its warm-up start and the hour; routed v2 streams keep
  the old rules. A read-only scan of the archive on 2026-12-15 covered every RAWL2 file last modified before
  14:05 UTC that day: 12,764 of 12,785 files, all 7 products, hours 2026-09-30 00h to 2026-12-15 13h UTC,
  542,504,230 v1 and 14,133,747 v2 frames. It skipped the 21 files modified in the 2 hours before it ran, the
  14h, 15h and 16h files of each product; 14 of them had already rotated closed. It found 0 such frames, 0 v1
  sequence gaps, duplicates or regressions in 542,501,867 transitions, every one of the 2,363 v1 connections
  with a frame starting at a snapshot with sequence 0, and 0 of 12,422 hour scans that would prime. That scan
  predates the checks below and its results are not reused: acceptance rescans the whole frozen file set.
- The remaining interval is checked in this order. (1) Deploy: stopping the old server stops the old builder
  and fixes the inputs it sealed from; the recorder keeps writing. (2) Freeze the file set: the RAWL2 files that
  exist at the stop (`scan.py inventory --live-margin 0` right after it). Later files are not needed to qualify
  the old builder. Once every frozen file has closed, refresh their sizes (`scan.py inventory --live-margin 0
  --frozen`) and link them for the verifier (`scan.py freeze DIR`). (3) Integrity is the production verifier's
  job: `SENTINEL_LOG_DIR=<scratch> sentinel-capture --verify DIR`. The only failures it may report are the runs
  interrupted by the 2026-12-15 17:20 UTC power cut (the run's last file is a 17h file and the interruption is
  its only failure) and each product's newest run while it is open. (4) Sequences: a fresh `scan.py run` over the
  whole frozen set into a new results directory (no earlier result is reused), then `aggregate.py --verify-dir`
  and `entryscan.py --verify-dir` for the 7 products. The scanner reads runs in production order (run start, run
  id, segment); after a file without its closing index the next segment starts fresh, as replay does. (5)
  Acceptance needs all of: 0 direct decision differences, 0 hour scans that would prime, no verifier failure
  outside the allowed set, and for every run a scanner frame count equal to the verifier's, which proves the
  scanner read what production read. A file without its closing index counts as read only when a later file of
  its product exists and only a torn tail follows its last block (the torn tail of
  [RAW_CAPTURE.md](RAW_CAPTURE.md)); a product's newest file needs its index. This covers the 17h power-cut
  files while they lack an index. Under both builders an hour scan that reads past the end of such a file fails
  as damaged, and one that reads only its prefix (the 16h seal window) reads blocks the scan covered. Zero on
  all checks: the rule identity holds. Any difference: the owner decides whether to force a rebuild of the
  affected sections. Advancing the epoch alone does not force recomputation, because reuse accepts a file
  whose rule identity, grid and source fingerprint match; that mechanism would be designed then. Until the
  checks complete, the new server can serve and reuse sections sealed from the unverified interval; this order
  accepts that window.
  The scan scripts are kept with this change's review evidence, not in the repository.
- epoch = FNV-1a 64 of (domain name, rule identity, counter).
- `<flow_root>/<venue>/<symbol>/epoch` holds the instrument's u64 counter, u64 rule identity, u32 count of pending
  days, i64 day starts, u32 CRC-32; it is always replaced atomically (temp file, fsync, rename, directory fsync).
- Triggers, each for one instrument:
  - at startup, its current rule identity differs from its file's: every day of it is affected, with every 1h, 1d
    and `trades.big` chunk derived from it;
  - a rebuild finds a sealed section whose new source fingerprint differs from its table entry (RAWL2 changed under
    it): that day;
  - the owner-approved RAWL2 repair procedure: the days it names. A historical arrival before the oldest
    recorded RAWL2 day is a repair and must use this transition; ordinary 16-day serving refuses unrecorded
    slots after the oldest source day. Cached negative source claims are rechecked before `not_modified`.
- A day is served only when it is not pending and its file header carries the current rule identity, so an
  old-rule section is never served, or confirmed through `not_modified`, under the new identity, even if the
  pending list were lost.

Transition of one instrument, in this order:

| Step | Action | Crash after this step |
| --- | --- | --- |
| 1 | Fence the affected days in memory: their keys leave `sealed`, requests get `unavailable`, their byte-cache entries are dropped, and replies for them still in the history pool are rechecked before admission. A fenced key gets `unavailable`; a key already rebuilt under a new epoch gets one retry and a current reply. Frames already queued on a socket carry the old bytes with the old epoch, a consistent pair. | nothing durable changed; the next rescan finds the same mismatch and starts again |
| 2 | Write the epoch file: counter + 1, the current rule identity, pending = the affected days | restart reads the pending list: step 6 |
| 3 | Advertise the new epoch in the instrument's availability. The byte cache is keyed by epoch, so the instrument's other entries are dropped. | step 6 |
| 4 | Rebuild the pending days newest first and write their files. After each day, rewrite the epoch file without it and unfence it; a 16-day chunk is unfenced when all its days are. | step 6 |
| 5 | The pending list is empty | done |
| 6 (restart with pending days) | keep those days fenced, counter + 1 (a new epoch again), continue at step 4 | |

- New bytes are never served under the old epoch (the counter moves at step 2, before any new file exists), and old
  bytes of affected days are never served under the new epoch (fenced until rebuilt, and refused by the rule
  identity check). Production: `FlowEpoch.*` (`EpochState`, `startupTransition`, `servable`); tests `RuleChangeFencesEveryOldRuleDay`,
  `EpochDomainIsPerInstrument`.
- A missing or unreadable epoch file is recreated with counter = current Unix time in ms (far above any earlier
  counter) and every day of the instrument pending: no day is served before its table fingerprints are checked
  against RAWL2.
- A day file lost while RAWL2 is intact is rebuilt to the same bytes; no transition is needed.
- Clients: every frame carries its epoch, availability the instrument's current one per channel. A held sealed
  chunk whose epoch differs stays drawn while it is revalidated (`have_hash` with its content hash, sent when the
  chunk is next wanted): `not_modified` gives it the current epoch, a chunk replaces it, and only `unavailable` (or
  its key leaving `sealed`) hides it, until its key is sealed again. Fenced days of the moved instrument therefore
  hide until rebuilt; nothing of another instrument does.
- A lost day file together with changed RAWL2 is not detected (open item 8).
- Source identity inherits FLD1's path, size and modification-time rules; moving or restoring RAWL2 without preserving modification times changes the fingerprint and advances the affected epoch.

## 8. Live tail

`flow_live_subscribe`, `flow_bar` and `flow_live_unsubscribe` use the fields in MARKETDATA.md "Live
flow bars": revision as envelope metadata, higher revision wins, at equal revision `complete` wins.

1. Replay: on an admitted coarse subscribe the server sends `flow_bar` for every bucket live serves (section 7 Ownership: it
   intersects `[live_from_ms, now]` and has a minute of an unsealed hour), oldest first,
   then one barrier:
   `{"type":"flow_live_ready","sub":<u64>,"live_from_ms":<i64>,"buckets":<count>}`. Each FLB1 carries its own grid,
   so a replay across midnight needs nothing new.
2. Admission: replay frames go through the session's normal write queue, at most 1 MiB of replay bytes queued at a
   time per subscription; the next frame is admitted when queued replay bytes drop below that. One frame is at most
   one FLB1 bar (at most 65,535 rows, about 1.6 MB of base64), so a frame always fits the 16 MiB queue. Updates to
   the series during the replay are coalesced per bucket (newest revision) and sent after the barrier. The
   normal slow-client disconnect policy applies.
3. Correlation is the JSON `sub`. Re-subscribe replaces; unsubscribe or disconnect cancels the replay and discards
   queued frames. A refused subscribe (`error`, context `flow_live_subscribe`) is retried with exponential
   100 ms..5 s backoff.
4. A new subscription or connection resets revisions: at subscribe the client drops its live buckets of the series
   and rebuilds them from the replay.
5. The client replaces a live bucket with the sealed chunk once it holds one covering it, whatever the live
   bucket's revision or finality.
6. 1 s subscriptions send the newest retained RAM bucket. FHE1 supplies bounded second
   history. A `flow_second_revision` notice invalidates earlier one-second replies and causes
   a refetch of the visible window, including retained seconds. See
   [MARKETDATA.md](MARKETDATA.md#flow-history).

## 9. Client fetch

| Rule | Value |
| --- | --- |
| Wanted range | the viewport plus padding: 2 screens on each side, 4 toward the pan direction (sign of the last pan) |
| Requests | only keys inside `sealed` runs beyond the verified negative prefix; never the live edge or the future; no edge throttles |
| Rounding | out to whole chunks of the level in use |
| Padding cap | 32 MiB of estimated bytes per chart (section 12 sizes; the decoded size once fetched); visible chunks are never capped |
| Level | the coarsest stored level dividing the timeframe; finer levels where a coarser chunk is not sealed (as `tiles::chunksFor`, `heatmap/HeatmapTiles.hpp:72`) |
| Channel | `flow.summary` for candles, volume, CVD and the footer; `flow.rows` for footprint, TPO and VP |
| Order | visible chunks newest first, then the pan side, then the other side |
| In flight | at most 8 chunks and 8 MiB of estimated bytes across all charts |
| Cache | one byte-budgeted LRU of decoded FlowChunks for all charts, 256 MiB to start; wanted keys are never evicted; survives timeframe and symbol switches |
| Draw | the viewport only |

Composition uses the coarsest dividing level whose body is readable in the cache for each span.
An advertised coarse chunk with an outstanding body leaves resident finer chunks in use until it arrives;
selected coarse and finer spans never overlap. Fetch requests still use the advertised coarsest level.
Without readable coverage (or a live preview), the bucket remains `building`.

Retry, busy backoff, deadlines and reconnect follow the heatmap fetcher (MARKETDATA.md "Process-wide chunk fetching").

Composition treats the negative prefix as coverage metadata, without fabricating cache bodies or
zero-trade bars. Wholly covered buckets are `unrecorded`; disjoint recorded and unrecorded
constituents yield `partial`. Any unknown remainder stays `building`. Resolved coverage takes
ownership from live previews. Proof changes invalidate the running CVD prefix even when the cache
is empty, and reconnect requires fresh availability before reusing a proof.

The footprint shows “no trade data recorded” for an unrecorded window and a loading message
while coverage is building. For sealed partial coverage, it draws available bars without a
message. An empty partial bucket retains its partial status and also shows no message.
A server restart alone does not imply a capture gap: continuous
RAWL2 recovers from building to sealed; distinct capture runs are classified by canonical replay.

## 10. Rebuild and migration

The move to builder version 2 puts every v1 day into the epoch’s pending list. Pending
days are unavailable until rebuilt. A background bounds pass precedes publication, then
the worker prioritizes the live retention interval and builds older days newest first.
A restart with unfinished days advances the epoch and resumes with validated inputs.
Unchanged inputs reuse the existing files. The legacy FLD1 endpoint remains available.

## 11. What stays as is

The RAWL2 recording format, Coinbase book, 300-second seal, recorder grid, quote scale
of 10^8, live FLB1 bodies, chart indicators and EEH1 execution-event admission retain
their existing contracts. Bubbles keep their own lateness rule.

## 12. Measurements

Run 2026-11-22 on `/Volumes/T7/sentinel-data` (read-only): `flow_history_bench --lateness <raw-l2> <symbol>
<days...>` and `flow_history_bench --columnar <hmc2-flow> <symbol> <days...>`.
The columnar benchmark now uses the production codecs and tests above; the historical Fixed/Varint
measurement variants have been removed. The tables below retain the original measurements.

### Lateness

A preliminary four-day transit-distribution scan, not the canonical hour scan and not seal-conformance evidence: one continuous
`JournalFeed` for the day, deduplicating and ordering as the store builder does. It starts at the last journal file
opened at least an hour before the day (one to two hours of lead-in; two on these days) and stops when the running
maximum receive time is an hour past the day. All four scans are complete: no damage, no file-order regression.
"After bar end" = receive time - end of the trade's 1m bar; exclusions use the running maximum M.

| Day | Trades | Receive - exchange p50 / p99 / p99.9 / max, min | After bar end: 0-100 ms / 0.1-1 s / 1-5 s / >= 5 s | After bar end p99.9 / max (by M) | Excluded at 15 s / 60 s (historical candidate windows) | Regressions | Reconnects |
| --- | --- | --- | --- | --- | --- | --- | --- |
| BTC 2026-11-19 | 1,894,339 | 67 / 393 / 868 / 12,942, -139 ms | 2,021 / 399 / 0 / 0 | 20 / 456 ms | 0 / 0 | 0 | 3 |
| BTC 2026-11-20 | 2,478,362 | 66 / 889 / 2,404 / 4,215, -58 ms | 2,159 / 698 / 1 / 0 | 7 / 1,278 ms | 0 / 0 | 0 | 8 |
| BTC 2026-11-21 | 1,695,851 | 50 / 258 / 742 / 3,345, -116 ms | 1,539 / 136 / 0 / 0 | -1 / 142 ms | 0 / 0 | 1 (6 ms) | 4 |
| ETH 2026-11-20 | 434,248 | 57 / 952 / 1,579 / 3,066, -58 ms | 320 / 180 / 0 / 0 | 17 / 880 ms | 0 / 0 | 0 | 8 |

- 99.8% of trades arrived before their bar ended. The one trade more than 1 s late (1,278 ms) came in a reconnect
  snapshot frame.
- The 6 ms regression on BTC 2026-11-21 moves no trade.
- Negative receive - exchange is clock offset between Coinbase and the capture host.
- Scan cost: 54-69 s per day.

### Sizes

"Spec" = the section 4 `flow.rows` payload, "summary" = its `flow.summary` prefix, both exactly as specified.
"Varint" (no deltas) and "fixed" (fixed width, the in-memory image) are measurement variants of the same fields.
FLB1 = today's FLB1 frames plus their 24-byte FLD1 index entries. Every chunk is compressed on its own. Every hour
present in FLD1 is taken as sealed and complete; `trades.big` is not measured. Bytes per 1m bar in brackets.

1m level, the 24 hour chunks of one day:

| Day | FLB1 | FLB1 no notables | Fixed | Varint | Spec | Spec zstd 1 / 3 | Summary |
| --- | --- | --- | --- | --- | --- | --- | --- |
| BTC 2026-11-20 (busy) | 2,179,776 (1,514) | 1,454,016 | 3,201,472 | 1,153,517 | 1,129,795 (785) | 830,431 / 819,264 | 45,217 (31.4) |
| BTC 2026-10-22 (median) | 1,429,529 (993) | 703,769 | 1,351,156 | 463,280 | 449,056 (312) | 353,036 / 352,379 | 43,781 (30.4) |
| ETH 2026-11-20 | 1,250,098 (868) | 535,858 | 712,128 | 316,098 | 306,579 (213) | 261,096 / 261,130 | 44,645 (31.0) |
| SOL 2026-11-20 | 1,196,490 (831) | 482,250 | 599,418 | 261,653 | 255,917 (178) | 215,181 / 215,205 | 43,256 (30.0) |
| PEPE 2026-10-13 (1,150 bars) | 477,597 (415) | 216,578 | 123,200 | 46,559 | 41,983 (37) | 27,692 / 27,305 | 27,021 (23.5) |

Day file (section 5: header and 50-entry table, 24 hour sections, the 1h section, the 1d piece):

| Day | FLD1 | `.flc` | of which header + table / 1h / 1d piece | Read: FLD1 decode / `.flc` parse + decode 24 hours |
| --- | --- | --- | --- | --- |
| BTC busy | 2,179,873 | 1,400,126 (1.6x smaller) | 1,398 / 206,439 / 62,494 | 4.9 / 4.0 ms |
| BTC median | 1,429,626 | 587,970 (2.4x) | 1,398 / 99,067 / 38,449 | 1.5 / 1.8 ms |
| ETH | 1,250,195 | 365,679 (3.4x) | 1,398 / 43,946 / 13,756 | 1.1 / 1.0 ms |
| SOL | 1,196,587 | 304,823 (3.9x) | 1,398 / 37,357 / 10,151 | 1.0 / 0.9 ms |
| PEPE | 477,695 | 47,000 (10.2x) | 1,399 / 2,895 / 723 | 0.34 / 0.17 ms |

Serving a 1m or 1h chunk reads its section and needs no decode. The read column was measured before the table CRC,
the rule identity and the step bytes were added (62 bytes, included above) and before loading decoded every section; with the full section 5 validation
the BTC busy day takes 6.5 ms, once per file load.

1h and 1d levels, all FLD1 days (BTC 54, others 53):

| Chunk | BTC | ETH | SOL | PEPE |
| --- | --- | --- | --- | --- |
| 1h day chunk, average spec / zstd 1 | 107 / 91 KB | 27 / 24 KB | 28 / 24 KB | 3.1 / 2.8 KB |
| 1d 16-day chunk (16 days), spec / zstd 1 | 403-410 / 348-353 KB | 99-118 / 88-104 KB | 101-119 / 89-104 KB | 7.6-12.2 / 6.8-10.9 KB |
| Summary per bar, 1h / 1d | 37 / 43 B | 37 / 42 B | 34 / 42 B | 31 / 35 B |

All 54 BTC days: 1h chunks 5.8 MB spec (4.9 MB zstd 1); the four 1d chunks 1.57 MB. Every 16-day chunk assembled
from day pieces equals the direct encoding.

Codec threshold (zstd 1 shrinks by at least 10%): `flow.rows` 1m chunks 24/24 on every measured day (15-34% saved);
1h chunks 54/54 BTC, 53/53 ETH, 52/53 SOL, 50/53 PEPE (11-15% in total); 1d chunks 11-14%, except two PEPE chunks
at 9.0% and 9.8% (sent raw).
`flow.summary` almost never pays (BTC, ETH 0/24, SOL 1/24 per day; 1h and 1d 0 of all), except PEPE 1m (24/24,
21%). zstd 3 saves at most 1.3% more than level 1.

### Rows and offsets (all FLD1 days)

| Instrument, level | Row density (rows / (max offset + 1)): total, p10, p50 | Widest offset range (day) | int16 headroom |
| --- | --- | --- | --- |
| BTC 1m | 0.755, 0.47, 0.74 | 1,408 (2026-11-13) | 23x |
| BTC 1h | 0.952, 0.88, 0.96 | 2,911 (2026-11-21) | 11x |
| BTC 1d | 0.992, 0.98, 0.99 | 5,809 (2026-11-05) | 5.6x |
| ETH 1d | 1.000 | 1,162 (2026-11-05) | 28x |
| SOL 1d | 0.999 | 1,116 (2026-10-08) | 29x |
| PEPE 1d | 1.000 | 131 (2026-10-29) | 250x |

BTC 1m averages 37.8 rows per bar. Checks over every bar: spec round trip equals FLD1 without notables, low row =
`floorDiv(low, row_tick_units)`, native tick = row tick units / price scale, day files parse back equal; 0
mismatches. No 1d composition overflowed int16. u16 offsets (section 1) double the headroom: no measured bar
needs a step above 1.

### Big trades (from FLD1 notables)

Sweep-collapsed events at or above a floor, per day. Notables keep the top 8 per minute, so these are lower
bounds; "truncated" counts minutes whose eighth notable was at or above the floor. Proposed floors in bold
(about 50-500 events a day each; the owner decides, open item 2).

| Floor | BTC | ETH | SOL | PEPE |
| --- | --- | --- | --- | --- |
| $10,000 | 5,908 (22,255 truncated) | 3,334 | 1,020 | **51** (11) |
| $25,000 | 3,030 | 1,322 | **287** (170) | 15 |
| $50,000 | 1,567 | **344** (170) | 110 | 5.3 |
| $100,000 | **500** (324) | 98 | 40 | 1.4 |
| $250,000 | 98 | 23 | 8.6 | 0.08 |
| $1,000,000 | 7.3 | 1.2 | 0.4 | 0 |

Not measured: an event should take 15-20 bytes, so 500 a day is about 9 KB.

## 13. Open items

1. **Remaining all-days lateness.** The 2026-10-06 through 2026-11-22 run is complete for AVAX, DOGE, PEPE and
   FARTCOIN (48 days total). Before cutover, run BTC, ETH and SOL over their recorded days and check the 300 s
   window. The step 3 builder provides the canonical hour-scan conformance check.
2. **Big-trade floors** (owner decision: what bubbles show far back). Section 12 proposes floors.
3. **Days without a recorder grid.** Live holds early trades for the authoritative roller callback
   (4 MiB charged storage, 8,192 trades and 120 s per product); expiry or overflow is counted in
   `sentinel_flow_missing_grid_trades_total` and marks the minute incomplete. Sealed lookup still prefers
   the day's HMC2 near grid. Its journal fallback enters the journal through the roller's own cold entry
   (`JournalFeed::coldEntry`: same snapshot, same sequence decisions), then takes the first snapshot that
   replay delivers through next midnight plus the recorder's 2 s lateness tail. Bounded trade replays
   (1 s windows, the trade history query, sealed hours) start fresh at their warm-up record. Trade delivery
   depends only on the connection and the sequence predecessor, so a fresh feed decides like continuous replay
   after its first settling record (a sequenced frame or a transport-up; a receipt is not one).
   `JournalFeed::tradeEntry` checks that such a record is received before the window opens, and otherwise
   primes the feed from the latest one before the start, so every record received in the window is exact.
   Routed v2 days keep the base start (their rules are unchanged). Coverage comes from the same decisions.
   The normal Coinbase roller can scan farther while it has no grid (`Roller.cpp:660-661,715-716`);
   the fallback deliberately refuses that unbounded search. Within the accepted prefix it uses the same
   anchor and first usable snapshot; HMC2 remains authoritative even when its grid was found later.
   BTC's fixed $1/$5 rule derives
   exactly from product metadata without a snapshot. No usable deterministic grid is a build failure,
   retried with the same 60 s to 32 min exponential per-day backoff as other build failures.
   On macOS and Linux the minute builder can save a disposable journal fallback beside the day as
   `<date>.flb.grid`. It binds the symbol, date, grid, optional replay start and derivation rules to the
   ordered journal prefix through the first file after the midnight candidates. The prefix must be
   superseded and unchanged across a clean, sealed probe and replay contained within it. Reuse checks
   file identities and catalog headers again and rejects later files that alias the replay start.
   Missing, invalid or unwritable caches do not affect coverage or revisions. History reads and chunk
   builds can reuse this cache but never write it. The journal-only audit always derives independently.
   `flow_grid_check <raw-l2> <hmc2> <symbol> [<flc-root>]` audits fallback equality read-only; the optional
   FLC root also checks sealed days without HMC2. Non-BTC days with no usable snapshot inside that bounded prefix remain
   unavailable pending an owner decision; no trade-price grid is invented.
4. **Server memory** (plan question 5): profile the ~877 MB before step 3 adds the sealed-frame cache.
5. **Startup gap.** After a restart live holds only buckets since its first live trade; earlier unsealed hours are
   `building` until sealed. Startup replay of the open hour (plan step 6) closes it.
6. **Live message format.** `flow_bar` stays JSON with FLB1 (rows always included). A summary-only live level of
   detail, binary live frames and dropping FLB1 notables when `trades.big` ships belong to the live rework.
7. **Heatmap on SCK1 (step 4).** The mapping in section 3 is fixed. Not settled, because it needs the step 4 code:
   which HMC2 repair tools run the section 7 epoch transition for `book.*` (today they delete rollup files,
   MARKETDATA.md "Changed content"), and the exact `book.*` kind 2 payload layout.
8. **Lost day file and changed RAWL2 together.** The epoch cannot see it (the old fingerprint is gone). RAWL2 is
   append-only and rewritten only by owner-approved repairs, which bump the epoch; an unannounced change of RAWL2
   bytes is outside the model.
9. **1w and other multi-day timeframes.** They mix grids, and `composeFlowBars` refuses that. They need a
   mixed-grid rule (common price scale, output row tick, base-scale conversion), not specified here.
10. **Kalshi.** Tick bands, not one tick; the flow row grid is defined only for one recorder tick.
11. **Coarser rows on request.** Section 4 uses `price_step` > 1 only for bars too wide for u16 offsets. Requesting
    or prebuilding coarser rows (a zoomed-out level of detail) is not specified.
12. **Whole-file rewrite each hour.** Sealing an hour rewrites the whole `.flc` file (section 5): about 17 MB of
    writes a day for the busiest measured instrument (24 rewrites of a file that grows to 1.4 MB, section 12), fine
    for today's instruments. If the instrument count grows a lot (Kalshi, item 10), switch to an append-only hour
    log compacted into the day file at UTC midnight.
