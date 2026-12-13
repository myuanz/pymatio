from __future__ import annotations

from collections.abc import Iterator
from dataclasses import dataclass
from typing import Any

import numpy as np


def is_int_index(obj: Any) -> bool:
    return isinstance(obj, (int, np.integer)) and not isinstance(obj, bool)


def normalize_axis_index(idx: int, dim: int) -> int:
    if idx < 0:
        idx += dim
    if idx < 0 or idx >= dim:
        raise IndexError(f"index {idx} is out of bounds for axis with size {dim}")
    return idx


@dataclass(frozen=True)
class SlicePlan:
    """Resolved HDF5 hyperslab coordinates and post-processing instructions."""

    raw_starts: list[int]
    raw_counts: list[int]
    raw_steps: list[int]
    raw_squeeze: tuple[int, ...]
    reverse_axes: tuple[int, ...]
    newaxis_positions: tuple[int, ...]

    def finalize(self, arr: np.ndarray) -> Any:
        if self.raw_squeeze:
            arr = np.squeeze(arr, axis=self.raw_squeeze)
        for pos in self.newaxis_positions:
            arr = np.expand_dims(arr, axis=pos)
        for ax in self.reverse_axes:
            arr = np.flip(arr, axis=ax)
        if isinstance(arr, np.ndarray) and arr.ndim == 0:
            return arr.item()
        return arr


class ShapeIndexer:
    """Maps between raw MATLAB dimensions and squeezed logical dimensions for indexing/slicing."""

    def __init__(self, raw_shape: tuple[int, ...], *, squeeze_ones: bool = True) -> None:
        self.raw_shape: tuple[int, ...] = tuple(raw_shape)
        if squeeze_ones:
            kept = [(i, d) for i, d in enumerate(self.raw_shape) if d != 1]
            if kept:
                self.kept_axes: tuple[int, ...] = tuple(i for i, _ in kept)
                self.shape: tuple[int, ...] = tuple(d for _, d in kept)
            else:
                self.kept_axes = tuple(range(len(self.raw_shape)))
                self.shape = self.raw_shape
        else:
            self.kept_axes = tuple(range(len(self.raw_shape)))
            self.shape = self.raw_shape
        self.dropped_axes: tuple[int, ...] = tuple(
            i for i in range(len(self.raw_shape)) if i not in self.kept_axes
        )

    @property
    def ndim(self) -> int:
        return len(self.shape)

    @property
    def size(self) -> int:
        total = 1
        for d in self.shape:
            total *= d
        return total

    @property
    def is_1d(self) -> bool:
        return len(self.shape) == 1

    def logical_to_raw(self, logical_coords: list[int]) -> list[int]:
        raw = [0] * len(self.raw_shape)
        for logical_ax, raw_ax in enumerate(self.kept_axes):
            raw[raw_ax] = logical_coords[logical_ax]
        return raw

    def to_raw_coords(self, key: Any) -> list[int] | None:
        """Resolve a single-element index (int for 1D, or int-tuple of len == ndim) to raw coords."""
        if is_int_index(key):
            if not self.is_1d:
                raise IndexError(f"1D index is only valid for 1D shape, got shape {self.shape}")
            idx = normalize_axis_index(int(key), self.shape[0])
            return self.logical_to_raw([idx])

        if isinstance(key, tuple) and len(key) == self.ndim and all(is_int_index(k) for k in key):
            logical = [normalize_axis_index(int(k), d) for k, d in zip(key, self.shape)]
            return self.logical_to_raw(logical)

        return None

    def to_1d_slice_coords(self, key: slice) -> list[list[int]] | None:
        if not self.is_1d:
            return None
        return [self.logical_to_raw([i]) for i in range(*key.indices(self.shape[0]))]

    def iter_coords(self) -> Iterator[tuple[tuple[int, ...], list[int]]]:
        for idx in np.ndindex(self.shape):
            yield idx, self.logical_to_raw(list(idx))

    def full_plan(self) -> SlicePlan:
        return SlicePlan(
            raw_starts=[0] * len(self.raw_shape),
            raw_counts=list(self.raw_shape),
            raw_steps=[1] * len(self.raw_shape),
            raw_squeeze=self.dropped_axes,
            reverse_axes=(),
            newaxis_positions=(),
        )

    def to_slice_plan(self, key: Any) -> SlicePlan | None:
        """Resolve basic NumPy indexing into a SlicePlan, or None for advanced indexing."""
        ndim = self.ndim
        key_tuple: tuple[Any, ...] = key if isinstance(key, tuple) else (key,)

        ellipsis_count = sum(1 for k in key_tuple if k is Ellipsis)
        if ellipsis_count > 1:
            raise IndexError("an index can only have a single ellipsis ('...')")

        non_new_count = sum(1 for k in key_tuple if k is not None and k is not Ellipsis)
        if ellipsis_count == 1:
            expand_n = ndim - non_new_count
            if expand_n < 0:
                raise IndexError(f"too many indices for array: array is {ndim}-dimensional")
            expanded: list[Any] = []
            for k in key_tuple:
                if k is Ellipsis:
                    expanded.extend([slice(None)] * expand_n)
                else:
                    expanded.append(k)
            key_tuple = tuple(expanded)
        else:
            if non_new_count > ndim:
                raise IndexError(
                    f"too many indices for array: array is {ndim}-dimensional, but {non_new_count} were indexed"
                )
            if non_new_count < ndim:
                key_tuple = key_tuple + (slice(None),) * (ndim - non_new_count)

        raw_ndim = len(self.raw_shape)
        raw_starts = [0] * raw_ndim
        raw_counts = [1] * raw_ndim
        raw_steps = [1] * raw_ndim
        squeeze_raw: list[int] = list(self.dropped_axes)
        reverse_axes: list[int] = []
        newaxis_positions: list[int] = []

        axis = 0
        out_axis = 0
        for k in key_tuple:
            if k is None:
                newaxis_positions.append(out_axis)
                out_axis += 1
                continue
            if is_int_index(k):
                raw_ax = self.kept_axes[axis]
                raw_starts[raw_ax] = normalize_axis_index(int(k), self.shape[axis])
                raw_counts[raw_ax] = 1
                raw_steps[raw_ax] = 1
                squeeze_raw.append(raw_ax)
                axis += 1
                continue
            if isinstance(k, slice):
                raw_ax = self.kept_axes[axis]
                start, stop, step = k.indices(self.shape[axis])
                if step > 0:
                    count = 0 if start >= stop else (stop - start + step - 1) // step
                    eff_start = 0 if count == 0 else start
                    raw_starts[raw_ax] = eff_start
                    raw_counts[raw_ax] = count
                    raw_steps[raw_ax] = step
                else:
                    pos_step = -step
                    count = 0 if start <= stop else (start - stop + pos_step - 1) // pos_step
                    eff_start = 0 if count == 0 else start - (count - 1) * pos_step
                    raw_starts[raw_ax] = eff_start
                    raw_counts[raw_ax] = count
                    raw_steps[raw_ax] = pos_step
                    reverse_axes.append(out_axis)
                axis += 1
                out_axis += 1
                continue
            return None

        return SlicePlan(
            raw_starts=raw_starts,
            raw_counts=raw_counts,
            raw_steps=raw_steps,
            raw_squeeze=tuple(sorted(set(squeeze_raw))),
            reverse_axes=tuple(reverse_axes),
            newaxis_positions=tuple(newaxis_positions),
        )
