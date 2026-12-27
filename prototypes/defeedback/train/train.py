"""Entrena el modelo con el lazo simulado.

  DF_LIB=./libsim.so python3 train.py <datos> <salida> --minutes 60

Dos etapas. Primero, aislar la voz directa de la banda, el ruido, otras voces y la propia voz
que vuelve del PA. Después, el lazo de acople con el modelo actual adentro: el acople depende
de lo que el proceso hace en cada momento, así que ahí se aprende de los que él deja pasar.
"""
import argparse
import os
import time
from collections import deque
from pathlib import Path

import numpy as np
import torch
import torch.multiprocessing as mp
from scipy.signal import resample_poly

import common as c

SEC = 4
P_TONES = 0.15


class Corpus:
    def __init__(self, d, split):
        self.vary = split == "train"
        self.v = {k: (np.load(d / f"{split}_{k}.npy", mmap_mode="r"), np.load(d / f"{split}_{k}_idx.npy"))
                  for k in ("ar", "vs", "mv", "bleed", "stage") if (d / f"{split}_{k}.npy").exists()}

    def cut(self, rng, kind, n):
        x, idx = self.v[kind]
        i = rng.integers(len(idx) - 1)
        a, b = idx[i], idx[i + 1]
        # Velocidad y tono al azar (hasta un 20%): multiplica las voces distintas.
        up, down = (1, 1) if not self.vary or rng.random() < 0.3 else (10, int(rng.choice([8, 9, 11, 12])))
        m = n * down // up + down
        s = a + rng.integers(max(1, b - a - m))
        y = np.asarray(x[s : min(s + m, b)], np.float32) / 32768
        if up != down:
            y = resample_poly(y, up, down).astype(np.float32)
        return np.pad(y[:n], (0, max(0, n - len(y))))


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


def make_isolate(rng, corpus):
    """Primera etapa, sin acople: aislar la voz directa de todo lo demás. Banda, ruido, otras
    voces lejos del micrófono y la propia voz que vuelve del PA y de la sala."""
    n = SEC * c.SR
    voice = make_voice(rng, corpus)
    level = 10 ** (rng.uniform(-36, -10) / 20) / 0.08
    other = colored_noise(rng, n) * 10 ** (rng.uniform(-50, -12) / 20)
    if "bleed" in corpus.v and rng.random() < 0.7:
        b = smooth_eq(rng, corpus.cut(rng, "bleed", n)) * 10 ** (rng.uniform(-28, 4) / 20)
        if rng.random() < 0.5:  # la banda también llega rebotada
            b = c.fftconvolve(b, room_unit(rng))[:n]
        other = other + b
    other = add_stage(rng, corpus, other, -28, 0)
    if rng.random() < 0.3:  # otra persona, lejos: solo llega con sala
        far = smooth_eq(rng, corpus.cut(rng, rng.choice(["ar", "vs"]), n))
        other = other + c.fftconvolve(far, room_unit(rng))[:n] * 10 ** (rng.uniform(-30, -8) / 20)
    if rng.random() < 0.8:  # la voz que vuelve
        other = other + c.fftconvolve(voice, room_unit(rng))[:n] * 10 ** (rng.uniform(-30, 0) / 20)
    if rng.random() < 0.12:  # casi sola: tiene que pasar intacta
        other = other * 0.02
    mic, voice = (voice + other) * level, voice * level
    m = max(1.0, np.abs(mic).max() / 3.9)
    return (mic / m).astype(np.float32), (voice / m).astype(np.float32), np.ones((n // c.NET_HOP, c.BINS), np.float32)


def add_stage(rng, corpus, other, lo, hi):
    """Lo que de verdad se cuela en un micrófono de voz en un show, si está en los datos (live.py)."""
    if "stage" in corpus.v and rng.random() < 0.35:
        return other + smooth_eq(rng, corpus.cut(rng, "stage", len(other))) * 10 ** (rng.uniform(lo, hi) / 20)
    return other


def room_unit(rng):
    h = c.random_room(rng)
    return h / np.sqrt((h**2).sum())


def make_voice(rng, corpus):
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
    return voice


def make(rng, corpus, model, p_model, top=15.0):
    """Segunda etapa: el lazo de acople, con el proceso adentro."""
    n = SEC * c.SR
    voice = make_voice(rng, corpus)
    level = 10 ** (rng.uniform(-34, -12) / 20) / 0.08
    voice *= level
    bleed = colored_noise(rng, n) * 10 ** (rng.uniform(-55, -25) / 20)
    if "bleed" in corpus.v and rng.random() < 0.65:
        b = smooth_eq(rng, corpus.cut(rng, "bleed", n))
        bleed = bleed + b * 10 ** (rng.uniform(-32, -4) / 20)
    bleed = add_stage(rng, corpus, bleed, -32, -6)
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
        db = rng.uniform(-6, top, 2)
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


def worker(seed, d, weights, q, batch, ready, isolate, top):
    torch.set_num_threads(1)
    rng, corpus = np.random.default_rng(seed), Corpus(Path(d), "train")
    model, stamp, net = None, 0, c.Net()
    while True:
        if ready.value and ready.value != stamp:
            stamp = ready.value
            if model:
                c.lib().df_free(model)
            model = c.load_model(weights)
        p = isolate.value  # parte de ejemplos sin lazo
        xs = [make_isolate(rng, corpus) if rng.random() < p else make(rng, corpus, model, 0.75 if model else 0.0, top)
              for _ in range(batch)]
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


def errors(logits, z, scale=1.0):
    A, B, P, C, Al, Pl, Cl = z
    g = torch.sigmoid(logits)
    q = (g + 1e-5) ** 0.3
    mag = A * q.square() - 2 * B * q + C
    # sacar voz cuesta más que dejar pasar un poco de más
    extra = torch.where(q * A < B, 0.6, 0.0) * A * (q - B / A).square()
    noise = scale * (Al * g.square() - 2 * Pl * g + Cl).sum((1, 2)).clamp(min=0)
    sdr = torch.log10(noise + 3e-3).mean()  # relación voz / error, en décadas
    return (mag + extra).mean() + 0.25 * (A * q.square() - 2 * P * q + C).mean() + 0.2 * sdr


def loss_fn(net, z, bands=None):
    feat, *z = z.unbind(1)
    base, full = net.logits(feat, bands)
    part = z if bands is None else [x[:, :, bands] for x in z]
    # La primera parte también se corrige sola, en todas las bandas.
    return errors(full, part, feat.shape[2] / full.shape[2]) + 0.4 * errors(base, z)


def main():
    a = argparse.ArgumentParser()
    a.add_argument("data"), a.add_argument("out")
    a.add_argument("--minutes", type=float, default=60)
    a.add_argument("--batch", type=int, default=8)
    a.add_argument("--bands", type=int, default=0, help="bandas al azar por paso en la parte compartida (0 = todas)")
    a.add_argument("--isolate", type=float, default=0.6, help="fracción del tiempo solo para aislar la voz")
    a.add_argument("--workers", type=int, default=2)
    a.add_argument("--threads", type=int, default=2)
    a.add_argument("--device", default="cpu", help="cpu, mps o cuda")
    a.add_argument("--hidden-in", type=int, default=128)
    a.add_argument("--hidden", type=int, default=176)
    a.add_argument("--side", type=int, default=4)
    a.add_argument("--sub", type=int, default=48)
    a.add_argument("--keep", type=float, default=0.4, help="parte de ejemplos sin lazo en la etapa del acople")
    a.add_argument("--top", type=float, default=15.0, help="volumen máximo del lazo simulado, en dB sobre el acople")
    a.add_argument("--resume", default="", help="empezar desde los pesos de otro entrenamiento")
    a.add_argument("--lr", type=float, default=1.5e-3)
    a = a.parse_args()
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    torch.manual_seed(0)
    torch.set_num_threads(a.threads)
    dev = torch.device(a.device)
    net = c.Net.load(a.resume) if a.resume else c.Net(a.hidden_in, a.hidden, a.side, a.sub)
    net.to(dev)
    opt = torch.optim.AdamW(net.parameters(), a.lr, weight_decay=1e-4)
    step, spent, last = 0, 0.0, out / "last.pt"
    ema = {k: v.clone() for k, v in net.state_dict().items()}
    if last.exists():  # se cortó: sigue donde quedó
        d = torch.load(last, map_location=dev, weights_only=False)  # archivo propio; los viejos traen un número de numpy
        net.load_state_dict(d["net"]), opt.load_state_dict(d["opt"])
        ema, step, spent = d["ema"], d["step"], d["spent"]
        print(f"retomo en el paso {step}, minuto {spent:.0f}", flush=True)

    def with_ema(f):
        cur = {k: v.clone() for k, v in net.state_dict().items()}
        net.load_state_dict(ema)
        f()
        net.load_state_dict(cur)

    ctx = mp.get_context("spawn")
    q, ready, live = ctx.Queue(8), ctx.Value("i", 0), str(out / "live.bin")
    if a.resume or step:
        with_ema(lambda: net.export(live))
        ready.value = max(1, step)
    isolate = ctx.Value("d", 1.0 if spent / a.minutes < a.isolate else a.keep)
    seed = int.from_bytes(os.urandom(4), "little")
    ps = [ctx.Process(target=worker, args=(seed + i, a.data, live, q, 8, ready, isolate, a.top), daemon=True)
          for i in range(a.workers)]
    [p.start() for p in ps]
    t0, avg, wait, snap = time.time() - spent * 60, None, 0.0, int(spent // 60)
    pool, made, rng = deque(maxlen=800), 0, np.random.default_rng(seed)
    while True:
        spent = (time.time() - t0) / 60
        frac = spent / a.minutes
        if frac >= 1:
            break
        if isolate.value == 1.0 and frac >= a.isolate:
            isolate.value = a.keep  # sigue viendo ejemplos sin lazo, para no olvidarse de la voz
            print("empieza la etapa con el lazo de acople", flush=True)
        for g in opt.param_groups:
            g["lr"] = float(a.lr * min(1, (step + 1) / 300) * (0.5 * (1 + np.cos(np.pi * frac)) * 0.97 + 0.03))
        tw = time.time()
        # Simular cuesta más que entrenar: cada ejemplo queda un rato y se reutiliza.
        while len(pool) < min(240, pool.maxlen) or not q.empty():
            pool.extend(q.get(timeout=300))
            made += 8
            if len(pool) >= 240 and time.time() - tw > 5:
                break
        z = torch.from_numpy(np.stack([pool[i] for i in rng.choice(len(pool), a.batch, replace=False)])).to(dev)
        wait += time.time() - tw
        nb = z.shape[3]
        bands = torch.from_numpy(np.sort(rng.choice(nb, a.bands, replace=False))).to(dev) if 0 < a.bands < nb else None
        loss = loss_fn(net, z, bands)
        opt.zero_grad()
        loss.backward()
        norm = torch.nn.utils.clip_grad_norm_(net.parameters(), 1.0)
        val, norm = loss.item(), norm.item()
        if not np.isfinite(val) or not np.isfinite(norm):
            print("paso salteado: error no finito", flush=True)
            continue
        opt.step()
        step += 1
        avg = val if avg is None else 0.99 * avg + 0.01 * val
        with torch.no_grad():
            for k, v in net.state_dict().items():
                ema[k].lerp_(v, min(0.01, 1 / step))
        if step % 100 == 0:
            print(f"{step} {spent:.1f} min  loss {avg:.4f}  espera {wait:.0f}s  simulados {made}", flush=True)
        if step % 200 == 0:
            with_ema(lambda: (net.export(live), net.save(out / "model.pt")))
            if step >= 600:
                ready.value = step
            torch.save(dict(net=net.state_dict(), opt=opt.state_dict(), ema=ema, step=step, spent=spent),
                       out / "last.tmp")
            os.replace(out / "last.tmp", last)
            if int(spent // 60) > snap:  # una copia por hora, para comparar
                snap = int(spent // 60)
                with_ema(lambda: net.export(out / f"hora{snap}.bin"))
    net.load_state_dict(ema)
    net.export(out / "model.bin")
    net.save(out / "model.pt")
    print("listo", step)


if __name__ == "__main__":
    main()
