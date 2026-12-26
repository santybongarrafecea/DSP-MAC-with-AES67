"""Arma los audios de entrenamiento y de prueba a partir de los zip descargados.

  python3 prepare.py <carpeta con zips> <carpeta de salida>

Cada hablante, cantante o tema queda entero en entrenamiento o entero en prueba.
"""
import io
import re
import subprocess
import sys
import tempfile
import zipfile
import zlib
from collections import defaultdict
from multiprocessing import Pool
from pathlib import Path

import numpy as np
import soundfile as sf
from scipy.signal import resample_poly

SR = 48000
SRC, DST = Path(sys.argv[1]), Path(sys.argv[2])


def to48(x, sr):
    if x.ndim > 1:
        x = x.mean(1)
    if sr != SR:
        g = np.gcd(sr, SR)
        x = resample_poly(x, SR // g, sr // g)
    return x


def pack(x, rms=0.08):
    """Nivel parejo medido solo donde hay señal, en int16."""
    x = x - x.mean()
    fr = x[: len(x) // 960 * 960].reshape(-1, 960)
    p = (fr**2).mean(1)
    level = np.sqrt(p[p > p.max() * 1e-3].mean() + 1e-12)
    x = x * min(rms / level, 0.95 / (np.abs(x).max() + 1e-9))
    return (x * 32767).astype(np.int16)


def speaker(job):
    """Une los archivos de una persona, con pausas al azar en el medio."""
    kind, who, path, names, max_s = job
    rng, out, total = np.random.default_rng(zlib.crc32(who.encode())), [], 0
    with zipfile.ZipFile(path) as z:
        for n in rng.permutation(names):
            try:
                x, sr = sf.read(io.BytesIO(z.read(n)), dtype="float32")
            except Exception as e:
                print("salteado", n, e)
                continue
            if len(x) < sr // 2:
                continue
            f = min(240, len(x) // 4)
            x = to48(x, sr)[: 20 * SR].copy()
            x[:f] *= np.linspace(0, 1, f)
            x[-f:] *= np.linspace(1, 0, f)
            out += [pack(x), np.zeros(int(rng.uniform(0.1, 0.9) * SR), np.int16)]
            total += len(x)
            if total > max_s * SR:
                break
    return kind, who, np.concatenate(out)


def song(job):
    kind, name, path = job
    with tempfile.TemporaryDirectory() as d:
        with zipfile.ZipFile(path) as z:
            p = Path(d) / "x.mp4"
            p.write_bytes(z.read(name))
        def dec(stream):
            r = subprocess.run(["ffmpeg", "-v", "error", "-ss", "40", "-t", "80", "-i", str(p), "-map",
                                f"0:a:{stream}", "-ac", "1", "-ar", str(SR), "-f", "f32le", "-"],
                               capture_output=True, check=True).stdout
            return np.frombuffer(r, np.float32)
        mix, vox = dec(0), dec(4)
    n = min(len(mix), len(vox))
    if n < 10 * SR or np.abs(vox).max() < 0.01:
        return None
    return kind, name, pack(mix[:n] - vox[:n]), pack(vox[:n])


def main():
    DST.mkdir(parents=True, exist_ok=True)
    jobs = []
    for sex in ("female", "male"):
        p = SRC / f"ar_{sex}.zip"
        by = defaultdict(list)
        if not p.exists():
            print("falta", p)
            continue
        for n in zipfile.ZipFile(p).namelist():
            m = re.search(r"(ar[fm]_\d+)_\d+\.wav$", n)
            if m:
                by[m[1]].append(n)
        ids = sorted(by)
        for i, w in enumerate(ids):
            jobs.append(("test_ar" if i % 7 == 3 else "train_ar", w, p, by[w], 420))
    p = SRC / "vocalset.zip"
    by = defaultdict(list)
    for n in zipfile.ZipFile(p).namelist():
        m = re.search(r"/((?:fe)?male\d+)/.*\.wav$", n)
        if m and "__MACOSX" not in n:
            by[m[1]].append(n)
    for w in sorted(by):
        jobs.append(("test_vs" if w in ("female3", "female8", "male4", "male9") else "train_vs", w, p, by[w], 1300))
    songs = []
    if (SRC / "musdb18.zip").exists():
        for n in zipfile.ZipFile(SRC / "musdb18.zip").namelist():
            if n.endswith(".mp4"):
                songs.append(("test" if n.startswith("test/") or "/test/" in n else "train", n, SRC / "musdb18.zip"))
        songs = [s for s in songs if s[0] == "train"] + [s for s in songs if s[0] == "test"][::3]
    got = defaultdict(list)
    with Pool(4) as pool:
        for k, _, x in pool.imap_unordered(speaker, jobs):
            got[k].append(x)
        for r in pool.imap_unordered(song, songs):
            if r:
                got[r[0] + "_bleed"].append(r[2])
                got[r[0] + "_mv"].append(r[3])
    for k, xs in got.items():
        np.save(DST / f"{k}.npy", np.concatenate(xs))
        np.save(DST / f"{k}_idx.npy", np.cumsum([0] + [len(x) for x in xs]))
        print(k, len(xs), f"{sum(map(len, xs)) / SR / 60:.0f} min")


if __name__ == "__main__":
    main()
