# Contributing to `gbos-tremont`

Thank you for your interest in contributing to **gbos-tremont**, an experimental port of Googlebook OS (`lapis`) for non-AVX Intel Jasper Lake (Tremont) Chromebooks.

## Ground Rules

1. **Never commit proprietary binaries or personal data**:
   * Do **not** commit Google recovery images, extracted `*_a.img` partitions, patched ELFs, `.so`/`.efi`/`.erofs` artifacts, firmware blobs, personal absolute paths (`/Users/...`, `/home/...`), credentials, or hardware serial numbers.
   * Our CI workflow (`.github/workflows/validate.yml`) automatically rejects binary artifacts and leaked paths/identifiers.
2. **Preserve strict scientific honesty**:
   * Clearly distinguish between **QEMU strict-Tremont verified** changes, **physical hardware verified** changes (include hardware model + logs), and **theoretical/untested** changes.
   * Never claim full graphical boot or peripheral compatibility unless experimentally verified and backed by logs (`kmsg.log`, `logcat.txt`, `stage0-dmesg.txt`).
3. **Never weaken Chromebook hardware safety protections**:
   * Keep internal SPI flash / TPM / Cr50 / Ti50 drivers blacklisted (`module_blacklist=spi_intel,...`), `efi_pstore` disabled, firmware update tools (`flashrom`, `futility`, `fwupd*`, `vpd`, `gsc*`) masked, and internal Chromebook eMMC (`mmc_host`) excluded from `vold`.
4. **Preserve licensing compliance**:
   * All kernel code (`kernel/*.c`, `kernel/*.h`) must retain `SPDX-License-Identifier: GPL-2.0` (GPL-2.0-only).
   * Do not copy GPL-3.0-only code into kernel components. See [`THIRD_PARTY_LICENSES.md`](THIRD_PARTY_LICENSES.md).

## Development Workflow

1. Fork `NORDIQ-LABS/gbos-tremont` and create a feature branch.
2. When modifying `kernel/isa_emu_tremont.c`:
   * Add a corresponding unit test in `kernel/test_tremont_isa.c` exercising the exact instruction encoding, register state, and edge cases.
   * Run `sh scripts/test_qemu_isa.sh` and confirm `0 FAIL` (`TREMONT_ISA_EMU_PASS`).
   * Verify zero unhandled `#UD` regressions with `python3 scripts/test_qemu_boot_tremont.py`.
3. Run local syntax & lint checks before opening a PR:
   ```sh
   for f in scripts/*.sh usb/*.sh; do sh -n "$f"; done
   python3 -m py_compile scripts/*.py kernel/*.py
   gcc -O2 -mno-avx -mno-avx2 -Wall -Wextra -fsyntax-only kernel/test_tremont_isa.c
   ```
4. Open a pull request describing the exact failure mode, root cause, fix, and experimental verification evidence.
