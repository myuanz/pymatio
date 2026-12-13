from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
import pytest
import scipy.io as scio

import pymatio as pm


def test_public_namespace_clean():
    expected = {
        "loadmat",
        "savemat",
        "whosmat",
        "open",
        "MatFile",
        "MatStruct",
        "MatArray",
        "MatCell",
        "get_library_version",
    }
    assert set(pm.__all__) == expected
    public_attrs = {name for name in dir(pm) if not name.startswith("_")}
    # Note: importing submodule `pymatio.libpymatio` attaches `libpymatio` on package
    assert public_attrs - {"libpymatio"} == expected


@pytest.mark.parametrize("fmt", ["4", "5", "7.3"])
def test_whosmat_formats(tmp_path: Path, fmt: str):
    path = tmp_path / f"sample_{fmt}.mat"
    payload = {
        "a_double": np.arange(6, dtype=np.float64).reshape(2, 3),
        "b_int32": np.array([[1, 2], [3, 4]], dtype=np.int32),
        "c_str": "hello",
    }
    if fmt != "4":
        payload["d_struct"] = {"x": 1.0, "y": "ok"}
        payload["e_cell"] = np.array([1.0, "two"], dtype=object)

    pm.savemat(path, payload, format=fmt, do_compression=(fmt != "4"))

    info = pm.whosmat(path)
    by_name = {name: (shape, cls) for name, shape, cls in info}
    assert by_name["a_double"] == ((2, 3), "double")
    assert by_name["b_int32"][0] == (2, 2)
    assert by_name["c_str"][1] == "char"
    if fmt != "4":
        assert by_name["d_struct"] == ((1, 1), "struct")
        assert by_name["e_cell"][1] == "cell"

    if fmt in ("4", "5"):
        scio_info = scio.whosmat(path)
        assert [(n, c) for n, _, c in info] == [(n, c) for n, _, c in scio_info]
        for (n1, s1, c1), (n2, s2, c2) in zip(info, scio_info):
            assert n1 == n2 and c1 == c2
            if c1 != "char":
                assert s1 == s2

    # Test appendmat=True when omitting .mat suffix
    no_ext = tmp_path / f"sample_{fmt}"
    assert pm.whosmat(no_ext, appendmat=True) == info

    with pytest.raises(FileNotFoundError):
        pm.whosmat(no_ext, appendmat=False)


def test_whosmat_non_mat_extension(tmp_path: Path):
    path = tmp_path / "custom.ntp"
    pm.savemat(path, {"arr": np.ones((3, 4))}, appendmat=False, format="5", do_compression=True)
    assert pm.whosmat(path) == [("arr", (3, 4), "double")]


def test_concurrent_mat5_and_mat73_io(tmp_path: Path):
    rng = np.random.default_rng(123)
    base_data = {
        "x": rng.standard_normal((120, 80)),
        "s": {"k": np.arange(10, dtype=np.int32), "label": "thread_test"},
    }

    def worker(idx: int):
        fmt = "5" if idx % 2 == 0 else "7.3"
        p = tmp_path / f"t_{idx}.mat"
        pm.savemat(p, base_data, format=fmt, do_compression=True)
        info = pm.whosmat(p)
        assert len(info) == 2
        loaded = pm.loadmat(p, simplify_cells=True)
        np.testing.assert_array_equal(loaded["x"], base_data["x"])
        assert loaded["s"]["label"] == "thread_test"
        return idx

    with ThreadPoolExecutor(max_workers=6) as pool:
        results = list(pool.map(worker, range(16)))
    assert results == list(range(16))
