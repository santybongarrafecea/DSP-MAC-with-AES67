"""Muestra corta de cuánto aísla la voz un modelo, sin acople: voz con banda, antes y después.

  DF_LIB=./libsim.so python3 sample.py <datos> <model.bin> <salida>

Usa voces y música que no están en el entrenamiento.
"""
import sys
from pathlib import Path

import numpy as np
import soundfile as sf

import common as c
from evaluate import SR, rms, sdr_eq
from train import Corpus

# nombre, voz, banda respecto de la voz en dB, semilla
SCENES = [("cancion", "mv", -6, 7), ("hablada", "ar", -6, 8)]


def main():
    corpus, model = Corpus(Path(sys.argv[1]), "test"), c.load_model(sys.argv[2])
    dst = Path(sys.argv[3])
    dst.mkdir(parents=True, exist_ok=True)
    for name, kind, db, seed in SCENES:
        rng, n = np.random.default_rng(seed), 12 * SR
        voice = np.zeros(n, np.float32)
        while min(rms(voice[i : i + 3 * SR]) for i in range(0, n, 3 * SR)) < 0.03:
            voice = corpus.cut(rng, kind, n)
        band = np.zeros(n, np.float32)
        while rms(band) < 0.03:
            band = corpus.cut(rng, "bleed", n)
        mix = (voice + band * rms(voice) / rms(band) * 10 ** (db / 20)).astype(np.float32)
        out = c.process(model, mix)
        k = 0.8 / max(np.abs(mix).max(), np.abs(out).max())
        for tag, x in (("antes", mix), ("despues", out), ("voz", voice)):
            sf.write(dst / f"{name}-{tag}.wav", x * k, SR, subtype="PCM_16")
        print(f"{name}: voz contra el resto, antes {sdr_eq(mix, voice):.1f} dB, después {sdr_eq(out, voice):.1f} dB")


if __name__ == "__main__":
    main()
