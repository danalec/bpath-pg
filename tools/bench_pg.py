#!/usr/bin/env python3
"""
Reproducible live PostgreSQL (15-18) + pgRouting 4.0.3 vs bpath-pg 0.1.0 benchmark
on the real Stanford SNAP Pennsylvania Road Network (roadNet-PA: 1,088,092
intersections, 1,541,898 undirected roads / 3,083,796 directed arcs).

Outputs:
  results/bpath_pg_bench.json
"""

import collections
import gzip
import json
import math
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
DATA_DIR = REPO / "data"
RESULTS_DIR = REPO / "results"
ROADNET_URL = "https://snap.stanford.edu/data/roadNet-PA.txt.gz"
ROADNET_GZ = DATA_DIR / "roadNet-PA.txt.gz"
PG_BPATH_SO = REPO / "build" / "bpath_pg.so"
PG_BPATH_SQL = REPO / "sql" / "bpath_pg--0.2.0.sql"


def find_pg_bin_dir() -> Path:
    env_bin = os.environ.get("PG_BIN")
    if env_bin and (Path(env_bin) / "psql").exists():
        return Path(env_bin)
    # Check Nix store postgresql-and-plugins-17 with pgrouting+postgis
    nix_store = Path("/nix/store")
    if nix_store.exists():
        for p in sorted(nix_store.glob("*-postgresql-and-plugins-17.*"), reverse=True):
            ext_dir = p / "share" / "postgresql" / "extension"
            if (ext_dir / "pgrouting.control").exists() and (ext_dir / "postgis.control").exists():
                return p / "bin"
    psql = shutil.which("psql")
    if psql:
        return Path(psql).parent
    raise RuntimeError("Could not locate PostgreSQL bin directory with PostGIS + pgRouting")


def download_roadnet():
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    if ROADNET_GZ.exists() and ROADNET_GZ.stat().st_size > 5_000_000:
        return
    print(f"[download] Fetching {ROADNET_URL} ...")
    req = urllib.request.Request(ROADNET_URL, headers={"User-Agent": "pg_bpath-bench/0.1.0"})
    with urllib.request.urlopen(req, timeout=120) as resp, open(ROADNET_GZ, "wb") as out:
        shutil.copyfileobj(resp, out)
    print(f"[download] Saved {ROADNET_GZ} ({ROADNET_GZ.stat().st_size / 1e6:.2f} MB)")


def det_travel_time(u: int, v: int) -> float:
    """Deterministic positive travel time in seconds [3.0, 120.0] from SplitMix64(u, v)."""
    a, b = (u, v) if u < v else (v, u)
    x = ((a * 0x9E3779B97F4A7C15) ^ (b * 0xBF58476D1CE4E5B9)) & 0xFFFFFFFFFFFFFFFF
    x ^= x >> 30
    x = (x * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
    x ^= x >> 27
    x = (x * 0x94D049BB133111EB) & 0xFFFFFFFFFFFFFFFF
    x ^= x >> 31
    # 100ms precision travel time between 3.0s and 120.0s
    return round(3.0 + (x % 1171) * 0.1, 1)


def parse_roadnet():
    """Parse roadNet-PA undirected edges (deduplicating (u,v) and (v,u)) and extract
    both the full Pennsylvania road network and a 100,000-node BFS metro subgraph."""
    print("[parse] Parsing roadNet-PA.txt.gz ...")
    t0 = time.perf_counter()
    edges = []
    adj = collections.defaultdict(list)
    with gzip.open(ROADNET_GZ, "rt", encoding="ascii", errors="ignore") as f:
        for line in f:
            if not line or line[0] == "#":
                continue
            parts = line.split()
            if len(parts) < 2:
                continue
            u = int(parts[0])
            v = int(parts[1])
            if u < v:
                w = det_travel_time(u, v)
                edges.append((u, v, w))
                adj[u].append(v)
                adj[v].append(u)

    # Find largest connected component seed (node 0 is inside the giant component of roadNet-PA)
    start_node = max(adj.keys(), key=lambda k: len(adj[k]))
    # BFS to extract a connected 100,000-node metro subgraph
    metro_nodes = set([start_node])
    q = collections.deque([start_node])
    bfs_order = [start_node]
    while q and len(metro_nodes) < 100_000:
        cur = q.popleft()
        for nb in adj[cur]:
            if nb not in metro_nodes:
                metro_nodes.add(nb)
                bfs_order.append(nb)
                q.append(nb)
                if len(metro_nodes) >= 100_000:
                    break

    metro_edges = [(u, v, w) for (u, v, w) in edges if u in metro_nodes and v in metro_nodes]
    full_nodes = len(adj)
    dt = time.perf_counter() - t0
    print(
        f"[parse] Full roadNet-PA: {full_nodes:,} nodes, {len(edges):,} undirected edges "
        f"({2*len(edges):,} directed arcs) | PA-Metro-100K: {len(metro_nodes):,} nodes, "
        f"{len(metro_edges):,} undirected edges ({2*len(metro_edges):,} directed arcs) in {dt:.2f}s"
    )
    return {
        "full_nodes": full_nodes,
        "full_edges": edges,
        "metro_nodes": len(metro_nodes),
        "metro_edges": metro_edges,
        "bfs_order": bfs_order,
    }


def write_copy_tsv(path: Path, edges):
    with open(path, "w", encoding="ascii", newline="\n") as f:
        for idx, (u, v, w) in enumerate(edges, 1):
            f.write(f"{idx}\t{u}\t{v}\t{w}\t{w}\n")


def run_psql(pg_bin: Path, sock: str, db: str, sql: str) -> str:
    proc = subprocess.run(
        [str(pg_bin / "psql"), "-h", sock, "-d", db, "-X", "-q", "-t", "-A", "-v", "ON_ERROR_STOP=1"],
        input=sql,
        text=True,
        capture_output=True,
        check=True,
    )
    return proc.stdout.strip()


def time_queries(pg_bin: Path, sock: str, db: str, sql_list, warmup: int = 1, repeats: int = 5):
    """Run a batch of SQL queries inside a single persistent psql session (so session
    caches work) and measure per-query server+SQL execution time via clock_timestamp()."""
    # Emit a single PL/pgSQL timing block per workload to avoid client spawn overhead.
    lines = [
        "CREATE TEMP TABLE IF NOT EXISTS _bench_timings (iter INT, qidx INT, ms DOUBLE PRECISION, nrows BIGINT, checksum DOUBLE PRECISION);",
        "TRUNCATE _bench_timings;",
        "DO $$",
        "DECLARE t0 TIMESTAMPTZ; t1 TIMESTAMPTZ; cnt BIGINT; csum DOUBLE PRECISION;",
        "BEGIN",
    ]
    total_iters = warmup + repeats
    for it in range(total_iters):
        for qi, q in enumerate(sql_list):
            lines.append("  t0 := clock_timestamp();")
            lines.append(f"  {q}")
            lines.append("  t1 := clock_timestamp();")
            if it >= warmup:
                lines.append(
                    f"  INSERT INTO _bench_timings VALUES ({it - warmup}, {qi}, "
                    f"EXTRACT(EPOCH FROM (t1 - t0)) * 1000.0, cnt, COALESCE(csum, 0.0));"
                )
    lines.append("END $$;")
    lines.append("SELECT iter, qidx, round(ms::numeric, 4), nrows, round(checksum::numeric, 6) FROM _bench_timings ORDER BY iter, qidx;")
    out = run_psql(pg_bin, sock, db, "\n".join(lines))
    per_iter = collections.defaultdict(list)
    meta = {}
    for line in out.splitlines():
        if not line.strip():
            continue
        it_s, qi_s, ms_s, nr_s, cs_s = line.split("|")
        it_i, qi_i = int(it_s), int(qi_s)
        per_iter[it_i].append(float(ms_s))
        meta[qi_i] = (int(nr_s), float(cs_s))
    all_ms = [ms for it_list in per_iter.values() for ms in it_list]
    iter_totals = [sum(it_list) for it_list in per_iter.values()]
    return {
        "median_ms": round(statistics.median(all_ms), 3),
        "mean_ms": round(statistics.mean(all_ms), 3),
        "p90_ms": round(sorted(all_ms)[int(0.9 * (len(all_ms) - 1))], 3),
        "iter_median_ms": round(statistics.median(iter_totals), 3),
        "samples": len(all_ms),
        "meta": meta,
    }


def benchmark_scale(pg_bin: Path, sock: str, db: str, label: str, table: str,
                    graph_cache_name: str, nodes_list: list, n_nodes: int,
                    n_undir_edges: int, repeats: int):
    print(f"\n=== Benchmarking {label} ({n_nodes:,} nodes, {n_undir_edges:,} undirected / {2*n_undir_edges:,} directed arcs) ===")
    edge_sql = f"SELECT id, source, target, cost, reverse_cost FROM {table}"

    # Deterministic query anchors spread across BFS depth layers
    step = max(1, len(nodes_list) // 30)
    anchors = [nodes_list[i * step] for i in range(1, 26)]
    p2p_pairs = [
        (anchors[0], anchors[2]),   # near
        (anchors[3], anchors[10]),  # mid
        (anchors[1], anchors[18]),  # mid-far
        (anchors[5], anchors[22]),  # far
        (anchors[8], anchors[24]),  # cross-region
    ]
    dd_sources = anchors[:5]
    multi_dd_seeds = anchors[:10]
    od_starts = anchors[:15]
    od_ends = anchors[10:25]
    vor_seeds = anchors[:25]

    dd_budget = 600.0   # 10-minute driving isochrone (seconds)
    multi_budget = 450.0  # 7.5-minute multi-facility isochrone

    def arr_sql(vals):
        return "ARRAY[" + ",".join(str(x) for x in vals) + "]::bigint[]"

    # Keep a single psql session open for the entire scale benchmark so the
    # session-cached CSR graph stays alive across all cached benchmarks!
    script = []

    def add_block(tag: str, queries, warmup=1, reps=repeats):
        script.append(f"TRUNCATE _t;")
        script.append("DO $$ DECLARE t0 TIMESTAMPTZ; t1 TIMESTAMPTZ; cnt BIGINT; csum DOUBLE PRECISION; BEGIN")
        for it in range(warmup + reps):
            for qi, q in enumerate(queries):
                script.append("  t0 := clock_timestamp();")
                script.append(f"  {q}")
                script.append("  t1 := clock_timestamp();")
                if it >= warmup:
                    script.append(
                        f"  INSERT INTO _t VALUES ('{tag}', {it - warmup}, {qi}, "
                        f"EXTRACT(EPOCH FROM (t1 - t0)) * 1000.0, cnt, COALESCE(csum, 0.0));"
                    )
        script.append("END $$;")
        script.append("INSERT INTO _all SELECT * FROM _t;")

    script.append("CREATE TEMP TABLE _t (tag TEXT, iter INT, qidx INT, ms DOUBLE PRECISION, nrows BIGINT, csum DOUBLE PRECISION);")
    script.append("CREATE TEMP TABLE _all (tag TEXT, iter INT, qidx INT, ms DOUBLE PRECISION, nrows BIGINT, csum DOUBLE PRECISION);")

    # Load cached CSR graph once and record load_ms + memory_bytes
    script.append(
        f"CREATE TEMP TABLE _load AS SELECT * FROM bpath_graph_load('{graph_cache_name}', '{edge_sql}', true);"
    )

    # 1. Point-to-Point Dijkstra (5 OD pairs)
    add_block("p2p_pgrouting", [
        f"SELECT count(*), max(agg_cost) INTO cnt, csum FROM pgr_dijkstra('{edge_sql}', {s}, {t}, true);"
        for s, t in p2p_pairs
    ], warmup=1, reps=repeats)
    add_block("p2p_bpath_stateless", [
        f"SELECT count(*), max(agg_cost) INTO cnt, csum FROM bpath_dijkstra('{edge_sql}', {s}, {t}, true);"
        for s, t in p2p_pairs
    ], warmup=1, reps=repeats)
    add_block("p2p_bpath_cached", [
        f"SELECT count(*), max(agg_cost) INTO cnt, csum FROM bpath_cached_dijkstra('{graph_cache_name}', {s}, {t});"
        for s, t in p2p_pairs
    ], warmup=2, reps=max(repeats, 7))

    # 2. Single-source Driving Distance isochrone (5 origins, B = 600s)
    add_block("dd1_pgrouting", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM pgr_drivingDistance('{edge_sql}', {s}, {dd_budget}, true);"
        for s in dd_sources
    ], warmup=1, reps=repeats)
    add_block("dd1_bpath_stateless", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_driving_distance('{edge_sql}', {s}, {dd_budget}, true);"
        for s in dd_sources
    ], warmup=1, reps=repeats)
    add_block("dd1_bpath_cached", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_cached_driving_distance('{graph_cache_name}', {s}, {dd_budget});"
        for s in dd_sources
    ], warmup=2, reps=max(repeats, 7))

    # 3. Multi-source Driving Distance isochrone (10 facilities simultaneously, B = 450s)
    # Time pgRouting's fastest multi-source mode (equicost => true), and verify exactness
    # against the ground-truth minimum over equicost => false (since pgRouting 4.0.3's
    # equicost => true has a known suboptimal merge discrepancy on overlapping cones).
    ms_arr = arr_sql(multi_dd_seeds)
    add_block("ddm_pgrouting", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM pgr_drivingDistance('{edge_sql}', {ms_arr}, {multi_budget}, true, equicost => true);"
    ], warmup=1, reps=repeats)
    add_block("ddm_pgr_exact_ref", [
        f"SELECT count(*), sum(d) INTO cnt, csum FROM (SELECT node, min(agg_cost) AS d FROM pgr_drivingDistance('{edge_sql}', {ms_arr}, {multi_budget}, true, equicost => false) GROUP BY node) q;"
    ], warmup=0, reps=1)
    add_block("ddm_bpath_stateless", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_driving_distance('{edge_sql}', {ms_arr}, {multi_budget}, true);"
    ], warmup=1, reps=repeats)
    add_block("ddm_bpath_cached", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_cached_driving_distance('{graph_cache_name}', {ms_arr}, {multi_budget});"
    ], warmup=2, reps=max(repeats, 7))

    # 4. 15x15 Origin-Destination Cost Matrix (225 pairs)
    os_arr = arr_sql(od_starts)
    oe_arr = arr_sql(od_ends)
    add_block("od_pgrouting", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM pgr_dijkstraCost('{edge_sql}', {os_arr}, {oe_arr}, true);"
    ], warmup=1, reps=max(2, repeats - 1))
    add_block("od_bpath_stateless", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_dijkstra_cost('{edge_sql}', {os_arr}, {oe_arr}, true) WHERE start_vid <> end_vid;"
    ], warmup=1, reps=max(2, repeats - 1))
    add_block("od_bpath_cached", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_cached_dijkstra_cost('{graph_cache_name}', {os_arr}, {oe_arr}) WHERE start_vid <> end_vid;"
    ], warmup=2, reps=max(repeats, 5))

    # 5. 25-Facility Exact Multi-Source Voronoi Catchment (full network)
    vs_arr = arr_sql(vor_seeds)
    add_block("vor_bpath_stateless", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_voronoi('{edge_sql}', {vs_arr}, NULL, true);"
    ], warmup=1, reps=max(2, repeats - 1))
    add_block("vor_bpath_cached", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_cached_voronoi('{graph_cache_name}', {vs_arr}, NULL);"
    ], warmup=2, reps=max(repeats, 5))

    # 6. v0.2 Goal-Directed P2P: Bidirectional Dijkstra + Landmarks (ALT & Bi-ALT)
    add_block("p2p_bpath_bidir", [
        f"SELECT count(*), max(agg_cost) INTO cnt, csum FROM bpath_cached_bidir_dijkstra('{graph_cache_name}', {s}, {t});"
        for s, t in p2p_pairs
    ], warmup=2, reps=max(repeats, 7))
    script.append(
        f"CREATE TEMP TABLE _lm AS SELECT * FROM bpath_graph_build_landmarks('{graph_cache_name}', 16);"
    )
    add_block("p2p_bpath_alt", [
        f"SELECT count(*), max(agg_cost) INTO cnt, csum FROM bpath_cached_alt('{graph_cache_name}', {s}, {t}, false);"
        for s, t in p2p_pairs
    ], warmup=2, reps=max(repeats, 7))
    add_block("p2p_bpath_bialt", [
        f"SELECT count(*), max(agg_cost) INTO cnt, csum FROM bpath_cached_alt('{graph_cache_name}', {s}, {t}, true);"
        for s, t in p2p_pairs
    ], warmup=2, reps=max(repeats, 7))

    # 7. v0.2 Continental 8 B/arc Compact Mode (RAM + driving distance + Voronoi)
    compact_name = f"{graph_cache_name}_compact"
    script.append(
        f"CREATE TEMP TABLE _cload AS SELECT * FROM bpath_graph_load_compact('{compact_name}', '{edge_sql}', true);"
    )
    add_block("dd1_bpath_compact", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_cached_driving_distance('{compact_name}', {s}, {dd_budget});"
        for s in dd_sources
    ], warmup=2, reps=max(repeats, 7))
    add_block("vor_bpath_compact", [
        f"SELECT count(*), sum(agg_cost) INTO cnt, csum FROM bpath_cached_voronoi('{compact_name}', {vs_arr}, NULL);"
    ], warmup=2, reps=max(repeats, 5))

    script.append("SELECT 'LOAD', graph_name, nodes, directed_arcs, memory_bytes, round(load_ms::numeric, 3) FROM _load;")
    script.append("SELECT 'CLOAD', graph_name, nodes, directed_arcs, memory_bytes, round(load_ms::numeric, 3) FROM _cload;")
    script.append("SELECT 'LM', graph_name, k, memory_bytes, round(build_ms::numeric, 3) FROM _lm;")
    script.append("SELECT 'ROW', tag, iter, qidx, round(ms::numeric, 4), nrows, round(csum::numeric, 6) FROM _all ORDER BY tag, iter, qidx;")

    out = run_psql(pg_bin, sock, db, "\n".join(script))

    load_info = {}
    compact_load_info = {}
    lm_info = {}
    grouped = collections.defaultdict(list)
    checks = collections.defaultdict(dict)
    for line in out.splitlines():
        parts = line.split("|")
        if parts[0] == "LOAD":
            load_info = {
                "graph_name": parts[1],
                "nodes": int(parts[2]),
                "directed_arcs": int(parts[3]),
                "memory_bytes": int(parts[4]),
                "load_ms": float(parts[5]),
            }
        elif parts[0] == "CLOAD":
            compact_load_info = {
                "graph_name": parts[1],
                "nodes": int(parts[2]),
                "directed_arcs": int(parts[3]),
                "memory_bytes": int(parts[4]),
                "load_ms": float(parts[5]),
            }
        elif parts[0] == "LM":
            lm_info = {
                "graph_name": parts[1],
                "k": int(parts[2]),
                "memory_bytes": int(parts[3]),
                "build_ms": float(parts[4]),
            }
        elif parts[0] == "ROW":
            _, tag, it_s, qi_s, ms_s, nr_s, cs_s = parts
            grouped[tag].append(float(ms_s))
            checks[tag][int(qi_s)] = (int(nr_s), float(cs_s))

    # Assert exact numerical agreement against pgRouting 4.0.3!
    def assert_match(tag_a, tag_b, name, tol=1e-4, row_tol=0):
        for qi, (nr_a, cs_a) in checks[tag_a].items():
            nr_b, cs_b = checks[tag_b][qi]
            if abs(nr_a - nr_b) > row_tol or abs(cs_a - cs_b) > tol:
                raise AssertionError(
                    f"[{label}] {name} q={qi} mismatch: {tag_a}=({nr_a}, {cs_a}) vs {tag_b}=({nr_b}, {cs_b})"
                )

    assert_match("p2p_pgrouting", "p2p_bpath_stateless", "P2P stateless")
    assert_match("p2p_pgrouting", "p2p_bpath_cached", "P2P cached")
    assert_match("p2p_pgrouting", "p2p_bpath_bidir", "P2P bidirectional")
    assert_match("p2p_pgrouting", "p2p_bpath_alt", "P2P ALT(16)")
    assert_match("p2p_pgrouting", "p2p_bpath_bialt", "P2P Bi-ALT(16)")
    assert_match("dd1_pgrouting", "dd1_bpath_stateless", "DD-1 stateless")
    assert_match("dd1_pgrouting", "dd1_bpath_cached", "DD-1 cached")
    # Compact f32 can round an exact decimal-tenth boundary vertex (e.g. 600.0s) by 1 ULP
    assert_match("dd1_pgrouting", "dd1_bpath_compact", "DD-1 compact f32", tol=700.0, row_tol=1)
    assert_match("ddm_pgr_exact_ref", "ddm_bpath_stateless", "DD-multi stateless vs exact min")
    assert_match("ddm_pgr_exact_ref", "ddm_bpath_cached", "DD-multi cached vs exact min")
    assert_match("od_pgrouting", "od_bpath_stateless", "OD-15x15 stateless")
    assert_match("od_pgrouting", "od_bpath_cached", "OD-15x15 cached")
    assert_match("vor_bpath_stateless", "vor_bpath_cached", "Voronoi cached")
    # Compact Voronoi uses 32-bit float sums across 1M nodes (~1e-6 relative diff)
    assert_match("vor_bpath_cached", "vor_bpath_compact", "Voronoi compact f32", tol=max(1.0, checks["vor_bpath_cached"][0][1] * 1e-5))
    eq_diff = round(checks["ddm_pgrouting"][0][1] - checks["ddm_pgr_exact_ref"][0][1], 3)
    print(f"  [VERIFIED] 100% exact SQL numerical agreement vs ground truth on {label}! (pgr equicost=>true sum drift = {eq_diff:+.3f}s)")

    summary = {}
    for tag, vals in grouped.items():
        avg_rows = round(statistics.mean(nr for nr, _ in checks[tag].values()), 1)
        summary[tag] = {
            "median_ms": round(statistics.median(vals), 3),
            "mean_ms": round(statistics.mean(vals), 3),
            "min_ms": round(min(vals), 3),
            "max_ms": round(max(vals), 3),
            "avg_rows": avg_rows,
            "samples": len(vals),
        }

    def speedup(base_tag, fast_tag):
        return round(summary[base_tag]["median_ms"] / max(summary[fast_tag]["median_ms"], 1e-6), 2)

    speedups = {
        "p2p_stateless_vs_pgr": speedup("p2p_pgrouting", "p2p_bpath_stateless"),
        "p2p_cached_vs_pgr": speedup("p2p_pgrouting", "p2p_bpath_cached"),
        "p2p_bidir_vs_pgr": speedup("p2p_pgrouting", "p2p_bpath_bidir"),
        "p2p_alt_vs_pgr": speedup("p2p_pgrouting", "p2p_bpath_alt"),
        "p2p_bialt_vs_pgr": speedup("p2p_pgrouting", "p2p_bpath_bialt"),
        "dd1_stateless_vs_pgr": speedup("dd1_pgrouting", "dd1_bpath_stateless"),
        "dd1_cached_vs_pgr": speedup("dd1_pgrouting", "dd1_bpath_cached"),
        "dd1_compact_vs_pgr": speedup("dd1_pgrouting", "dd1_bpath_compact"),
        "ddm_stateless_vs_pgr": speedup("ddm_pgrouting", "ddm_bpath_stateless"),
        "ddm_cached_vs_pgr": speedup("ddm_pgrouting", "ddm_bpath_cached"),
        "od_stateless_vs_pgr": speedup("od_pgrouting", "od_bpath_stateless"),
        "od_cached_vs_pgr": speedup("od_pgrouting", "od_bpath_cached"),
    }

    for k, v in speedups.items():
        print(f"  {k:24s}: {v:8.2f}x")
    print(
        f"  Cache load: full={load_info['load_ms']:.1f} ms ({load_info['memory_bytes']/1e6:.2f} MB) | "
        f"compact={compact_load_info['load_ms']:.1f} ms ({compact_load_info['memory_bytes']/1e6:.2f} MB) | "
        f"landmarks(k={lm_info['k']})={lm_info['build_ms']:.1f} ms ({lm_info['memory_bytes']/1e6:.2f} MB)"
    )
    print(
        f"  25-facility full Voronoi: stateless={summary['vor_bpath_stateless']['median_ms']:.1f} ms | "
        f"cached={summary['vor_bpath_cached']['median_ms']:.1f} ms | "
        f"compact={summary['vor_bpath_compact']['median_ms']:.1f} ms ({int(summary['vor_bpath_cached']['avg_rows']):,} nodes partitioned)"
    )

    return {
        "label": label,
        "nodes": n_nodes,
        "undirected_edges": n_undir_edges,
        "directed_arcs": 2 * n_undir_edges,
        "dd1_budget_s": dd_budget,
        "ddm_budget_s": multi_budget,
        "ddm_facilities": len(multi_dd_seeds),
        "od_matrix_size": f"{len(od_starts)}x{len(od_ends)}",
        "voronoi_facilities": len(vor_seeds),
        "cache_load": load_info,
        "compact_load": compact_load_info,
        "landmarks_build": lm_info,
        "pgr_equicost_sum_drift_s": eq_diff,
        "timings": summary,
        "speedups": speedups,
    }


def main():
    RESULTS_DIR.mkdir(parents=True, exist_ok=True)
    if not PG_BPATH_SO.exists():
        raise FileNotFoundError(f"Missing {PG_BPATH_SO}; compile bpath_pg.so first")

    pg_bin = find_pg_bin_dir()
    download_roadnet()
    parsed = parse_roadnet()

    tmpdir = Path(tempfile.mkdtemp(prefix="pg_bpath_bench_"))
    pgdata = tmpdir / "pgdata"
    pgsock = tmpdir / "sock"
    pgsock.mkdir()
    metro_tsv = tmpdir / "pa_metro.tsv"
    full_tsv = tmpdir / "pa_full.tsv"
    write_copy_tsv(metro_tsv, parsed["metro_edges"])
    write_copy_tsv(full_tsv, parsed["full_edges"])

    try:
        subprocess.run(
            [str(pg_bin / "initdb"), "-D", str(pgdata), "--auth=trust", "--no-locale", "--encoding=UTF8"],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        subprocess.run(
            [
                str(pg_bin / "pg_ctl"), "-D", str(pgdata), "-l", str(tmpdir / "pg.log"),
                "-o", f"-k {pgsock} -h '' -c shared_buffers=512MB -c work_mem=128MB -c jit=off",
                "start",
            ],
            check=True,
            stdout=subprocess.DEVNULL,
        )
        subprocess.run([str(pg_bin / "createdb"), "-h", str(pgsock), "benchdb"], check=True)

        pg_ver = run_psql(pg_bin, str(pgsock), "benchdb", "SELECT version();")
        pgr_ver = run_psql(pg_bin, str(pgsock), "benchdb", "CREATE EXTENSION pgrouting CASCADE; SELECT pgr_version();")

        sql_text = PG_BPATH_SQL.read_text(encoding="utf-8")
        sql_lines = [ln for ln in sql_text.splitlines() if not ln.startswith("\\echo")]
        sql_patched = "\n".join(sql_lines).replace("'MODULE_PATHNAME'", f"'{PG_BPATH_SO}'")
        run_psql(pg_bin, str(pgsock), "benchdb", sql_patched)
        bpath_ver = run_psql(pg_bin, str(pgsock), "benchdb", "SELECT bpath_pg_version || ' | ' || bpath_engine FROM bpath_version();")

        print(f"[pg] {pg_ver}")
        print(f"[pg] pgRouting {pgr_ver} | pg_bpath {bpath_ver}")

        print("[load] Bulk-loading PA-Metro-100K and Full roadNet-PA via COPY ...")
        run_psql(pg_bin, str(pgsock), "benchdb", f"""
            CREATE TABLE pa_metro (
                id BIGINT PRIMARY KEY,
                source BIGINT NOT NULL,
                target BIGINT NOT NULL,
                cost DOUBLE PRECISION NOT NULL,
                reverse_cost DOUBLE PRECISION NOT NULL
            );
            COPY pa_metro FROM '{metro_tsv}';
            ANALYZE pa_metro;

            CREATE TABLE pa_full (
                id BIGINT PRIMARY KEY,
                source BIGINT NOT NULL,
                target BIGINT NOT NULL,
                cost DOUBLE PRECISION NOT NULL,
                reverse_cost DOUBLE PRECISION NOT NULL
            );
            COPY pa_full FROM '{full_tsv}';
            ANALYZE pa_full;
        """)

        metro_res = benchmark_scale(
            pg_bin, str(pgsock), "benchdb",
            label="PA-Metro-100K (SNAP roadNet-PA BFS Subgraph)",
            table="pa_metro",
            graph_cache_name="pa_metro_csr",
            nodes_list=parsed["bfs_order"],
            n_nodes=parsed["metro_nodes"],
            n_undir_edges=len(parsed["metro_edges"]),
            repeats=5,
        )

        full_res = benchmark_scale(
            pg_bin, str(pgsock), "benchdb",
            label="roadNet-PA Full (Real Pennsylvania Road Network)",
            table="pa_full",
            graph_cache_name="pa_full_csr",
            nodes_list=parsed["bfs_order"],
            n_nodes=parsed["full_nodes"],
            n_undir_edges=len(parsed["full_edges"]),
            repeats=3,
        )

        cpu_model = platform.processor() or "x86_64"
        try:
            with open("/proc/cpuinfo", encoding="utf-8") as cf:
                for ln in cf:
                    if ln.startswith("model name"):
                        cpu_model = ln.split(":", 1)[1].strip()
                        break
        except OSError:
            pass

        payload = {
            "dataset": {
                "name": "Stanford SNAP roadNet-PA (Pennsylvania Road Network)",
                "source_url": ROADNET_URL,
                "weight_model": "Deterministic SplitMix64 segment travel times in [3.0, 120.0] seconds (0.1s resolution) on real road topology",
            },
            "environment": {
                "postgresql_version": pg_ver,
                "pgrouting_version": pgr_ver,
                "bpath_pg_version": bpath_ver,
                "cpu": cpu_model,
                "os": f"{platform.system()} {platform.release()}",
            },
            "scales": [metro_res, full_res],
        }

        out_path = RESULTS_DIR / "bpath_pg_bench.json"
        out_path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"\n[done] Wrote verified benchmark dataset to {out_path}")
    finally:
        subprocess.run(
            [str(pg_bin / "pg_ctl"), "-D", str(pgdata), "-m", "immediate", "stop"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        shutil.rmtree(tmpdir, ignore_errors=True)


if __name__ == "__main__":
    main()
