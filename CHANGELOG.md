# Changelog

All notable milestones and engineering changes to `gbos-tremont` are documented in this file.

## [v0.1.0-alpha.1] — 2026-12-13

First experimental alpha release of **gbOS-Tremont** targeting genuine Googlebook OS (`lapis-user/17068098`, Android 17 Desktop) on Intel Jasper Lake (Tremont, non-AVX/AVX2/BMI) Chromebooks (reference device: Acer Chromebook Spin 511 `R753T-C7NK`, 4 GB RAM, MrChromebox `RW_LEGACY` UEFI).

### Highlights
* **Linux `6.18.21-gbos-tremont` kernel** with custom `#UD` instruction emulator (`kernel/isa_emu_tremont.c`):
  * Per-task software upper-128-bit YMM (`thread_struct.gbos_ymm_hi[16][16]`) inherited across `fork()`/`clone()`, preserving SSE vs. VEX.128 zeroing semantics.
  * Basic-block VEX/BMI run-ahead (up to 64 consecutive instructions per `#UD` trap).
  * Sleepable demand-paging retry loop outside `fpregs_lock()` for unfaulted user `.rodata`/heap pages.
  * Support for AVX, AVX2 (including VSIB `VPGATHERDD/DQ/QD/QQ` and `VGATHERDPS/DPD/QPS/QPD`), FMA3, F16C, BMI1, BMI2, ADX, GFNI, AVX-VNNI, AVX-IFMA, VAES, VPCLMULQDQ, and binary-patched `TZCNT`/`LZCNT` (`0x06`/`0x07` traps).
  * **14/14 PASS** on strict-Tremont QEMU ISA unit test suite (`kernel/test_tremont_isa.c`).
* **Elimination of silent `tzcnt`/`lzcnt` → `bsf`/`bsr` hardware corruption**:
  * Disassembler-verified binary patcher (`scripts/patch_tzcnt_lzcnt.py`) + EROFS packager (`scripts/build_tzpatch_erofs.py`) + exact original SELinux xattr extractor (`scripts/relabel_tzpatch_erofs.py`).
  * Patches **656 x86-64 ELFs** (`439` across `system_a`/`vendor_a`/`system_ext_a` + `217` across 43 APEXes including `com.android.art`), converting **45,681** `tzcnt`/`lzcnt` sites (`0` warnings) with **656/656 exact original `lapis` SELinux labels**.
* **Native `-march=tremont` compiled components & curated non-AVX donors**:
  * FIPS BoringSSL (`libcrypto.so`, `2693/2693` symbols matched) — passes all 3 Android BoringSSL FIPS self-tests (`vendor`, `system`, `apex`).
  * Mesa ANV Intel Vulkan HAL (`vulkan.intel.tremont.so`, Gen 9–12 / Jasper Lake Gen 11 `i915`).
  * Curated C-ABI-stable non-AVX Android 17 donors + static BusyBox early APEX runtime patcher (`usb/apex_patch_early.sh`).
* **Jasper Lake hardware & safety integration**:
  * Targeted Jasper Lake firmware fetcher (`i915`, `iwlwifi`, `ibt`, `sof-jsl`).
  * `R753T-C7NK` safety lockdown (SPI/TPM kernel blacklist, `efi_pstore` disabled, 10 firmware tools masked, `mmc_host` stripped from `vold`).
  * 4 GB RAM tuning (`ZRAM=75%` lz4, background blurs disabled, unused Trusty VM boot-spin disabled).
  * Device-mapper `system_dlkm_a` / `vendor_dlkm_a` creation for `lapis 17068098` `vold`.
* **Experimental QEMU Validation**:
  * **Strict-Tremont Boot #14 (direct kernel)**: Reached **13/14 milestones** (`zygote` + `surfaceflinger` startup), emulating **11,525,626 instructions** (`6,282,746` via run-ahead) with **0 unhandled `#UD` opcodes**.
  * **Strict-Tremont OVMF UEFI Boot (`--uefi`)**: Verified GPT discovery → `\EFI\BOOT\BOOTX64.EFI` → built-in `CONFIG_CMDLINE` → `stage0` → Android `init` → `apexd` → `servicemanager` → `vold` → `keystore2` (`0` unhandled `#UD` opcodes).

### Known Limitations (Unverified)
* Full graphical boot (`SurfaceFlinger` Vulkan rendering → `sys.boot_completed=1` → desktop UI) is **not yet verified** because QEMU (`virtio-gpu`) lacks Intel `i915` hardware and no CPU SwiftShader fallback is bundled.
* Physical `R753T-C7NK` Chromebook boot, Intel Gen 11 `i915` display, `iwlwifi`, Bluetooth, SOF audio, and I2C touchpad/touchscreen are **untested on physical hardware**.
