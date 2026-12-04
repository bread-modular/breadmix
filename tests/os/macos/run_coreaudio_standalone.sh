#!/usr/bin/env bash
# Run from the repository root; no daemon, hardware stream, or TCC prompt.
set -euo pipefail
scratch=$(mktemp -d "${TMPDIR:-/tmp}/breadmix-ca.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
mkdir "$scratch/audio" "$scratch/privacy"
printf 'int bm_macos_capture_authorize(void);\n' >"$scratch/privacy/capture_auth.h"
cat >"$scratch/privacy/stub.c" <<'EOF'
#include "capture_auth.h"
int bm_macos_capture_authorize(void) { return 0; }
EOF
flags=(-pthread)
if [[ -n ${SANITIZERS:-} ]]; then
    flags+=(-fsanitize="$SANITIZERS" -fno-omit-frame-pointer)
fi
for test in test_coreaudio_sim test_coreaudio_list; do
    "${CC:-clang}" -std=c11 -O1 -g -Wall -Wextra -Werror -Wpedantic -Wshadow \
        -Wmissing-prototypes -Wstrict-prototypes -Wvla -ffp-contract=off -pthread \
        "${flags[@]}" -Iinclude -Itests -I"$scratch/audio" \
        src/os/macos/audio/*.c src/core/util.c src/os/posix/platform_posix.c \
        "$scratch/privacy/stub.c" "tests/os/macos/$test.c" \
        -framework CoreAudio -framework CoreFoundation -o "$scratch/$test"
    "$scratch/$test"
done
