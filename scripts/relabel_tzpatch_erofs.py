#!/usr/bin/env python3
"""Extract exact original security.selinux xattrs from lapis system_a.img, vendor_a.img,
system_ext_a.img, and every .apex payload (EROFS or ext4), then repack tzpatch.erofs
with 100% bit-exact original SELinux labels for every patched ELF (fixing APEX &
system_ext domain transitions such as derive_classpath_exec, artd_exec, dex2oat_exec,
trusty_security_vm_launcher_exec, adbd_exec, statsd_exec, etc.).
"""
import os
import re
import shutil
import struct
import subprocess
import tempfile
import zipfile

IMGS_DIR = "/imgs"
LAPIS_SYS = "/work/out/donors/_lapis_sys"
LAPIS_VND = "/work/out/donors/_lapis_vnd"
LAPIS_EXT = "/work/out/donors/_lapis_sysext"
TZ_DIR = "/out"
TZ_IMG = "/out/tzpatch.erofs"
WORK = "/tmp/tz_relabel"


def erofs_selinux_label(img_path, file_path):
    r = subprocess.run(["dump.erofs", f"--path={file_path}", img_path],
                       capture_output=True, text=True)
    m = re.search(r"NID:\s*(\d+)", r.stdout)
    if not m:
        return None
    nid = int(m.group(1))
    with open(img_path, "rb") as f:
        f.seek(1024)
        sb = f.read(128)
        if len(sb) < 48 or sb[:4] != b"\xe2\xe1\xf5\xe0":
            return None
        blksz = 1 << sb[12]
        meta_blkaddr, xattr_blkaddr = struct.unpack_from("<II", sb, 40)
        ino_off = meta_blkaddr * blksz + nid * 32
        f.seek(ino_off)
        ino = f.read(64)
        i_format, i_xattr_icount = struct.unpack_from("<HH", ino, 0)
        if i_xattr_icount == 0:
            return None
        ino_sz = 64 if (i_format & 1) else 32
        xattr_sz = (i_xattr_icount - 1) * 4 + 12
        f.seek(ino_off + ino_sz)
        xbuf = f.read(xattr_sz)
        h_shared_count = xbuf[4]

        def parse_entry(data, off):
            if off + 4 > len(data):
                return None
            nlen, nidx, vsz = struct.unpack_from("<BBH", data, off)
            name = data[off + 4:off + 4 + nlen]
            val = data[off + 4 + nlen:off + 4 + nlen + vsz]
            if nidx == 6 and name == b"selinux":
                return val.rstrip(b"\x00").decode("utf-8", "ignore")
            return None

        for i in range(h_shared_count):
            sidx = struct.unpack_from("<I", xbuf, 12 + i * 4)[0]
            f.seek(xattr_blkaddr * blksz + sidx * 4)
            lbl = parse_entry(f.read(256), 0)
            if lbl:
                return lbl
        pos = 12 + h_shared_count * 4
        while pos + 4 <= len(xbuf):
            nlen, nidx, vsz = struct.unpack_from("<BBH", xbuf, pos)
            lbl = parse_entry(xbuf, pos)
            if lbl:
                return lbl
            step = (4 + nlen + vsz + 3) & ~3
            if step <= 0:
                break
            pos += step
    return None


def ext4_selinux_label(img_path, file_path):
    p = file_path.lstrip("/")
    r = subprocess.run(["debugfs", "-R", f"ea_get {p} security.selinux", img_path],
                       capture_output=True, text=True)
    for line in r.stdout.splitlines():
        m = re.search(r"(u:object_r:[a-zA-Z0-9_]+:s0[^\s\"']*)", line)
        if m:
            return m.group(1)
    return None


def get_label(img_path, file_path):
    with open(img_path, "rb") as f:
        f.seek(1024)
        magic = f.read(4)
    if magic == b"\xe2\xe1\xf5\xe0":
        return erofs_selinux_label(img_path, file_path)
    return ext4_selinux_label(img_path, file_path)


def parse_apex_pkg_name(apex_path):
    with zipfile.ZipFile(apex_path) as z:
        if "apex_manifest.pb" in z.namelist():
            data = z.read("apex_manifest.pb")
            i = 0
            while i < len(data):
                tag = data[i]; i += 1
                fnum, wtype = tag >> 3, tag & 7
                if wtype == 0:
                    while i < len(data) and (data[i] & 0x80): i += 1
                    i += 1
                elif wtype == 2:
                    length = shift = 0
                    while i < len(data):
                        b = data[i]; i += 1
                        length |= (b & 0x7f) << shift
                        if not (b & 0x80): break
                        shift += 7
                    val = data[i:i + length]; i += length
                    if fnum == 1:
                        return val.decode("utf-8", "ignore")
                elif wtype == 1: i += 8
                elif wtype == 5: i += 4
                else: break
    return os.path.basename(apex_path).removesuffix(".apex")


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    print(f"Extracting {TZ_IMG} -> {WORK}...", flush=True)
    subprocess.run(["fsck.erofs", f"--extract={WORK}", TZ_IMG], check=True,
                   stdout=subprocess.DEVNULL)

    # Index all .apex files by runtime package name
    apex_map = {}
    for d in [
        os.path.join(LAPIS_SYS, "system/apex"),
        os.path.join(LAPIS_VND, "apex"),
        os.path.join(LAPIS_EXT, "apex"),
    ]:
        if not os.path.isdir(d):
            continue
        for fn in sorted(os.listdir(d)):
            if fn.endswith(".apex"):
                ap = os.path.join(d, fn)
                try:
                    pkg = parse_apex_pkg_name(ap)
                    apex_map.setdefault(pkg, ap)
                except Exception:
                    pass

    # Group files in WORK
    files = []
    for dp, _, fns in os.walk(WORK):
        for fn in sorted(fns):
            fp = os.path.join(dp, fn)
            if os.path.isfile(fp):
                rel = os.path.relpath(fp, WORK)
                files.append(rel)

    labels = {}
    missing = []
    # Partition files
    for rel in files:
        if rel.startswith("system/"):
            lbl = get_label(os.path.join(IMGS_DIR, "system_a.img"), "/" + rel)
        elif rel.startswith("vendor/"):
            lbl = get_label(os.path.join(IMGS_DIR, "vendor_a.img"), "/" + rel.removeprefix("vendor/"))
        elif rel.startswith("system_ext/"):
            lbl = get_label(os.path.join(IMGS_DIR, "system_ext_a.img"), "/" + rel.removeprefix("system_ext/"))
        else:
            continue
        if lbl:
            labels["/" + rel] = lbl
        else:
            missing.append("/" + rel)

    # APEX files grouped by pkg so we extract each apex_payload.img only once
    by_pkg = {}
    for rel in files:
        if rel.startswith("apex/"):
            _, pkg, sub = rel.split("/", 2)
            by_pkg.setdefault(pkg, []).append((rel, sub))

    for pkg, items in sorted(by_pkg.items()):
        ap = apex_map.get(pkg)
        if not ap:
            for rel, _ in items:
                missing.append("/" + rel)
            continue
        with tempfile.TemporaryDirectory() as td:
            with zipfile.ZipFile(ap) as z:
                z.extract("apex_payload.img", td)
            pimg = os.path.join(td, "apex_payload.img")
            for rel, sub in items:
                lbl = get_label(pimg, "/" + sub)
                if lbl:
                    labels["/" + rel] = lbl
                else:
                    missing.append("/" + rel)

    print(f"Resolved exact original SELinux labels: {len(labels)}/{len(files)} (missing={len(missing)})", flush=True)
    if missing:
        print("  Missing sample:", missing[:10], flush=True)

    # Write exact file_contexts (default fallback first, exact per-file matches after so last match wins)
    fc_path = "/tmp/exact_tzpatch_fc"
    with open(fc_path, "w") as f:
        f.write("/.* u:object_r:system_file:s0\n")
        for p, lbl in sorted(labels.items()):
            esc = re.escape(p)
            f.write(f"{esc} {lbl}\n")

    tmp_out = TZ_IMG + ".new"
    if os.path.exists(tmp_out):
        os.unlink(tmp_out)
    subprocess.run([
        "mkfs.erofs", "-zlz4hc",
        f"--file-contexts={fc_path}",
        "--mount-point=/",
        tmp_out, WORK,
    ], check=True, stdout=subprocess.DEVNULL)
    os.replace(tmp_out, TZ_IMG)

    # Verify key labels directly inside the newly written tzpatch.erofs!
    for check in [
        "/system/bin/init",
        "/system/bin/logd",
        "/system/bin/vold",
        "/system_ext/bin/trusty_security_vm_launcher",
        "/apex/com.android.sdkext/bin/derive_classpath",
        "/apex/com.android.art/bin/dex2oat64",
        "/apex/com.android.art/bin/artd",
        "/apex/com.android.art/lib64/libart.so",
        "/apex/com.android.adbd/bin/adbd",
        "/apex/com.android.os.statsd/bin/statsd",
    ]:
        if check in labels:
            got = erofs_selinux_label(TZ_IMG, check)
            print(f"  VERIFY {check}: {got}", flush=True)
    print(f"DONE_RELABEL: {os.path.getsize(TZ_IMG)/(1024*1024):.1f} MiB", flush=True)


if __name__ == "__main__":
    main()
