#!/bin/sh
# Run from the checkout after make build. No microphone or browser is required.
set -eu
out=$1
tmp=${TMPDIR:-/tmp}
scratch=$(mktemp -d "${tmp%/}/breadmix-app-test.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
app="$scratch/Moved BreadMix.app"
ditto "$out/BreadMix.app" "$app"
codesign --verify --deep --strict "$app"
resources="$app/Contents/Resources"
for f in BreadMix.icns StatusIcon.png web/index.html third_party/lame/NOTICE.md third_party/lame/COPYING; do
    test -s "$resources/$f"
done
(cd "$resources/third_party/lame" && shasum -a 256 -c SHA256)
xcrun swiftc -module-cache-path "$out/swift-cache" src/os/macos/desktop/Daemon.swift \
    tests/os/macos/desktop/Smoke.swift -o "$scratch/smoke"
(cd "$scratch" && "$scratch/smoke" "$scratch")

# Give the probe the same on-disk app metadata and embedded helper metadata
# as a shipped build. It tests launch classification without opening a prompt.
fixture="$scratch/Capture Fixture.app/Contents"
mkdir -p "$fixture/MacOS"
cp "$app/Contents/Info.plist" "$fixture/Info.plist"
cp "$app/Contents/MacOS/BreadMix" "$fixture/MacOS/BreadMix"
privacy=src/os/macos/privacy
xcrun clang -fobjc-arc -Iinclude -I"$privacy" -framework Foundation \
    "-Wl,-sectcreate,__TEXT,__info_plist,$privacy/Info.plist" \
    tests/os/macos/desktop/CaptureProbe.m -o "$fixture/MacOS/breadmixd"
"$fixture/MacOS/breadmixd" "$fixture/MacOS/breadmixd" "$fixture/MacOS/BreadMix"
