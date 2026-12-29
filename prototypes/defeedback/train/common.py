"""Piezas compartidas: simulador (libsim), salas sintéticas, bandas y modelo."""
import ctypes as C
import os

import numpy as np
import torch
from scipy.signal import fftconvolve

SR, FFT, HOP, NET_HOP = 48000, 1024, 64, 128
BINS = FFT // 2 + 1
F = C.POINTER(C.c_float)
_lib = None


def lib():
    global _lib
    if _lib is None:
        _lib = C.CDLL(os.environ.get("DF_LIB", "./libsim.so"))
        _lib.df_load.restype = C.c_void_p
        _lib.df_load.argtypes = [C.c_char_p]
        _lib.df_free.argtypes = [C.c_void_p]
        _lib.df_closed_loop.argtypes = [C.c_void_p, F, F, C.c_int, F, C.c_int, F, C.c_float, C.c_float,
                                        C.c_float, F, F]
        _lib.df_notches.argtypes = [C.c_int, F]
        _lib.df_process.argtypes = [C.c_void_p, F, C.c_int, C.c_float, C.c_float, F]
    return _lib


def _p(a):
    return a.ctypes.data_as(F)


def _f(a):
    return np.ascontiguousarray(a, dtype=np.float32)


def load_model(path):
    m = lib().df_load(str(path).encode())
    if not m:
        raise RuntimeError(f"no se pudo cargar {path}")
    return m


def closed_loop(model, voice, bleed, h, gain, limit=0.9, low=1.0, high=1.0):
    """Devuelve (mic, salida del PA). h incluye la latencia; se le sacan HOP muestras."""
    n = len(voice) // HOP * HOP
    assert not np.any(h[:HOP]), "el lazo necesita al menos 64 muestras de demora"
    voice, bleed, h2 = _f(voice[:n]), _f(bleed[:n]), _f(h[HOP:])
    gain = _f(np.broadcast_to(gain, n))
    mic, out = np.zeros(n, np.float32), np.zeros(n, np.float32)
    lib().df_closed_loop(model, _p(voice), _p(bleed), n, _p(h2), len(h2), _p(gain), limit, low, high,
                         _p(mic), _p(out))
    return mic, out


def process(model, x, low=1.0, high=1.0):
    n = len(x) // HOP * HOP
    x, y = _f(x[:n]), np.zeros(n, np.float32)
    lib().df_process(model, _p(x), n, low, high, _p(y))
    return y


def normalize_loop(h):
    """Escala h para que con ganancia 1 (0 dB) el lazo esté justo en el límite del acople."""
    peak = np.abs(np.fft.rfft(h, 4 * len(h))).max()
    return (h / peak).astype(np.float32)


def loop_peaks(h):
    """Máximo de |H| alrededor de cada bin: cuánto realimenta la sala en esa banda."""
    H = np.abs(np.fft.rfft(h, 65536))
    H = np.append(H[: BINS * 64 - 32], np.zeros(64))
    return np.array([H[max(0, k * 64 - 64) : k * 64 + 65].max() for k in range(BINS)], np.float32)


def ideal_cut(peaks, gain, margin_db=-3.0, floor_db=-20.0):
    """Corte mínimo por bin para que el lazo quede estable, con un margen. gain: [cuadros]."""
    e = 10 ** (margin_db / 20) / (np.asarray(gain)[:, None] * peaks[None] + 1e-9)
    return np.clip(e, 10 ** (floor_db / 20), 1).astype(np.float32)


def random_eq(rng, n=2048):
    """Respuesta de parlante + micrófono: lomas y pozos al azar, pasa altos y caída arriba."""
    f = np.fft.rfftfreq(n, 1 / SR) + 1.0
    db = np.zeros(len(f))
    for _ in range(rng.integers(3, 10)):
        fc, width = np.exp(rng.uniform(np.log(100), np.log(14000))), rng.uniform(0.05, 0.8)
        db += rng.uniform(-9, 9) * np.exp(-0.5 * (np.log2(f / fc) / width) ** 2)
    db -= 12 * np.log2(1 + (rng.uniform(50, 160) / f) ** 2)
    db -= rng.uniform(0, 5) * np.maximum(0, np.log2(f / rng.uniform(1000, 8000)))
    # fase mínima por cepstrum
    c = np.fft.irfft(db * np.log(10) / 20)
    c[1 : n // 2] *= 2
    c[n // 2 + 1 :] = 0
    return np.fft.irfft(np.exp(np.fft.rfft(c)))


def random_room(rng):
    """Camino PA -> micrófono para entrenar: llegada directa, reflexiones y cola."""
    delay = int(rng.uniform(0.003, 0.012) * SR) + int(np.exp(rng.uniform(np.log(0.001), np.log(0.05))) * SR)
    rt = np.exp(rng.uniform(np.log(0.25), np.log(2.0)))
    n = int(min(0.8, rt * 0.7) * SR)
    t = np.arange(n) / SR
    tail = np.zeros(n)
    for lo, hi, k in ((60, 400, 1.2), (400, 2500, 1.0), (2500, 9000, 0.7), (9000, 20000, 0.4)):
        s = np.fft.rfft(rng.standard_normal(n))
        f = np.fft.rfftfreq(n, 1 / SR)
        s[(f < lo) | (f >= hi)] = 0
        tail += np.fft.irfft(s, n) * 10 ** (-3 * t / (rt * k))
    tail *= np.minimum(1, t / rng.uniform(0.002, 0.03))
    tail /= np.sqrt((tail**2).sum())
    early = np.zeros(n)
    early[0] = 1
    for _ in range(rng.integers(2, 14)):
        early[int(rng.uniform(0.0005, 0.06) * SR)] += rng.normal() * 0.5
    h = early / np.sqrt((early**2).sum()) + tail * 10 ** (rng.uniform(-12, 6) / 20)
    h = fftconvolve(h, random_eq(rng))[:n]
    return normalize_loop(np.concatenate([np.zeros(max(delay, HOP)), h]))


def band_matrices():
    """Bandas triangulares: un bin cada una abajo (47 Hz), cada vez más anchas arriba."""
    centers, c = [], 1.0
    while c < BINS - 1:
        centers.append(c)
        c += max(1.0, c * 0.045)
    centers = np.round(np.array(centers + [BINS - 1]))
    k = np.arange(BINS)
    to_bin = np.stack([np.interp(k, centers, e) for e in np.eye(len(centers))], 1)
    to_band = (to_bin / to_bin.sum(0)).T
    return to_band.astype(np.float32), to_bin.astype(np.float32)


def analysis_window():
    n, k = np.arange(FFT), FFT - HOP
    return np.where(n < k, np.sin(np.pi * (n + 0.5) / (2 * k)),
                    np.cos(np.pi * (n - k + 0.5) / (2 * HOP))).astype(np.float32)


def stft(x):
    """x [lote, n] -> [lote, cuadros, bins], alineado con los cuadros en que corre la red."""
    w = torch.from_numpy(analysis_window())
    x = torch.nn.functional.pad(x, (FFT - HOP, 0))
    return torch.fft.rfft(x.unfold(1, FFT, NET_HOP) * w)


class Net(torch.nn.Module):
    """Dos partes que se suman: una mira todo el espectro junto y reconoce la voz; la otra es
    una GRU chica, la misma para todas las bandas, que mira cada banda con sus vecinas. Un tono
    que acopla se ve igual en cualquier frecuencia, así que lo aprendido en una sirve en todas."""

    POS = 4

    def __init__(self, hidden_in=128, hidden=176, side=4, sub=48):
        super().__init__()
        self.cfg = dict(hidden_in=hidden_in, hidden=hidden, side=side, sub=sub)
        self.SIDE, self.SUB = side, sub
        a, b = band_matrices()
        self.register_buffer("to_band", torch.from_numpy(a))
        self.register_buffer("to_bin", torch.from_numpy(b))
        nb = a.shape[0]
        self.inp = torch.nn.Linear(nb, hidden_in)
        self.g1 = torch.nn.GRU(hidden_in, hidden, batch_first=True)
        self.g2 = torch.nn.GRU(hidden, hidden, batch_first=True)
        self.out = torch.nn.Linear(2 * hidden, nb)
        self.pos = torch.nn.Parameter(torch.randn(nb, self.POS) * 0.3)
        self.sub = torch.nn.GRU(2 * self.SIDE + 2 + self.POS, self.SUB, batch_first=True)
        self.sub_out = torch.nn.Linear(self.SUB, 1)
        torch.nn.init.zeros_(self.sub_out.weight), torch.nn.init.zeros_(self.sub_out.bias)

    def features(self, power):
        return (torch.log10(power @ self.to_band.T + 1e-8) + 3) * 0.5

    def logits(self, feat, bands=None):
        """Devuelve la salida de la primera parte sola y la completa. bands: calcular la parte
        compartida solo en esas bandas (al entrenar, para ahorrar memoria y tiempo)."""
        a, _ = self.g1(torch.tanh(self.inp(feat)))
        b, _ = self.g2(a)
        base = self.out(torch.cat([a, b], -1))
        n, t, nb = feat.shape
        bands = torch.arange(nb, device=feat.device) if bands is None else bands
        side = torch.arange(-self.SIDE, self.SIDE + 1, device=feat.device)
        near = feat[:, :, (bands[:, None] + side).clamp(0, nb - 1)]  # [lote, cuadros, bandas, vecinas]
        some, m = base[:, :, bands], len(bands)
        x = torch.cat([near, some[..., None] * 0.2, self.pos[bands].expand(n, t, m, self.POS)], -1)
        h, _ = self.sub(x.transpose(1, 2).reshape(n * m, t, -1))
        return base, some + self.sub_out(h).reshape(n, m, t).transpose(1, 2)

    def band_gains(self, feat):
        return torch.sigmoid(self.logits(feat)[1])

    def forward(self, power):
        return self.band_gains(self.features(power)) @ self.to_bin.T

    def export(self, path):
        nb, hi = self.inp.in_features, self.inp.out_features
        with open(str(path) + ".tmp", "wb") as f:
            np.array([0x33464644, nb, hi, self.g1.hidden_size], np.int32).tofile(f)
            wr = lambda t: t.detach().cpu().numpy().astype(np.float32).tofile(f)
            wr(self.to_band), wr(self.to_bin)
            for w, b in [(self.inp.weight, self.inp.bias)] + [
                (getattr(g, f"weight_{s}_l0"), getattr(g, f"bias_{s}_l0"))
                for g in (self.g1, self.g2) for s in ("ih", "hh")
            ] + [(self.out.weight, self.out.bias)]:
                wr(w.T.contiguous()), wr(b)
            np.array([self.SIDE, self.SUB, self.POS], np.int32).tofile(f)
            wr(self.pos)
            for w, b in ((self.sub.weight_ih_l0, self.sub.bias_ih_l0),
                         (self.sub.weight_hh_l0, self.sub.bias_hh_l0),
                         (self.sub_out.weight, self.sub_out.bias)):
                wr(w.T.contiguous()), wr(b)
        os.replace(str(path) + ".tmp", path)

    def save(self, path, state=None):
        torch.save({"cfg": self.cfg, "state": state or self.state_dict()}, str(path) + ".tmp")
        os.replace(str(path) + ".tmp", path)

    @classmethod
    def load(cls, path):
        d = torch.load(path, map_location="cpu")
        net = cls(**d["cfg"]) if "cfg" in d else cls()
        net.load_state_dict(d.get("state", d), strict="cfg" in d)  # los primeros no tenían toda la red
        return net
