#!/usr/bin/env python3
"""Decrypt (retail AES) + decompress (none/basic/LZX) an XEX2.
Writes <out>.xex (plain XEX: enc=0, comp=0) and <out>.pe (raw memory image).
Usage: xex_unpack.py default.xex out_prefix"""
import hashlib, struct, subprocess, sys
RETAIL_KEY = "20B185A59D28FDC340583FBB0896BF91"

def aes(data, key_hex, mode):
    return subprocess.run(["openssl", "enc", "-d", f"-aes-128-{mode}", "-K", key_hex,
                           *(["-iv", "0"*32] if mode == "cbc" else []), "-nopad"],
                          input=data, capture_output=True, check=True).stdout


class Bits:
    """LZX bit reader: 16-bit little-endian words, most significant bit first."""
    def __init__(self, data):
        self.d, self.p, self.buf, self.n = data + b"\0" * 8, 0, 0, 0

    def fill(self, n):
        while self.n < n:
            w = self.d[self.p] | self.d[self.p + 1] << 8 if self.p + 1 < len(self.d) else 0
            self.p += 2
            self.buf = (self.buf << 16) | w
            self.n += 16

    def read(self, n):
        if n == 0:
            return 0
        self.fill(n)
        self.n -= n
        v = self.buf >> self.n
        self.buf &= (1 << self.n) - 1
        return v

    def align(self):
        self.n -= self.n % 16
        self.buf &= (1 << self.n) - 1


def make_table(lens):
    """Canonical Huffman: a direct lookup of 16 bits -> (symbol << 5 | length)."""
    table = [0] * 65536
    pos = 0
    for n in range(1, 17):
        step = 1 << (16 - n)
        for sym, l in enumerate(lens):
            if l == n:
                if pos + step > 65536:
                    raise SystemExit("LZX: bad Huffman table")
                table[pos:pos + step] = [sym << 5 | n] * step
                pos += step
    if pos not in (0, 65536):
        raise SystemExit("LZX: incomplete Huffman table")
    return table


def sym(b, table):
    b.fill(16)
    e = table[(b.buf >> (b.n - 16)) & 0xFFFF]
    n = e & 31
    if not n:
        raise SystemExit("LZX: bad code")
    b.n -= n
    b.buf &= (1 << b.n) - 1
    return e >> 5


def read_lens(b, lens, first, last):
    pre = make_table([b.read(4) for _ in range(20)])
    i = first
    while i < last:
        z = sym(b, pre)
        if z == 17:
            run, v = b.read(4) + 4, 0
        elif z == 18:
            run, v = b.read(5) + 20, 0
        elif z == 19:
            run = b.read(1) + 4
            v = (lens[i] - sym(b, pre)) % 17
        else:
            run, v = 1, (lens[i] - z) % 17
        for _ in range(run):
            if i < last:
                lens[i] = v
                i += 1


def lzx(data, window_bits, out_size):
    """LZX as XEX uses it (one stream, 32 KB frames, no reset)."""
    slots = {15: 30, 16: 32, 17: 34, 18: 36, 19: 38, 20: 42, 21: 50}[window_bits]
    extra, base = [], []
    pos = 0
    for i in range(51):
        extra.append(0 if i < 4 else min(17, (i - 2) // 2))
        base.append(pos)
        pos += 1 << extra[i]
    b = Bits(data)
    out = bytearray()
    main, length = [0] * (256 + slots * 8), [0] * 249
    r0 = r1 = r2 = 1
    e8_size = (b.read(16) << 16 | b.read(16)) if b.read(1) else 0
    left = kind = 0
    mt = lt = at = None
    frame_end = 0
    raw = False
    while len(out) < out_size:
        frame_end = min(frame_end + 32768, out_size)
        while len(out) < frame_end:
            if left == 0:
                if raw and rawlen & 1:
                    b.p += 1                      # uncompressed blocks are padded to 16 bits
                raw = False
                kind = b.read(3)
                left = b.read(8) << 16 | b.read(8) << 8 | b.read(8)
                if kind == 2:
                    at = make_table([b.read(3) for _ in range(8)])
                if kind in (1, 2):
                    read_lens(b, main, 0, 256)
                    read_lens(b, main, 256, len(main))
                    mt = make_table(main)
                    read_lens(b, length, 0, 249)
                    lt = make_table(length)
                elif kind == 3:
                    if b.n == 0:
                        b.fill(16)
                    b.p -= 2 * (b.n // 16)        # back to the byte stream (whole words not used yet)
                    b.n = b.buf = 0
                    r0, r1, r2 = struct.unpack_from("<III", b.d, b.p)
                    b.p += 12
                    raw, rawlen = True, left
                else:
                    raise SystemExit(f"LZX: bad block type {kind}")
            if raw:
                n = min(left, frame_end - len(out))
                out += b.d[b.p:b.p + n]
                b.p += n
                left -= n
                continue
            while left > 0 and len(out) < frame_end:
                s = sym(b, mt)
                if s < 256:
                    out.append(s)
                    left -= 1
                    continue
                s -= 256
                n = s & 7
                if n == 7:
                    n += sym(b, lt)
                n += 2
                slot = s >> 3
                if slot == 0:
                    off = r0
                elif slot == 1:
                    off, r1, r0 = r1, r0, r1
                elif slot == 2:
                    off, r2, r0 = r2, r0, r2
                else:
                    x = extra[slot]
                    if kind == 2 and x >= 3:
                        v = b.read(x - 3) << 3
                        v += sym(b, at)
                    else:
                        v = b.read(x)
                    off = base[slot] + v - 2
                    r2, r1, r0 = r1, r0, off
                start = len(out) - off
                if start < 0:
                    raise SystemExit("LZX: match before the start")
                if off >= n:
                    out += out[start:start + n]
                else:
                    piece = bytes(out[start:])
                    out += (piece * (n // off + 1))[:n]
                left -= n
        if not raw:
            b.align()
    if e8_size:
        undo_e8(out, e8_size)
    return bytes(out[:out_size])


def undo_e8(out, size):
    for frame in range(0, min(len(out), 32768 * 32768), 32768):
        end = min(frame + 32768, len(out)) - 10
        i = out.find(0xE8, frame, max(frame, end))
        while i != -1:
            a, = struct.unpack_from("<i", out, i + 1)
            if -i <= a < size:
                struct.pack_into("<i", out, i + 1, a - i if a >= 0 else a + size)
            i = out.find(0xE8, i + 5, max(i + 5, end))


def lzx_payload(payload, block_size, block_hash):
    """Take the LZX stream out of the XEX's hashed blocks, checking every hash."""
    stream, p = bytearray(), 0
    while block_size:
        block = payload[p:p + block_size]
        if hashlib.sha1(block).digest() != block_hash:
            raise SystemExit(f"LZX: block at {p:#x} has the wrong hash")
        q = 24
        while True:
            n, = struct.unpack_from(">H", block, q)
            q += 2
            if n == 0:
                break
            stream += block[q:q + n]
            q += n
        p += block_size
        block_size, = struct.unpack_from(">I", block, 0)
        block_hash = block[4:24]
    return bytes(stream)


def main():
    src, out = sys.argv[1], sys.argv[2]
    d = bytearray(open(src, "rb").read())
    assert d[:4] == b"XEX2"
    _, _, pe_off, _, sec_off, n = struct.unpack_from(">4sIIIII", d, 0)
    H = {k: v for k, v in (struct.unpack_from(">II", d, 24 + i*8) for i in range(n))}
    ff = H[0x3FF]
    ffsize, enc, comp = struct.unpack_from(">IHH", d, ff)
    print(f"encryption={enc} compression={comp}")
    image_size, = struct.unpack_from(">I", d, sec_off + 4)
    payload = bytes(d[pe_off:])
    if enc == 1:
        file_key = bytes(d[sec_off + 0x150: sec_off + 0x160])
        session = aes(file_key, RETAIL_KEY, "ecb").hex()
        payload = aes(payload[:len(payload)//16*16], session, "cbc") + payload[len(payload)//16*16:]
    if comp == 0:
        image = payload
    elif comp == 1:
        image = bytearray(); p = 0
        for i in range((ffsize - 8)//8):
            ds, zs = struct.unpack_from(">II", d, ff + 8 + i*8)
            image += payload[p:p+ds]; p += ds
            image += b"\0"*zs
        image = bytes(image)
    elif comp == 2:
        window, block_size = struct.unpack_from(">II", d, ff + 8)
        stream = lzx_payload(payload, block_size, bytes(d[ff + 16:ff + 36]))
        image = lzx(stream, window.bit_length() - 1, image_size)
    else:
        raise SystemExit(f"compression {comp} not handled by this script")
    image = image[:image_size].ljust(image_size, b"\0")
    assert image[:2] == b"MZ", "decryption failed (no MZ header)"
    open(out + ".pe", "wb").write(image)
    struct.pack_into(">IHH", d, ff, 8, 0, 0)   # mark plain
    open(out + ".xex", "wb").write(bytes(d[:pe_off]) + image)
    print("ok image_size", hex(image_size))


if __name__ == "__main__":
    main()
