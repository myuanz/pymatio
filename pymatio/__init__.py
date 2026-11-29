import importlib.util
import sys
import sysconfig
from pathlib import Path


def _load_extension():
    ext_suffix = sysconfig.get_config_var("EXT_SUFFIX") or ""
    pkg_dir = Path(__file__).parent

    # 1. Installed wheel / in-place package directory (exact match first)
    direct_names = []
    if ext_suffix:
        direct_names.append(f"libpymatio{ext_suffix}")
        if sys.version_info >= (3, 12):
            abi3_suffix = ext_suffix.replace(f"3{sys.version_info.minor}", "312")
            if abi3_suffix != ext_suffix:
                direct_names.append(f"libpymatio{abi3_suffix}")
    direct_names.extend(["libpymatio.abi3.so", "libpymatio.pyd"])

    candidates = [pkg_dir / name for name in dict.fromkeys(direct_names)]
    existing_direct = [p for p in candidates if p.is_file()]

    # 2. Fallback to local CMake build directories (newest mtime first)
    if existing_direct:
        ordered = existing_direct
    else:
        build_root = pkg_dir.parent / "build"
        fallback = []
        if build_root.is_dir():
            search_dirs = [build_root]
            for sub in build_root.iterdir():
                if sub.is_dir():
                    search_dirs.append(sub)
                    rel = sub / "Release"
                    if rel.is_dir():
                        search_dirs.append(rel)
            for d in search_dirs:
                for name in dict.fromkeys(direct_names):
                    p = d / name
                    if p.is_file():
                        fallback.append(p)
        ordered = sorted(set(fallback), key=lambda p: p.stat().st_mtime, reverse=True)

    for target in ordered:
        spec = importlib.util.spec_from_file_location("pymatio.libpymatio", target)
        if spec is None or spec.loader is None:
            continue
        mod = importlib.util.module_from_spec(spec)
        sys.modules["pymatio.libpymatio"] = mod
        spec.loader.exec_module(mod)
        return mod

    raise RuntimeError(
        f"Failed to load pymatio native extension. Searched in {pkg_dir} and local build directories."
    )


_ext = _load_extension()
loadmat = _ext.loadmat
savemat = _ext.savemat
whosmat = _ext.whosmat
get_library_version = _ext.get_library_version

del _ext, importlib, sys, sysconfig, Path

__all__ = [
    "loadmat",
    "savemat",
    "whosmat",
    "get_library_version",
]
