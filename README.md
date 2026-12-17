# `bpath-pg`

**Span-independent, exact C99 shortest-path, sub-millisecond isochrone, OD cost matrix, and Voronoi catchment routing extension for PostgreSQL (15–18) — powered by [`bpath`](https://github.com/danalec/bpath) and verified with 8 Lean 4 theorems.**

[![CI](https://github.com/danalec/bpath-pg/actions/workflows/ci.yml/badge.svg)](https://github.com/danalec/bpath-pg/actions/workflows/ci.yml)
[![CodeQL](https://github.com/danalec/bpath-pg/actions/workflows/codeql.yml/badge.svg)](https://github.com/danalec/bpath-pg/actions/workflows/codeql.yml)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache--2.0-blue.svg)](LICENSE)

`bpath-pg` is a drop-in companion / high-throughput C99 backend for PostgreSQL routing tables using standard **pgRouting** edge schemas (`id, source, target, cost [, reverse_cost]`). It replaces Boost.Graph's pointer-heavy `adjacency_list` and binary heap with:

1. **Compact 2-pass CSR + 64-bit Open-Addressing Hash Map** (`BIGINT -> uint32_t`, supporting arbitrary signed 64-bit OpenStreetMap IDs) fed by a batched 65,536-row SPI cursor.
2. **Exact [`bpath`](https://github.com/danalec/bpath) Engine** (adaptive 2-level bitmap Dial ring + IEEE-754 Base-16/Base-2 monotone Radix Heap + generation-stamped sparse extraction `bpath_query_sparse_ws` in $O(|V_{\le B}| + |E_{\le B}|)$ with **zero $O(n)$ array clears per query**).
3. **Dual SQL Mode**:
   - **Stateless pgRouting-compatible functions** (`bpath_dijkstra`, `bpath_driving_distance`, `bpath_dijkstra_cost`, `bpath_voronoi`) — read any `edges_sql` query dynamically on every call, **`3.1×–10.1×` faster** than `pgRouting 4.0.3` end-to-end.
   - **Session-cached persistent CSR graphs** (`bpath_graph_load`, `bpath_cached_*`) — build the CSR and pre-allocate the `bpath_workspace` once per PostgreSQL session, unlocking **`0.064 ms` (64 µs) driving-distance isochrones** on a **1.088M-node statewide road network** (**`22,797×`** faster than stateless `pgRouting 4.0.3`).

---

## Verified Live PostgreSQL 18.7 Benchmark vs. `pgRouting 4.0.3`

Measured inside a real **PostgreSQL 18.7** server against **pgRouting 4.0.3** (`PostGIS 3.7.0`) on bare-metal **CachyOS Linux** (`Linux 7.3.8-1-cachyos`, AMD Ryzen 7 255) over the real **Stanford SNAP Pennsylvania Road Network** (`roadNet-PA`, deterministic SplitMix64 travel times in `[3.0, 120.0] s`). Every query is checked for **exact numerical SQL agreement** (`abs(diff) < 1e-4`). Full dataset: [`results/bpath_pg_bench.json`](results/bpath_pg_bench.json) · Self-contained visual report: [`results/bpath_pg_report.html`](results/bpath_pg_report.html).

### 1. Statewide Scale — Full `roadNet-PA` (`1,088,092` intersections · `3,083,796` directed arcs)

Session CSR cache one-time load: **`428.6 ms`** (`163.5 MB` RAM).

| SQL Workload (exact match verified) | `pgRouting 4.0.3` (median) | `bpath-pg` stateless (median) | `bpath-pg` cached CSR (median) | Notes |
| --- | ---: | ---: | ---: | --- |
| **Point-to-Point Dijkstra** (5 OD pairs) | `1,300.9 ms` | **`320.0 ms`** (`4.07×`) | **`4.38 ms`** (`297×`) | `73.6` path rows avg |
| **Driving Distance 1-src** ($B = 600\text{ s}$) | `1,459.0 ms` | **`294.6 ms`** (`4.95×`) | **`0.064 ms`** (`22,797×`) | `318.4` settled nodes |
| **Driving Distance 10-src** ($B = 450\text{ s}$) | `2,008.0 ms`* | **`292.8 ms`** (`6.86×`) | **`0.259 ms`** (`7,753×`) | `1,431` settled nodes |
| **15×15 OD Cost Matrix** (`220` pairs) | `2,536.3 ms` | **`765.9 ms`** (`3.31×`) | **`401.5 ms`** (`6.32×`) | all-target early stop |
| **25-Facility Full-State Voronoi** | — | **`927.6 ms`** | **`236.3 ms`** | `1,087,562` nodes partitioned |

### 2. Metro Scale — `PA-Metro-100K` (`100,000` intersections · `278,734` directed arcs)

Session CSR cache one-time load: **`28.1 ms`** (`13.4 MB` RAM).

| SQL Workload (exact match verified) | `pgRouting 4.0.3` (median) | `bpath-pg` stateless (median) | `bpath-pg` cached CSR (median) |
| --- | ---: | ---: | ---: |
| **Point-to-Point Dijkstra** (5 OD pairs) | `114.7 ms` | **`19.5 ms`** (`5.89×`) | **`3.00 ms`** (`38.2×`) |
| **Driving Distance 1-src** ($B = 600\text{ s}$) | `120.3 ms` | **`16.0 ms`** (`7.52×`) | **`0.070 ms`** (`1,719×`) |
| **Driving Distance 10-src** ($B = 450\text{ s}$) | `174.8 ms`* | **`17.2 ms`** (`10.14×`) | **`0.292 ms`** (`599×`) |
| **15×15 OD Cost Matrix** (`220` pairs) | `477.6 ms` | **`155.5 ms`** (`3.07×`) | **`128.5 ms`** (`3.72×`) |
| **25-Facility Metro Voronoi** (`100,000` nodes) | — | **`38.4 ms`** | **`21.9 ms`** |

> **Sublinear scaling proof in real SQL:** Notice that the cached 1-source driving distance takes **`0.070 ms`** on 100K nodes and **`0.064 ms`** on **1.088M nodes** (10.9× larger graph, zero slowdown) because `bpath_query_sparse_ws` settles strictly $O(|V_{\le B}| + |E_{\le B}|)$ vertices using generation stamps without clearing $O(n)$ buffers.
>
> **\*Honest scope & `pgRouting 4.0.3` `equicost` note:**
> - Stateless speedups (`3.1×–10.1×`) come from replacing Boost.Graph `adjacency_list` + `std::map` + per-node heap allocations with a batched SPI cursor, open-addressing hash map, contiguous CSR, and `bpath`. Cached speedups (`297×–22,797×`) additionally amortize PostgreSQL's per-query SPI table scan (`~293 ms` on 1.54M rows) across session queries.
> - On the 10-facility multi-source driving distance benchmark, `pgRouting 4.0.3` with `equicost => true` exhibited a **`+57.5 s` optimality discrepancy** on vertex `570858` (reporting `280.1 s` instead of the exact minimum `222.6 s` verified by running `pgr_drivingDistance(..., equicost => false)` + `MIN(agg_cost)`). `bpath-pg` runs a single simultaneous multi-source search and matches the exact ground-truth minimum (`222.6 s`) across all `1,431` nodes with zero drift.

---

## Quick Start (SQL)

### Install via PGXS (PostgreSQL 15 / 16 / 17 / 18)

```bash
git clone --recurse-submodules https://github.com/danalec/bpath-pg.git
cd bpath-pg
make
sudo make install
```

Enable inside PostgreSQL:

```sql
CREATE EXTENSION bpath_pg;
SELECT * FROM bpath_version();
```

### 1. Stateless pgRouting Drop-In Queries

Works directly on any existing pgRouting table `(id, source, target, cost [, reverse_cost])`:

```sql
-- Point-to-point shortest path (drop-in for pgr_dijkstra)
SELECT seq, path_seq, node, edge, cost, agg_cost
FROM bpath_dijkstra(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    start_vid => 1001,
    end_vid   => 9042,
    directed  => true
);

-- 10-minute (600 s) multi-facility driving distance isochrone (hospitals / depots)
SELECT seq, from_v, node, edge, cost, agg_cost
FROM bpath_driving_distance(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    ARRAY[1001, 2044, 5810]::bigint[],
    600.0,
    true
);

-- Origin-Destination cost matrix with optional 15-minute (900 s) budget cutoff
SELECT start_vid, end_vid, agg_cost
FROM bpath_dijkstra_cost(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    ARRAY[1001, 2044]::bigint[],
    ARRAY[9042, 9100, 9205]::bigint[],
    directed => true,
    max_cost => 900.0
);

-- Exact multi-source shortest-path Voronoi catchment partitioning (single bpath pass)
SELECT node, nearest_seed, edge, agg_cost
FROM bpath_voronoi(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    ARRAY[1001, 2044, 5810]::bigint[]
);
```

### 2. Session-Cached CSR Queries (Sub-Millisecond Routing)

```sql
-- Load the road network once per backend session (compact CSR + pre-allocated workspace)
SELECT * FROM bpath_graph_load(
    'city_roads',
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    directed => true
);

-- Sub-millisecond sparse isochrone (zero SPI scan, zero malloc, zero O(n) clear)
SELECT * FROM bpath_cached_driving_distance('city_roads', 1001, 600.0);

-- Sub-millisecond point-to-point route
SELECT * FROM bpath_cached_dijkstra('city_roads', 1001, 9042);

-- Fast multi-facility Voronoi catchment
SELECT * FROM bpath_cached_voronoi('city_roads', ARRAY[1001, 2044, 5810]::bigint[]);

-- Inspect or release cached session graphs
SELECT * FROM bpath_graph_list();
SELECT bpath_graph_drop('city_roads');
```

---

## Formal Verification (Lean 4)

[`lean/PgBpath.lean`](lean/PgBpath.lean) formalizes and machine-checks **8 theorems** (verified in CI via `lake build && lake env lean Check.lean` with **zero `sorry`** and **standard axioms only** `[propext, Classical.choice, Quot.sound]`):

| Theorem | Mathematical Guarantee |
| --- | --- |
| `filter_nonneg_preserves_nonneg` | pgRouting negative `cost` / `reverse_cost` filtering emits strictly non-negative arc weights $w \ge 0$ |
| `undirected_expansion_symmetric` | `directed := false` expansion produces symmetric reverse arcs of identical weight |
| `pathWeight_nonneg` | Every path over admitted non-negative arcs has non-negative `agg_cost` |
| `pathWeight_append` | Additive `agg_cost` decomposition across concatenated route segments |
| `id_compaction_preserves_pathWeight` | Bijective `BIGINT -> uint32_t` vertex ID compaction preserves all path weights identically |
| `driving_distance_cutoff_iff` | Exact equivalence between distance budget $d_S(v) \le B$ and isochrone membership |
| `early_stop_budget_sound` | Monotone sparse early stop once $\min\text{-key} > B$ never omits any in-budget vertex |
| `voronoi_nearest_facility_optimal` | Single-pass multi-source Voronoi assigns every reachable node to a globally nearest seed |

---

## Testing & Reproducibility

```bash
# 1. Standalone C99 core unit tests (GCC / Clang / ASan+UBSan)
make test-core

# 2. Live PostgreSQL SQL equivalence suite against pgRouting
psql -d your_db -v ON_ERROR_STOP=1 -f tests/test_pg_vs_pgrouting.sql

# 3. Reproduce the full Pennsylvania (roadNet-PA) PostgreSQL vs pgRouting benchmark
python3 -B tools/bench_pg.py
python3 -B tools/render_report.py

# 4. Verify all 8 Lean 4 proofs & audit axioms
cd lean && lake exe cache get && lake build && lake env lean Check.lean
```

---

## License

Licensed under the **Apache License 2.0** ([`LICENSE`](LICENSE)). Built on top of [`danalec/bpath`](https://github.com/danalec/bpath) (Apache-2.0).
