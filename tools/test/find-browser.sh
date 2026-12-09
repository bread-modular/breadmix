#!/bin/sh
# tools/test/find-browser.sh - print the path of a headless browser for UI tests.
# Honors BROWSER, FIREFOX or CHROME when set (without falling back); otherwise
# tries Firefox, then Chrome/Chromium on PATH and in macOS /Applications.
set -u

resolve_bin() {
    case $1 in
    "") return 1 ;;
    */*) [ -f "$1" ] && [ -x "$1" ] && printf '%s\n' "$1" && return 0; return 1 ;;
    *)   command -v "$1" 2>/dev/null ;;
    esac
}

if [ -n "${BROWSER:-}" ]; then resolve_bin "$BROWSER"; exit $?; fi
if [ -n "${FIREFOX:-}" ]; then resolve_bin "$FIREFOX"; exit $?; fi
if [ -n "${CHROME:-}" ]; then resolve_bin "$CHROME"; exit $?; fi

for b in \
    firefox \
    "/Applications/Firefox.app/Contents/MacOS/firefox" \
    google-chrome \
    google-chrome-stable \
    chromium \
    chromium-browser \
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome" \
    "/Applications/Chromium.app/Contents/MacOS/Chromium"
do
    if resolve_bin "$b"; then exit 0; fi
done
exit 1
