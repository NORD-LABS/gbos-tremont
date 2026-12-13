# gbos-tremont Jasper Lake (Acer Chromebook Spin 511 R753T-C7NK) safety & performance hook
# Sourced by hook.sh right before switch_root.

gbos_tremont_lockdown() {
  # 0. Log unhandled user signals (SIGSEGV/SIGILL) into kmsg when DEBUG_LOGS=1
  [ "${DEBUG_LOGS:-0}" = 1 ] && [ -w /proc/sys/debug/exception-trace ] && echo 1 > /proc/sys/debug/exception-trace 2>/dev/null || true

  # 1. Safety lockdown: mask ALL ChromeOS/UEFI firmware flash & GSC tools so Android
  #    can NEVER touch SPI flash, VPD, firmware, or Cr50/Ti50 on R753T-C7NK!
  mkdir -p /tmp/gbos_noop
  cat > /tmp/gbos_noop/noop.sh <<'EOF'
#!/system/bin/sh
exit 0
EOF
  chmod 0755 /tmp/gbos_noop/noop.sh
  for bin in \
    /new/vendor/bin/flashrom \
    /new/vendor/bin/futility \
    /new/vendor/bin/fwupd-binder \
    /new/vendor/bin/fwupd_blocking_update \
    /new/vendor/bin/fwupdmgr \
    /new/vendor/bin/vpd \
    /new/system/bin/gscd \
    /new/system/bin/gsctool \
    /new/system/bin/gscutil \
    /new/system/bin/com.google.android.system.desktop.gscutil-executor
  do
    if [ -f "$bin" ]; then
      mount --bind /tmp/gbos_noop/noop.sh "$bin" && log "tremont-safety: masked $bin"
    fi
  done

  # 2. Unconditionally strip mmc_host and internal nvme from vold fstab so internal
  #    Chromebook 32 GB eMMC is NEVER mounted or offered for formatting!
  if [ -f /new/vendor/etc/fstab.android-desktop ]; then
    sed -e '/mmc_host/d' -e '/nvme\[1-9\]/d' /new/vendor/etc/fstab.android-desktop > /tmp/fstab.tremont
    if [ -s /tmp/fstab.tremont ]; then
      mount --bind /tmp/fstab.tremont /new/vendor/etc/fstab.android-desktop \
        && log "tremont-safety: stripped mmc_host/internal storage from vold fstab"
    fi
  fi

  # 3. Bind Tremont-compiled Mesa ANV vulkan.intel.so when running on Intel Gen 11 i915
  #    (eliminates ~143,000 VEX/AVX2/BMI traps from Google's Panther Lake vulkan.intel.so!)
  if [ "${GPU_SW:-0}" != 1 ] && [ -f "$G/patched/vulkan.intel.tremont.so" ] && [ -f /new/vendor/lib64/hw/vulkan.intel.so ]; then
    mount --bind "$G/patched/vulkan.intel.tremont.so" /new/vendor/lib64/hw/vulkan.intel.so \
      && log "tremont-gpu: bound non-AVX Mesa ANV vulkan.intel.tremont.so over /vendor/lib64/hw/vulkan.intel.so"
  fi

  # 4. 4 GB RAM + 16-EU Jasper Lake Gen11 GPU tuning: disable expensive background blur
  if [ -f /new/vendor/build.prop ]; then
    grep -v -E '^ro\.surface_flinger\.supports_background_blur=|^persist\.sys\.sf\.disable_blurs=|^ro\.launcher\.blur\.appLaunch=' /new/vendor/build.prop > /tmp/vendor.build.prop.tremont
    {
      echo "ro.surface_flinger.supports_background_blur=0"
      echo "persist.sys.sf.disable_blurs=1"
      echo "ro.launcher.blur.appLaunch=0"
    } >> /tmp/vendor.build.prop.tremont
    chmod 644 /tmp/vendor.build.prop.tremont
    mount --bind /tmp/vendor.build.prop.tremont /new/vendor/build.prop \
      && log "tremont-mem: disabled background blur for 4 GB RAM / 16-EU Jasper Lake"
  fi

  # 5. Patch /apex/com.android.runtime (bionic/linker64) and APEX libcrypto.so IMMEDIATELY
  #    after apexd-bootstrap and BEFORE perform_apex_config (linkerconfig), using static
  #    /postinstall/busybox so no process ever runs Panther Lake LZCNT BionicAllocator!
  if [ -f "$G/apex_patch_early.sh" ] && [ -f /new/system/etc/init/hw/init.rc ]; then
    if grep -q '^    exec_start apexd-bootstrap$' /new/system/etc/init/hw/init.rc && \
       ! grep -q 'apex_patch_early.sh' /new/system/etc/init/hw/init.rc; then
      sed -i 's#^    exec_start apexd-bootstrap$#&\n    exec u:r:shell:s0 root root -- /postinstall/busybox sh /postinstall/gbos/apex_patch_early.sh#' /new/system/etc/init/hw/init.rc \
        && log "tremont-apex: injected early busybox apex_patch_early.sh right after apexd-bootstrap"
    fi
  fi
}

gbos_tremont_lockdown
