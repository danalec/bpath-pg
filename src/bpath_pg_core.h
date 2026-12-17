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

// Result row for point-to-point and one-to-many Dijkstra.
typedef struct {
  int32_t seq;
  int32_t path_seq;
  int64_t end_vid;
  int64_t node;
  int64_t edge;
  double cost;
  double agg_cost;
} pg_bpath_path_row;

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

// Build a pg_bpath_graph from raw edges using pgRouting edge filtering rules:
//   * directed == true:
//       - cost >= 0 adds (source -> target, cost)
//       - has_reverse_cost && reverse_cost >= 0 adds (target -> source, reverse_cost)
//   * directed == false:
//       - cost >= 0 adds (source -> target, cost) and (target -> source, cost)
//       - has_reverse_cost && reverse_cost >= 0 adds (target -> source, reverse_cost)
//         and (source -> target, reverse_cost)
// Returns 0 on success, non-zero on invalid input (e.g. NaN weight) or OOM.
int pg_bpath_graph_build(const pg_bpath_raw_edge *raw, size_t n_raw,
                         bool directed, pg_bpath_graph *out, char *errbuf,
                         size_t errbuf_sz);

void pg_bpath_graph_free(pg_bpath_graph *pg);

// Look up BIGINT vertex ID -> internal uint32_t index. Returns true if found.
bool pg_bpath_vid_lookup(const pg_bpath_graph *pg, int64_t vid, node_t *out_idx);

// Find the minimum-weight deterministic arc from u to v (breaking ties by
// lowest original BIGINT edge_id). Returns true if found.
bool pg_bpath_find_arc(const pg_bpath_graph *pg, node_t u, node_t v,
                       int64_t *out_edge_id, double *out_cost);

// Point-to-point shortest path (pgRouting pgr_dijkstra convention).
// entry_buf must have capacity >= pg->g.n (or NULL to allocate transiently).
// Caller frees *out_rows with free().
int pg_bpath_run_dijkstra_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, int64_t end_vid,
                              bpath_entry *entry_buf,
                              pg_bpath_path_row **out_rows, size_t *out_nrows,
                              char *errbuf, size_t errbuf_sz);

// One-to-many shortest paths (kDijkstra).
int pg_bpath_run_dijkstra_1tm(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, const int64_t *end_vids,
                              size_t n_ends, bpath_entry *entry_buf,
                              pg_bpath_path_row **out_rows, size_t *out_nrows,
                              char *errbuf, size_t errbuf_sz);

// Single-source or multi-source bounded driving distance isochrone.
int pg_bpath_run_driving_distance(bpath_workspace *ws, const pg_bpath_graph *pg,
                                  const int64_t *start_vids, size_t n_starts,
                                  double distance, bpath_entry *entry_buf,
                                  pg_bpath_dd_row **out_rows, size_t *out_nrows,
                                  char *errbuf, size_t errbuf_sz);

// Many-to-many OD cost matrix (optional max_cost: pass WEIGHT_MAX for unbounded).
// Optional cancel_cb (may be NULL) is invoked before each source solve.
int pg_bpath_run_cost_matrix(bpath_workspace *ws, const pg_bpath_graph *pg,
                             const int64_t *start_vids, size_t n_starts,
                             const int64_t *end_vids, size_t n_ends,
                             double max_cost, bpath_entry *entry_buf,
                             void (*cancel_cb)(void),
                             pg_bpath_cost_row **out_rows, size_t *out_nrows,
                             char *errbuf, size_t errbuf_sz);

// Multi-source Voronoi / facility catchment partitioning in a single bpath call.
// Pass max_cost = WEIGHT_MAX for full-graph partitioning.
int pg_bpath_run_voronoi(bpath_workspace *ws, const pg_bpath_graph *pg,
                         const int64_t *seed_vids, size_t n_seeds,
                         double max_cost, bpath_entry *entry_buf,
                         pg_bpath_voronoi_row **out_rows, size_t *out_nrows,
                         char *errbuf, size_t errbuf_sz);

#ifdef __cplusplus
}
#endif

#endif // PG_BPATH_CORE_H
