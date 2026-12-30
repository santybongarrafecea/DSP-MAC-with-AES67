"""PA muy por encima del límite, en salas que acoplan en agudos, con y sin los filtros angostos.

  DF_LIB=./libsim.so python3 stress.py <datos> <model.bin> [escenas]

Voz contra error en dB (más alto es mejor, negativo es que el acople tapa la voz). La demora
extra es la de una placa de sonido con buffers grandes.
"""
import sys
from multiprocessing import Pool
from pathlib import Path

import numpy as np

import common as c
from evaluate import SR, VENUES, brighter, rms, sdr_eq, venue
from train import Corpus, colored_noise

GAINS, DELAYS = (9, 14, 20), (0, 40)


def scene(args):
    data, path, i = args
    rng, n = np.random.default_rng(9000 + i), 6 * SR
    model, corpus = c.load_model(path), Corpus(Path(data), "test")
    h = brighter(venue(list(VENUES)[i % 4], rng), np.random.default_rng(i))
    voice = np.zeros(n, np.float32)
    while rms(voice) < 0.02:
        voice = corpus.cut(rng, ["ar", "vs", "mv"][(i // 4) % 3], n)
    noise, out = colored_noise(rng, n) * 0.003, []
    for ms in DELAYS:
        room = np.concatenate([np.zeros(ms * SR // 1000), h])
        for db in GAINS:
            for notches in (0, 1):
                c.lib().df_notches(notches, None)
                out.append(sdr_eq(c.closed_loop(model, voice, noise, room, 10 ** (db / 20), limit=2)[1], voice))
    return out


if __name__ == "__main__":
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 24
    with Pool(4) as p:
        r = np.array(p.map(scene, [(sys.argv[1], sys.argv[2], i) for i in range(n)], chunksize=1))
    r = r.reshape(n, len(DELAYS), len(GAINS), 2)
    print("demora extra, PA | sin filtros: mediana y peores 10% | con filtros: mediana y peores 10%")
    for d, ms in enumerate(DELAYS):
        for g, db in enumerate(GAINS):
            a, b = r[:, d, g, 0], r[:, d, g, 1]
            print(f"{ms:3d} ms +{db:2d} dB | {np.median(a):5.1f} {np.percentile(a, 10):5.1f} | "
                  f"{np.median(b):5.1f} {np.percentile(b, 10):5.1f}")
