#!/usr/bin/env python3
"""Scan ALL shared libraries in lapis system_a and vendor_a against Android 17
generic emulator system.img & vendor.img, and extract EVERY ABI-compatible
non-AVX donor library (0 missing dynamic symbols, 0 VEX/AVX/AVX2/BMI/ADX insns).
Also checks com.android.runtime.apex (bionic + linker64).
"""
import hashlib
import os
import re
import shutil
import subprocess
import tempfile

LAPIS_SYS = "/work/out/donors/_lapis_sys"
LAPIS_VND = "/work/out/donors/_lapis_vnd"
EMU_SYS_IMG = "/work/emu-parts/lp/system.img"
EMU_VND = "/work/out/donors/_emu_vnd"
EMU_SYS = "/work/out/donors/_emu_sys_full"
OUT_DIR = "/work/out/donors"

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
        # Format: /ino/mode/uid/gid/name/size/
        if len(parts) >= 6:
            mode_oct = parts[2]
            name = parts[5]
            if not name or name in (".", ".."):
                continue
            # Regular file mode starts with 100 (e.g. 100644, 100755)
            if mode_oct.startswith("100"):
                files.append(name)
    return files

def debugfs_dump_batch(img, pairs):
    """Dump a list of (img_path, host_path) pairs in a single debugfs invocation."""
    if not pairs:
        return
    cmds = []
    for ip, hp in pairs:
        os.makedirs(os.path.dirname(hp), exist_ok=True)
        cmds.append(f"dump {ip} {hp}")
    with tempfile.NamedTemporaryFile("w", suffix=".dfs", delete=False) as tf:
        tf.write("\n".join(cmds) + "\n")
        cmd_file = tf.name
    try:
        subprocess.run(["debugfs", "-f", cmd_file, img],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    finally:
        os.unlink(cmd_file)

def extract_emu_system():
    if os.path.exists(os.path.join(EMU_SYS, "system/lib64/libz.so")) and \
       os.path.getsize(os.path.join(EMU_SYS, "system/lib64/libz.so")) > 0:
        return
    shutil.rmtree(EMU_SYS, ignore_errors=True)
    os.makedirs(EMU_SYS, exist_ok=True)
    with open(EMU_SYS_IMG, "rb") as f:
        f.seek(1024); erofs_m = f.read(4)
        f.seek(1080); ext4_m = f.read(2)
    if erofs_m == b"\xe2\xe1\xf5\xe0":
        subprocess.run(["fsck.erofs", f"--extract={EMU_SYS}", "--overwrite", EMU_SYS_IMG],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    elif ext4_m == b"\x53\xef":
        pairs = []
        # Dump matching system/lib64 files (intersection with lapis), bootstrap, apex, init
        l_lib64 = set(os.listdir(os.path.join(LAPIS_SYS, "system/lib64"))) if os.path.isdir(os.path.join(LAPIS_SYS, "system/lib64")) else set()
        for fn in debugfs_list_files(EMU_SYS_IMG, "/system/lib64"):
            if fn in l_lib64:
                pairs.append((f"/system/lib64/{fn}", os.path.join(EMU_SYS, "system/lib64", fn)))
        for sub in ["/system/lib64/bootstrap", "/system/bin/bootstrap"]:
            for fn in debugfs_list_files(EMU_SYS_IMG, sub):
                pairs.append((f"{sub}/{fn}", os.path.join(EMU_SYS, sub.lstrip("/"), fn)))
        for apx in ["com.android.runtime.apex"]:
            pairs.append((f"/system/apex/{apx}", os.path.join(EMU_SYS, "system/apex", apx)))
        pairs.append(("/system/bin/init", os.path.join(EMU_SYS, "system/bin/init")))
        print(f"Dumping {len(pairs)} files from Android 17 emulator system.img via debugfs...")
        debugfs_dump_batch(EMU_SYS_IMG, pairs)
    else:
        raise RuntimeError(f"Unknown filesystem in {EMU_SYS_IMG}")

def main():
    extract_emu_system()
    patched_dir = os.path.join(OUT_DIR, "files")
    os.makedirs(patched_dir, exist_ok=True)
    manifest = []
    skipped = []

    # 1. Always prioritize core bootstrap + runtime APEX + libz + hot system libs
    priority = [
        "system/bin/bootstrap/linker64",
        "system/lib64/bootstrap/libc.so",
        "system/lib64/bootstrap/libm.so",
        "system/lib64/bootstrap/libdl.so",
        "system/lib64/bootstrap/libdl_android.so",
        "system/lib64/libz.so",
        "system/lib64/libbase.so",
        "system/lib64/libcutils.so",
        "system/lib64/libutils.so",
        "system/lib64/libbinder.so",
        "system/lib64/libsqlite.so",
        "system/lib64/libpng.so",
        "system/lib64/libjpeg.so",
        "system/lib64/libexpat.so",
        "system/lib64/liblzma.so",
        "system/lib64/liblz4.so",
        "system/lib64/libyuv.so",
        "system/lib64/libhwui.so",
        "system/lib64/libskia.so",
        "system/lib64/libandroid_runtime.so",
        "system/lib64/libgui.so",
        "system/lib64/libui.so",
        "system/lib64/libinput.so",
        "system/lib64/libinputflinger.so",
        "system/lib64/libsurfaceflinger.so",
        "system/lib64/libaudioclient.so",
        "system/lib64/libstagefright.so",
        "system/lib64/libmedia.so",
        "system/lib64/libhidlbase.so",
        "system/lib64/libprotobuf-cpp-lite.so",
        "system/lib64/libprotobuf-cpp-full.so",
        "system/lib64/libharfbuzz_ng.so",
        "system/lib64/libminikin.so",
        "system/lib64/libft2.so",
        "system/lib64/libpcre2.so",
        "system/lib64/libselinux.so",
        "system/lib64/libzstd.so",
    ]
    # Note: NEVER swap libcrypto.so/libssl.so from emulator (we build exact Tremont FIPS BoringSSL!)
    # Also scan ALL other .so files in lapis system/lib64 that also exist in emu system/lib64
    extra = []
    l_lib64 = os.path.join(LAPIS_SYS, "system/lib64")
    e_lib64 = os.path.join(EMU_SYS, "system/lib64")
    if os.path.isdir(l_lib64) and os.path.isdir(e_lib64):
        for fn in sorted(os.listdir(l_lib64)):
            if not fn.endswith(".so"):
                continue
            if fn in ("libcrypto.so", "libssl.so", "libcrypto_httpengine.so"):
                continue
            rel = f"system/lib64/{fn}"
            if rel not in priority and os.path.isfile(os.path.join(e_lib64, fn)) and not os.path.islink(os.path.join(l_lib64, fn)):
                extra.append(rel)

    total_saved_insns = 0
    for rel in priority + extra:
        lp = os.path.join(LAPIS_SYS, rel)
        ep = os.path.join(EMU_SYS, rel)
        if not (os.path.isfile(lp) and os.path.isfile(ep)) or os.path.islink(lp) or os.path.islink(ep):
            continue
        l_bad = count_bad_isa(lp)
        if l_bad <= 0:
            continue
        e_bad = count_bad_isa(ep)
        if e_bad != 0:
            skipped.append((rel, l_bad, e_bad, "emu_has_avx"))
            continue
        ls, es = get_exports(lp), get_exports(ep)
        if ls is None or es is None:
            continue
        miss = ls - es
        if miss:
            skipped.append((rel, l_bad, e_bad, f"missing_{len(miss)}_syms"))
            continue
        # Accepted! Copy and add to manifest
        kind = "early" if ("bootstrap" in rel or rel == "system/lib64/libz.so") else "bind"
        dst_rel = "tremont/" + rel.replace("/", "_")
        dst = os.path.join(patched_dir, dst_rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(ep, dst)
        manifest.append((kind, f"/new/{rel}", sha256_file(lp), f"patched/{dst_rel}"))
        total_saved_insns += l_bad
        if rel in priority or l_bad >= 500:
            print(f"  ACCEPT /{rel:45s} eliminated {l_bad:6d} VEX/AVX/BMI insns (emu=0)")

    # 2. Check com.android.runtime.apex (bionic + linker64 inside runtime APEX!)
    lp_apex = os.path.join(LAPIS_SYS, "system/apex/com.android.runtime.apex")
    ep_apex = os.path.join(EMU_SYS, "system/apex/com.android.runtime.apex")
    if os.path.isfile(lp_apex) and os.path.isfile(ep_apex):
        with tempfile.TemporaryDirectory() as td:
            subprocess.run(["unzip", "-q", "-o", lp_apex, "apex_payload.img", "-d", f"{td}/l"], check=True)
            subprocess.run(["unzip", "-q", "-o", ep_apex, "apex_payload.img", "-d", f"{td}/e"], check=True)
            for tag in ("l", "e"):
                os.makedirs(f"{td}/{tag}x", exist_ok=True)
                r = subprocess.run(["fsck.erofs", f"--extract={td}/{tag}x", f"{td}/{tag}/apex_payload.img"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                if r.returncode != 0 or not os.path.exists(f"{td}/{tag}x/bin/linker64"):
                    subprocess.run(["debugfs", "-R", f"rdump / {td}/{tag}x", f"{td}/{tag}/apex_payload.img"],
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            ok = True
            for sub in ["bin/linker64", "lib64/bionic/libc.so", "lib64/bionic/libm.so",
                        "lib64/bionic/libdl.so", "lib64/bionic/libdl_android.so"]:
                lf, ef = f"{td}/lx/{sub}", f"{td}/ex/{sub}"
                if not (os.path.isfile(lf) and os.path.isfile(ef)):
                    ok = False; print(f"  APEX missing {sub}"); break
                ls, es = get_exports(lf), get_exports(ef)
                miss = (ls - es) if (ls and es) else {"err"}
                l_bad = count_bad_isa(lf)
                e_bad = count_bad_isa(ef)
                print(f"  APEX {sub:30s} lapis_bad={l_bad:5d} emu_bad={e_bad} miss={len(miss)}")
                if miss or e_bad != 0:
                    ok = False; break
            if ok:
                dst_rel = "tremont/com.android.runtime.apex"
                dst = os.path.join(patched_dir, dst_rel)
                shutil.copy2(ep_apex, dst)
                manifest.append(("bind", "/new/system/apex/com.android.runtime.apex",
                                 sha256_file(lp_apex), f"patched/{dst_rel}"))
                print("  ACCEPT /system/apex/com.android.runtime.apex (whole runtime APEX swap!)")

    # 3. Vendor donors
    for fn in ["libz.so", "libbase.so", "libutils.so", "libcutils.so"]:
        lp = os.path.join(LAPIS_VND, "lib64", fn)
        ep = os.path.join(EMU_VND, "lib64", fn)
        if not (os.path.isfile(lp) and os.path.isfile(ep)):
            continue
        l_bad = count_bad_isa(lp)
        e_bad = count_bad_isa(ep)
        ls, es = get_exports(lp), get_exports(ep)
        if l_bad > 0 and e_bad == 0 and ls and es and not (ls - es):
            kind = "early" if fn == "libz.so" else "bind"
            dst_rel = f"tremont/vendor_lib64_{fn}"
            shutil.copy2(ep, os.path.join(patched_dir, dst_rel))
            manifest.append((kind, f"/new/vendor/lib64/{fn}", sha256_file(lp), f"patched/{dst_rel}"))
            total_saved_insns += l_bad
            print(f"  ACCEPT /vendor/lib64/{fn:35s} eliminated {l_bad:6d} VEX/AVX/BMI insns (emu=0)")

    # 4. Also check lapis /system/bin/init VEX count for visibility
    l_init = os.path.join(LAPIS_SYS, "system/bin/init")
    e_init = os.path.join(EMU_SYS, "system/bin/init")
    if os.path.isfile(l_init):
        print(f"  INFO /system/bin/init: lapis_bad={count_bad_isa(l_init)} emu_bad={count_bad_isa(e_init) if os.path.isfile(e_init) else -1}")

    mpath = os.path.join(OUT_DIR, "MANIFEST.tremont")
    with open(mpath, "w") as f:
        for kind, target, want, pfile in manifest:
            f.write(f"{kind} {target} {want} {pfile}\n")
    print(f"\n=== SUMMARY: {len(manifest)} verified non-AVX donors accepted, {total_saved_insns} VEX/AVX/BMI sites eliminated! ===")
    print(f"Skipped {len(skipped)} libraries (e.g. ABI mismatch):")
    for r, lb, eb, why in skipped[:15]:
        print(f"  SKIP {r}: lapis={lb} emu={eb} ({why})")

if __name__ == "__main__":
    main()
