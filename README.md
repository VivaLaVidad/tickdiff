# tickdiff

[![CI](https://github.com/VivaLaVidad/tickdiff/actions/workflows/ci.yml/badge.svg)](https://github.com/VivaLaVidad/tickdiff/actions/workflows/ci.yml)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![CMake](https://img.shields.io/badge/CMake-3.20%2B-064F8C?logo=cmake&logoColor=white)
![License](https://img.shields.io/badge/License-MIT-blue.svg)

Deterministic gameplay frame-trace desync bisector, IEEE-754 bit-level drift classifier, and Zeller `ddmin` input shrinker written in zero-dependency C++20, with a minimal stdio MCP bridge for AI Game QA agents.

## Problem

When an automated game QA bot replays 50,000+ frames (or cross-validates a Python combat prototype against a native C++ shipping build) and diverges at tick `#49,157`:

1. Dumping raw per-frame component logs blows up LLM context budgets and hides the root mutation under tens of thousands of cascaded downstream diffs.
2. Comparing floats with naive `abs(a - b) < eps` misses lockstep-fatal `-0.0f` vs `+0.0f` sign flips (e.g. `1.0f / x` becoming `-Inf` vs `+Inf`) and `NaN` propagation, while flagging harmless 1–2 ULP cross-compiler FMA rounding drift.
3. Reproducing the bug requires shrinking noisy bot input traces down to the minimal causal sequence.

## How It Works

1. **Two-Level Cumulative Merkle Prefix Bisection (`O(log N)` probes)**
   - Every 12-byte `FieldSample` is hashed over exact IEEE-754 bit patterns (`std::bit_cast<uint32_t>`) with SplitMix64 mixing.
   - `TraceLog` stores cumulative prefix hashes per 64-frame block and per frame. Searching 65,536 frames requires `<= 16` hash comparisons (`10` block probes + `6` in-block frame probes).
2. **Bit-Level Drift Classifier (`classify_float_drift`)**

   | `DriftKind` | Condition | Typical Game Root Cause |
   | :--- | :--- | :--- |
   | `SignedZeroFlip` | `a == 0.0f && b == 0.0f && bits(a) != bits(b)` | `+0.0f` vs `-0.0f` dividing into `+Inf`/`-Inf` in lockstep |
   | `NaNIntroduced` | `std::isnan(a) || std::isnan(b)` | Zero-length vector normalization or unguarded `sqrt` |
   | `SubUlpDrift` | `ulp_distance(a, b) <= max_ulp` | Cross-compiler/CPU FMA rounding drift (filtered when `max_ulp > 0`) |
   | `ValueDivergence` | `ulp_distance > max_ulp` or `Inf` mismatch | True gameplay logic or config parity bug |
   | `EntityLayoutMismatch` | Different `entity_id`, `field_id`, or sample count | Spawner order mismatch or non-deterministic container iteration |

3. **Zeller's `ddmin` Input Shrinker**
   - Generic C++20 `ddmin_shrink<Cmd>` reduces long failing bot input replays to a 1-minimal reproducing subsequence (e.g., 120 noisy inputs down to the exact 3-action causal trigger `[Dash, GuardCancel, HeavySlash]`).
4. **Compact JSON Output + Stdio MCP Server**
   - `mcp/tickdiff_mcp.py` exposes `tickdiff_diff` and `tickdiff_bench` over stdio JSON-RPC 2.0 so QA agents receive a ~300-byte root-cause payload instead of tens of megabytes of raw logs (`>99.9%` byte reduction on 65k-frame benchmarks).

## Build & Run

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure

# Built-in 65,536-frame x 16-entity Merkle bisection + 128-input ddmin benchmark
./build/tickdiff bench

# Compare two binary .tdf trace files (exit code: 0 = equal, 2 = diverged, 1 = error)
./build/tickdiff diff baseline.tdf candidate.tdf --max-ulp 0
```

Compiled cleanly with zero warnings under `-Wall -Wextra -Wpedantic -Werror` (GCC on Ubuntu) and `/W4 /permissive-` (MSVC on Windows) in GitHub Actions.

## Repository Layout

- `include/tickdiff/tickdiff.hpp` — public C++20 API, POD snapshot structs, `ddmin_shrink` template
- `src/tickdiff.cpp` — SplitMix64 Merkle prefix index, IEEE-754 ULP math, `.tdf` binary codec, JSON formatter
- `src/main.cpp` — `diff` and `bench` CLI entrypoints
- `tests/test_tickdiff.cpp` — 6 deterministic tests (active in `Release` builds via `TD_CHECK`)
- `mcp/tickdiff_mcp.py` — zero-dependency stdio JSON-RPC 2.0 MCP wrapper

## Fit with Companion Projects

- **[AegisForge](https://github.com/VivaLaVidad/AegisForge)** — UE 5.9 AI Agent toolchain & 400-run Paired CRN QA (Python). `tickdiff` targets the Python-prototype-to-C++20 shipping parity gate and replay triage step.
- **[OpsPilot](https://github.com/VivaLaVidad/OpsPilot)** — Multi-agent service desk backend with idempotency ledger, CAS locking, and HTTP MCP server.
