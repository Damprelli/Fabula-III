"""Fable III book.babel reader/writer (BE, UTF-16BE records in zlib blocks).
Layout: [hdr 8][N*(id,tag,off)][nblocks][nblocks*(tag,csz,usz,zlib)][tail]."""
import struct, zlib

class Babel:
    def __init__(self, path):
        d = open(path, 'rb').read()
        self.header = d[:8]
        n = struct.unpack('>I', d[4:8])[0]
        self.entries = [struct.unpack('>3I', d[8+i*12:20+i*12]) for i in range(n)]
        pos = 8 + n*12
        nb = struct.unpack('>I', d[pos:pos+4])[0]; pos += 4
        self.blocks = []
        for _ in range(nb):
            tag, csz, usz = struct.unpack('>3I', d[pos:pos+12]); pos += 12
            raw = zlib.decompressobj().decompress(d[pos:pos+csz])
            assert len(raw) == usz
            self.blocks.append((tag, raw)); pos += csz
        self.tail = d[pos:]
        self.tag_index = {t: i for i, (t, _) in enumerate(self.blocks)}

    def raw_text(self, i):
        _, tag, off = self.entries[i]
        blk = self.blocks[self.tag_index[tag]][1]
        ln = struct.unpack('>I', blk[off:off+4])[0]
        return blk[off+4:off+4+ln*2].decode('utf-16be', errors='surrogatepass')

    def texts(self):
        return {self.entries[i][0]: self.raw_text(i) for i in range(len(self.entries))}

def write_babel(b, new_by_id, out_path):
    """new_by_id: string id -> raw text incl. trailing nulls. Records sharing an
    offset stay shared. Each original block is rewritten in place (same tag)."""
    by_block = {}
    for i, (_, tag, off) in enumerate(b.entries):
        by_block.setdefault(tag, []).append(i)
    new_entries = [None]*len(b.entries)
    body = bytearray()
    for tag, _ in b.blocks:
        idxs = sorted(by_block.get(tag, []), key=lambda i: b.entries[i][2])
        cur = bytearray(); seen = {}
        for i in idxs:
            eid, _, off = b.entries[i]
            text = new_by_id.get(eid)
            if text is None: text = b.raw_text(i)
            key = (off, text)
            if key in seen:
                new_entries[i] = struct.pack('>3I', eid, tag, seen[key]); continue
            enc = text.encode('utf-16be', errors='surrogatepass')
            seen[key] = len(cur)
            new_entries[i] = struct.pack('>3I', eid, tag, len(cur))
            cur += struct.pack('>I', len(enc)//2) + enc
        comp = zlib.compress(bytes(cur), 9)
        body += struct.pack('>3I', tag, len(comp), len(cur)) + comp
    data = b.header + b''.join(new_entries) + struct.pack('>I', len(b.blocks)) + bytes(body) + b.tail
    open(out_path, 'wb').write(data)
    return len(data)
