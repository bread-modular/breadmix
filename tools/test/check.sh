#!/usr/bin/env bash
# tools/test/check.sh - the everyday test run (docs/TESTING.md).
#
#   check.sh smoke   build what the smoke suite needs, lint, run it
#   check.sh check   the smoke suite and the tests of what changed
#   check.sh plan    print what `check` would build and run, run nothing, and
#                    the decision: the scope of testing this change needs, why,
#                    the exact command to run next and when to stop
#
# Called by `make smoke`, `make check`, `make check-plan`.  Settings come from
# the environment (the Makefile passes them):
#   BUILD=build       build directory
#   FILES="a b"       these paths are the change (instead of asking git)
#   BASE=main         the change is everything since the merge base with BASE
#                     (commits, staged, unstaged, untracked); default: the
#                     working tree against HEAD (staged, unstaged, untracked)
#   UI=auto|0|1       browser tests for changed page files: auto runs them when
#                     node and firefox are there (and ends INCOMPLETE, not
#                     PASSED, when they are not), 0 never (ends CHECK
#                     PARTIAL, not PASSED, when the change needs them), 1
#                     always (fails without them; the plan's next command
#                     says UI=1)
#   JOBS=n            programs run at the same time (default: CPUs, at most 8)
#   SMOKE_LIST=file   the smoke suite (default tools/test/smoke.list)
#   CHECK_DIR=dir     where the logs of runs go (default $BUILD/check-logs).
#                     Each run makes its own new directory in it (mktemp,
#                     run-<date>-<time>-<mode>.XXXXXX); nothing else in it is
#                     written or removed.  `plan` writes only to a temporary
#                     directory and removes it.
#   CHECK_KEEP=n      run directories kept (default 10); older ones this
#                     script made (they hold its marker file) are removed
#
# Nothing from a file name, the smoke list or the settings is run as shell
# text: every command is an argument vector.  Changed paths with characters
# outside [A-Za-z0-9._/@+-] are not routed by name: they fall back to every
# test.
#
# Exit status: 0 everything passed (or CHECK PARTIAL: UI=0 left out browser
# tests the change needs, as asked); 1 a build, lint or test failed; 2 bad
# use; 3 incomplete: what ran passed, but tests the change needs could not run
# here (no node or firefox for the page's tests).  Through make, any non-zero
# status shows as "make: *** [...] Error N" and make itself exits 2: read the
# last line (CHECK PASSED / PARTIAL / INCOMPLETE / FAILED), not make's status.
# No dependencies beyond bash, git, make, xargs and the C toolchain; Node and
# Firefox are optional.  Written for bash 3.2 too (no associative arrays).

set -u
cd "$(dirname "$0")/../.." || exit 2
TOP=$(pwd)

MODE=${1:-check}
case $MODE in smoke|check|plan) ;; *) echo "usage: $0 smoke|check|plan" >&2; exit 2 ;; esac
die() { echo "check: $*" >&2; exit 2; }

# A word that may become one argument of a command, and a path that may be
# routed by name: no shell metacharacters, no white space, no quotes.
safe_word() { case $1 in ""|*[!A-Za-z0-9._/@+=:,-]*) return 1 ;; esac; return 0; }
safe_path() { case $1 in ""|-*|*[!A-Za-z0-9._/@+-]*) return 1 ;; esac; return 0; }
shown() { printf '%s' "$1" | tr -c 'A-Za-z0-9._/@+=:, -' '?'; }

BUILD=${BUILD:-build}
MAKE=${MAKE:-make}
UI=${UI:-auto}
FILES=${FILES:-}
BASE=${BASE:-}
SMOKE_LIST=${SMOKE_LIST:-tools/test/smoke.list}
LOGS=${CHECK_DIR:-$BUILD/check-logs}
KEEP=${CHECK_KEEP:-10}
NCPU=$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 2)
JOBS=${JOBS:-$(( NCPU > 8 ? 8 : NCPU ))}
safe_path "$BUILD" || die "BUILD=$(shown "$BUILD"): use a path of [A-Za-z0-9._/@+-]"
case $JOBS in ""|*[!0-9]*|0) die "JOBS must be a number above 0" ;; esac
case $KEEP in ""|*[!0-9]*|0) die "CHECK_KEEP must be a number above 0" ;; esac
case $UI in auto|0|1) ;; *) die "UI must be auto, 0 or 1" ;; esac
HOST_OS=$(uname -s)
case $HOST_OS in Linux) OS_DIRS="posix linux" ;; Darwin) OS_DIRS="posix macos" ;; *) OS_DIRS="" ;; esac
abs() { case $1 in /*) echo "$1" ;; *) echo "$TOP/$1" ;; esac; }

# ---- the directory of this run ------------------------------------------------
#
# Always a new one, made by mktemp; never an existing directory emptied.

MARK=.breadmix-check-run
if [ "$MODE" = plan ]; then
    W=$(mktemp -d "${TMPDIR:-/tmp}/breadmix-plan.XXXXXX") || die "cannot make a temporary directory"
    trap 'rm -rf -- "$W"' EXIT
else
    mkdir -p -- "$LOGS" && [ -d "$LOGS" ] || die "cannot make the log directory $(shown "$LOGS")"
    W=$(mktemp -d "$LOGS/run-$(date +%Y%m%d-%H%M%S)-$MODE.XXXXXX") || die "cannot make a run directory in $(shown "$LOGS")"
    echo "made by tools/test/check.sh; removed when more than CHECK_KEEP newer runs exist" > "$W/$MARK"
    # retention: only directories this script made (the marker), newest kept
    old=$(for d in "$LOGS"/run-*; do
              [ -d "$d" ] && [ ! -L "$d" ] && [ -f "$d/$MARK" ] && [ ! -L "$d/$MARK" ] && echo "${d##*/}"
          done | sort -r | sed "1,${KEEP}d")
    for d in $old; do
        case $d in run-[0-9]*-*.*) safe_path "$d" && rm -rf -- "$LOGS/$d" ;; esac
    done
fi
mkdir "$W/jobs" || exit 2
: > "$W/route"; : > "$W/bins"; : > "$W/node"; : > "$W/ui"; : > "$W/full"; : > "$W/notes"

now() { if [ -n "${EPOCHREALTIME:-}" ]; then echo "${EPOCHREALTIME/[.,]/}" | cut -c1-13; else echo "$(date +%s)000"; fi; }
secs() { awk -v ms="$1" 'BEGIN { printf "%.1f s", ms / 1000 }'; }
T0=$(now)

have_node() { command -v node >/dev/null 2>&1; }
# BROWSER / FIREFOX / CHROME pick the browser, as in the browser tests and make test-ui
have_browser() { sh tools/test/find-browser.sh >/dev/null 2>&1; }
browser_label() { printf '%s' "${BROWSER:-${FIREFOX:-${CHROME:-firefox or chrome}}}"; }

# ---- the test programs, as the Makefile finds them --------------------------

ALL_BINS=$( { ls tests/test_*.c 2>/dev/null
              for d in $OS_DIRS; do ls tests/os/$d/test_*.c 2>/dev/null; done
              if [ "$HOST_OS" = Darwin ]; then ls tests/os/macos/test_*.m 2>/dev/null; fi; } \
            | sed -e 's|^tests/||' -e 's|\.[cm]$||' | sort )
is_bin() { printf '%s\n' "$ALL_BINS" | grep -Fqx -- "$1"; }

# The #include "..." names of a test source, of the test headers it
# includes and of the public headers those include, recursively.  bm_app.h
# and bm_engine.h are not followed: they include every module, and a test
# that drives the whole program through them is not a test of each module
# (the smoke suite and the fallback cover those).  Scanned only when a
# changed path needs it (scan_includes, before the routing).
HUB_HEADERS=" bm_app.h bm_engine.h "
includes_of() {
    local f=$1 seen=" " todo h inc n
    todo=$f
    while [ -n "$todo" ]; do
        set -- $todo; h=$1; shift; todo=$*
        case $seen in *" $h "*) continue ;; esac
        seen="$seen$h "
        [ -f "$h" ] || continue
        for inc in $(sed -n 's/^[[:space:]]*#[[:space:]]*include[[:space:]]*"\([^"]*\)".*/\1/p' "$h"); do
            n=${inc##*/}; echo "$n"
            if [ -f "tests/$n" ]; then todo="$todo tests/$n"
            elif [ -f "include/breadmix/$n" ]; then
                case $HUB_HEADERS in *" $n "*) ;; *) todo="$todo include/breadmix/$n" ;; esac
            fi
        done
    done
}
scan_includes() {
    local b inc src
    for b in $ALL_BINS; do
        src="tests/$b.c"
        [ -f "$src" ] || src="tests/$b.m"
        for inc in $(includes_of "$src" | sort -u); do echo "$b $inc"; done
    done > "$W/includes"
}

# Test programs that include one of the headers given.
includers() { local h; for h in "$@"; do awk -v h="$h" '$2 == h { print $1 }' "$W/includes"; done; }
# Test programs whose name matches one of the globs given.
named() { local g b; for g in "$@"; do for b in $ALL_BINS; do case $b in $g) echo "$b" ;; esac; done; done; }

# ---- what a changed path means ------------------------------------------------
#
# A module's tests are the programs named after it and every program that
# includes one of its headers (directly or through a test header).  Code
# every module stands on routes to all tests ("full").  A path nobody knows
# routes to all tests too: running too much is the safe mistake.

route() { printf '%-40s -> %s\n' "$1" "$2" >> "$W/route"; }
full() { route "$1" "ALL TESTS: $2"; echo "$1: $2" >> "$W/full"; }
bins() { local p=$1 why=$2 list; shift 2; list=$(printf '%s\n' "$@" | sed '/^$/d' | sort -u)
         if [ -z "$list" ]; then route "$p" "$why: no test program (smoke only)"; return; fi
         echo "$list" >> "$W/bins"; route "$p" "$why: $(echo $list)"; }
module() {  # path, name, headers, -- name globs
    local p=$1 m=$2 hs="" gs=""; shift 2
    while [ $# -gt 0 ] && [ "$1" != -- ]; do hs="$hs $1"; shift; done
    [ $# -gt 0 ] && shift; gs=$*
    bins "$p" "module $m" $(named $gs) $(includers $hs)
}

# The browser tests (tests/web/README.md): browser.mjs is the page in mock
# mode; transport.mjs, arrange.mjs and acceptance.mjs drive it against a real
# daemon.  A file the whole page loads goes to all of them, not to the mock
# alone.
UI_ALL="browser.mjs transport.mjs arrange.mjs acceptance.mjs"
route_path() {
    local p=${1#./} d
    case $p in
    # documents, editor files: nothing to test beyond the smoke suite
    *.md|docs/*|LICENSE*|.gitignore|.gitattributes|.editorconfig)
        route "$p" "document: smoke only" ;;

    # the build and the test harness: everything
    Makefile|tests/bm_test.h|tests/bm_test_util.h)
        full "$p" "build or test harness" ;;
    tools/test/*)
        route "$p" "test tooling: tools/test/selftest.sh"; echo selftest > "$W/selftest" ;;
    tools/hw/*|tools/README.md)
        route "$p" "real-card scripts, run by hand (docs/notes/hardware.md): smoke only" ;;

    # code under everything: the core, platform, engine, controller, backends,
    # and the shared headers (ARCHITECTURE.md section 14)
    src/core/*|src/os/posix/*|src/engine/*|src/backend/*)
        full "$p" "shared code every module stands on" ;;
    include/breadmix/bm_types.h|include/breadmix/bm_util.h|include/breadmix/bm_platform.h|\
    include/breadmix/bm_ring.h|include/breadmix/bm_ctl.h|include/breadmix/bm_model.h|\
    include/breadmix/bm_insert.h|include/breadmix/bm_meters.h|include/breadmix/bm_app.h|\
    include/breadmix/bm_engine.h|include/breadmix/bm_audio_backend.h|\
    include/breadmix/bm_audio_dummy.h|include/breadmix/bm_midi_backend.h)
        full "$p" "shared header" ;;

    # the modules
    src/mixer/*|include/breadmix/bm_mixer.h)
        module "$p" mixer bm_mixer.h test_mixer_rig.h -- 'test_mixer*' ;;
    src/resample/*|include/breadmix/bm_resample.h)
        module "$p" resample bm_resample.h -- 'test_resample*' os/linux/test_alsa_sim ;;
    src/recorder/*|include/breadmix/bm_recorder.h|include/breadmix/bm_rf64.h)
        module "$p" recorder bm_recorder.h bm_rf64.h -- 'test_recorder*' 'test_recover*' 'test_rf64*' os/posix/test_recover_crash ;;
    src/json/*|include/breadmix/bm_json.h)
        module "$p" json bm_json.h utf8.h -- 'test_json*' ;;
    src/session/*|include/breadmix/bm_session.h|include/breadmix/bm_edits.h|include/breadmix/bm_take_mix.h)
        module "$p" session bm_session.h bm_edits.h bm_take_mix.h model_json.h session_private.h -- \
            'test_session*' 'test_edits*' 'test_take_mix*' os/posix/test_session_kill ;;
    src/server/arrange_routes.c|src/arrange/*|include/breadmix/bm_arrange.h)
        module "$p" arrange bm_arrange.h peaks.h autoindex.h -- 'test_arrange*'
        ui_for "$p" arrange.mjs ;;
    src/server/export_routes.c|src/export/*|include/breadmix/bm_export.h)
        module "$p" export bm_export.h export_private.h -- 'test_export*' ;;
    src/fx/*|include/breadmix/bm_fx.h)
        # the built-in effects (insert processors)
        module "$p" fx bm_fx.h fx_private.h -- 'test_fx*' ;;
    src/render/*|include/breadmix/bm_render.h)
        # the offline renderer, and the export that renders through it
        module "$p" render bm_render.h -- 'test_render*' 'test_export*' ;;
    src/server/*|include/breadmix/bm_server.h)
        module "$p" server bm_server.h http.h ws.h sha1.h base64.h meter_frame.h server_private.h -- \
            'test_server*' 'test_http*' 'test_ws*' 'test_sha1*' 'test_base64*' os/posix/test_breadmixd ;;
    src/midi/*|include/breadmix/bm_midi.h)
        module "$p" midi bm_midi.h -- 'test_midi*' 'os/linux/test_rawmidi*' 'os/macos/test_coremidi*' ;;
    src/automation/*|include/breadmix/bm_automation.h)
        module "$p" automation bm_automation.h autolog_format.h -- 'test_automation*' 'os/posix/test_automation*' ;;
    src/playback/*|include/breadmix/bm_playback.h)
        module "$p" playback bm_playback.h -- 'test_playback*' ;;
    src/transport/*|include/breadmix/bm_transport.h|include/breadmix/bm_source_fade.h)
        module "$p" transport bm_transport.h bm_source_fade.h -- 'test_transport*' 'test_source_fade*' ;;
    src/os/macos/desktop/*|tests/os/macos/desktop/*|tools/build/macos-app.sh|tools/build/macos-icons.swift)
        case "$HOST_OS" in
        Darwin) route "$p" "macOS desktop bundle: also run make test-macos-app" ;;
        *) route "$p" "macOS desktop bundle: not built here" ;;
        esac ;;
    src/os/linux/audio/*|src/os/linux/midi/*|src/os/macos/audio/*|src/os/macos/midi/*|src/os/macos/privacy/*)
        case "$HOST_OS:$p" in
        Linux:src/os/linux/audio/*)
            module "$p" "Linux audio" alsa_io.h pcm_convert.h -- 'os/linux/test_alsa*' ;;
        Linux:src/os/linux/midi/*)
            module "$p" "Linux MIDI" rawmidi.h -- 'os/linux/test_rawmidi*' ;;
        Darwin:src/os/macos/audio/*)
            module "$p" "macOS audio" -- 'os/macos/test_coreaudio*' ;;
        Darwin:src/os/macos/midi/*)
            module "$p" "macOS MIDI" -- 'os/macos/test_coremidi*' ;;
        Darwin:src/os/macos/privacy/*)
            module "$p" "macOS capture authorization" -- 'os/macos/test_capture_auth*' 'os/macos/test_coreaudio*' ;;
        *)  route "$p" "code of another OS: not built here" ;;
        esac ;;
    src/os/*/*)
        d=${p#src/os/}; d=${d%%/*}
        case " $OS_DIRS " in
        *" $d "*) full "$p" "code of this OS that no rule knows" ;;
        *)        route "$p" "code of another OS: not built here" ;;
        esac ;;
    src/daemon/*)
        module "$p" daemon -- os/posix/test_breadmixd os/posix/test_integration_kill ;;

    # the tests themselves
    tests/test_*.c|tests/os/*/test_*.c|tests/os/macos/test_*.m)
        local b=${p#tests/}; b=${b%.*}
        if is_bin "$b"; then bins "$p" "test program" "$b"
        elif [ -f "$p" ]; then route "$p" "test program of another OS: not built here"
        else route "$p" "deleted test program: nothing to run"; fi ;;
    tests/*.h)
        bins "$p" "test header" $(includers "${p##*/}") ;;
    tests/web/*/*)
        full "$p" "not known to tools/test/check.sh" ;;
    tests/web/*.test.js)
        if [ -f "$p" ]; then echo "${p##*/}" >> "$W/node"; route "$p" "page unit test (node): ${p##*/}"
        else route "$p" "deleted page test: nothing to run"; fi ;;
    tests/web/fx-demo-ui.js|tests/web/fx-fixture.html)
        page "$p" fx-extension.mjs ;;
    tests/web/bidi.mjs)
        ui_for "$p" $UI_ALL fx-extension.mjs ;;
    tests/web/watch.mjs)
        route "$p" "used by make test-long only: smoke only" ;;
    tests/web/*.mjs)
        if [ -f "$p" ]; then ui_for "$p" "${p##*/}"; else route "$p" "deleted page test: nothing to run"; fi ;;

    # the page: every Node unit test, and the browser tests that load the file
    web/js/mock.js|web/js/mock_arrange.js)
        page "$p" browser.mjs ;;                              # mock mode only
    web/js/transport.js|web/js/modes.js)
        page "$p" browser.mjs transport.mjs ;;
    web/js/drag.js)
        page "$p" browser.mjs transport.mjs arrange.mjs ;;    # seek line, ruler, lanes
    web/js/arrange.js|web/js/raster.js|web/js/tiles.js|web/js/timeline.js|web/js/selection.js)
        page "$p" browser.mjs arrange.mjs ;;
    web/js/strips.js|web/js/panel.js|web/js/folders.js)
        page "$p" browser.mjs acceptance.mjs ;;               # the mixer view, the side panel
    web/js/effects/*|web/js/fx-ui*.js|web/js/fx.js|web/js/inserts.js|web/js/master-views.js)
        page "$p" $UI_ALL fx-extension.mjs ;;
    web/js/controls.js|web/js/meters.js)
        page "$p" browser.mjs arrange.mjs acceptance.mjs ;;   # mixer and arrangement
    web/*)  # index.html, style.css, main.js, client.js, protocol.js, store.js,
            # ui.js, levels.js and anything new: shared by the whole page
        page "$p" $UI_ALL ;;

    *)  full "$p" "not known to tools/test/check.sh" ;;
    esac
}
ui_for() { local p=$1; shift; printf '%s\n' "$@" >> "$W/ui"; route "$p" "browser test: $*"; }
page() {   # a page file: every page unit test, the matching browser tests
    local p=$1; shift
    ls tests/web/*.test.js 2>/dev/null | sed 's|.*/||' >> "$W/node"
    printf '%s\n' "$@" >> "$W/ui"
    route "$p" "page: node tests/web/*.test.js; browser test: $*"
}

# ---- the change ----------------------------------------------------------------
#
# $W/changed: the paths that may be routed by name, one per line; any other
# name only adds to $W/unsafe (shown with ? for odd characters) and falls
# back to every test.

take_path() {
    local p=${1#./}
    [ -n "$p" ] || return 0
    if safe_path "$p"; then echo "$p" >> "$W/changed.raw"
    else echo "$(shown "$p")" >> "$W/unsafe"; fi
}
if [ "$MODE" != smoke ]; then
    : > "$W/changed.raw"; : > "$W/unsafe"
    if [ -n "$FILES" ]; then
        set -f; for p in $FILES; do take_path "$p"; done; set +f
        WHAT="FILES"
    elif ! git rev-parse --verify -q HEAD >/dev/null 2>&1; then
        echo "check: no git history here; testing everything" >&2
        echo "(unknown)" > "$W/unknown"; WHAT="no git"
    else
        if [ -n "$BASE" ]; then
            MB=$(git rev-parse -q --verify "$BASE^{commit}" 2>/dev/null) &&
            MB=$(git merge-base "$MB" HEAD 2>/dev/null) || die "BASE=$(shown "$BASE") is not a commit git knows"
            WHAT="since $(shown "$BASE") ($(git rev-parse --short "$MB")), with staged, unstaged and untracked files"
        else
            MB=HEAD; WHAT="working tree against HEAD: staged, unstaged and untracked files"
        fi
        # staged (index against the base) and unstaged (working tree against
        # the index) apart: a staged change undone in the working tree is
        # still what a commit would take
        { git diff -z --name-only --no-renames --cached "$MB" -- &&
          git diff -z --name-only --no-renames -- &&
          git ls-files -z --others --exclude-standard; } > "$W/changed.z" \
            || die "git could not list the changes"
        while IFS= read -r -d '' p; do take_path "$p"; done < "$W/changed.z"
    fi
    sort -u "$W/changed.raw" > "$W/changed"
    sort -u "$W/unsafe" > "$W/unsafe.u"
    if grep -Eq '^(src|include|tests)/' "$W/changed"; then scan_includes; fi
    while IFS= read -r p; do route_path "$p"; done < "$W/changed"
    while IFS= read -r p; do full "$p" "unusual characters in the name (not used in any command)"; done < "$W/unsafe.u"
    [ -f "$W/unknown" ] && full "(unknown)" "the change cannot be known"
    # The working tree alone, on a branch with commits of its own: those
    # commits are not part of this change, and the decision says so.
    AHEAD=0; MAINREF=
    if [ -z "$FILES" ] && [ -z "$BASE" ] && [ ! -f "$W/unknown" ]; then
        for r in main origin/main; do
            if git rev-parse -q --verify "$r^{commit}" >/dev/null 2>&1; then MAINREF=$r; break; fi
        done
        [ -n "$MAINREF" ] && AHEAD=$(git rev-list --count "$MAINREF..HEAD" 2>/dev/null || echo 0)
    fi
fi

# ---- the smoke suite --------------------------------------------------------------
#
# $W/smoke: "<workflow number> <key>" per line; $W/cases.<n>: the cases of
# program n; $W/run.<n>: the arguments of @run n, NUL-separated.  Keys are
# program names, @run<n> and @node.  Every word must be safe_word.

[ -f "$SMOKE_LIST" ] || die "no smoke list $SMOKE_LIST"
: > "$W/smoke"; : > "$W/workflows"; : > "$W/smoke_bins"; : > "$W/node.smoke"
wf=0; nrun=0; ln=0
bad_list() { die "$SMOKE_LIST:$ln: $*"; }
set -f
while IFS= read -r line || [ -n "$line" ]; do
    ln=$((ln + 1))
    case $line in
    "## "*) wf=$((wf + 1)); echo "$wf ${line#\#\# }" >> "$W/workflows"; continue ;;
    \#*|"") continue ;;
    esac
    [ $wf -gt 0 ] || bad_list "a check before the first ## workflow"
    set -- $line
    case $1 in
    @run)
        shift; [ $# -gt 0 ] || bad_list "@run of nothing"
        case $1 in -*) bad_list "a command cannot begin with -" ;; esac
        nrun=$((nrun + 1)); echo "$wf @run$nrun" >> "$W/smoke"
        for a in "$@"; do
            case $a in '$BUILD') a=$BUILD ;; '$BUILD/'*) a=$BUILD/${a#\$BUILD/} ;; esac
            safe_word "$a" || bad_list "not a plain word: $(shown "$a")"
            printf '%s\0' "$a"
        done > "$W/run.$nrun" ;;
    @node)
        shift; echo "$wf @node" >> "$W/smoke"
        for f in "$@"; do
            ok=1; case $f in -*|*[!A-Za-z0-9._-]*|*..*) ok=0 ;; *.test.js) ;; *) ok=0 ;; esac
            [ $ok -eq 1 ] || bad_list "@node takes names of tests/web/*.test.js: $(shown "$f")"
            echo "$f" >> "$W/node.smoke"
        done ;;
    *)  b=$1; shift
        { safe_path "$b" && case $b in *..*) false ;; esac; } || bad_list "not a test program name: $(shown "$b")"
        for a in "$@"; do
            case $a in *[!A-Za-z0-9_]*) bad_list "a case is a test name or part of one: $(shown "$a")" ;; esac
        done
        echo "$wf $b" >> "$W/smoke"; echo "$b" >> "$W/smoke_bins"
        key=$(echo "$b" | tr / _)
        if [ $# -eq 0 ]; then echo "*" >> "$W/cases.$key"; else printf '%s\n' "$@" >> "$W/cases.$key"; fi ;;
    esac
done < "$SMOKE_LIST"
set +f
[ "$wf" -gt 0 ] || die "$SMOKE_LIST names no workflow"

# ---- the jobs -----------------------------------------------------------------------
#
# A job: $W/jobs/<n>.label (shown), <n>.argv (the command, NUL-separated
# arguments, run without a shell).

FULL=0; [ -s "$W/full" ] && FULL=1
sed '/^$/d' "$W/node" | sort -u > "$W/node.need"   # chosen by the change, before the fallback adds all
if [ $FULL -eq 1 ]; then echo "$ALL_BINS" > "$W/bins"; ls tests/web/*.test.js 2>/dev/null | sed 's|.*/||' >> "$W/node"; fi
sort -u "$W/bins" | sed '/^$/d' > "$W/bins.u"
sort -u "$W/ui" | sed '/^$/d' > "$W/ui.u"
in_list() { grep -Fqx -- "$1" "$2"; }
NJOB=0
: > "$W/jobs/list"; : > "$W/keyjobs"
job() {  # key, label, -- argv...
    local key=$1 label=$2; shift 3
    NJOB=$((NJOB + 1)); printf '%s\n' "$label" > "$W/jobs/$NJOB.label"
    printf '%s\0' "$@" > "$W/jobs/$NJOB.argv"
    echo "$NJOB" >> "$W/jobs/list"; echo "$key $NJOB" >> "$W/keyjobs"
}
argv_of() { local a out=""; while IFS= read -r -d '' a; do out="$out $(shown "$a")"; done < "$1"; echo "${out# }"; }
# the smoke programs (whole when they are also among the changed ones)
for b in $(sort -u "$W/smoke_bins"); do
    in_list "$b" "$W/bins.u" && continue
    key=$(echo "$b" | tr / _)
    if in_list '*' "$W/cases.$key"; then
        job "$b" "smoke  $b" -- "$BUILD/tests/$b"
    else
        set -- $(sort -u "$W/cases.$key")
        job "$b" "smoke  $b [$*]" -- "$BUILD/tests/$b" "$@"
    fi
done
i=1
while [ $i -le $nrun ]; do
    NJOB=$((NJOB + 1)); cp "$W/run.$i" "$W/jobs/$NJOB.argv"
    echo "smoke  $(argv_of "$W/run.$i")" > "$W/jobs/$NJOB.label"
    echo "$NJOB" >> "$W/jobs/list"; echo "@run$i $NJOB" >> "$W/keyjobs"
    i=$((i + 1))
done
# the changed programs
for b in $(cat "$W/bins.u"); do
    if in_list "$b" "$W/smoke_bins"; then job "$b" "smoke+ $b" -- "$BUILD/tests/$b"; else job "$b" "change $b" -- "$BUILD/tests/$b"; fi
done
# page unit tests: browser-free, Node only
NODE_FILES=$(cat "$W/node.smoke" "$W/node" | sort -u | sed '/^$/d')
if [ -n "$NODE_FILES" ]; then
    if have_node; then
        set -- $NODE_FILES
        job @node "node   $*" -- node --test $(for f in "$@"; do echo "tests/web/$f"; done)
    else
        echo "page unit tests SKIPPED: no node ($(echo $NODE_FILES))" >> "$W/notes"
    fi
fi
[ -s "$W/selftest" ] && job selftest "change tools/test/selftest.sh" -- bash tools/test/selftest.sh

# browser tests, one after another after the rest; $W/ui.run: those to run
cp "$W/ui.u" "$W/ui.run"
if [ -s "$W/ui.run" ]; then
    case $UI in
    0)  echo "browser tests not run (UI=0): $(echo $(cat "$W/ui.run"))" >> "$W/notes"; : > "$W/ui.run" ;;
    1)  ;;
    *)  if ! have_node || ! have_browser; then
            echo "browser tests SKIPPED, no node and $(browser_label) here: $(echo $(cat "$W/ui.run"))" >> "$W/notes"; : > "$W/ui.run"
        fi ;;
    esac
fi

# ---- the decision -------------------------------------------------------------------
#
# What testing this change needs, read off the routing above (no second
# classification): the scope, why, the exact command that runs it and when
# to stop.  `make check` with that command runs the smoke suite and the
# selection; when the routing falls back to every test program it runs all
# of them, so `make test` after it would only repeat it.

decide() {
    local nb nn np w odd="" fw="" n
    nb=$(wc -l < "$W/bins.u" | tr -d ' ')
    nn=$(wc -l < "$W/node.need" | tr -d ' ')
    np=$(cat "$W/changed" "$W/unsafe.u" | wc -l | tr -d ' ')
    UI_NEED=$(echo $(cat "$W/ui.u"))
    NODE_NEED=$nn
    # the command: what was asked for, with UI=1 when browser tests are
    # needed.  Only words that are exact on a shell and a make command line
    # (safe_path) go into it, never a lossy ? form that could glob or name
    # other files: a BASE such as main~1 is given as its commit; a FILES or
    # SMOKE_LIST name that cannot be carried exactly gets no command at all.
    NEXT="make check"; NO_NEXT=""
    if [ -n "$FILES" ]; then
        set -f
        for w in $FILES; do
            if safe_path "${w#./}"; then fw="$fw ${w#./}"; else odd="$odd $(shown "$w")"; fi
        done
        set +f; fw=${fw# }
        case $fw in *" "*) NEXT="$NEXT FILES=\"$fw\"" ;; *) NEXT="$NEXT FILES=$fw" ;; esac
        [ -n "$odd" ] && NO_NEXT="FILES has name(s) no printed command can carry exactly (characters outside [A-Za-z0-9._/@+-], shown here with ?:$odd); do not copy them into a command. Let git name the change instead: make check-plan (uncommitted) or make check-plan BASE=main (committed), where such names fall back to every test; or rename the files"
    elif [ -n "$BASE" ]; then
        if safe_path "$BASE"; then NEXT="$NEXT BASE=$BASE"; else NEXT="$NEXT BASE=$(git rev-parse "$MB")"; fi
    fi
    [ "$BUILD" != build ] && NEXT="$NEXT BUILD=$BUILD"
    if [ "$SMOKE_LIST" != tools/test/smoke.list ]; then
        if safe_path "$SMOKE_LIST"; then NEXT="$NEXT SMOKE_LIST=$SMOKE_LIST"
        else NO_NEXT="${NO_NEXT:+$NO_NEXT; and }SMOKE_LIST has characters outside [A-Za-z0-9._/@+-]: copy the list to a plain path and give that"; fi
    fi
    [ -n "$UI_NEED" ] && NEXT="$NEXT UI=1"
    [ -n "$NO_NEXT" ] && NEXT=""

    local parts=""
    [ "$nb" -gt 0 ] && parts="$parts, $nb test program(s) of the change"
    [ -s "$W/selftest" ] && parts="$parts, the self-test of tools/test"
    [ "$nn" -gt 0 ] && parts="$parts, the page's Node unit tests"
    if [ -n "$UI_NEED" ]; then parts="$parts, browser tests: $UI_NEED"
    else parts="$parts; no browser tests (no file the browser tests load changed)"; fi

    if [ "$FULL" -eq 1 ]; then
        n=$(wc -l < "$W/full" | tr -d ' ')
        SCOPE="full-native"; [ -n "$UI_NEED" ] && SCOPE="full-native+browser"
        DESC="every test program ($(echo "$ALL_BINS" | wc -l | tr -d ' ')), the smoke suite"
        if [ -n "$UI_NEED" ]; then DESC="$DESC, the page's Node unit tests, browser tests: $UI_NEED"
        else DESC="$DESC; no browser tests (no file the browser tests load changed)"; fi
        WHY="falls back to every test: $(head -3 "$W/full" | sed 's/$/;/' | tr '\n' ' ' | sed 's/; $//')"
        [ "$n" -gt 3 ] && WHY="$WHY; and $((n - 3)) more"
        [ -n "$UI_NEED" ] && WHY="$WHY; and page files changed: $(grep 'browser test' "$W/route" | sed 's/[[:space:]]*->.*//' | head -3 | tr '\n' ' ' | sed 's/ $//')"
    elif [ -n "$UI_NEED" ]; then
        SCOPE="targeted+browser"; DESC="the smoke suite$parts"
        WHY="page files changed: $(grep 'browser test' "$W/route" | sed 's/[[:space:]]*->.*//' | head -3 | tr '\n' ' ' | sed 's/ $//')"
        WHY="$WHY; nothing shared or unknown changed"
    elif [ "$nb" -gt 0 ] || [ -s "$W/selftest" ] || [ "$nn" -gt 0 ]; then
        SCOPE="targeted"; DESC="the smoke suite$parts"
        n=$(grep -cE 'smoke only|nothing to run|not built here' "$W/route")
        WHY="$((np - n)) path(s) routed to their own tests$( [ "$n" -gt 0 ] && echo ", $n with none (smoke only)") (the routing above); nothing shared or unknown changed"
    else
        SCOPE="smoke"; DESC="the smoke suite only$parts"
        if [ "$np" -eq 0 ]; then WHY="nothing changed"
        else WHY="no changed path has tests of its own (documents, scripts run by hand, ...): the smoke suite checks the common workflows"; fi
    fi
    STOP="when it ends with CHECK PASSED this change is tested, for merging and pushing too: do not add make test, make test-ui or make test-full"
    [ "$FULL" -eq 1 ] && STOP="$STOP (here make check runs every test program; make test would only run them again, one at a time)"
    [ -n "$UI_NEED" ] && STOP="$STOP; with UI=1 it fails rather than pass without Node and a browser (Firefox or Chrome)"
    MORE="only for the cases of AGENTS.md, When to do more: a release, a request, threads, locks, ring buffers or memory ownership (make san, make tsan), a finished module phase, long takes, kill -9 or full disks (make test-long), real hardware${NEXT:+; a failure only under parallel load: JOBS=1 $NEXT}"
    [ -n "$NO_NEXT" ] && STOP="nothing to stop on yet: plan again as next: says, and follow that plan"
    BRANCH_NOTE=""
    if [ "${AHEAD:-0}" -gt 0 ]; then
        if [ "$np" -eq 0 ]; then
            SCOPE="none-yet"; DESC="the working tree has no change; the branch is not tested by this plan"
            WHY="this branch has $AHEAD commit(s) not in $MAINREF, and without BASE or FILES committed work is not looked at"
            NEXT="make check-plan BASE=$MAINREF"; NO_NEXT=""
            STOP="decide from that plan; make check here tests the working tree alone (the smoke suite), NOT the branch, and is not enough to merge or push it"
            MORE=""
        else
            BRANCH_NOTE="this branch also has $AHEAD commit(s) not in $MAINREF, NOT part of this plan; for the whole branch (before merging or pushing it): make check-plan BASE=$MAINREF"
            STOP="when it ends with CHECK PASSED the working tree is tested, NOT the branch's $AHEAD commit(s): before merging or pushing the branch, make check-plan BASE=$MAINREF and its next command"
        fi
    fi
}
print_decision() {
    echo "== decision"
    echo "   scope: $SCOPE: $DESC"
    echo "   why:   $WHY"
    if [ -n "$NEXT" ]; then echo "   next:  $NEXT"; else echo "   next:  none: $NO_NEXT"; fi
    echo "   stop:  $STOP"
    [ -n "$MORE" ] && echo "   more:  $MORE"
    [ -n "$BRANCH_NOTE" ] && echo "   note:  $BRANCH_NOTE"
    if [ -n "$UI_NEED" ]; then
        [ "$UI" = 0 ] && echo "   note:  UI=0 was given: the plan above leaves out the browser tests this change needs; make check with UI=0 ends CHECK PARTIAL, not PASSED; the next command runs them"
        { have_node && have_browser; } || echo "   note:  no node and $(browser_label) here: the next command fails on this machine; run it where they are"
    elif [ "$NODE_NEED" -gt 0 ] && ! have_node; then
        echo "   note:  no node here: the page's unit tests cannot run, and make check ends INCOMPLETE"
    fi
    return 0
}
[ "$MODE" != smoke ] && decide

# ---- what to build ------------------------------------------------------------------

TARGETS="$BUILD/libbreadmix.a $BUILD/breadmixd"
for b in $(sort -u "$W/smoke_bins" "$W/bins.u"); do TARGETS="$TARGETS $BUILD/tests/$b"; done
in_list arrange.mjs "$W/ui.run" && TARGETS="$TARGETS $BUILD/tests/test_arrange_rig"

# ---- report the plan ------------------------------------------------------------------

if [ "$MODE" != smoke ]; then
    echo "== change ($WHAT): $(cat "$W/changed" "$W/unsafe.u" | wc -l | tr -d ' ') path(s)"
    if [ -s "$W/route" ]; then sed 's/^/   /' "$W/route"; else echo "   (none: smoke suite only)"; fi
    if [ -z "$FILES" ] && [ -z "$BASE" ] && [ ! -s "$W/changed" ] && [ ! -s "$W/unsafe.u" ]; then
        echo "   (committed work is not looked at; name it with BASE=main or FILES=\"...\")"
    fi
    [ $FULL -eq 1 ] && echo "   => fallback: every test program, because of the paths marked ALL TESTS"
fi
if [ "$MODE" = plan ]; then
    echo "== would build: $TARGETS"
    echo "== would run (JOBS=$JOBS):"
    while read -r n; do echo "   run: $(cat "$W/jobs/$n.label")"; done < "$W/jobs/list"
    while read -r u; do echo "   run: ui     $u"; done < "$W/ui.run"
    [ -s "$W/notes" ] && sed 's/^/   note: /' "$W/notes"
    print_decision
    exit 0
fi
if [ "$MODE" = check ]; then
    echo "== scope: $SCOPE: $DESC"
    [ -n "$UI_NEED" ] && [ "$UI" = 0 ] && echo "   UI=0: the browser tests this change needs are left out ($UI_NEED): a partial check"
    [ -n "$BRANCH_NOTE" ] && echo "   working tree only: $BRANCH_NOTE"
    # browser tests the change needs, asked for with UI=1, and nothing to run them
    if [ "$UI" = 1 ] && [ -s "$W/ui.run" ] && { ! have_node || ! have_browser; }; then
        echo "check: UI=1, and these browser tests need node and $(browser_label), which are not here: $UI_NEED"
        echo "CHECK FAILED: the browser tests could not run (run this command where Node and Firefox or Chrome are)"
        exit 1
    fi
fi

# ---- build, lint -----------------------------------------------------------------------

echo "== logs of this run: $W"
echo "== build ($( [ $FULL -eq 1 ] && echo "library, daemon, every test" || echo "library, daemon, $(sort -u "$W/smoke_bins" "$W/bins.u" | wc -l | tr -d ' ') test programs"))"
[ $FULL -eq 1 ] && TARGETS="all"
t=$(now)
if ! $MAKE --no-print-directory -j"$JOBS" BUILD="$BUILD" $TARGETS > "$W/build.log" 2>&1; then
    cat "$W/build.log"; echo "BUILD FAILED"; exit 1
fi
grep -E ': (warning|error):' "$W/build.log" | head -20
echo "   $(secs $(( $(now) - t )))"
if ! $MAKE --no-print-directory -s lint; then echo "LINT FAILED"; exit 1; fi

# ---- run --------------------------------------------------------------------------------

cat > "$W/run1.sh" <<'EOF'
# run1.sh <dir> <n>: one job, its arguments from <n>.argv, no shell between;
# prints its line when it ends
d=$1; n=$2
now() { if [ -n "${EPOCHREALTIME:-}" ]; then echo "${EPOCHREALTIME/[.,]/}" | cut -c1-13; else echo "$(date +%s)000"; fi; }
argv=()
while IFS= read -r -d '' a; do argv[${#argv[@]}]=$a; done < "$d/$n.argv"
t=$(now)
"${argv[@]}" > "$d/$n.log" 2>&1
rc=$?
ms=$(( $(now) - t ))
echo "$rc $ms" > "$d/$n.res"
if [ $rc -eq 0 ]; then st="ok  "; else st="FAIL"; fi
printf '   %s %7s  %s\n' "$st" "$(awk -v ms=$ms 'BEGIN { printf "%.1fs", ms / 1000 }')" "$(cat "$d/$n.label")"
EOF
echo "== run: $NJOB programs, $JOBS at a time"
t=$(now)
xargs -P "$JOBS" -n 1 bash "$W/run1.sh" "$W/jobs" < "$W/jobs/list"
RUN_MS=$(( $(now) - t ))

fail=0
for n in $(cat "$W/jobs/list"); do
    rc=1; [ -f "$W/jobs/$n.res" ] && read -r rc _ < "$W/jobs/$n.res"
    if [ "$rc" != 0 ]; then
        fail=1; echo; echo "---- FAILED (exit $rc): $(cat "$W/jobs/$n.label")"
        echo "---- $(argv_of "$W/jobs/$n.argv")"
        grep -E 'FAIL|no test matches|error|Error|not ok|failed' "$W/jobs/$n.log" | head -30
        echo "---- whole log: $W/jobs/$n.log"
    fi
done

UI_MS=0
if [ -s "$W/ui.run" ]; then
    UI_JOBS=$(( JOBS > 4 ? 4 : JOBS ))
    : > "$W/jobs/ui.list"
    while read -r u; do
        n=$((NJOB + 1)); NJOB=$n
        echo "$n" >> "$W/jobs/ui.list"
        echo "ui     $u" > "$W/jobs/$n.label"
        echo "$u" > "$W/jobs/$n.name"
        printf '%s\0' env "BREADMIXD=$(abs "$BUILD")/breadmixd" "ARR_RIG=$(abs "$BUILD")/tests/test_arrange_rig" \
            node "tests/web/$u" "$W/shots" > "$W/jobs/$n.argv"
    done < "$W/ui.run"
    NUI=$(wc -l < "$W/jobs/ui.list" | tr -d ' ')
    UI_P=$(( NUI < UI_JOBS ? NUI : UI_JOBS ))
    echo "== browser tests ($UI_P at a time; screenshots in $W/shots)"
    t=$(now)
    xargs -P "$UI_P" -n 1 bash "$W/run1.sh" "$W/jobs" < "$W/jobs/ui.list"
    UI_MS=$(( $(now) - t ))
    for n in $(cat "$W/jobs/ui.list"); do
        rc=1; [ -f "$W/jobs/$n.res" ] && read -r rc _ < "$W/jobs/$n.res"
        if [ "$rc" != 0 ]; then
            fail=1; echo "---- FAILED: $(cat "$W/jobs/$n.name")"; grep -E 'not ok|FAIL|Error' "$W/jobs/$n.log" | head -30
            echo "---- whole log: $W/jobs/$n.log"
        fi
    done
fi

# ---- the workflows --------------------------------------------------------------------

job_ok() {  # key -> 0 passed, 1 failed, 2 not run
    local n rc
    n=$(awk -v k="$1" '$1 == k { print $2; exit }' "$W/keyjobs")
    [ -n "$n" ] || return 2
    read -r rc _ < "$W/jobs/$n.res" 2>/dev/null || return 1
    [ "$rc" = 0 ]
}
echo "== workflows of the smoke suite"
while read -r i name; do
    st="ok  "
    for k in $(awk -v i="$i" '$1 == i { print $2 }' "$W/smoke"); do
        job_ok "$k"; r=$?
        if [ $r -eq 1 ]; then st="FAIL"; break; elif [ $r -eq 2 ]; then st="SKIP"; fi
    done
    printf '   %s %2d %s\n' "$st" "$i" "$name"
done < "$W/workflows"

[ -s "$W/notes" ] && sed 's/^/   note: /' "$W/notes"
TOTAL=$(( $(now) - T0 ))
if [ $fail -ne 0 ]; then
    echo "CHECK FAILED in $(secs $TOTAL) (logs: $W)"
    [ "$MODE" = check ] && echo "   next: fix it, then run the same command again; a test that fails only under parallel load: ${NEXT:+JOBS=1 $NEXT}${NEXT:-the same with JOBS=1}"
    exit 1
fi
# Tests the change needs that did not run (no node or firefox, UI=auto) are
# not a pass.  UI=0 leaves them out on purpose, and says so.
missing=""
if [ "$MODE" = check ]; then
    if [ -n "$UI_NEED" ] && [ "$UI" != 0 ] && [ ! -s "$W/ui.run" ]; then missing="browser tests ($UI_NEED)"; fi
    if [ "$NODE_NEED" -gt 0 ] && ! have_node; then missing="${missing:+$missing, }the page's Node unit tests"; fi
fi
if [ -n "$missing" ]; then
    echo "CHECK INCOMPLETE in $(secs $TOTAL): what ran passed, but this change needs $missing, which could not run here (no node or $(browser_label))"
    echo "   not a pass: run ${NEXT:-it} where Node and Firefox or Chrome are"
    exit 3
fi
TIMES="(tests $(secs $RUN_MS)$( [ $UI_MS -gt 0 ] && echo ", browser $(secs $UI_MS)"))"
# UI=0 with browser tests the change needs: a waiver asked for, exit 0, but
# not a pass of the change
if [ "$MODE" = check ] && [ -n "$UI_NEED" ] && [ "$UI" = 0 ]; then
    echo "CHECK PARTIAL in $(secs $TOTAL) $TIMES: what ran passed; left out on purpose (UI=0): the browser tests this change needs: $UI_NEED"
    echo "   not a pass of scope $SCOPE, and not ready to merge or push: run ${NEXT:-it with UI=1} where Node and Firefox or Chrome are"
    exit 0
fi
if [ "$MODE" = check ] && [ "${AHEAD:-0}" -gt 0 ]; then
    echo "CHECK PASSED in $(secs $TOTAL) $TIMES for the WORKING TREE ONLY: the branch's $AHEAD commit(s) not in $MAINREF are NOT tested"
    echo "   before merging or pushing the branch: make check-plan BASE=$MAINREF, and run its next command"
    exit 0
fi
echo "CHECK PASSED in $(secs $TOTAL) $TIMES"
[ "$MODE" = check ] && echo "   scope $SCOPE passed: this change is tested, for merging and pushing too; no make test, make test-ui or make test-full (more only for the cases of AGENTS.md, When to do more)"
exit 0
