"""Disassemble SmallSoldiers.exe at a virtual address.

Usage: python tools/disasm.py <hex address> [count]          instructions
       python tools/disasm.py --dump <hex address> <length>   raw bytes / dwords
"""
import struct
import sys
from pathlib import Path

import capstone

EXE = Path(__file__).resolve().parent.parent / 'game' / 'SmallSoldiers.exe'


def load():
    d = EXE.read_bytes()
    pe = struct.unpack_from('<I', d, 0x3C)[0]
    n = struct.unpack_from('<H', d, pe + 6)[0]
    opt = struct.unpack_from('<H', d, pe + 20)[0]
    base = struct.unpack_from('<I', d, pe + 24 + 28)[0]
    secs = [struct.unpack_from('<8sIIII', d, pe + 24 + opt + 40 * i) for i in range(n)]
    return d, base, secs


def read(va, length):
    d, base, secs = load()
    rva = va - base
    for _, vsize, vaddr, rsize, raw in secs:
        if vaddr <= rva < vaddr + max(vsize, rsize):
            off = rva - vaddr
            chunk = d[raw + off: raw + min(rsize, off + length)]
            return chunk + b'\0' * (length - len(chunk))  # .bss part
    raise ValueError(f'address {va:#x} not mapped')


def main():
    if sys.argv[1] == '--dump':
        va, length = int(sys.argv[2], 16), int(sys.argv[3], 0)
        data = read(va, length)
        for i in range(0, length, 16):
            row = data[i:i + 16]
            dw = ' '.join(f'{x:08x}' for x in struct.unpack_from(f'<{len(row) // 4}I', row))
            print(f'{va + i:08x}: {row.hex(" ")}   {dw}')
        return
    va = int(sys.argv[1], 16)
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 40
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    for i, ins in enumerate(md.disasm(read(va, count * 16), va)):
        if i >= count:
            break
        print(f'{ins.address:08x}  {ins.bytes.hex():<20} {ins.mnemonic} {ins.op_str}')


if __name__ == '__main__':
    main()
