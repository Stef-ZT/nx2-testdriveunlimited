"""The parts of a PE image (sections, imports) the recompiler reads from the exe."""
import struct
from pathlib import Path


class Image:
    def __init__(self, path):
        d = self.data = Path(path).read_bytes()
        pe, = struct.unpack_from('<I', d, 0x3c)
        _, count, _, _, _, opts, _ = struct.unpack_from('<HHIIIHH', d, pe + 4)
        opt = pe + 24
        self.base, = struct.unpack_from('<I', d, opt + 28)
        self.dirs = [struct.unpack_from('<II', d, opt + 96 + i * 8) for i in range(16)]
        self.sections = []
        for i in range(count):
            name, vsize, rva, rsize, raw = struct.unpack_from('<8sIIII', d, opt + opts + i * 40)
            self.sections.append(dict(name=name.rstrip(b'\0').decode(), start=self.base + rva,
                                      end=self.base + rva + max(vsize, rsize), vsize=vsize, rva=rva, raw=raw, rsize=rsize))

    def section_of(self, va):
        for s in self.sections:
            if s['start'] <= va < s['end']:
                return s['name']
        return None

    def off(self, rva):
        for s in self.sections:
            if s['rva'] <= rva < s['rva'] + s['rsize']:
                return s['raw'] + rva - s['rva']
        raise ValueError(hex(rva))

    def cstr(self, rva):
        o = self.off(rva)
        return self.data[o:self.data.index(b'\0', o)].decode('latin1')

    def imports(self):
        """{iat_va: 'dll!name'}"""
        rva, size = self.dirs[1]
        out = {}
        o = self.off(rva)
        while True:
            oft, _, _, name_rva, ft = struct.unpack_from('<IIIII', self.data, o)
            if not name_rva:
                break
            dll = self.cstr(name_rva).lower()
            look = oft or ft
            i = 0
            while True:
                v, = struct.unpack_from('<I', self.data, self.off(look) + i * 4)
                if not v:
                    break
                fn = ('#%d' % (v & 0xffff)) if v & 0x80000000 else self.cstr(v + 2)
                out[self.base + ft + i * 4] = '%s!%s' % (dll, fn)
                i += 1
            o += 20
        return out

    def relocs(self):
        """VAs of every HIGHLOW fixup."""
        rva, size = self.dirs[5]
        o, end, out = self.off(rva), self.off(rva) + size, []
        while o < end:
            page, block = struct.unpack_from('<II', self.data, o)
            if not block:
                break
            for i in range((block - 8) // 2):
                e, = struct.unpack_from('<H', self.data, o + 8 + i * 2)
                if e >> 12 == 3:
                    out.append(self.base + page + (e & 0xfff))
            o += block
        return out

    def u32(self, va):
        for s in self.sections:
            if s['start'] <= va < s['start'] + s['rsize']:
                return struct.unpack_from('<I', self.data, s['raw'] + va - s['start'])[0]
        return None


