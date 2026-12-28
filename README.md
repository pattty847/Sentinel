# Sentinel

An order-flow terminal for Coinbase spot. It records the level 2 order book and the trade tape.
It draws resting orders as a heatmap on the GPU, with trades laid over it. C++20 and Qt 6.

![Sentinel on BTC-USD, 1h: a week of daily TPO profiles over the order book heatmap, with volume, order flow and CVD panes and the Order Book dock](https://raw.githubusercontent.com/pattty847/pattty847/d9809aa0213caac9306585b0b210049adeaf57e5/docs/imgs/sentinel-tpo-heatmap.png)

BTC-USD on the 1h, December 2026. Daily TPO profiles over the order book heatmap; brightness is
resting size. [Inside one candle](https://lolcopeharder.com/work/sentinel/inside-a-candle)
replays a single candle from the recording.

## Want it?

Paste this into Claude Code, Codex or Cursor, from an empty directory:

```text
Set up Sentinel on this machine. Read
https://raw.githubusercontent.com/pattty847/Sentinel/main/docs/AGENT_SETUP.md
and follow it exactly. If a step fails, stop and tell me. Do not guess.
```

On a Mac it checks the machine, builds, and starts the recorder, server and client on BTC-USD.
Coinbase market data needs no account and no API key. On Windows or Linux, build by hand.

## Build from source

Every platform, step by step: [docs/BUILD.md](docs/BUILD.md).

## What to know first

- Alpha. I run it every day on one Mac. Windows has build presets; Linux builds in CI.
- Paper trading only. It sends no real orders.
- One venue: Coinbase spot.
- You build from source. There is no current packaged desktop release.
- The heatmap has no history on day one. It records from the moment you start it.

## How it works

```
Coinbase ──> sentinel-capture ──> journal on disk ──> sentinel-server ──> sentinel-gui ──> GPU
```

Capture writes every frame to a checksummed journal. That journal is the server's live source,
so the live heatmap and the recorded heatmap are built from the same frames. A stretch it could
not record is stored as a gap, not filled in. Every hour the server rolls the last hour again
and compares it with what it recorded live.

Measured over a week in October 2026 on a Mac mini M4 with seven products: capture used about
4 % of one core, the server about 5 %, and the journal grew by 0.98 GB a day.

More in [docs/](docs/README.md): [architecture](docs/ARCHITECTURE.md),
[capture](docs/RAW_CAPTURE.md), [configuration](docs/CONFIG.md), [agent API](docs/AGENT_API.md).

## Tests

```bash
ctest --test-dir build/mac-clang --output-on-failure -j 4
```

See [tests/README.md](tests/README.md).

## Contributing

[CONTRIBUTING.md](CONTRIBUTING.md). Coding agents start at [AGENTS.md](AGENTS.md).

[AGPL-3.0](LICENSE)
