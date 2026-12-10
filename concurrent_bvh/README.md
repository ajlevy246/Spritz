# Concurrent BVH - Spring 2026 ECE 5510 Final Project

The goal of this project was to first extend the Spritz raytracer with a robust Bounded Volume Hierarchy (BVH), and then to explore how far the spatial acceleration structure could be pushed (performance-wise) with concurrent refit/asynchronous rebuilds.

> **See the project report [here](./concurrent_bvh.pdf)**

## Reproducing the Experiments

Run with:

```bash
scripts/run_bvh_experiments.sh          # full suite of benchmarks, ~10 mins on 32 cores
scripts/run_bvh_experiments.sh --quick  # smaller test (shrunk frames/reps), ~3 mins on 32 cores.
```

The script compiles the benchmark with the Makefile, then runs each experiment. 
- Raw CSV data goes to `concurrent_bvh/data/<name>.csv`
- Logs go to `concurrent_bvh/data/<name>.log`

| File | Experiment |
| ---- | ---------- |
| `linear.csv` | 1: linear scan vs BVH traversal |
| `refit.csv` | 2: sequential / rebuild / barrier / atomic-arrival refit |
| `scale.csv` | 3: render scalability (worker-count sweep) |
| `animate_k1.csv` | 4+5: animated workload (K=1): refit vs sync vs async |
| `animate_degrade.csv` | 4: BVH quality degradation without rebuilds |
| `animate_ksweep_kK.csv` | 4: refit vs. rebuild |
| `animate_model.csv` | workload with a real mesh (Koenigsegg car model) |
| `reclaim_publish.csv` | 6: acquire / publish overheads |
| `reclaim_destroy.csv` | 6: version destruction cost vs size |
| `reclaim_readers_dD.csv` | 6: delayed readers, deferred destruction |

## Reproducing the Figures

The figures were generated from the CSV data with Python. Activate a Python venv and pip install `matplotlib`. 
Then, generate the figures (writing to `concurrent_bvh/figures/`) with `python scripts/make_figures.py`. 

## Benchmark Harness

The experiment harness is: [`src/benchmark.cpp`](../src/benchmark.cpp). Compile with `make benchmark`. 
Use the `-h` command to see its options.