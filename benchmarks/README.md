# pymatio benchmarks

Build the native extension as described in the [project README](../README_en.md). Run the following commands from the repository root on Linux.

## Save a baseline

```bash
uv sync --locked --dev --no-install-project
uv run --no-sync python benchmarks/download_datasets.py
benchmarks/run.sh --benchmark-save=before
```

The downloader verifies the SHA-256 checksums of four public Zenodo datasets. Skip the download to run only synthetic benchmarks when no datasets are present.

## Compare results

Rebuild the extension after making changes, then compare against the latest local baseline on the same machine.

```bash
benchmarks/run.sh --benchmark-compare
```

Baselines are stored in `benchmarks/baselines/`. Use `--benchmark-compare=0002` to select a specific run.

## Check for regressions

The following command fails if the minimum runtime of any selected benchmark increases by more than 15%. It excludes two high-variance MAT 7.3 cases, uncompressed numeric reads and selective loads. Both are included in the full comparison above.

```bash
benchmarks/run.sh --benchmark-compare -m 'not noisy' --benchmark-compare-fail=min:15%
```
