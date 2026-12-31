# `bpath-pg`

**Span-independent, exact C99 shortest-path, Bi-ALT, spatial A\*, turn-restricted (TRSP), FIFO time-dependent, sub-millisecond isochrone, OD cost matrix, and Voronoi catchment routing extension for PostgreSQL (15–18) — powered by [`bpath` v0.2.0](https://github.com/danalec/bpath) and verified with 11 Lean 4 theorems.**

[![CI](https://github.com/danalec/bpath-pg/actions/workflows/ci.yml/badge.svg)](https://github.com/danalec/bpath-pg/actions/workflows/ci.yml)
[![CodeQL](https://github.com/danalec/bpath-pg/actions/workflows/codeql.yml/badge.svg)](https://github.com/danalec/bpath-pg/actions/workflows/codeql.yml)
[![License: AGPL-3.0 + Commercial](https://img.shields.io/badge/License-AGPL--3.0%20%2B%20Commercial-blue.svg)](LICENSE)
[![GitHub Stars](https://img.shields.io/github/stars/danalec/bpath-pg?style=flat&color=yellow)](https://github.com/danalec/bpath-pg/stargazers)

`bpath-pg` is a drop-in companion / high-throughput C99 backend for PostgreSQL routing tables using standard **pgRouting** edge schemas (`id, source, target, cost [, reverse_cost]`). It embeds [`bpath` v0.2.0](https://github.com/danalec/bpath) directly inside `bpath_pg.so` (zero external runtime library dependencies) and replaces Boost.Graph's pointer-heavy `adjacency_list` and binary heap with:

1. **Compact 2-pass CSR + 64-bit Open-Addressing Hash Map** (`BIGINT -> uint32_t`, supporting arbitrary signed 64-bit OpenStreetMap IDs) fed by a batched 65,536-row SPI cursor — plus optional **Continental `8 B/arc` 32-bit `float` compact mode** (`bpath_graph_load_compact`) cutting CSR arc RAM in half.
2. **Exact [`bpath` v0.2.0](https://github.com/danalec/bpath) Engine** with runtime `CPUID` + `OSXSAVE` + `XGETBV` SIMD kernel auto-dispatch (`avx512`, `avx2`, `simd128`, `swar_pipe`, `swar`, `scalar`), adaptive `Dial2` / `Radix16` / `Radix2` / `Heap4` queues, generation-stamped $O(|V_{\le B}| + |E_{\le B}|)$ sparse extraction with $O(1)$ `bpath_sparse_node_ws` lookups, goal-directed **Bidirectional Dijkstra / ALT / Bi-ALT / spatial A\***, arc-state **Turn Restrictions (`TRSP`)** with a 4096-bit L1 approach filter & P-loop support, and periodic **FIFO Time-Dependent** travel-time profiles.
3. **Dual SQL Mode**:
   - **Stateless pgRouting-compatible functions** (`bpath_dijkstra`, `bpath_bidir_dijkstra`, `bpath_astar`, `bpath_trsp`, `bpath_td_dijkstra`, `bpath_driving_distance`, `bpath_knn`, `bpath_dijkstra_cost`, `bpath_voronoi`) — read any `edges_sql` query dynamically on every call, **`3.2×–7.9×` faster** than `pgRouting 4.0.3` end-to-end.
   - **Session-cached persistent CSR graphs** (`bpath_graph_load`, `bpath_graph_load_compact`, `bpath_graph_build_landmarks`, `bpath_cached_*`) — build the CSR once per PostgreSQL session, unlocking **`0.097 ms` (97 µs) driving-distance isochrones** (**`16,254×`** faster than `pgRouting 4.0.3`) and **`0.151 ms` (151 µs) landmark-accelerated ALT(16) point-to-point routes** (**`9,543×`** faster than `pgr_dijkstra`) on a **1.088M-node statewide road network**.

---

## Verified Live PostgreSQL 18.7 Benchmark vs. `pgRouting 4.0.3`

Measured inside a real **PostgreSQL 18.7** server against **pgRouting 4.0.3** (`PostGIS 3.7.0`) on bare-metal **CachyOS Linux** (`Linux 7.3.8-1-cachyos`, AMD Ryzen 7 255, runtime auto-detected **`avx512`** kernel) over the real **Stanford SNAP Pennsylvania Road Network** (`roadNet-PA`, deterministic SplitMix64 travel times in `[3.0, 120.0] s`). Every 64-bit query is checked for **exact numerical SQL agreement** (`abs(diff) < 1e-4`). Full dataset: [`results/bpath_pg_bench.json`](results/bpath_pg_bench.json) · Self-contained visual report: [`results/bpath_pg_report.html`](results/bpath_pg_report.html).

### 1. Statewide Scale — Full `roadNet-PA` (`1,088,092` intersections · `3,083,796` directed arcs)

Session CSR cache one-time load: **`780.7 ms`** full (`137.4 MB` RAM) · **`403.1 ms`** compact 8 B/arc (`112.7 MB` RAM) · `k = 16` peripheral landmarks build: **`4,239.1 ms`** (`278.6 MB` RAM).

| SQL Workload (exact match verified) | `pgRouting 4.0.3` (median) | `bpath-pg` stateless (median) | `bpath-pg` cached CSR (median) | Notes |
| --- | ---: | ---: | ---: | --- |
| **Point-to-Point Dijkstra** (5 OD pairs) | `1,441.0 ms` | **`401.2 ms`** (`3.59×`) | **`2.62 ms`** (`550×`) | unidirectional `bpath_shortest_path_ws` |
| **Point-to-Point Bidirectional Dijkstra** | `1,441.0 ms` | — | **`0.722 ms`** (`1,996×`) | `bpath_cached_bidir_dijkstra` |
| **Point-to-Point ALT(16) / Bi-ALT(16)** | `1,441.0 ms` | — | **`0.151 ms`** (`9,543×`) / **`0.179 ms`** (`8,050×`) | `bpath_cached_alt` (exact) |
| **Driving Distance 1-src** ($B = 600\text{ s}$) | `1,576.7 ms` | **`376.5 ms`** (`4.19×`) | **`0.097 ms`** (`16,254×`) | `0.103 ms` compact 8 B/arc (`15,308×`) |
| **Driving Distance 10-src** ($B = 450\text{ s}$) | `2,190.7 ms`* | **`602.3 ms`** (`3.64×`) | **`0.308 ms`** (`7,113×`) | `1,431` settled nodes |
| **15×15 OD Cost Matrix** (`220` pairs) | `3,572.9 ms` | **`625.7 ms`** (`5.71×`) | **`256.0 ms`** (`13.95×`) | zero `settled_map`, $O(1)$ sparse lookup |
| **25-Facility Full-State Voronoi** | — | **`638.8 ms`** | **`266.4 ms`** / **`236.3 ms`** compact | `1,087,562` nodes partitioned |

### 2. Metro Scale — `PA-Metro-100K` (`100,000` intersections · `278,734` directed arcs)

Session CSR cache one-time load: **`67.5 ms`** full (`11.0 MB` RAM) · **`29.5 ms`** compact 8 B/arc (`8.8 MB` RAM) · `k = 16` landmarks build: **`330.5 ms`** (`25.6 MB` RAM).

| SQL Workload (exact match verified) | `pgRouting 4.0.3` (median) | `bpath-pg` stateless (median) | `bpath-pg` cached CSR (median) |
| --- | ---: | ---: | ---: |
| **Point-to-Point Dijkstra** (5 OD pairs) | `186.7 ms` | **`38.5 ms`** (`4.85×`) | **`4.38 ms`** (`42.7×`) |
| **Point-to-Point Bidirectional / ALT(16) / Bi-ALT(16)** | `186.7 ms` | — | **`0.833 ms`** (`224×`) / **`0.087 ms`** (`2,146×`) / **`0.098 ms`** (`1,906×`) |
| **Driving Distance 1-src** ($B = 600\text{ s}$) | `238.3 ms` | **`31.2 ms`** (`7.63×`) | **`0.184 ms`** (`1,295×`) / **`0.130 ms`** compact (`1,833×`) |
| **Driving Distance 10-src** ($B = 450\text{ s}$) | `264.8 ms`* | **`33.7 ms`** (`7.87×`) | **`0.337 ms`** (`786×`) |
| **15×15 OD Cost Matrix** (`220` pairs) | `568.1 ms` | **`175.4 ms`** (`3.24×`) | **`149.2 ms`** (`3.81×`) |
| **25-Facility Metro Voronoi** (`100,000` nodes) | — | **`68.7 ms`** | **`35.4 ms`** / **`29.6 ms`** compact |

> **Sublinear scaling proof in real SQL:** The cached 1-source driving distance takes **`0.184 ms`** on 100K nodes and **`0.097 ms`** on **1.088M nodes** (10.9× larger graph, zero slowdown) because `bpath_query_sparse_ws` settles strictly $O(|V_{\le B}| + |E_{\le B}|)$ vertices using generation stamps without clearing $O(n)$ buffers.
>
> **\*Honest scope & `pgRouting 4.0.3` `equicost` note:**
> - Stateless speedups (`3.2×–7.9×`) come from replacing Boost.Graph `adjacency_list` + `std::map` + per-node heap allocations with a batched SPI cursor, open-addressing hash map, contiguous CSR, and `bpath` v0.2. Cached speedups (`550×–16,254×`) additionally amortize PostgreSQL's per-query SPI table scan across session queries; `ALT(16)` / `Bi-ALT(16)` further shrink P2P search cones by 10×–30× on top of cached CSR.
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
SELECT bpath_simd_kernel(); -- e.g. 'avx512', 'avx2', 'simd128', 'swar'
```

### 1. Stateless pgRouting Drop-In & v0.2 Road Routing Queries

Works directly on any existing pgRouting table `(id, source, target, cost [, reverse_cost])`:

```sql
-- Point-to-point shortest path (drop-in for pgr_dijkstra) & Bidirectional Dijkstra (pgr_bdDijkstra)
SELECT seq, path_seq, node, edge, cost, agg_cost
FROM bpath_dijkstra(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    start_vid => 1001, end_vid => 9042, directed => true
);

SELECT * FROM bpath_bidir_dijkstra(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    1001, 9042, true
);

-- Spatial A* (drop-in for pgr_aStar; heuristic: 'euclidean' | 'manhattan' | 'haversine')
SELECT * FROM bpath_astar(
    'SELECT id, source, target, cost, reverse_cost, x1, y1, x2, y2 FROM roads',
    1001, 9042, directed => true, heuristic => 'haversine', factor => 1.0 / 33.33
);

-- Arc-state Turn-Restricted Shortest Path (forbidden turns, penalties, U-turns & P-loops)
SELECT * FROM bpath_trsp(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    'SELECT from_node, via_node, to_node, cost FROM turn_rules', -- cost < 0 or NULL = forbidden
    1001, 9042, directed => true, u_turn_penalty => -1.0         -- forbid U-turns
);

-- Periodic FIFO Time-Dependent Shortest Path (rush-hour piecewise-linear travel-time profiles)
SELECT seq, path_seq, node, edge, cost, agg_cost, arrival_time
FROM bpath_td_dijkstra(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    'SELECT edge_id, t, cost FROM traffic_profiles',
    1001, 9042, departure_time => 28800.0, period => 86400.0, directed => true
);

-- 10-minute (600 s) multi-facility driving distance isochrone & k-Nearest Nodes (kNN)
SELECT * FROM bpath_driving_distance(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    ARRAY[1001, 2044, 5810]::bigint[], 600.0, true
);
SELECT * FROM bpath_knn(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    1001, max_nodes => 50
);

-- Origin-Destination cost matrix & single-pass multi-source Voronoi catchment
SELECT * FROM bpath_dijkstra_cost(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    ARRAY[1001, 2044]::bigint[], ARRAY[9042, 9100, 9205]::bigint[],
    directed => true, max_cost => 900.0
);
SELECT * FROM bpath_voronoi(
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    ARRAY[1001, 2044, 5810]::bigint[]
);
```

### 2. Session-Cached CSR, Landmarks (ALT / Bi-ALT) & Compact 8 B/arc Mode

```sql
-- Load the road network once per backend session (or use bpath_graph_load_compact for 8 B/arc f32!)
SELECT * FROM bpath_graph_load(
    'city_roads',
    'SELECT id, source, target, cost, reverse_cost FROM roads',
    directed => true
);

-- Precompute k = 16 peripheral landmarks (auto-upgrades bpath_cached_dijkstra to Bi-ALT!)
SELECT * FROM bpath_graph_build_landmarks('city_roads', 16);

-- Sub-millisecond P2P routing (0.15 ms on 1.088M nodes!)
SELECT * FROM bpath_cached_alt('city_roads', 1001, 9042, bidirectional => false);
SELECT * FROM bpath_cached_dijkstra('city_roads', 1001, 9042);

-- Attach cached turn restrictions or FIFO rush-hour profiles to the session graph
SELECT * FROM bpath_graph_load_turns('city_roads', 'SELECT from_node, via_node, to_node, cost FROM turn_rules', -1.0);
SELECT * FROM bpath_cached_trsp('city_roads', 1001, 9042);

SELECT * FROM bpath_graph_load_profiles('city_roads', 'SELECT edge_id, t, cost FROM traffic_profiles', 86400.0);
SELECT * FROM bpath_cached_td_dijkstra('city_roads', 1001, 9042, 28800.0);

-- Continental 8 B/arc float32 compact mode (lower RAM, sublinear isochrones & Voronoi)
SELECT * FROM bpath_graph_load_compact('state_compact', 'SELECT id, source, target, cost, reverse_cost FROM roads', true);
SELECT * FROM bpath_cached_driving_distance('state_compact', 1001, 600.0);
SELECT * FROM bpath_cached_voronoi('state_compact', ARRAY[1001, 2044, 5810]::bigint[]);

-- Inspect or release cached session graphs
SELECT * FROM bpath_graph_list();
SELECT bpath_graph_drop('city_roads');
```

---

## Formal Verification (Lean 4)

[`lean/PgBpath.lean`](lean/PgBpath.lean) formalizes and machine-checks **11 theorems** (verified in CI via `lake build && lake env lean Check.lean` with **zero `sorry`** and **standard axioms only** `[propext, Classical.choice, Quot.sound]`):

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
| `alt_landmark_admissible` | ALT landmark triangle-inequality heuristic is non-negative and admissible ($0 \le h_L(u, t) \le d(u, t)$) |
| `fifo_profile_monotone_arrival` | Validated FIFO slope bound ($\text{slope} \ge -1$) guarantees monotone non-overtaking arrival times |
| `turn_penalty_preserves_nonneg` | Non-negative turn penalties preserve arc-state non-negativity for monotone Radix16 TRSP |

---

## Testing & Reproducibility

```bash
# 1. Standalone C99 core unit tests (GCC / Clang / ASan+UBSan, all 6 v0.2 suites)
make test-core

# 2. Live PostgreSQL SQL equivalence suite against pgRouting (18 assertions)
psql -d your_db -v ON_ERROR_STOP=1 -f tests/test_pg_vs_pgrouting.sql

# 3. Reproduce the full Pennsylvania (roadNet-PA) PostgreSQL vs pgRouting benchmark
python3 -B tools/bench_pg.py
python3 -B tools/render_report.py

# 4. Verify all 11 Lean 4 proofs & audit axioms
cd lean && lake exe cache get && lake build && lake env lean Check.lean
```

---

## License

Dual-licensed under **GNU AGPL-3.0-only** ([`LICENSE`](LICENSE)) for open-source use, or a **commercial license** ([`LICENSE-COMMERCIAL.md`](LICENSE-COMMERCIAL.md)) for closed-source / proprietary / SaaS deployments (contact `danalec@gmail.com`). Built on top of [`danalec/bpath`](https://github.com/danalec/bpath) (`v0.2.0`, AGPL-3.0 + Commercial).

## Star History

<a href="https://star-history.com/#danalec/bpath-pg&Date">
<picture>
<source media="(prefers-color-scheme: dark)" srcset="https://api.star-history.com/svg?repos=danalec/bpath-pg&type=Date&theme=dark">
<source media="(prefers-color-scheme: light)" srcset="https://api.star-history.com/svg?repos=danalec/bpath-pg&type=Date">
<img alt="Star History Chart" src="https://api.star-history.com/svg?repos=danalec/bpath-pg&type=Date">
</picture>
</a>
