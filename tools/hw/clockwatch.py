#!/usr/bin/env python3
"""clockwatch.py - a sound card's clock against this machine's clocks.

    python3 tools/hw/clockwatch.py PORT SECONDS [INTERVAL] > clock.jsonl

Asks a running breadmixd for its status every INTERVAL seconds (default 10)
and writes the engine's frame count with three times: CLOCK_MONOTONIC (what
the daemon and the drivers stamp with; NTP slews it, by tens of ppm at times),
CLOCK_MONOTONIC_RAW (never slewed) and CLOCK_REALTIME.  The last line is the
card's rate against each, by a line through all samples.  The frame count
moves in blocks, so a sample is good to a block: over an hour, 0.1 ppm.
"""
import json
import sys
import time
import urllib.request


def main():
    port = int(sys.argv[1])
    seconds = float(sys.argv[2])
    interval = float(sys.argv[3]) if len(sys.argv) > 3 else 10.0
    url = f"http://127.0.0.1:{port}/api/status"
    rows = []
    end = time.clock_gettime(time.CLOCK_MONOTONIC) + seconds
    while True:
        try:
            clocks = (time.CLOCK_MONOTONIC_RAW, time.CLOCK_MONOTONIC, time.CLOCK_REALTIME)
            a = [time.clock_gettime(c) for c in clocks]
            with urllib.request.urlopen(url, timeout=5) as r:
                st = json.load(r)
            b = [time.clock_gettime(c) for c in clocks]
            row = dict(frames=st["engine"]["frames"], xruns=st["engine"]["xruns"],
                       rate=st["engine"]["sample_rate"], took=b[0] - a[0],
                       raw=(a[0] + b[0]) / 2, mono=(a[1] + b[1]) / 2, real=(a[2] + b[2]) / 2)
            rows.append(row)
            print(json.dumps(row), flush=True)
        except OSError as e:
            print(json.dumps(dict(error=str(e))), flush=True)
        if time.clock_gettime(time.CLOCK_MONOTONIC) >= end:
            break
        time.sleep(interval)
    if len(rows) >= 3:
        n = len(rows)
        out = dict(samples=n, span_s=rows[-1]["raw"] - rows[0]["raw"], xruns=rows[-1]["xruns"])
        for clock in ("raw", "mono", "real"):
            mx = sum(r[clock] for r in rows) / n
            my = sum(r["frames"] for r in rows) / n
            sxx = sum((r[clock] - mx) ** 2 for r in rows)
            sxy = sum((r[clock] - mx) * (r["frames"] - my) for r in rows)
            out[f"ppm_vs_{clock}"] = (sxy / sxx / rows[0]["rate"] - 1.0) * 1e6
        print(json.dumps(out), flush=True)


if __name__ == "__main__":
    main()
