# Set up Sentinel with a coding agent

Paste everything below the line into your coding agent, from an empty directory. Or give the
agent this file's address, as the [README](../README.md#want-it) does.

The commands are for a Mac that has never had Sentinel on it. On Windows or Linux the agent
stops and points you to [BUILD.md](BUILD.md).

---

You are setting up Sentinel (https://github.com/pattty847/Sentinel) on this Mac: an order-flow
terminal with three processes. `sentinel-capture` records Coinbase market data to a journal on
disk. `sentinel-server` reads that journal and serves it. `sentinel-gui` draws it. The goal is
all three running on BTC-USD with a live chart. Public market data needs no account and no key.

## Rules

1. Use only the commands in this prompt. If you need a flag that is not here, look for it in the
   repository's `README.md`, `docs/BUILD.md`, `docs/RAW_CAPTURE.md` or `docs/CONFIG.md`. If it
   is not there, stop and say so.
2. Do not probe `sentinel-server` or `sentinel-gui` with `--help`, `-h` or any flag you are not
   sure of. Some builds do not parse those flags and start the program instead. Start the
   server with no arguments, as step 5 shows.
3. When a step fails, stop. Report the command, its exit status and the one or two lines that
   state the error. Do not paste whole logs. Do not retry with different flags. Do not skip ahead.
4. Never overwrite and never reuse. If anything this prompt creates already exists, stop and ask.
5. Do not edit any tracked file. Local configuration goes in `config/.server_config.yaml`,
   whose keys take precedence over the tracked `config/server_config.yaml`.
6. Do not change `bind_address` or any port. Everything listens on 127.0.0.1.
7. No credentials are needed. Do not create, request or look for a Coinbase key. The TLS key
   that step 4 creates stays on this machine: do not print it, copy it or commit it.
8. Do not use `sudo`. If a command asks for a password, stop and tell the user.
9. Do not edit the user's shell profile. Do not commit anything.
10. Do not use `kill -9` on a Sentinel process.
11. Out of scope: demo or replay modes, a launchd service, monitoring, paper trading and the
    Python backends. Do not set them up.

## 1. Pre-flight. Change nothing yet.

Report each line. Then continue only if every "must" passes.

- Must: `uname -s` prints `Darwin`. On any other system, stop and point the user to
  `docs/BUILD.md` in the repository. Do not adapt these commands.
- Must: Homebrew exists (`command -v brew`). If not, stop and ask the user to install it.
- Must: nothing listens on TCP 8080, 8090, 8091 or 17100:
  `lsof -nP -iTCP -sTCP:LISTEN | grep -E ':(8080|8090|8091|17100) '` prints nothing.
- Must: no Sentinel process runs: `pgrep -fl 'sentinel-(capture|server|gui)'` prints nothing.
- Must: none of these exist: `./Sentinel`, `$HOME/sentinel-data`, `$HOME/Sentinel-runtime`.
  Check each with `[ -e PATH ] || [ -L PATH ]`. Capture puts its local socket at
  `$HOME/Sentinel-runtime/run/capture.sock`, so an existing one means another install.
- Report, not a failure: which of `git`, `cmake`, `ninja`, `openssl` and Qt 6
  (`brew --prefix qt`) are missing. CMake must be 3.22 or newer.
- Report, not a failure: vcpkg. If `VCPKG_ROOT` is set and `$VCPKG_ROOT/vcpkg` is executable,
  you will use it as it is. If `VCPKG_ROOT` is set and that file is missing, stop and ask.

If a "must" fails, stop and ask. Do not kill, move or reuse anything.

## 2. Dependencies

Tell the user what is missing and what you will install. Then install only that.

```bash
brew install qt cmake ninja
```

Only if `VCPKG_ROOT` is unset and `$HOME/vcpkg` does not exist:

```bash
git clone https://github.com/microsoft/vcpkg.git "$HOME/vcpkg"
"$HOME/vcpkg/bootstrap-vcpkg.sh" -disableMetrics
```

If `VCPKG_ROOT` is unset and `$HOME/vcpkg` exists, stop and ask whether to use it.

In every shell you use for the build:

```bash
export QT_MAC="$(brew --prefix qt)"
export VCPKG_ROOT="${VCPKG_ROOT:-$HOME/vcpkg}"
```

Check: `test -d "$QT_MAC/lib/cmake/Qt6" && test -x "$VCPKG_ROOT/vcpkg" && echo ok`.

## 3. Build

```bash
git clone https://github.com/pattty847/Sentinel.git
cd Sentinel
cmake --preset mac-clang
cmake --build --preset mac-clang -j 6
```

The first configure builds the C++ dependencies through vcpkg before it prints much. Let it
finish. If it fails, report the first error line.

Check that all three exist:

```bash
ls -l build/mac-clang/apps/sentinel-capture/sentinel-capture \
      build/mac-clang/apps/sentinel-server/sentinel-server \
      build/mac-clang/apps/sentinel-gui/sentinel-gui
```

Every later command runs from this `Sentinel` directory.

## 4. TLS pair, data directory, configuration

`certs/gen-certs.sh` replaces its outputs without asking. Run it only through this guard:

```bash
(
  for f in certs/sentinel-server.key certs/sentinel-server.crt certs/_san.cnf; do
    if [ -e "$f" ] || [ -L "$f" ]; then echo "REFUSED: $f exists"; exit 1; fi
  done
  bash certs/gen-certs.sh
) && test -s certs/sentinel-server.key && test -s certs/sentinel-server.crt && echo "tls ok"
```

If it prints `REFUSED`, stop and ask.

Create the data directory. `mkdir` without `-p` fails if it exists, which is what you want:

```bash
DATA="$HOME/sentinel-data"
mkdir "$DATA" && mkdir "$DATA/raw-l2" "$DATA/hmc2" && echo "$DATA"
```

Create `config/.server_config.yaml` with the absolute path that the last command printed. The
`set -C` makes the shell refuse to replace an existing file.

```bash
( set -C; cat > config/.server_config.yaml <<EOF
roller_shadow:
  journal_dir: $DATA/raw-l2
  dir: $DATA/hmc2
  products: [BTC-USD]
EOF
) && cat config/.server_config.yaml
```

Set these three keys and no others. In particular, leave `recording.dir` and
`recording.fallback_dir` alone. The server makes its other directories beside `hmc2`, with
names that start with `hmc2-`.

## 5. Start, in this order

Run each as a background process that you can signal later. Record each PID.

**Capture first.** It is the server's live source.

```bash
./build/mac-clang/apps/sentinel-capture/sentinel-capture --root "$DATA/raw-l2" --symbols BTC-USD
```

Wait up to 60 s for all of these, then report them:

- The capture PID is alive and is the process that listens on 8091:
  `lsof -nP -a -p CAPTURE_PID -iTCP -sTCP:LISTEN` shows `127.0.0.1:8091`.
- `curl -sf 127.0.0.1:8091/ping` succeeds.
- `[ -S "$HOME/Sentinel-runtime/run/capture.sock" ]` is true.
- `find "$DATA/raw-l2" -name '*.rawl2' | head -3` prints at least one file.

**Then the server**, with no arguments:

```bash
./build/mac-clang/apps/sentinel-server/sentinel-server
```

Wait up to 120 s for all of these, then report them. Each one is evidence that the process you
started is serving. The absence of an error line is not evidence.

- `lsof -nP -a -p SERVER_PID -iTCP -sTCP:LISTEN` shows both `127.0.0.1:8080` and `127.0.0.1:8090`.
- `curl -s 127.0.0.1:8090/metrics | grep '^sentinel_stream_listening'` ends in `1`.
- `curl -s 127.0.0.1:8090/metrics | grep 'sentinel_live_feed_up{product="BTC-USD"}'` ends in `1`.

If `sentinel_stream_listening` is `0`, the server log has a line with
`SentinelStreamServer start failed` that names the cause. Report that one line.

**Then the client:**

```bash
./build/mac-clang/apps/sentinel-gui/sentinel-gui
```

It opens a window. Ask the user whether a BTC-USD chart is drawing and the status bar says
Live. You cannot see the window from a terminal. Do not claim that it works.

## 6. Report

Tell the user, in this order:

- What you installed, and where.
- The three PIDs, the data directory, and that logs are in `~/Library/Logs/Sentinel/`.
- Each check from step 5, with its output.
- How to stop, in this order: quit the client from its menu. Stop the server with
  `kill -INT SERVER_PID`, which is the Ctrl+C its own start line asks for. Stop capture last
  with `kill -TERM CAPTURE_PID` and wait for it to exit: it finishes and closes its journal.
- The heatmap has no history yet. It records from now on.
