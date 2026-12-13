#!/bin/sh
# Build Mesa's Intel ANV Vulkan driver (Gen 9-12, including Jasper Lake Gen 11 i915)
# as an Android vendor Vulkan HAL ("vulkan.intel.so", x86_64) compiled with:
#   -march=tremont -mno-avx -mno-avx2 -mno-bmi -mno-bmi2 -mno-fma -mno-f16c
# Eliminates ~143,000 VEX/AVX2/BMI instructions from Google's Panther Lake vulkan.intel.so!
set -eu
[ -d /Applications/Docker.app/Contents/Resources/bin ] && PATH="/Applications/Docker.app/Contents/Resources/bin:$PATH"
export PATH

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=${REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)}
GBOS_HOST=${GBOS_X86_DIR:-"$REPO_ROOT/../gbos-x86"}
TREMONT_ROOT="$REPO_ROOT"
OUT=${1:-"$TREMONT_ROOT/out/anv"}
mkdir -p "$OUT"

docker build --platform linux/amd64 -q -t gbos-radvbuild - <<'DOCKERFILE' >/dev/null
FROM --platform=linux/amd64 debian:trixie-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends curl ca-certificates unzip git ninja-build meson pkgconf bison flex \
    python3 python3-mako python3-yaml python3-packaging python3-ply glslang-tools xz-utils make file binutils build-essential cmake >/dev/null && rm -rf /var/lib/apt/lists/*
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends llvm-19-dev libclang-19-dev libclang-cpp19-dev libclc-19-dev \
    libllvmspirvlib-19-dev spirv-tools libdrm-dev zlib1g-dev libexpat1-dev libzstd-dev >/dev/null && rm -rf /var/lib/apt/lists/*
WORKDIR /w
DOCKERFILE

docker volume create gbos-swsr >/dev/null
docker run --rm --platform linux/amd64 \
  -v gbos-swsr:/w \
  -v "$GBOS_HOST/tools/radv-android":/h:ro \
  -v "$OUT":/out \
  gbos-radvbuild sh -ec '
  cd /w
  NDK=/w/android-ndk-r30
  if [ ! -d "$NDK" ]; then
    curl -fL --retry 5 -o ndk.zip https://dl.google.com/android/repository/android-ndk-r30-linux.zip
    echo "5107f898313790e449e87eee2183d9a20602dee9  ndk.zip" | sha1sum -c -
    unzip -q ndk.zip
  fi
  mkdir -p aosp && cd aosp
  get() { n=$1; u=$2; s=$3; shift 3
    [ -d $n ] || { git init -q $n; git -C $n remote add origin $u; git -C $n config core.sparseCheckout true
      for p in "$@"; do echo "/$p/" >> $n/.git/info/sparse-checkout; done
      git -C $n fetch -q --depth 1 --filter=blob:none origin $s; git -C $n checkout -q FETCH_HEAD; }; }
  B=https://android.googlesource.com
  get libhardware $B/platform/hardware/libhardware 7e08958a6cbe2b02c9d80a66fba68fd8a864d73d include include_all
  get core $B/platform/system/core a3b721a32242006b59cb12bd62c9133632af3a2d libcutils/include libsync/include libsystem/include libutils/include liblog/include libvndksupport/include
  get native $B/platform/frameworks/native 4f463a6b1de9198963dc6aff74154a504ba3f8f6 libs/nativewindow/include libs/arect/include vulkan/include
  cd /w
  A=/w/aosp
  INC="$A/libhardware/include:$A/libhardware/include_all:$A/core/libcutils/include:$A/core/libsync/include:$A/core/libsystem/include:$A/core/libutils/include:$A/core/liblog/include:$A/core/libvndksupport/include:$A/native/libs/nativewindow/include:$A/native/libs/arect/include:$A/native/vulkan/include"
  export CPLUS_INCLUDE_PATH=$INC C_INCLUDE_PATH=$INC

  MESA_TAG=b888682cba909c477f405e377cee881ca68e289d
  DRM_TAG=libdrm-2.4.133
  if [ -d mesa/.git ]; then
    git -C mesa remote get-url origin >/dev/null 2>&1 || git -C mesa remote add origin https://gitlab.freedesktop.org/mesa/mesa.git
    git -C mesa fetch -q --depth 1 origin $MESA_TAG
    git -C mesa checkout -q -f $MESA_TAG
    git -C mesa clean -fdx
  else
    rm -rf mesa
    git init -q mesa
    git -C mesa remote add origin https://gitlab.freedesktop.org/mesa/mesa.git
    git -C mesa fetch -q --depth 1 origin $MESA_TAG
    git -C mesa checkout -q -f FETCH_HEAD
  fi
  if [ -d drm/.git ]; then
    git -C drm fetch -q --depth 1 origin tag $DRM_TAG
    git -C drm checkout -q -f $DRM_TAG
    git -C drm clean -fdx
  else
    rm -rf drm
    git clone -q --depth 1 --branch $DRM_TAG https://gitlab.freedesktop.org/mesa/drm.git drm
  fi

  TC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
  SDK=34
  cat > cross-tremont.txt <<EOF
[binaries]
ar = "$TC/llvm-ar"
c = ["$TC/x86_64-linux-android$SDK-clang", "-march=tremont", "-mno-avx", "-mno-avx2", "-mno-bmi", "-mno-bmi2", "-mno-fma", "-mno-f16c", "-fno-exceptions", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables"]
cpp = ["$TC/x86_64-linux-android$SDK-clang++", "-march=tremont", "-mno-avx", "-mno-avx2", "-mno-bmi", "-mno-bmi2", "-mno-fma", "-mno-f16c", "-fno-exceptions", "-fno-unwind-tables", "-fno-asynchronous-unwind-tables", "-static-libstdc++"]
c_ld = "lld"
cpp_ld = "lld"
strip = "$TC/llvm-strip"
pkg-config = "pkgconf"
[host_machine]
system = "android"
cpu_family = "x86_64"
cpu = "x86_64"
endian = "little"
[properties]
needs_exe_wrapper = true
EOF
  tr "\042" "\047" < cross-tremont.txt > cross-tremont.tmp && mv cross-tremont.tmp cross-tremont.txt

  rm -rf /w/drm-b-tremont /w/sys-tremont; mkdir -p /w/sys-tremont
  meson setup /w/drm-b-tremont drm --cross-file /w/cross-tremont.txt --prefix=/w/sys-tremont --libdir=lib --default-library=static \
    -Dintel=disabled -Dradeon=disabled -Damdgpu=disabled -Dnouveau=disabled -Dvmwgfx=disabled -Dfreedreno=disabled \
    -Dvc4=disabled -Detnaviv=disabled -Dexynos=disabled -Domap=disabled -Dtegra=disabled \
    -Dudev=false -Dcairo-tests=disabled -Dvalgrind=disabled -Dtests=false -Dman-pages=disabled -Dinstall-test-programs=false \
    >/w/drm-tremont-setup.log 2>&1 || { tail -30 /w/drm-tremont-setup.log; exit 1; }
  ninja -C /w/drm-b-tremont install >/w/drm-tremont-build.log 2>&1 || { tail -30 /w/drm-tremont-build.log; exit 1; }
  export PKG_CONFIG_PATH=/w/sys-tremont/lib/pkgconfig PKG_CONFIG_LIBDIR=/w/sys-tremont/lib/pkgconfig

  cd /w/mesa
  # Build host mesa_clc + intel precomp compiler once
  HK=$MESA_TAG-host-intel
  if [ ! -x /w/mesa-host-intel/bin/mesa_clc ] || [ "$(cat /w/mesa-host-intel.key 2>/dev/null)" != "$HK" ]; then
    rm -rf /w/mesa-host-intel-b /w/mesa-host-intel
    ( unset PKG_CONFIG_PATH PKG_CONFIG_LIBDIR CPLUS_INCLUDE_PATH C_INCLUDE_PATH
      meson setup /w/mesa-host-intel-b . --prefix=/w/mesa-host-intel --buildtype=release -Dmesa-clc=enabled -Dinstall-mesa-clc=true \
        -Dprecomp-compiler=enabled -Dinstall-precomp-compiler=true -Dvulkan-drivers=intel -Dgallium-drivers= -Dplatforms= \
        -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled -Dllvm=enabled -Dshared-llvm=enabled \
        -Dvideo-codecs= -Dbuild-tests=false -Dtools= -Dvalgrind=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dzstd=disabled \
        -Dvulkan-layers= -Dintel-rt=disabled -Dgallium-rusticl=false -Dteflon=false -Dperfetto=false >/w/mesa-host-intel-setup.log 2>&1 \
        || { tail -40 /w/mesa-host-intel-setup.log; exit 1; }
      ninja -C /w/mesa-host-intel-b -j"$(nproc)" install >/w/mesa-host-intel-build.log 2>&1 || { tail -40 /w/mesa-host-intel-build.log; exit 1; } )
    echo "$HK" > /w/mesa-host-intel.key
  fi
  export PATH=/w/mesa-host-intel/bin:$PATH

  MB=/w/mesa-b-intel-tremont
  rm -rf $MB
  meson setup $MB . --cross-file /w/cross-tremont.txt --prefix=/w/mesa-out-tremont --buildtype=release -Db_ndebug=true -Dstrip=true \
    -Dc_args="-I/w/sys-tremont/include -I/w/sys-tremont/include/libdrm" \
    -Dcpp_args="-I/w/sys-tremont/include -I/w/sys-tremont/include/libdrm" \
    -Dplatforms=android -Dandroid-stub=true -Dplatform-sdk-version=$SDK -Dandroid-libbacktrace=disabled -Dcpp_rtti=false \
    -Dvulkan-drivers=intel -Dgallium-drivers= -Dllvm=disabled -Dopengl=false -Dgles1=disabled -Dgles2=disabled \
    -Degl=disabled -Dgbm=disabled -Dglx=disabled -Dglvnd=disabled -Dvalgrind=disabled -Dlibunwind=disabled \
    -Dlmsensors=disabled -Dshader-cache=enabled -Dbuild-tests=false -Dvulkan-layers= -Dvideo-codecs= \
    -Dgallium-va=disabled -Dxlib-lease=disabled -Dzstd=disabled -Dperfetto=false -Dmicrosoft-clc=disabled \
    -Dintel-rt=disabled -Dteflon=false -Dgallium-rusticl=false -Dtools= \
    -Dmesa-clc=system -Dprecomp-compiler=system \
    >/w/mesa-intel-tremont-setup.log 2>&1 || { tail -60 /w/mesa-intel-tremont-setup.log; exit 1; }

  ninja -C $MB -j"$(nproc)" >/w/mesa-intel-tremont-build.log 2>&1 || { tail -60 /w/mesa-intel-tremont-build.log; exit 1; }
  F=$(find $MB -name "libvulkan_intel.so" | head -n 1)
  $TC/llvm-strip --strip-unneeded -o /out/vulkan.intel.tremont.so "$F"
  ls -lh /out/vulkan.intel.tremont.so
  sha256sum /out/vulkan.intel.tremont.so > /out/vulkan.intel.tremont.so.sha256
  cat /out/vulkan.intel.tremont.so.sha256
  $TC/llvm-readelf -d /out/vulkan.intel.tremont.so | grep NEEDED
  echo "=== VEX/AVX/BMI count in vulkan.intel.tremont.so ==="
  objdump -d --no-show-raw-insn /out/vulkan.intel.tremont.so | grep -cE "^\s*[0-9a-f]+:\s+(\{vex\}\s+)?(v[a-z0-9]+|shrx|shlx|sarx|rorx|bzhi|mulx|pdep|pext|andn|bextr|blsi|blsr|blsmsk|adcx|adox)\b" || true
  echo "DONE_ANV_TREMONT"
'
