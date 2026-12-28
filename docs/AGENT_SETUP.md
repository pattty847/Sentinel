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
11. A new shell keeps no variables and no directory. Where this prompt writes `SENTINEL_DIR`,
    `VCPKG_PATH`, `CAPTURE_PID` or `SERVER_PID`, put in the literal value you recorded, inside
    the quotes shown. Once step 3 has recorded `SENTINEL_DIR`, start every command that uses a
    path inside the repository with `cd "SENTINEL_DIR"`.
12. Signal only a PID that you started and that still runs the binary you started. Check with
    `ps -p PID -o command=` first.
13. Out of scope: demo or replay modes, a launchd service, monitoring, paper trading and the
    Python backends. Do not set them up.

## 1. Pre-flight. Change nothing yet.

Report each line. Then continue only if every "must" passes.

- Must: `uname -s` prints `Darwin`. On any other system, stop and point the user to
  `docs/BUILD.md` in the repository. Do not adapt these commands.
- Must: the developer tools are installed: `xcode-select -p` prints a path.
- Must: `git`, `python3` and `openssl` are on PATH. These instructions do not install them. If
  one is missing, stop and ask.
- Must: Homebrew exists (`command -v brew`). If not, stop and ask the user to install it.
- Must: nothing listens on TCP 8080, 8090, 8091 or 17100:
  `lsof -nP -iTCP -sTCP:LISTEN | grep -E ':(8080|8090|8091|17100) '` prints nothing.
- Must: no Sentinel process runs: `pgrep -fl 'sentinel-(capture|server|gui)'` prints nothing.
- Must: none of these exist: `./Sentinel`, `$HOME/sentinel-data`, `$HOME/Sentinel-runtime`.
  Check each with `[ -e PATH ] || [ -L PATH ]`. Capture puts its local socket at
  `$HOME/Sentinel-runtime/run/capture.sock`, so an existing one means another install.
- Report, not a failure: which of `cmake`, `ninja` and Qt 6 are missing. CMake must be 3.22 or
  newer. Qt 6 counts as present only if `test -d "$(brew --prefix qt)/lib/cmake/Qt6"` succeeds.
- vcpkg. Run `echo "${VCPKG_ROOT:-unset}"`.
  - Set, and `$VCPKG_ROOT/vcpkg` is executable: record the directory `$VCPKG_ROOT`, as an
    absolute path, as `VCPKG_PATH`. You will use it as it is.
  - Set, and `$VCPKG_ROOT/vcpkg` is missing: stop and ask.
  - Unset, and `$HOME/vcpkg` exists: stop and ask whether to use it.
  - Unset, and `$HOME/vcpkg` does not exist: `VCPKG_PATH` is the literal value of
    `$HOME/vcpkg`, and step 2 creates it.

If a "must" fails, stop and ask. Do not kill, move or reuse anything.

## 2. Dependencies

Tell the user what is missing and what you will install. Then install only that.

```bash
brew install qt cmake ninja
```

Only if pre-flight said that step 2 creates vcpkg:

```bash
git clone https://github.com/microsoft/vcpkg.git "$HOME/vcpkg"
"$HOME/vcpkg/bootstrap-vcpkg.sh" -disableMetrics
```

Check, with the literal `VCPKG_PATH`:

```bash
test -d "$(brew --prefix qt)/lib/cmake/Qt6" && test -x "VCPKG_PATH/vcpkg" && echo ok
```

## 3. Build

```bash
git clone https://github.com/pattty847/Sentinel.git && cd Sentinel && pwd -P
```

Record the path it prints as `SENTINEL_DIR`. Then, as one command, so that the two variables
are set for both steps:

```bash
cd "SENTINEL_DIR" && export QT_MAC="$(brew --prefix qt)" VCPKG_ROOT="VCPKG_PATH" \
  && cmake --preset mac-clang && cmake --build --preset mac-clang -j 6
```

The first configure builds the C++ dependencies through vcpkg before it prints much. Let it
finish. If it fails, report the first error line. If you run configure or build again, use
this same full command.

Check that all three exist:

```bash
cd "SENTINEL_DIR" && ls -l build/mac-clang/apps/sentinel-capture/sentinel-capture \
      build/mac-clang/apps/sentinel-server/sentinel-server \
      build/mac-clang/apps/sentinel-gui/sentinel-gui
```

## 4. TLS pair, data directory, configuration

`certs/gen-certs.sh` replaces its outputs without asking. Run it only through this guard:

```bash
cd "SENTINEL_DIR" && (
  for f in certs/sentinel-server.key certs/sentinel-server.crt certs/_san.cnf; do
    if [ -e "$f" ] || [ -L "$f" ]; then echo "REFUSED: $f exists"; exit 1; fi
  done
  bash certs/gen-certs.sh
) && test -s certs/sentinel-server.key && test -s certs/sentinel-server.crt && echo "tls ok"
```

If it prints `REFUSED`, stop and ask.

Create the data directory. `mkdir` without `-p` fails if it exists, which is what you want:

```bash
mkdir "$HOME/sentinel-data" && mkdir "$HOME/sentinel-data/raw-l2" "$HOME/sentinel-data/hmc2" && echo ok
```

Create `config/.server_config.yaml`. The guard refuses an existing file or link of any kind,
and `set -C` refuses again at the write. The shell fills in the home directory and the date.

```bash
cd "SENTINEL_DIR" && (
  f=config/.server_config.yaml
  if [ -e "$f" ] || [ -L "$f" ]; then echo "REFUSED: $f exists"; exit 1; fi
  set -C
  cat > "$f" <<EOF
roller_shadow:
  journal_dir: $HOME/sentinel-data/raw-l2
  dir: $HOME/sentinel-data/hmc2
  from: "$(date -u +%Y-%m-%dT00:00:00Z)"
  products: [BTC-USD]
EOF
) && cat config/.server_config.yaml
```

Check that both paths in the printed file are absolute and start with the home directory.

`from` is the first UTC day the server reads from the journal. The tracked value is older than
your journal, so setup sets it once to today. Never change it afterwards, and do not write
this file again on a later start.

Set these four keys and no others. In particular, leave `recording.dir` and
`recording.fallback_dir` alone. The server makes its other directories beside `hmc2`, with
names that start with `hmc2-`. A `trade-fill` directory may also appear beside `raw-l2`.

## 5. Start, in this order

Start each process with the exact form shown: a subshell that changes directory and then
`exec`s the binary, put in the background, with `echo "$!"` in the same shell. That prints the
PID of the binary itself. Record it. Keep that terminal session open while the programs run.
The limits below are check limits: how long to keep checking before you call the step failed. They are not measurements.

**If a check does not pass within its limit, or a process exits, stop.** Start nothing more.
Report which of your PIDs still run and give the user the stop instructions from step 6. Do
not signal anything yourself unless the user asks.

**Capture first.** It is the server's live source.

```bash
(cd "SENTINEL_DIR" && exec ./build/mac-clang/apps/sentinel-capture/sentinel-capture --root "$HOME/sentinel-data/raw-l2" --symbols BTC-USD) &
echo "$!"
```

Check limit 60 s. All of these, then report them:

- `ps -p CAPTURE_PID -o command=` shows the capture binary.
- `lsof -nP -a -p CAPTURE_PID -iTCP -sTCP:LISTEN` shows `127.0.0.1:8091`.
- `curl -sf 127.0.0.1:8091/ping` succeeds.
- `[ -S "$HOME/Sentinel-runtime/run/capture.sock" ]` is true.
- `find "$HOME/sentinel-data/raw-l2" -name '*.rawl2' | head -3` prints at least one file.

**Then the server**, with no arguments:

```bash
(cd "SENTINEL_DIR" && exec ./build/mac-clang/apps/sentinel-server/sentinel-server) &
echo "$!"
```

Check limit 120 s. All of these, then report them. Each one is evidence that the process you
started is serving. The absence of an error line is not evidence.

- `ps -p SERVER_PID -o command=` shows the server binary.
- `lsof -nP -a -p SERVER_PID -iTCP -sTCP:LISTEN` shows both `127.0.0.1:8080` and `127.0.0.1:8090`.
- `curl -s 127.0.0.1:8090/metrics | grep '^sentinel_stream_listening'` ends in `1`.
- `curl -s 127.0.0.1:8090/metrics | grep 'sentinel_live_feed_up{product="BTC-USD"}'` ends in `1`.

If `sentinel_stream_listening` is `0`, the server log has a line with
`SentinelStreamServer start failed` that names the cause. Report that one line.

**Then the client:**

```bash
(cd "SENTINEL_DIR" && exec ./build/mac-clang/apps/sentinel-gui/sentinel-gui) &
echo "$!"
```

It opens a window. Ask the user whether a BTC-USD chart is drawing and the status bar says
Live. You cannot see the window from a terminal. Do not claim that it works.

## 6. Report

Tell the user, in this order:

- What you installed, and where.
- `SENTINEL_DIR`, the three PIDs, the data directory, and that logs are in
  `~/Library/Logs/Sentinel/`.
- Each check from step 5, with its output.
- How to stop. Before each signal, `ps -p PID -o command=` must still show the binary you
  started. If it does not, the PID is no longer yours: do not signal it.
  1. Quit the client from its menu.
  2. `kill -TERM SERVER_PID`. Wait until `ps -p SERVER_PID` prints no process.
  3. Only then `kill -TERM CAPTURE_PID`, and wait for it to exit. Capture finishes and closes
     its journal on TERM.
- To start again later: capture, then the server, then the client, with the same three
  commands from step 5. Do not repeat steps 1 to 4.
- The heatmap has no history yet. It records from now on.
