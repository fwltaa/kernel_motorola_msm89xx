#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0
# Build the kernel and a flashable zip for the Moto G5s Plus (sanders), which
# takes a QCDT dt.img, or the Motorola One (deen), which takes Image.gz-dtb.
# Adapted from the build.sh of Sanders-Revived/kernel_motorola_msm8953.

set -euo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
cd "$ROOT_DIR"

DEVICE="${DEVICE:-sanders}"

OUT_DIR="${OUT_DIR:-$ROOT_DIR/out}"
BOOT_DIR="$OUT_DIR/arch/arm64/boot"
DTB_DIR="$BOOT_DIR/dts/vendor/qcom"
QCDT_IMG="$OUT_DIR/dt.img"

TC_REPO="${TC_REPO:-https://gitlab.com/crdroidandroid/android_prebuilts_clang_host_linux-x86_clang-r596125.git}"
TC_REF="${TC_REF:-16.0}"
TC_DIR="${TC_DIR:-$ROOT_DIR/tc/clang-r596125}"

DTBTOOL_REPO="${DTBTOOL_REPO:-https://github.com/LineageOS/android_system_tools_dtbtool.git}"
DTBTOOL_REF="${DTBTOOL_REF:-lineage-18.1}"
DTBTOOL_DIR="${DTBTOOL_DIR:-$OUT_DIR/host/dtbtool}"
DTBTOOL_BIN="$OUT_DIR/host/dtbToolLineage"

AK3_REPO="${AK3_REPO:-https://github.com/MSM8953-Revived/AnyKernel3.git}"
AK3_BRANCH="${AK3_BRANCH:-msm8953}"
# This kernel only fits the Android 17 ROM, not the 4.9 based ones.
AK3_SUPPORTED_VERSIONS="${AK3_SUPPORTED_VERSIONS:-17}"

JOBS="${JOBS:-$(nproc --all)}"
CLEAN=0
PACKAGE=1
BAKASU=0
SUSFS=0

die() {
    printf '[!] %s\n' "$*" >&2
    exit 1
}

usage() {
    cat <<EOF
Usage: ./build.sh [sanders|deen] [options]

  sanders       Moto G5s Plus (default)
  deen          Motorola One
  -bakasu       Build with BakaSU
  -susfs        Build with BakaSU and SUSFS
  --clean       Remove the output directory before building
  --no-zip      Stop after Image.gz and dt.img
  --jobs=N      Use N parallel jobs
  -h, --help    Show this help

Useful variables: DEVICE, OUT_DIR, TC_DIR, DTBTOOL_DIR, AK3_SUPPORTED_VERSIONS, JOBS.
EOF
}

for arg in "$@"; do
    case "$arg" in
        sanders|deen) DEVICE="$arg" ;;
        --clean|-c) CLEAN=1 ;;
        --no-zip) PACKAGE=0 ;;
        -bakasu|--bakasu) BAKASU=1 ;;
        -susfs|--susfs) BAKASU=1; SUSFS=1 ;;
        --jobs=*) JOBS="${arg#*=}" ;;
        --help|-h) usage; exit 0 ;;
        *) die "Unknown option: $arg" ;;
    esac
done

case "$DEVICE" in
    sanders) IMAGE=Image.gz ;;
    deen) IMAGE=Image.gz-dtb ;;
    *) die "Unknown device: $DEVICE" ;;
esac
DEFCONFIG="vendor/${DEVICE}_defconfig"
KERNEL_IMG="$BOOT_DIR/$IMAGE"

[[ "$CLEAN" == 0 ]] || rm -rf "$OUT_DIR"

[[ -f KernelSU/kernel/Kconfig ]] || die "Run: git submodule update --init"

CONFIGS=("$DEFCONFIG")
VARIANT=""
if [[ "$BAKASU" == 1 ]]; then
    CONFIGS+=(vendor/bakasu.config)
    VARIANT="-bakasu"
fi
if [[ "$SUSFS" == 1 ]]; then
    CONFIGS+=(vendor/susfs.config)
    VARIANT="-susfs"
fi

if [[ ! -x "$TC_DIR/bin/clang" ]]; then
    [[ ! -e "$TC_DIR" ]] || die "Invalid toolchain directory: $TC_DIR"
    printf '[*] Cloning clang-r596125\n'
    git clone --depth=1 --single-branch --branch "$TC_REF" "$TC_REPO" "$TC_DIR"
fi
export PATH="$TC_DIR/bin:$PATH"

mkdir -p "$OUT_DIR/host"

# The host tools still use the ENGINE API, which OpenSSL 4 removed. Arch keeps
# OpenSSL 3 in a separate prefix.
if [[ -d /usr/lib/openssl-3/pkgconfig ]]; then
    export PKG_CONFIG_PATH="/usr/lib/openssl-3/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
fi

kernel_make() {
    make -j"$JOBS" O="$OUT_DIR" ARCH=arm64 LLVM=1 LLVM_IAS=1 \
        CROSS_COMPILE=aarch64-linux-gnu- \
        CROSS_COMPILE_ARM32=arm-linux-gnueabi- \
        CLANG_TRIPLE=aarch64-linux-gnu- "$@"
}

printf '[*] Building %s with %s jobs\n' "${CONFIGS[*]}" "$JOBS"
kernel_make "${CONFIGS[@]}"
# CONFIG_KSU defaults to y, so turn it off unless a root variant was chosen.
if [[ "$BAKASU" == 0 ]]; then
    scripts/config --file "$OUT_DIR/.config" -d KSU
    kernel_make olddefconfig
fi
kernel_make "$IMAGE" dtbs
[[ -s "$KERNEL_IMG" ]] || die "$IMAGE was not generated"

# deen boots the DTBs appended to the image, so only sanders needs a dt.img.
if [[ "$DEVICE" == sanders ]]; then
    if [[ ! -f "$DTBTOOL_DIR/dtbtool.c" ]]; then
        printf '[*] Cloning dtbToolLineage\n'
        git clone --depth=1 --single-branch --branch "$DTBTOOL_REF" \
            "$DTBTOOL_REPO" "$DTBTOOL_DIR"
    fi
    "${HOSTCC:-cc}" -O2 -o "$DTBTOOL_BIN" "$DTBTOOL_DIR/dtbtool.c"

    # Only the sanders revisions go into the QCDT table.
    stage="$OUT_DIR/sanders-dtbs"
    rm -rf "$stage"
    mkdir -p "$stage"
    for rev in p1 p2 p3 p4; do
        cp "$DTB_DIR/sanders/msm8953-sanders-$rev.dtb" "$stage/"
    done

    printf '[*] Generating dt.img\n'
    "$DTBTOOL_BIN" --force-v2 --page-size 2048 \
        --dtc-path "$OUT_DIR/scripts/dtc/" \
        --output-file "$QCDT_IMG" "$stage/"
    [[ "$(head -c 4 "$QCDT_IMG")" == QCDT ]] || die "Invalid QCDT"
fi

if [[ "$PACKAGE" == 1 ]]; then
    ak3="$OUT_DIR/AnyKernel3"
    commit="$(git rev-parse --short=8 HEAD 2>/dev/null || echo local)"
    zip_path="$OUT_DIR/Umbra-$DEVICE$VARIANT-$(date +%Y%m%d-%H%M)-$commit.zip"

    rm -rf "$ak3"
    git clone --depth=1 --quiet --single-branch --branch "$AK3_BRANCH" \
        "$AK3_REPO" "$ak3"
    # AnyKernel3 only installs on the device named here.
    sed -i "s|^device\.name1=.*|device.name1=${DEVICE}|" "$ak3/anykernel.sh"
    grep -qx "device.name1=$DEVICE" "$ak3/anykernel.sh" || die "Device name not set"
    sed -i "s|^supported\.versions=.*|supported.versions=${AK3_SUPPORTED_VERSIONS}|" \
        "$ak3/anykernel.sh"
    cp "$KERNEL_IMG" "$ak3/$IMAGE"
    [[ "$DEVICE" != sanders ]] || cp "$QCDT_IMG" "$ak3/dt"
    (cd "$ak3" && zip -qr9 "$zip_path" . -x './.git/*' './README.md' './*placeholder*')
    rm -rf "$ak3"
    printf '[+] Package: %s\n' "$zip_path"
fi

printf '[+] Image: %s\n' "$KERNEL_IMG"
[[ "$DEVICE" != sanders ]] || printf '[+] dt.img: %s\n' "$QCDT_IMG"
