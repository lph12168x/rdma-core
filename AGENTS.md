# AGENTS.md

## Cursor Cloud specific instructions

### What this repo is

**rdma-core** is the Linux userspace stack for RDMA (libibverbs, librdmacm, provider plugins, pyverbs tests, and diagnostic tools). There is no web server or `package.json`; development is **CMake + Ninja** via `build.sh`.

### First-time system dependencies (Ubuntu/Debian)

```sh
sudo apt-get install -y build-essential cmake gcc libudev-dev libnl-3-dev \
  libnl-route-3-dev ninja-build pkg-config valgrind python3-dev cython3 \
  python3-docutils pandoc iproute2 git
```

See `README.md` for Fedora/openSUSE equivalents.

### Build

```sh
bash build.sh
```

Artifacts land in `build/bin/` (tools, tests) and `build/lib/` (shared libraries). The default `-DIN_PLACE=1` build is meant to run from `build/` without installing.

### Running built binaries

Set the library path when invoking tools from `build/bin/`:

```sh
export LD_LIBRARY_PATH=/workspace/build/lib
export PYTHONPATH=/workspace/build/python
```

### Tests and validation

| Command | Purpose |
|---------|---------|
| `./build/bin/bitmap_test` | Fast C unit test (no RDMA hardware) |
| `./build/bin/umad_compile_test` | Header/API compile check |
| `PYTHONPATH=build/python ./build/bin/run_tests.py -v` | Full pyverbs suite (needs RDMA device) |
| `python3 buildlib/check-build --src . --cc gcc` (from `build/`) | CI static checks (see caveat below) |

### RDMA runtime caveat (Cloud Agent VMs)

Full RDMA traffic tests require kernel RDMA support (`/dev/infiniband/*`) and a device (hardware or soft-RoCE via `rdma_rxe`/`siw`). Cloud Agent VMs typically **lack RDMA kernel modules and netlink**, so `ibv_devices` returns `Function not implemented` and most pyverbs tests error on device enumeration. **Compile + unit tests still validate the dev environment.**

Soft-RoCE setup on a capable host (requires root + recent `iproute2`):

```sh
sudo modprobe rdma_rxe
sudo rdma link add rxe0 type rxe netdev eth0
./build/bin/ibv_devices
```

### CI parity (optional)

Azure Pipelines uses Docker images via `buildlib/cbuild` (`buildlib/cbuild build-images azp` then `buildlib/cbuild pkg azp`). Docker is not required for local `build.sh` development.

`buildlib/check-build` may fail on newer host GCC (e.g. Ubuntu 24.04) due to C++ header deprecation warnings treated as errors; CI uses pinned compiler versions in custom containers.

### Lint / format

No repo-local ESLint/pre-commit. PR CI runs `buildlib/azp-checkpatch` (kernel-style) on pull requests only.
