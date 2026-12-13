#!/bin/sh
# Build Google's BoringSSL (libcrypto.so) from upstream commit e2da59b2d (matching lapis)
# targeting Intel Jasper Lake (-march=tremont): native SSE4.2, AES-NI, PCLMULQDQ, SHA-NI, SSE-GFNI,
# ZERO AVX / AVX2 / VEX / BMI instructions!
set -eu
[ -d /Applications/Docker.app/Contents/Resources/bin ] && PATH="/Applications/Docker.app/Contents/Resources/bin:$PATH"
export PATH

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
REPO_ROOT=${REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)}
OUT=${1:-"$REPO_ROOT/out/boringssl"}
mkdir -p "$OUT"
BORINGSSL_COMMIT=${BORINGSSL_COMMIT:-e2da59b2d9e85f20a87d4b9116bc4a3de3525603}

docker build --platform linux/amd64 -q -t gbos-sslbuild - <<'DOCKERFILE' >/dev/null
FROM --platform=linux/amd64 debian:trixie-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends curl ca-certificates unzip git ninja-build cmake golang-go perl \
    python3 binutils file >/dev/null && rm -rf /var/lib/apt/lists/*
WORKDIR /w
DOCKERFILE

docker volume create gbos-swsr >/dev/null
docker run --rm --platform linux/amd64 -e COMMIT="$BORINGSSL_COMMIT" -v gbos-swsr:/w -v "$OUT":/out gbos-sslbuild sh -ec '
  cd /w
  NDK=/w/android-ndk-r30
  if [ ! -d $NDK ]; then
    curl -fL --retry 5 -o ndk.zip https://dl.google.com/android/repository/android-ndk-r30-linux.zip
    echo "5107f898313790e449e87eee2183d9a20602dee9  ndk.zip" | sha1sum -c -
    unzip -q ndk.zip && rm -f ndk.zip
  fi
  S=/w/boringssl-$COMMIT
  if [ ! -d $S/src ]; then
    [ -d /w/boringssl-upstream ] || git clone -q https://boringssl.googlesource.com/boringssl /w/boringssl-upstream
    git -C /w/boringssl-upstream cat-file -e $COMMIT^{commit} 2>/dev/null || git -C /w/boringssl-upstream fetch -q origin
    mkdir -p $S && git -C /w/boringssl-upstream worktree add -q --detach $S/src $COMMIT
    git -C /w/boringssl-upstream rev-parse $COMMIT > $S/BORINGSSL_REVISION
  fi
  B=/w/boringssl-build-tremont; rm -rf $B; mkdir -p $B
  FLAGS="-march=tremont -mno-avx -mno-avx2 -DOPENSSL_SMALL -DBORINGSSL_ANDROID_SYSTEM"
  ALIASES=""
  for f in _ZN4bssl19CRYPTO_refcount_incEPNS:atomicIjEE _ZN4bssl33CRYPTO_refcount_dec_and_test_zeroEPNS:atomicIjEE; do
    ALIASES="$ALIASES -Wl,--defsym=${f%%:*}t3__16${f#*:}=${f%%:*}t6__ndk16${f#*:}"
  done
  GOV=$(sed -n "s/^go //p" $S/src/go.mod)
  case $GOV in *.*.*) ;; *) GOV=$GOV.0;; esac
  if [ ! -x /w/go$GOV/bin/go ]; then
    curl -fsL --retry 5 -o go.tgz https://go.dev/dl/go$GOV.linux-amd64.tar.gz
    mkdir -p /w/go$GOV && tar -xzf go.tgz -C /w/go$GOV --strip-components=1 && rm -f go.tgz
  fi
  printf "go %s\nuse %s/src\n" $GOV $S > /w/go.work
  export PATH=/w/go$GOV/bin:$PATH GOPATH=/w/go GOCACHE=/w/go-cache GOWORK=/w/go.work GOTOOLCHAIN=local
  cmake -S $S/src -B $B -G Ninja -DCMAKE_BUILD_TYPE=Release -DGO_EXECUTABLE=/w/go$GOV/bin/go \
    -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake -DANDROID_ABI=x86_64 -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_static -DBUILD_SHARED_LIBS=1 -DFIPS=1 \
    -DCMAKE_C_FLAGS="$FLAGS" -DCMAKE_CXX_FLAGS="$FLAGS" \
    -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-Bsymbolic -Wl,--build-id=sha1 $ALIASES"
  ninja -C $B crypto
  $NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip --strip-debug -o /out/libcrypto.so $B/libcrypto.so
  sha256sum /out/libcrypto.so > /out/libcrypto.so.sha256
  echo "=== ISA CHECK (non-CPUID-guarded check) ==="
  objdump -d --no-show-raw-insn /out/libcrypto.so | grep -cE "^\s*[0-9a-f]+:\s+(v[a-z0-9]+|shrx|shlx|sarx|rorx|bzhi|mulx)" || true
  echo "DONE_BORINGSSL_TREMONT"
'
