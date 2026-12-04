#!/usr/bin/env bash
# tools/test/dist_check.sh [BUILD] - the package of `make dist`, moved away
# from the repository: extracted under a new temporary directory whose name
# has a space, started from another working directory with every library path
# variable unset and HOME pointing at a scratch folder.  Checks that
#   - the tarball holds the daemon, its encoder in lib/, the page and the LAME
#     source, notice and license (the archive matches its SHA256);
#   - the running daemon has loaded the encoder from its own lib/: neither a
#     copy elsewhere (the build directory) nor a system libmp3lame;
#   - it serves its page with the default --web when started in its folder;
#   - with Node: a take recorded on the dummy backend exports as MP3 through
#     that daemon, downloads, and its LAME tag gives exactly the take's frames
#     (tools/test/dist_export.mjs; decoded with ffmpeg as well when present).
# Part of the smoke suite (tools/test/smoke.list).  By hand:
#   bash tools/test/dist_check.sh build
set -eu
cd "$(dirname "$0")/../.."
TOP=$(pwd -P)
BUILD=${1:-${BUILD:-build}}
MAKE=${MAKE:-make}
OS=$(uname -s)
case $OS in
Linux)  LAME=libbreadmix-lame.so.0 ;;
Darwin) LAME=libbreadmix-lame.0.dylib ;;
*)      echo "dist_check: no package for $OS" >&2; exit 1 ;;
esac
fail() { echo "dist_check: FAILED: $*" >&2; exit 1; }
say()  { echo "dist_check: $*"; }

T=$(mktemp -d "${TMPDIR:-/tmp}/breadmix-dist.XXXXXX")
T=$(cd "$T" && pwd -P)
PIDS=""
cleanup() { for p in $PIDS; do kill "$p" 2>/dev/null || true; wait "$p" 2>/dev/null || true; done; rm -rf "$T"; }
trap cleanup EXIT
case "$T/" in "$TOP/"*) fail "the temporary directory $T is inside the repository; set TMPDIR" ;; esac

# ---- the package ----------------------------------------------------------------
tarball=$(env -u MAKEFLAGS -u MFLAGS -u MAKELEVEL "$MAKE" -s --no-print-directory BUILD="$BUILD" dist | tail -n 1)
[ -f "$tarball" ] || fail "make dist did not name a tarball (got: $tarball)"
mkdir -p "$T/opt dir" "$T/cwd" "$T/home" "$T/sessions"
tar -xzf "$tarball" -C "$T/opt dir"
D="$T/opt dir/$(basename "$tarball" .tar.gz)"
for f in breadmixd "lib/$LAME" web/index.html README.md \
         third_party/lame/lame-3.100.tar.gz third_party/lame/SHA256 \
         third_party/lame/NOTICE.md third_party/lame/COPYING third_party/lame/build.sh; do
    [ -f "$D/$f" ] || fail "the package has no $f"
done
[ -x "$D/breadmixd" ] || fail "breadmixd is not executable"
tar -xOzf "$D/third_party/lame/lame-3.100.tar.gz" lame-3.100/COPYING | cmp -s - "$D/third_party/lame/COPYING" \
    || fail "third_party/lame/COPYING is not the archive's license"
case $OS in
Linux)  (cd "$D/third_party/lame" && sha256sum -c --quiet SHA256) || fail "lame-3.100.tar.gz does not match SHA256" ;;
Darwin) (cd "$D/third_party/lame" && shasum -a 256 -c --quiet SHA256) || fail "lame-3.100.tar.gz does not match SHA256" ;;
esac
if [ "$OS" = Darwin ]; then
    deps=$(otool -L "$D/breadmixd")
    echo "$deps" | grep -q "@rpath/$LAME" || fail "breadmixd does not link @rpath/$LAME: $deps"
    otool -l "$D/breadmixd" | grep -q '@loader_path/lib' || fail "breadmixd has no @loader_path/lib rpath"
    case $deps in *libmp3lame*) fail "breadmixd links a system libmp3lame: $deps" ;; esac
fi
say "package $tarball: layout and LAME source ok"

# ---- the daemon, started away from the repository ----------------------------------
# start <log> <args...>: breadmixd on a port the system picks; sets PID, PORT
start() {
    local log=$1; shift
    env -u LD_LIBRARY_PATH -u LD_PRELOAD -u LD_AUDIT -u DYLD_LIBRARY_PATH \
        -u DYLD_FALLBACK_LIBRARY_PATH -u DYLD_INSERT_LIBRARIES -u DYLD_FRAMEWORK_PATH \
        HOME="$T/home" "$@" --backend dummy --port 0 --sessions "$T/sessions" > "$log" 2>&1 &
    PID=$!; PIDS="$PIDS $PID"; PORT=""
    local i=0
    while [ $i -lt 100 ]; do
        PORT=$(sed -n 's|.*web UI: http://localhost:\([0-9][0-9]*\)/.*|\1|p' "$log" | head -n 1)
        [ -n "$PORT" ] && return 0
        kill -0 "$PID" 2>/dev/null || { cat "$log" >&2; fail "breadmixd ended at start"; }
        sleep 0.1; i=$((i + 1))
    done
    cat "$log" >&2; fail "breadmixd did not start its server"
}
http_status() {  # port path -> the status code of a GET
    local s
    exec 3<>"/dev/tcp/127.0.0.1/$1" || return 1
    printf 'GET %s HTTP/1.1\r\nHost: 127.0.0.1:%s\r\nConnection: close\r\n\r\n' "$2" "$1" >&3
    IFS=' ' read -r _ s _ <&3 || true
    exec 3<&-
    echo "$s"
}
# the encoder the running process has mapped
loaded_lame() {
    case $OS in
    Linux)  grep -E 'libbreadmix-lame|libmp3lame' "/proc/$1/maps" | awk '{ $1=$2=$3=$4=$5=""; sub(/^ +/, ""); print }' | sort -u ;;
    Darwin) lsof -p "$1" -Fn 2>/dev/null | sed -n 's/^n//p' | grep -E 'libbreadmix-lame|libmp3lame' | sort -u ;;
    esac
}

# 1. in its own folder, the page from the default --web
cd "$D"
start "$T/d1.log" ./breadmixd
[ "$(http_status "$PORT" /)" = 200 ] || fail "started in its folder, the page / is not served"
[ "$(http_status "$PORT" /js/export_audio.js)" = 200 ] || fail "the page's export_audio.js is not served"
kill "$PID"; wait "$PID" 2>/dev/null || true

# 2. from another folder, through a symbolic link, --web given
ln -s "$D/breadmixd" "$T/breadmixd-link"
cd "$T/cwd"
start "$T/d2.log" "$T/breadmixd-link" --web "$D/web" --signal sine --inputs 2
[ "$(http_status "$PORT" /)" = 200 ] || fail "the page / is not served"
want=$(cd "$D/lib" && pwd -P)/$LAME
see=0; { [ "$OS" = Linux ] || command -v lsof > /dev/null; } && see=1
check_loaded() {
    [ $see -eq 1 ] || { say "loaded encoder NOT CHECKED: no lsof"; return 0; }
    got=$(loaded_lame "$PID")
    [ "$got" = "$want" ] || fail "$1: breadmixd has the encoder from '$got', not only '$want'"
    say "$1: the running daemon has loaded $got and no other LAME"
}
check_loaded "started"

if command -v node > /dev/null; then
    node "$TOP/tools/test/dist_export.mjs" "$PORT" "$T/sessions/dist-check" "$T/export.mp3" \
        || { cat "$T/d2.log" >&2; fail "the MP3 export through the packaged daemon"; }
    check_loaded "after the export"
else
    say "MP3 export SKIPPED: no node"
fi
say "ok"
