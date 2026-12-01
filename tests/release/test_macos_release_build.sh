#!/bin/bash
# Only build routing is under test. Stop at the first staging mkdir, before packaging.
set -euo pipefail
fixture=$(mktemp -d "${TMPDIR:-/tmp}/sentinel-release-test.XXXXXX")
trap 'rm -rf "$fixture"' EXIT
fixture=$(cd "$fixture" && pwd -P)
repo="$fixture/product checkout"
bin="$fixture/bin"
private="$repo/_private"
preset='release with spaces'
log="$fixture/events"
mkdir -p "$repo/scripts" "$bin" "$private/tools/agent" "$fixture/stage"
cp "$1" "$repo/scripts/release_macos.sh"
for name in sentinel-gui sentinel-server; do
  mkdir -p "$repo/build/$preset/apps/$name"
  touch "$repo/build/$preset/apps/$name/$name"
done

cat > "$bin/cmake" <<'STUB'
#!/bin/sh
set -eu
phase=configure
if [ "$1" = --build ]; then phase=build; shift; fi
case "$1" in
  --preset) preset=$2; shift 2 ;;
  --preset=*) preset=${1#--preset=}; shift ;;
  *) exit 64 ;;
esac
if [ "$preset" != "$SENTINEL_MAC_BUILD_PRESET" ] || [ "$PWD" != "$RELEASE_TEST_ROOT" ]; then
  echo "unexpected preset '$preset' or cwd '$PWD'" >&2
  exit 65
fi
{
  printf '%s %s' "$phase" "${RELEASE_TEST_LANE:-outside}"
  if [ "$phase" = configure ]; then printf ' deps=%s' "${VCPKG_MAX_CONCURRENCY:-unset}"; fi
  for arg do printf ' <%s>' "$arg"; done
  printf '\n'
} >> "$RELEASE_TEST_LOG"
if [ "$phase" = configure ]; then exit "${CONFIGURE_STATUS:-0}"; fi
exit "${BUILD_STATUS:-0}"
STUB

cat > "$private/tools/agent/build-queue.sh" <<'STUB'
#!/bin/sh
set -eu
while [ "$1" != -- ]; do
  case "$1" in
    --label) shift 2 ;;
    --lane) [ "$2" = heavy ] || exit 66; shift 2 ;;
    *) exit 67 ;;
  esac
done
shift
echo queue >> "$RELEASE_TEST_LOG"
if [ "${QUEUE_STATUS:-0}" != 0 ]; then exit "$QUEUE_STATUS"; fi
RELEASE_TEST_LANE=heavy exec "$@"
STUB

cat > "$bin/mkdir" <<'STUB'
#!/bin/sh
echo "stage ${RELEASE_TEST_LANE:-outside}" >> "$RELEASE_TEST_LOG"
exit 91
STUB
chmod +x "$bin/cmake" "$bin/mkdir" "$private/tools/agent/build-queue.sh"

run_release() {
  local expected=$1 option=$2 status=0
  shift 2
  : > "$log"
  env -i PATH="$bin:/usr/bin:/bin" RELEASE_TEST_ROOT="$repo" RELEASE_TEST_LOG="$log" \
    SENTINEL_MAC_BUILD_PRESET="$preset" "$@" \
    /bin/bash "$repo/scripts/release_macos.sh" "$option" "$fixture/stage" > "$fixture/output" 2>&1 || status=$?
  if [[ "$status" != "$expected" ]]; then
    cat "$fixture/output" "$log" >&2
    echo "expected exit $expected, got $status" >&2
    exit 1
  fi
}
events() { printf '%s\n' "$@" | diff -u - "$log"; }

run_release 91 --build VCPKG_MAX_CONCURRENCY=8 CMAKE_BUILD_PARALLEL_LEVEL=8
events queue 'configure heavy deps=2' 'build heavy' 'stage outside'
run_release 17 --build CONFIGURE_STATUS=17 VCPKG_MAX_CONCURRENCY=1
events queue 'configure heavy deps=1'
run_release 23 --build BUILD_STATUS=23
events queue 'configure heavy deps=2' 'build heavy'
run_release 75 --build QUEUE_STATUS=75
events queue
run_release 91 --no-zip QUEUE_STATUS=75
events 'stage outside'

mv "$private" "$fixture/private elsewhere"
run_release 91 --build SENTINEL_PRIVATE="$fixture/private elsewhere"
events queue 'configure heavy deps=2' 'build heavy' 'stage outside'
ln -s "$fixture/missing private checkout" "$private"
run_release 1 --build
[[ ! -s "$log" ]]
unlink "$private"

run_release 91 --build CMAKE_BUILD_PARALLEL_LEVEL=8
events 'configure outside deps=unset' 'build outside <--parallel> <4>' 'stage outside'
run_release 91 --build CMAKE_BUILD_PARALLEL_LEVEL=1
events 'configure outside deps=unset' 'build outside <--parallel> <1>' 'stage outside'
