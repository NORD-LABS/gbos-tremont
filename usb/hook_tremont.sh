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

  # 2b. Create missing device-mapper linear mappings for system_dlkm_a and vendor_dlkm_a
  #     (stage0 separate-image mode only dmctl-maps system/vendor/product/system_ext,
  #     which causes lapis 17068098 vold main.cpp:262 to LOG(FATAL) on system_dlkm_a!)
  if [ -f "$G/system_dlkm_a.img" ] && [ -f "$G/vendor_dlkm_a.img" ]; then
    mount --bind /dev /new/dev; mount --bind /proc /new/proc; mount --bind /sys /new/sys
    _dmi=12
    for _dmn in system_dlkm_a vendor_dlkm_a; do
      [ -b "/dev/loop$_dmi" ] || mknod -m 600 "/dev/loop$_dmi" b 7 "$_dmi" 2>/dev/null
      if losetup -r "/dev/loop$_dmi" "$G/$_dmn.img" 2>/dev/null; then
        _dmsz=$(cat "/sys/block/loop$_dmi/size" 2>/dev/null)
        if [ -n "$_dmsz" ]; then
          LD_LIBRARY_PATH=/system/lib64/bootstrap:/system/lib64 \
            chroot /new /system/bin/bootstrap/linker64 /system/bin/dmctl \
            create "$_dmn" -ro linear 0 "$_dmsz" "/dev/loop$_dmi" 0 >/dev/null 2>&1
          log "tremont-dmctl: created $_dmn on loop$_dmi ($_dmsz sectors) rc=$?"
        fi
      fi
      _dmi=$((_dmi + 1))
    done
    umount /new/sys; umount /new/proc; umount /new/dev
    mdev -s
  fi

  # 3. Bind Tremont-compiled Mesa ANV vulkan.intel.so when running on Intel Gen 11 i915
  #    (eliminates ~143,000 VEX/AVX2/BMI traps from Google's Panther Lake vulkan.intel.so!)
  if [ "${GPU_SW:-0}" != 1 ] && [ -f "$G/patched/vulkan.intel.tremont.so" ] && [ -f /new/vendor/lib64/hw/vulkan.intel.so ]; then
    mount --bind "$G/patched/vulkan.intel.tremont.so" /new/vendor/lib64/hw/vulkan.intel.so \
      && log "tremont-gpu: bound non-AVX Mesa ANV vulkan.intel.tremont.so over /vendor/lib64/hw/vulkan.intel.so"
  fi

  # 3b. Mount SELinux-labeled tzpatch.erofs (system_a + vendor_a + system_ext_a + all APEX
  #     ELFs with tzcnt->0x06 / lzcnt->0x07 #UD traps and exact native lapis SELinux labels!)
  #     onto /new/postinstall/tzpatch so it survives switch_root as /postinstall/tzpatch
  #     for apex_patch_early.sh, and bind-mount all partition ELFs onto /new/... now.
  if [ -f "$G/patched/tzpatch.erofs" ] && [ -f "$G/patched/tzpatch.list" ]; then
    mkdir -p /gbos/tzpatch
    TZ_MNT=/new/postinstall/tzpatch
    [ -d "$TZ_MNT" ] || { TZ_MNT=/tmp/tzpatch; mkdir -p "$TZ_MNT"; }
    if losetup -r /dev/loop15 "$G/patched/tzpatch.erofs" 2>/dev/null && \
       mount -t erofs -o ro /dev/loop15 "$TZ_MNT" 2>/dev/null; then
      _tz_ok=0; _tz_skip=0
      awk '{print $2}' /proc/mounts > /tmp/tz_mounted.txt
      while read -r _p; do
        [ -n "$_p" ] || continue
        if grep -qxF "/new$_p" /tmp/tz_mounted.txt; then
          _tz_skip=$((_tz_skip + 1))
          continue
        fi
        if [ -f "$TZ_MNT$_p" ] && [ -f "/new$_p" ]; then
          mount --bind "$TZ_MNT$_p" "/new$_p" 2>/dev/null && _tz_ok=$((_tz_ok + 1))
        fi
      done < "$G/patched/tzpatch.list"
      rm -f /tmp/tz_mounted.txt
      log "tremont-tzpatch: mounted tzpatch.erofs on loop15 ($TZ_MNT), bound $_tz_ok SELinux-labeled ELFs (skipped $_tz_skip already-bound)"
    else
      log "tremont-tzpatch: FAILED to mount tzpatch.erofs on loop15"
    fi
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

  # 5. Patch /apex/* (com.android.runtime bionic/linker64, APEX libcrypto.so, and all
  #    APEX tzpatch ELFs including com.android.art libart.so/dex2oat64) IMMEDIATELY after
  #    `exec_start apexd-bootstrap` (BEFORE linkerconfig) AND again right after
  #    `wait_for_prop apexd.status activated` (BEFORE zygote-start), using static busybox.
  if [ -f "$G/apex_patch_early.sh" ] && [ -f /new/system/etc/init/hw/init.rc ]; then
    if grep -q '^    exec_start apexd-bootstrap$' /new/system/etc/init/hw/init.rc && \
       ! grep -q 'apex_patch_early.sh' /new/system/etc/init/hw/init.rc; then
      sed -i 's#^    exec_start apexd-bootstrap$#&\n    exec u:r:shell:s0 root root -- /postinstall/busybox sh /postinstall/gbos/apex_patch_early.sh#' /new/system/etc/init/hw/init.rc \
        && log "tremont-apex: injected early busybox apex_patch_early.sh right after apexd-bootstrap"
    fi
    if grep -q '^    wait_for_prop apexd.status activated$' /new/system/etc/init/hw/init.rc && \
       ! grep -q 'apex_patch_early.sh.*post' /new/system/etc/init/hw/init.rc; then
      sed -i 's#^    wait_for_prop apexd.status activated$#&\n    exec u:r:shell:s0 root root -- /postinstall/busybox sh /postinstall/gbos/apex_patch_early.sh post#' /new/system/etc/init/hw/init.rc \
        && log "tremont-apex: injected late busybox apex_patch_early.sh right after apexd.status activated"
    fi
  fi

  # 6. When DEBUG_LOGS=1, mirror vold stderr and Android E/F/crash logcat to kmsg
  #    so any early-fs abort (before gbos_logcat starts in post-fs-data) is captured!
  if [ "${DEBUG_LOGS:-0}" = 1 ] && [ -f /new/system/etc/init/vold.rc ]; then
    cp /new/system/etc/init/vold.rc /tmp/vold.rc.tremont
    cat >> /tmp/vold.rc.tremont <<'EOF'
    stdio_to_kmsg

service tremont_logcat /postinstall/busybox sh -c "while true; do /system/bin/logcat -b crash -b system -b main -d -v tag *:W > /dev/kmsg 2>&1; /system/bin/logcat -b crash -b system -b main -c 2>/dev/null; /postinstall/busybox sleep 1; done"
    class core
    user root
    group root log
    seclabel u:r:shell:s0
    disabled
EOF
    chmod 644 /tmp/vold.rc.tremont
    mount --bind /tmp/vold.rc.tremont /new/system/etc/init/vold.rc \
      && log "tremont-debug: enabled stdio_to_kmsg + tremont_logcat on vold.rc"
    if [ -f /new/system/etc/init/hw/init.rc ] && grep -q '^    start vold$' /new/system/etc/init/hw/init.rc; then
      sed -i 's#^    start vold$#    start tremont_logcat\n    start vold#' /new/system/etc/init/hw/init.rc \
        && log "tremont-debug: injected start tremont_logcat before start vold"
    fi
  fi
}

gbos_tremont_lockdown
