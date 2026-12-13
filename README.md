[中文](./README.md) [English](./README_en.md)

# pymatio

快速、紧凑的 mat 文件读写器，以 1.5MiB 二进制完成 MAT4/MAT5/MAT7.3 的读写，同时提供惰性读写接口和 scipy 式接口。摆脱巨大的 scipy 和 h5py 依赖，而且更快。基于 matio 的 Python 绑定。

Fast, compact MAT file reader/writer supporting MAT4/MAT5/MAT7.3 formats within a 1.5MiB binary, offering both lazy I/O and SciPy-style interfaces. Eliminates dependency on bulky scipy and h5py, and runs faster. Based on Python binding for matio.

## 安装

```bash
uv add pymatio

# or use pip
pip install pymatio
```

## 样例

### SciPy 式接口

```python
import numpy as np
import pymatio as pm

pm.savemat('file.mat', {'a': np.arange(6).reshape(2, 3), 's': 'hello'}, format='7.3', do_compression=True)
print(pm.whosmat('file.mat'))
print(pm.loadmat('file.mat'))
```

### 惰性读写接口

```python
import numpy as np
import pymatio as pm

# 流式写入、追加和删除
with pm.open('data.mat', mode='w', version='7.3', do_compression=True) as f:
    f['arr'] = np.arange(2 * 1000 * 100, dtype=np.float64).reshape(2, 1000, 100)
    f['meta'] = {'n': 10.0, 'name': 'demo'}
    f['labels'] = np.array(['a', 'b', 'c'], dtype=object)

with pm.open('data.mat', mode='a') as f:
    f['extra'] = 42.0
    del f['extra']

# 按需加载
with pm.open('data.mat', mode='r', load='lazy') as f:
    print(f.version, list(f.keys()))     # '7.3' ['arr', 'labels', 'meta']
    n = int(f['meta']['n'])              # 1x1 标量直接拆包为 float
    part = f['arr'][:, :n, :5]           # HDF5 按需切片，返回 ndarray
    first_label = f['labels'][0]         # 仅解引用第 0 个 cell 元素
    full_arr = np.asarray(f['arr'])      # 支持 __array__ 协议自动物化
```

## 性能对比

在 Linux x86_64（Python 3.13、`scipy 1.16.3`、`mat73 0.65`）下，预热后单线程多轮运行取中位数：

### MAT5（对比 `scipy.io`）

| 测试场景 | `pymatio` | `scipy.io` | 相对速度 |
|---|---:|---:|---:|
| `scipy.io.matlab` 测试集全量读取（103 个文件） | **1.10 ms** | 5.56 ms | 5.0x  |
| 32 MiB `float64` 数组 — 压缩写入 | **401.0 ms** | 747.1 ms | 1.9x  |
| 32 MiB `float64` 数组 — 压缩读取 | **81.2 ms** | 84.5 ms | 1.04x |
| 32 MiB `float64` 数组 — 未压缩读取 | **6.0 ms** | 7.4 ms | 1.22x  |

### MAT7.3（对比 `mat73`）

| 测试场景 | `pymatio` | `mat73` | 相对速度 |
|---|---:|---:|---:|
| `mat73` 测试集全量读取（12 个文件） | **2.03 ms** | 19.85 ms | 9.8x  |
| 32 MiB `float64` 数组 — 压缩读取 | **95.8 ms** | 115.6 ms | 1.21x  |
| 32 MiB `float64` 数组 — 未压缩读取 | **6.0 ms** | 7.1 ms | 1.19x  |

### GIL 与并行

MAT4、MAT5 读写在 C 层释放 GIL 且无锁，可随线程数线性提速，MAT7.3 依赖 HDF5 自有的全局状态(锁)无法随线程量加速，如需并行加速应使用多进程. 

所有代码均可在自由线程版本正常运行. 

## 开发

### 常规构建流程

```bash
git clone https://github.com/myuanz/pymatio && cd pymatio
uv sync --dev --no-install-project
# or use cmake 
cmake -S . -B build -G Ninja
cmake --build build

# for test data
git submodule update --init --recursive
```

zlib、hdf5 等基础依赖将自动下载并构建，无需系统预先安装.

### Windows 编译工具链

Windows 通常没有自带的构建工具链, 你可以参考 [此页](https://learn.microsoft.com/en-us/windows/dev-environment/rust/setup#install-visual-studio-recommended-or-the-microsoft-c-build-tools), 下载`Microsoft C++ Build Tools`, 按照图片示例构建推荐的工具链, 点击安装. 只要完成这一步就够了, 不需要再往下安装 Rust. 



## 路线

- [x] 打包为 whl 文件
- [x] 添加关于构建成功的基本测试
- [x] 添加 cibuildwheel 打包 whl
- [x] Github Action
- [x] 编译扩展时自动处理虚拟环境
- [x] 完成 loadmat
- [x] 完成 savemat
- [x] 自由线程 whl
- [x] 导入 scio 的测试
- [x] 导入 mat73 的测试
- [x] 导入 matio 的测试
- [x] 添加 types
- [x] 惰性接口
- [ ] 在真实世界项目工作三年后发布 1.0


## 背景

Python 中始终没有一个一站式读取 mat 文件的库，mat5 总是依赖 scipy.io, mat7.3 总是依赖 h5py，h5py 直接读取 mat 文件又需要很多手动转换，有一个 mat73 库，但是核心逻辑是纯 Python 写的，又非常慢。

恰巧 C 中有一个库 [matio](https://github.com/tbeu/matio)，我就想用 nanobind 做一个绑定。
