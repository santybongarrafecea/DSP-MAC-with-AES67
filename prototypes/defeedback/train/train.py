"""Entrena el modelo con el lazo simulado.

  DF_LIB=./libsim.so python3 train.py <datos> <salida> --minutes 60

Los micrófonos salen de tres situaciones: lazo con un proceso ideal (el PA emite voz
limpia), lazo sin proceso (acopla de verdad) y lazo con el modelo actual adentro. La
tercera es la que importa: el modelo aprende de los acoples que él mismo deja pasar.
"""
import argparse
import os
import time
from collections import deque
from pathlib import Path

import numpy as np
import torch
import torch.multiprocessing as mp

import common as c

SEC = 4
P_TONES = 0.5


class Corpus:
    def __init__(self, d, split):
        self.v = {k: (np.load(d / f"{split}_{k}.npy", mmap_mode="r"), np.load(d / f"{split}_{k}_idx.npy"))
                  for k in ("ar", "vs", "mv", "bleed") if (d / f"{split}_{k}.npy").exists()}

    def cut(self, rng, kind, n):
        x, idx = self.v[kind]
        i = rng.integers(len(idx) - 1)
        a, b = idx[i], idx[i + 1]
        s = a + rng.integers(max(1, b - a - n))
        y = np.asarray(x[s : min(s + n, b)], np.float32) / 32768
        return np.pad(y, (0, n - len(y)))


def smooth_eq(rng, x):
    f = np.fft.rfftfreq(len(x), 1 / c.SR)
    pts = np.log2(np.array([20, 100, 250, 700, 2000, 5000, 10000, 24000]))
    db = np.interp(np.log2(f + 20), pts, rng.normal(0, 3.5, len(pts)))
    return np.fft.irfft(np.fft.rfft(x) * 10 ** (db / 20), len(x)).astype(np.float32)


def colored_noise(rng, n):
    f = np.fft.rfftfreq(n, 1 / c.SR) + 20
    s = np.fft.rfft(rng.standard_normal(n)) * f ** -rng.uniform(0, 1.2)
    y = np.fft.irfft(s, n)
    return (y / y.std() * 0.08).astype(np.float32)


def add_tones(rng, mic, voice, cut):
    """Tonos de acople puestos a mano: nacen, crecen y quedan sonando, de muy abajo a muy por
    encima de la voz. El lazo simulado da pocos casos fuertes y son los que se escapan."""
    n, t = len(mic), np.arange(len(mic)) / c.SR
    level = np.sqrt((voice**2).mean()) + 1e-3
    for _ in range(rng.integers(1, 4)):
        f = np.exp(rng.uniform(np.log(120), np.log(12000)))
        on = rng.uniform(-1.0, SEC * 0.7)
        top = rng.uniform(-25, 35)
        db = np.minimum(top, top - 50 + (t - on) * np.exp(rng.uniform(np.log(15), np.log(400))))
        db += rng.uniform(0, 3) * np.sin(2 * np.pi * rng.uniform(0.2, 4) * t + rng.uniform(0, 6))
        mic = mic + (level * 1.41 * 10 ** (db / 20) * (db > top - 50) * np.sin(2 * np.pi * f * t + rng.uniform(0, 6)))
        k, heard = int(round(f / c.SR * c.FFT)), db[c.NET_HOP - 1 :: c.NET_HOP] > -25
        cut[heard, max(0, k - 1) : k + 2] = np.minimum(cut[heard, max(0, k - 1) : k + 2], 10 ** (-12 / 20))
    m = max(1.0, np.abs(mic).max() / 3.9)
    return mic / m, voice / m, cut


def make(rng, corpus, model, p_model):
    n = SEC * c.SR
    kinds = {k: w for k, w in (("ar", 0.42), ("vs", 0.40), ("mv", 0.18)) if k in corpus.v}
    kind = rng.choice(list(kinds), p=np.array(list(kinds.values())) / sum(kinds.values()))
    voice = smooth_eq(rng, corpus.cut(rng, kind, n))
    if rng.random() < 0.35:  # pausa: ahí es donde el acople queda solo
        a = rng.integers(0, n - c.SR // 2)
        b = min(n, a + int(rng.uniform(0.4, 2.0) * c.SR))
        env = np.ones(n, np.float32)
        env[a:b] = 0
        voice *= np.convolve(env, np.hanning(481) / np.hanning(481).sum(), "same").astype(np.float32)
    if rng.random() < 0.04:
        voice[:] = 0
    level = 10 ** (rng.uniform(-34, -12) / 20) / 0.08
    voice *= level
    bleed = colored_noise(rng, n) * 10 ** (rng.uniform(-55, -25) / 20)
    if "bleed" in corpus.v and rng.random() < 0.65:
        b = smooth_eq(rng, corpus.cut(rng, "bleed", n))
        bleed = bleed + b * 10 ** (rng.uniform(-32, -4) / 20)
    bleed = (bleed * level).astype(np.float32)
    h = c.random_room(rng)
    kn = np.sort(rng.integers(0, n, 2))
    if rng.random() < P_TONES:
        g = 10 ** (rng.uniform(-30, -4) / 20)
        mic = voice + bleed + c.fftconvolve(voice * g, h)[:n]
        cut = c.ideal_cut(c.loop_peaks(h), np.full(n // c.NET_HOP, g))
        mic, voice, cut = add_tones(rng, mic, voice, cut)
        return mic.astype(np.float32), voice.astype(np.float32), cut
    mode = rng.random()
    if rng.random() < 0.15:  # casi solo la voz: tiene que pasar intacta
        db = rng.uniform(-40, -15, 2)
        bleed *= 0.03
    elif mode < p_model:  # con el modelo adentro
        db = rng.uniform(-6, 15, 2)
    else:
        db = rng.uniform(-14, 6, 2)
    gain = 10 ** (np.interp(np.arange(n), kn, db) / 20)
    if mode < p_model:
        mic, _ = c.closed_loop(model, voice, bleed, h, gain, limit=rng.uniform(0.3, 1.0))
    elif mode < p_model + (1 - p_model) * 0.5:
        mic, _ = c.closed_loop(None, voice, bleed, h, gain, limit=rng.uniform(0.3, 1.0))
    else:  # proceso ideal: el PA emite la voz limpia, con hasta 15 dB de más
        g = gain * 10 ** (rng.uniform(0, 9) / 20)
        mic = voice + bleed + c.fftconvolve(np.tanh(voice * g), h)[:n]
    cut = c.ideal_cut(c.loop_peaks(h), gain[c.NET_HOP - 1 :: c.NET_HOP])
    return np.clip(mic, -4, 4).astype(np.float32), voice.astype(np.float32), cut


def worker(seed, d, weights, q, batch, ready):
    torch.set_num_threads(1)
    rng, corpus = np.random.default_rng(seed), Corpus(Path(d), "train")
    model, stamp, net = None, 0, c.Net()
    while True:
        if ready.value and ready.value != stamp:
            stamp = ready.value
            if model:
                c.lib().df_free(model)
            model = c.load_model(weights)
        xs = [make(rng, corpus, model, 0.75 if model else 0.0) for _ in range(batch)]
        z = reduce(net, *(torch.from_numpy(np.stack([x[j] for x in xs])) for j in (0, 1, 2)))
        q.put(z.numpy())


def reduce(net, mic, voice, cut):
    """Del audio a lo que usa el error, por banda. Con magnitudes comprimidas (^0,3) el error
    de aplicar una ganancia g es A·q² - 2·B·q + C, con q = g^0,3: A, B y C no dependen de la
    red, se calculan una sola vez y el entrenamiento queda mucho más rápido.

    cut es el corte ideal de la sala. El objetivo es la voz con ese corte puesto: con la voz
    sola como objetivo, la red suelta el corte apenas el tono afloja y el acople vuelve."""
    with torch.no_grad():
        X, S = c.stft(mic), c.stft(voice) * cut
        ref = voice.square().mean(1).sqrt().clamp(min=0.01)[:, None, None] * 10
        xm, sm = X.abs(), S.abs()
        xc, sc = (xm / ref + 1e-5) ** 0.3, (sm / ref + 1e-5) ** 0.3
        ph = (S * X.conj()).real / (sm * xm + 1e-9)  # coseno entre fases
        W = net.to_band.T
        # Lo mismo sin comprimir y sumado (no promediado) por banda: error respecto de la voz.
        pre = (torch.arange(c.BINS) * c.SR / c.FFT / 1000 + 0.3).clamp(max=6) ** 0.5
        xl, sl, N = xm * pre, sm * pre, net.to_bin
        floor = (1e-4 * voice.shape[1] / c.NET_HOP) / S[0].numel() * c.BINS
        el = (sl.square().sum((1, 2)) + floor)[:, None, None]
        return torch.stack([net.features(xm.square()), xc.square() @ W, (xc * sc) @ W, (xc * sc * ph) @ W,
                            sc.square() @ W, (xl.square() @ N) / el, (xl * sl * ph) @ N / el,
                            (sl.square() @ N) / el], 1)


def loss_fn(net, z):
    feat, A, B, P, C, Al, Pl, Cl = z.unbind(1)
    g = net.band_gains(feat)
    q = (g + 1e-5) ** 0.3
    mag = A * q.square() - 2 * B * q + C
    # sacar voz cuesta más que dejar pasar un poco de más
    extra = torch.where(q * A < B, 0.6, 0.0) * A * (q - B / A).square()
    noise = (Al * g.square() - 2 * Pl * g + Cl).sum((1, 2)).clamp(min=0)
    sdr = torch.log10(noise + 3e-3).mean()  # relación voz / error, en décadas
    return (mag + extra).mean() + 0.25 * (A * q.square() - 2 * P * q + C).mean() + 0.2 * sdr


def main():
    a = argparse.ArgumentParser()
    a.add_argument("data"), a.add_argument("out")
    a.add_argument("--minutes", type=float, default=60)
    a.add_argument("--batch", type=int, default=8)
    a.add_argument("--workers", type=int, default=2)
    a.add_argument("--threads", type=int, default=2)
    a.add_argument("--resume", default="")
    a.add_argument("--only-sub", action="store_true", help="entrena solo la parte compartida entre bandas")
    a.add_argument("--lr", type=float, default=1.5e-3)
    a = a.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    torch.manual_seed(0)
    torch.set_num_threads(a.threads)
    net = c.Net()
    if a.resume:
        net.load_state_dict(torch.load(a.resume), strict=False)  # acepta modelos sin la parte por banda
    if a.only_sub:
        for k, v in net.named_parameters():
            v.requires_grad = k.startswith(("sub", "pos"))
    opt = torch.optim.AdamW(net.parameters(), a.lr, weight_decay=1e-4)
    ctx = mp.get_context("fork")
    q, ready, live = ctx.Queue(6), ctx.Value("i", 0), str(out / "live.bin")
    if a.resume:
        net.export(live)
        ready.value = 1
    seed = int.from_bytes(os.urandom(4), "little")
    ps = [ctx.Process(target=worker, args=(seed + i, a.data, live, q, 8, ready), daemon=True)
          for i in range(a.workers)]
    [p.start() for p in ps]
    t0, step, avg, wait = time.time(), 0, None, 0.0
    pool, made, rng = deque(maxlen=60 * a.batch), 0, np.random.default_rng(seed)
    ema = {k: v.clone() for k, v in net.state_dict().items()}
    while True:
        frac = (time.time() - t0) / 60 / a.minutes
        if frac >= 1:
            break
        for g in opt.param_groups:
            g["lr"] = a.lr * min(1, (step + 1) / 100) * (0.5 * (1 + np.cos(np.pi * frac)) * 0.97 + 0.03)
        tw = time.time()
        # Simular cuesta más que entrenar: cada ejemplo queda un rato y se reutiliza.
        while len(pool) < 24 * a.batch or not q.empty():
            pool.extend(q.get(timeout=180))
            made += 8
        pick = rng.choice(len(pool), a.batch, replace=False)
        z = torch.from_numpy(np.stack([pool[i] for i in pick]))
        wait += time.time() - tw
        loss = loss_fn(net, z)
        opt.zero_grad()
        loss.backward()
        torch.nn.utils.clip_grad_norm_(net.parameters(), 1.0)
        opt.step()
        step += 1
        avg = loss.item() if avg is None else 0.98 * avg + 0.02 * loss.item()
        with torch.no_grad():
            for k, v in net.state_dict().items():
                ema[k].lerp_(v, 0.01)
        if step % 50 == 0:
            print(f"{step} {(time.time() - t0) / 60:.1f} min  loss {avg:.4f}  espera {wait:.0f}s  simulados {made}", flush=True)
        if step % 100 == 0:
            cur = {k: v.clone() for k, v in net.state_dict().items()}
            net.load_state_dict(ema)
            net.export(live)
            torch.save(ema, out / "model.pt")
            net.load_state_dict(cur)
            if step >= 200:
                ready.value = step
    net.load_state_dict(ema)
    net.export(out / "model.bin")
    torch.save(ema, out / "model.pt")
    print("listo", step)


if __name__ == "__main__":
    main()
