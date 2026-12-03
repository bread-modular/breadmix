#!/usr/bin/env bash
# tools/test/selftest.sh - tests of tools/test/check.sh and of the test
# harness's filters (tests/bm_test.h).  `make check` runs it when a file under
# tools/test/ changed; by hand: bash tools/test/selftest.sh
#
#  1. routing: which tests a changed path brings in (plan mode, nothing run)
#  2. what git calls the change: staged, unstaged, untracked, BASE, in a
#     throw-away repository
#  3. failures reach the exit status: a failing command, a case name that
#     matches no test, a test program that does not build, through make too
#  4. safety: run directories are new ones made by mktemp, nothing else in
#     CHECK_DIR is written or removed; names with shell syntax in them (changed
#     paths, the smoke list, BASE) are never run as shell text
#
# Needs build/ built (`make`); writes only under a temporary directory.

set -u
cd "$(dirname "$0")/../.." || exit 2
TOP=$(pwd)
BUILD=${BUILD:-build}
T=$(mktemp -d "${TMPDIR:-/tmp}/breadmix-selftest.XXXXXX") || exit 2
trap 'rm -rf "$T"' EXIT
unset FILES BASE UI SMOKE_LIST
export CHECK_DIR="$T/check" BUILD
pass=0; fail=0
ok()  { pass=$((pass + 1)); }
bad() { fail=$((fail + 1)); echo "  FAIL: $*"; }

plan() { FILES="$1" tools/test/check.sh plan 2>&1; }
# expect <path> <text that must be in its route line> [text that must not]
expect() {
    local out line
    out=$(plan "$1"); line=$(echo "$out" | grep -F -- "$1 " | head -5)
    case $line in *"$2"*) ok ;; *) bad "$1: route should say '$2', says: ${line:-nothing}"; return ;; esac
    if [ $# -gt 2 ]; then case $line in *"$3"*) bad "$1: route should not say '$3': $line" ;; *) ok ;; esac; fi
}

echo "== routing"
expect src/mixer/mixer.c          "module mixer: test_mixer test_mixer_bench"
expect src/mixer/mixer.c          "test_playback_roundtrip"   "ALL TESTS"
expect include/breadmix/bm_rf64.h "module recorder"
expect src/recorder/rf64.c        "os/posix/test_recover_crash"
expect src/server/ws.c            "test_ws"
expect src/server/arrange_routes.c "module arrange"
expect src/arrange/peaks.c        "browser test: arrange.mjs"
expect src/session/take_edits.c   "test_edits"
expect src/json/utf8.c            "test_json"
expect src/transport/source_fade.c "test_source_fade"
expect src/playback/replay_log.c  "test_playback_log"
expect src/automation/capture.c   "os/posix/test_automation_kill"
expect src/midi/parser.c          "test_midi_parser"
expect src/os/linux/audio/pcm_convert.c "os/linux/test_alsa_convert"
expect src/resample/drift.c       "os/linux/test_alsa_sim"
expect src/daemon/main.c          "os/posix/test_breadmixd"
expect src/engine/app.c           "ALL TESTS"
expect src/core/ring.c            "ALL TESTS"
expect include/breadmix/bm_app.h  "ALL TESTS"
expect Makefile                   "ALL TESTS"
expect tests/bm_test.h            "ALL TESTS"
expect src/newmodule/thing.c      "ALL TESTS"
expect some/unknown/file          "ALL TESTS"
expect tests/test_ring.c          "test program: test_ring"
expect tests/test_gone_away.c     "deleted test program"
expect tests/test_playback_util.h "test_playback_app"
expect tests/test_recorder_util.h "os/linux/test_alsa_kernel"
expect tests/web/logic.test.js    "page unit test (node): logic.test.js"
expect tests/web/transport.mjs    "browser test: transport.mjs"
expect tests/web/bidi.mjs         "acceptance.mjs"
expect web/js/strips.js           "browser test: browser.mjs acceptance.mjs" "transport.mjs"
expect web/js/transport.js        "transport.mjs"
expect web/js/timeline.js         "arrange.mjs"
expect web/js/drag.js             "browser test: browser.mjs transport.mjs arrange.mjs"
expect web/js/mock.js             "browser test: browser.mjs"     "acceptance.mjs"
expect web/index.html             "page: node tests/web/*.test.js"
expect web/index.html             "browser.mjs transport.mjs arrange.mjs acceptance.mjs"
expect web/style.css              "browser.mjs transport.mjs arrange.mjs acceptance.mjs"
expect web/js/protocol.js         "browser.mjs transport.mjs arrange.mjs acceptance.mjs"
expect tests/web/drag.test.js     "page unit test (node): drag.test.js"
expect src/os/linux/newthing.c    "ALL TESTS"
expect src/os/posix/platform_posix.c "ALL TESTS"
expect src/os/macos/audio.c       "another OS: not built here"
expect docs/USER_GUIDE.md         "document: smoke only"
expect README.md                  "document: smoke only"
expect tools/hw/run.sh            "smoke only"
expect tools/test/check.sh        "tools/test/selftest.sh"

out=$(plan "docs/USER_GUIDE.md")
case $out in *"run: smoke  test_integration"*) ok ;; *) bad "a document change still runs the smoke suite" ;; esac
case $out in *"run: change"*) bad "a document change runs more than the smoke suite" ;; *) ok ;; esac
out=$(plan "src/core/ring.c")
case $out in *"fallback: every test program"*) ok ;; *) bad "shared code falls back to every test" ;; esac
case $out in *"run: change os/posix/test_integration_kill"*) ok ;; *) bad "the fallback runs os/ tests too" ;; esac
out=$(plan "README.md")
case $out in *"run: node   drag.test.js logic.test.js timeline.test.js"*) ok ;; *) bad "the smoke suite runs the Node tests with drag.test.js" ;; esac
# several browser tests: each one's own build, arrange.mjs's rig among them
out=$(UI=1 FILES="web/js/drag.js" tools/test/check.sh plan 2>&1)
case $out in *"run: ui     arrange.mjs"*"run: ui     browser.mjs"*"run: ui     transport.mjs"*) ok ;; *) bad "drag.js: three browser tests: $out" ;; esac
case $(echo "$out" | grep "would build") in *"tests/test_arrange_rig"*) ok ;; *) bad "drag.js does not build test_arrange_rig for arrange.mjs" ;; esac
out=$(UI=1 FILES="web/style.css" tools/test/check.sh plan 2>&1)
case $out in *"run: ui     acceptance.mjs"*"run: ui     arrange.mjs"*) ok ;; *) bad "style.css: not the browser tests on a real daemon" ;; esac
case $(echo "$out" | grep "would build") in *"tests/test_arrange_rig"*) ok ;; *) bad "style.css does not build test_arrange_rig" ;; esac
out=$(UI=1 FILES="web/js/strips.js" tools/test/check.sh plan 2>&1)
case $(echo "$out" | grep "would build") in *"test_arrange_rig"*) bad "strips.js builds test_arrange_rig for nothing" ;; *) ok ;; esac
out=$(UI=0 FILES="web/js/drag.js" tools/test/check.sh plan 2>&1)
case $(echo "$out" | grep "would build") in *"test_arrange_rig"*) bad "UI=0 builds test_arrange_rig" ;; *) ok ;; esac
out=$(UI=0 FILES=web/js/strips.js tools/test/check.sh plan 2>&1)
case $out in *"run: ui"*) bad "UI=0 runs a browser test" ;; *"browser tests not run (UI=0)"*) ok ;; *) bad "UI=0 says nothing" ;; esac

echo "== what git calls the change"
R=$T/repo
mkdir -p "$R/tools" "$R/tests" "$R/src/mixer" "$R/src/json" "$R/docs"
cp -R tools/test "$R/tools/"
cp tests/*.c tests/*.h "$R/tests/"
echo a > "$R/src/mixer/mixer.c"; echo a > "$R/src/json/utf8.c"; echo a > "$R/docs/x.md"
(
    cd "$R" && git init -q -b main . && git -c user.name=t -c user.email=t@t add -A &&
    git -c user.name=t -c user.email=t@t commit -qm base
) || { bad "cannot make a git repository"; }
gplan() { (cd "$R" && CHECK_DIR="$T/check2" BUILD="$T/b" tools/test/check.sh plan "$@" 2>&1); }
out=$(gplan)
case $out in *"0 path(s)"*"name it with BASE=main"*) ok ;; *) bad "a clean tree: $out" ;; esac
echo b >> "$R/src/mixer/mixer.c"                                   # unstaged
echo b >> "$R/src/json/utf8.c"; (cd "$R" && git add src/json/utf8.c)   # staged
echo new > "$R/docs/new.md"                                           # untracked
out=$(gplan)
for p in src/mixer/mixer.c src/json/utf8.c docs/new.md; do
    case $out in *"$p "*) ok ;; *) bad "working tree change $p not seen" ;; esac
done
(cd "$R" && git add -A && git -c user.name=t -c user.email=t@t commit -qm work)
# staged, then undone in the working tree: the index still differs from HEAD
cp "$R/src/json/utf8.c" "$T/utf8.c"; echo d >> "$R/src/json/utf8.c"
(cd "$R" && git add src/json/utf8.c) && cp "$T/utf8.c" "$R/src/json/utf8.c"
out=$(gplan)
case $out in *"src/json/utf8.c "*"module json"*) ok ;; *) bad "a staged change undone in the working tree is not seen: $out" ;; esac
(cd "$R" && git reset -q src/json/utf8.c)
# untracked names with shell syntax, white space, a new line: never run, all tests
mkdir -p "$R/web"
touch "$R/web/a;touch pwned1;.js" "$R/docs/b \$(touch pwned2).md" "$R/docs/c
d.md" "$R/web/\`touch pwned3\`.js"
out=$(gplan)
n=$(echo "$out" | grep -c "unusual characters in the name")
[ "$n" -eq 4 ] && ok || bad "4 odd untracked names should fall back to every test, $n do: $out"
case $out in *"fallback: every test program"*) ok ;; *) bad "odd names do not fall back to every test" ;; esac
ls "$R" "$R/tools/test" | grep -q '^pwned' && bad "a file name was run as shell" || ok
rm -f "$R"/web/* "$R/docs/b "* "$R/docs/c"*
(cd "$R" && git checkout -q -b topic &&
 echo c >> tests/test_ring.c && git -c user.name=t -c user.email=t@t commit -qam topic)
out=$(gplan)
case $out in *"test_ring.c"*) bad "committed work counted without BASE" ;; *) ok ;; esac
out=$(cd "$R" && BASE=main CHECK_DIR="$T/check2" BUILD="$T/b" tools/test/check.sh plan 2>&1)
case $out in *"tests/test_ring.c"*"test program: test_ring"*) ok ;; *) bad "BASE=main misses the commit: $out" ;; esac
case $out in *"docs/new.md"*) bad "BASE=main shows a file committed before the branch" ;; *) ok ;; esac
(cd "$R" && BASE=no-such-ref CHECK_DIR="$T/check2" BUILD="$T/b" tools/test/check.sh plan >/dev/null 2>&1); rc=$?
[ $rc -eq 2 ] && ok || bad "BASE=no-such-ref should exit 2, exits $rc"
(cd "$R" && BASE='main;touch '"$T"'/pwned4' CHECK_DIR="$T/check2" BUILD="$T/b" tools/test/check.sh plan >/dev/null 2>&1); rc=$?
[ $rc -eq 2 ] && [ ! -e "$T/pwned4" ] && ok || bad "BASE with shell syntax: exit $rc"

echo "== failures reach the exit status"
make --no-print-directory -s BUILD="$BUILD" "$BUILD/tests/test_ring" >/dev/null || bad "cannot build test_ring"
"$BUILD/tests/test_ring" wrap two_threads >/dev/null 2>&1; rc=$?
[ $rc -eq 0 ] && ok || bad "test_ring with two filters exits $rc"
"$BUILD/tests/test_ring" wrap no_such_case >/dev/null 2>&1; rc=$?
[ $rc -eq 2 ] && ok || bad "a filter that matches nothing should exit 2, exits $rc"

smoke_with() {  # list text -> exit status of check.sh smoke; output in $T/out
    printf '%s\n' "$@" > "$T/list"
    SMOKE_LIST="$T/list" JOBS=2 tools/test/check.sh smoke > "$T/out" 2>&1
}
smoke_with "## passes" "test_ring wrap" "@run true"; rc=$?
[ $rc -eq 0 ] && grep -q "CHECK PASSED" "$T/out" && ok || bad "a passing list exits $rc"
smoke_with "## fails" "test_ring wrap" "@run false"; rc=$?
[ $rc -eq 1 ] && grep -q "FAIL  1 fails" "$T/out" && ok || bad "a failing command: exit $rc, $(tail -3 "$T/out")"
smoke_with "## no such case" "test_ring no_such_case"; rc=$?
[ $rc -eq 1 ] && grep -q 'no test matches "no_such_case"' "$T/out" && ok || bad "an unknown case: exit $rc"
smoke_with "## no such program" "test_no_such_program"; rc=$?
[ $rc -eq 1 ] && grep -q "BUILD FAILED" "$T/out" && ok || bad "a program that does not build: exit $rc"
printf '%s\n' "## fails" "@run false" > "$T/list"
SMOKE_LIST="$T/list" make --no-print-directory -s smoke > "$T/out" 2>&1; rc=$?
[ $rc -ne 0 ] && ok || bad "make smoke hides a failure (exit $rc)"

echo "== safety: log directories, names"
printf '%s\n' "## passes" "test_ring wrap" > "$T/list"
SMOKE_LIST="$T/list" CHECK_DIR="$T/one" tools/test/check.sh smoke > "$T/out" 2>&1
d=$(ls -d "$T/one"/run-* 2>/dev/null)
[ -n "$d" ] && [ -f "$d/.breadmix-check-run" ] && [ -f "$d/jobs/1.log" ] && ok || bad "smoke wrote no run directory"
[ -e "$d/includes" ] && bad "smoke scans the includes it does not need" || ok
grep -q "logs of this run: $d" "$T/out" && ok || bad "the run does not say where its logs are"
# CHECK_DIR full of the user's things: nothing of theirs written or removed
L=$T/logs; mkdir -p "$L/mine" "$L/run-19990101-000000-smoke.abcdef"
echo keep > "$L/keep.txt"; echo keep > "$L/mine/f"; echo keep > "$L/run-19990101-000000-smoke.abcdef/f"
for i in 1 2 3; do  # three old runs of this script
    mkdir "$L/run-2000010$i-000000-check.x$i"; echo made > "$L/run-2000010$i-000000-check.x$i/.breadmix-check-run"
done
before=$(cd "$L" && find . | sort)
FILES=web/js/drag.js CHECK_DIR="$L" tools/test/check.sh plan > /dev/null 2>&1
[ "$(cd "$L" && find . | sort)" = "$before" ] && ok || bad "plan wrote into CHECK_DIR"
printf '%s\n' "## passes" "test_ring wrap" > "$T/list"
SMOKE_LIST="$T/list" CHECK_DIR="$L" CHECK_KEEP=2 JOBS=2 tools/test/check.sh smoke > "$T/out" 2>&1; rc=$?
[ $rc -eq 0 ] && ok || bad "smoke into a full CHECK_DIR: exit $rc"
[ "$(cat "$L/keep.txt" "$L/mine/f" "$L/run-19990101-000000-smoke.abcdef/f")" = "keep
keep
keep" ] && ok || bad "a file of the user's in CHECK_DIR was changed or removed"
[ ! -e "$L/run-20000101-000000-check.x1" ] && [ ! -e "$L/run-20000102-000000-check.x2" ] && ok \
    || bad "CHECK_KEEP=2 keeps old runs: $(ls "$L")"
[ -d "$L/run-20000103-000000-check.x3" ] && [ -n "$(ls -d "$L"/run-2*-smoke.* 2>/dev/null | grep -v 1999)" ] && ok \
    || bad "CHECK_KEEP=2 should keep this run and the one before: $(ls "$L")"
echo file > "$T/afile"
CHECK_DIR="$T/afile" tools/test/check.sh smoke > /dev/null 2>&1; rc=$?
[ $rc -eq 2 ] && [ "$(cat "$T/afile")" = file ] && ok || bad "CHECK_DIR that is a file: exit $rc"
# shell syntax in the smoke list or the settings: refused, never run
for l in "test_ring wrap;touch\${IFS}$T/pwned5" "test_ring \$(touch\${IFS}$T/pwned6)" \
         "@run true \$(touch\${IFS}$T/pwned7)" "@run true \`touch\${IFS}$T/pwned8\`" "@node x.test.js;true" \
         "test_ring;true" "@run -rf"; do
    smoke_with "## odd" "$l"; rc=$?
    [ $rc -eq 2 ] && ok || bad "the smoke list line '$l' should be refused (exit 2), exit $rc"
done
FILES=docs/x.md BUILD='build;true' tools/test/check.sh plan >/dev/null 2>&1; rc=$?
[ $rc -eq 2 ] && ok || bad "BUILD with shell syntax: exit $rc"
out=$(FILES='web/$(touch${IFS}'"$T"'/pwned9).js tests/web/a;true;.test.js' tools/test/check.sh plan 2>&1)
[ "$(echo "$out" | grep -c "unusual characters")" -eq 2 ] && ok || bad "FILES with shell syntax: $out"
# the arguments reach the program as they are, one each
printf '%s\n' "## argv" "@run sh $T/argv_probe.sh $T/argv a,b x=1" > "$T/list"
printf '%s\n' 'out=$1; shift; printf "%s|" "$@" > "$out"' > "$T/argv_probe.sh"
SMOKE_LIST="$T/list" JOBS=1 tools/test/check.sh smoke > "$T/out" 2>&1; rc=$?
[ $rc -eq 0 ] && [ "$(cat "$T/argv" 2>/dev/null)" = "a,b|x=1|" ] && ok || bad "@run arguments: exit $rc, got $(cat "$T/argv" 2>/dev/null)"
ls "$T" | grep -q pwned && bad "something was run as shell: $(ls "$T" | grep pwned)" || ok

echo "selftest: $pass passed, $fail failed"
[ $fail -eq 0 ]
