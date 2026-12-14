# Building and running TSNC on Linux

The SDK was written for Windows (Direct3D 12, MSVC). The Linux port keeps the same sources and
GPU code paths and swaps in Linux equivalents underneath:

| Windows | Linux |
|---|---|
| Direct3D 12 runtime | [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) v3.2 (D3D12 on top of Vulkan), built as a native library |
| DXGI adapter enumeration | Vulkan physical-device enumeration (`platform/linux/tsnc_dxgi_shim.cpp`) |
| `dxc.exe` 1.10.2611 | DXC 1.10.2611 Linux release |
| `ispc.exe` 1.31.0 | ISPC 1.31.0 Linux release |
| MSVC secure CRT (`sprintf_s`, `fopen_s`, ...) | `platform/linux/tsnc_posix_compat.h` (force-included) |
| Win32 console logger, threads, events, timers | POSIX equivalents (`tsnc_cli_logger_posix.cpp`, pthreads, `clock_gettime`) |

`tsnc_encoder` (GPU training), `tsnc_decoder` (CPU and GPU backends) and `tsnc_dump` are built,
along with the unit tests. `tsnc_editor` and `examples/hello_tsnc` are Win32 GUI applications and
are not built on Linux.

## Requirements

* x86-64 CPU with AVX2.
* Ubuntu 22.04 / 24.04 or Debian 12 (other distributions work if you install the equivalent
  packages listed in `scripts/linux/setup_deps.sh`).
* For compression (`tsnc_encoder`): a GPU with a Vulkan 1.3 driver. NVIDIA (T4, L4, A10, A100, ...)
  is the tested target. The shaders use 16-bit types (Shader Model 6.6 with
  `-enable-16bit-types`), which these GPUs support.
* About 3 GB of free disk space for the toolchain and build.

Decoding with the CPU backend (`tsnc_decoder --backend cpu`) and `tsnc_dump` need no GPU.

## Quick start

```bash
GIT_LFS_SKIP_SMUDGE=1 git clone -b linux-port https://github.com/edengilbertus/tsnc && cd tsnc
git lfs pull --include="tests/data/*"
git submodule update --init --recursive
scripts/linux/setup_deps.sh      # packages, CMake, DXC, ISPC, vkd3d-proton, Vulkan ICD (≈8 min)
scripts/linux/build.sh           # Release build into _build/bin
source scripts/linux/env.sh      # PATH / LD_LIBRARY_PATH for the tools

tsnc_encoder --gpu-list
tsnc_encoder -I albedo.png -I normal.png -O material.tsnc -Q medium
tsnc_decoder material.tsnc --output decoded            # CPU backend (default)
tsnc_decoder material.tsnc --output decoded --backend gpu
```

`tsnc_decoder` takes the input file as its first argument, before any options.

The large Windows binaries in the repository (`external/ispc/bin/ispc.exe`, DXC and Agility DLLs)
are stored with Git LFS and are not needed on Linux. To skip downloading them, clone with
`GIT_LFS_SKIP_SMUDGE=1` and fetch only the test data:

```bash
GIT_LFS_SKIP_SMUDGE=1 git clone https://github.com/intel/tsnc
cd tsnc && git lfs pull --include="tests/data/*"
```

## Running the tests

```bash
source scripts/linux/env.sh
cd _build
ctest -L Unit --output-on-failure
```

Tests that create a D3D12 device (`tsnc_compress_test`, `tsnc_encoder_bmp_rgb_channels`) need a
working Vulkan GPU driver.

## Google Colab

Use a GPU runtime (T4 or better). In a notebook cell:

```bash
!GIT_LFS_SKIP_SMUDGE=1 git clone -b linux-port https://github.com/edengilbertus/tsnc /content/tsnc
!cd /content/tsnc && git lfs pull --include="tests/data/*" && git submodule update --init --recursive
!cd /content/tsnc && scripts/linux/setup_deps.sh && scripts/linux/build.sh
```

Then run each tool with the environment loaded (each `!` line is a fresh shell):

```bash
!cd /content/tsnc && source scripts/linux/env.sh && tsnc_encoder --gpu-list
```

On a Colab T4, compressing a 256x256 albedo + normal pair with the `medium` preset (10,000
training steps) takes about 13 minutes.

Colab containers ship the NVIDIA kernel driver and libraries but register no Vulkan driver.
`setup_deps.sh` registers one at `/usr/share/vulkan/icd.d/nvidia_icd.json`, pointing at
`libEGL_nvidia.so.0`. On a headless container (no X server, no `/dev/nvidia-modeset`) the usual
`libGLX_nvidia.so.0` entry point fails to create a Vulkan instance. Check with
`vulkaninfo --summary`: the T4 must be listed, not only `llvmpipe`.

Colab may reclaim a runtime whose notebook kernel looks idle. Run long jobs from a notebook cell
(or `colab exec`) rather than a detached shell.

Colab output is not a terminal, so the tools print plain `[ok] ...` lines rather than spinners.

## GPU VPS

Any Ubuntu 22.04/24.04 instance with an NVIDIA GPU works (for example AWS g4dn/g5/g6, GCP
g2/n1+T4, Lambda, RunPod, Vast.ai). Install the NVIDIA driver from the distribution, which
includes the Vulkan ICD:

```bash
sudo ubuntu-drivers install     # or: sudo apt install nvidia-driver-550
sudo reboot
vulkaninfo --summary            # should list the NVIDIA GPU
```

Then follow the quick start. In Docker, use the NVIDIA Container Toolkit with
`NVIDIA_DRIVER_CAPABILITIES=compute,utility,graphics`. Without `graphics`, the Vulkan driver is
not mounted into the container.

## Environment variables

| Variable | Effect |
|---|---|
| `TSNC_ALLOW_SOFTWARE_ADAPTERS=1` | List and use CPU Vulkan drivers (Mesa lavapipe). Very slow; only for testing without a GPU. |
| `VKD3D_DEBUG` | vkd3d-proton log level: `none`, `err` (default from `env.sh`), `warn`, `fixme`, `info`, `trace`. |
| `VKD3D_SHADER_CACHE_PATH` | vkd3d-proton pipeline cache location (default `~/.cache/tsnc-vkd3d`). |

`--gpu` / `--gpu-list` work as on Windows. `gpu-N` is the N-th Vulkan physical device that
vkd3d-proton can create a D3D12 device on.

## Implementation notes

* **Struct-returning COM methods.** vkd3d-proton implements methods such as
  `ID3D12DescriptorHeap::GetGPUDescriptorHandleForHeapStart` with the MSVC convention (the
  result is written through a hidden pointer). `platform/linux/include/d3d12.h` defines
  `WIDL_EXPLICIT_AGGREGATE_RETURNS` so that the widl-generated C++ wrappers match that
  convention. `setup_deps.sh` fails if the installed widl is too old to generate the wrappers.
* **Fence waits.** On Linux, `SetEventOnCompletion` is called with a NULL event, which makes
  vkd3d-proton block until the fence completes (the documented D3D12 behaviour). This replaces
  `CreateEvent` and `WaitForSingleObject`.
* **Debug names.** `ID3D12Object::SetName` takes UTF-16 strings and `wchar_t` is 32-bit on Linux,
  so resource debug names are compiled out (`TSNC_D3D12_SET_NAME`).
* **DXIL signing.** vkd3d-proton does not require signed DXIL, so the Linux DXC output is used
  as-is.
* **Upload heaps.** `D3D12_SDK_VERSION` is not defined by the vkd3d-proton headers, so the
  compressor uses `D3D12_HEAP_TYPE_UPLOAD` rather than `D3D12_HEAP_TYPE_GPU_UPLOAD`. This is the
  same path as builds against older Windows SDKs.
