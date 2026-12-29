"""Mide el modelo con voces, música y salas que no se usaron para entrenar.

  DF_LIB=./libsim.so python3 evaluate.py <datos> <model.bin> [cantidad de escenas]

Ganancia extra: cuánto más se puede subir el PA antes de que acople, con el proceso y sin
él, en la misma escena, descontando lo que el proceso baje el nivel de la voz. Las salas se calculan por geometría (pyroomacoustics), un método
distinto al que genera las salas de entrenamiento.
"""
import json
import sys
from multiprocessing import Pool
from pathlib import Path

import numpy as np
import pyroomacoustics as pra

import common as c
from train import Corpus, colored_noise

SR = c.SR
# nombre, dimensiones, RT60, posición del micrófono, posiciones de parlantes
VENUES = {
    "monitor de piso": ([12, 10, 4], 0.7, [6, 3, 1.6], [[6, 4.4, 0.4]]),
    "club chico": ([14, 9, 3.5], 0.6, [7, 1.8, 1.6], [[3.5, 3.0, 2.6], [10.5, 3.0, 2.6]]),
    "teatro": ([22, 30, 9], 1.3, [11, 4, 2.6], [[5, 6.5, 5.5], [17, 6.5, 5.5]]),
    "gimnasio": ([25, 40, 9], 2.2, [12, 5, 2.4], [[6, 8, 5], [19, 8, 5]]),
}


def venue(name, rng, system_ms=8.0):
    """system_ms: consola, red y conversores. La latencia del proceso va aparte."""
    dim, rt, mic, spk = VENUES[name]
    absorption, order = pra.inverse_sabine(rt, dim)
    room = pra.ShoeBox(dim, fs=SR, materials=pra.Material(absorption), max_order=min(order, 14))
    for s in spk:
        room.add_source(np.array(s) + rng.uniform(-0.3, 0.3, 3))
    room.add_microphone(np.array(mic) + rng.uniform(-0.15, 0.15, 3))
    room.compute_rir()
    n = max(len(r) for r in room.rir[0])
    h = sum(np.pad(r, (0, n - len(r))) for r in room.rir[0])[: int(0.9 * SR)]
    h = c.fftconvolve(h, c.random_eq(rng))[: int(0.9 * SR)]
    return c.normalize_loop(np.concatenate([np.zeros(int(system_ms / 1000 * SR)), h]))


def brighter(h, rng):
    """La misma sala con una bocina y un micrófono con lomas entre 2,5 y 9 kHz: acopla en agudos,
    que es lo que más pasó en la primera prueba real."""
    f = np.fft.rfftfreq(4096, 1 / SR) + 1
    db = np.zeros(len(f))
    for fc in np.exp(rng.uniform(np.log(2500), np.log(9000), 2)):
        db += rng.uniform(10, 16) * np.exp(-0.5 * (np.log2(f / fc) / rng.uniform(0.25, 0.5)) ** 2)
    q = np.fft.irfft(db * np.log(10) / 20)
    q[1:2048] *= 2
    q[2049:] = 0
    eq = np.fft.irfft(np.exp(np.fft.rfft(q)))
    return c.normalize_loop(np.concatenate([np.zeros(c.HOP), c.fftconvolve(h[c.HOP :], eq)[: len(h) - c.HOP]]))


def rms(x):
    return float(np.sqrt(np.mean(np.square(x)) + 1e-20))


def dbr(a, b):
    return 20 * np.log10(a / b + 1e-9)


def sdr_eq(y, s, taps=512):
    """Voz contra error, aceptando que la voz salga ecualizada (filtro de hasta 11 ms): una
    corrección de tono no cuenta como error, un tono que queda sonando sí."""
    from scipy.linalg import solve_toeplitz

    n = 2 ** int(np.ceil(np.log2(len(s) + taps)))
    S, Y = np.fft.rfft(s.astype(float), n), np.fft.rfft(y.astype(float), n)
    ac, xc = np.fft.irfft(np.abs(S) ** 2, n)[:taps], np.fft.irfft(Y * S.conj(), n)[:taps]
    ac[0] *= 1 + 1e-6
    t = c.fftconvolve(s, solve_toeplitz(ac, xc))[: len(y)]
    return 10 * np.log10((t**2).sum() / (((y - t) ** 2).sum() + 1e-12))


def howls(out, voice, gain, end):
    """end: muestra en que termina la voz. Acopla si el PA no se calla o se dispara."""
    y = out / gain
    if not np.isfinite(y).all():
        return True
    blk = lambda x: np.sqrt((x[: len(x) // 2400 * 2400].reshape(-1, 2400) ** 2).mean(1)).max()
    return dbr(rms(y[-SR // 2 :]), rms(voice[:end])) > -30 or blk(y) > 4 * blk(voice)


def max_gain(model, voice, bleed, h, end, top):
    """Mayor ganancia estable en dB (0 = límite teórico de la sala), en pasos de 1 dB."""
    last = None
    for db in range(-10, top + 1):
        g = 10 ** (db / 20)
        _, out = c.closed_loop(model, voice, bleed, h, g, limit=50 * g)
        if howls(out, voice, g, end):
            break
        last = db
    return -11 if last is None else last


def clean_gain(model, voice, noise, h, end, top):
    """Mayor ganancia en dB con la voz todavía limpia (10 dB por encima del error)."""
    last = -13
    for db in range(-12, top + 1):
        g = 10 ** (db / 20)
        _, out = c.closed_loop(model, voice, noise, h, g, limit=50 * g)
        if not np.isfinite(out).all() or sdr_eq(out[:end], voice[:end]) < 10:
            break
        last = db
    return last


def scene(args):
    data, path, i = args
    rng = np.random.default_rng(9000 + i)
    model, corpus = c.load_model(path), Corpus(Path(data), "test")
    name = list(VENUES)[i % len(VENUES)]
    kind = ["ar", "vs"][(i // len(VENUES)) % 2]
    h, end = venue(name, rng), 6 * SR
    voice = np.zeros(9 * SR, np.float32)
    while rms(voice[:end]) < 0.02:
        voice[:end] = corpus.cut(rng, kind, end)
    voice[end - 480 : end] *= np.linspace(1, 0, 480)
    noise = colored_noise(rng, len(voice)) * 0.003
    bleed = corpus.cut(rng, "bleed", len(voice)) if "bleed" in corpus.v else colored_noise(rng, len(voice))
    bleed = bleed / rms(bleed) * rms(voice[:end]) * 10 ** (-15 / 20)
    r = dict(sala=name, voz=kind)
    r["max_sin"] = max_gain(None, voice, noise, h, end, 6)
    r["max_con"] = max_gain(model, voice, noise, h, end, 30)
    r["limpio_sin"] = clean_gain(None, voice, noise, h, end, 6)
    r["limpio_con"] = clean_gain(model, voice, noise, h, end, 30)
    r["extra_limpia"] = r["limpio_con"] - r["limpio_sin"]
    clean = c.process(model, voice)
    d = lambda x: x[:end]
    ref = voice[:end]
    r["sdr_voz_sola"] = sdr_eq(d(clean), ref)
    r["nivel_voz_sola"] = dbr(rms(d(clean)), rms(ref))
    # Bajar el volumen parejo también "da" margen, así que ese nivel se descuenta.
    r["extra"] = r["max_con"] - r["max_sin"] + min(0.0, r["nivel_voz_sola"])
    r["escenario"] = dbr(rms(c.process(model, bleed)[SR:]), rms(bleed[SR:]))
    # Voz cantando o hablando con la banda 8 dB abajo: cuánto se despega la voz.
    mix = voice + bleed * 10 ** (7 / 20)
    r["sdr_banda_sin"] = sdr_eq(mix[:end], voice[:end])
    r["sdr_banda_con"] = sdr_eq(d(c.process(model, mix)), ref)
    for tag, db in (("m3", -3), ("p3", 3), ("p6", 6)):
        g = 10 ** (db / 20)
        for w, m in (("sin", None), ("con", model)):
            _, out = c.closed_loop(m, voice, noise, h, g, limit=1.0)
            r[f"sdr_{tag}_{w}"] = sdr_eq(d(out), ref)
    return r


def main():
    n = int(sys.argv[3]) if len(sys.argv) > 3 else 32
    with Pool(4) as p:
        rs = p.map(scene, [(sys.argv[1], sys.argv[2], i) for i in range(n)], chunksize=1)
    extra = np.array([r["extra"] for r in rs])
    print(f"ganancia extra: mediana {np.median(extra):.1f} dB, peor {extra.min():.1f}, mejor {extra.max():.1f}  (n={n})")
    for key in ("sala", "voz"):
        for v in dict.fromkeys(r[key] for r in rs):
            e = [r["extra"] for r in rs if r[key] == v]
            print(f"  {v}: mediana {np.median(e):.1f}, peor {min(e):.1f}")
    for k in rs[0]:
        if k not in ("sala", "voz"):
            print(f"{k}: mediana {np.median([r[k] for r in rs]):.1f}  peor {min(r[k] for r in rs):.1f}")
    Path(sys.argv[2]).with_suffix(".eval.json").write_text(json.dumps(rs, indent=1, default=float))


if __name__ == "__main__":
    main()
