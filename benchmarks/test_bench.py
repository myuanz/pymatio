"""Run benchmarks/run.sh from the project root. See benchmarks/README.md."""

from __future__ import annotations

import shutil
from pathlib import Path
from typing import Any

import numpy as np
import pytest

import pymatio as pm

from download_datasets import DATA_DIR, DATASETS, verify


def _attach_meta(benchmark: Any, **kwargs: Any) -> None:
    benchmark.extra_info["matio_version"] = ".".join(map(str, pm.get_library_version()))
    benchmark.extra_info.update(kwargs)


@pytest.fixture(scope="session")
def bench_tmp_dir(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return tmp_path_factory.mktemp("pymatio_bench")


@pytest.fixture(scope="session")
def datasets() -> dict[str, dict[str, Any]]:
    rng = np.random.default_rng(42)

    # 1. Tiny uncompressed objects (metadata / handle / validation bound)
    tiny_fields = {f"field_{i:03d}": rng.standard_normal((50, 20)) for i in range(100)}
    tiny_cells = np.empty((1, 200), dtype=object)
    for i in range(200):
        tiny_cells[0, i] = rng.standard_normal((20, 20))
    tiny_struct = {
        "meta": {"name": "tiny_bench", "version": 1, "flags": np.array([True, False, True])},
        "fields": tiny_fields,
        "cells": tiny_cells,
    }

    # 2. Medium-large high-entropy numeric arrays (~30.5 MB total)
    numeric_high_entropy = {
        "a": rng.standard_normal((2000, 1000)),
        "b": rng.standard_normal((2000, 1000)).astype(np.float32),
        "c": rng.integers(0, 100_000, size=(2000, 1000), dtype=np.int32),
    }

    # 3. Medium-large low-entropy (compressible) numeric arrays (~30.5 MB total)
    x = np.linspace(0.0, 20.0 * np.pi, 2000, dtype=np.float64)[:, None]
    y = np.linspace(0.0, 10.0 * np.pi, 1000, dtype=np.float64)[None, :]
    numeric_low_entropy = {
        "wave": np.round(np.sin(x) * np.cos(y), 2),
        "ramp": np.broadcast_to(np.arange(1000, dtype=np.float32), (2000, 1000)).copy(),
        "labels": np.repeat(np.arange(200, dtype=np.int32), 10_000).reshape(2000, 1000),
    }

    return {
        "tiny_struct": tiny_struct,
        "numeric_high": numeric_high_entropy,
        "numeric_low": numeric_low_entropy,
    }


@pytest.fixture(scope="session")
def prebuilt_files(
    bench_tmp_dir: Path, datasets: dict[str, dict[str, Any]]
) -> dict[str, Path]:
    specs = [
        ("v5_tiny_uncomp", "tiny_struct", "5", False),
        ("v73_tiny_uncomp", "tiny_struct", "7.3", False),
        ("v5_tiny_comp", "tiny_struct", "5", True),
        ("v73_tiny_comp", "tiny_struct", "7.3", True),
        ("v5_num_high_uncomp", "numeric_high", "5", False),
        ("v73_num_high_uncomp", "numeric_high", "7.3", False),
        ("v5_num_high_comp", "numeric_high", "5", True),
        ("v73_num_high_comp", "numeric_high", "7.3", True),
        ("v5_num_low_comp", "numeric_low", "5", True),
        ("v73_num_low_comp", "numeric_low", "7.3", True),
    ]
    paths: dict[str, Path] = {}
    for key, ds_key, fmt, comp in specs:
        p = bench_tmp_dir / f"read_{key}.mat"
        pm.savemat(p, datasets[ds_key], format=fmt, do_compression=comp)
        paths[key] = p
    return paths


# =============================================================================
# 1. Tiny uncompressed datasets (metadata / HDF5 handle overhead)
# =============================================================================


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_write_tiny_uncomp(benchmark: Any, bench_tmp_dir: Path, datasets: dict[str, Any], fmt: str) -> None:
    path = bench_tmp_dir / f"write_tiny_uncomp_v{fmt}.mat"
    data = datasets["tiny_struct"]
    benchmark.group = "01_tiny_uncomp_write"
    benchmark(pm.savemat, path, data, format=fmt, do_compression=False)
    _attach_meta(benchmark, format=fmt, compression=False, size_mb=round(path.stat().st_size / 1e6, 3))


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_read_tiny_uncomp(benchmark: Any, prebuilt_files: dict[str, Path], fmt: str) -> None:
    key = f"v{fmt.replace('.', '')}_tiny_uncomp"
    path = prebuilt_files[key]
    benchmark.group = "02_tiny_uncomp_read"
    benchmark(pm.loadmat, path, simplify_cells=True)
    _attach_meta(benchmark, format=fmt, compression=False, size_mb=round(path.stat().st_size / 1e6, 3))


# =============================================================================
# 2. Large numeric arrays - uncompressed (pure throughput / memory copy)
# =============================================================================


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_write_numeric_uncomp(benchmark: Any, bench_tmp_dir: Path, datasets: dict[str, Any], fmt: str) -> None:
    path = bench_tmp_dir / f"write_num_uncomp_v{fmt}.mat"
    data = datasets["numeric_high"]
    benchmark.group = "03_numeric_uncomp_write"
    benchmark(pm.savemat, path, data, format=fmt, do_compression=False)
    _attach_meta(benchmark, format=fmt, compression=False, size_mb=round(path.stat().st_size / 1e6, 3))


@pytest.mark.parametrize("fmt", ["5", pytest.param("7.3", marks=pytest.mark.noisy)])
def test_read_numeric_uncomp(benchmark: Any, prebuilt_files: dict[str, Path], fmt: str) -> None:
    key = f"v{fmt.replace('.', '')}_num_high_uncomp"
    path = prebuilt_files[key]
    benchmark.group = "04_numeric_uncomp_read"
    benchmark(pm.loadmat, path, simplify_cells=True)
    _attach_meta(benchmark, format=fmt, compression=False, size_mb=round(path.stat().st_size / 1e6, 3))


# =============================================================================
# 3. Compressed datasets (high-entropy numeric, low-entropy numeric, struct/cell)
# =============================================================================


@pytest.mark.parametrize("fmt", ["5", "7.3"])
@pytest.mark.parametrize("ds_key", ["numeric_high", "numeric_low", "tiny_struct"])
def test_write_comp(
    benchmark: Any, bench_tmp_dir: Path, datasets: dict[str, Any], fmt: str, ds_key: str
) -> None:
    path = bench_tmp_dir / f"write_{ds_key}_comp_v{fmt}.mat"
    data = datasets[ds_key]
    benchmark.group = f"05_comp_write_{ds_key}"
    benchmark.pedantic(
        pm.savemat,
        args=(path, data),
        kwargs={"format": fmt, "do_compression": True},
        warmup_rounds=1,
        rounds=3,
    )
    _attach_meta(benchmark, format=fmt, compression=True, size_mb=round(path.stat().st_size / 1e6, 3))


@pytest.mark.parametrize("fmt", ["5", "7.3"])
@pytest.mark.parametrize(
    ("file_suffix", "label"),
    [("num_high_comp", "numeric_high"), ("num_low_comp", "numeric_low"), ("tiny_comp", "tiny_struct")],
)
def test_read_comp(
    benchmark: Any, prebuilt_files: dict[str, Path], fmt: str, file_suffix: str, label: str
) -> None:
    key = f"v{fmt.replace('.', '')}_{file_suffix}"
    path = prebuilt_files[key]
    benchmark.group = f"06_comp_read_{label}"
    benchmark.pedantic(
        pm.loadmat,
        args=(path,),
        kwargs={"simplify_cells": True},
        warmup_rounds=1,
        rounds=5,
    )
    _attach_meta(benchmark, format=fmt, compression=True, size_mb=round(path.stat().st_size / 1e6, 3))


# =============================================================================
# 4. pymatio-specific paths (whosmat, selective load, open_mat lazy slicing)
# =============================================================================


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_whosmat_tiny(benchmark: Any, prebuilt_files: dict[str, Path], fmt: str) -> None:
    key = f"v{fmt.replace('.', '')}_tiny_uncomp"
    path = prebuilt_files[key]
    benchmark.group = "07_pymatio_ops"
    benchmark(pm.whosmat, path)
    _attach_meta(benchmark, format=fmt)


@pytest.mark.noisy
def test_selective_load_v73(benchmark: Any, prebuilt_files: dict[str, Path]) -> None:
    path = prebuilt_files["v73_num_high_uncomp"]
    benchmark.group = "07_pymatio_ops"
    benchmark(pm.loadmat, path, variable_names=["b"])
    _attach_meta(benchmark, format="7.3")


def test_open_mat_lazy_slice_v73(benchmark: Any, prebuilt_files: dict[str, Path]) -> None:
    path = prebuilt_files["v73_num_high_comp"]
    benchmark.group = "07_pymatio_ops"

    def _slice_read() -> np.ndarray:
        with pm.open(path) as f:
            return f["a"][100:300, 100:300]

    benchmark(_slice_read)
    _attach_meta(benchmark, format="7.3", compression=True)


# =============================================================================
# 5. Real-world public MAT v5 & v7.3 datasets (downloaded via download_datasets.py)
# =============================================================================

@pytest.fixture(scope="session", params=DATASETS)
def realworld_file(request: pytest.FixtureRequest, bench_tmp_dir: Path) -> Path:
    name = request.param
    source = DATA_DIR / name
    if not source.exists():
        pytest.skip(f"Missing {name}; run benchmarks/download_datasets.py")
    path = shutil.copyfile(source, bench_tmp_dir / name)
    verify(path, DATASETS[name][1])
    return path


def test_realworld_loadmat(benchmark: Any, realworld_file: Path) -> None:
    path = realworld_file
    benchmark.group = "08_realworld_loadmat"
    benchmark.pedantic(
        pm.loadmat,
        args=(path,),
        kwargs={"simplify_cells": True},
        warmup_rounds=1,
        rounds=5,
    )
    _attach_meta(benchmark, file=path.name, size_mb=round(path.stat().st_size / 1e6, 3))


def test_realworld_whosmat(benchmark: Any, realworld_file: Path) -> None:
    path = realworld_file
    benchmark.group = "09_realworld_whosmat"
    benchmark(pm.whosmat, path)
    _attach_meta(benchmark, file=path.name, size_mb=round(path.stat().st_size / 1e6, 3))
