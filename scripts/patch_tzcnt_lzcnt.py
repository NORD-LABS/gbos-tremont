#!/usr/bin/env python3
"""Disassembler-verified in-place ELF binary patcher for non-BMI1 / non-ABM CPUs
(Intel Jasper Lake / Tremont).

On CPUs lacking BMI1 and ABM/LZCNT, hardware does NOT raise #UD on:
  - tzcnt (F3 [66] [REX] 0F BC ...) -> silently executes as BSF (corrupts dst on 0!)
  - lzcnt (F3 [66] [REX] 0F BD ...) -> silently executes as BSR (returns 63-lzcnt!)

This tool uses objdump + ELF section offsets to locate EVERY true tzcnt/lzcnt
instruction in executable sections and replaces ONLY the leading 0xF3 byte with:
  - 0x06 (invalid in 64-bit mode -> traps #UD -> kernel emulates exact TZCNT)
  - 0x07 (invalid in 64-bit mode -> traps #UD -> kernel emulates exact LZCNT)

Byte length is unchanged, zero relocations/branches/CFI targets move.
"""
import os
import re
import subprocess
import sys

SEC_RE = re.compile(r"^\s*\d+\s+(\S+)\s+([0-9a-f]+)\s+([0-9a-f]+)\s+[0-9a-f]+\s+([0-9a-f]+)\s+")
INSN_RE = re.compile(r"^\s*([0-9a-f]+):\s+((?:[0-9a-f]{2}\s+)+)\s*(tzcnt|lzcnt)[bwlq]?\b")

def get_exec_sections(path):
    out = subprocess.check_output(["objdump", "-h", path], text=True)
    lines = out.splitlines()
    secs = []
    for i, ln in enumerate(lines):
        m = SEC_RE.match(ln)
        if m and i + 1 < len(lines) and "CODE" in lines[i + 1]:
            name, sz, vma, foff = m.group(1), int(m.group(2), 16), int(m.group(3), 16), int(m.group(4), 16)
            secs.append((vma, vma + sz, foff, name))
    return secs

def vma_to_foff(secs, vma):
    for s, e, foff, _ in secs:
        if s <= vma < e:
            return foff + (vma - s)
    return None

def patch_elf(src_path, dst_path):
    secs = get_exec_sections(src_path)
    out = subprocess.check_output(["objdump", "-d", src_path], text=True)
    data = bytearray(open(src_path, "rb").read())
    n_tz = 0
    n_lz = 0
    for ln in out.splitlines():
        m = INSN_RE.match(ln)
        if not m:
            continue
        vma = int(m.group(1), 16)
        raw = bytes.fromhex(m.group(2))
        mnem = m.group(3)
        foff = vma_to_foff(secs, vma)
        if foff is None:
            continue
        if data[foff:foff + len(raw)] != raw:
            raise RuntimeError(f"{src_path}: byte mismatch at vma={vma:#x} foff={foff:#x}")
        # Find the 0xF3 prefix byte (normally raw[0], or after 0x66 for 16-bit operand)
        if raw[0] == 0xf3:
            idx = 0
        elif len(raw) > 1 and raw[0] == 0x66 and raw[1] == 0xf3:
            idx = 1
        else:
            raise RuntimeError(f"{src_path}: unexpected {mnem} bytes {raw.hex()} at {vma:#x}")
        data[foff + idx] = 0x06 if mnem == "tzcnt" else 0x07
        if mnem == "tzcnt":
            n_tz += 1
        else:
            n_lz += 1
    os.makedirs(os.path.dirname(dst_path), exist_ok=True)
    with open(dst_path, "wb") as f:
        f.write(data)
    os.chmod(dst_path, os.stat(src_path).st_mode)
    return n_tz, n_lz

if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(f"Usage: {sys.argv[0]} <src_elf> <dst_elf>")
    tz, lz = patch_elf(sys.argv[1], sys.argv[2])
    print(f"Patched {sys.argv[1]} -> {sys.argv[2]}: tzcnt={tz} (0x06), lzcnt={lz} (0x07)")
