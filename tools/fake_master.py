#!/usr/bin/env python3
"""Master PTPv2 de prueba (dos pasos, E2E, dominio 0).

Sirve para probar ptpmon sin la consola. No es preciso: usa timestamps de Python.
  python3 tools/fake_master.py --iface-ip 192.168.1.20
En la misma máquina que ptpmon, correr ptpmon con --multicast-loop.
"""
import argparse
import select
import socket
import struct
import time

GROUP = "224.0.1.129"
CLOCK_ID = bytes([0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x01])
PORT_ID = CLOCK_ID + struct.pack(">H", 1)


def header(msg_type, length, seq, control, log_interval, flags=0):
    return struct.pack(
        ">BBHBBHq4s10sHBb",
        msg_type, 2, length, 0, 0, flags, 0, b"\0" * 4, PORT_ID, seq, control, log_interval,
    )


def ts(ns):
    sec, nsec = divmod(ns, 1_000_000_000)
    return struct.pack(">HIL", sec >> 32, sec & 0xFFFFFFFF, nsec)


def announce(seq):
    body = ts(0) + struct.pack(">hB", 37, 0)
    body += struct.pack(">BBBHB", 128, 248, 0xFE, 0xFFFF, 128) + CLOCK_ID
    body += struct.pack(">HB", 0, 0xA0)
    return header(0xB, 64, seq, 5, 1) + body


def open_sock(port, iface_ip):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    if hasattr(socket, "SO_REUSEPORT"):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    s.bind(("", port))
    mreq = socket.inet_aton(GROUP) + socket.inet_aton(iface_ip)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(iface_ip))
    s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_LOOP, 1)
    s.setblocking(False)
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iface-ip", required=True)
    ap.add_argument("--duration", type=float, default=0)
    args = ap.parse_args()

    ev = open_sock(319, args.iface_ip)
    gen = open_sock(320, args.iface_ip)
    seq_sync = seq_ann = 0
    start = time.monotonic()
    next_sync = next_ann = start
    while not args.duration or time.monotonic() - start < args.duration:
        now = time.monotonic()
        if now >= next_ann:
            gen.sendto(announce(seq_ann), (GROUP, 320))
            seq_ann = (seq_ann + 1) & 0xFFFF
            next_ann += 2.0
        if now >= next_sync:
            t1 = time.time_ns()
            ev.sendto(header(0x0, 44, seq_sync, 0, -3, flags=0x0200) + ts(0), (GROUP, 319))
            gen.sendto(header(0x8, 44, seq_sync, 2, -3) + ts(t1), (GROUP, 320))
            seq_sync = (seq_sync + 1) & 0xFFFF
            next_sync += 0.125
        r, _, _ = select.select([ev], [], [], 0.01)
        if ev in r:
            try:
                data, _ = ev.recvfrom(1500)
            except BlockingIOError:
                continue
            t4 = time.time_ns()
            if len(data) >= 44 and data[0] & 0x0F == 0x1:
                seq = struct.unpack(">H", data[30:32])[0]
                requesting = data[20:30]
                resp = header(0x9, 54, seq, 3, 0) + ts(t4) + requesting
                gen.sendto(resp, (GROUP, 320))


if __name__ == "__main__":
    main()
