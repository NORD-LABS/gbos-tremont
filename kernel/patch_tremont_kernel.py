#!/usr/bin/env python3
"""Idempotently patch AOSP Linux 6.18 kernel (/build/src) with:
  1. Per-task software YMMH state (thread_struct.gbos_ymm_hi[16][16])
  2. Non-AVX Tremont #UD emulator + basic-block run-ahead (isa_emu.c + isa_emu_core.c)
  3. Zeroing gbos_ymm_hi in fpu_flush_thread()
"""
import os
import shutil
import sys

SRC = "/build/src"
TREMONT_K = "/tremont_k"
GBOS_PATCH = "/gbos_host/kernel/isa_emu_patch"

def read(p):
    with open(p, "r", encoding="utf-8") as f:
        return f.read()

def write(p, s):
    with open(p, "w", encoding="utf-8") as f:
        f.write(s)

# 1. Add gbos_ymm_hi[16][16] to struct thread_struct in arch/x86/include/asm/processor.h
proc_h = os.path.join(SRC, "arch/x86/include/asm/processor.h")
s = read(proc_h)
if "gbos_ymm_hi" not in s:
    anchor = "\tstruct thread_shstk\tshstk;\n#endif\n};"
    assert anchor in s, "Could not find thread_struct end anchor in processor.h"
    repl = "\tstruct thread_shstk\tshstk;\n#endif\n\tu8\t\t\tgbos_ymm_hi[16][16] __aligned(16);\n};"
    write(proc_h, s.replace(anchor, repl, 1))
    print("PATCHED processor.h: added thread_struct.gbos_ymm_hi[16][16]")
else:
    print("processor.h already patched")

# 2. Zero gbos_ymm_hi in fpu_flush_thread() in arch/x86/kernel/fpu/core.c + append core_tail.c
core_c = os.path.join(SRC, "arch/x86/kernel/fpu/core.c")
s = read(core_c)
if "gbos_ymm_hi" not in s:
    anchor = "void fpu_flush_thread(void)\n{\n\tfpstate_reset(x86_task_fpu(current));"
    assert anchor in s, "Could not find fpu_flush_thread anchor in core.c"
    repl = anchor + "\n\tmemset(current->thread.gbos_ymm_hi, 0, sizeof(current->thread.gbos_ymm_hi));"
    s = s.replace(anchor, repl, 1)
if "fpu_emu_begin" not in s:
    s += "\n" + read(os.path.join(GBOS_PATCH, "core_tail.c"))
write(core_c, s)
print("PATCHED fpu/core.c")

# 3. Append xstate_tail.c to arch/x86/kernel/fpu/xstate.c
xstate_c = os.path.join(SRC, "arch/x86/kernel/fpu/xstate.c")
s = read(xstate_c)
if "xstate_addr_for_write" not in s:
    s += "\n" + read(os.path.join(GBOS_PATCH, "xstate_tail.c"))
    write(xstate_c, s)
print("PATCHED fpu/xstate.c")

# 4. Install isa_emu.c (Tremont), isa_emu.h (Tremont), isa_emu_core.c/h (gbos-x86)
fpu_dir = os.path.join(SRC, "arch/x86/kernel/fpu")
shutil.copy2(os.path.join(TREMONT_K, "isa_emu_tremont.c"), os.path.join(fpu_dir, "isa_emu.c"))
shutil.copy2(os.path.join(TREMONT_K, "isa_emu_tremont.h"), os.path.join(fpu_dir, "isa_emu.h"))
shutil.copy2(os.path.join(GBOS_PATCH, "isa_emu_core.c"), os.path.join(fpu_dir, "isa_emu_core.c"))
shutil.copy2(os.path.join(GBOS_PATCH, "isa_emu_core.h"), os.path.join(fpu_dir, "isa_emu_core.h"))

# 5. Wire into arch/x86/kernel/fpu/Makefile
mk = os.path.join(fpu_dir, "Makefile")
s = read(mk)
if "isa_emu.o" not in s:
    assert " xstate.o\n" in s or s.endswith(" xstate.o"), "xstate.o anchor not found in fpu/Makefile"
    s = s.replace(" xstate.o", " xstate.o isa_emu.o isa_emu_core.o", 1)
    write(mk, s)
print("PATCHED fpu/Makefile")

# 6. Hook into arch/x86/kernel/traps.c
traps_c = os.path.join(SRC, "arch/x86/kernel/traps.c")
s = read(traps_c)
if "bool isa_emu_handle_ud(struct pt_regs *regs);" not in s:
    anchor = "DEFINE_IDTENTRY(exc_overflow)"
    assert anchor in s, "exc_overflow anchor not found"
    s = s.replace(anchor, "bool isa_emu_handle_ud(struct pt_regs *regs);\n\n" + anchor, 1)
if "handled = isa_emu_handle_ud(regs);" not in s:
    anchor = '\tdo_error_trap(regs, 0, "invalid opcode", X86_TRAP_UD, SIGILL,'
    assert anchor in s, "do_error_trap invalid opcode anchor not found"
    hook = (
        "\tif (user_mode(regs)) {\n"
        "\t\tbool handled;\n"
        "\t\tlocal_irq_enable();\n"
        "\t\thandled = isa_emu_handle_ud(regs);\n"
        "\t\tlocal_irq_disable();\n"
        "\t\tif (handled)\n"
        "\t\t\treturn;\n"
        "\t}\n"
    )
    s = s.replace(anchor, hook + anchor, 1)
write(traps_c, s)
print("PATCHED traps.c")
