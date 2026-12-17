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

    RAISE NOTICE 'ALL 11 LIVE PG_BPATH vs PGROUTING 4.0.3 SQL EQUIVALENCE ASSERTIONS PASSED!';
END $$;
