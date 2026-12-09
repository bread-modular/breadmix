# BreadMix build. C11, system libraries and the bundled LAME encoder.
# The upstream LAME configure step runs offline from the checked-in archive.
#
#   make            build build/libbreadmix.a, build/breadmixd and the tests
#   make build      build the macOS menu bar app in build/BreadMix.app
#   make dist       build a relocatable tarball in build/dist/
#   make check      after a fix: lint, the smoke suite (seconds) and the tests
#                   of what changed in the working tree (docs/TESTING.md).
#                   BASE=main: everything since main, commits too.
#                   FILES="src/mixer/mixer.c ...": these paths.  UI=0: no browser.
#   make smoke      only the smoke suite (tools/test/smoke.list)
#   make check-plan what `make check` would build and run, nothing run
#   make test       build, lint, run every unit test and a daemon smoke run
#   make test-ui    the page's tests: Node unit tests, then headless Firefox or Chrome
#   make test-full  make test and make test-ui
#   make san        the same under AddressSanitizer + UBSan   (build-san/)
#   make tsan       the same under ThreadSanitizer            (build-tsan/)
#   make soak       8 h x 16 tracks through the dummy backend, fast mode
#   make test-long  the recorder's long tests: an 8 h 20 min x 16 track take
#                   written to disk and verified (78 GB under LONG_TMP, removed
#                   afterwards), hundreds of kill -9 runs, a real full disk;
#                   and the automation log's: 8 h of constant controller
#                   movement on 51 parameters (70 GB), kill -9;
#                   and playback's: a take of that size played with seeks;
#                   and the arrangement view on an 8 h take (75 GB, removed),
#                   with frame times in Firefox when that and Node are there;
#                   and the whole daemon: 8 h 20 min x 16 tracks with 146
#                   million controller moves, a browser looking on, played
#                   back and compared (82 GB); kill -9 of breadmixd; a full
#                   disk under it
#   make clean      remove every build directory
#
# Sources are discovered with wildcards, so adding a .c file under src/ or a
# tests/test_*.c file never needs a Makefile edit (see docs/ARCHITECTURE.md,
# "Module map").

CC      ?= cc
BUILD   ?= build
OPT     ?= -O2
WERROR  ?= 1
SAN     ?=

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Linux)
  OS_DIRS := posix linux
  NATIVE_RUN_BACKEND := alsa
else ifeq ($(UNAME_S),Darwin)
  OS_DIRS := posix macos
  NATIVE_RUN_BACKEND := coreaudio
else
  OS_DIRS :=
  NATIVE_RUN_BACKEND := dummy
endif

WARN := -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes \
        -Wmissing-prototypes -Wvla
ifeq ($(WERROR),1)
  WARN += -Werror
endif

# -ffp-contract=off: no fused multiply-add, so float results (test signals,
# sample conversion) are bit-identical across compilers and CPUs.
ALL_CFLAGS  := -std=c11 $(OPT) -g $(WARN) -ffp-contract=off -pthread \
               -Iinclude -MMD -MP $(SAN) $(CFLAGS)
ALL_LDFLAGS := -pthread $(SAN) $(LDFLAGS)
# Every function is bound when the program starts, not at its first call:
# the first call of sin() or powf() would otherwise be resolved on the
# audio thread. Modern Darwin toolchains use chained fixups (eager binding);
# their linker deprecates -bind_at_load.
ifeq ($(UNAME_S),Linux)
  ALL_LDFLAGS += -Wl,-z,now
endif
ALL_LDLIBS  := -lm $(LDLIBS)
ifeq ($(UNAME_S),Darwin)
  ALL_LDLIBS += -framework CoreAudio -framework CoreMIDI -framework CoreFoundation \
                -framework AudioUnit -framework AudioToolbox \
                -framework AVFoundation -framework Foundation -framework Security
  ALL_OBJCFLAGS := $(ALL_CFLAGS) -fobjc-arc -fblocks $(OBJCFLAGS)
  DARWIN_OBJC_SRCS := $(wildcard src/os/macos/privacy/*.m)
  DARWIN_OBJC_TEST_SRCS := $(sort $(wildcard tests/os/macos/test_*.m))
  # When the privacy adapter is built, require its usage description rather
  # than silently linking a bare executable that cannot request consent.
  ifneq ($(DARWIN_OBJC_SRCS),)
    DAEMON_INFO_PLIST := src/os/macos/privacy/Info.plist
    DAEMON_LDFLAGS := -Wl,-sectcreate,__TEXT,__info_plist,$(DAEMON_INFO_PLIST)
  endif
endif

# Everything under src/ goes into the library, except OS directories that do
# not belong to this OS and the daemon's main().
PORTABLE_SRCS := $(shell find src -name '*.c' -not -path 'src/os/*' -not -path 'src/daemon/*' | sort)
OS_SRCS       := $(foreach d,$(OS_DIRS),$(shell find src/os/$(d) -name '*.c' 2>/dev/null | sort))
LIB_SRCS      := $(PORTABLE_SRCS) $(OS_SRCS)
DAEMON_SRCS   := $(shell find src/daemon -name '*.c' | sort)
TEST_SRCS     := $(sort $(wildcard tests/test_*.c)) \
                 $(foreach d,$(OS_DIRS),$(sort $(wildcard tests/os/$(d)/test_*.c)))

LIB_OBJS    := $(LIB_SRCS:%.c=$(BUILD)/obj/%.o) $(DARWIN_OBJC_SRCS:%.m=$(BUILD)/obj/%.o)
DAEMON_OBJS := $(DAEMON_SRCS:%.c=$(BUILD)/obj/%.o)
TEST_BINS   := $(TEST_SRCS:%.c=$(BUILD)/%) $(DARWIN_OBJC_TEST_SRCS:%.m=$(BUILD)/%)
LIB         := $(BUILD)/libbreadmix.a
DAEMON      := $(BUILD)/breadmixd

LAME_VENDOR := third_party/lame
LAME_WORK   := $(BUILD)/vendor/lame
LAME_HEADER := $(LAME_WORK)/lame-3.100/include
# The script starts its own upstream make, so do not mark this recipe recursive.
LAME_MAKE   := $(MAKE)
LAME_INPUTS := $(LAME_VENDOR)/lame-3.100.tar.gz $(LAME_VENDOR)/SHA256 tools/build/lame.sh
ifeq ($(UNAME_S),Darwin)
  LAME_NAME := libbreadmix-lame.0.dylib
  DAEMON_RPATH := -Wl,-rpath,@loader_path/lib
else ifeq ($(UNAME_S),Linux)
  LAME_NAME := libbreadmix-lame.so.0
  DAEMON_RPATH := -Wl,-rpath,'$$ORIGIN/lib'
else
  $(error BreadMix's bundled encoder builds on Linux and macOS)
endif
LAME_LIB := $(BUILD)/lib/$(LAME_NAME)
TEST_RPATH := -Wl,-rpath,$(abspath $(BUILD)/lib)

.PHONY: all test tests lint san tsan soak test-long run clean check smoke check-plan test-ui test-full dist
.DEFAULT_GOAL := all

all: $(LIB) $(DAEMON) tests

$(LAME_LIB): $(LAME_INPUTS)
	sh tools/build/lame.sh "$(abspath $(LAME_VENDOR))" "$(abspath $(LAME_WORK))" \
	    "$(abspath $(BUILD)/lib)" "$(UNAME_S)" "$(CC)" "$(LAME_MAKE)"

$(BUILD)/obj/src/export/export_mp3.o: $(LAME_LIB)
$(BUILD)/obj/src/export/export_mp3.o: BACKEND_FLAGS += -I$(LAME_HEADER)

# Keep the desktop build separate so a normal CLI build cannot accidentally
# supply binaries compiled for a different macOS deployment target.
.PHONY: build test-macos-app
ifeq ($(UNAME_S),Darwin)
MACOS_APP_MIN := 13.0
MACOS_APP_NATIVE := $(BUILD)/macos-native
MACOS_SIGN_IDENTITY ?= -
build:
	+MACOSX_DEPLOYMENT_TARGET=$(MACOS_APP_MIN) $(MAKE) BUILD="$(MACOS_APP_NATIVE)" SAN= "$(MACOS_APP_NATIVE)/breadmixd"
	sh tools/build/macos-app.sh "$(BUILD)" "$(MACOS_APP_NATIVE)" "$(MACOS_APP_MIN)" "$(MACOS_SIGN_IDENTITY)"
test-macos-app: build
	sh tools/test/macos-app.sh "$(BUILD)"
else
build test-macos-app:
	@echo 'make build creates the macOS app and must run on macOS; use make or make dist here.' >&2; exit 1
endif

DIST_NAME := breadmix-$(UNAME_S)-$(shell uname -m)
dist: $(DAEMON) $(LAME_LIB)
	@set -eu; mkdir -p "$(BUILD)/dist"; \
	stage=$$(mktemp -d "$(BUILD)/dist/.stage.XXXXXX"); trap 'rm -rf "$$stage"' EXIT; \
	root="$$stage/$(DIST_NAME)"; mkdir -p "$$root/lib" "$$root/third_party/lame"; \
	cp "$(DAEMON)" "$$root/breadmixd"; cp "$(LAME_LIB)" "$$root/lib/"; \
	cp -R web docs "$$root/"; cp README.md "$$root/"; \
	cp $(LAME_VENDOR)/lame-3.100.tar.gz $(LAME_VENDOR)/SHA256 $(LAME_VENDOR)/NOTICE.md "$$root/third_party/lame/"; \
	tar -xOzf "$(LAME_VENDOR)/lame-3.100.tar.gz" lame-3.100/COPYING > "$$root/third_party/lame/COPYING"; \
	cp tools/build/lame.sh "$$root/third_party/lame/build.sh"; \
	COPYFILE_DISABLE=1 tar -czf "$$stage/$(DIST_NAME).tar.gz" -C "$$stage" "$(DIST_NAME)"; \
	mv -f "$$stage/$(DIST_NAME).tar.gz" "$(BUILD)/dist/"; \
	echo "$(BUILD)/dist/$(DIST_NAME).tar.gz"

ifeq ($(UNAME_S),Darwin)
# The two providers can land independently; missing factories must not stop
# a dummy-only build. Track presence changes so a reused build is relinked.
  DARWIN_BACKENDS := $(if $(filter src/os/macos/audio/coreaudio.c,$(OS_SRCS)),-DBM_HAVE_COREAUDIO) \
                     $(if $(filter src/os/macos/midi/coremidi.c,$(OS_SRCS)),-DBM_HAVE_COREMIDI)
  BACKENDS_CONFIG := $(BUILD)/obj/src/backend/.darwin-backends
  $(BUILD)/obj/src/backend/backends.o: BACKEND_FLAGS := $(DARWIN_BACKENDS)
  $(BUILD)/obj/src/backend/backends.o: $(BACKENDS_CONFIG)
.PHONY: darwin-backends-force
$(BACKENDS_CONFIG): darwin-backends-force
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(strip $(DARWIN_BACKENDS))' > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi
endif

# The export (src/export/) renders through the offline renderer (src/render/,
# bm_render.h) when that module is in the tree; without it an export answers
# `unsupported`.  Its presence is tracked like the Darwin backends', so a
# reused build directory is rebuilt when it appears.
HAVE_RENDER := $(if $(wildcard src/render/*.c),-DBM_HAVE_RENDER)
RENDER_CONFIG := $(BUILD)/obj/src/export/.render
$(BUILD)/obj/src/export/export_render.o: BACKEND_FLAGS += $(HAVE_RENDER)
$(BUILD)/obj/src/export/export_render.o: $(RENDER_CONFIG)
.PHONY: render-config-force
$(RENDER_CONFIG): render-config-force
	@mkdir -p $(dir $@)
	@printf '%s\n' '$(strip $(HAVE_RENDER))' > $@.tmp
	@if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

# `make run`: the daemon on this machine's sound card, and its page in the
# browser.  The page comes up also when the card cannot be opened (another
# program holds it): the card is then chosen in the page's side panel.
#   make run RUN_BACKEND=dummy      test signals instead of a sound card
#   make run PORT=9000 RUN_ARGS="--sessions /mnt/takes --tracks 16"
#   make run BIND=127.0.0.1         only this machine can open the page
#   make run OPEN=                  do not start a browser
# Other machines on the network can open the page too (BIND=0.0.0.0); there
# is no password.  breadmixd by itself listens on 127.0.0.1 only.
RUN_BACKEND ?= $(NATIVE_RUN_BACKEND)
PORT        ?= 8686
BIND        ?= 0.0.0.0
RUN_HOST    := $(if $(filter 0.0.0.0 127.0.0.1,$(BIND)),localhost,$(BIND))
RUN_ARGS    ?=
OPEN        ?= $(firstword $(shell command -v xdg-open) $(shell command -v open))
run: $(DAEMON)
	@echo "BreadMix: http://$(RUN_HOST):$(PORT)/   (Ctrl-C ends it)"
	@if [ -n "$(OPEN)" ]; then (sleep 1; $(OPEN) http://$(RUN_HOST):$(PORT)/ >/dev/null 2>&1 || true) & fi; \
	exec $(DAEMON) --backend $(RUN_BACKEND) --bind $(BIND) --port $(PORT) --web web $(RUN_ARGS)

tests: $(TEST_BINS)

$(BUILD)/obj/%.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(BACKEND_FLAGS) -c $< -o $@

ifeq ($(UNAME_S),Darwin)
$(BUILD)/obj/src/os/macos/privacy/%.o: src/os/macos/privacy/%.m
	@mkdir -p $(dir $@)
	$(CC) $(ALL_OBJCFLAGS) -c $< -o $@

$(BUILD)/tests/os/macos/%: tests/os/macos/%.m tests/bm_test.h $(LIB) $(LAME_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_OBJCFLAGS) -MF $@.d -Itests $< $(ALL_LDFLAGS) $(TEST_RPATH) $(LIB) $(LAME_LIB) $(ALL_LDLIBS) -o $@
endif

$(LIB): $(LIB_OBJS)
	@mkdir -p $(dir $@)
	@rm -f $@
	$(AR) rcs $@ $^

$(DAEMON): $(DAEMON_OBJS) $(LIB) $(LAME_LIB) $(DAEMON_INFO_PLIST)
ifneq ($(DAEMON_INFO_PLIST),)
	@plutil -lint "$(DAEMON_INFO_PLIST)"
endif
	$(CC) $(ALL_LDFLAGS) $(DAEMON_LDFLAGS) $(DAEMON_RPATH) $(DAEMON_OBJS) $(LIB) $(LAME_LIB) $(ALL_LDLIBS) -o $@

$(BUILD)/tests/%: tests/%.c tests/bm_test.h $(LIB) $(LAME_LIB)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -MF $@.d -Itests $< $(ALL_LDFLAGS) $(TEST_RPATH) $(LIB) $(LAME_LIB) $(ALL_LDLIBS) -o $@

# The portable code must not reach the OS except through bm_platform.h and
# the backend interfaces.  This catches the usual ways of doing so.
LINT_RE := ^[[:space:]]*\#[[:space:]]*include[[:space:]]*<((unistd|pthread|fcntl|dirent|poll|signal|sched|time|termios|semaphore)\.h|(sys|linux|sound|arpa|netinet|net|mach|CoreAudio|CoreMIDI|CoreFoundation|AudioUnit|AudioToolbox|AVFoundation|Foundation|Security|alsa|windows)[/.])
lint:
	@bad=$$(grep -rnE --include='*.c' --include='*.h' '$(LINT_RE)' include src tests \
	        | grep -v -e '^src/os/' -e '^tests/os/'); \
	if [ -n "$$bad" ]; then \
	  echo "lint: OS headers outside src/os/ and tests/os/:"; echo "$$bad"; exit 1; \
	fi; echo "lint: ok (no OS headers in portable code)"

test: all lint
	@fail=0; \
	for t in $(TEST_BINS); do \
	  if ! $$t; then echo "FAILED: $$t"; fail=1; fi; \
	done; \
	echo "== smoke: breadmixd, dummy backend, fast mode"; \
	if ! $(DAEMON) --backend dummy --mode fast --duration 600 --tracks 16 --exercise --no-server; then \
	  echo "FAILED: breadmixd smoke run"; fail=1; \
	fi; \
	if [ $$fail -ne 0 ]; then echo "TESTS FAILED"; exit 1; fi; \
	echo "ALL TESTS PASSED"

# The everyday run (docs/TESTING.md).  The script builds what it runs.  Its
# settings reach it through the environment, never spliced into the command:
# FILES, BASE, UI, JOBS, CHECK_DIR, CHECK_KEEP and SMOKE_LIST given to make
# are exported as they are; BUILD and MAKE are exported here.
check smoke check-plan: export BUILD := $(BUILD)
check smoke check-plan: export MAKE := $(MAKE)
check:
	@tools/test/check.sh check
smoke:
	@tools/test/check.sh smoke
check-plan:
	@tools/test/check.sh plan

# The page: its unit tests under Node, then headless Firefox or Chrome: the page in mock
# mode, the transport bar, the arrangement view and the acceptance walk on a
# real daemon (tests/web/README.md).  Needs Node 22 and Firefox or Chrome.
UI_TESTS := browser transport arrange acceptance
UI_SHOTS ?= $(abspath $(BUILD))/ui-shots
test-ui: $(DAEMON) $(BUILD)/tests/test_arrange_rig
	@command -v node >/dev/null && sh tools/test/find-browser.sh >/dev/null || \
	  { echo "test-ui: needs node and firefox or chrome"; exit 1; }
	@fail=0; \
	if [ "$${JOBS:-0}" = "1" ]; then \
	  node --test tests/web/*.test.js || { echo "FAILED: node unit tests"; fail=1; }; \
	  for t in $(UI_TESTS); do \
	    echo "== tests/web/$$t.mjs"; \
	    if ! BREADMIXD=$(abspath $(DAEMON)) ARR_RIG=$(abspath $(BUILD))/tests/test_arrange_rig \
	         node tests/web/$$t.mjs $(UI_SHOTS); then echo "FAILED: tests/web/$$t.mjs"; fail=1; fi; \
	  done; \
	else \
	  tmp=$$(mktemp -d "$${TMPDIR:-/tmp}/breadmix-ui.XXXXXX"); \
	  trap 'rm -rf "$$tmp"' EXIT INT TERM; \
	  ( node --test tests/web/*.test.js > "$$tmp/unit.log" 2>&1; echo $$? > "$$tmp/unit.rc" ) & \
	  for t in $(UI_TESTS); do \
	    ( BREADMIXD=$(abspath $(DAEMON)) ARR_RIG=$(abspath $(BUILD))/tests/test_arrange_rig \
	      node tests/web/$$t.mjs $(UI_SHOTS) > "$$tmp/$$t.log" 2>&1; echo $$? > "$$tmp/$$t.rc" ) & \
	  done; \
	  wait; \
	  cat "$$tmp/unit.log"; \
	  if [ "$$(cat "$$tmp/unit.rc" 2>/dev/null || echo 1)" != "0" ]; then echo "FAILED: node unit tests"; fail=1; fi; \
	  for t in $(UI_TESTS); do \
	    echo "== tests/web/$$t.mjs"; \
	    cat "$$tmp/$$t.log"; \
	    if [ "$$(cat "$$tmp/$$t.rc" 2>/dev/null || echo 1)" != "0" ]; then echo "FAILED: tests/web/$$t.mjs"; fail=1; fi; \
	  done; \
	  rm -rf "$$tmp"; trap - EXIT INT TERM; \
	fi; \
	if [ $$fail -ne 0 ]; then echo "UI TESTS FAILED"; exit 1; fi; \
	echo "ALL UI TESTS PASSED (screenshots in $(UI_SHOTS))"

test-full: test test-ui

san:
	$(MAKE) BUILD=build-san OPT="-O1 -fno-omit-frame-pointer" \
	  SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined" test

tsan:
	$(MAKE) BUILD=build-tsan OPT="-O1 -fno-omit-frame-pointer" \
	  SAN="-fsanitize=thread" test

soak: all
	$(DAEMON) --backend dummy --mode fast --duration 28800 --tracks 16 --exercise --no-server

# The long tests of the recorder (phase c).  `make test` runs the same test
# binaries in their short form; BM_TEST_LONG=1 turns on what takes minutes
# and gigabytes.  LONG_TMP must be on a real disk with room for the take
# (the long take shortens itself, and says so, when there is less).  The
# last step repeats the full-disk tests on a real 32 MiB file system, a
# tmpfs mounted in a user namespace, where the kernel allows that without
# root; and the daemon as a process on one of 76 MiB (test_integration_kill).
LONG_TMP   ?= $(abspath $(BUILD))/long-tmp
LONG_TESTS := $(filter %/test_rf64 %/test_recover %/test_recover_crash %/test_recorder %/test_recorder_long \
                       %/test_automation_kill %/test_automation_long %/test_playback_long \
                       %/test_arrange_long %/test_integration_long %/test_integration_kill,$(TEST_BINS))
HAVE_BROWSER := $(and $(shell command -v node),$(shell sh tools/test/find-browser.sh))
ARR_BROWSER := $(if $(HAVE_BROWSER),node $(abspath tests/web/arrange.mjs))
INT_WATCH   := $(if $(HAVE_BROWSER),node $(abspath tests/web/watch.mjs))
test-long: all
	@mkdir -p $(LONG_TMP); fail=0; \
	for t in $(LONG_TESTS); do \
	  if ! BM_TEST_LONG=1 BM_TEST_TMPDIR=$(LONG_TMP) BM_ARR_BROWSER="$(ARR_BROWSER)" BM_INT_WATCH="$(INT_WATCH)" $$t; then echo "FAILED: $$t"; fail=1; fi; \
	done; \
	rmdir $(LONG_TMP) 2>/dev/null || { echo "FAILED: test output left in $(LONG_TMP)"; fail=1; }; \
	if unshare -Urm true 2>/dev/null; then \
	  d=$$(mktemp -d /tmp/breadmix-smallfs.XXXXXX); \
	  if ! unshare -Urm sh -c "mount -t tmpfs -o size=32m tmpfs $$d && BM_TEST_SMALLFS=$$d $(BUILD)/tests/test_recorder small_disk"; then \
	    echo "FAILED: small-disk tests"; fail=1; \
	  fi; \
	  if ! unshare -Urm sh -c "mount -t tmpfs -o size=76m tmpfs $$d && BM_TEST_SMALLFS=$$d $(BUILD)/tests/os/posix/test_integration_kill small_disk"; then \
	    echo "FAILED: small-disk test of the daemon"; fail=1; \
	  fi; \
	  rmdir $$d; \
	else \
	  echo "== small-disk tests SKIPPED: no unprivileged mount namespace on this machine"; \
	fi; \
	if [ $$fail -ne 0 ]; then echo "LONG TESTS FAILED"; exit 1; fi; \
	echo "ALL LONG TESTS PASSED"

clean:
	rm -rf build build-san build-tsan

-include $(LIB_OBJS:.o=.d) $(DAEMON_OBJS:.o=.d) $(TEST_BINS:%=%.d)
