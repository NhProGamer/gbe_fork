#!/usr/bin/env python3
"""Smoke test for the spacewar_bridge IPC: sends Hello + GetFriends and prints
the parsed responses. No protobuf library required — we hand-encode/decode the
handful of fields we need.
"""
import socket
import struct
import sys


def varint_encode(n):
    out = bytearray()
    while n > 0x7f:
        out.append(0x80 | (n & 0x7f))
        n >>= 7
    out.append(n)
    return bytes(out)


def varint_decode(buf, off):
    n, shift = 0, 0
    while True:
        b = buf[off]
        off += 1
        n |= (b & 0x7f) << shift
        if not (b & 0x80):
            return n, off
        shift += 7


def tag(field, wire):
    return varint_encode((field << 3) | wire)


def make_envelope(seq, body_field, body_bytes):
    # Envelope { seq=1, oneof { field_N body_bytes } }
    return (tag(1, 0) + varint_encode(seq)
            + tag(body_field, 2) + varint_encode(len(body_bytes)) + body_bytes)


def send_frame(sock, payload):
    sock.sendall(struct.pack("<I", len(payload)) + payload)


def recv_frame(sock):
    hdr = b""
    while len(hdr) < 4:
        chunk = sock.recv(4 - len(hdr))
        if not chunk:
            raise ConnectionError("peer closed during header")
        hdr += chunk
    (length,) = struct.unpack("<I", hdr)
    body = b""
    while len(body) < length:
        chunk = sock.recv(length - len(body))
        if not chunk:
            raise ConnectionError("peer closed during body")
        body += chunk
    return body


def parse_fields(buf):
    """Yield (field_number, wire_type, value) tuples. value is int for wire 0,
    bytes for wire 2."""
    off = 0
    while off < len(buf):
        t, off = varint_decode(buf, off)
        field = t >> 3
        wire = t & 0x7
        if wire == 0:
            v, off = varint_decode(buf, off)
            yield field, 0, v
        elif wire == 2:
            ln, off = varint_decode(buf, off)
            yield field, 2, buf[off:off + ln]
            off += ln
        else:
            raise ValueError(f"unsupported wire type {wire} at offset {off}")


def find_field(buf, num):
    for f, _, v in parse_fields(buf):
        if f == num:
            return v
    return None


def find_submsg(buf, num):
    """Return raw bytes of submessage at field `num`, or None."""
    for f, w, v in parse_fields(buf):
        if f == num and w == 2:
            return v
    return None


def repeated_submsg(buf, num):
    return [v for f, w, v in parse_fields(buf) if f == num and w == 2]


def main():
    host = ("127.0.0.1", 47600)
    print(f"connecting to {host[0]}:{host[1]}")
    s = socket.create_connection(host)

    # Envelope { seq=1, hello = Hello { protocol_version=1 } }
    hello_body = tag(1, 0) + varint_encode(1)
    send_frame(s, make_envelope(seq=1, body_field=10, body_bytes=hello_body))

    resp = recv_frame(s)
    # Envelope.hello_ack lives at field 11.
    ack = find_submsg(resp, 11)
    if ack is None:
        print("no hello_ack in response:", resp.hex())
        return 1
    ok = bool(find_field(ack, 1))
    bridge_id = find_field(ack, 2) or 0
    persona = find_field(ack, 3) or b""
    err = find_field(ack, 4) or b""
    print(f"hello_ack: ok={ok} steam_id={bridge_id} "
          f"persona={persona.decode(errors='replace')!r} error={err!r}")
    if not ok:
        return 2

    # Envelope { seq=2, get_friends_req = {} } → field 30, empty body
    send_frame(s, make_envelope(seq=2, body_field=30, body_bytes=b""))

    resp = recv_frame(s)
    fresp = find_submsg(resp, 31)  # get_friends_resp
    if fresp is None:
        print("no get_friends_resp in response:", resp.hex())
        return 3

    friends = repeated_submsg(fresp, 1)  # MirroredFriend friends = 1
    print(f"got {len(friends)} mirrored friend(s):")
    for i, f in enumerate(friends):
        sid = find_field(f, 1) or 0
        name = find_field(f, 2) or b""
        state = find_field(f, 3) or 0
        appid = find_field(f, 4) or 0
        print(f"  [{i:2d}] {sid}  state={state}  appid={appid}  "
              f"name={name.decode(errors='replace')!r}")

    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(99)
