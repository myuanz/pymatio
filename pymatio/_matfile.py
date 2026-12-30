from __future__ import annotations

from abc import ABC, abstractmethod
from collections.abc import Iterator, Mapping, MutableMapping
from dataclasses import dataclass, field
import os
from pathlib import Path
from typing import Any, Literal, Protocol

import numpy as np
from numpy.typing import DTypeLike

from ._ext import ext
from ._indexing import ShapeIndexer

MatMode = Literal["r", "w", "a", "r+"]
LoadMode = Literal["lazy", "eager"]
MatVersion = Literal["4", "5", "7.3"]


class Hdf5Backend(Protocol):
    """Typed contract for the native C++ _Hdf5LazyFile handle."""

    def is_open(self) -> bool: ...
    def close(self) -> None: ...
    def list_group(self, path: str = "/") -> list[str]: ...
    def get_node(self, path: str) -> tuple[Any, ...]: ...
    def read_slice(
        self,
        path: str,
        starts: list[int],
        counts: list[int],
        steps: list[int],
    ) -> np.ndarray: ...
    def read_ref_item(self, path: str, matlab_indices: list[int]) -> tuple[Any, ...]: ...
    def read_ref_slice(
        self, path: str, starts: list[int], counts: list[int], steps: list[int]
    ) -> list[tuple[Any, ...]]: ...
    def read_char_rows(self, path: str) -> list[str]: ...


@dataclass
class OpenState:
    """Mutable runtime state held while a MatFile is open; cleared to None on close."""

    path: str
    h5: Hdf5Backend | None = None
    eager_data: dict[str, Any] | None = None
    mat45_cache: dict[str, Any] = field(default_factory=dict)
    keys_cache: list[str] | None = None

    def get_h5(self) -> Hdf5Backend:
        if self.h5 is None or not self.h5.is_open():
            self.h5 = ext._Hdf5LazyFile(self.path)
        assert self.h5 is not None
        return self.h5

    def close_h5(self) -> None:
        if self.h5 is not None:
            if self.h5.is_open():
                self.h5.close()
            self.h5 = None

    def invalidate_caches(self) -> None:
        self.keys_cache = None
        self.mat45_cache.clear()


def wrap_mat45_value(matfile: MatFile, value: Any) -> Any:
    """Wrap an in-memory MAT4/MAT5 value in thin lazy-compatible proxies for API uniformity."""
    if isinstance(value, dict):
        return Mat45Struct(matfile, value)
    if isinstance(value, np.ndarray):
        if value.dtype == object:
            return Mat45Cell(matfile, value)
        if value.size == 1 and value.ndim <= 2:
            return value.item()
        return Mat45Array(matfile, value)
    if isinstance(value, list):
        return Mat45Cell(matfile, np.asarray(value, dtype=object))
    return value


def materialize_node(
    matfile: MatFile,
    node_info: tuple[Any, ...],
    fallback_top_var: str | None = None,
) -> Any:
    kind, payload, shape, extra = node_info
    if kind == "value":
        return payload
    if kind == "empty":
        dtype_str = extra or "float64"
        return np.empty(shape, dtype=dtype_str, order="F")
    if kind == "struct":
        return Hdf5Struct(matfile, payload, field_names=extra)
    if kind == "struct_array":
        return Hdf5Struct(matfile, payload, field_names=extra, array_shape=shape)
    if kind == "array":
        return Hdf5Array(matfile, payload, shape=shape, dtype_str=extra, is_char=False)
    if kind == "char_array":
        return Hdf5Array(matfile, payload, shape=shape, dtype_str="U", is_char=True)
    if kind == "cell":
        return Hdf5Cell(matfile, payload, shape=shape)
    if kind == "fallback":
        if fallback_top_var is not None:
            loaded = ext.loadmat(
                matfile._path, simplify_cells=True, variable_names=[fallback_top_var]
            )
            return loaded[fallback_top_var]
        raise NotImplementedError(f"Lazy reading is not supported for HDF5 node at '{payload}'")
    raise RuntimeError(f"Unknown HDF5 node kind: {kind!r}")


class MatNode:
    """Base class for lazy proxy nodes backed by an open MatFile."""

    def __init__(self, matfile: MatFile) -> None:
        self._file = matfile

    @property
    def _state(self) -> OpenState:
        return self._file._open

    @property
    def _h5(self) -> Hdf5Backend:
        return self._state.get_h5()


# ---------------------------------------------------------------------------
# MatArray: public base + Mat45Array (MAT4/5) / Hdf5Array (MAT7.3)
# ---------------------------------------------------------------------------


class MatArray(MatNode, ABC):
    """Lazy proxy for MATLAB numeric, logical, complex, or multi-row char arrays."""

    def __init__(self, matfile: MatFile, indexer: ShapeIndexer, dtype: np.dtype[Any]) -> None:
        super().__init__(matfile)
        self._indexer = indexer
        self._dtype = dtype

    @property
    def shape(self) -> tuple[int, ...]:
        return self._indexer.shape

    @property
    def dtype(self) -> np.dtype[Any]:
        return self._dtype

    @property
    def ndim(self) -> int:
        return self._indexer.ndim

    @property
    def size(self) -> int:
        return self._indexer.size

    def __len__(self) -> int:
        if not self._indexer.shape:
            raise TypeError("len() of unsized object")
        return self._indexer.shape[0]

    @abstractmethod
    def read(self) -> np.ndarray: ...

    @abstractmethod
    def __getitem__(self, key: Any) -> Any: ...

    def __array__(self, dtype: DTypeLike | None = None, copy: bool | None = None) -> np.ndarray:
        arr = self.read()
        if dtype is not None:
            return np.asarray(arr, dtype=dtype)
        return arr

    def __repr__(self) -> str:
        if self._file.closed:
            return "<MatArray (closed)>"
        return f"<MatArray shape={self._indexer.shape} dtype={self._dtype}>"


class Mat45Array(MatArray):
    """In-memory MatArray wrapper for MAT4/MAT5 cached variables."""

    def __init__(self, matfile: MatFile, data: np.ndarray) -> None:
        super().__init__(matfile, ShapeIndexer(data.shape, squeeze_ones=False), data.dtype)
        self._data = data

    def read(self) -> np.ndarray:
        _ = self._state
        return self._data.copy()

    def __getitem__(self, key: Any) -> Any:
        _ = self._state
        return self._data[key]


class Hdf5Array(MatArray):
    """HDF5-backed lazy MatArray for MAT7.3 datasets."""

    def __init__(
        self,
        matfile: MatFile,
        h5_path: str,
        *,
        shape: tuple[int, ...],
        dtype_str: str,
        is_char: bool = False,
    ) -> None:
        super().__init__(matfile, ShapeIndexer(shape, squeeze_ones=True), np.dtype(dtype_str))
        self._h5_path = h5_path
        self._is_char = is_char

    def read(self) -> np.ndarray:
        if self._is_char:
            return np.asarray(self._h5.read_char_rows(self._h5_path))
        plan = self._indexer.full_plan()
        arr = self._h5.read_slice(self._h5_path, plan.raw_starts, plan.raw_counts, plan.raw_steps)
        return plan.finalize(arr)

    def __getitem__(self, key: Any) -> Any:
        if self._is_char:
            return self.read()[key]
        plan = self._indexer.to_slice_plan(key)
        if plan is None:
            return self.read()[key]
        arr = self._h5.read_slice(self._h5_path, plan.raw_starts, plan.raw_counts, plan.raw_steps)
        return plan.finalize(arr)


# ---------------------------------------------------------------------------
# MatCell: public base + Mat45Cell (MAT4/5) / Hdf5Cell (MAT7.3)
# ---------------------------------------------------------------------------


class MatCell(MatNode, ABC):
    """Lazy proxy for MATLAB cell arrays. Slices return object ndarrays."""

    def __init__(self, matfile: MatFile, indexer: ShapeIndexer) -> None:
        super().__init__(matfile)
        self._indexer = indexer

    @property
    def shape(self) -> tuple[int, ...]:
        return self._indexer.shape

    @property
    def ndim(self) -> int:
        return self._indexer.ndim

    def __len__(self) -> int:
        return self._indexer.shape[0] if self._indexer.shape else 0

    @abstractmethod
    def read(self) -> np.ndarray: ...

    @abstractmethod
    def __getitem__(self, key: Any) -> Any: ...

    def __array__(self, dtype: DTypeLike | None = None, copy: bool | None = None) -> np.ndarray:
        arr = self.read()
        if dtype is not None:
            return np.asarray(arr, dtype=dtype)
        return arr

    def __repr__(self) -> str:
        if self._file.closed:
            return "<MatCell (closed)>"
        return f"<MatCell shape={self._indexer.shape}>"


class Mat45Cell(MatCell):
    """In-memory MatCell wrapper for MAT4/MAT5 cached cell arrays."""

    def __init__(self, matfile: MatFile, data: np.ndarray) -> None:
        super().__init__(matfile, ShapeIndexer(data.shape, squeeze_ones=False))
        self._data = data

    def read(self) -> np.ndarray:
        _ = self._state
        return self._data.copy()

    def __getitem__(self, key: Any) -> Any:
        _ = self._state
        val = self._data[key]
        if isinstance(key, (int, np.integer, tuple)) and not isinstance(val, np.ndarray):
            return wrap_mat45_value(self._file, val)
        if isinstance(val, np.ndarray) and val.ndim == 0:
            return wrap_mat45_value(self._file, val.item())
        return val


class Hdf5Cell(MatCell):
    """HDF5-backed lazy MatCell for MAT7.3 cell arrays."""

    def __init__(self, matfile: MatFile, h5_path: str, *, shape: tuple[int, ...]) -> None:
        super().__init__(matfile, ShapeIndexer(shape, squeeze_ones=True))
        self._h5_path = h5_path

    def _read_single(self, coords: list[int]) -> Any:
        node = self._h5.read_ref_item(self._h5_path, coords)
        return materialize_node(self._file, node)

    def __getitem__(self, key: Any) -> Any:
        raw_coords = self._indexer.to_raw_coords(key)
        if raw_coords is not None:
            return self._read_single(raw_coords)
        if isinstance(key, slice) and self._indexer.is_1d:
            plan = self._indexer.to_slice_plan(key)
            assert plan is not None
            nodes = self._h5.read_ref_slice(
                self._h5_path, plan.raw_starts, plan.raw_counts, plan.raw_steps
            )
            if plan.reverse_axes:
                nodes.reverse()
            return np.fromiter(
                (materialize_node(self._file, node) for node in nodes), dtype=object, count=len(nodes)
            )
        return self.read()[key]

    def read(self) -> np.ndarray:
        _ = self._state
        out = np.empty(self._indexer.shape, dtype=object, order="F")
        for idx, raw_coords in self._indexer.iter_coords():
            item = self._read_single(raw_coords)
            out[idx] = item.read() if hasattr(item, "read") else item
        return out


# ---------------------------------------------------------------------------
# MatStruct: public base + Mat45Struct (MAT4/5) / Hdf5Struct (MAT7.3)
# ---------------------------------------------------------------------------


class MatStruct(MatNode, Mapping[str, Any], ABC):
    """Lazy proxy for MATLAB structs (and struct arrays)."""

    def __init__(self, matfile: MatFile, array_indexer: ShapeIndexer | None = None) -> None:
        super().__init__(matfile)
        self._array_indexer = array_indexer

    @property
    def shape(self) -> tuple[int, ...]:
        if self._array_indexer is not None:
            return self._array_indexer.shape
        return (1, 1)

    @abstractmethod
    def _get_field_names(self) -> list[str]: ...

    @abstractmethod
    def read(self) -> Any: ...

    def __iter__(self) -> Iterator[str]:
        return iter(self._get_field_names())

    def __len__(self) -> int:
        if self._array_indexer is not None:
            return self._array_indexer.shape[0] if self._array_indexer.shape else 0
        return len(self._get_field_names())

    def __contains__(self, key: object) -> bool:
        if not isinstance(key, str):
            return False
        return key in self._get_field_names()

    def __repr__(self) -> str:
        if self._file.closed:
            return "<MatStruct (closed)>"
        if self._array_indexer is not None:
            return f"<MatStruct array shape={self._array_indexer.shape} fields={self._get_field_names()}>"
        return f"<MatStruct fields={self._get_field_names()}>"


class Mat45Struct(MatStruct):
    """In-memory MatStruct wrapper for MAT4/MAT5 cached dicts."""

    def __init__(self, matfile: MatFile, data: dict[str, Any]) -> None:
        super().__init__(matfile)
        self._data = data

    def _get_field_names(self) -> list[str]:
        _ = self._state
        return list(self._data.keys())

    def __getitem__(self, key: Any) -> Any:
        _ = self._state
        if not isinstance(key, str) or key not in self._data:
            raise KeyError(key)
        return wrap_mat45_value(self._file, self._data[key])

    def read(self) -> dict[str, Any]:
        _ = self._state
        return dict(self._data)


class Hdf5Struct(MatStruct):
    """HDF5-backed lazy MatStruct for MAT7.3 structs and struct arrays."""

    def __init__(
        self,
        matfile: MatFile,
        h5_path: str,
        *,
        field_names: list[str] | None = None,
        array_shape: tuple[int, ...] | None = None,
        element_coords: list[int] | None = None,
    ) -> None:
        super().__init__(
            matfile,
            ShapeIndexer(array_shape, squeeze_ones=True) if array_shape is not None else None,
        )
        self._h5_path = h5_path
        self._field_names = field_names
        self._element_coords = element_coords

    def _get_field_names(self) -> list[str]:
        _ = self._state
        if self._field_names is None:
            self._field_names = self._h5.list_group(self._h5_path)
        return self._field_names

    def __getitem__(self, key: Any) -> Any:
        if self._array_indexer is not None and not isinstance(key, str):
            _ = self._state
            coords = self._array_indexer.to_raw_coords(key)
            if coords is None:
                raise KeyError(key)
            return Hdf5Struct(
                self._file,
                self._h5_path,
                field_names=self._field_names,
                element_coords=coords,
            )

        if not isinstance(key, str):
            raise KeyError(key)

        child_path = f"{self._h5_path.rstrip('/')}/{key}"
        if self._element_coords is not None:
            if key not in self._get_field_names():
                raise KeyError(key)
            node = self._h5.read_ref_item(child_path, self._element_coords)
            return materialize_node(self._file, node)

        node = self._h5.get_node(child_path)
        return materialize_node(self._file, node)

    def read(self) -> Any:
        _ = self._state
        if self._array_indexer is not None:
            if self._array_indexer.is_1d:
                return [self[i].read() for i in range(self._array_indexer.shape[0])]
            out = np.empty(self._array_indexer.shape, dtype=object, order="F")
            for idx, _ in self._array_indexer.iter_coords():
                out[idx] = self[idx].read()
            return out
        result: dict[str, Any] = {}
        for k in self._get_field_names():
            v = self[k]
            result[k] = v.read() if hasattr(v, "read") else v
        return result


# ---------------------------------------------------------------------------
# MatFile & open_mat
# ---------------------------------------------------------------------------


class MatFile(MutableMapping[str, Any]):
    """Context-managed MAT file supporting lazy/eager reading and top-level variable writing."""

    def __init__(
        self,
        file_name: str | os.PathLike[str],
        mode: MatMode = "r",
        *,
        load: LoadMode = "lazy",
        version: MatVersion = "5",
        do_compression: bool = True,
    ) -> None:
        if mode not in ("r", "w", "a", "r+"):
            raise ValueError(f"Invalid mode {mode!r}; expected 'r', 'w', 'a', or 'r+'")
        if load not in ("lazy", "eager"):
            raise ValueError(f"Invalid load strategy {load!r}; expected 'lazy' or 'eager'")
        if version not in ("4", "5", "7.3"):
            raise ValueError(f"Invalid MAT version {version!r}; expected '4', '5', or '7.3'")

        self._path = os.fspath(file_name)
        self._mode: MatMode = mode
        self._load: LoadMode = load
        self._do_compression = do_compression

        exists = Path(self._path).exists()

        if mode in ("r", "r+"):
            if not exists:
                raise FileNotFoundError(f"No such MAT file: {self._path!r}")
            self._version: MatVersion = ext._detect_mat_version(self._path)
        elif mode == "w":
            ext._mat_create(self._path, version)
            self._version = version
        else:  # mode == "a"
            if not exists:
                ext._mat_create(self._path, version)
                self._version = version
            else:
                self._version = ext._detect_mat_version(self._path)

        eager_data: dict[str, Any] | None = None
        if load == "eager":
            if mode == "w" or (mode == "a" and not exists):
                eager_data = {}
            else:
                eager_data = ext.loadmat(self._path, simplify_cells=True)

        self._state: OpenState | None = OpenState(path=self._path, eager_data=eager_data)

    @property
    def path(self) -> str:
        return self._path

    @property
    def mode(self) -> MatMode:
        return self._mode

    @property
    def load(self) -> LoadMode:
        return self._load

    @property
    def version(self) -> MatVersion:
        return self._version

    @property
    def closed(self) -> bool:
        return self._state is None

    @property
    def _open(self) -> OpenState:
        if self._state is None:
            raise ValueError("I/O operation on closed MatFile")
        return self._state

    @property
    def _writable(self) -> OpenState:
        st = self._open
        if self._mode == "r":
            raise PermissionError(f"MatFile {self._path!r} is opened read-only")
        return st

    def _list_keys(self) -> list[str]:
        st = self._open
        if st.eager_data is not None:
            return list(st.eager_data.keys())
        if st.keys_cache is not None:
            return st.keys_cache
        if self._version == "7.3":
            keys = st.get_h5().list_group("/")
        else:
            infos = ext.whosmat(self._path, appendmat=False)
            keys = [name for name, _, _ in infos]
        st.keys_cache = keys
        return keys

    def __iter__(self) -> Iterator[str]:
        return iter(self._list_keys())

    def __len__(self) -> int:
        return len(self._list_keys())

    def __contains__(self, key: object) -> bool:
        if not isinstance(key, str):
            return False
        return key in self._list_keys()

    def __getitem__(self, key: str) -> Any:
        st = self._open
        if not isinstance(key, str):
            raise KeyError(key)
        if st.eager_data is not None:
            return st.eager_data[key]
        if self._version == "7.3":
            node = st.get_h5().get_node(f"/{key}")
            return materialize_node(self, node, fallback_top_var=key)
        # MAT4 / MAT5: lazy per top-level variable, cached in memory
        if key not in st.mat45_cache:
            loaded = ext.loadmat(self._path, simplify_cells=True, variable_names=[key])
            if key not in loaded:
                raise KeyError(key)
            st.mat45_cache[key] = loaded[key]
        return wrap_mat45_value(self, st.mat45_cache[key])

    def __setitem__(self, key: str, value: Any) -> None:
        st = self._writable
        if not isinstance(key, str) or not key:
            raise ValueError("Variable name must be a non-empty string")
        st.close_h5()
        ext._mat_write_var(self._path, key, value, do_compression=self._do_compression)
        if st.eager_data is not None:
            loaded = ext.loadmat(self._path, simplify_cells=True, variable_names=[key])
            st.eager_data[key] = loaded[key]
        st.invalidate_caches()

    def __delitem__(self, key: str) -> None:
        st = self._writable
        if key not in self._list_keys():
            raise KeyError(key)
        st.close_h5()
        deleted = ext._mat_delete_var(self._path, key)
        if not deleted:
            raise KeyError(key)
        if st.eager_data is not None:
            st.eager_data.pop(key, None)
        st.invalidate_caches()

    def read(self) -> dict[str, Any]:
        st = self._open
        if st.eager_data is not None:
            return dict(st.eager_data)
        return ext.loadmat(self._path, simplify_cells=True)

    def close(self) -> None:
        if self._state is not None:
            self._state.close_h5()
            self._state = None

    def __enter__(self) -> MatFile:
        _ = self._open
        return self

    def __exit__(self, exc_type: Any, exc_val: Any, exc_tb: Any) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

    def __repr__(self) -> str:
        state = "closed" if self.closed else f"mode={self._mode!r} load={self._load!r} version={self._version!r}"
        return f"<MatFile {self._path!r} ({state})>"


def open_mat(
    file_name: str | os.PathLike[str],
    mode: MatMode = "r",
    *,
    load: LoadMode = "lazy",
    version: MatVersion = "5",
    do_compression: bool = True,
) -> MatFile:
    """Open a MAT file (MAT4, MAT5, or MAT7.3) with lazy/eager reading and top-level writing."""
    return MatFile(
        file_name,
        mode=mode,
        load=load,
        version=version,
        do_compression=do_compression,
    )
