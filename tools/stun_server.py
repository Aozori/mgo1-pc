"""Minimal classic STUN (RFC 3489) responder for local testing of the
"Checking UDP port..." step (the game asks mgs3sstun.konamionline.com:3478).

The mgops server has no STUN part, so this answers Binding Requests with
MAPPED-ADDRESS / SOURCE-ADDRESS / CHANGED-ADDRESS. It has only one address, so
CHANGE-REQUEST (other IP/port) is answered from the primary port when
--honour-change is not given; with it, port changes are sent from the second
port and IP changes are dropped (looks like a port-restricted NAT).

Every packet is logged as hex so unknown request formats can be studied.

    python -I tools/stun_server.py [--host 127.0.0.1] [--port 3478]
"""
import argparse
import select
import socket
import struct
import time

BIND_REQ, BIND_RESP = 0x0001, 0x0101
MAPPED, RESP_ADDR, CHANGE_REQ, SOURCE, CHANGED = 0x0001, 0x0002, 0x0003, 0x0004, 0x0005


def addr_attr(kind, ip, port):
    return struct.pack(">HHBBH4s", kind, 8, 0, 1, port, socket.inet_aton(ip))


def parse_attrs(body):
    attrs, i = {}, 0
    while i + 4 <= len(body):
        t, n = struct.unpack_from(">HH", body, i)
        attrs[t] = body[i + 4:i + 4 + n]
        i += 4 + n
    return attrs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=3478)
    ap.add_argument("--honour-change", action="store_true")
    args = ap.parse_args()

    primary = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    primary.bind((args.host, args.port))
    alt = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    alt.bind((args.host, args.port + 1))
    print(f"[stun] listening on {args.host}:{args.port} (alt port {args.port + 1})", flush=True)

    while True:
        ready, _, _ = select.select([primary, alt], [], [])
        for sock in ready:
            data, src = sock.recvfrom(2048)
            local = sock.getsockname()
            stamp = time.strftime("%H:%M:%S")
            print(f"[stun {stamp}] {len(data)} bytes from port {src[1]} to port {local[1]}: {data[:64].hex()}", flush=True)
            if len(data) < 20:
                continue
            mtype, mlen = struct.unpack_from(">HH", data, 0)
            tid = data[4:20]
            if mtype != BIND_REQ:
                print(f"[stun]   not a binding request (type 0x{mtype:04X})", flush=True)
                continue
            attrs = parse_attrs(data[20:20 + mlen])
            change = struct.unpack(">I", attrs[CHANGE_REQ])[0] if len(attrs.get(CHANGE_REQ, b"")) == 4 else 0
            out_sock = sock
            if args.honour_change and change & 4:
                print("[stun]   change-IP requested: dropped (only one address)", flush=True)
                continue
            if args.honour_change and change & 2:
                out_sock = alt if sock is primary else primary
            reply_to = src
            if RESP_ADDR in attrs and len(attrs[RESP_ADDR]) == 8:
                _, _, rport, rip = struct.unpack(">BBH4s", attrs[RESP_ADDR])
                reply_to = (socket.inet_ntoa(rip), rport)
            o = out_sock.getsockname()
            body = addr_attr(MAPPED, src[0], src[1]) + addr_attr(SOURCE, o[0], o[1]) + addr_attr(CHANGED, args.host, args.port + 1)
            out_sock.sendto(struct.pack(">HH", BIND_RESP, len(body)) + tid + body, reply_to)
            print(f"[stun]   binding response (change flags {change:#x}) from port {o[1]}", flush=True)


if __name__ == "__main__":
    main()
