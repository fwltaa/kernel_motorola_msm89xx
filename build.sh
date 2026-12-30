#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0

set -euo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

DEFCONFIG="vendor/sanders_defconfig"
JOBS="${JOBS:-$(nproc --all)}"

OUT_DIR="${OUT_DIR:-$ROOT_DIR/out}"
BOOT_DIR="$OUT_DIR/arch/arm64/boot"
DTB_DIR="$BOOT_DIR/dts/vendor/qcom"
KERNEL_IMG="$BOOT_DIR/Image.gz"
QCDT_IMG="$OUT_DIR/dt.img"

TC_REPO="${TC_REPO:-https://gitlab.com/crdroidandroid/android_prebuilts_clang_host_linux-x86_clang-r596125.git}"
TC_REF="${TC_REF:-16.0}"
TC_DIR="${TC_DIR:-$ROOT_DIR/tc/clang-r596125}"
GCC_ARM32="${GCC_ARM32:-arm-linux-gnueabi-}"

DTBTOOL_REPO="${DTBTOOL_REPO:-https://github.com/LineageOS/android_system_tools_dtbtool.git}"
DTBTOOL_REF="${DTBTOOL_REF:-lineage-18.1}"
DTBTOOL_DIR="$OUT_DIR/host/dtbtool"
DTBTOOL_BIN="$OUT_DIR/host/dtbToolLineage"

AK3_REPO="${AK3_REPO:-https://github.com/Sanders-Revived/AnyKernel3.git}"
AK3_BRANCH="${AK3_BRANCH:-sanders}"
AK3_SUPPORTED_VERSIONS="${AK3_SUPPORTED_VERSIONS:-17}"

die() {
    printf '[!] %s\n' "$*" >&2
    exit 1
}

kernel_make() {
    make -j"$JOBS" O="$OUT_DIR" ARCH=arm64 LLVM=1 LLVM_IAS=1 CC=clang \
        CROSS_COMPILE=aarch64-linux-gnu- \
        CROSS_COMPILE_ARM32="$GCC_ARM32" \
        CROSS_COMPILE_COMPAT="$GCC_ARM32" \
        CLANG_TRIPLE=aarch64-linux-gnu- "$@"
}

if [[ ! -x "$TC_DIR/bin/clang" ]]; then
    git clone --depth=1 --single-branch --branch "$TC_REF" "$TC_REPO" "$TC_DIR"
fi
export PATH="$TC_DIR/bin:$PATH"

VARIANT=""
[[ ! -e drivers/kernelsu ]] || VARIANT="-ksu"

mkdir -p "$OUT_DIR/host"
kernel_make "$DEFCONFIG"
if [[ -n "$VARIANT" ]]; then
    grep -q '^CONFIG_KSU=y' "$OUT_DIR/.config" || die "CONFIG_KSU is not enabled"
fi
kernel_make Image.gz dtbs
[[ -s "$KERNEL_IMG" ]] || die "Image.gz was not generated"

if [[ ! -f "$DTBTOOL_DIR/dtbtool.c" ]]; then
    git clone --depth=1 --single-branch --branch "$DTBTOOL_REF" \
        "$DTBTOOL_REPO" "$DTBTOOL_DIR"
fi
"${HOSTCC:-cc}" -O2 -o "$DTBTOOL_BIN" "$DTBTOOL_DIR/dtbtool.c"

stage="$OUT_DIR/sanders-dtbs"
rm -rf "$stage"
mkdir -p "$stage"
cp "$DTB_DIR"/msm8953-sanders-p[1-4].dtb "$stage/"
"$DTBTOOL_BIN" --force-v2 --page-size 2048 \
    --dtc-path "$OUT_DIR/scripts/dtc/" \
    --output-file "$QCDT_IMG" "$stage/"
[[ "$(head -c 4 "$QCDT_IMG")" == QCDT ]] || die "Invalid QCDT"

ak3="$OUT_DIR/AnyKernel3"
release="$(cat "$OUT_DIR/include/config/kernel.release")"
zip_path="$OUT_DIR/$release-sanders$VARIANT-$(date +%Y%m%d-%H%M)-$(git rev-parse --short=8 HEAD).zip"
rm -rf "$ak3"
git clone --depth=1 --quiet --single-branch --branch "$AK3_BRANCH" "$AK3_REPO" "$ak3"
sed -i "s|^supported\.versions=.*|supported.versions=$AK3_SUPPORTED_VERSIONS|" "$ak3/anykernel.sh"
cp "$KERNEL_IMG" "$ak3/Image.gz"
cp "$QCDT_IMG" "$ak3/dt"
(cd "$ak3" && zip -qr9 "$zip_path" . -x './.git/*' './README.md' './*placeholder*')
rm -rf "$ak3"

printf '[+] %s\n' "$zip_path" "$KERNEL_IMG" "$QCDT_IMG"
