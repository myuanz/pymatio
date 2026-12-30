from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import Literal

import numpy as np
import pytest

import pymatio as pm


def _make_sample_dict(fmt: str) -> dict:
    if fmt == "4":
        return {
            "scalar_f": 3.5,
            "mat": np.arange(12, dtype=np.float64).reshape(3, 4),
            "cpx": np.array([1.0 + 2.0j, 3.0 - 4.0j], dtype=np.complex128),
            "label": "hello_mat4",
        }
    return {
        "scalar_f": 3.25,
        "scalar_i": np.int32(42),
        "scalar_b": True,
        "text": "hello_world",
        "arr3d": np.arange(2 * 5 * 7, dtype=np.float64).reshape(2, 5, 7),
        "arr_i32": np.arange(12, dtype=np.int32).reshape(3, 4),
        "arr_bool": np.array([[True, False, True], [False, True, False]], dtype=bool),
        "arr_c128": np.array([[1 + 2j, 3 - 4j], [5 + 0j, 0 - 1j]], dtype=np.complex128),
        "arr_c64": np.array([1 + 2j, 3 - 4j], dtype=np.complex64),
        "nested": {
            "n": 3.0,
            "name": "inner_name",
            "coords": np.linspace(0.0, 10.0, 20, dtype=np.float64).reshape(2, 10),
            "sub": {"flag": True, "val": 99.5},
        },
        "cells": np.array(["alpha", "beta", "gamma", "delta"], dtype=object),
    }


@pytest.mark.parametrize("fmt", ["4", "5", "7.3"])
@pytest.mark.parametrize("load_mode", ["lazy", "eager"])
def test_open_read_formats_and_modes(tmp_path: Path, fmt: str, load_mode: Literal['lazy', 'eager']):
    p = tmp_path / f"sample_{fmt}.mat"
    src = _make_sample_dict(fmt)
    pm.savemat(p, src, format=fmt, do_compression=(fmt != "4"))

    with pm.open(p, mode="r", load=load_mode) as f:
        assert f.version == fmt
        assert f.mode == "r"
        assert f.load == load_mode
        assert not f.closed
        assert set(f.keys()) == set(src.keys())
        assert len(f) == len(src)
        assert "scalar_f" in f
        assert "nonexistent" not in f
        assert float(f["scalar_f"]) == pytest.approx(src["scalar_f"])

        if fmt == "4":
            assert np.array_equal(np.asarray(f["mat"]), src["mat"])
            assert np.array_equal(np.asarray(f["cpx"]), src["cpx"])
            assert f["label"] == "hello_mat4"
        else:
            assert int(f["scalar_i"]) == 42
            assert f["scalar_b"] is True
            assert f["text"] == "hello_world"

            arr = f["arr3d"]
            if load_mode == "lazy":
                assert isinstance(arr, pm.MatArray)
                assert arr.shape == (2, 5, 7)
                assert arr.dtype == np.float64
                assert arr.ndim == 3
                assert arr.size == 70
                assert len(arr) == 2

            # Basic slices, negative indices, negative steps, ellipsis, newaxis, integer reduction
            assert np.array_equal(arr[:, :3, 1:6:2], src["arr3d"][:, :3, 1:6:2])
            assert np.array_equal(arr[1, :, :4], src["arr3d"][1, :, :4])
            assert np.array_equal(arr[:, ::-1, ::2], src["arr3d"][:, ::-1, ::2])
            assert np.array_equal(arr[..., -1], src["arr3d"][..., -1])
            assert np.array_equal(arr[0, None, :2, :3], src["arr3d"][0, None, :2, :3])
            assert arr[1, 2, 3] == src["arr3d"][1, 2, 3]
            assert np.array_equal(arr[:, 3:1, :], src["arr3d"][:, 3:1, :])
            # __array__ protocol materialization
            assert np.array_equal(np.array(arr), src["arr3d"])
            assert np.asarray(arr, dtype=np.float32).dtype == np.float32

            assert np.array_equal(np.asarray(f["arr_i32"]), src["arr_i32"])
            assert np.array_equal(np.asarray(f["arr_bool"]), src["arr_bool"])
            assert np.array_equal(np.asarray(f["arr_c128"]), src["arr_c128"])
            assert np.array_equal(np.asarray(f["arr_c64"]), src["arr_c64"])

            nested = f["nested"]
            assert "sub" in nested
            assert float(nested["n"]) == 3.0
            assert nested["name"] == "inner_name"
            assert nested["sub"]["flag"] is True
            assert float(nested["sub"]["val"]) == 99.5
            assert np.array_equal(nested["coords"][:, :4], src["nested"]["coords"][:, :4])

            cells = f["cells"]
            assert len(cells) == 4
            assert cells[0] == "alpha"
            assert cells[-1] == "delta"
            assert list(cells[:3]) == ["alpha", "beta", "gamma"]
            assert list(cells[1::2]) == ["beta", "delta"]
            assert list(cells[::-2]) == ["delta", "beta"]
            empty = cells[2:2]
            assert isinstance(empty, np.ndarray)
            assert empty.shape == (0,) and empty.dtype == object
            assert list(np.asarray(cells)) == ["alpha", "beta", "gamma", "delta"]

            full = f.read()
            assert np.array_equal(full["arr3d"], src["arr3d"])

    assert f.closed


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_open_closed_handle_raises(tmp_path: Path, fmt: str):
    p = tmp_path / f"closed_{fmt}.mat"
    pm.savemat(p, _make_sample_dict(fmt), format=fmt)

    with pm.open(p, mode="r", load="lazy") as f:
        arr = f["arr3d"]
        nested = f["nested"]
        cells = f["cells"]

    assert f.closed
    with pytest.raises(ValueError, match="closed"):
        _ = f["arr3d"]
    with pytest.raises(ValueError, match="closed"):
        _ = arr[:, :2, :2]
    with pytest.raises(ValueError, match="closed"):
        _ = nested["n"]
    with pytest.raises(ValueError, match="closed"):
        _ = cells[0]


@pytest.mark.parametrize("fmt", ["4", "5", "7.3"])
def test_open_write_append_overwrite_delete(tmp_path: Path, fmt: Literal["4", "5", "7.3"]):
    p = tmp_path / f"rw_{fmt}.mat"

    # mode="w" creates and writes variables sequentially
    with pm.open(p, mode="w", version=fmt, do_compression=(fmt != "4")) as f:
        assert f.version == fmt
        f["a"] = np.arange(6, dtype=np.float64).reshape(2, 3)
        f["b"] = 12.5
        # Read back immediately in same handle
        assert float(f["b"]) == 12.5
        assert np.array_equal(np.asarray(f["a"]), np.arange(6, dtype=np.float64).reshape(2, 3))

    # mode="a" appends new var, overwrites existing var, deletes var
    with pm.open(p, mode="a") as f:
        assert f.version == fmt
        assert set(f.keys()) == {"a", "b"}
        f["c"] = np.ones((3, 2), dtype=np.float64) * 7.0
        f["b"] = 99.0
        del f["a"]
        assert set(f.keys()) == {"b", "c"}
        assert float(f["b"]) == 99.0
        assert np.array_equal(np.asarray(f["c"]), np.ones((3, 2), dtype=np.float64) * 7.0)

    # Verify persisted result with loadmat
    loaded = pm.loadmat(p, simplify_cells=True)
    assert set(loaded.keys()) == {"b", "c"}
    assert float(loaded["b"]) == 99.0
    assert np.array_equal(loaded["c"], np.ones((3, 2), dtype=np.float64) * 7.0)


def test_open_mode_errors(tmp_path: Path):
    missing = tmp_path / "does_not_exist.mat"
    with pytest.raises(FileNotFoundError):
        pm.open(missing, mode="r")
    with pytest.raises(FileNotFoundError):
        pm.open(missing, mode="r+")

    existing = tmp_path / "ro.mat"
    pm.savemat(existing, {"x": 1.0}, format="5")
    with pm.open(existing, mode="r") as f:
        with pytest.raises(PermissionError):
            f["y"] = 2.0
        with pytest.raises(PermissionError):
            del f["x"]


def test_open_multithreaded_mat5_and_mat73(tmp_path: Path):
    p5 = tmp_path / "mt5.mat"
    p73 = tmp_path / "mt73.mat"
    data = _make_sample_dict("7.3")
    pm.savemat(p5, data, format="5", do_compression=True)
    pm.savemat(p73, data, format="7.3", do_compression=True)

    def worker(idx: int) -> float:
        target = p5 if idx % 2 == 0 else p73
        with pm.open(target, mode="r", load="lazy") as f:
            sl = f["arr3d"][:, :3, :4]
            assert sl.shape == (2, 3, 4)
            assert f["cells"][idx % 4] == data["cells"][idx % 4]
            return float(sl.sum())

    expected = float(data["arr3d"][:, :3, :4].sum())
    with ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(worker, range(16)))
    assert all(r == pytest.approx(expected) for r in results)


def test_open_real_ntp_samples_if_present():
    samples_dir = Path(__file__).resolve().parent.parent / "ntp_samples"
    if not samples_dir.is_dir():
        pytest.skip("local ntp_samples not present")
    ntp_files = sorted(samples_dir.glob("*/*.ntp"))
    if not ntp_files:
        pytest.skip("no ntp files found")

    for p in ntp_files:
        ref = pm.loadmat(p, simplify_cells=True)["cf"]
        with pm.open(p, mode="r", load="lazy") as f:
            cf = f["cf"]
            assert float(cf["umPerPixel"]) == float(ref["umPerPixel"])
            reg_n = int(cf["region"]["n"])
            assert np.array_equal(cf["region"]["data"][:, :, :reg_n], ref["region"]["data"][:, :, :reg_n])
            cat9_n = int(cf["cat9N"])
            assert [cf["textinfo"][i] for i in range(cat9_n)] == [ref["textinfo"][i] for i in range(cat9_n)]


def test_lazy_mixed_cell_slice(tmp_path: Path):
    path = tmp_path / "mixed.mat"
    items = np.empty(4, dtype=object)
    items[:] = ["中文", 42.0, np.arange(4.0), {"name": "hello"}]
    pm.savemat(path, {"items": items}, format="7.3")

    with pm.open(path) as f:
        record, array, number, text = f["items"][::-1]
        assert record["name"] == "hello"
        assert np.array_equal(array[1:3], [1.0, 2.0])
        assert number == 42.0
        assert text == "中文"


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_cell_slice_preserves_equal_length_arrays(tmp_path: Path, fmt: str):
    path = tmp_path / "vectors.mat"
    items = np.empty(2, dtype=object)
    items[0] = np.arange(3.0)
    items[1] = np.arange(3.0, 6.0)
    pm.savemat(path, {"items": items}, format=fmt)

    with pm.open(path) as f:
        result = f["items"][::-1]
        assert isinstance(result, np.ndarray)
        assert result.shape == (2,) and result.dtype == object
        if fmt == "7.3":
            assert isinstance(result[0], pm.MatArray)
        for actual, expected in zip(result, items[::-1]):
            assert np.array_equal(actual, expected)
