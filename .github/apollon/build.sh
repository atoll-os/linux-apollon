#!/bin/sh
# build.sh OUT DIST: builds the kernel in OUT and puts a release into DIST, as Atoll's
# atoll/device/xiaomi-apollon/device-zip.py takes it. SOURCE (environment) says where the tree is from. The modules are
# signed with a key made for this build: they load only into this kernel.
set -eu
OUT=${1:?usage: build.sh OUT DIST} DIST=${2:?usage: build.sh OUT DIST}
mkdir -p "$OUT" "$DIST"
OUT=$(cd "$OUT" && pwd) DIST=$(cd "$DIST" && pwd)
cp .github/apollon/defconfig "$OUT/.config"
# LOCALVERSION set, though empty: no "+" at the end of the version
k() { LOCALVERSION='' make -s O="$OUT" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j"${JOBS:-$(nproc)}" "$@"; }
k olddefconfig
k Image qcom/sm8250-xiaomi-apollon.dtb modules
rm -rf "$OUT/mods"
k INSTALL_MOD_PATH="$OUT/mods" INSTALL_MOD_STRIP=1 modules_install
V=$(cat "$OUT/include/config/kernel.release")
rm -f "$OUT/mods/lib/modules/$V/build"
cp "$OUT/arch/arm64/boot/Image" "$OUT/arch/arm64/boot/dts/qcom/sm8250-xiaomi-apollon.dtb" "$DIST/"
cp "$OUT/.config" "$DIST/config-$V"
printf '%s\n' "${SOURCE:-$(git rev-parse HEAD)}" > "$DIST/SOURCE"
tar -C "$OUT/mods/lib/modules" --sort=name --owner=0 --group=0 -czf "$DIST/modules-$V.tar.gz" "$V"
cd "$DIST"
sha256sum Image ./*.dtb config-* SOURCE modules-*.tar.gz | sed 's| \./| |' > SHA256SUMS
