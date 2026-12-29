"""Comparación rápida: calidad de la voz según cuánto se sube el PA. Tarda alrededor de un minuto.

  DF_LIB=./libsim.so python3 compare.py <datos> <model.bin | -> [escenas] [--filtros]

- = sin proceso. --filtros: con los filtros angostos de acople después de la red. Las filas
"agudos" son las mismas escenas con una sala que acopla arriba de 2,5 kHz.

Cada columna es "voz contra error / nivel de voz", en dB. p10 es el 10% de peores escenas.
"""
import sys
from multiprocessing import Pool
from pathlib import Path

import numpy as np

import common as c
from evaluate import SR, VENUES, brighter, dbr, rms, sdr_eq, venue
from train import Corpus, colored_noise

GAINS = (-3, 0, 3, 6, 9)


def scene(args):
    data, path, i, notches = args
    c.lib().df_notches(notches, None)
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
    rows = [r, list(r)]
    for row, room in zip(rows, (h, brighter(h, np.random.default_rng(i)))):
        for db in GAINS:
            g = 10 ** (db / 20)
            _, out = c.closed_loop(model, voice, noise, room, g, limit=50)
            row += [sdr_eq(out / g, voice), dbr(rms(out / g), rms(voice))]
    # Aislar la voz, sin acople: banda 8 dB más baja y al mismo nivel. Entrada y salida.
    iso, band = [], corpus.cut(rng, "bleed", n)
    band = band / (rms(band) + 1e-9) * rms(voice)
    for db in (-8, 0):
        mix = voice + band * 10 ** (db / 20)
        iso += [sdr_eq(mix, voice), sdr_eq(c.process(model, mix) if model else mix, voice)]
    return kind, rows, iso


if __name__ == "__main__":
    notches = "--filtros" in sys.argv
    argv = [a for a in sys.argv if a != "--filtros"]
    n = int(argv[3]) if len(argv) > 3 else 48
    with Pool(4) as p:
        rs = p.map(scene, [(argv[1], argv[2], i, notches) for i in range(n)], chunksize=1)
    print("voz | sola " + " ".join(f"{g:+d}" for g in GAINS))
    for j, title in enumerate(("", "agudos ")):
        for k in ("ar", "vs", "mv"):
            a = np.array([r[j] for kind, r, _ in rs if kind == k])
            for name, m in (("mediana", np.median(a, 0)), ("p10", np.percentile(a, 10, 0))):
                print(title + k, f"{name:8}", " ".join(f"{x:5.1f}/{y:<5.1f}" for x, y in zip(m[::2], m[1::2])))
    print("aislar la voz, voz contra error en dB (entrada > salida): banda -8 dB, banda a la par")
    for k in ("ar", "vs", "mv"):
        m = np.median([x for kind, _, x in rs if kind == k], 0)
        print(k, f"{m[0]:5.1f} > {m[1]:<5.1f}  {m[2]:5.1f} > {m[3]:<5.1f}")
