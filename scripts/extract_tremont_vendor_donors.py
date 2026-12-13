#!/usr/bin/env python3
"""Scan vendor/lib64 libraries from Android 17 emulator vendor.img against lapis vendor_a
for ABI-compatible non-AVX donors (excluding hardware-specific HALs/gralloc/crypto)."""
import hashlib
import os
import re
import shutil
import subprocess
import tempfile

LAPIS_VND = "/work/out/donors/_lapis_vnd"
EMU_VND_IMG = "/work/emu-parts/lp/vendor.img"
EMU_VND = "/work/out/donors/_emu_vnd_full"
OUT_DIR = "/work/out/donors"

# Never replace hardware-specific or crypto libs from emulator vendor
EXCLUDE_PREFIXES = (
    "libcrypto", "libssl", "libminigbm", "libgbm", "libdrm",
    "libgralloc", "libhwc", "libvulkan", "libGLES", "libEGL",
    "libcamera", "libaudio", "libbluetooth", "libwifi", "libnfc",
    "libkeymint", "libkeymaster", "libgatekeeper", "libkm_",
)

BAD_ISA_RE = re.compile(
    r"^\s*[0-9a-f]+:\s+(?:\{vex\}\s+)?("
    r"v[a-z0-9]+|shrx|shlx|sarx|rorx|bzhi|mulx|pdep|pext|andn|bextr|blsi|blsr|blsmsk|adcx|adox"
    r")\b"
)

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()

def get_exports(path):
    r = subprocess.run(["nm", "-D", "--defined-only", "--with-symbol-versions", path],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None
    return {line.split()[-1] for line in r.stdout.splitlines() if line.split()}

def count_bad_isa(path):
    r = subprocess.run(["objdump", "-d", "--no-show-raw-insn", path],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return -1
    return sum(1 for line in r.stdout.splitlines() if BAD_ISA_RE.match(line))

def debugfs_list_files(img, dir_path):
    r = subprocess.run(["debugfs", "-R", f"ls -p {dir_path}", img],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return []
    files = []
    for line in r.stdout.splitlines():
        parts = line.split("/")
        if len(parts) >= 6 and parts[2].startswith("100") and parts[5] not in ("", ".", ".."):
            files.append(parts[5])
    return files

def main():
    os.makedirs(os.path.join(EMU_VND, "lib64"), exist_ok=True)
    l_lib64 = set(os.listdir(os.path.join(LAPIS_VND, "lib64")))
    e_files = debugfs_list_files(EMU_VND_IMG, "/lib64")
    pairs = []
    for fn in sorted(e_files):
        if not fn.endswith(".so") or fn not in l_lib64:
            continue
        if any(fn.startswith(p) for p in EXCLUDE_PREFIXES):
            continue
        pairs.append((f"/lib64/{fn}", os.path.join(EMU_VND, "lib64", fn)))
    with tempfile.NamedTemporaryFile("w", suffix=".dfs", delete=False) as tf:
        for ip, hp in pairs:
            tf.write(f"dump {ip} {hp}\n")
        cf = tf.name
    try:
        subprocess.run(["debugfs", "-f", cf, EMU_VND_IMG],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    finally:
        os.unlink(cf)

    patched_dir = os.path.join(OUT_DIR, "files/tremont_vnd")
    os.makedirs(patched_dir, exist_ok=True)
    manifest = []
    saved = 0
    for _, ep in pairs:
        fn = os.path.basename(ep)
        lp = os.path.join(LAPIS_VND, "lib64", fn)
        if not (os.path.isfile(lp) and os.path.isfile(ep)) or os.path.islink(lp):
            continue
        lb = count_bad_isa(lp)
        if lb <= 0:
            continue
        eb = count_bad_isa(ep)
        if eb != 0:
            continue
        ls, es = get_exports(lp), get_exports(ep)
        if not ls or not es or (ls - es):
            continue
        kind = "early" if fn == "libz.so" else "bind"
        dst = os.path.join(patched_dir, fn)
        shutil.copy2(ep, dst)
        manifest.append((kind, f"/new/vendor/lib64/{fn}", sha256_file(lp), f"patched/tremont_vnd/{fn}"))
        saved += lb
        if lb >= 300 or fn in ("libz.so", "libbase.so", "libcutils.so", "libutils.so"):
            print(f"  ACCEPT /vendor/lib64/{fn:40s} eliminated {lb:6d} VEX/AVX/BMI insns (emu=0)")

    with open(os.path.join(OUT_DIR, "MANIFEST.tremont_vnd"), "w") as f:
        for k, t, w, p in manifest:
            f.write(f"{k} {t} {w} {p}\n")
    print(f"=== VENDOR SUMMARY: {len(manifest)} donors accepted, {saved} VEX/AVX/BMI sites eliminated ===")

if __name__ == "__main__":
    main()
