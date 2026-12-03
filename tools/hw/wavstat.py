#!/usr/bin/env python3
"""wavstat.py - what is in the track files of a take (docs/notes/hardware.md).

    python3 tools/hw/wavstat.py [--block 256] [--tone HZ] <take directory | file.wav> ...

For every track file: length, peak, RMS, DC, samples at full scale, runs of
exact zeros, blocks that repeat the one before, and whether the block
borders show in the signal (the size of the step from one sample to the
next at a border against the steps everywhere else: a dropped, repeated or
misplaced block makes steps there that the signal itself does not have).
With --tone: level of that frequency and of what is left beside it.
For two or more files of one take: the correlation of each pair and the lag
at which it is largest (which input is which, and whether they are aligned).

Reads WAV and RF64 with 16, 24 or 32-bit PCM.  Needs numpy.
"""
import json
import os
import struct
import sys

import numpy as np


def read_wav(path):
    with open(path, "rb") as f:
        head = f.read(12)
        riff, size, wave = struct.unpack("<4sI4s", head)
        if riff not in (b"RIFF", b"RF64") or wave != b"WAVE":
            raise ValueError(f"{path}: not a WAV file")
        fmt = None
        data_size64 = None
        while True:
            h = f.read(8)
            if len(h) < 8:
                raise ValueError(f"{path}: no data chunk")
            cid, csize = struct.unpack("<4sI", h)
            if cid == b"ds64":
                body = f.read(csize + (csize & 1))
                _riff64, data_size64, _samples = struct.unpack("<QQQ", body[:24])
            elif cid == b"fmt ":
                body = f.read(csize + (csize & 1))
                fmt = struct.unpack("<HHIIHH", body[:16])
            elif cid == b"data":
                if csize == 0xFFFFFFFF and data_size64 is not None:
                    csize = data_size64
                offset = f.tell()
                break
            else:
                f.seek(csize + (csize & 1), 1)
    tag, ch, rate, _bps, align, bits = fmt
    file_size = os.path.getsize(path)
    nbytes = min(csize, file_size - offset)
    frames = nbytes // align
    raw = np.memmap(path, dtype=np.uint8, mode="r", offset=offset, shape=(frames * align,))
    if bits == 16:
        x = raw.view("<i2").astype(np.float64) / 32768.0
        ints = raw.view("<i2").astype(np.int32)
    elif bits == 24:
        b = raw.reshape(-1, 3).astype(np.int32)
        ints = b[:, 0] | (b[:, 1] << 8) | (b[:, 2] << 16)
        ints = np.where(ints & 0x800000, ints - 0x1000000, ints)
        x = ints.astype(np.float64) / 8388608.0
    elif bits == 32:
        ints = raw.view("<i4").astype(np.int64)
        x = ints.astype(np.float64) / 2147483648.0
    else:
        raise ValueError(f"{path}: {bits} bits")
    info = dict(path=path, format=riff.decode(), rate=rate, channels=ch, bits=bits, frames=frames,
                declared_bytes=csize, file_bytes=file_size, header_bytes=offset)
    return info, x.reshape(-1, ch), ints.reshape(-1, ch)


def db(v):
    return float(20 * np.log10(v)) if v > 0 else float("-inf")


def zero_runs(x, least=8):
    """Runs of exact zeros at least `least` samples long: (count, longest)."""
    z = (x == 0).astype(np.int8)
    if not z.any():
        return 0, 0
    d = np.diff(np.concatenate(([0], z, [0])))
    starts, ends = np.where(d == 1)[0], np.where(d == -1)[0]
    lens = ends - starts
    return int((lens >= least).sum()), int(lens.max())


def analyse(path, block, tone):
    info, x, ints = read_wav(path)
    x = x[:, 0]
    ints = ints[:, 0]
    n = len(x)
    out = dict(info)
    out["seconds"] = n / info["rate"]
    if n < 4 * block:
        return out, x
    full = (1 << (info["bits"] - 1)) - 1
    out["peak_dbfs"] = db(np.abs(x).max())
    out["rms_dbfs"] = db(np.sqrt(np.mean(x * x)))
    dc = float(x.mean())
    out["dc"] = dc
    out["dc_dbfs"] = db(abs(dc))
    out["rms_ac_dbfs"] = db(float(np.sqrt(np.mean((x - dc) ** 2))))
    out["at_full_scale"] = int(((ints >= full) | (ints <= -full - 1)).sum())
    out["zero_runs_8"], out["longest_zero_run"] = zero_runs(ints)
    out["distinct_values"] = int(len(np.unique(ints[: min(n, 2_000_000)])))
    low = int(np.bitwise_or.reduce(ints[: min(n, 2_000_000)].astype(np.int64) & 0xFF))
    out["low_byte_or"] = low

    # steps between neighbours: at block borders against everywhere else
    step = np.abs(np.diff(x))
    idx = np.arange(1, n)
    at_border = (idx % block) == 0
    sb, so = step[at_border], step[~at_border]
    out["step_border_mean"] = float(sb.mean())
    out["step_other_mean"] = float(so.mean())
    out["step_border_p999"] = float(np.quantile(sb, 0.999))
    out["step_other_p999"] = float(np.quantile(so, 0.999))
    out["step_border_max"] = float(sb.max())
    out["step_other_max"] = float(so.max())
    # second difference (a click on a smooth signal) the same way
    d2 = np.abs(x[2:] - 2 * x[1:-1] + x[:-2])
    i2 = np.arange(1, n - 1)
    near = ((i2 % block) == 0) | ((i2 % block) == block - 1)
    out["d2_border_mean"] = float(d2[near].mean())
    out["d2_other_mean"] = float(d2[~near].mean())
    out["border_ratio"] = out["step_border_mean"] / out["step_other_mean"] if out["step_other_mean"] > 0 else None
    out["d2_ratio"] = out["d2_border_mean"] / out["d2_other_mean"] if out["d2_other_mean"] > 0 else None

    # a block that is the block before it once more
    nb = n // block
    blocks = ints[: nb * block].reshape(nb, block)
    # (a block of one value, a clipped signal for instance, repeats itself and is not meant)
    same = (blocks[1:] == blocks[:-1]).all(axis=1) & (blocks[1:] != blocks[1:, :1]).any(axis=1)
    out["repeated_blocks"] = int(same.sum())
    silent = (blocks == 0).all(axis=1)
    out["silent_blocks"] = int(silent.sum())

    if tone:
        t = np.arange(n) / info["rate"]
        w = np.hanning(n)
        c = 2 * np.sum(x * w * np.exp(-2j * np.pi * tone * t)) / np.sum(w)
        out["tone_dbfs"] = db(abs(c))
        resid = x - (c * np.exp(2j * np.pi * tone * t)).real
        out["beside_tone_rms_dbfs"] = db(float(np.sqrt(np.mean(resid ** 2))))
    return out, x


def pair(a, b, rate, span=2048):
    """Correlation of two tracks and the lag (frames, b behind a) where it peaks."""
    n = min(len(a), len(b), 20 * rate)
    a = a[:n] - a[:n].mean()
    b = b[:n] - b[:n].mean()
    da, dbb = np.sqrt((a * a).sum()), np.sqrt((b * b).sum())
    if da == 0 or dbb == 0:
        return None
    fa, fb = np.fft.rfft(a, 2 * n), np.fft.rfft(b, 2 * n)
    cc = np.fft.irfft(np.conj(fa) * fb)
    cc = np.concatenate((cc[-span:], cc[: span + 1])) / (da * dbb)
    k = int(np.argmax(np.abs(cc)))
    return dict(corr_at_0=float(cc[span]), best_lag=k - span, corr_at_best=float(cc[k]))


def main():
    args = sys.argv[1:]
    block, tone, paths = 256, None, []
    i = 0
    while i < len(args):
        if args[i] == "--block":
            block = int(args[i + 1]); i += 2
        elif args[i] == "--tone":
            tone = float(args[i + 1]); i += 2
        else:
            paths.append(args[i]); i += 1
    files = []
    for p in paths:
        if os.path.isdir(p):
            files += sorted(os.path.join(p, f) for f in os.listdir(p) if f.endswith(".wav"))
        else:
            files.append(p)
    tracks = []
    for f in files:
        r, x = analyse(f, block, tone)
        tracks.append((r, x))
        print(json.dumps(r))
    for i in range(len(tracks)):
        for j in range(i + 1, len(tracks)):
            r = pair(tracks[i][1], tracks[j][1], tracks[i][0]["rate"])
            if r:
                r.update(a=os.path.basename(tracks[i][0]["path"]), b=os.path.basename(tracks[j][0]["path"]))
                print(json.dumps(r))


if __name__ == "__main__":
    main()
