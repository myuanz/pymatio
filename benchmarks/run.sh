#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."

cpu=${BENCH_CPU:-}
if [[ -z "$cpu" ]]; then
    cpu=$(uv run --no-sync python - <<'PY'
import os
from pathlib import Path

allowed = os.sched_getaffinity(0)
root = Path("/sys/devices/system/cpu")
core_list = Path("/sys/bus/event_source/devices/cpu_core/cpus")
if core_list.exists():
    performance = set()
    for part in core_list.read_text().strip().split(","):
        bounds = part.split("-")
        performance.update(range(int(bounds[0]), int(bounds[-1]) + 1))
    allowed = (allowed & performance) or allowed
elif (root / f"cpu{min(allowed)}/cpu_capacity").exists():
    capacity = {i: int((root / f"cpu{i}/cpu_capacity").read_text()) for i in allowed}
    highest = max(capacity.values())
    allowed = {i for i, value in capacity.items() if value == highest}

# Count SMT siblings as one physical core.
cores = {}
for i in sorted(allowed):
    siblings = root / f"cpu{i}/topology/thread_siblings_list"
    cores.setdefault(siblings.read_text().strip() if siblings.exists() else i, i)
cpus = list(cores.values())
print(cpus[1] if len(cpus) > 1 else cpus[0])
PY
)
fi

work=$(mktemp -d /dev/shm/pymatio.XXXXXXXX)
trap 'rm -rf "$work"' EXIT
export TMPDIR="$work" OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1
echo "Benchmark CPU: $cpu"
taskset -c "$cpu" uv run --no-sync python -m pytest benchmarks/test_bench.py \
    --basetemp="$work/pytest" --benchmark-storage=benchmarks/baselines \
    --benchmark-columns=min,median,rounds "$@"
