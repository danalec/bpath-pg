#ifndef PG_BPATH_CORE_H
#define PG_BPATH_CORE_H

#include "bpath.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Input edge row ingested from PostgreSQL SPI (pgRouting-compatible schema).
typedef struct {
  int64_t id;
  int64_t source;
  int64_t target;
  double cost;
  double reverse_cost;
  uint8_t has_reverse_cost;
} pg_bpath_raw_edge;

// Input edge row with spatial endpoint coordinates for A* (pgr_aStar schema).
typedef struct {
  int64_t id;
  int64_t source;
  int64_t target;
  double cost;
  double reverse_cost;
  double x1;
  double y1;
  double x2;
  double y2;
  uint8_t has_reverse_cost;
} pg_bpath_raw_edge_xy;

// Per-vertex 2D coordinates indexed by compact internal vertex ID [0..n-1].
typedef struct {
  double *x;
  double *y;
  node_t n;
} pg_bpath_coords;

typedef enum {
  PG_BPATH_HEUR_EUCLIDEAN = 0,
  PG_BPATH_HEUR_MANHATTAN = 1,
  PG_BPATH_HEUR_HAVERSINE = 2
} pg_bpath_heur_mode;

// Raw turn restriction / penalty rule ingested from SQL:
//   (from_vid -> via_vid -> to_vid) with extra turn penalty.
//   penalty < 0.0 or +INF represents a forbidden turn (WEIGHT_MAX).
typedef struct {
  int64_t from_vid;
  int64_t via_vid;
  int64_t to_vid;
  double penalty;
} pg_bpath_raw_turn;

// Raw piecewise-linear travel-time profile breakpoint for FIFO TD routing.
typedef struct {
  int64_t edge_id;
  double t;
  double cost;
} pg_bpath_raw_profile_pt;

// Compact CSR graph + deterministic BIGINT<->uint32_t vertex dictionary +
// per-arc edge IDs.
typedef struct {
  bpath_graph g;
  int64_t *arc_edge_id; // length g.m
  int64_t *idx_to_vid;  // length g.n
  size_t ht_mask;       // hash table capacity - 1 (power of 2; 0 if empty)
  int64_t *ht_keys;     // length ht_mask + 1 (NULL if empty)
  uint32_t *ht_vals;    // length ht_mask + 1; NODE_MAX = empty slot
  uint8_t directed;
  size_t mem_bytes;
} pg_bpath_graph;

// Continental 8 B/arc 32-bit float compact CSR graph (-47% CSR RAM).
typedef struct {
  bpath_compact_graph cg;
  int64_t *arc_edge_id; // length cg.m (1:1 aligned with cg.arcs)
  int64_t *idx_to_vid;  // length cg.n
  size_t ht_mask;
  int64_t *ht_keys;
  uint32_t *ht_vals;
  uint8_t directed;
  size_t mem_bytes;
} pg_bpath_compact_graph;

// Per-arc FIFO travel-time profile table mapped 1:1 to CSR arcs 0..n_arcs-1.
typedef struct {
  bpath_profile *profiles;         // length n_profiles (owned)
  size_t n_profiles;
  const bpath_profile **arc_prof;  // length n_arcs; NULL -> static CSR weight
  node_t n_arcs;
  double period;
} pg_bpath_td_table;

// Result row for point-to-point, one-to-many, Bi-Dijkstra, ALT, A*, and TRSP.
typedef struct {
  int32_t seq;
  int32_t path_seq;
  int64_t end_vid;
  int64_t node;
  int64_t edge;
  double cost;
  double agg_cost;
} pg_bpath_path_row;

// Result row for FIFO time-dependent shortest path.
typedef struct {
  int32_t seq;
  int32_t path_seq;
  int64_t node;
  int64_t edge;
  double cost;
  double agg_cost;
  double arrival_time;
} pg_bpath_td_path_row;

// Result row for driving distance (single-source or multi-source isochrone).
typedef struct {
  int32_t seq;
  int64_t from_v;
  int64_t node;
  int64_t edge;
  double cost;
  double agg_cost;
} pg_bpath_dd_row;

// Result row for many-to-many OD cost matrix.
typedef struct {
  int64_t start_vid;
  int64_t end_vid;
  double agg_cost;
} pg_bpath_cost_row;

// Result row for multi-source Voronoi catchment partitioning.
typedef struct {
  int64_t node;
  int64_t nearest_seed;
  int64_t edge;
  double agg_cost;
} pg_bpath_voronoi_row;

// -----------------------------------------------------------------------------
// Graph Builders & Lookup Helpers
// -----------------------------------------------------------------------------

int pg_bpath_graph_build(const pg_bpath_raw_edge *raw, size_t n_raw,
                         bool directed, pg_bpath_graph *out, char *errbuf,
                         size_t errbuf_sz);

int pg_bpath_graph_build_xy(const pg_bpath_raw_edge_xy *raw, size_t n_raw,
                            bool directed, pg_bpath_graph *out_pg,
                            pg_bpath_coords *out_coords, char *errbuf,
                            size_t errbuf_sz);

void pg_bpath_graph_free(pg_bpath_graph *pg);
void pg_bpath_coords_free(pg_bpath_coords *coords);

bool pg_bpath_vid_lookup(const pg_bpath_graph *pg, int64_t vid,
                         node_t *out_idx);

bool pg_bpath_find_arc(const pg_bpath_graph *pg, node_t u, node_t v,
                       int64_t *out_edge_id, double *out_cost);

// Compact 8 B/arc graph builder & helpers.
int pg_bpath_compact_graph_build(const pg_bpath_raw_edge *raw, size_t n_raw,
                                 bool directed, pg_bpath_compact_graph *out,
                                 char *errbuf, size_t errbuf_sz);
void pg_bpath_compact_graph_free(pg_bpath_compact_graph *cpg);
bool pg_bpath_compact_vid_lookup(const pg_bpath_compact_graph *cpg, int64_t vid,
                                 uint32_t *out_idx);
bool pg_bpath_compact_find_arc(const pg_bpath_compact_graph *cpg, uint32_t u,
                               uint32_t v, int64_t *out_edge_id,
                               double *out_cost);

// Turn table & FIFO time-dependent profile table builders.
int pg_bpath_turn_table_build(const pg_bpath_graph *pg,
                              const pg_bpath_raw_turn *raw, size_t n_raw,
                              double u_turn_penalty, bpath_turn_table *out,
                              char *errbuf, size_t errbuf_sz);

int pg_bpath_td_table_build(const pg_bpath_graph *pg,
                            const pg_bpath_raw_profile_pt *raw, size_t n_raw,
                            double period, pg_bpath_td_table *out, char *errbuf,
                            size_t errbuf_sz);
void pg_bpath_td_table_free(pg_bpath_td_table *td);

// -----------------------------------------------------------------------------
// v0.1 + v0.2 Routing Runners (Full 64-bit IEEE-754 Mode)
// -----------------------------------------------------------------------------

// Sublinear P2P shortest path using bpath_shortest_path_ws (zero settled_map).
// path_buf may be NULL (allocated transiently) or pre-allocated of size pg->g.n.
int pg_bpath_run_dijkstra_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, int64_t end_vid,
                              node_t *path_buf, pg_bpath_path_row **out_rows,
                              size_t *out_nrows, char *errbuf,
                              size_t errbuf_sz);

// One-to-many shortest paths (zero entry_buf writes, O(1) bpath_sparse_node_ws).
int pg_bpath_run_dijkstra_1tm(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, const int64_t *end_vids,
                              size_t n_ends, pg_bpath_path_row **out_rows,
                              size_t *out_nrows, char *errbuf,
                              size_t errbuf_sz);

// Bidirectional Dijkstra over BiCsrGraph.
int pg_bpath_run_dijkstra_bidir(bpath_workspace *ws, const pg_bpath_graph *pg,
                                const bpath_bi_graph *bi, int64_t start_vid,
                                int64_t end_vid, node_t *path_buf,
                                pg_bpath_path_row **out_rows, size_t *out_nrows,
                                char *errbuf, size_t errbuf_sz);

// Landmark-accelerated ALT or symmetric Bi-ALT P2P shortest path.
int pg_bpath_run_alt(bpath_workspace *ws, const pg_bpath_graph *pg,
                     const bpath_bi_graph *bi, const bpath_landmarks *lm,
                     int64_t start_vid, int64_t end_vid, bool bidirectional,
                     node_t *path_buf, pg_bpath_path_row **out_rows,
                     size_t *out_nrows, char *errbuf, size_t errbuf_sz);

// Spatial A* shortest path (Euclidean, Manhattan, or Haversine).
int pg_bpath_run_astar(bpath_workspace *ws, const pg_bpath_graph *pg,
                       const pg_bpath_coords *coords, int64_t start_vid,
                       int64_t end_vid, pg_bpath_heur_mode heur_mode,
                       double factor, node_t *path_buf,
                       pg_bpath_path_row **out_rows, size_t *out_nrows,
                       char *errbuf, size_t errbuf_sz);

// Arc-state Turn-Restricted Shortest Path (TRSP, supports P-loops & U-turns).
int pg_bpath_run_trsp(bpath_workspace *ws, const pg_bpath_graph *pg,
                      const bpath_turn_table *tt, int64_t start_vid,
                      int64_t end_vid, node_t *path_buf,
                      pg_bpath_path_row **out_rows, size_t *out_nrows,
                      char *errbuf, size_t errbuf_sz);

// FIFO Time-Dependent Shortest Path (piecewise-linear periodic travel times).
int pg_bpath_run_td_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                        const pg_bpath_td_table *td, int64_t start_vid,
                        int64_t end_vid, double departure_time,
                        node_t *path_buf, pg_bpath_td_path_row **out_rows,
                        size_t *out_nrows, char *errbuf, size_t errbuf_sz);

// Single-source or multi-source bounded driving distance isochrone
// (pass max_nodes = 0 for unlimited cardinality).
int pg_bpath_run_driving_distance(bpath_workspace *ws, const pg_bpath_graph *pg,
                                  const int64_t *start_vids, size_t n_starts,
                                  double distance, size_t max_nodes,
                                  bpath_entry *entry_buf,
                                  pg_bpath_dd_row **out_rows, size_t *out_nrows,
                                  char *errbuf, size_t errbuf_sz);

// Many-to-many OD cost matrix (zero entry_buf writes, O(1) bpath_sparse_node_ws).
int pg_bpath_run_cost_matrix(bpath_workspace *ws, const pg_bpath_graph *pg,
                             const int64_t *start_vids, size_t n_starts,
                             const int64_t *end_vids, size_t n_ends,
                             double max_cost, void (*cancel_cb)(void),
                             pg_bpath_cost_row **out_rows, size_t *out_nrows,
                             char *errbuf, size_t errbuf_sz);

// Multi-source Voronoi / facility catchment partitioning in a single bpath call.
int pg_bpath_run_voronoi(bpath_workspace *ws, const pg_bpath_graph *pg,
                         const int64_t *seed_vids, size_t n_seeds,
                         double max_cost, bpath_entry *entry_buf,
                         pg_bpath_voronoi_row **out_rows, size_t *out_nrows,
                         char *errbuf, size_t errbuf_sz);

// -----------------------------------------------------------------------------
// v0.2 Continental Compact Mode Runners (8 B/arc float32)
// -----------------------------------------------------------------------------

int pg_bpath_run_compact_p2p(bpath_compact_workspace *cws,
                             const pg_bpath_compact_graph *cpg,
                             int64_t start_vid, int64_t end_vid,
                             uint32_t *path_buf, pg_bpath_path_row **out_rows,
                             size_t *out_nrows, char *errbuf,
                             size_t errbuf_sz);

int pg_bpath_run_compact_driving_distance(
    bpath_compact_workspace *cws, const pg_bpath_compact_graph *cpg,
    const int64_t *start_vids, size_t n_starts, double distance,
    bpath_compact_entry *entry_buf, pg_bpath_dd_row **out_rows,
    size_t *out_nrows, char *errbuf, size_t errbuf_sz);

int pg_bpath_run_compact_voronoi(bpath_compact_workspace *cws,
                                 const pg_bpath_compact_graph *cpg,
                                 const int64_t *seed_vids, size_t n_seeds,
                                 double max_cost,
                                 bpath_compact_entry *entry_buf,
                                 pg_bpath_voronoi_row **out_rows,
                                 size_t *out_nrows, char *errbuf,
                                 size_t errbuf_sz);

#ifdef __cplusplus
}
#endif

#endif // PG_BPATH_CORE_H
