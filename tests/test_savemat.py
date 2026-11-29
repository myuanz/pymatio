from collections import OrderedDict
from pathlib import Path

import numpy as np
import pytest
import scipy.io as scio
from numpy.testing import assert_allclose, assert_array_equal

import pymatio as pm
try:
    from tests.test_mat import MAT73, is_free_threaded_python, is_musllinux
except ModuleNotFoundError:
    from test_mat import MAT73, is_free_threaded_python, is_musllinux


def _can_use_mat73_baseline() -> bool:
    return MAT73 is not None and not is_free_threaded_python() and not is_musllinux()


@pytest.mark.parametrize("fmt", ["5", "7.3"])
@pytest.mark.parametrize(
    "dtype",
    ["f8", "f4", "i8", "i4", "i2", "i1", "u8", "u4", "u2", "u1", "c16", "c8", "bool"],
)
def test_savemat_roundtrip_dtypes(tmp_path: Path, fmt: str, dtype: str) -> None:
    arr = np.arange(12).reshape(3, 4)
    if dtype == "bool":
        arr = (arr % 2 == 0)
    elif dtype in ("c16", "c8"):
        arr = arr.astype(dtype) + 1j * (arr.astype(dtype) + 1)
    else:
        arr = arr.astype(dtype)

    path = tmp_path / f"dt_{fmt}_{dtype}.mat"
    pm.savemat(path, {"arr": arr}, format=fmt)

    back = pm.loadmat(path, simplify_cells=False)
    assert_array_equal(back["arr"], arr)
    assert back["arr"].dtype == arr.dtype

    if fmt == "5":
        sback = scio.loadmat(str(path), mat_dtype=(dtype == "bool"))
        assert_array_equal(sback["arr"], arr)
        assert sback["arr"].dtype == arr.dtype


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_savemat_nd_and_non_contiguous(tmp_path: Path, fmt: str) -> None:
    arr3d = np.arange(24, dtype=np.float64).reshape(2, 3, 4)
    arr4d = np.arange(16, dtype=np.int32).reshape(2, 2, 2, 2)
    sliced = arr3d[:, ::2, ::-1]  # non-contiguous, negative stride
    transposed = np.arange(12, dtype=np.float32).reshape(3, 4).T

    path = tmp_path / f"nd_{fmt}.mat"
    pm.savemat(
        path,
        {"a3": arr3d, "a4": arr4d, "sliced": sliced, "transposed": transposed},
        format=fmt,
    )

    back = pm.loadmat(path, simplify_cells=False)
    assert_array_equal(back["a3"], arr3d)
    assert_array_equal(back["a4"], arr4d)
    assert_array_equal(back["sliced"], sliced)
    assert_array_equal(back["transposed"], transposed)

    if fmt == "5":
        sback = scio.loadmat(str(path))
        assert_array_equal(sback["a3"], arr3d)
        assert_array_equal(sback["sliced"], sliced)
        assert_array_equal(sback["transposed"], transposed)


@pytest.mark.parametrize("fmt", ["4", "5", "7.3"])
def test_savemat_oned_as(tmp_path: Path, fmt: str) -> None:
    arr = np.arange(5, dtype=np.float64)

    p_row = tmp_path / f"row_{fmt}.mat"
    pm.savemat(p_row, {"v": arr}, format=fmt, oned_as="row")
    assert pm.loadmat(p_row, simplify_cells=False)["v"].shape == (1, 5)

    p_col = tmp_path / f"col_{fmt}.mat"
    pm.savemat(p_col, {"v": arr}, format=fmt, oned_as="column")
    assert pm.loadmat(p_col, simplify_cells=False)["v"].shape == (5, 1)


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_savemat_compression(tmp_path: Path, fmt: str) -> None:
    arr = np.zeros((200, 200), dtype=np.float64)
    arr[10, 20] = 42.0

    p_raw = tmp_path / f"raw_{fmt}.mat"
    p_cmp = tmp_path / f"cmp_{fmt}.mat"
    pm.savemat(p_raw, {"arr": arr}, format=fmt, do_compression=False)
    pm.savemat(p_cmp, {"arr": arr}, format=fmt, do_compression=True)

    assert p_cmp.stat().st_size < p_raw.stat().st_size
    assert_array_equal(pm.loadmat(p_cmp)["arr"], arr)


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_savemat_strings_and_unicode(tmp_path: Path, fmt: str) -> None:
    data = {
        "ascii_str": "Hello MATLAB",
        "unicode_str": "你好世界 / こんにちは / Schrödinger",
        "empty_str": "",
        "str_arr": np.array(["Hello", "Foob"]),
        "bytes_val": b"latin1-bytes",
    }
    path = tmp_path / f"str_{fmt}.mat"
    pm.savemat(path, data, format=fmt)

    back = pm.loadmat(path, simplify_cells=True)
    assert back["ascii_str"] == data["ascii_str"]
    assert back["unicode_str"] == data["unicode_str"]
    assert back["empty_str"] == ""
    assert back["str_arr"] == ["Hello", "Foob "]
    assert back["bytes_val"] == "latin1-bytes"

    if fmt == "5":
        sback = scio.loadmat(str(path), simplify_cells=True)
        assert sback["ascii_str"] == data["ascii_str"]
        assert sback["unicode_str"] == data["unicode_str"]
        assert_array_equal(sback["str_arr"], np.array(["Hello", "Foob "]))
    elif _can_use_mat73_baseline():
        mback = MAT73.loadmat(str(path))
        assert mback["ascii_str"] == data["ascii_str"]
        assert mback["unicode_str"] == data["unicode_str"]


def test_savemat_unicode_mat4_latin1(tmp_path: Path) -> None:
    path = tmp_path / "latin1_mat4.mat"
    pm.savemat(path, {"cat": "Schrödinger"}, format="4")
    assert pm.loadmat(path)["cat"] == "Schrödinger"
    assert scio.loadmat(str(path), simplify_cells=True)["cat"] == "Schrödinger"

    with pytest.raises(ValueError, match="Latin-1"):
        pm.savemat(tmp_path / "cjk_mat4.mat", {"s": "中文"}, format="4")


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_savemat_opposite_endian(tmp_path: Path, fmt: str) -> None:
    float_arr = np.array([[2.0, 3.0], [3.0, 4.0]], dtype=np.float64)
    int_arr = np.arange(6, dtype=np.int32).reshape(2, 3)

    path = tmp_path / f"endian_{fmt}.mat"
    pm.savemat(
        path,
        {
            "floats": float_arr.byteswap().view(float_arr.dtype.newbyteorder()),
            "ints": int_arr.byteswap().view(int_arr.dtype.newbyteorder()),
        },
        format=fmt,
    )
    back = pm.loadmat(path, simplify_cells=False)
    assert_array_equal(back["floats"], float_arr)
    assert_array_equal(back["ints"], int_arr)


@pytest.mark.parametrize("fmt", ["5", "7.3"])
def test_savemat_structs_cells_and_lists(tmp_path: Path, fmt: str) -> None:
    dt = [("f1", "f8"), ("f2", "U10")]
    sarr = np.zeros((2,), dtype=dt)
    sarr[0]["f1"], sarr[0]["f2"] = 0.5, "python"
    sarr[1]["f1"], sarr[1]["f2"] = 99.0, "matio"

    cell = np.empty((1, 3), dtype=object)
    cell[0, 0] = np.array([1.0, 2.0, 3.0])
    cell[0, 1] = "inside_cell"
    cell[0, 2] = {"k": 7}

    data = {
        "nested": OrderedDict([("a", 1), ("b", "two"), ("inner", {"x": np.eye(2)})]),
        "empty_dict": {},
        "sarr": sarr,
        "cell": cell,
        "homog_list": [1, 2, 3, 4],
        "ragged_list": [np.zeros((2, 3)), np.ones((4, 3))],
        "empty_list": [],
        "none_val": None,
        "scalar_obj": np.array(42, dtype=object),
    }
    path = tmp_path / f"composite_{fmt}.mat"
    pm.savemat(path, data, format=fmt)

    back = pm.loadmat(path, simplify_cells=True)
    assert back["nested"]["a"] == 1
    assert back["nested"]["b"] == "two"
    assert_array_equal(back["nested"]["inner"]["x"], np.eye(2))
    assert back["empty_dict"] == {}
    assert back["sarr"][0]["f1"] == 0.5 and back["sarr"][0]["f2"] == "python"
    assert back["sarr"][1]["f1"] == 99.0 and back["sarr"][1]["f2"] == "matio"
    assert_array_equal(back["cell"][0], np.array([1.0, 2.0, 3.0]))
    assert back["cell"][1] == "inside_cell"
    assert back["cell"][2]["k"] == 7
    assert_array_equal(back["homog_list"], np.array([1, 2, 3, 4]))
    assert_allclose(back["ragged_list"][0], np.zeros((2, 3)))
    assert_allclose(back["ragged_list"][1], np.ones((4, 3)))
    assert back["empty_list"] is None or (isinstance(back["empty_list"], np.ndarray) and back["empty_list"].size == 0)
    assert back["none_val"] is None or (isinstance(back["none_val"], np.ndarray) and back["none_val"].size == 0)
    assert back["scalar_obj"] == 42

    if fmt == "5":
        sback = scio.loadmat(str(path), simplify_cells=True)
        assert sback["nested"]["b"] == "two"
        assert sback["sarr"][1]["f2"] == "matio"
        assert_allclose(sback["ragged_list"][1], np.ones((4, 3)))


def test_savemat_long_field_names_and_warnings(tmp_path: Path) -> None:
    name31 = "a" * 31
    name32 = "a" * 32
    name63 = "a" * 63
    name64 = "a" * 64

    pm.savemat(tmp_path / "f31.mat", {"s": {name31: 1}}, format="5", long_field_names=False)
    with pytest.raises(ValueError, match="exceeds maximum length"):
        pm.savemat(tmp_path / "f32.mat", {"s": {name32: 1}}, format="5", long_field_names=False)

    pm.savemat(tmp_path / "f63.mat", {"s": {name63: 1}}, format="5", long_field_names=True)
    with pytest.raises(ValueError, match="exceeds maximum length"):
        pm.savemat(tmp_path / "f64.mat", {"s": {name64: 1}}, format="5", long_field_names=True)

    with pytest.raises(ValueError, match="long_field_names"):
        pm.savemat(tmp_path / "f4.mat", {"x": 1}, format="4", long_field_names=True)

    # Leading underscore / digit keys skipped with RuntimeWarning
    p_warn = tmp_path / "warn.mat"
    with pytest.warns(RuntimeWarning, match="Starting field name with"):
        pm.savemat(p_warn, {"__header__": "ignored", "_bad": 1, "good": 2, "s": {"1a": 3, "ok": 4}})
    back = pm.loadmat(p_warn, simplify_cells=True)
    assert set(back.keys()) == {"good", "s"}
    assert back["s"] == {"ok": 4}


def test_savemat_custom_array_and_appendmat(tmp_path: Path) -> None:
    class CustomArray:
        def __array__(self, dtype=None, copy=None):
            return np.arange(6.0).reshape(2, 3)

    base = tmp_path / "auto_ext"
    pm.savemat(base, {"a": CustomArray()}, appendmat=True)
    expected_path = tmp_path / "auto_ext.mat"
    assert expected_path.exists()
    assert_array_equal(pm.loadmat(expected_path)["a"], np.arange(6.0).reshape(2, 3))

    no_ext = tmp_path / "raw_name"
    pm.savemat(no_ext, {"x": 1.0}, appendmat=False)
    assert no_ext.exists()
    assert pm.loadmat(no_ext, simplify_cells=True)["x"] == 1.0


def test_savemat_mat4_restrictions(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="2 dimensions"):
        pm.savemat(tmp_path / "m4_3d.mat", {"a": np.zeros((2, 3, 4))}, format="4")
    with pytest.raises(ValueError, match="structs"):
        pm.savemat(tmp_path / "m4_dict.mat", {"a": {"x": 1}}, format="4")
    with pytest.raises(ValueError, match="cell"):
        pm.savemat(tmp_path / "m4_cell.mat", {"a": np.empty((1, 2), dtype=object)}, format="4")
