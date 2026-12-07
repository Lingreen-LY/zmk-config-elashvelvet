#!/usr/bin/env python3
"""把崩溃地址（PC/LR）反查成函数名 + 源码行号。

用法: python symbolize.py <zmk.elf> 0x5573e 0x5572f
"""

import sys

from elftools.elf.elffile import ELFFile


def find_symbol(elffile, addr):
    symtab = elffile.get_section_by_name(".symtab")
    best = None
    if symtab:
        for sym in symtab.iter_symbols():
            if sym["st_info"]["type"] != "STT_FUNC":
                continue
            start = sym["st_value"]
            size = sym["st_size"] or 0
            if start <= addr < start + max(size, 1):
                best = (sym.name, start, size)
                break
    return best


def find_line(elffile, addr):
    if not elffile.has_dwarf_info():
        return None
    dwarf = elffile.get_dwarf_info()
    for cu in dwarf.iter_CUs():
        lineprog = dwarf.line_program_for_CU(cu)
        if not lineprog:
            continue
        best = None
        for entry in lineprog.get_entries():
            state = entry.state
            if state is None or state.end_sequence:
                continue
            if state.address <= addr:
                if best is None or state.address >= best[0]:
                    best = (state.address, state)
            else:
                break
        if best:
            state = best[1]
            files = lineprog["file_entry"][state.file - 1]
            return f"{files.name.decode('utf-8', 'replace')}:{state.line}"
    return None


def main():
    path = sys.argv[1]
    addrs = [int(x, 16) for x in sys.argv[2:]]
    with open(path, "rb") as f:
        elf = ELFFile(f)
        for addr in addrs:
            sym = find_symbol(elf, addr)
            if sym:
                print(f"0x{addr:06X}: {sym[0]}  (函数起始 0x{sym[1]:x}, +0x{addr - sym[1]:x})")
            else:
                print(f"0x{addr:06X}: <未找到函数>")
            line = find_line(elf, addr)
            if line:
                print(f"    源码: {line}")


if __name__ == "__main__":
    main()
