# pLua overhead benchmark

The SIGPROF / Windows process-CPU timer backend always installs Lua
`call`/`return` hooks so a long C call can be charged to its Lua caller via a
boundary snapshot. That cost is workload-dependent: tight arithmetic loops pay
mostly for the periodic count hook; call-heavy code pays for a stack walk on
every Lua call and return.

## How to run

```shell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build -j
./bin/overhead_bench          # default: 3 median repeats
./bin/overhead_bench 5        # more repeats
```

`ctest -R OverheadBenchSmoke` runs a single-repeat smoke (no pass/fail
thresholds). Re-run the binary on your machine before treating the ratios
below as a budget.

Workloads:

- **idle** — a long numeric `for` loop with almost no Lua calls
- **deep_stack** — a 40-frame Lua closure chain, then a tight loop at the leaf
- **call_heavy** — hundreds of thousands of tiny Lua function calls

Modes:

- **baseline** — profiler off
- **count** — `LUA_MASKCOUNT` only (no call/return snapshots; C time is not measured)
- **tick** — SIGPROF / Windows process-CPU timer with call/return snapshots (default)

## Snapshot (this box)

Measured 2026-12-01, Asia/Shanghai, Linux x86_64, Lua 5.4.7, g++ 14, Release
(`-O3`). Median of 3 wall-clock runs. These numbers are **not** CI gates.

| workload    | baseline | count     | tick      | count × | tick × |
|-------------|----------|-----------|-----------|---------|--------|
| idle        | 0.034 s  | 0.098 s   | 0.098 s   | ~2.8×   | ~2.8×  |
| deep_stack  | 0.002 s  | 0.006 s   | 0.006 s   | ~3.4×   | ~3.5×  |
| call_heavy  | 0.009 s  | 0.028 s   | 1.38 s    | ~3.1×   | ~150×  |

The call-heavy + tick case is the expensive one: every Lua call and return
walks the debug stack. Raising `cpu_interval_ms` does **not** remove that hook
cost. To profile call-heavy code more cheaply, use `cpu_backend = "count"` (no
C-time attribution) or reduce the call rate of the workload being sampled.

A second run on the same machine can move the tick/call-heavy ratio around
(tens to ~150×) because hook time dominates a short burst; the other ratios
stay near 3×. Use the table as an order-of-magnitude guide, not a SLA.
