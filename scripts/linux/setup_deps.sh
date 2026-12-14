#!/usr/bin/env bash
# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT
#
# Installs everything needed to build and run the TSNC SDK on Linux (Ubuntu 22.04 / 24.04,
# Debian 12, Google Colab):
#
#   * system packages: compiler, Ninja, Meson, glslang, widl (from wine tools), Vulkan loader
#   * CMake >= 4.0 (Kitware binary release, since distro packages are older)
#   * DXC v1.10.2611 and ISPC v1.31.0 Linux releases   -> external/linux/{dxc,ispc}
#     (the same versions as the Windows binaries checked into external/)
#   * vkd3d-proton v3.2 built as a native Linux library -> external/linux/vkd3d-proton
#     (provides Direct3D 12 on top of Vulkan)
#   * a Vulkan ICD for NVIDIA GPUs when the driver is present but not registered (Colab)
#
# Re-running is safe: completed steps are skipped.
#
# Usage: scripts/linux/setup_deps.sh [--no-apt]

set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
DEPS_DIR="${REPO_ROOT}/external/linux"
WORK_DIR="${DEPS_DIR}/_work"

DXC_VERSION="v1.10.2611"
DXC_URL="https://github.com/microsoft/DirectXShaderCompiler/releases/download/${DXC_VERSION}/linux_dxc_2026_11_25.x86_x64.tar.gz"
ISPC_VERSION="v1.31.0"
ISPC_URL="https://github.com/ispc/ispc/releases/download/${ISPC_VERSION}/ispc-${ISPC_VERSION}-linux.tar.gz"
VKD3D_PROTON_VERSION="v3.2"
VKD3D_PROTON_REPO="https://github.com/HansKristian-Work/vkd3d-proton.git"

RUN_APT=1
for argument in "$@"; do
    case "${argument}" in
    --no-apt) RUN_APT=0 ;;
    -h | --help)
        sed -n '2,21p' "$0"
        exit 0
        ;;
    *)
        echo "Unknown argument: ${argument}" >&2
        exit 2
        ;;
    esac
done

log() { printf '\n\033[1;34m==> %s\033[0m\n' "$*"; }
warn() { printf '\033[1;33mwarning:\033[0m %s\n' "$*" >&2; }
die() {
    printf '\033[1;31merror:\033[0m %s\n' "$*" >&2
    exit 1
}

if [[ "$(uname -s)" != "Linux" ]]; then
    die "This script is for Linux."
fi
if [[ "$(uname -m)" != "x86_64" ]]; then
    die "Only x86_64 is supported (the ISPC kernels target AVX2)."
fi
if ! grep -qw avx2 /proc/cpuinfo; then
    die "This CPU does not support AVX2, which the ISPC kernels require."
fi

SUDO=""
if [[ "$(id -u)" -ne 0 ]]; then
    if command -v sudo >/dev/null 2>&1; then
        SUDO="sudo"
    else
        RUN_APT=0
        warn "Not root and sudo is unavailable; skipping apt. Install the packages listed in docs/linux.md manually."
    fi
fi

# Runs a command as root, keeping the environment (DEBIAN_FRONTEND, NEEDRESTART_*).
as_root() {
    if [[ -n "${SUDO}" ]]; then
        sudo -E "$@"
    else
        "$@"
    fi
}

mkdir -p "${DEPS_DIR}" "${WORK_DIR}"

# Parallel jobs for the vkd3d-proton build (lower it on small or shared machines).
JOBS="${TSNC_JOBS:-$(nproc)}"

# --------------------------------------------------------------------------------------------------
# System packages
# --------------------------------------------------------------------------------------------------
if [[ "${RUN_APT}" -eq 1 ]]; then
    log "Installing system packages"
    export DEBIAN_FRONTEND=noninteractive
    # Never let needrestart restart running services after the install (list only).
    export NEEDRESTART_SUSPEND=1 NEEDRESTART_MODE=l
    as_root apt-get update -y
    as_root apt-get install -y --no-install-recommends \
        build-essential git git-lfs curl ca-certificates xz-utils pkg-config \
        python3 ninja-build meson glslang-tools \
        libvulkan-dev libvulkan1 vulkan-tools mesa-vulkan-drivers

    # widl (the Wine IDL compiler) generates vkd3d-proton's D3D12 headers. Debian/Ubuntu ship it
    # as widl-stable in wine64-tools; package names vary between releases.
    if ! command -v widl >/dev/null 2>&1 && ! command -v widl-stable >/dev/null 2>&1; then
        as_root apt-get install -y --no-install-recommends wine64-tools ||
            as_root apt-get install -y --no-install-recommends wine-tools ||
            as_root apt-get install -y --no-install-recommends libwine-dev || true
    fi
fi

WIDL=""
for candidate in widl widl-stable /usr/lib/wine/widl /usr/lib/x86_64-linux-gnu/wine/bin/widl; do
    if command -v "${candidate}" >/dev/null 2>&1; then
        WIDL="$(command -v "${candidate}")"
        break
    fi
done
[[ -n "${WIDL}" ]] || die "widl not found. Install the 'wine64-tools' package (provides widl-stable)."
echo "widl: ${WIDL}"

# --------------------------------------------------------------------------------------------------
# CMake >= 4.0 (Kitware's official binary, local to the repo; distro packages are older)
# --------------------------------------------------------------------------------------------------
version_ge() { [[ "$(printf '%s\n%s\n' "$2" "$1" | sort -V | head -n1)" == "$2" ]]; }

CMAKE_VERSION="4.5.1"
if [[ -x "${DEPS_DIR}/cmake/bin/cmake" ]]; then
    export PATH="${DEPS_DIR}/cmake/bin:${PATH}"
fi
CMAKE_BIN="$(command -v cmake || true)"
if [[ -z "${CMAKE_BIN}" ]] || ! version_ge "$("${CMAKE_BIN}" --version | head -n1 | awk '{print $3}')" "4.0.0"; then
    log "Downloading CMake ${CMAKE_VERSION} into ${DEPS_DIR}/cmake"
    rm -rf "${DEPS_DIR}/cmake"
    mkdir -p "${DEPS_DIR}/cmake"
    curl -fL --retry 3 -o "${WORK_DIR}/cmake.tar.gz" \
        "https://github.com/Kitware/CMake/releases/download/v${CMAKE_VERSION}/cmake-${CMAKE_VERSION}-linux-x86_64.tar.gz"
    tar -xzf "${WORK_DIR}/cmake.tar.gz" -C "${DEPS_DIR}/cmake" --strip-components=1
    export PATH="${DEPS_DIR}/cmake/bin:${PATH}"
fi
cmake --version | head -n1

# --------------------------------------------------------------------------------------------------
# DXC (Linux release of the same version as external/dxc)
# --------------------------------------------------------------------------------------------------
if [[ ! -x "${DEPS_DIR}/dxc/bin/dxc" ]]; then
    log "Downloading DXC ${DXC_VERSION}"
    rm -rf "${DEPS_DIR}/dxc" "${WORK_DIR}/dxc"
    mkdir -p "${WORK_DIR}/dxc" "${DEPS_DIR}/dxc"
    curl -fL --retry 3 -o "${WORK_DIR}/dxc.tar.gz" "${DXC_URL}"
    tar -xzf "${WORK_DIR}/dxc.tar.gz" -C "${WORK_DIR}/dxc"
    DXC_FOUND="$(find "${WORK_DIR}/dxc" -type f -name dxc -path '*/bin/*' | head -n1)"
    [[ -n "${DXC_FOUND}" ]] || die "dxc binary not found in ${DXC_URL}"
    cp -a "$(dirname "$(dirname "${DXC_FOUND}")")/." "${DEPS_DIR}/dxc/"
    chmod +x "${DEPS_DIR}/dxc/bin/"*
fi
# libdxcompiler.so / libdxil.so sit in lib/ next to bin/.
export LD_LIBRARY_PATH="${DEPS_DIR}/dxc/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"
"${DEPS_DIR}/dxc/bin/dxc" --version || die "DXC does not run"

# --------------------------------------------------------------------------------------------------
# ISPC (Linux release of the same version as external/ispc)
# --------------------------------------------------------------------------------------------------
if [[ ! -x "${DEPS_DIR}/ispc/bin/ispc" ]]; then
    log "Downloading ISPC ${ISPC_VERSION}"
    rm -rf "${DEPS_DIR}/ispc" "${WORK_DIR}/ispc"
    mkdir -p "${WORK_DIR}/ispc" "${DEPS_DIR}/ispc"
    curl -fL --retry 3 -o "${WORK_DIR}/ispc.tar.gz" "${ISPC_URL}"
    tar -xzf "${WORK_DIR}/ispc.tar.gz" -C "${WORK_DIR}/ispc"
    ISPC_FOUND="$(find "${WORK_DIR}/ispc" -type f -name ispc -path '*/bin/*' | head -n1)"
    [[ -n "${ISPC_FOUND}" ]] || die "ispc binary not found in ${ISPC_URL}"
    cp -a "$(dirname "$(dirname "${ISPC_FOUND}")")/." "${DEPS_DIR}/ispc/"
fi
"${DEPS_DIR}/ispc/bin/ispc" --version || die "ISPC does not run"

# --------------------------------------------------------------------------------------------------
# vkd3d-proton (native Linux build)
# --------------------------------------------------------------------------------------------------
VKD3D_PREFIX="${DEPS_DIR}/vkd3d-proton"
if [[ ! -f "${VKD3D_PREFIX}/lib/libvkd3d-proton-d3d12.so" ]]; then
    log "Building vkd3d-proton ${VKD3D_PROTON_VERSION} (native)"
    VKD3D_SOURCE="${WORK_DIR}/vkd3d-proton"
    if [[ ! -d "${VKD3D_SOURCE}/.git" ]]; then
        rm -rf "${VKD3D_SOURCE}"
        git clone --depth 1 --branch "${VKD3D_PROTON_VERSION}" --recurse-submodules --shallow-submodules \
            "${VKD3D_PROTON_REPO}" "${VKD3D_SOURCE}"
    fi

    # Point meson at whichever widl binary exists.
    cat >"${WORK_DIR}/widl-native.txt" <<EOF
[binaries]
widl = '${WIDL}'
EOF

    rm -rf "${VKD3D_SOURCE}/build.native"
    meson setup "${VKD3D_SOURCE}/build.native" "${VKD3D_SOURCE}" \
        --native-file "${WORK_DIR}/widl-native.txt" \
        --buildtype release \
        --prefix "${VKD3D_PREFIX}" \
        --libdir lib \
        -Denable_tests=false \
        -Denable_extras=false
    ninja -j "${JOBS}" -C "${VKD3D_SOURCE}/build.native"
    ninja -j "${JOBS}" -C "${VKD3D_SOURCE}/build.native" install
fi

[[ -f "${VKD3D_PREFIX}/include/vkd3d-proton/vkd3d_d3d12.h" ]] || die "vkd3d-proton headers were not installed"
[[ -f "${VKD3D_PREFIX}/lib/libvkd3d-proton-d3d12core.so" ]] || die "libvkd3d-proton-d3d12core.so was not installed"

# The SDK's C++ code relies on widl's explicit aggregate-return wrappers (see
# platform/linux/include/d3d12.h). Very old widl versions do not emit them.
if ! grep -q "WIDL_EXPLICIT_AGGREGATE_RETURNS" "${VKD3D_PREFIX}/include/vkd3d-proton/vkd3d_d3d12.h"; then
    die "The installed widl is too old: vkd3d_d3d12.h lacks WIDL_EXPLICIT_AGGREGATE_RETURNS. Use widl from Wine >= 6.0."
fi

# --------------------------------------------------------------------------------------------------
# Vulkan driver (NVIDIA ICD registration for containers such as Google Colab)
# --------------------------------------------------------------------------------------------------
log "Checking Vulkan"

# Finds an NVIDIA user-space library by soname in the loader cache or the usual container paths.
find_nvidia_library() {
    local library
    library="$(ldconfig -p 2>/dev/null | awk -v name="$1" '$1 == name {print $NF; exit}')"
    for directory in /usr/lib64-nvidia /usr/lib/x86_64-linux-gnu /usr/lib/nvidia /usr/local/nvidia/lib64; do
        [[ -z "${library}" && -f "${directory}/$1" ]] && library="${directory}/$1"
    done
    echo "${library}"
}

# True if the ICD manifest given in $1 exposes an NVIDIA GPU through Vulkan.
icd_works() {
    VK_ICD_FILENAMES="$1" vulkaninfo --summary 2>/dev/null | grep -q "vendorID *= 0x10de"
}

write_icd_manifest() {
    cat >"$2" <<EOF
{
    "file_format_version" : "1.0.0",
    "ICD": {
        "library_path": "$1",
        "api_version" : "1.3.0"
    }
}
EOF
}

if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi >/dev/null 2>&1; then
    if vulkaninfo --summary 2>/dev/null | grep -q "vendorID *= 0x10de"; then
        echo "NVIDIA Vulkan driver is already working."
    else
        if [[ -z "$(find_nvidia_library libGLX_nvidia.so.0)$(find_nvidia_library libEGL_nvidia.so.0)" && "${RUN_APT}" -eq 1 ]]; then
            # The user-space GL/Vulkan driver must match the kernel driver exactly.
            DRIVER_VERSION="$(nvidia-smi --query-gpu=driver_version --format=csv,noheader | head -n1 | tr -d ' ')"
            DRIVER_BRANCH="${DRIVER_VERSION%%.*}"
            warn "NVIDIA driver ${DRIVER_VERSION} has no Vulkan driver libraries; trying libnvidia-gl-${DRIVER_BRANCH}"
            as_root apt-get install -y --no-install-recommends "libnvidia-gl-${DRIVER_BRANCH}=${DRIVER_VERSION}*" 2>/dev/null ||
                as_root apt-get install -y --no-install-recommends "libnvidia-gl-${DRIVER_BRANCH}-server=${DRIVER_VERSION}*" 2>/dev/null ||
                warn "No libnvidia-gl package matches driver ${DRIVER_VERSION} exactly."
        fi

        # Headless containers (Google Colab) have no X server and no /dev/nvidia-modeset, where
        # the GLX entry point fails to create an instance; the EGL one works. Try EGL first.
        REGISTERED=""
        for soname in libEGL_nvidia.so.0 libGLX_nvidia.so.0; do
            library="$(find_nvidia_library "${soname}")"
            [[ -n "${library}" ]] || continue
            write_icd_manifest "${library}" "${WORK_DIR}/nvidia_icd.json"
            if icd_works "${WORK_DIR}/nvidia_icd.json"; then
                as_root mkdir -p /usr/share/vulkan/icd.d
                as_root cp "${WORK_DIR}/nvidia_icd.json" /usr/share/vulkan/icd.d/nvidia_icd.json
                echo "Registered NVIDIA Vulkan ICD: ${library}"
                REGISTERED="${library}"
                break
            fi
        done
        [[ -n "${REGISTERED}" ]] || warn "Could not get the NVIDIA Vulkan driver working. Only software Vulkan will be available."
    fi
fi

if command -v vulkaninfo >/dev/null 2>&1; then
    vulkaninfo --summary 2>/dev/null | sed -n '/^Devices:/,$p' || warn "vulkaninfo failed: no working Vulkan driver"
fi

rm -rf "${WORK_DIR}/dxc" "${WORK_DIR}/ispc" "${WORK_DIR}/"*.tar.gz

log "Dependencies are ready in ${DEPS_DIR}"
echo "Next: scripts/linux/build.sh"
