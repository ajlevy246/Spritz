#!/usr/bin/env bash
# run_bvh_experiments.sh - reproduce the report experiments for the
# concurrent BVH project.
#
# Usage:
#   scripts/run_bvh_experiments.sh          run the full suite of benchmarks (may take ~15 mins)
#   scripts/run_bvh_experiments.sh --quick  smaller run (~5 mins)
#
# Writes CSV data to concurrent_bvh/data/<name>.csv and logs to <name>.log.
#
#   refit.csv              experiment 2: sequential / rebuild / barrier /
#                          atomic-arrival refit for varying worker counts
#
#   linear.csv             experiment 1: linear scan vs BVH (time, prim
#                          tests, node visits, hits, sampled-ray equivalence)
#
#   scale.csv              experiment 3: render scalability
#
#   animate_k1.csv         experiments 4/5 (K=1): all soup sizes and all
#                          three rebuild strategies
#
#   animate_degrade.csv    experiment 4: how fast does BVH quality degrade: rebuild
#                          only at load time every few frames.
#
#   animate_ksweep_kK.csv  refit-vs-rebuild crossover: rebuild period K
#                          sweep on medium (sync vs async)
#
#   animate_model.csv      animated workload with the dope Koenigsegg car mesh.
#
#   reclaim_publish.csv    experiment 6: compute the overhead from:
#                          acquire / pure-exchange / publish-with-destruction
#
#   reclaim_destroy.csv    experiment 6: MeshVersion destruction vs size
#
#   reclaim_readers_dD.csv experiment 6: timed publisher and readers holding
#                          each version.
#
# This script runs benchmarks, but not correctness tests. Run
# `make test` separately.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

DATA=concurrent_bvh/data
mkdir -p "$DATA"

QUICK=0
case "${1:-}" in
    "") ;;
    --quick) QUICK=1 ;;
    *) echo "usage: $0 [--quick]" >&2; exit 2 ;;
esac

if [ "$QUICK" -eq 1 ]; then
    FRAMES=32
    REFIT_REPS=2
    LINEAR_REPS=1
    SCALE_REPS=2
    PUBLISH_OPS=200
    DESTROY_REPS=3
    READERS_FRAMES=24
else
    FRAMES=240
    REFIT_REPS=15
    LINEAR_REPS=3
    SCALE_REPS=9
    PUBLISH_OPS=2000
    DESTROY_REPS=9
    READERS_FRAMES=200
fi

# run_bench NAME CMD... - CSV to $DATA/NAME.csv, stderr to $DATA/NAME.log.
run_bench() {
    local name="$1"; shift
    local t0=$SECONDS
    echo "== $name: $* "
    if ! "$@" >"$DATA/$name.csv" 2>"$DATA/$name.log"; then
        echo "FAILED: $name - see $DATA/$name.log" >&2
        return 1
    fi
    echo "   ok in $((SECONDS - t0))s -> $DATA/$name.csv"
}

SUITE_START=$SECONDS

# ----- metadata (compiler, flags, CPU, git state) -----
echo "== metadata -> $DATA/metadata.txt"
{
    echo "date:       $(date -Is)"
    echo "uname:      $(uname -a)"
    echo "git commit: $(git rev-parse HEAD)"
    echo "git state:  $(git status --porcelain | wc -l) files modified/untracked"
    echo "cpu model:  $(lscpu | sed -n 's/^Model name:[[:space:]]*//p')"
    echo "nproc:      $(nproc)"
    echo "compiler:   $(g++ --version | sed -n '1p')"
    echo "cxxflags:   $(sed -n 's/^CXXFLAGS[[:space:]]*:=//p' Makefile)"
    echo "ldflags:    $(sed -n 's/^LDFLAGS[[:space:]]*:=//p' Makefile)"
} >"$DATA/metadata.txt"
sed 's/^/   /' "$DATA/metadata.txt"

# ----- build the harness -----
echo "== build: make benchmark"
if ! make benchmark; then
    echo "FAILED: make benchmark" >&2
    exit 1
fi

# ----- experiment 2: refit synchronization strategies -----
run_bench refit build/benchmark --reps "$REFIT_REPS"

# ----- experiment 1: linear scan vs BVH -----
run_bench linear build/benchmark linear --reps "$LINEAR_REPS"

# ----- experiment 3: render scalability -----
run_bench scale build/benchmark scale --reps "$SCALE_REPS"

# ----- experiments 4+5 headline: K=1, all sizes, all strategies -----
run_bench animate_k1 build/benchmark animate --frames "$FRAMES"

# ----- experiment 4: degradation without rebuilds -----
run_bench animate_degrade build/benchmark animate --frames "$FRAMES" \
    --rebuild-period 1000000 --modes refit,sync --size medium,large

# ----- refit-vs-rebuild crossover: rebuild period K sweep -----
for K in 1 2 4 8 16 32; do
    run_bench "animate_ksweep_k$K" build/benchmark animate \
        --frames "$FRAMES" --rebuild-period "$K" --modes sync,async \
        --size medium
done

# ----- real mesh animated workload -----
run_bench animate_model build/benchmark animate --frames "$FRAMES" \
    --model assets/objects/Koenigsegg.obj

# ----- experiment 6: reclamation -----
run_bench reclaim_publish build/benchmark reclaim --phase publish \
    --ops "$PUBLISH_OPS"
run_bench reclaim_destroy build/benchmark reclaim --phase destroy \
    --reps "$DESTROY_REPS"
for D in 0 1 4 16; do
    run_bench "reclaim_readers_d$D" build/benchmark reclaim --phase readers \
        --delay "$D" --frames "$READERS_FRAMES" --period-us 10000
done

echo "all runs complete in $((SECONDS - SUITE_START))s; data in $DATA/"