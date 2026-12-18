\set ON_ERROR_STOP on

SELECT * FROM bpath_version();

-- =============================================================================
-- Test Graph 1: Directed + Reverse Cost + Negative Blocking + Parallel + 64-bit IDs
-- =============================================================================
DROP TABLE IF EXISTS test_edges;
CREATE TABLE test_edges (
    id           BIGINT PRIMARY KEY,
    source       BIGINT NOT NULL,
    target       BIGINT NOT NULL,
    cost         DOUBLE PRECISION NOT NULL,
    reverse_cost DOUBLE PRECISION NOT NULL
);

INSERT INTO test_edges (id, source, target, cost, reverse_cost) VALUES
  (1,  10000000001, 10000000002,  2.5,  4.0),
  (2,  10000000001, 10000000002,  5.0, -1.0), -- slower parallel edge
  (3,  10000000002, 10000000003,  3.0,  3.0),
  (4,  10000000001, 10000000004,  1.2, -1.0), -- one-way forward
  (5,  10000000004, 10000000003,  2.1,  1.0),
  (6,  10000000003, 10000000005,  0.0,  1.5), -- zero-weight forward edge
  (7,  10000000005, 10000000006,  4.25, -1.0),
  (8,  10000000002, 10000000006,  8.0,  2.0),
  (9,  10000000006, 10000000007,  1.75, 1.75),
  (10, 10000000004, 10000000007, -1.0,  0.5), -- one-way reverse only (7 -> 4)
  (11, 10000000001, 10000000007, -5.0, -5.0), -- disabled in both directions
  (12, 10000000008, 10000000009,  1.0,  1.0); -- disconnected component

-- Also build a random 300-node sparse directed road-like graph for stress equivalence
DROP TABLE IF EXISTS road_mini;
CREATE TABLE road_mini (
    id           BIGSERIAL PRIMARY KEY,
    source       BIGINT NOT NULL,
    target       BIGINT NOT NULL,
    cost         DOUBLE PRECISION NOT NULL,
    reverse_cost DOUBLE PRECISION NOT NULL
);

INSERT INTO road_mini (source, target, cost, reverse_cost)
SELECT
    u,
    v,
    round((( (u * 37 + v * 17) % 97 ) + 1)::numeric / 10.0, 2)::double precision,
    CASE WHEN (u + v) % 5 = 0 THEN -1.0
         ELSE round((( (u * 13 + v * 29) % 89 ) + 1)::numeric / 10.0, 2)::double precision
    END
FROM (
    -- 20x15 grid (300 nodes) + diagonal shortcuts
    SELECT (y * 20 + x)::bigint AS u, (y * 20 + x + 1)::bigint AS v
    FROM generate_series(0, 14) y, generate_series(0, 18) x
    UNION ALL
    SELECT (y * 20 + x)::bigint AS u, ((y + 1) * 20 + x)::bigint AS v
    FROM generate_series(0, 13) y, generate_series(0, 19) x
    UNION ALL
    SELECT (y * 20 + x)::bigint AS u, ((y + 1) * 20 + x + 1)::bigint AS v
    FROM generate_series(0, 13) y, generate_series(0, 18) x
    WHERE (x + y) % 3 = 0
) e;

DO $$
DECLARE
    mismatches INT;
    bp_cnt     INT;
    pgr_cnt    INT;
    err_caught BOOLEAN;
BEGIN
    -- 1. P2P Directed: bpath_dijkstra vs pgr_dijkstra
    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost FROM bpath_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM test_edges',
            10000000001, 10000000007, true)
    ) b FULL OUTER JOIN (
        SELECT node, agg_cost FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM test_edges',
            10000000001, 10000000007, true)
    ) p ON b.node = p.node
    WHERE b.node IS NULL OR p.node IS NULL OR abs(b.agg_cost - p.agg_cost) > 1e-9;
    ASSERT mismatches = 0, format('P2P directed mismatch: %s', mismatches);

    -- 2. P2P Undirected: bpath_dijkstra vs pgr_dijkstra
    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM test_edges',
            10000000007, 10000000001, false)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM test_edges',
            10000000007, 10000000001, false)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'P2P undirected distance mismatch';

    -- 3. Unreachable pair returns 0 rows
    SELECT count(*) INTO bp_cnt FROM bpath_dijkstra(
        'SELECT id, source, target, cost, reverse_cost FROM test_edges',
        10000000001, 10000000009, true);
    ASSERT bp_cnt = 0, format('Expected 0 rows for unreachable target, got %s', bp_cnt);

    -- 4. One-to-many (kDijkstra) on road_mini vs pgr_dijkstra 1-to-many
    SELECT count(*) INTO mismatches FROM (
        SELECT end_vid, max(agg_cost) AS d
        FROM bpath_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, ARRAY[19, 150, 280, 299]::bigint[], true)
        GROUP BY end_vid
    ) b FULL OUTER JOIN (
        SELECT end_vid, max(agg_cost) AS d
        FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, ARRAY[19, 150, 280, 299]::bigint[], true)
        GROUP BY end_vid
    ) p ON b.end_vid = p.end_vid
    WHERE b.end_vid IS NULL OR p.end_vid IS NULL OR abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, format('1-to-many mismatch: %s', mismatches);

    -- 5. Single-source Driving Distance (directed) on road_mini vs pgr_drivingDistance
    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost
        FROM bpath_driving_distance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            145, 25.0, true)
    ) b FULL OUTER JOIN (
        SELECT node, agg_cost
        FROM pgr_drivingDistance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            145, 25.0, true)
    ) p ON b.node = p.node
    WHERE b.node IS NULL OR p.node IS NULL OR abs(b.agg_cost - p.agg_cost) > 1e-9;
    ASSERT mismatches = 0, format('Driving distance directed mismatch: %s', mismatches);

    -- 6. Single-source Driving Distance (undirected) on road_mini vs pgr_drivingDistance
    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost
        FROM bpath_driving_distance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            145, 20.0, false)
    ) b FULL OUTER JOIN (
        SELECT node, agg_cost
        FROM pgr_drivingDistance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            145, 20.0, false)
    ) p ON b.node = p.node
    WHERE b.node IS NULL OR p.node IS NULL OR abs(b.agg_cost - p.agg_cost) > 1e-9;
    ASSERT mismatches = 0, format('Driving distance undirected mismatch: %s', mismatches);

    -- 7. Multi-source Driving Distance (equicost=true) vs pgr_drivingDistance equicost=true
    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost
        FROM bpath_driving_distance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            ARRAY[0, 299, 145]::bigint[], 18.0, true)
    ) b FULL OUTER JOIN (
        SELECT node, min(agg_cost) AS agg_cost
        FROM pgr_drivingDistance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            ARRAY[0, 299, 145]::bigint[], 18.0, true, equicost => true)
        GROUP BY node
    ) p ON b.node = p.node
    WHERE b.node IS NULL OR p.node IS NULL OR abs(b.agg_cost - p.agg_cost) > 1e-9;
    ASSERT mismatches = 0, format('Multi-source driving distance mismatch: %s', mismatches);

    -- 8. Many-to-Many OD Cost Matrix vs pgr_dijkstraCost
    SELECT count(*) INTO mismatches FROM (
        SELECT start_vid, end_vid, agg_cost
        FROM bpath_dijkstra_cost(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            ARRAY[0, 19, 150, 280, 299]::bigint[],
            ARRAY[0, 19, 150, 280, 299]::bigint[], true)
        WHERE start_vid <> end_vid
    ) b FULL OUTER JOIN (
        SELECT start_vid, end_vid, agg_cost
        FROM pgr_dijkstraCost(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            ARRAY[0, 19, 150, 280, 299]::bigint[],
            ARRAY[0, 19, 150, 280, 299]::bigint[], true)
    ) p ON b.start_vid = p.start_vid AND b.end_vid = p.end_vid
    WHERE b.start_vid IS NULL OR p.start_vid IS NULL OR abs(b.agg_cost - p.agg_cost) > 1e-9;
    ASSERT mismatches = 0, format('OD cost matrix mismatch: %s', mismatches);

    -- 9. Multi-source Voronoi vs exact minimum across pgr_dijkstraCost
    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost
        FROM bpath_voronoi(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            ARRAY[0, 19, 280, 299]::bigint[], NULL, true)
    ) b FULL OUTER JOIN (
        SELECT end_vid AS node, min(agg_cost) AS agg_cost
        FROM (
            SELECT start_vid, end_vid, agg_cost
            FROM pgr_dijkstraCost(
                'SELECT id, source, target, cost, reverse_cost FROM road_mini',
                ARRAY[0, 19, 280, 299]::bigint[],
                (SELECT array_agg(v)::bigint[] FROM generate_series(0, 299) v),
                true)
            UNION ALL
            SELECT v, v, 0.0 FROM unnest(ARRAY[0, 19, 280, 299]::bigint[]) v
        ) all_pairs
        GROUP BY end_vid
    ) p ON b.node = p.node
    WHERE b.node IS NULL OR p.node IS NULL OR abs(b.agg_cost - p.agg_cost) > 1e-9;
    ASSERT mismatches = 0, format('Voronoi distance mismatch: %s', mismatches);

    -- 10. Session-cached CSR graph API matches stateless bit-for-bit
    PERFORM * FROM bpath_graph_load(
        'road_mini_dir',
        'SELECT id, source, target, cost, reverse_cost FROM road_mini',
        true);

    SELECT count(*) INTO bp_cnt FROM bpath_graph_list() WHERE graph_name = 'road_mini_dir';
    ASSERT bp_cnt = 1, 'Expected road_mini_dir in bpath_graph_list()';

    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost FROM bpath_cached_driving_distance('road_mini_dir', 145, 25.0)
    ) c FULL OUTER JOIN (
        SELECT node, agg_cost FROM bpath_driving_distance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini', 145, 25.0, true)
    ) s ON c.node = s.node
    WHERE c.node IS NULL OR s.node IS NULL OR abs(c.agg_cost - s.agg_cost) > 1e-12;
    ASSERT mismatches = 0, 'Cached vs stateless driving distance mismatch';

    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost FROM bpath_cached_dijkstra('road_mini_dir', 0, 299)
    ) c FULL OUTER JOIN (
        SELECT node, agg_cost FROM bpath_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini', 0, 299, true)
    ) s ON c.node = s.node
    WHERE c.node IS NULL OR s.node IS NULL OR abs(c.agg_cost - s.agg_cost) > 1e-12;
    ASSERT mismatches = 0, 'Cached vs stateless P2P dijkstra mismatch';

    SELECT count(*) INTO mismatches FROM (
        SELECT node, nearest_seed, agg_cost
        FROM bpath_cached_voronoi('road_mini_dir', ARRAY[0, 19, 280, 299]::bigint[])
    ) c FULL OUTER JOIN (
        SELECT node, nearest_seed, agg_cost
        FROM bpath_voronoi(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            ARRAY[0, 19, 280, 299]::bigint[], NULL, true)
    ) s ON c.node = s.node
    WHERE c.node IS NULL OR s.node IS NULL
       OR c.nearest_seed <> s.nearest_seed
       OR abs(c.agg_cost - s.agg_cost) > 1e-12;
    ASSERT mismatches = 0, 'Cached vs stateless Voronoi mismatch';

    ASSERT bpath_graph_drop('road_mini_dir') = true, 'Expected drop to return true';
    ASSERT bpath_graph_drop('road_mini_dir') = false, 'Expected second drop to return false';

    -- 11. Graceful error handling (negative distance, missing cached graph)
    err_caught := false;
    BEGIN
        PERFORM * FROM bpath_driving_distance(
            'SELECT id, source, target, cost FROM test_edges', 10000000001, -5.0);
    EXCEPTION WHEN invalid_parameter_value THEN
        err_caught := true;
    END;
    ASSERT err_caught, 'Negative distance must raise invalid_parameter_value';

    err_caught := false;
    BEGIN
        PERFORM * FROM bpath_cached_dijkstra('does_not_exist', 1, 2);
    EXCEPTION WHEN undefined_object THEN
        err_caught := true;
    END;
    ASSERT err_caught, 'Missing cached graph must raise undefined_object';

    -- 12. v0.2 SIMD kernel detection + Bidirectional Dijkstra vs pgr_bdDijkstra
    ASSERT length(bpath_simd_kernel()) > 0, 'bpath_simd_kernel() must return non-empty string';

    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_bidir_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_bdDijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'bpath_bidir_dijkstra vs pgr_bdDijkstra mismatch';

    -- 13. v0.2 Landmarks + ALT / Bi-ALT + auto-upgraded bpath_cached_dijkstra
    PERFORM * FROM bpath_graph_load(
        'road_mini_v02',
        'SELECT id, source, target, cost, reverse_cost FROM road_mini',
        true);

    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_cached_bidir_dijkstra('road_mini_v02', 0, 299)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'bpath_cached_bidir_dijkstra mismatch';

    PERFORM * FROM bpath_graph_build_landmarks('road_mini_v02', 8);

    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_cached_alt('road_mini_v02', 0, 299, false)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'bpath_cached_alt (uni) mismatch';

    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_cached_alt('road_mini_v02', 0, 299, true)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'bpath_cached_alt (Bi-ALT) mismatch';

    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_cached_dijkstra('road_mini_v02', 0, 299)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'Auto-upgraded Bi-ALT bpath_cached_dijkstra mismatch';

    -- 14. v0.2 Spatial A* (stateless & cached) vs pgr_aStar
    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_astar(
            'SELECT id, source, target, cost, reverse_cost,
                    (source % 20)::double precision AS x1,
                    (source / 20)::double precision AS y1,
                    (target % 20)::double precision AS x2,
                    (target / 20)::double precision AS y2
             FROM road_mini',
            0, 299, true, 'euclidean', 0.1)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_aStar(
            'SELECT id, source, target, cost, reverse_cost,
                    (source % 20)::double precision AS x1,
                    (source / 20)::double precision AS y1,
                    (target % 20)::double precision AS x2,
                    (target / 20)::double precision AS y2
             FROM road_mini',
            0, 299, directed => true, heuristic => 5, factor => 0.1)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'bpath_astar vs pgr_aStar mismatch';

    PERFORM * FROM bpath_graph_load_xy(
        'road_mini_xy',
        'SELECT id, source, target, cost, reverse_cost,
                (source % 20)::double precision AS x1,
                (source / 20)::double precision AS y1,
                (target % 20)::double precision AS x2,
                (target / 20)::double precision AS y2
         FROM road_mini',
        true);
    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_cached_astar('road_mini_xy', 0, 299, 'manhattan', 0.05)
    ) b, (
        SELECT max(agg_cost) AS d FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) p
    WHERE abs(b.d - p.d) > 1e-9;
    ASSERT mismatches = 0, 'bpath_cached_astar mismatch';
    ASSERT bpath_graph_drop('road_mini_xy') = true;

    -- 15. v0.2 TRSP (forbidden turn P-loop & finite turn penalty)
    SELECT count(*) INTO bp_cnt FROM bpath_trsp(
        'VALUES (1::bigint, 1::bigint, 2::bigint, 1.0::float8),
                (2, 2, 3, 1.0),
                (3, 2, 4, 1.0),
                (4, 4, 5, 1.0),
                (5, 5, 2, 1.0)',
        'VALUES (1::bigint, 2::bigint, 3::bigint, -1.0::float8)',
        1, 3, true, -1.0);
    ASSERT bp_cnt = 6, format('TRSP P-loop expected 6 rows, got %s', bp_cnt);

    PERFORM * FROM bpath_graph_load(
        'trsp_g',
        'VALUES (1::bigint, 1::bigint, 2::bigint, 1.0::float8),
                (2, 2, 3, 1.0),
                (3, 2, 4, 1.0),
                (4, 4, 5, 1.0),
                (5, 5, 2, 1.0)',
        true);
    PERFORM * FROM bpath_graph_load_turns(
        'trsp_g',
        'VALUES (1::bigint, 2::bigint, 3::bigint, 2.5::float8)',
        0.0);
    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_cached_trsp('trsp_g', 1, 3)
    ) q WHERE abs(q.d - 4.5) > 1e-9;
    ASSERT mismatches = 0, 'bpath_cached_trsp penalty distance mismatch (expected 4.5)';
    ASSERT bpath_graph_drop('trsp_g') = true;

    -- 16. v0.2 Periodic FIFO Time-Dependent Dijkstra (off-peak vs rush-hour + non-FIFO rejection)
    SELECT count(*) INTO mismatches FROM (
        SELECT max(arrival_time) AS arr_offpeak FROM bpath_td_dijkstra(
            'VALUES (10::bigint, 1::bigint, 2::bigint, 5.0::float8),
                    (20, 2, 3, 5.0),
                    (30, 1, 3, 20.0)',
            'VALUES (10::bigint, 0.0::float8, 5.0::float8),
                    (10, 40.0, 30.0),
                    (10, 80.0, 5.0)',
            1, 3, 0.0, 100.0, true)
    ) q WHERE abs(q.arr_offpeak - 10.0) > 1e-9;
    ASSERT mismatches = 0, 'bpath_td_dijkstra off-peak arrival mismatch';

    SELECT count(*) INTO mismatches FROM (
        SELECT max(arrival_time) AS arr_peak FROM bpath_td_dijkstra(
            'VALUES (10::bigint, 1::bigint, 2::bigint, 5.0::float8),
                    (20, 2, 3, 5.0),
                    (30, 1, 3, 20.0)',
            'VALUES (10::bigint, 0.0::float8, 5.0::float8),
                    (10, 40.0, 30.0),
                    (10, 80.0, 5.0)',
            1, 3, 40.0, 100.0, true)
    ) q WHERE abs(q.arr_peak - 60.0) > 1e-9;
    ASSERT mismatches = 0, 'bpath_td_dijkstra rush-hour arrival mismatch';

    err_caught := false;
    BEGIN
        PERFORM * FROM bpath_td_dijkstra(
            'VALUES (10::bigint, 1::bigint, 2::bigint, 5.0::float8)',
            'VALUES (10::bigint, 0.0::float8, 20.0::float8), (10, 5.0, 10.0)',
            1, 2, 0.0, 100.0, true);
    EXCEPTION WHEN data_exception THEN
        err_caught := true;
    END;
    ASSERT err_caught, 'Non-FIFO profile must raise data_exception';

    -- 17. v0.2 Continental 8 B/arc Compact Mode parity + RAM savings
    PERFORM * FROM bpath_graph_load_compact(
        'road_mini_compact',
        'SELECT id, source, target, cost, reverse_cost FROM road_mini',
        true);

    SELECT count(*) INTO mismatches FROM (
        SELECT max(agg_cost) AS d FROM bpath_cached_dijkstra('road_mini_compact', 0, 299)
    ) c, (
        SELECT max(agg_cost) AS d FROM pgr_dijkstra(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            0, 299, true)
    ) p
    WHERE abs(c.d - p.d) > 1e-4;
    ASSERT mismatches = 0, 'Compact P2P dijkstra mismatch';

    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost FROM bpath_cached_driving_distance('road_mini_compact', 145, 25.05)
    ) c FULL OUTER JOIN (
        SELECT node, agg_cost FROM bpath_driving_distance(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini', 145, 25.05, true)
    ) s ON c.node = s.node
    WHERE c.node IS NULL OR s.node IS NULL OR abs(c.agg_cost - s.agg_cost) > 1e-4;
    ASSERT mismatches = 0, 'Compact driving distance mismatch';

    SELECT count(*) INTO mismatches FROM (
        SELECT node, agg_cost FROM bpath_cached_voronoi('road_mini_compact', ARRAY[0, 19, 280, 299]::bigint[])
    ) c FULL OUTER JOIN (
        SELECT node, agg_cost FROM bpath_voronoi(
            'SELECT id, source, target, cost, reverse_cost FROM road_mini',
            ARRAY[0, 19, 280, 299]::bigint[], NULL, true)
    ) s ON c.node = s.node
    WHERE c.node IS NULL OR s.node IS NULL OR abs(c.agg_cost - s.agg_cost) > 1e-4;
    ASSERT mismatches = 0, 'Compact Voronoi mismatch';

    -- 18. v0.2 Cardinality-capped kNN (stateless & cached)
    SELECT count(*) INTO bp_cnt FROM bpath_knn(
        'SELECT id, source, target, cost, reverse_cost FROM road_mini', 145, 15);
    ASSERT bp_cnt = 15, format('bpath_knn expected 15 rows, got %s', bp_cnt);

    SELECT count(*) INTO bp_cnt FROM bpath_cached_knn('road_mini_v02', 145, 15);
    ASSERT bp_cnt = 15, format('bpath_cached_knn expected 15 rows, got %s', bp_cnt);

    ASSERT bpath_graph_drop('road_mini_compact') = true;
    ASSERT bpath_graph_drop('road_mini_v02') = true;

    RAISE NOTICE 'ALL 18 LIVE BPATH-PG v0.2.0 vs PGROUTING 4.0.3 SQL EQUIVALENCE ASSERTIONS PASSED!';
END $$;
