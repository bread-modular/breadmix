#!/bin/sh
# Assemble and sign the desktop app after make builds its native engine.
set -eu
out=$1
native=$2
minimum=$3
identity=$4
sources=src/os/macos/desktop
lame=libbreadmix-lame.0.dylib
stage=$(mktemp -d "$out/.macos-app.XXXXXX")
trap 'rm -rf "$stage"' EXIT
app=$stage/BreadMix.app
contents=$app/Contents
res=$contents/Resources
licenses=$res/third_party/lame
mkdir -p "$contents/MacOS" "$contents/Frameworks" "$licenses" "$stage/BreadMix.iconset" "$out/swift-cache"

cp "$sources/Info.plist" "$contents/Info.plist"
/usr/libexec/PlistBuddy -c "Add :LSMinimumSystemVersion string $minimum" "$contents/Info.plist"
plutil -lint "$contents/Info.plist"
cp "$native/breadmixd" "$contents/MacOS/"
cp "$native/lib/$lame" "$contents/Frameworks/"
install_name_tool -rpath '@loader_path/lib' '@loader_path/../Frameworks' "$contents/MacOS/breadmixd"
cp -R web "$res/"
cp third_party/lame/lame-3.100.tar.gz third_party/lame/SHA256 third_party/lame/NOTICE.md "$licenses/"
tar -xOzf "$licenses/lame-3.100.tar.gz" lame-3.100/COPYING > "$licenses/COPYING"
cp tools/build/lame.sh "$licenses/build.sh"

arch=$(uname -m)
xcrun swiftc -target "$arch-apple-macosx$minimum" -module-cache-path "$out/swift-cache" -O \
    "$sources/Daemon.swift" "$sources/MenuApp.swift" -o "$contents/MacOS/BreadMix"
xcrun swiftc -module-cache-path "$out/swift-cache" -O tools/build/macos-icons.swift -o "$stage/draw-icons"
"$stage/draw-icons" "$stage/BreadMix.iconset" "$res/StatusIcon.png"
iconutil -c icns -o "$res/BreadMix.icns" "$stage/BreadMix.iconset"

# The SDK can raise the minimum below our feet; never ship a misleading plist.
for binary in "$contents/MacOS/BreadMix" "$contents/MacOS/breadmixd" "$contents/Frameworks/$lame"; do
    actual=$(xcrun vtool -show-build "$binary" | awk '$1 == "minos" || $1 == "version" { print $2; exit }')
    if ! awk -v actual="$actual" -v minimum="$minimum" 'BEGIN {
        if (actual == "") exit 1
        split(actual, a, "."); split(minimum, m, ".")
        for (i = 1; i <= 3; i++) {
            if (a[i]+0 > m[i]+0) exit 1
            if (a[i]+0 < m[i]+0) break
        }
    }'; then
        echo "Unexpected minimum macOS version for $binary: ${actual:-unknown} (app declares $minimum)" >&2
        exit 1
    fi
done

# Sign nested code before sealing the bundle. Ad-hoc signing is for local use.
sign() {
    if [ "$identity" = - ]; then
        codesign --force --sign - --timestamp=none "$@"
    else
        codesign --force --sign "$identity" --timestamp --options runtime "$@"
    fi
}
sign "$contents/Frameworks/$lame"
sign --entitlements "$sources/AudioInput.entitlements" "$contents/MacOS/breadmixd"
sign --entitlements "$sources/AudioInput.entitlements" "$app"
codesign --verify --deep --strict "$app"

rm -rf "$out/BreadMix.app"
mv "$app" "$out/BreadMix.app"
printf 'Built %s/BreadMix.app\n' "$out"
