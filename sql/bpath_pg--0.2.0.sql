-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION bpath_pg" to load this file. \quit

-- =============================================================================
-- Extension metadata
-- =============================================================================

CREATE FUNCTION bpath_version()
RETURNS TABLE(
    bpath_pg_version TEXT,
    bpath_engine     TEXT,
    node_bits        INT,
    weight_bits      INT
)
AS 'MODULE_PATHNAME', 'bpath_pg_version'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

CREATE FUNCTION bpath_simd_kernel()
RETURNS TEXT
AS 'MODULE_PATHNAME', 'pg_bpath_simd_kernel'
LANGUAGE C IMMUTABLE STRICT PARALLEL SAFE;

-- =============================================================================
-- Stateless pgRouting-compatible SQL API (reads edges_sql via SPI cursor)
-- =============================================================================

-- Point-to-point exact shortest path (drop-in for pgr_dijkstra 1-to-1)
CREATE FUNCTION bpath_dijkstra(
    edges_sql TEXT,
    start_vid BIGINT,
    end_vid   BIGINT,
    directed  BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_dijkstra_p2p'
LANGUAGE C VOLATILE STRICT;

-- One-to-many exact shortest paths (drop-in for pgr_dijkstra 1-to-many / kDijkstra)
CREATE FUNCTION bpath_dijkstra(
    edges_sql TEXT,
    start_vid BIGINT,
    end_vids  BIGINT[],
    directed  BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    end_vid  BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_dijkstra_1tm'
LANGUAGE C VOLATILE STRICT;

-- Bidirectional exact Dijkstra (drop-in for pgr_bdDijkstra)
CREATE FUNCTION bpath_bidir_dijkstra(
    edges_sql TEXT,
    start_vid BIGINT,
    end_vid   BIGINT,
    directed  BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_bidir_dijkstra'
LANGUAGE C VOLATILE STRICT;

-- Spatial A* shortest path (drop-in for pgr_aStar; heuristic: euclidean|manhattan|haversine)
CREATE FUNCTION bpath_astar(
    edges_sql TEXT,
    start_vid BIGINT,
    end_vid   BIGINT,
    directed  BOOLEAN DEFAULT TRUE,
    heuristic TEXT DEFAULT 'euclidean',
    factor    DOUBLE PRECISION DEFAULT 1.0
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_astar'
LANGUAGE C VOLATILE STRICT;

-- Arc-state Turn-Restricted Shortest Path (supports forbidden turns, turn penalties, U-turns & P-loops)
CREATE FUNCTION bpath_trsp(
    edges_sql        TEXT,
    restrictions_sql TEXT,
    start_vid        BIGINT,
    end_vid          BIGINT,
    directed         BOOLEAN DEFAULT TRUE,
    u_turn_penalty   DOUBLE PRECISION DEFAULT NULL
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_trsp'
LANGUAGE C VOLATILE;

-- Periodic FIFO Time-Dependent Shortest Path (validated slope >= -1.0 profiles)
CREATE FUNCTION bpath_td_dijkstra(
    edges_sql      TEXT,
    profiles_sql   TEXT,
    start_vid      BIGINT,
    end_vid        BIGINT,
    departure_time DOUBLE PRECISION,
    period         DOUBLE PRECISION DEFAULT 86400.0,
    directed       BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq          INT,
    path_seq     INT,
    node         BIGINT,
    edge         BIGINT,
    cost         DOUBLE PRECISION,
    agg_cost     DOUBLE PRECISION,
    arrival_time DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_td_dijkstra'
LANGUAGE C VOLATILE;

-- Single-source exact driving distance isochrone (drop-in for pgr_drivingDistance)
CREATE FUNCTION bpath_driving_distance(
    edges_sql TEXT,
    start_vid BIGINT,
    distance  DOUBLE PRECISION,
    directed  BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq      INT,
    from_v   BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_driving_distance_1'
LANGUAGE C VOLATILE STRICT;

-- Multi-source exact driving distance isochrone (single bpath sparse call)
CREATE FUNCTION bpath_driving_distance(
    edges_sql  TEXT,
    start_vids BIGINT[],
    distance   DOUBLE PRECISION,
    directed   BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq      INT,
    from_v   BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_driving_distance_m'
LANGUAGE C VOLATILE STRICT;

-- Cardinality-capped k-Nearest Nodes (exact monotone boundary)
CREATE FUNCTION bpath_knn(
    edges_sql TEXT,
    start_vid BIGINT,
    max_nodes INT,
    max_cost  DOUBLE PRECISION DEFAULT NULL,
    directed  BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq      INT,
    from_v   BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_knn'
LANGUAGE C VOLATILE;

-- Many-to-many OD shortest-path cost matrix (optional max_cost budget cutoff)
CREATE FUNCTION bpath_dijkstra_cost(
    edges_sql  TEXT,
    start_vids BIGINT[],
    end_vids   BIGINT[],
    directed   BOOLEAN DEFAULT TRUE,
    max_cost   DOUBLE PRECISION DEFAULT NULL
)
RETURNS TABLE(
    start_vid BIGINT,
    end_vid   BIGINT,
    agg_cost  DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_dijkstra_cost'
LANGUAGE C VOLATILE;

-- Multi-source exact shortest-path Voronoi / facility catchment partitioning
CREATE FUNCTION bpath_voronoi(
    edges_sql TEXT,
    seed_vids BIGINT[],
    max_cost  DOUBLE PRECISION DEFAULT NULL,
    directed  BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    node         BIGINT,
    nearest_seed BIGINT,
    edge         BIGINT,
    agg_cost     DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_voronoi'
LANGUAGE C VOLATILE;

-- =============================================================================
-- Session-Cached Persistent CSR Graph API (zero SPI / zero malloc per query)
-- =============================================================================

CREATE FUNCTION bpath_graph_load(
    graph_name TEXT,
    edges_sql  TEXT,
    directed   BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    graph_name    TEXT,
    nodes         BIGINT,
    directed_arcs BIGINT,
    directed      BOOLEAN,
    memory_bytes  BIGINT,
    load_ms       DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_graph_load'
LANGUAGE C VOLATILE STRICT;

-- Continental 8 B/arc float32 compact CSR (-47% CSR RAM)
CREATE FUNCTION bpath_graph_load_compact(
    graph_name TEXT,
    edges_sql  TEXT,
    directed   BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    graph_name    TEXT,
    nodes         BIGINT,
    directed_arcs BIGINT,
    directed      BOOLEAN,
    memory_bytes  BIGINT,
    load_ms       DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_graph_load_compact'
LANGUAGE C VOLATILE STRICT;

-- Load CSR + per-vertex (x, y) coordinates for cached A*
CREATE FUNCTION bpath_graph_load_xy(
    graph_name TEXT,
    edges_sql  TEXT,
    directed   BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    graph_name    TEXT,
    nodes         BIGINT,
    directed_arcs BIGINT,
    directed      BOOLEAN,
    memory_bytes  BIGINT,
    load_ms       DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_graph_load_xy'
LANGUAGE C VOLATILE STRICT;

-- Build reverse CSR + k farthest-point peripheral landmarks for ALT / Bi-ALT
CREATE FUNCTION bpath_graph_build_landmarks(
    graph_name TEXT,
    k          INT DEFAULT 16
)
RETURNS TABLE(
    graph_name   TEXT,
    k            INT,
    memory_bytes BIGINT,
    build_ms     DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_graph_build_landmarks'
LANGUAGE C VOLATILE STRICT;

-- Attach sorted turn-restriction table (4096-bit L1 uv_filter) to a cached graph
CREATE FUNCTION bpath_graph_load_turns(
    graph_name       TEXT,
    restrictions_sql TEXT,
    u_turn_penalty   DOUBLE PRECISION DEFAULT NULL
)
RETURNS TABLE(
    graph_name  TEXT,
    rules_count BIGINT,
    build_ms    DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_graph_load_turns'
LANGUAGE C VOLATILE;

-- Attach validated periodic FIFO travel-time profiles to a cached graph
CREATE FUNCTION bpath_graph_load_profiles(
    graph_name   TEXT,
    profiles_sql TEXT,
    period       DOUBLE PRECISION DEFAULT 86400.0
)
RETURNS TABLE(
    graph_name    TEXT,
    profile_count BIGINT,
    period        DOUBLE PRECISION,
    build_ms      DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_graph_load_profiles'
LANGUAGE C VOLATILE;

CREATE FUNCTION bpath_graph_drop(
    graph_name TEXT
)
RETURNS BOOLEAN
AS 'MODULE_PATHNAME', 'pg_bpath_graph_drop'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_graph_list()
RETURNS TABLE(
    graph_name    TEXT,
    nodes         BIGINT,
    directed_arcs BIGINT,
    directed      BOOLEAN,
    memory_bytes  BIGINT,
    load_ms       DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_graph_list'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_dijkstra(
    graph_name TEXT,
    start_vid  BIGINT,
    end_vid    BIGINT
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_dijkstra_p2p'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_dijkstra(
    graph_name TEXT,
    start_vid  BIGINT,
    end_vids   BIGINT[]
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    end_vid  BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_dijkstra_1tm'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_bidir_dijkstra(
    graph_name TEXT,
    start_vid  BIGINT,
    end_vid    BIGINT
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_bidir_dijkstra'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_alt(
    graph_name    TEXT,
    start_vid     BIGINT,
    end_vid       BIGINT,
    bidirectional BOOLEAN DEFAULT TRUE
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_alt'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_astar(
    graph_name TEXT,
    start_vid  BIGINT,
    end_vid    BIGINT,
    heuristic  TEXT DEFAULT 'euclidean',
    factor     DOUBLE PRECISION DEFAULT 1.0
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_astar'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_trsp(
    graph_name TEXT,
    start_vid  BIGINT,
    end_vid    BIGINT
)
RETURNS TABLE(
    seq      INT,
    path_seq INT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_trsp'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_td_dijkstra(
    graph_name     TEXT,
    start_vid      BIGINT,
    end_vid        BIGINT,
    departure_time DOUBLE PRECISION
)
RETURNS TABLE(
    seq          INT,
    path_seq     INT,
    node         BIGINT,
    edge         BIGINT,
    cost         DOUBLE PRECISION,
    agg_cost     DOUBLE PRECISION,
    arrival_time DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_td_dijkstra'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_driving_distance(
    graph_name TEXT,
    start_vid  BIGINT,
    distance   DOUBLE PRECISION
)
RETURNS TABLE(
    seq      INT,
    from_v   BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_driving_distance_1'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_driving_distance(
    graph_name TEXT,
    start_vids BIGINT[],
    distance   DOUBLE PRECISION
)
RETURNS TABLE(
    seq      INT,
    from_v   BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_driving_distance_m'
LANGUAGE C VOLATILE STRICT;

CREATE FUNCTION bpath_cached_knn(
    graph_name TEXT,
    start_vid  BIGINT,
    max_nodes  INT,
    max_cost   DOUBLE PRECISION DEFAULT NULL
)
RETURNS TABLE(
    seq      INT,
    from_v   BIGINT,
    node     BIGINT,
    edge     BIGINT,
    cost     DOUBLE PRECISION,
    agg_cost DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_knn'
LANGUAGE C VOLATILE;

CREATE FUNCTION bpath_cached_dijkstra_cost(
    graph_name TEXT,
    start_vids BIGINT[],
    end_vids   BIGINT[],
    max_cost   DOUBLE PRECISION DEFAULT NULL
)
RETURNS TABLE(
    start_vid BIGINT,
    end_vid   BIGINT,
    agg_cost  DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_dijkstra_cost'
LANGUAGE C VOLATILE;

CREATE FUNCTION bpath_cached_voronoi(
    graph_name TEXT,
    seed_vids  BIGINT[],
    max_cost   DOUBLE PRECISION DEFAULT NULL
)
RETURNS TABLE(
    node         BIGINT,
    nearest_seed BIGINT,
    edge         BIGINT,
    agg_cost     DOUBLE PRECISION
)
AS 'MODULE_PATHNAME', 'pg_bpath_cached_voronoi'
LANGUAGE C VOLATILE;
