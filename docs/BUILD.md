# Build and run by hand

Every platform, step by step. The [README](../README.md) has the shorter path through a coding agent.

## Build from source

Most C++ dependencies come from vcpkg (`VCPKG_ROOT`); install Qt 6 separately. The platform
presets below read the Qt path from an environment variable. CMake fetches GoogleTest 1.14.0
for the tests.

**macOS** (primary platform):

```bash
brew install qt cmake ninja
export QT_MAC=/opt/homebrew/opt/qt
export VCPKG_ROOT=$HOME/vcpkg

git clone https://github.com/pattty847/Sentinel.git
cd Sentinel
cmake --preset mac-clang
cmake --build --preset mac-clang -j 6
```

**Windows** (Visual Studio 2022 C++ workload, CMake, vcpkg, Qt for MSVC):

```powershell
$env:QT_MSVC = "C:\Qt\6.9.3\msvc2022_64"   # your Qt directory
$env:VCPKG_ROOT = "C:\dev\vcpkg"
cmake --preset windows-msvc-vs
cmake --build --preset windows-msvc-vs --config Release --parallel 6
```

**Linux**: the `linux-gcc` preset (`QT_LINUX`, `VCPKG_ROOT`, GCC, Ninja). It is not tested
regularly.

Binaries land in `build/<preset>/apps/<name>/` (plus `<Config>/` with Visual Studio), for example
`build/mac-clang/apps/sentinel-server/sentinel-server`. `hmc2_diff` shares the `sentinel-roll`
build directory.

**Python backends** (SEC, stock candles) use [uv](https://docs.astral.sh/uv/) and a
sibling `CopeTech-Edgar` checkout; see [scripts/README.md](../scripts/README.md):

```bash
git clone https://github.com/pattty847/CopeTech-Edgar.git ../CopeTech-Edgar
uv sync --project scripts --locked
```

## Run

Run everything from the repository root. The server's only live source is the capture journal, so
start capture first.

1. Create the stream server's self-signed TLS pair once (it is never committed):
   `bash certs/gen-certs.sh` (Windows: `certs/gen-certs.ps1`).
2. Point the server at your own data directories; replace the tracked config's absolute paths.
   Create `config/.server_config.yaml` (untracked; its keys override `config/server_config.yaml`):

   ```yaml
   roller_shadow:
     journal_dir: /path/to/sentinel-data/raw-l2
     dir: /path/to/sentinel-data/hmc2
     products: [BTC-USD]
   ```

3. Start capture, then the server, then the GUI in separate terminals:

   ```bash
   ./build/mac-clang/apps/sentinel-capture/sentinel-capture --root /path/to/sentinel-data/raw-l2 --symbols BTC-USD
   ./build/mac-clang/apps/sentinel-server/sentinel-server
   ./build/mac-clang/apps/sentinel-gui/sentinel-gui
   ```

The stream listens on `127.0.0.1:8080` and has no client authentication; read
[docs/CONFIG.md](CONFIG.md) before you change `bind_address`. Without the TLS pair the server
logs `SentinelStreamServer start failed` and keeps recording, but clients cannot connect. TLS 1.3
is always used. The client verifies the server certificate chain against `client.server.ca_file`
(relative to the working directory); if that file is unset, missing or unreadable, the client logs an
error and does not connect. Each run
writes a log file (macOS: `~/Library/Logs/Sentinel/`). Capture options, verification and shutdown
are in [docs/RAW_CAPTURE.md](RAW_CAPTURE.md).

**Releases.** The only published release (`v2.1.0-alpha`, March 2026) predates the capture and
roller design. Build from source for the current version. Packaging scripts for maintainers:
[scripts/release/README.md](../scripts/release/README.md).

## Configuration

Server: `config/server_config.yaml`; client: `config/client_config.yaml`. Each has an untracked
override (`config/.server_config.yaml`, `config/.client_config.yaml`). Configuration is documented in
[docs/CONFIG.md](CONFIG.md).
