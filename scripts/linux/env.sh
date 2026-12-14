# Copyright (C) 2026 Intel Corporation
# SPDX-License-Identifier: MIT
#
# Source this file to put the Linux toolchain and runtime libraries on the path:
#
#   source scripts/linux/env.sh
#
# Optional environment variables honoured by the tools on Linux:
#   TSNC_ALLOW_SOFTWARE_ADAPTERS=1  list/use CPU Vulkan drivers (Mesa lavapipe). Very slow; for
#                                   testing without a GPU only.
#   VKD3D_DEBUG=warn                vkd3d-proton log level (none, err, warn, fixme, info, trace).

_TSNC_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")/../.." && pwd)"
_TSNC_DEPS="${_TSNC_ROOT}/external/linux"

if [[ -d "${_TSNC_DEPS}/cmake/bin" ]]; then
    export PATH="${_TSNC_DEPS}/cmake/bin:${PATH}"
fi
export PATH="${_TSNC_ROOT}/_build/bin:${PATH}"

# DXC shared libraries (build time) and vkd3d-proton (run time; also embedded as an RPATH).
export LD_LIBRARY_PATH="${_TSNC_DEPS}/dxc/lib:${_TSNC_DEPS}/vkd3d-proton/lib${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"

# vkd3d-proton keeps a pipeline cache in the working directory by default; keep it out of the way.
export VKD3D_SHADER_CACHE_PATH="${VKD3D_SHADER_CACHE_PATH:-${HOME}/.cache/tsnc-vkd3d}"
mkdir -p "${VKD3D_SHADER_CACHE_PATH}"
export VKD3D_DEBUG="${VKD3D_DEBUG:-err}"

unset _TSNC_ROOT _TSNC_DEPS
