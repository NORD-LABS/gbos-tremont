# Third-Party Licenses, Attribution, and Non-Redistribution Policy

`gbos-tremont` is an independent, experimental open-source porting project. It is **not affiliated with, endorsed by, or supported by Google LLC, Acer Inc., or Intel Corporation**.

This repository contains **only original source code, kernel patches, binary-patching tools, build scripts, Dockerfiles, and configuration files**. No proprietary binaries, recovery images, patched ELFs, or redistributable firmware blobs are committed to this repository or attached to GitHub Releases.

---

## 1. Repository License

All original files in this repository are licensed under the **GNU General Public License v2.0 only (`GPL-2.0-only`)** — see [`LICENSE`](LICENSE). Kernel components (`kernel/isa_emu_tremont.c`, `kernel/isa_emu_tremont.h`) carry explicit `SPDX-License-Identifier: GPL-2.0` headers matching Linux kernel licensing requirements.

---

## 2. Upstream Open-Source Projects & Attribution

The build scripts in `scripts/` fetch or integrate with the following upstream open-source projects locally on the user's build host. All upstream copyrights and license terms remain with their respective authors:

| Project / Component | Upstream Source | License | Role in `gbos-tremont` |
| --- | --- | --- | --- |
| **Linux Kernel (AOSP `android17-6.18`, 6.18.21)** | [AOSP kernel/common](https://android.googlesource.com/kernel/common) | `GPL-2.0-only` | Base kernel patched locally with `kernel/isa_emu_tremont.c` and Jasper Lake config |
| **gbos-x86** | [linuxkid473/gbos-x86](https://github.com/linuxkid473/gbos-x86) | `GPL-2.0` (`isa_emu_core.c`) / upstream scripts | Base `stage0_init.sh`, `hook.sh`, `isa_emu_core.c/h`, `ashmem_shim`, i915 eDP patches, and build harness cloned locally at build time (`c1026f18`) |
| **Project Churro** | [alesimula/project-churro](https://github.com/alesimula/project-churro) | Upstream open source | Architectural inspiration for `#UD` invalid-opcode emulation, firmware-lockdown masking, and `vold` internal-eMMC exclusion |
| **googlebook-anywhere** | [aa22396584/googlebook-anywhere](https://gitlab.com/aa22396584/googlebook-anywhere) | `GPL-3.0-or-later` | Reference documentation and recovery-image research (no GPL-3.0 source code is copied into `gbos-tremont`) |
| **gbos-x86-port** | [fukayatti/gbos-x86-port](https://github.com/fukayatti/gbos-x86-port) | `MIT` | Reference x86 porting research |
| **KernelSU** | [tiann/KernelSU](https://github.com/tiann/KernelSU) | `GPL-2.0-only` (kernel) | Integrated via `gbos-x86` kernel patch pipeline during local kernel builds |
| **BoringSSL** | [boringssl.googlesource.com/boringssl](https://boringssl.googlesource.com/boringssl) | `OpenSSL` / `ISC` / `Apache-2.0` | Compiled locally from commit `e2da59b2d9e8` targeting `-march=tremont` (`FIPS=1`) via `scripts/build_boringssl_tremont.sh` |
| **Mesa 3D (Intel ANV Vulkan)** | [gitlab.freedesktop.org/mesa/mesa](https://gitlab.freedesktop.org/mesa/mesa) | `MIT` | Compiled locally from commit `b888682cba90` targeting `-march=tremont` via `scripts/build_anv_tremont.sh` |
| **libdrm** | [gitlab.freedesktop.org/mesa/drm](https://gitlab.freedesktop.org/mesa/drm) | `MIT` | Compiled locally (`libdrm-2.4.133`) as a static dependency of Mesa ANV |
| **Android Open Source Project (AOSP headers)** | [android.googlesource.com](https://android.googlesource.com) | `Apache-2.0` | Sparse header checkouts (`libhardware`, `system/core`, `frameworks/native`) fetched locally during Mesa ANV build |
| **linux-firmware** | [git.kernel.org/.../linux-firmware.git](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git) | Per-vendor redistributable (`WHENCE`, Intel firmware license, ISC) | Targeted Jasper Lake `i915`, `iwlwifi`, `ibt`, and `regulatory.db` blobs fetched locally by `scripts/fetch_jsl_firmware.sh` (not committed to Git) |
| **Intel SOF (`sof-bin`)** | [thesofproject/sof-bin](https://github.com/thesofproject/sof-bin) | `BSD-3-Clause` / Intel SOF firmware license | Jasper Lake `sof-jsl` audio firmware & topologies (`v2025.12.2`) fetched locally by `scripts/fetch_jsl_firmware.sh` (not committed to Git) |
| **BusyBox** | [busybox.net](https://busybox.net) | `GPL-2.0-only` | Static stage0 initramfs binary fetched locally via `gbos-x86/tools/fetch_busybox.sh` |

---

## 3. Proprietary Software (Strictly Excluded from Redistribution)

The following third-party binaries are **proprietary** and are **never stored in this Git repository, Dockerfiles, or GitHub Releases**:

1. **Googlebook OS / Aluminium OS Recovery Image (`lapis-user/17068098`)**:
   * Copyright Google LLC. Subject to Google's Terms of Service and applicable device recovery license terms.
   * Users download the official recovery archive directly from Google (`dl.google.com`) using `scripts/fetch_sources.sh` and apply binary patches (`tzpatch.erofs`) locally on their own machine.
2. **Android 17 Generic x86_64 Emulator System Images (`x86_64-37.0_r06`)**:
   * Subject to the Android SDK License Agreement.
   * Users download directly from Google (`dl.google.com/android/repository/...`) via `scripts/fetch_sources.sh` to extract curated non-AVX C-ABI donor libraries locally.
3. **Android NDK (`r30`)**:
   * Subject to the Android SDK / NDK License Agreement.
   * Downloaded locally into a Docker build volume during BoringSSL and Mesa ANV builds.

---

## 4. License Compatibility Notes

* `kernel/isa_emu_tremont.c` and `kernel/isa_emu_tremont.h` link directly into the Linux 6.18 kernel (`GPL-2.0-only`) and use `gbos-x86`'s `isa_emu_core.c` (`GPL-2.0`), so `GPL-2.0-only` is preserved throughout.
* No `GPL-3.0-only` code (which is incompatible with `GPL-2.0-only` kernel linking) is imported or linked into this repository.
* All contributors must ensure pull requests do not commit proprietary binaries, extracted Google ELFs, firmware blobs, or license-incompatible code.
