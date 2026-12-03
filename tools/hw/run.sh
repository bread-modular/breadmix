#!/bin/sh
# run.sh - one hardware run: starts breadmixd, drives it with hwrun.mjs,
# stops it, and leaves everything about the run under build/hw/<name>.*:
#
#   <name>.daemon.log   the daemon's output (with the backend's timing report)
#   <name>.jsonl        every status message, with arrival times
#   <name>.summary      hwrun's summary (one JSON object)
#   <name>.proc         /proc/asound hw_params and status of every open stream,
#                       two seconds after the start
#   sessions/<name>/    the session, when the run records
#
# usage: tools/hw/run.sh NAME PORT "DAEMON ARGS" "HWRUN ARGS"
# e.g.   tools/hw/run.sh pch0 8791 "--device alsa:PCH:0" "--tracks 2 --seconds 1800 --record"
#
# BM_DAEMON names another breadmixd than build/breadmixd.
# "--record" in HWRUN ARGS makes a session and records; without it the run
# only watches.  Meant to be started with nohup in the background.
set -u
name=$1; port=$2; dargs=$3; hargs=$4
root=$(cd "$(dirname "$0")/../.." && pwd)
out="$root/build/hw"
mkdir -p "$out/sessions"

record=""
case " $hargs " in *" --record "*)
    hargs=$(printf '%s' " $hargs " | sed 's/ --record / /')
    record="--session $out/sessions/$name" ;;
*)  hargs="$hargs --no-record" ;;
esac

# shellcheck disable=SC2086
"${BM_DAEMON:-$root/build/breadmixd}" --backend alsa $dargs --tracks 0 --port "$port" \
    --web "$root/web" --sessions "$out/sessions" --verbose > "$out/$name.daemon.log" 2>&1 &
dpid=$!
trap 'kill -INT $dpid 2>/dev/null' EXIT INT TERM
sleep 2
{
    date
    for f in /proc/asound/card*/pcm*/sub*/hw_params; do
        if [ "$(cat "$f")" != "closed" ]; then
            d=$(dirname "$f")
            echo "== $d"; cat "$d/hw_params" "$d/sw_params" "$d/status"
        fi
    done
} > "$out/$name.proc" 2>&1

# shellcheck disable=SC2086
node "$root/tools/hw/hwrun.mjs" --port "$port" $record $hargs --log "$out/$name.jsonl" \
    > "$out/$name.summary" 2> "$out/$name.hwrun.log"
echo "hwrun exit $?" >> "$out/$name.hwrun.log"
kill -INT $dpid
wait $dpid
echo "daemon exit $?" >> "$out/$name.hwrun.log"
trap - EXIT INT TERM
