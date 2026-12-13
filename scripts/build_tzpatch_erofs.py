#!/usr/bin/env python3
"""Scan ALL x86-64 ELF binaries & shared libraries in lapis system_a and vendor_a
for tzcnt (F3 0F BC) and lzcnt (F3 0F BD) instructions (which silently execute as
BSF/BSR without trapping on Intel Jasper Lake / Tremont!), patch them in-place to
0x06 / 0x07 #UD traps using objdump-verified offsets, and pack them into an
SELinux-labeled EROFS image (tzpatch.erofs) using lapis's exact plat_file_contexts
+ vendor_file_contexts so every bind-mounted executable keeps its native *_exec
SELinux domain transition label!
"""
import concurrent.futures
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import patch_tzcnt_lzcnt as P

LAPIS_SYS = "/work/out/donors/_lapis_sys"
LAPIS_VND = "/work/out/donors/_lapis_vnd"
STAGE_MANIFEST = "/dist_stage/gbos/gbos/patched/MANIFEST"
OUT_IMG = "/out/tzpatch.erofs"
OUT_LIST = "/out/tzpatch.list"
WORK_ROOT = "/tmp/tzpatch_root"

# Never touch masked firmware tools
SKIP_BASENAMES = {
    "flashrom", "futility", "fwupd-binder", "fwupd_blocking_update",
    "fwupdmgr", "vpd", "gscd", "gsctool", "gscutil",
    "com.google.android.system.desktop.gscutil-executor",
}

def is_elf64(path):
    try:
        if os.path.islink(path) or not os.path.isfile(path):
            return False
        with open(path, "rb") as f:
            hdr = f.read(5)
        return len(hdr) == 5 and hdr[:4] == b"\x7fELF" and hdr[4] == 2
    except OSError:
        return False

def quick_has_f3_0f_bc_bd(path):
    """Fast raw-byte prefilter: tzcnt/lzcnt MUST contain 0x0f 0xbc or 0x0f 0xbd."""
    try:
        data = open(path, "rb").read()
        return (b"\x0f\xbc" in data) or (b"\x0f\xbd" in data)
    except OSError:
        return False

def process_one(item):
    src, rel = item
    if not quick_has_f3_0f_bc_bd(src):
        return None
    dst = os.path.join(WORK_ROOT, rel)
    try:
        tz, lz = P.patch_elf(src, dst)
    except Exception as e:
        return ("ERR", rel, str(e))
    if tz + lz == 0:
        try:
            os.unlink(dst)
        except OSError:
            pass
        return None
    return ("OK", rel, tz, lz)

def main():
    # Collect targets already replaced by non-AVX donors (exclude tzpatch/ itself)
    already_donor = set()
    if os.path.isfile(STAGE_MANIFEST):
        with open(STAGE_MANIFEST) as f:
            for raw in f:
                s = raw.strip()
                if not s or s.startswith("#"):
                    continue
                parts = s.split()
                if parts[0] in ("early", "bind") and "tzpatch/" not in parts[3]:
                    already_donor.add(parts[1].removeprefix("/new/"))

    shutil.rmtree(WORK_ROOT, ignore_errors=True)
    os.makedirs(WORK_ROOT, exist_ok=True)

    candidates = []
    scan_dirs = [
        (LAPIS_SYS, "system/bin", "system/bin"),
        (LAPIS_SYS, "system/lib64", "system/lib64"),
        (LAPIS_VND, "bin", "vendor/bin"),
        (LAPIS_VND, "bin/hw", "vendor/bin/hw"),
        (LAPIS_VND, "lib64", "vendor/lib64"),
        (LAPIS_VND, "lib64/hw", "vendor/lib64/hw"),
    ]
    for base, sub, rel_prefix in scan_dirs:
        d = os.path.join(base, sub)
        if not os.path.isdir(d):
            continue
        for fn in sorted(os.listdir(d)):
            if fn in SKIP_BASENAMES:
                continue
            full = os.path.join(d, fn)
            rel = f"{rel_prefix}/{fn}"
            if rel in already_donor:
                continue
            if is_elf64(full):
                candidates.append((full, rel))

    print(f"Scanning {len(candidates)} x86-64 ELFs in lapis system_a + vendor_a (16 workers)...", flush=True)
    patched = []
    errs = 0
    tot_tz = tot_lz = 0
    with concurrent.futures.ProcessPoolExecutor(max_workers=16) as ex:
        for res in ex.map(process_one, candidates):
            if res is None:
                continue
            if res[0] == "ERR":
                errs += 1
                print(f"  WARN {res[1]}: {res[2]}", flush=True)
            else:
                _, rel, tz, lz = res
                patched.append(rel)
                tot_tz += tz
                tot_lz += lz

    patched.sort()
    print(f"Patched {len(patched)} ELFs (tzcnt={tot_tz}, lzcnt={tot_lz}, warnings={errs})", flush=True)

    # Combine lapis plat_file_contexts + vendor_file_contexts
    fc_path = "/tmp/combined_file_contexts"
    with open(fc_path, "wb") as out_fc:
        for p in [
            os.path.join(LAPIS_SYS, "system/etc/selinux/plat_file_contexts"),
            os.path.join(LAPIS_VND, "etc/selinux/vendor_file_contexts"),
        ]:
            if os.path.isfile(p):
                out_fc.write(open(p, "rb").read() + b"\n")

    os.makedirs(os.path.dirname(OUT_IMG), exist_ok=True)
    if os.path.exists(OUT_IMG):
        os.unlink(OUT_IMG)
    cmd = [
        "mkfs.erofs", "-zlz4hc",
        f"--file-contexts={fc_path}",
        "--mount-point=/",
        OUT_IMG, WORK_ROOT,
    ]
    print("Running:", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True)

    with open(OUT_LIST, "w") as f:
        for rel in patched:
            f.write(f"/{rel}\n")

    sz = os.path.getsize(OUT_IMG)
    print(f"Built {OUT_IMG}: {sz / (1024*1024):.1f} MiB ({len(patched)} SELinux-labeled patched ELFs)", flush=True)

    # Verify SELinux labels on key executables inside tzpatch.erofs!
    for check_p in ["/system/bin/init", "/system/bin/vold", "/system/bin/apexd", "/vendor/bin/desktop_init_dev_config"]:
        if check_p.lstrip("/") in patched:
            r = subprocess.run(["dump.erofs", f"--path={check_p}", "-x", OUT_IMG], capture_output=True, text=True)
            sel = [l.strip() for l in r.stdout.splitlines() if "selinux" in l or "xattr" in l]
            print(f"  VERIFY {check_p}: {sel}", flush=True)
    print("DONE_TZPATCH_EROFS", flush=True)

if __name__ == "__main__":
    main()
