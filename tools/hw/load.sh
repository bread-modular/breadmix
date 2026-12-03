#!/bin/sh
# load.sh - something for the machine to do while a hardware run is on: builds
# BreadMix over and over into a directory of its own, with as many jobs as
# there are processors, for SECONDS seconds.
#
# usage: tools/hw/load.sh SECONDS
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
cd "$root" || exit 1
end=$(( $(date +%s) + ${1:-60} ))
n=0
while [ "$(date +%s)" -lt "$end" ]; do
    rm -r build-load 2>/dev/null
    make -j"$(nproc)" BUILD=build-load all > /dev/null 2>&1
    n=$((n + 1))
done
rm -r build-load 2>/dev/null
echo "$n builds"
