"""Baja solo los canales de voz de Saraga Carnatic (2,2 GB de un zip de 14 GB).

  python3 saraga.py <carpeta de salida>

Conciertos reales, con la voz tomada de la consola. Licencia CC BY-NC-SA 4.0: uso no comercial.
https://zenodo.org/records/4301737
"""
import http.client
import io
import sys
import time
import urllib.request
import zipfile
import zlib
from multiprocessing import Process
from pathlib import Path

URL = "https://zenodo.org/api/records/4301737/files/saraga1.5_carnatic.zip/content"


class Remote(io.RawIOBase):
    """Un archivo web que se lee por partes, para no bajar el zip entero."""

    def __init__(self, url):
        self.url, self.pos = url, 0
        with self.get(0, 0) as r:
            self.size = int(r.headers["Content-Range"].split("/")[1])

    def get(self, a, b):
        return urllib.request.urlopen(urllib.request.Request(self.url, headers={"Range": f"bytes={a}-{b}"}), timeout=60)

    def seekable(self):
        return True

    def readable(self):
        return True

    def tell(self):
        return self.pos

    def seek(self, off, whence=0):
        self.pos = off + (0, self.pos, self.size)[whence]
        return self.pos

    def readinto(self, b):
        end = min(self.size, self.pos + len(b))
        if end <= self.pos:
            return 0
        for k in range(8):
            try:
                with self.get(self.pos, end - 1) as r:
                    d = r.read()
                break
            except (OSError, http.client.HTTPException):  # Zenodo a veces corta a mitad de lectura
                if k == 7:
                    raise
                time.sleep(5 * (k + 1))
        b[: len(d)] = d
        self.pos += len(d)
        return len(d)


def run(k, total, out):
    z = zipfile.ZipFile(io.BufferedReader(Remote(URL), 1 << 22))
    names = [n for n in z.namelist() if n.endswith("vocal.mp3") and not n.startswith("__MACOSX")]
    for n in names[k::total]:
        p = out / f"{zlib.crc32(n.split('/')[1].encode()):08x}_{zlib.crc32(n.encode()):08x}.mp3"
        if p.exists():
            continue
        p.with_suffix(".tmp").write_bytes(z.read(n))
        p.with_suffix(".tmp").rename(p)
        print(n, flush=True)


if __name__ == "__main__":
    out = Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    ps = [Process(target=run, args=(k, 3, out)) for k in range(3)]
    [p.start() for p in ps]
    [p.join() for p in ps]
    sys.exit(any(p.exitcode for p in ps))
