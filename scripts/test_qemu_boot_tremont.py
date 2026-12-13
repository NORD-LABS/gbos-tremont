#!/usr/bin/env python3
"""Boot gbos-tremont-r753t.img inside QEMU under STRICT Jasper Lake / Tremont CPU
restrictions (no AVX/AVX2/BMI1/BMI2/FMA/F16C/AVX-VNNI/AVX-IFMA) and 4096 MB RAM.
Verifies UEFI boot (OVMF) OR direct kernel boot, monitors serial console + GBOSSYS
logs in real time, and reports any unhandled #UD instructions or boot milestones."""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import time

TREMONT = os.environ.get(
    "REPO_ROOT",
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
)
DEFAULT_IMG = os.path.join(TREMONT, "out/dist/gbos-tremont-r753t.img")
DEFAULT_KERNEL = os.path.join(TREMONT, "out/kernel/BOOTX64.EFI")
WORK = os.path.join(TREMONT, "out/qemu-boot")
CNAME = "gbos-tremont-qemu"

def gpt_offsets(img):
    with open(img, "rb") as f:
        f.seek(512)
        h = f.read(92)
        lba, n, sz = struct.unpack("<QII", h[72:88])
        f.seek(lba * 512)
        t = f.read(n * sz)
    out = {}
    for i in range(n):
        e = t[i * sz:(i + 1) * sz]
        if e[:16] != b"\0" * 16:
            name = e[56:128].decode("utf-16le").rstrip("\0")
            out[name] = struct.unpack("<Q", e[32:40])[0] * 512
    return out

def read_guest_fat(img, off, path):
    env = dict(os.environ, PATH="/Applications/Docker.app/Contents/Resources/bin:" + os.environ.get("PATH", ""))
    r = subprocess.run([
        "docker", "run", "--rm", "--platform", "linux/amd64",
        "-v", f"{img}:/q/i.img:ro",
        "gbos-tremont-tools", "bash", "-c",
        f'echo \'drive x: file="/q/i.img" offset={off}\' > /tmp/m && MTOOLSRC=/tmp/m mtype "x:{path}" 2>/dev/null || true'
    ], capture_output=True, env=env)
    return r.stdout.replace(b"\0", b"").decode("utf-8", "replace")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", default=DEFAULT_IMG)
    ap.add_argument("--kernel", default=DEFAULT_KERNEL)
    ap.add_argument("--uefi", action="store_true", help="Boot via OVMF UEFI firmware instead of -kernel")
    ap.add_argument("--mem", type=int, default=4096)
    ap.add_argument("--smp", type=int, default=2)
    ap.add_argument("--timeout", type=int, default=480)
    ap.add_argument("--cpu", default="Nehalem,+sse4.2,+aes,+pclmulqdq,+sha-ni,+popcnt,+movbe,+rdrand,+rdseed,-avx,-avx2,-bmi1,-bmi2,-fma,-f16c,-gfni,-avx-vnni,-avx-ifma")
    args = ap.parse_args()

    os.makedirs(WORK, exist_ok=True)
    disk = os.path.join(WORK, "run.img")
    print(f"=== Copying sparse disk image -> {disk} ===", flush=True)
    shutil.copyfile(args.image, disk)
    offs = gpt_offsets(disk)
    print(f"GPT partitions: { {k: f'{v//1048576} MiB' for k, v in offs.items()} }", flush=True)
    off = offs["GBOSSYS"]
    shutil.copyfile(args.kernel, os.path.join(WORK, "BOOTX64.EFI"))
    serial_log = os.path.join(WORK, "serial.log")
    if os.path.exists(serial_log):
        os.unlink(serial_log)

    env = dict(os.environ, PATH="/Applications/Docker.app/Contents/Resources/bin:" + os.environ.get("PATH", ""))
    subprocess.run(["docker", "rm", "-f", CNAME], capture_output=True, env=env)

    cpu_model = args.cpu
    qcmd = [
        "docker", "run", "-d", "--name", CNAME, "--platform", "linux/amd64",
        "-v", f"{WORK}:/q",
        "gbos-tremont-tools", "qemu-system-x86_64",
        "-machine", "q35",
        "-cpu", cpu_model,
        "-m", str(args.mem),
        "-smp", str(args.smp),
        "-vga", "none",
        "-device", "virtio-gpu-pci",
        "-display", "none",
        "-drive", "file=/q/run.img,if=none,id=usb0,format=raw",
        "-device", "qemu-xhci",
        "-device", "usb-storage,drive=usb0,bootindex=1",
        "-device", "usb-kbd",
        "-device", "usb-tablet",
        "-nic", "none",
        "-serial", "file:/q/serial.log",
        "-no-reboot",
    ]
    if args.uefi:
        qcmd += ["-bios", "/usr/share/ovmf/OVMF.fd"]
        print(f"=== Booting QEMU OVMF UEFI (Tremont strict CPU, {args.mem} MB RAM, USB storage) ===", flush=True)
    else:
        qcmd += [
            "-kernel", "/q/BOOTX64.EFI",
            "-append", "console=ttyS0,115200 earlyprintk=serial,ttyS0,115200 loglevel=7 androidboot.selinux=permissive efi_pstore.pstore_disable=1",
        ]
        print(f"=== Booting QEMU direct kernel (Tremont strict CPU, {args.mem} MB RAM, USB storage) ===", flush=True)

    subprocess.run(qcmd, check=True, stdout=subprocess.DEVNULL, env=env)

    milestones = [
        ("kernel_boot", "Linux version "),
        ("stage0_start", "gbos-stage0: === gbOS86 boot"),
        ("stage0_found_usb", "gbos-stage0: found gbos volume"),
        ("early_patch", "early: patched"),
        ("dmctl_ok", "dmctl system_a"),
        ("hook_patches", "PATCH-STATUS"),
        ("tremont_safety", "tremont-safety:"),
        ("switch_root", "switching root -> /system/bin/init"),
        ("init_selinux", "init: init second stage started"),
        ("apexd_ready", "apexd"),
        ("servicemanager", "starting service 'servicemanager'"),
        ("surfaceflinger", "starting service 'surfaceflinger'"),
        ("zygote", "starting service 'zygote'"),
        ("boot_completed", "sys.boot_completed=1"),
    ]
    seen = set()
    t0 = time.time()
    last_unhandled_count = 0

    try:
        while time.time() - t0 < args.timeout:
            time.sleep(10)
            elapsed = int(time.time() - t0)
            st = subprocess.run(
                ["docker", "inspect", "-f", "{{.State.Running}}", CNAME],
                capture_output=True, text=True, env=env
            ).stdout.strip()
            ser = open(serial_log, errors="replace").read() if os.path.exists(serial_log) else ""
            kmsg = read_guest_fat(disk, off, "/gbos/logs/boot-1/kmsg.log")
            stage0 = read_guest_fat(disk, off, "/gbos/logs/boot-1/stage0-dmesg.txt")
            combined = ser + "\n" + kmsg + "\n" + stage0

            for name, needle in milestones:
                if name not in seen and needle in combined:
                    seen.add(name)
                    print(f"  [{elapsed:3d}s] MILESTONE: {name}", flush=True)

            unhandled = [ln for ln in combined.splitlines() if "UNHANDLED #UD" in ln or "invalid opcode" in ln.lower() or "Kernel panic" in ln]
            if len(unhandled) > last_unhandled_count:
                for ln in unhandled[last_unhandled_count:last_unhandled_count + 10]:
                    print(f"  [{elapsed:3d}s] TRAP/ERROR: {ln}", flush=True)
                last_unhandled_count = len(unhandled)

            if "boot_completed" in seen:
                print(f"=== FULL BOOT COMPLETED in {elapsed}s! ===", flush=True)
                break
            if "end Kernel panic" in combined:
                print(f"=== KERNEL PANIC DETECTED at {elapsed}s — stopping early to inspect ===", flush=True)
                break
            if st != "true":
                print(f"=== QEMU exited at {elapsed}s ===", flush=True)
                break
            if elapsed % 30 < 10:
                print(f"  [{elapsed:3d}s] alive | serial={len(ser)}B kmsg={len(kmsg)}B milestones={len(seen)}/{len(milestones)}", flush=True)
    finally:
        # Save guest logs before cleanup
        kmsg = read_guest_fat(disk, off, "/gbos/logs/boot-1/kmsg.log")
        stage0 = read_guest_fat(disk, off, "/gbos/logs/boot-1/stage0-dmesg.txt")
        logcat = read_guest_fat(disk, off, "/gbos/logs/boot-1/logcat-boot.txt")
        for fn, txt in [("kmsg.log", kmsg), ("stage0-dmesg.txt", stage0), ("logcat-boot.txt", logcat)]:
            if txt:
                with open(os.path.join(WORK, fn), "w") as f:
                    f.write(txt)
        subprocess.run(["docker", "rm", "-f", CNAME], capture_output=True, env=env)

    print(f"\n=== SUMMARY: milestones={sorted(seen)} ===", flush=True)
    ser = open(serial_log, errors="replace").read() if os.path.exists(serial_log) else ""
    combined = ser + "\n" + kmsg + "\n" + stage0
    unhandled = sorted(set(ln.strip() for ln in combined.splitlines() if "UNHANDLED #UD" in ln))
    if unhandled:
        print(f"=== UNIQUE UNHANDLED #UD OPCODES ({len(unhandled)}) ===", flush=True)
        for u in unhandled[:25]:
            print(" ", u, flush=True)
    else:
        print("=== ZERO UNHANDLED #UD OPCODES! ===", flush=True)
    return 0 if "switch_root" in seen else 1

if __name__ == "__main__":
    sys.exit(main())
