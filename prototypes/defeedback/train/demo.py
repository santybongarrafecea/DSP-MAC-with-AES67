"""Genera audios de antes y después con voces, música y salas que no se usaron para entrenar.

  DF_LIB=./libsim.so python3 demo.py <datos> <model.bin> <salida>

"antes" y "despues" son la misma escena: misma voz, misma sala, misma suba del PA. Se
escucha lo que sale por el PA (con la ganancia descontada, para que el volumen no engañe).
"""
import sys
from pathlib import Path

import numpy as np
import soundfile as sf

import common as c
from evaluate import dbr, rms, venue
from train import Corpus, colored_noise

SR = c.SR
# archivo, voz, sala, ganancia inicial y final en dB sobre el límite de acople, escenario en dB
SCENES = [
    ("1-voz-hablada-club", "ar", "club chico", -6, 8, None, 11),
    ("2-cantante-monitor", "vs", "monitor de piso", -6, 8, None, 22),
    ("3-cancion-teatro-con-banda", "mv", "teatro", -6, 6, -14, 33),
    ("4-solo-voz-sin-acople", "vs", None, 0, 0, None, 44),
]


def main():
    corpus, model = Corpus(Path(sys.argv[1]), "test"), c.load_model(sys.argv[2])
    dst = Path(sys.argv[3])
    dst.mkdir(parents=True, exist_ok=True)
    for name, kind, room, g0, g1, band, seed in SCENES:
        rng = np.random.default_rng(seed)
        n = 16 * SR
        voice = np.zeros(n, np.float32)
        while rms(voice[: 6 * SR]) < 0.04 or rms(voice[8 * SR : 14 * SR]) < 0.04:
            voice = corpus.cut(rng, kind, n)
        voice[-2 * SR :] *= np.linspace(1, 0, 2 * SR) ** 2
        noise = colored_noise(rng, n) * 0.004
        if band is not None:
            b = corpus.cut(rng, "bleed", n)
            noise = noise + b * rms(voice) / rms(b) * 10 ** (band / 20)
        res = []
        for m in (None, model):
            if room is None:
                y = voice if m is None else c.process(m, voice)
            else:
                rng2 = np.random.default_rng(seed)
                gain = 10 ** (np.interp(np.arange(n), [2 * SR, 12 * SR], [g0, g1]) / 20)
                _, y = c.closed_loop(m, voice, noise, venue(room, rng2), gain, limit=0.8)
                y = y / gain
            res.append(y)
        # Mismo factor para los dos: solo se evita que recorte.
        k = 0.7 / max(np.abs(r).max() for r in res)
        k = min(k * 1.5, 0.12 / rms(voice))
        for tag, y in zip(("antes", "despues"), res):
            sf.write(dst / f"{name}-{tag}.wav", np.clip(y * k, -0.98, 0.98), SR, subtype="PCM_24")
        lv = [dbr(rms(y), rms(voice)) for y in res]
        print(f"{name}: nivel respecto de la voz: antes {lv[0]:.1f} dB, después {lv[1]:.1f} dB")


if __name__ == "__main__":
    main()
