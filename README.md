<p align="center">
  <img src="docs/assets/favicon.svg" width="84" height="84" alt="gbOS-Tremont Icon" />
</p>

<h1 align="center">gbOS-Tremont</h1>

<p align="center">
  <strong>Experimental port of genuine Googlebook OS (Aluminium OS / <code>lapis-user/17068098</code>, Android 17 Desktop) to non-AVX Intel Jasper Lake (Tremont) x86-64 Chromebooks.</strong>
</p>

<p align="center">
  <a href="#hardware-compatibility-matrix"><img src="https://img.shields.io/badge/status-experimental%20alpha-orange.svg" alt="Status: Experimental Alpha" /></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0--only-blue.svg" alt="License: GPL-2.0-only" /></a>
  <a href="#hardware-compatibility-matrix"><img src="https://img.shields.io/badge/target-Intel%20Jasper%20Lake%20(Tremont)-informational.svg" alt="Target: Intel Jasper Lake / Tremont" /></a>
  <a href="#the-14-boot-chronicle--technical-breakthroughs"><img src="https://img.shields.io/badge/QEMU%20ISA%20tests-14%2F14%20PASS-brightgreen.svg" alt="QEMU Strict-Tremont ISA Tests" /></a>
  <a href="#made-with-gemini"><img src="https://img.shields.io/badge/Made%20with-Gemini-4285F4?logo=googlegemini&logoColor=white" alt="Made with Gemini" /></a>
</p>

> [!WARNING]
> **Experimental Research Project — Read Before Using**
>
> * **No Affiliation**: This project is an independent open-source engineering experiment by **NORD LABS** (part of ISO NORD). It is **not** affiliated with, endorsed by, or supported by Google LLC, Acer Inc., or Intel Corporation.
> * **Unverified Hardware & Graphical Boot**: As of `v0.1.0-alpha.1`, boot progression has been experimentally verified **only inside QEMU under strict Tremont CPU restrictions** (through `zygote` and `surfaceflinger` startup, plus OVMF UEFI boot). **Full graphical desktop boot (`sys.boot_completed=1`) and physical Chromebook (`R753T-C7NK`) execution remain UNVERIFIED.**
> * **Not Production Ready**: Runs with `androidboot.selinux=permissive` and `androidboot.verifiedbootstate=orange`. Intended strictly for non-destructive external USB booting on user-owned Developer Mode hardware.
> * **No Proprietary Redistribution**: This repository contains **zero** proprietary Google binaries, recovery images, patched ELFs, or firmware blobs. All third-party inputs are downloaded locally from official upstream sources by the user.

---

## Made with Gemini

<table>
  <tr>
    <td width="84" align="center" valign="middle">
      <img src="docs/assets/gemini-logo.svg" width="56" height="56" alt="Gemini Logo" />
    </td>
    <td>
      <strong>Engineered autonomously with Google Gemini (via Antigravity)</strong><br/>
      From initial silicon feasibility analysis through 14 iterative QEMU strict-Tremont debugging boots, the entire <code>gbos-tremont</code> engineering stack was designed, implemented, compiled, debugged, and verified using <strong>Gemini</strong> under human supervision by <strong>NORD LABS</strong>.
    </td>
  </tr>
</table>

* **Kernel `#UD` Software-YMMH Emulator** (`kernel/isa_emu_tremont.c`): full 256-bit YMM register virtualization, sleepable demand-paging retry outside `fpregs_lock()`, 64-op basic-block run-ahead, and AVX2 VSIB `VPGATHER*`/`VGATHER*` support — **14/14 PASS** on ISA unit tests and **11.5M+ instructions emulated** with **0 unhandled `#UD` opcodes**.
* **Silicon-Level `tzcnt`/`lzcnt` Discovery & Binary Trap Patcher**: bisected silent `bsf`/`bsr` corruption on non-BMI1/non-ABM Tremont silicon and built a 656-ELF `0x06`/`0x07` trap patcher with **656/656 exact original EROFS `security.selinux` labels**.
* **End-to-End Reproducible Build & Safety Pipeline**: native `-march=tremont` FIPS BoringSSL & Mesa Intel ANV Vulkan builds, Jasper Lake firmware integration, `R753T-C7NK` SPI/TPM/eMMC safety lockdown, and OVMF UEFI boot verification.

> *Note: "Made with Gemini" credits the AI tooling used to build this open-source project. This repository remains an independent NORD LABS experiment and is not officially affiliated with or endorsed by Google LLC.*

---

## Why This Exists

Official Googlebook OS (`lapis-user/17068098`, Android 17 Desktop) is compiled for Intel Panther Lake (`x86-64-v3` + `GFNI` + `AVX-VNNI` + `AVX-IFMA` + `VAES` + `VPCLMULQDQ`). Intel **Jasper Lake / Tremont** Chromebooks (such as the **Acer Chromebook Spin 511 `R753T-C7NK`**, Celeron N4500/N5100, 4 GB RAM) support `SSE4.2`, `AES-NI`, `PCLMULQDQ`, `SHA-NI`, `SSE-GFNI`, `POPCNT`, `MOVBE`, `RDRAND`, and `RDSEED` — but **lack** `AVX`, `AVX2`, `FMA3`, `F16C`, `BMI1`, `BMI2`, `ABM`/`LZCNT`, `ADX`, `AVX-VNNI`, `AVX-IFMA`, and hardware `XFEATURE_YMM` (`XSAVE` upper-128-bit YMM register state).

`gbos-tremont` bridges that ISA gap without replacing Googlebook OS with a generic AOSP build, combining four architectural layers:

1. **Kernel-level non-AVX `#UD` emulator with per-task software YMMH state and basic-block run-ahead** (`kernel/isa_emu_tremont.c`)
2. **Disassembler-verified binary trap patching for silent `tzcnt`/`lzcnt` → `bsf`/`bsr` hardware corruption** across 656 ELFs (`tzpatch.erofs`, preserving 656/656 exact original SELinux xattrs)
3. **Native `-march=tremont` compiled hot-path libraries** (FIPS BoringSSL `libcrypto.so`, Mesa ANV Gen 9–12 `vulkan.intel.tremont.so`) + **curated C-ABI-stable non-AVX Android 17 donors** (Bionic/linker64 + pure-C libraries)
4. **Chromebook safety lockdowns & 4 GB RAM tuning** (SPI/TPM blacklists, `efi_pstore` disabled, firmware updaters masked, internal eMMC hidden from `vold`, 3 GiB LZ4 zram)

---

## Architecture

```mermaid
flowchart TD
    UEFI["MrChromebox RW_LEGACY / OVMF UEFI"] --> EFI["GBOS_EFI: /EFI/BOOT/BOOTX64.EFI<br/>Linux 6.18.21-gbos-tremont + built-in safety cmdline"]
    EFI --> STAGE0["Embedded BusyBox stage0 initramfs<br/>Mounts GBOSSYS + lapis *_a.img + dmctl (6 partitions)"]
    STAGE0 --> HOOK["hook.sh + usb/hook_tremont.sh<br/>1. Mask 10 firmware/GSC tools + strip mmc_host<br/>2. Bind -march=tremont Mesa ANV + BoringSSL + C-ABI donors<br/>3. Mount SELinux-labeled tzpatch.erofs on /postinstall/tzpatch<br/>4. Bind 435+ partition ELFs with exact original SELinux labels"]
    HOOK --> INIT["switch_root -> /system/bin/init (selinux_setup + 2nd stage)"]
    INIT --> APEX["apexd-bootstrap -> usb/apex_patch_early.sh (static busybox)<br/>Binds non-AVX Bionic/linker64 + Tremont BoringSSL + 424 tzpatch APEX ELFs"]
    APEX --> SERVICES["linkerconfig -> logd -> servicemanager -> vold -> keystore2 -> derive_classpath -> NetBpfLoad"]
    SERVICES --> RUNTIME["zygote (app_process64) + surfaceflinger"]
    RUNTIME -. "#UD traps & 0x06/0x07 tzcnt/lzcnt traps" .-> EMU["kernel/isa_emu_tremont.c<br/>Split HW XMM0..15 + SW YMMH0..15 + 64-op run-ahead"]
```

### Critical Silicon Discovery: Silent `tzcnt`/`lzcnt` Corruption on Tremont

Confirmed via `clang-22 -march=tremont -dM -E`: Intel Tremont lacks `BMI1` (`tzcnt`) and `ABM` (`lzcnt`). On x86-64 silicon without `BMI1`/`ABM`, `F3 0F BC` (`tzcnt`) and `F3 0F BD` (`lzcnt`) **do NOT raise `#UD`** — the CPU silently ignores the `F3` prefix and executes legacy `BSF`/`BSR` instead:

* `BSR(x)` computes `63 - LZCNT(x)` (inverted bit index!), silently corrupting `BionicAllocator` (`libc: invalid type: 60` `SIGABRT`), `libprotobuf-cpp-full`, `libart.so`, and hundreds of system/APEX binaries.
* `BSF(0)` leaves the destination register unmodified instead of returning `64`/`32`.

**Solution**: `scripts/patch_tzcnt_lzcnt.py` disassembles every x86-64 ELF via `objdump`, verifies each `tzcnt`/`lzcnt` offset, and replaces only the leading `0xF3` prefix byte with 64-bit-illegal opcodes `0x06` (`tzcnt`) or `0x07` (`lzcnt`) (zero size change, zero relocation shifts). `scripts/relabel_tzpatch_erofs.py` extracts the exact original `security.selinux` xattrs directly from the source EROFS images and packs all **656 patched ELFs** (**45,681 trap sites**, `0` warnings) into `tzpatch.erofs`. At runtime, `try_patched_cnt()` in `kernel/isa_emu_tremont.c` traps `0x06`/`0x07` and computes bit-exact `TZCNT`/`LZCNT` results and flags (`CF`/`ZF`).

---

## Hardware Compatibility Matrix

Target reference platform: **Acer Chromebook Spin 511 `R753T-C7NK`** (`dedede` / `magolor` board, Intel Jasper Lake Celeron N4500/N5100 Tremont, Intel UHD Graphics Gen 11 16-EU `i915`, 4 GB LPDDR4X RAM, 32 GB internal eMMC, Developer Mode + MrChromebox `RW_LEGACY`).

| Subsystem | Implementation in `gbos-tremont` | QEMU Strict-Tremont Status | Physical `R753T-C7NK` Status |
| --- | --- | --- | --- |
| **UEFI Bootloader** | GPT `GBOS_EFI` + `\EFI\BOOT\BOOTX64.EFI` EFI stub (`CONFIG_CMDLINE`) | **Verified** (`OVMF.fd` `--uefi`) | **Untested** (targets MrChromebox `RW_LEGACY` edk2) |
| **Non-AVX/AVX2/BMI/FMA/VPGATHER ISA** | `kernel/isa_emu_tremont.c` (SW YMMH + run-ahead) + `tzpatch.erofs` | **Verified** (14/14 ISA tests; 11.5M+ insns, 0 unhandled `#UD`) | **Untested** (CPU flags matched to `clang -march=tremont`) |
| **Android Core Init & APEXes** | `init`, `ueventd`, `apexd` (45 APEXes), `linkerconfig`, `logd`, `servicemanager`, `vold`, `keystore2`, `derive_classpath`, `NetBpfLoad` | **Verified** (Boot #14) | **Untested** |
| **FIPS Cryptography** | Native `-march=tremont` BoringSSL (`libcrypto.so`, 2693/2693 symbols) | **Verified** (all 3 FIPS self-tests pass) | **Untested** |
| **ART & Zygote** | Patched `com.android.art` (`libart.so`, `dex2oat64`, `artd`) + `zygote` | **Verified** (`zygote` running cleanly, Boot #14) | **Untested** |
| **GPU & SurfaceFlinger** | Native `-march=tremont` Mesa ANV (`vulkan.intel.tremont.so`) + `i915` Gen 11 firmware | **Partial** (`surfaceflinger` starts; aborts on QEMU `virtio-gpu` due to no Intel `i915` & no SwiftShader) | **Untested** (real hardware uses `i915` + Tremont ANV) |
| **Graphical Desktop (`boot_completed`)** | Android 17 Desktop launcher & WindowManager | **Not yet reached** (blocked in QEMU by missing GPU Vulkan ICD) | **Untested** |
| **4 GB RAM Management** | `ZRAM=75%` LZ4, background blur disabled, Trusty VM spin disabled | **Verified** (boots cleanly in 4096 MB QEMU RAM) | **Untested** |
| **Wi-Fi & Bluetooth** | Kernel modules + `linux-firmware` (`iwlwifi-QuZ/Qu/cc/ty/so/9000`, `intel/ibt-*`, `regulatory.db`) | N/A (QEMU `-nic none`) | **Untested** |
| **Audio** | `snd-soc-sof-jasperlake` + `sof-bin v2025.12.2` (`sof-jsl*`) | N/A | **Untested** (`lapis` SoundWire XMLs may require tuning; USB-C/BT audio recommended fallback) |
| **Touchpad / Touchscreen / Keyboard** | Kernel HID / I2C-HID / `pinctrl-jasperlake` modules | USB kbd/tablet only | **Untested** |
| **Firmware & Internal eMMC Safety** | SPI/TPM kernel blacklist, `efi_pstore` off, 10 tools masked, `mmc_host` stripped from `vold` | **Verified** (`stage0-dmesg.txt` & `kmsg.log`) | **Configured / Untested** |

---

## The 14-Boot Chronicle & Technical Breakthroughs

Every major failure during strict-Tremont QEMU testing (`-cpu Nehalem,+sse4.2,+aes,+pclmulqdq,+sha-ni,+popcnt,+movbe,+rdrand,+rdseed,-avx,-avx2,-bmi1,-bmi2,-abm,-adx,-fma,-f16c,-gfni,-avx-vnni,-avx-ifma`, 4096 MB RAM) was diagnosed from kernel/logcat telemetry, fixed at root cause, committed, and re-verified:

| Boot # | Milestone Reached | Failure Diagnosed | Root Cause & Fix |
| --- | --- | --- | --- |
| **ISA Suite** | Kernel `#7` (`rdinit=/init`) | `vgf2p8affineqb` test matrix endianness | Fixed identity matrix in `test_tremont_isa.c` → **14/14 PASS (`TREMONT_ISA_EMU_PASS`)** |
| **Boot #1** | `switch_root` → `/system/bin/init` | `SIGSEGV` at `vmovups xmm0, [rip-0x3200b]` | `copy_from_user()` inside `fpregs_lock()` blocked demand paging of `.rodata`. Fixed via sleepable `fault_in_readable/writeable()` retry loop outside `fpregs_lock()` (`0e86caf`) |
| **Boot #2–#4** | `init` → `apexd-bootstrap` | `SIGSEGV` in `libprotobuf-cpp-full` | Bisected to silent `tzcnt → bsf` execution on non-BMI1 silicon + `vmovq` upper-half zeroing bug. Implemented `0x06`/`0x07` `#UD` trap patching + `try_patched_cnt()` (`19b7bdf`) |
| **Boot #5** | `init selinux_setup` | Immediate reboot to bootloader | Bind-mounting `/system/bin/init` from VFAT stripped `u:object_r:init_exec:s0`. Packed patched ELFs into SELinux-labeled `tzpatch.erofs` (`924258c`) |
| **Boot #6** | `apexd-bootstrap` (45 APEXes) → `linkerconfig` | `SIGABRT` (`libc: invalid type: 60`) in `linkerconfig`/`logd`/`lmkd` | Panther Lake `/apex/com.android.runtime/lib64/bionic/libc.so` ran `lzcnt` inside `BionicAllocator` before late `apex_patch.sh`. Added static BusyBox `usb/apex_patch_early.sh` immediately after `apexd-bootstrap` (`dc4d021`) |
| **Boot #7** | `boringssl_self_test64` PASS (5.1M insns) | `SIGABRT` in `vold`, `vendor_init`, `init_dev_config` | Unpatched `tzcnt`/`lzcnt` in system/vendor executables. Expanded `tzpatch.erofs` to 431 ELFs across `system_a` + `vendor_a` (`924258c`) |
| **Boot #8** | `servicemanager`, `init_dev_config`, `vendor_init` PASS | `logd` `EACCES` + `vold` `SIGABRT` | `logd` had mode `0550` owned by `0:0` after repack; `com.android.art` & other APEXes still had `tzcnt`/`lzcnt`. Normalized `0755`/`0644` modes and expanded `tzpatch.erofs` v2 to 656 ELFs (439 partition + 217 APEXes) (`1134422`) |
| **Boot #9–#11** | `logd` PASS, 426 APEX tzpatch binds applied | `vold` `SIGABRT` (same under `--cpu max`) | Unbuffered `logcat -d` bisect exposed `F/vold main.cpp:262] could not find logical partition system_dlkm_a`! Added `dmctl create` for `system_dlkm_a` (`loop12`) and `vendor_dlkm_a` (`loop13`) in `hook_tremont.sh` (`4201a35`) |
| **Boot #12** | `vold` PASS, `vdc init_user0`, `apexd`, `art_boot`, `odsign` (6.1M insns) | `UNHANDLED #UD` `VPGATHERQQ` in `keystore2` + `derive_classpath` SELinux label mismatch | Implemented AVX2 VSIB gather (`90..93`: `VPGATHER*`/`VGATHER*`) in Kernel `#8` + exact original EROFS `security.selinux` xattr extractor (`656/656` labels, `0` missing) (`2f3ddca`) |
| **Boot #13** | `keystore2` PASS, `derive_classpath` PASS, `logcat.txt` 479 KB (9.3M insns, 0 `#UD`) | `NetBpfLoad` `SIGABRT` (`st_dev` mismatch) + Trusty VM CPU spin | `NetBpfLoad` verifies `/proc/self/exe` shares `st_dev` with `/apex/com.android.tethering/etc/bpf/*.o`. Kept `netbpfload` native (its single `lzcnt` is harmless `std::sort` depth limit) while keeping `libbpf.so` patched, and disabled unused `TRUSTY_VM=0` spin (`232cd9a`) |
| **Boot #14** | **`zygote` + `surfaceflinger` startup (13/14 milestones, 11.5M+ insns, 0 `#UD`, 669 s alive)** | `surfaceflinger` RenderEngine Vulkan init on QEMU `virtio-gpu` | Expected in QEMU (no Intel `i915` GPU and no CPU SwiftShader). Clean Kernel `#9` rebuilt without debug edits (`228d76b`) |
| **OVMF UEFI** | **Full UEFI boot (`--uefi` `/usr/share/ovmf/OVMF.fd`)** | None (`0` `#UD` opcodes) | Verified GPT → `GBOS_EFI` → `\EFI\BOOT\BOOTX64.EFI` → built-in `CONFIG_CMDLINE` → `stage0` → Android `init` → `apexd` → `servicemanager` → `vold` → `keystore2` (`228d76b`) |

---

## Prerequisites

* **Host OS**: Linux (`x86_64`) or macOS (Intel or Apple Silicon with Docker `--platform linux/amd64`)
* **Tools**: `docker` (with ≥ 8 GB RAM allocated and ≥ 45 GB free disk space), `git`, `python3`, `curl`
* **Target USB Drive**: ≥ 16 GB (32 GB recommended; image is ~8.56 GiB and `GBOS_DATA` auto-expands on first boot)
* **Target Chromebook**: Intel Jasper Lake (Tremont) x86-64 Chromebook in **Developer Mode** with **MrChromebox `RW_LEGACY`** (or Full UEFI) installed. Do **not** flash firmware or modify internal eMMC.

---

## Reproducible Build Instructions

Every proprietary component (Googlebook OS `lapis` recovery image and Android 17 generic emulator donor image) is fetched directly from official Google servers onto your local machine — nothing proprietary is stored in Git.

```sh
# 1. Clone this repository
git clone https://github.com/NORD-LABS/gbos-tremont.git
cd gbos-tremont

# 2. Fetch pinned upstream gbos-x86, build gbos-tremont-tools Docker image,
#    and download/extract official lapis (17068098) + Android 17 emulator locally
sh scripts/fetch_sources.sh

# 3. Build Linux 6.18.21-gbos-tremont kernel (BOOTX64.EFI + modules + test_tremont_isa)
#    Note: requires the gbos-kbuild Docker image & gbos-ksrc volume prepared per upstream gbos-x86
sh scripts/build_tremont_kernel.sh

# 4. Verify the 14/14 strict-Tremont ISA unit test suite in QEMU
sh scripts/test_qemu_isa.sh

# 5. Compile native -march=tremont FIPS BoringSSL (libcrypto.so)
sh scripts/build_boringssl_tremont.sh

# 6. Compile native -march=tremont Mesa Intel ANV Vulkan HAL (vulkan.intel.tremont.so)
sh scripts/build_anv_tremont.sh

# 7. Fetch targeted Jasper Lake firmware (i915, iwlwifi, ibt, sof-jsl)
sh scripts/fetch_jsl_firmware.sh

# 8. Extract verified C-ABI non-AVX Android 17 donor libraries locally
WORK_DIR="${WORK_DIR:-$(cd .. && pwd)/work}"
docker run --rm --platform linux/amd64 \
  -v "$(pwd)/scripts:/scripts:ro" \
  -v "$WORK_DIR:/work" \
  gbos-tremont-tools bash -ec '
    python3 /scripts/extract_tremont_donors.py
    python3 /scripts/extract_tremont_vendor_donors.py
  '

# 9. Assemble initial image stage, build 656-ELF tzpatch.erofs, and stamp exact SELinux labels
sh scripts/build_tremont_image.sh
mkdir -p out/tzpatch
docker run --rm --platform linux/amd64 \
  -v "$(pwd)/scripts:/scripts:ro" \
  -v "$WORK_DIR:/work:ro" \
  -v "$(pwd)/out/dist/stage:/dist_stage:ro" \
  -v "$(pwd)/out/tzpatch:/out" \
  gbos-tremont-tools python3 -u /scripts/build_tzpatch_erofs.py
docker run --rm --platform linux/amd64 \
  -v "$(pwd)/scripts:/scripts:ro" \
  -v "$WORK_DIR/lapis-parts:/imgs:ro" \
  -v "$WORK_DIR:/work:ro" \
  -v "$(pwd)/out/tzpatch:/out" \
  gbos-tremont-tools python3 -u /scripts/relabel_tzpatch_erofs.py

# 10. Rebuild final bootable persistent UEFI GPT USB image + SHA-256
sh scripts/build_tremont_image.sh
sha256sum out/dist/gbos-tremont-r753t.img > out/dist/gbos-tremont-r753t.img.sha256

# 11. (Optional) Validate under QEMU strict-Tremont CPU + OVMF UEFI
python3 scripts/test_qemu_boot_tremont.py --uefi --timeout 360
```

---

## Flashing to USB & Booting on Chromebook (`R753T-C7NK`)

### 1. Flash the USB Drive Safely

Never guess a block device path — device nodes can renumber across reconnects. Use the built-in safety-checked flasher (refuses internal/non-removable disks, verifies capacity, checks SHA-256 read-back, and ejects):

```sh
# List removable external USB disks first
sh scripts/flash_usb_safe.sh

# Flash your verified USB device (replace /dev/diskN on macOS or /dev/sdX on Linux)
sh scripts/flash_usb_safe.sh --device /dev/diskN
```

Alternatively, flash `out/dist/gbos-tremont-r753t.img` with **balenaEtcher** (`Etcher.app`) and verify the write before ejecting.

### 2. Boot on Acer Chromebook Spin 511 (`R753T-C7NK`)

1. Ensure Developer Mode is active and MrChromebox **`RW_LEGACY`** is installed (`dev_boot_legacy=1` or `dev_boot_altfw=1`). Do **not** overwrite stock firmware unless you explicitly want Full UEFI.
2. Power off completely, insert the flashed USB drive into a USB-A port, and power on.
3. At the Developer Mode warning screen, press **`Ctrl+L`** (select **`edk2` / `Tianocore`** if an alternate bootloader menu appears).
4. Press **`Esc`** at the MrChromebox UEFI splash screen → **`Boot Menu`** → select your USB drive.
5. **Be patient on first boot**: `DATA_GROW=auto` expands `GBOS_DATA`, and initial emulation + ART setup may take **3–8 minutes**.

---

## Troubleshooting & Log Collection

Every boot automatically records persistent diagnostics to the FAT32 **`GBOSSYS`** partition under `gbos/logs/boot-N/` (readable on macOS, Linux, or Windows):

| File | Contents |
| --- | --- |
| `stage0-dmesg.txt` | Kernel boot, `i915`/`iwlwifi` module loading, `tzpatch.erofs` mount count, safety lockdowns |
| `kmsg.log` | Full kernel + Android `init` + `isa_emu_tremont` instruction counts + any `UNHANDLED #UD` (`KERN_EMERG`) |
| `logcat.txt` / `logcat-boot.txt` | Android `logd` stream (`SurfaceFlinger`, `Zygote`, `SystemServer`, HAL errors) |
| `hwdetect.txt` / `hw.txt` | Detected PCI/USB/DRM/audio devices and loaded Jasper Lake modules |
| `crash.txt` | Native crash summaries |

### Common Issues

* **Black screen after kernel handoff**: Wait 3–5 minutes on first boot, then power off and inspect `GBOSSYS/gbos/logs/boot-1/kmsg.log` and `logcat.txt`. Look for `drm`/`i915` mode-setting errors or `SurfaceFlinger`/`vulkan` errors.
* **New `UNHANDLED #UD` opcode**: `isa_emu_tremont.c` logs the exact binary path, offset, and 15 raw instruction bytes at `KERN_EMERG` (`isa_emu_tremont: UNHANDLED #UD ...`). Please open an issue with that exact log line!
* **Interactive debug shell**: Edit `GBOSSYS/gbos/gbos.cfg` from any computer and set `SHELL_AT=pre_android` to drop into a BusyBox shell right before `switch_root`.
* **No built-in speaker audio**: `lapis` ships SoundWire configs (`cs42l43`/`cs35l56`) that differ from Jasper Lake Chromebook codecs; test USB-C or Bluetooth audio first while capturing `hwdetect.txt`.

---

## Repository Structure

```text
gbos-tremont/
├── docker/Dockerfile.tools              # Container image with erofs-utils, mtools, QEMU, OVMF, binutils
├── kernel/
│   ├── isa_emu_tremont.c                # Linux 6.18 non-AVX #UD emulator (SW YMMH + run-ahead + VPGATHER + tzcnt/lzcnt)
│   ├── isa_emu_tremont.h                # Emulator kernel header
│   ├── patch_tremont_kernel.py          # Idempotent Linux 6.18 kernel patcher
│   ├── config.tremont.fragment          # Jasper Lake Kconfig & safety cmdline fragment
│   └── test_tremont_isa.c               # 14-test strict-Tremont ISA unit test suite
├── scripts/
│   ├── fetch_sources.sh                 # Automated local download of upstream gbos-x86 + official Google inputs
│   ├── build_tremont_kernel.sh          # Full Linux 6.18.21-gbos-tremont kernel, modules & stage0 initramfs builder
│   ├── rebuild_kernel_fast.sh           # ~40s incremental isa_emu.c -> BOOTX64.EFI rebuild helper
│   ├── build_boringssl_tremont.sh       # Native -march=tremont FIPS BoringSSL builder
│   ├── build_anv_tremont.sh             # Native -march=tremont Mesa Intel ANV Vulkan HAL builder
│   ├── fetch_jsl_firmware.sh            # Targeted Jasper Lake linux-firmware + sof-bin fetcher
│   ├── extract_tremont_donors.py        # System non-AVX C-ABI donor extractor & symbol auditor
│   ├── extract_tremont_vendor_donors.py # Vendor non-AVX donor extractor & symbol auditor
│   ├── patch_tzcnt_lzcnt.py             # Disassembler-verified tzcnt/lzcnt -> 0x06/0x07 #UD trap patcher
│   ├── build_tzpatch_erofs.py           # Full-OS (partition + 43 APEXes) tzpatch.erofs builder
│   ├── relabel_tzpatch_erofs.py         # Exact original EROFS security.selinux xattr preserver (656/656)
│   ├── build_tremont_image.sh           # Persistent UEFI GPT USB disk image assembler
│   ├── flash_usb_safe.sh                # Safety-checked macOS/Linux USB flasher with SHA-256 read-back
│   ├── test_qemu_isa.sh                 # QEMU strict-Tremont 14-test ISA harness
│   └── test_qemu_boot_tremont.py        # QEMU strict-Tremont direct-kernel & OVMF UEFI boot harness
├── usb/
│   ├── gbos.cfg.tremont                 # Default Jasper Lake / 4 GB RAM runtime configuration
│   ├── hook_tremont.sh                  # R753T-C7NK safety lockdown, dmctl, tzpatch & ANV GPU hook
│   └── apex_patch_early.sh              # Static BusyBox early APEX runtime/Bionic/tzpatch binder
├── .github/workflows/validate.yml       # Source, syntax, C compilation, SPDX & binary/PII guard CI
├── LICENSE                              # GNU General Public License v2.0 only (GPL-2.0-only)
├── THIRD_PARTY_LICENSES.md              # Full third-party license audit & non-redistribution policy
├── CONTRIBUTING.md                      # Contributor guidelines & safety rules
├── SECURITY.md                          # Security model & hardware safety architecture
└── CHANGELOG.md                         # Release notes & version history
```

---

## Licensing & Attribution

* Original source code in this repository is licensed under **GPL-2.0-only** ([`LICENSE`](LICENSE)).
* Built on research and open-source foundations from [linuxkid473/gbos-x86](https://github.com/linuxkid473/gbos-x86), [alesimula/project-churro](https://github.com/alesimula/project-churro), [aa22396584/googlebook-anywhere](https://gitlab.com/aa22396584/googlebook-anywhere), [fukayatti/gbos-x86-port](https://github.com/fukayatti/gbos-x86-port), Linux 6.18, KernelSU, BoringSSL, Mesa 3D, `linux-firmware`, and Intel SOF. See [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md) for complete licensing details and attribution.
