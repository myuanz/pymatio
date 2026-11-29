from pathlib import Path

import numpy as np
import pytest
import scipy.io as scio
import scipy.io.matlab as scio_matlab
from numpy.testing import assert_allclose, assert_array_equal

import pymatio as pm
try:
    from tests.test_mat import compare_mats
except ModuleNotFoundError:
    from test_mat import compare_mats

SCIO_DATA_DIR = Path(scio_matlab.__file__).parent / "tests" / "data"

# Files intentionally testing scipy's lenient workarounds for spec-violating MAT5 writers
# that libmatio strictly rejects.
SCIO_SPEC_COMPROMISE_FILES = {
    "miuint32_for_miint32.mat": "matio strictly requires miINT32 (not miUINT32) for MAT5 dimensions",
    "miutf8_array_name.mat": "matio strictly requires miINT8 (not miUTF8) for MAT5 array names",
}

# Files intentionally corrupted/truncated to test error resilience.
SCIO_CORRUPT_FILES = {
    "bad_miuint32.mat",
    "bad_miutf8_array_name.mat",
    "corrupted_zlib_checksum.mat",
    "corrupted_zlib_data.mat",
    "debigged_m4.mat",
    "malformed1.mat",
}

SCIO_MAT73_FILES = {
    "testhdf5_7.4_GLNX86.mat",
}

ALL_SCIO_MAT_FILES = sorted(SCIO_DATA_DIR.glob("*.mat"))
VALID_SCIO_MAT_FILES = [
    p for p in ALL_SCIO_MAT_FILES
    if p.name not in SCIO_CORRUPT_FILES and p.name not in SCIO_MAT73_FILES
]
CORRUPT_SCIO_MAT_FILES = [
    p for p in ALL_SCIO_MAT_FILES
    if p.name in SCIO_CORRUPT_FILES
]


@pytest.mark.parametrize("mat_path", VALID_SCIO_MAT_FILES, ids=lambda p: p.name)
def test_scio_all_valid_mat_files(mat_path: Path) -> None:
    if mat_path.name in SCIO_SPEC_COMPROMISE_FILES:
        pytest.xfail(SCIO_SPEC_COMPROMISE_FILES[mat_path.name])

    for simplify_cells in (True, False):
        result = pm.loadmat(mat_path, simplify_cells=simplify_cells)
        assert isinstance(result, dict)

        baseline = scio.loadmat(str(mat_path), simplify_cells=simplify_cells)
        for meta_key in ("__header__", "__version__", "__globals__"):
            baseline.pop(meta_key, None)

        assert compare_mats(result, baseline), (
            f"Comparison failed for {mat_path.name} (simplify_cells={simplify_cells})"
        )


@pytest.mark.parametrize("mat_path", CORRUPT_SCIO_MAT_FILES, ids=lambda p: p.name)
def test_scio_corrupt_files_no_crash(mat_path: Path) -> None:
    try:
        result = pm.loadmat(mat_path)
    except Exception:
        return
    assert isinstance(result, dict)


def test_scio_mat73_file() -> None:
    path = SCIO_DATA_DIR / "testhdf5_7.4_GLNX86.mat"
    expected_theta = np.pi / 4 * np.arange(9, dtype=float)

    res_simple = pm.loadmat(path, simplify_cells=True)
    assert "testdouble" in res_simple
    assert_allclose(res_simple["testdouble"], expected_theta)

    res_raw = pm.loadmat(path, simplify_cells=False)
    assert res_raw["testdouble"].shape == (1, 9)
    assert_allclose(res_raw["testdouble"], expected_theta.reshape(1, 9))


@pytest.mark.parametrize("fname", ["testmulti_4.2c_SOL2.mat", "testmulti_7.4_GLNX86.mat"])
def test_scio_variable_names(fname: str) -> None:
    path = SCIO_DATA_DIR / fname
    full = pm.loadmat(path)
    assert set(full.keys()) == {"a", "theta"}

    only_a = pm.loadmat(path, variable_names="a")
    assert set(only_a.keys()) == {"a"}
    assert_array_equal(only_a["a"], full["a"])

    only_theta = pm.loadmat(path, variable_names=["theta"])
    assert set(only_theta.keys()) == {"theta"}
    assert_array_equal(only_theta["theta"], full["theta"])

    tuple_names = pm.loadmat(path, variable_names=("theta", "a"))
    assert set(tuple_names.keys()) == {"a", "theta"}

    empty = pm.loadmat(path, variable_names=[])
    assert empty == {}

    missing = pm.loadmat(path, variable_names=["does_not_exist"])
    assert missing == {}


def test_scio_skip_variable() -> None:
    path = SCIO_DATA_DIR / "test_skip_variable.mat"
    full = pm.loadmat(path)
    assert {"first", "second"}.issubset(full.keys())

    second_only = pm.loadmat(path, variable_names=["second"])
    assert set(second_only.keys()) == {"second"}
    assert_array_equal(second_only["second"], full["second"])


def test_scio_pathlike_and_filenotfound() -> None:
    path = SCIO_DATA_DIR / "testdouble_7.4_GLNX86.mat"
    res = pm.loadmat(path)
    assert "testdouble" in res

    with pytest.raises(FileNotFoundError):
        pm.loadmat(SCIO_DATA_DIR / "NotExistentFile00.mat")


@pytest.mark.parametrize("fname", ["big_endian.mat", "little_endian.mat"])
def test_scio_read_both_endian(fname: str) -> None:
    d = pm.loadmat(SCIO_DATA_DIR / fname, simplify_cells=False)
    assert_array_equal(d["floats"], np.array([[2.0, 3.0], [3.0, 4.0]], dtype=np.float32))
    assert d["floats"].dtype == np.float32
    assert_array_equal(d["strings"], np.array([["hello"], ["world"]], dtype=object))


def test_scio_unicode_and_broken_utf8() -> None:
    expected_jp = (SCIO_DATA_DIR / "japanese_utf8.txt").read_bytes().decode("utf-8")
    for fname in ("testunicode_7.1_GLNX86.mat", "testunicode_7.4_GLNX86.mat"):
        d = pm.loadmat(SCIO_DATA_DIR / fname)
        assert d["testunicode"] == expected_jp

    broken = pm.loadmat(SCIO_DATA_DIR / "broken_utf8.mat")
    assert broken["bad_string"] == b"\x80 am broken".decode("utf-8", "replace")


def test_scio_logical_array() -> None:
    d = pm.loadmat(SCIO_DATA_DIR / "testbool_8_WIN64.mat", simplify_cells=False)
    expected = np.array([[True], [False]], dtype=np.bool_)
    assert_array_equal(d["testbools"], expected)
    assert d["testbools"].dtype == np.bool_


def test_scio_duplicate_fieldnames() -> None:
    d = pm.loadmat(SCIO_DATA_DIR / "nasty_duplicate_fieldnames.mat", simplify_cells=True)
    summary = d["Summary"]
    for key in ("Station_Q", "_1_Station_Q", "_2_Station_Q", "_3_Station_Q"):
        assert key in summary


def test_scio_simplify_cells() -> None:
    path = SCIO_DATA_DIR / "testsimplecell.mat"
    res_simple = pm.loadmat(path, simplify_cells=True)
    res_raw = pm.loadmat(path, simplify_cells=False)
    assert isinstance(res_simple["s"], dict)
    assert_array_equal(res_simple["s"]["mycell"], np.array(["a", "b", "c"], dtype=object))
    assert isinstance(res_raw["s"], dict)
    assert res_raw["s"]["mycell"].shape == (1, 3)
