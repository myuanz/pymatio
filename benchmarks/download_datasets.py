"""Download public real-world MAT v5 and v7.3 datasets for benchmarks.

Files are stored in benchmarks/data/ (ignored by git via *.mat).
"""

from __future__ import annotations

import hashlib
import shutil
import sys
import urllib.request
from pathlib import Path

DATA_DIR = Path(__file__).parent / "data"

DATASETS = {
    "v5_ferrite_n87.mat": (
        "https://zenodo.org/api/records/7368936/files/N87_variable_temperature.mat/content",
        "a5cd58ef9bce4c251559aa82a125946cb7c69be40fd8259e668e0b2d2a3b094d",
    ),
    "v5_wavefront_dmd.mat": (
        "https://zenodo.org/api/records/24926843/files/phithataftercali.mat/content",
        "5561a985a9b529e973b98c3a498577d8257743be5b41d4d4f111c7f3048451bf",
    ),
    "v73_connectome_fig1.mat": (
        "https://zenodo.org/api/records/10150880/files/Fig1-1_sourceData.mat/content",
        "de58ee5cf51556114b931147b4520257eac8550afc4760a86227e5e5cdf474cb",
    ),
    "v73_saipan_acoustic.mat": (
        "https://zenodo.org/api/records/7478537/files/Saipan_A_01_Md.mat/content",
        "add77471bb62d8d4509fbf395a674a1187bcafc012c15a98e67ced740358d585",
    ),
}


def verify(path: Path, expected: str) -> None:
    if hashlib.sha256(path.read_bytes()).hexdigest() != expected:
        raise ValueError(f"SHA256 mismatch for {path}. Run download_datasets.py --force")


def download_all(force: bool = False) -> None:
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    for name, (url, expected) in DATASETS.items():
        dest = DATA_DIR / name
        if dest.exists() and not force:
            verify(dest, expected)
            print(f"[ok] {name}")
            continue
        print(f"[get] {name} <- {url}", flush=True)
        req = urllib.request.Request(url, headers={"User-Agent": "pymatio-benchmark/1.0"})
        tmp = dest.with_suffix(".mat.part")
        with urllib.request.urlopen(req, timeout=120) as resp, tmp.open("wb") as out:
            shutil.copyfileobj(resp, out)
        verify(tmp, expected)
        tmp.replace(dest)


if __name__ == "__main__":
    download_all(force="--force" in sys.argv)
