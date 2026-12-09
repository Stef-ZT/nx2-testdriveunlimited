#!/usr/bin/env python3
"""Function discovery for mbwr_pc.exe (no decompilation, no relocations): out/mwr/entries.json.

1. Recursive descent from the PE entry point: calls, jumps, conditional jumps, `jmp [reg*4 + table]` tables.
2. Code addresses in the data sections (vtables, callback tables): every aligned dword that points into .text at a
   plausible function start (after padding/ret, or a known start, or a common prologue), whose first instructions
   decode cleanly. Their targets are walked like (1).
3. Code addresses used as immediates (push/mov imm32) inside walked code, same test.
usage: python3 tools/mwr/discover.py <mbwr_pc.exe>
"""
import json, struct, sys
from pathlib import Path
import capstone as cs

exe = sys.argv[1]
d = open(exe, 'rb').read()
pe = struct.unpack_from('<I', d, 0x3c)[0]
nsec = struct.unpack_from('<H', d, pe + 6)[0]
osz = struct.unpack_from('<H', d, pe + 20)[0]
op = pe + 24
base = struct.unpack_from('<I', d, op + 28)[0]
entry = base + struct.unpack_from('<I', d, op + 16)[0]
secs = []
for i in range(nsec):
    n, vs, va, rs, ra = struct.unpack_from('<8sIIII', d, op + osz + 40 * i)
    secs.append((n.rstrip(b'\0').decode(), base + va, vs, ra, rs))
text = next(s for s in secs if s[0] == '.text')
TLO, THI = text[1], text[1] + text[2]


def u32(va):
    for n, v, vs, ra, rs in secs:
        if v <= va < v + rs - 3:
            return struct.unpack_from('<I', d, ra + va - v)[0]
    return None


def byte(va):
    return d[text[3] + va - TLO] if TLO <= va < THI else None


md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_32)
md.detail = True
code = d[text[3]:text[3] + text[2]]


def decode(a):
    try:
        return next(md.disasm(code[a - TLO:a - TLO + 16], a, 1))
    except StopIteration:
        return None


insn_at = {}        # address -> (size, mnemonic)
after_end = set()   # addresses right after a walked ret/jmp (where the next function may start)
funcs = set()
reason = {}


def walk(start, why):
    if start in funcs or not (TLO <= start < THI):
        return
    funcs.add(start)
    reason[start] = why
    stack = [start]
    while stack:
        a = stack.pop()
        while TLO <= a < THI and a not in insn_at:
            i = decode(a)
            if i is None:
                break
            insn_at[a] = (i.size, i.mnemonic)
            m = i.mnemonic
            imm = [o.imm & 0xffffffff for o in i.operands if o.type == cs.x86.X86_OP_IMM]
            if m == 'call':
                if imm:
                    pending.append((imm[0], 'call %#x' % a))
                a += i.size
                continue
            if m in ('ret', 'retf', 'hlt', 'int3', 'ud2'):
                after_end.add(a + i.size)
                break
            if m == 'jmp':
                after_end.add(a + i.size)
                if imm:
                    stack.append(imm[0])
                else:
                    o = i.operands[0]
                    if o.type == cs.x86.X86_OP_MEM and o.mem.base == 0 and o.mem.index != 0 and o.mem.scale == 4:
                        t = o.mem.disp & 0xffffffff        # jump table: entries until one is not code
                        for k in range(1024):
                            v = u32(t + 4 * k)
                            if v is None or not (TLO <= v < THI) or (k and t + 4 * k in insn_at):
                                break
                            stack.append(v)
                break
            if m.startswith('j') or m.startswith('loop'):
                if imm:
                    stack.append(imm[0])
                a += i.size
                continue
            if m in ('push', 'mov') and imm and TLO <= imm[0] < THI:
                pending.append((imm[0], 'imm %#x' % a))
            a += i.size


PROLOGUES = [b'\x55\x8b\xec', b'\x83\xec', b'\x81\xec', b'\x56', b'\x53', b'\x57', b'\x55', b'\x51', b'\x6a', b'\x68',
             b'\x8b\x44\x24', b'\x8b\x4c\x24', b'\x8b\x54\x24', b'\x8b\x81', b'\x8b\x41', b'\x8b\x01', b'\xa1',
             b'\x33\xc0', b'\xb8', b'\xc3', b'\xc2', b'\x8b\x0d', b'\xd9', b'\xdd', b'\x64\xa1', b'\x8b\x46', b'\x8a',
             b'\x0f\xb6', b'\x8d', b'\xe9', b'\xff\x25', b'\x83\x3d', b'\xc7', b'\x89', b'\x8b\xc1', b'\x8b\x15']


def plausible(v):
    if not (TLO <= v < THI):
        return False
    if v in funcs:
        return True
    if v in insn_at:
        return False                      # inside walked code: an address-taken label is rare (handled by dispatch)
    p = byte(v - 1)
    boundary = p in (0xcc, 0x90, 0xc3) or (byte(v - 3) == 0xc2) or v in after_end
    pro = any(code[v - TLO:v - TLO + len(x)] == x for x in PROLOGUES)
    if not (boundary or (pro and v % 16 == 0)):
        return False
    a = v
    for _ in range(6):                     # decodes cleanly for a few instructions
        i = decode(a)
        if i is None or i.mnemonic in ('int3',) and a == v:
            return False
        if i.mnemonic in ('ret', 'jmp'):
            break
        a += i.size
    return True


def decodes(v):
    a = v
    for _ in range(8):
        i = decode(a)
        if i is None or i.mnemonic in ('int3', 'hlt') or (i.mnemonic == 'add' and code[a - TLO:a - TLO + 2] == b'\0\0'):
            return False
        if i.mnemonic in ('ret', 'jmp'):
            return True
        a += i.size
    return True


pending = [(entry, 'entry point')]
while pending:
    a, why = pending.pop()
    walk(a, why)

data_ptrs = 0
for n, v, vs, ra, rs in secs:
    if n == '.text' or n == '.rsrc':
        continue
    words = [struct.unpack_from('<I', d, ra + off)[0] for off in range(0, min(vs, rs) - 3, 4)]
    for k, t in enumerate(words):
        off = 4 * k
        run = sum(1 for j in (k - 1, k + 1) if 0 <= j < len(words) and TLO <= words[j] < THI)
        if (plausible(t) or (run and TLO <= t < THI and t not in insn_at and decodes(t))) and t not in funcs:
            pending.append((t, 'data %#x' % (v + off)))
            data_ptrs += 1
    while pending:
        a, why = pending.pop()
        if why.startswith('imm') and not plausible(a):
            continue
        walk(a, why)

def gap_list():
    out, cur = [], TLO
    for w in sorted(insn_at):
        if w > cur:
            out.append((cur, w))
        cur = max(cur, w + insn_at[w][0])
    if cur < THI:
        out.append((cur, THI))
    return out


# D3DX CPU-dispatch thunks (push n; call select; jmp [slot]): reached only through function pointer tables
import re as _re
thunks = 0
for m in _re.finditer(rb'\x6a[\x00-\x7f]\xe8[\s\S]{4}\xff\x25', code, _re.S):
    a = TLO + m.start()
    if a not in funcs:
        walk(a, 'thunk')
        thunks += 1
while pending:
    b, why = pending.pop()
    if why.startswith('imm') and not plausible(b):
        continue
    walk(b, why)
print('dispatch thunks %d' % thunks)

gap_funcs = 0
for _ in range(8):                         # code after padding in the gaps, if it starts like a function
    new = 0
    for lo, hi in gap_list():
        a = lo
        while a < hi and byte(a) in (0xcc, 0x90):
            a += 1
        # a switch's jump table after its function is a list of .text addresses; its first byte can look like a
        # prologue (0x68 push imm32: TDU 0x9c2968 hid the real method 0x9c2980 behind it, crash on buying a house)
        if a + 8 <= hi and all(TLO <= (u32(a + k) or 0) < THI for k in (0, 4)):
            continue
        if a < hi and a not in funcs and plausible(a) and any(code[a - TLO:a - TLO + len(x)] == x for x in PROLOGUES[:12]):
            walk(a, 'gap')
            while pending:
                b, why = pending.pop()
                if why.startswith('imm') and not plausible(b):
                    continue
                walk(b, why)
            new += 1
    gap_funcs += new
    if not new:
        break

# a dword in the data that only looks like a code address can point into the middle of a real instruction (1.1.7: the
# data word 0x50004e inside `mov eax, [0x621470]` at 0x50004b cut the function 0x4ffaa0 in two). Starts found through
# data or immediates that lie inside an instruction decoded from another start are dropped.
starts_of = sorted(insn_at)
inside = 0
for f in sorted(funcs):
    if not (reason[f].startswith('data') or reason[f].startswith('imm')):
        continue
    for w in range(f - 1, max(f - 15, TLO) - 1, -1):
        if w in insn_at and w + insn_at[w][0] > f:
            funcs.discard(f)
            inside += 1
            break
print('dropped %d data/immediate starts inside other instructions' % inside)

covered = sum(s for s, _ in insn_at.values())
out = Path(__file__).resolve().parents[2] / 'out/mwr'
out.mkdir(parents=True, exist_ok=True)
(out / 'entries.json').write_text(json.dumps({'entry': '%#x' % entry, 'text': ['%#x' % TLO, '%#x' % THI],
                                              'functions': {'%#x' % f: reason[f] for f in sorted(funcs)}}, indent=0))
print('gap functions %d' % gap_funcs)
print('functions %d (data pointers %d), code bytes walked %d of %d (%.1f%%)' %
      (len(funcs), data_ptrs, covered, THI - TLO, 100.0 * covered / (THI - TLO)))

# gaps: unwalked ranges of .text that are not padding
gaps = gap_list()
real = []
for lo, hi in gaps:
    blob = code[lo - TLO:hi - TLO]
    s = blob.strip(b'\xcc\x90')
    if len(s) >= 8:
        real.append((lo, hi, len(s)))
real.sort(key=lambda g: -g[2])
print('non-padding gaps: %d, bytes %d' % (len(real), sum(g[2] for g in real)))
for lo, hi, n in real[:12]:
    print('  %#x-%#x %d bytes: %s' % (lo, hi, n, code[lo - TLO:lo - TLO + 12].hex()))
