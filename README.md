# Texture Set Neural Compression (TSNC) SDK

# Development
## Setting up environment (Windows)
- Visual Studio 2022 with the following packages from the installer options:
  - Workloads
    - **Desktop Development for C++**
  - Individual Components
    - SDKs, libraries, and frameworks
      - **Windows 11 SDK (10.0.22621.0) for Desktop C++ x86 and x64**
- CMake 4.0+
- Latest GPU drivers with Shader Model 6.10 support

## Building
```bash
# Clone
git clone https://github.com/intel/tsnc
cd ./tsnc
git submodule update --init --recursive
# Generate and build
cmake -B _build
cmake --build _build --config Release --parallel
```

## Building on Linux
See [docs/linux.md](./docs/linux.md). In short:
```bash
scripts/linux/setup_deps.sh && scripts/linux/build.sh
```

## Running tests
```bash
cd ./_build
# Run unit tests
ctest -C Release -L Unit
```

# Documentation
The SDK has extensive documentation which you can find in the [docs](./docs) folder.

# Known issues
- There is currently an issue which produces lower texture set quality when training on AMD GPU hardware.
