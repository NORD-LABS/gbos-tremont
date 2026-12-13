# Security & Hardware Safety Policy

## Experimental Status & Threat Model

`gbos-tremont` is an **experimental research OS port** intended strictly for non-destructive external USB booting on user-owned Developer Mode Chromebooks. It is **not** hardened for production use:

* SELinux runs in **permissive** mode (`androidboot.selinux=permissive`) to allow runtime bind-mounting of non-AVX libraries and `tzpatch.erofs`.
* Verified Boot (`AVB`) is bypassed (`androidboot.verifiedbootstate=orange`), and KernelSU is integrated by the upstream `gbos-x86` kernel pipeline.
* Do **not** use this experimental image to bypass enterprise/school device enrollment or management policies.

## Hardware Safety Protections (Non-Negotiable)

Because genuine Googlebook OS images include automated UEFI/coreboot firmware updaters and internal storage rules tailored for official Googlebooks, `gbos-tremont` enforces multi-layer hardware safety lockdowns:

1. **Kernel-level SPI/TPM/NVRAM protection**:
   * `CONFIG_EFI_VARS_PSTORE` disabled and `efi_pstore.pstore_disable=1` enforced in built-in `CONFIG_CMDLINE`.
   * `module_blacklist=spi_intel,spi_intel_pci,tpm,tpm_tis,tpm_tis_core,tpm_tis_spi,tpm_tis_i2c_cr50,tpm_crb,cros_ec_debugfs,mtd,spi_nor,spidev`.
2. **Userspace firmware updater lockdown (`usb/hook_tremont.sh` + `gbos-x86` `hook.sh`)**:
   * Masks `flashrom`, `futility`, `fwupd-binder`, `fwupd_blocking_update`, `fwupdmgr`, `vpd`, `gscd`, `gsctool`, `gscutil`, and `gscutil-executor`.
3. **Internal storage protection**:
   * Unconditionally strips `mmc_host` and internal `nvme[1-9]` entries from `/vendor/etc/fstab.android-desktop` so Android `vold` cannot mount or offer to format the Chromebook's internal eMMC.
4. **Safe host USB flashing (`scripts/flash_usb_safe.sh`)**:
   * Refuses non-removable or internal disks on both macOS and Linux, validates image size against target capacity, requires explicit `FLASH` confirmation, and performs full SHA-256 read-back verification.

## Reporting a Vulnerability or Safety Regression

If you discover a bug that could weaken Chromebook firmware/eMMC safety lockdowns, cause kernel memory corruption in `kernel/isa_emu_tremont.c`, or expose host system disks in `scripts/flash_usb_safe.sh`:

* Please report it privately via **GitHub Security Advisories** on `NORDIQ-LABS/gbos-tremont` rather than opening a public issue before a fix is available.
* Include reproduction steps, target hardware/QEMU flags, and relevant kernel/init logs (`kmsg.log`, `stage0-dmesg.txt`).
