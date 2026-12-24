#ifndef PG_BPATH_CORE_H
#define PG_BPATH_CORE_H

#include "bpath.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  int64_t id;
  int64_t source;
  int64_t target;
  double cost;
  double reverse_cost;
  uint8_t has_reverse_cost;
} pg_bpath_raw_edge;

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

// penalty < 0 or +INF encodes a forbidden turn (WEIGHT_MAX).
typedef struct {
  int64_t from_vid;
  int64_t via_vid;
  int64_t to_vid;
  double penalty;
} pg_bpath_raw_turn;

typedef struct {
  int64_t edge_id;
  double t;
  double cost;
} pg_bpath_raw_profile_pt;

typedef struct {
  bpath_graph g;
  int64_t *arc_edge_id;
  int64_t *idx_to_vid;
  size_t ht_mask;
  int64_t *ht_keys;
  uint32_t *ht_vals; // NODE_MAX = empty slot
  uint8_t directed;
  size_t mem_bytes;
} pg_bpath_graph;

typedef struct {
  bpath_compact_graph cg;
  int64_t *arc_edge_id;
  int64_t *idx_to_vid;
  size_t ht_mask;
  int64_t *ht_keys;
  uint32_t *ht_vals; // NODE_MAX = empty slot
  uint8_t directed;
  size_t mem_bytes;
} pg_bpath_compact_graph;

typedef struct {
  bpath_profile *profiles;
  size_t n_profiles;
  const bpath_profile **arc_prof; // NULL entry falls back to static CSR weight
  node_t n_arcs;
  double period;
} pg_bpath_td_table;

typedef struct {
  int32_t seq;
  int32_t path_seq;
  int64_t end_vid;
  int64_t node;
  int64_t edge;
  double cost;
  double agg_cost;
} pg_bpath_path_row;

typedef struct {
  int32_t seq;
  int32_t path_seq;
  int64_t node;
  int64_t edge;
  double cost;
  double agg_cost;
  double arrival_time;
} pg_bpath_td_path_row;

typedef struct {
  int32_t seq;
  int64_t from_v;
  int64_t node;
  int64_t edge;
  double cost;
  double agg_cost;
} pg_bpath_dd_row;

typedef struct {
  int64_t start_vid;
  int64_t end_vid;
  double agg_cost;
} pg_bpath_cost_row;

typedef struct {
  int64_t node;
  int64_t nearest_seed;
  int64_t edge;
  double agg_cost;
} pg_bpath_voronoi_row;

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

int pg_bpath_compact_graph_build(const pg_bpath_raw_edge *raw, size_t n_raw,
                                 bool directed, pg_bpath_compact_graph *out,
                                 char *errbuf, size_t errbuf_sz);
void pg_bpath_compact_graph_free(pg_bpath_compact_graph *cpg);
bool pg_bpath_compact_vid_lookup(const pg_bpath_compact_graph *cpg, int64_t vid,
                                 uint32_t *out_idx);
bool pg_bpath_compact_find_arc(const pg_bpath_compact_graph *cpg, uint32_t u,
                               uint32_t v, int64_t *out_edge_id,
                               double *out_cost);

int pg_bpath_turn_table_build(const pg_bpath_graph *pg,
                              const pg_bpath_raw_turn *raw, size_t n_raw,
                              double u_turn_penalty, bpath_turn_table *out,
                              char *errbuf, size_t errbuf_sz);

int pg_bpath_td_table_build(const pg_bpath_graph *pg,
                            const pg_bpath_raw_profile_pt *raw, size_t n_raw,
                            double period, pg_bpath_td_table *out, char *errbuf,
                            size_t errbuf_sz);
void pg_bpath_td_table_free(pg_bpath_td_table *td);

int pg_bpath_run_dijkstra_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, int64_t end_vid,
                              node_t *path_buf, pg_bpath_path_row **out_rows,
                              size_t *out_nrows, char *errbuf,
                              size_t errbuf_sz);

int pg_bpath_run_dijkstra_1tm(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, const int64_t *end_vids,
                              size_t n_ends, pg_bpath_path_row **out_rows,
                              size_t *out_nrows, char *errbuf,
                              size_t errbuf_sz);

int pg_bpath_run_dijkstra_bidir(bpath_workspace *ws, const pg_bpath_graph *pg,
                                const bpath_bi_graph *bi, int64_t start_vid,
                                int64_t end_vid, node_t *path_buf,
                                pg_bpath_path_row **out_rows, size_t *out_nrows,
                                char *errbuf, size_t errbuf_sz);

int pg_bpath_run_alt(bpath_workspace *ws, const pg_bpath_graph *pg,
                     const bpath_bi_graph *bi, const bpath_landmarks *lm,
                     int64_t start_vid, int64_t end_vid, bool bidirectional,
                     node_t *path_buf, pg_bpath_path_row **out_rows,
                     size_t *out_nrows, char *errbuf, size_t errbuf_sz);

int pg_bpath_run_astar(bpath_workspace *ws, const pg_bpath_graph *pg,
                       const pg_bpath_coords *coords, int64_t start_vid,
                       int64_t end_vid, pg_bpath_heur_mode heur_mode,
                       double factor, node_t *path_buf,
                       pg_bpath_path_row **out_rows, size_t *out_nrows,
                       char *errbuf, size_t errbuf_sz);

int pg_bpath_run_trsp(bpath_workspace *ws, const pg_bpath_graph *pg,
                      const bpath_turn_table *tt, int64_t start_vid,
                      int64_t end_vid, node_t *path_buf,
                      pg_bpath_path_row **out_rows, size_t *out_nrows,
                      char *errbuf, size_t errbuf_sz);

int pg_bpath_run_td_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                        const pg_bpath_td_table *td, int64_t start_vid,
                        int64_t end_vid, double departure_time,
                        node_t *path_buf, pg_bpath_td_path_row **out_rows,
                        size_t *out_nrows, char *errbuf, size_t errbuf_sz);

// max_nodes == 0 means unlimited cardinality.
int pg_bpath_run_driving_distance(bpath_workspace *ws, const pg_bpath_graph *pg,
                                  const int64_t *start_vids, size_t n_starts,
                                  double distance, size_t max_nodes,
                                  bpath_entry *entry_buf,
                                  pg_bpath_dd_row **out_rows, size_t *out_nrows,
                                  char *errbuf, size_t errbuf_sz);

int pg_bpath_run_cost_matrix(bpath_workspace *ws, const pg_bpath_graph *pg,
                             const int64_t *start_vids, size_t n_starts,
                             const int64_t *end_vids, size_t n_ends,
                             double max_cost, void (*cancel_cb)(void),
                             pg_bpath_cost_row **out_rows, size_t *out_nrows,
                             char *errbuf, size_t errbuf_sz);

int pg_bpath_run_voronoi(bpath_workspace *ws, const pg_bpath_graph *pg,
                         const int64_t *seed_vids, size_t n_seeds,
                         double max_cost, bpath_entry *entry_buf,
                         pg_bpath_voronoi_row **out_rows, size_t *out_nrows,
                         char *errbuf, size_t errbuf_sz);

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

#endif
