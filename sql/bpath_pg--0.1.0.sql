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
