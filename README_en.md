[中文](./README.md) [English](./README_en.md)

# pymatio

Fast, compact MAT file reader/writer supporting MAT4/MAT5/MAT7.3 formats within a 1.5MiB binary, offering both lazy I/O and SciPy-style interfaces. Eliminates dependency on bulky scipy and h5py, and runs faster. Based on Python binding for matio.

## Installation

```bash
uv add pymatio

# or use pip
pip install pymatio
```

## Example

### SciPy-style Interface

```python
import numpy as np
import pymatio as pm

pm.savemat('file.mat', {'a': np.arange(6).reshape(2, 3), 's': 'hello'}, format='7.3', do_compression=True)
print(pm.whosmat('file.mat'))
print(pm.loadmat('file.mat'))
```

### Lazy I/O Interface

```python
import numpy as np
import pymatio as pm

# Streaming write, append, and delete
with pm.open('data.mat', mode='w', version='7.3', do_compression=True) as f:
    f['arr'] = np.arange(2 * 1000 * 100, dtype=np.float64).reshape(2, 1000, 100)
    f['meta'] = {'n': 10.0, 'name': 'demo'}
    f['labels'] = np.array(['a', 'b', 'c'], dtype=object)

with pm.open('data.mat', mode='a') as f:
    f['extra'] = 42.0
    del f['extra']

# On-demand loading
with pm.open('data.mat', mode='r', load='lazy') as f:
    print(f.version, list(f.keys()))     # '7.3' ['arr', 'labels', 'meta']
    n = int(f['meta']['n'])              # 1x1 scalar unpacked directly to float
    part = f['arr'][:, :n, :5]           # HDF5 on-demand slice returning ndarray
    first_label = f['labels'][0]         # dereferences only element 0
    full_arr = np.asarray(f['arr'])      # materializes automatically via __array__
```

## Benchmarks

Measured on Linux x86_64 (Python 3.13, `scipy 1.16.3`, `mat73 0.65`), median of repeated single-threaded warm runs:

### MAT5 (vs `scipy.io`)

| Workload | `pymatio` | `scipy.io` | Speedup |
|---|---:|---:|---:|
| `scipy.io.matlab` test suite (103 files) | **1.10 ms** | 5.56 ms | **5.0x faster** |
| 32 MiB `float64` array — compressed write | **401.0 ms** | 747.1 ms | **1.9x faster** |
| 32 MiB `float64` array — compressed read | **81.2 ms** | 84.5 ms | **1.04x** |
| 32 MiB `float64` array — uncompressed read | **6.0 ms** | 7.4 ms | **1.22x faster** |

### MAT7.3 (vs `mat73`)

| Workload | `pymatio` | `mat73` | Speedup |
|---|---:|---:|---:|
| `mat73` test suite (12 files) | **2.03 ms** | 19.85 ms | **9.8x faster** |
| 32 MiB `float64` array — compressed read | **95.8 ms** | 115.6 ms | **1.21x faster** |
| 32 MiB `float64` array — uncompressed read | **6.0 ms** | 7.1 ms | **1.19x faster** |

### GIL and Parallelism

MAT4 and MAT5 I/O release the GIL in the C layer and are lock-free, scaling linearly with thread count. MAT7.3 relies on HDF5's internal global state (lock) and cannot scale with thread count; use multiprocessing for parallel acceleration.

All code works properly on free-threaded Python builds.

## For developers

### Standard build process

```bash
git clone https://github.com/myuanz/pymatio && cd pymatio
uv sync --dev --no-install-project
# or use cmake
cmake -S . -B build -G Ninja
cmake --build build

# for test data
git submodule update --init --recursive
```

Basic dependencies such as zlib and hdf5 will be automatically downloaded and built without requiring system pre-installation.

### Windows toolchain

Windows usually doesn't come with a built-in build toolchain. You can refer to [this page](https://learn.microsoft.com/en-us/windows/dev-environment/rust/setup#install-visual-studio-recommended-or-the-microsoft-c-build-tools) to download the `Microsoft C++ Build Tools`. Follow the image examples to build the recommended toolchain and click install. Completing this step is sufficient; you don't need to install Rust afterwards.

## Roadmap

- [x] Package as a whl file
- [x] Add basic tests for successful builds
- [x] Add cibuildwheel packaging for whl
- [x] Github Action
- [x] Automatically handle virtual environments when compiling extensions
- [x] Complete loadmat
- [x] Complete savemat
- [x] Free-threaded whl
- [x] Import tests from scio
- [x] Import tests from mat73
- [x] Import tests from matio
- [x] Add types
- [x] Lazy interface
- [ ] Release 1.0 after running in real-world projects for three years

## Background

There has never been a one-stop library for reading mat files in Python. mat5 always relies on scipy.io, mat7.3 always depends on h5py, and reading mat files directly with h5py requires a lot of manual conversion. There is a mat73 library, but its core logic is written in pure Python, which is very slow.

Coincidentally, there is a library in C called [matio](https://github.com/tbeu/matio), so I wanted to create a binding using nanobind.
