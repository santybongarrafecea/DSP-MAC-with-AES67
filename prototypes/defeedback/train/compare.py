"""Comparación rápida: calidad de la voz según cuánto se sube el PA. Tarda alrededor de un minuto.

  DF_LIB=./libsim.so python3 compare.py <datos> <model.bin | -> [escenas]     (- = sin proceso)

Cada columna es "voz contra error / nivel de voz", en dB. p10 es el 10% de peores escenas.
"""
import sys
from multiprocessing import Pool
from pathlib import Path

import numpy as np

import common as c
from evaluate import SR, VENUES, dbr, rms, sdr_eq, venue
from train import Corpus, colored_noise

GAINS = (-3, 0, 3, 6, 9)


def scene(args):
    data, path, i = args
    rng = np.random.default_rng(9000 + i)
    model, corpus = c.load_model(path) if path != "-" else None, Corpus(Path(data), "test")
    kind = ["ar", "vs", "mv"][(i // 4) % 3]
    h, n = venue(list(VENUES)[i % 4], rng), 9 * SR
    voice = np.zeros(n, np.float32)
    while rms(voice) < 0.02:
        voice = corpus.cut(rng, kind, n)
    noise = colored_noise(rng, n) * 0.003
    alone = c.process(model, voice) if model else voice
    r = [sdr_eq(alone, voice) if model else 99, dbr(rms(alone), rms(voice))]
    for db in GAINS:
        g = 10 ** (db / 20)
        _, out = c.closed_loop(model, voice, noise, h, g, limit=50)
        r += [sdr_eq(out / g, voice), dbr(rms(out / g), rms(voice))]
    return kind, r


if __name__ == "__main__":
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 48
    with Pool(4) as p:
        rs = p.map(scene, [(sys.argv[1], sys.argv[2], i) for i in range(n)], chunksize=1)
    print("voz | sola " + " ".join(f"{g:+d}" for g in GAINS))
    for k in ("ar", "vs", "mv"):
        a = np.array([r for kind, r in rs if kind == k])
        for name, m in (("mediana", np.median(a, 0)), ("p10", np.percentile(a, 10, 0))):
            print(k, f"{name:8}", " ".join(f"{x:5.1f}/{y:<5.1f}" for x, y in zip(m[::2], m[1::2])))
