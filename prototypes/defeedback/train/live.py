"""Saca de grabaciones en vivo lo que se cuela en el micrófono de voz cuando nadie canta.

  DF_LIB=./libsim.so python3 live.py <carpeta con los canales de voz> <datos> <modelo.bin>

Un canal de voz en vivo ya trae la banda, la sala y el PA mezclados: no sirve como voz limpia,
pero sus pausas son exactamente lo que hay que sacar. Se guardan solo los tramos de al menos
0,6 s en que el nivel está 12 dB o más debajo de la voz y el modelo casi no encuentra voz: si se
colara voz cantada, la red aprendería a sacarla.

Los archivos se llaman <show>_<lo que sea>; cada show queda entero en entrenamiento o en prueba.
Agrega {train,test}_stage.npy a los datos.
"""
import subprocess
import sys
import zlib
from collections import defaultdict
from multiprocessing import Pool
from pathlib import Path

import numpy as np

import common as c

SR, WIN = c.SR, 4800
FADE = 480


def quiet_parts(job):
    path, model = job
    raw = subprocess.run(["ffmpeg", "-v", "error", "-i", str(path), "-ac", "1", "-ar", str(SR), "-f", "f32le", "-"],
                         capture_output=True).stdout
    x = np.frombuffer(raw, np.float32)
    n = len(x) // WIN * WIN
    if n < 20 * SR or np.abs(x).max() < 1e-3:
        return path, []
    x = x[:n] / np.abs(x).max() * 0.5
    m = c.load_model(model)
    y = np.append(c.process(m, x)[c.HOP:], np.zeros(c.HOP, np.float32))
    c.lib().df_free(m)
    px, py = ((v.reshape(-1, WIN) ** 2).mean(1) + 1e-12 for v in (x, y))
    kept = py > px * 10 ** -0.15  # el modelo la deja pasar: es voz
    if kept.sum() < 50:
        return path, []  # sin voz de referencia no se sabe qué es una pausa
    voice = np.median(px[kept])
    quiet = (px < voice * 10**-1.2) & (py < px * 10**-0.6) & (px > voice * 1e-5)
    edge = np.flatnonzero(np.diff(np.r_[0, quiet.astype(int), 0]))
    out = []
    for a, b in zip(edge[::2], edge[1::2]):
        a, b = a + 1, b - 1  # los bordes pueden traer cola de voz
        if b - a >= 6:
            p = x[a * WIN : b * WIN].copy()
            p[:FADE] *= np.linspace(0, 1, FADE)
            p[-FADE:] *= np.linspace(1, 0, FADE)
            out.append(p)
    return path, out


def main():
    src, dst, model = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
    files = sorted(p for p in src.iterdir() if p.suffix in (".mp3", ".wav", ".flac"))
    shows = defaultdict(list)
    with Pool(int(sys.argv[4]) if len(sys.argv) > 4 else 4) as pool:
        for path, parts in pool.imap(quiet_parts, [(p, model) for p in files], chunksize=1):
            shows[path.name.split("_")[0]] += parts
    got = defaultdict(list)
    for show, parts in shows.items():
        if sum(map(len, parts)) < 10 * SR:
            continue
        x = np.concatenate(parts)
        x = x * min(0.08 / x.std(), 0.95 / np.abs(x).max())
        got["test" if zlib.crc32(show.encode()) % 6 == 3 else "train"].append((x * 32767).astype(np.int16))
    for k, xs in got.items():
        np.save(dst / f"{k}_stage.npy", np.concatenate(xs))
        np.save(dst / f"{k}_stage_idx.npy", np.cumsum([0] + [len(x) for x in xs]))
        print(k, len(xs), "shows", f"{sum(map(len, xs)) / SR / 60:.1f} min")


if __name__ == "__main__":
    main()
