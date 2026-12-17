#include "bpath_pg_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

static int approx_eq(double a, double b) { return fabs(a - b) <= 1e-12; }

// Test 1: 64-bit signed OSM-like IDs (including 0, negative, INT64_MAX/MIN),
// parallel edges, negative cost/reverse_cost filtering, directed P2P & 1TM.
static void test_osm_ids_and_filtering(void) {
  const int64_t A = INT64_MIN;
  const int64_t B = -42;
  const int64_t C = 0;
  const int64_t D = 9876543210123LL;
  const int64_t E = INT64_MAX;

  pg_bpath_raw_edge raw[] = {
      // Parallel edges A -> B (id 10 cost 5.0, id 11 cost 2.5, id 12 cost 2.5):
      // deterministic tie-breaker must pick id 11 (cost 2.5).
      {10, A, B, 5.0, -1.0, 1},
      {12, A, B, 2.5, -1.0, 1},
      {11, A, B, 2.5, 4.0, 1},
      // Negative forward cost, positive reverse_cost (only C -> B exists)
      {20, B, C, -3.0, 1.5, 1},
      // B -> D cost 3.0, D -> B cost 10.0
      {30, B, D, 3.0, 10.0, 1},
      // C -> D cost 0.0 (zero-weight edge)
      {40, C, D, 0.0, -1.0, 1},
      // D -> E cost 1.25
      {50, D, E, 1.25, -1.0, 1},
      // Completely disabled edge (cost < 0, reverse_cost < 0)
      {60, A, E, -1.0, -2.0, 1},
  };

  pg_bpath_graph pg;
  char err[256] = {0};
  int rc = pg_bpath_graph_build(raw, sizeof(raw) / sizeof(raw[0]), true, &pg,
                                err, sizeof(err));
  CHECK(rc == 0);
  CHECK(pg.g.n == 5);

  bpath_workspace *ws = bpath_workspace_create();
  CHECK(ws != NULL);

  // P2P: A -> E should follow A -(11, 2.5)-> B -(30, 3.0)-> D -(50, 1.25)-> E (total 6.75)
  pg_bpath_path_row *rows = NULL;
  size_t nrows = 0;
  rc = pg_bpath_run_dijkstra_p2p(ws, &pg, A, E, NULL, &rows, &nrows, err,
                                 sizeof(err));
  CHECK(rc == 0);
  CHECK(nrows == 4);
  CHECK(rows[0].node == A && rows[0].edge == 11 && approx_eq(rows[0].cost, 2.5) &&
         approx_eq(rows[0].agg_cost, 0.0));
  CHECK(rows[1].node == B && rows[1].edge == 30 && approx_eq(rows[1].cost, 3.0) &&
         approx_eq(rows[1].agg_cost, 2.5));
  CHECK(rows[2].node == D && rows[2].edge == 50 && approx_eq(rows[2].cost, 1.25) &&
         approx_eq(rows[2].agg_cost, 5.5));
  CHECK(rows[3].node == E && rows[3].edge == -1 && approx_eq(rows[3].cost, 0.0) &&
         approx_eq(rows[3].agg_cost, 6.75));
  free(rows);

  // P2P: A -> C must be unreachable in directed mode (edge 20 has cost -3.0).
  rc = pg_bpath_run_dijkstra_p2p(ws, &pg, A, C, NULL, &rows, &nrows, err,
                                 sizeof(err));
  CHECK(rc == 0 && nrows == 0 && rows == NULL);

  // P2P: C -> E uses zero-weight edge 40 (C -> D cost 0.0) + edge 50 (1.25)
  rc = pg_bpath_run_dijkstra_p2p(ws, &pg, C, E, NULL, &rows, &nrows, err,
                                 sizeof(err));
  CHECK(rc == 0 && nrows == 3);
  CHECK(rows[0].node == C && rows[0].edge == 40 && approx_eq(rows[0].cost, 0.0));
  CHECK(rows[1].node == D && rows[1].edge == 50 && approx_eq(rows[1].agg_cost, 0.0));
  CHECK(rows[2].node == E && rows[2].edge == -1 && approx_eq(rows[2].agg_cost, 1.25));
  free(rows);

  // 1-to-many from C to {A, B, E, 999999}: A via C->B(1.5)->A(4.0)=5.5, B=1.5, E=1.25
  int64_t targets[] = {A, B, E, 999999};
  rc = pg_bpath_run_dijkstra_1tm(ws, &pg, C, targets, 4, NULL, &rows, &nrows,
                                 err, sizeof(err));
  CHECK(rc == 0 && nrows > 0);
  double dist_a = -1.0, dist_b = -1.0, dist_e = -1.0;
  for (size_t i = 0; i < nrows; ++i) {
    if (rows[i].edge == -1) {
      if (rows[i].end_vid == A) dist_a = rows[i].agg_cost;
      if (rows[i].end_vid == B) dist_b = rows[i].agg_cost;
      if (rows[i].end_vid == E) dist_e = rows[i].agg_cost;
    }
  }
  CHECK(approx_eq(dist_a, 5.5));
  CHECK(approx_eq(dist_b, 1.5));
  CHECK(approx_eq(dist_e, 1.25));
  free(rows);

  // NaN rejection
  pg_bpath_raw_edge bad[] = {{1, 1, 2, NAN, -1.0, 0}};
  pg_bpath_graph bad_pg;
  CHECK(pg_bpath_graph_build(bad, 1, true, &bad_pg, err, sizeof(err)) != 0);

  bpath_workspace_destroy(ws);
  pg_bpath_graph_free(&pg);
  printf("  [PASS] test_osm_ids_and_filtering\n");
}

// Test 2: Undirected grid (50x50 = 2,500 nodes): driving distance, OD cost matrix,
// and exact multi-source Voronoi catchment verified against naive Manhattan exactness.
static void test_grid_isochrone_voronoi_matrix(void) {
  const int W = 50, H = 50;
  const size_t n_edges = (size_t)(W - 1) * H + (size_t)W * (H - 1);
  pg_bpath_raw_edge *raw =
      (pg_bpath_raw_edge *)malloc(n_edges * sizeof(pg_bpath_raw_edge));
  CHECK(raw != NULL);

  size_t k = 0;
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      int64_t u = (int64_t)y * W + x;
      if (x + 1 < W) {
        int64_t eid = (int64_t)(k + 1);
        raw[k++] = (pg_bpath_raw_edge){eid, u, u + 1, 1.0, -1.0, 0};
      }
      if (y + 1 < H) {
        int64_t eid = (int64_t)(k + 1);
        raw[k++] = (pg_bpath_raw_edge){eid, u, u + W, 1.0, -1.0, 0};
      }
    }
  }

  pg_bpath_graph pg;
  char err[256] = {0};
  CHECK(pg_bpath_graph_build(raw, k, false, &pg, err, sizeof(err)) == 0);
  free(raw);
  CHECK(pg.g.n == (node_t)(W * H));

  bpath_workspace *ws = bpath_workspace_create();
  bpath_entry *ebuf = (bpath_entry *)malloc((size_t)pg.g.n * sizeof(bpath_entry));
  CHECK(ws && ebuf);

  // Driving distance from center (25, 25) with radius B = 10:
  // Exact L1 diamond cardinality = 2*B^2 + 2*B + 1 = 221.
  int64_t center = 25 * W + 25;
  pg_bpath_dd_row *dd = NULL;
  size_t ndd = 0;
  CHECK(pg_bpath_run_driving_distance(ws, &pg, &center, 1, 10.0, ebuf, &dd,
                                       &ndd, err, sizeof(err)) == 0);
  CHECK(ndd == 221);
  for (size_t i = 0; i < ndd; ++i) {
    int x = (int)(dd[i].node % W);
    int y = (int)(dd[i].node / W);
    double exact = (double)(abs(x - 25) + abs(y - 25));
    CHECK(approx_eq(dd[i].agg_cost, exact));
    CHECK(dd[i].from_v == center);
    if (i > 0) {
      CHECK(dd[i].agg_cost >= dd[i - 1].agg_cost);
    }
  }
  free(dd);

  // Multi-source Voronoi from 4 corners: every node must be assigned to a
  // corner achieving the exact minimum L1 distance.
  int64_t corners[4] = {0, W - 1, (H - 1) * W, (H - 1) * W + (W - 1)};
  pg_bpath_voronoi_row *vor = NULL;
  size_t nvor = 0;
  CHECK(pg_bpath_run_voronoi(ws, &pg, corners, 4, (double)WEIGHT_MAX, ebuf,
                              &vor, &nvor, err, sizeof(err)) == 0);
  CHECK(nvor == (size_t)(W * H));
  for (size_t i = 0; i < nvor; ++i) {
    int x = (int)(vor[i].node % W);
    int y = (int)(vor[i].node / W);
    double dmin = 1e9;
    for (int c = 0; c < 4; ++c) {
      int cx = (int)(corners[c] % W);
      int cy = (int)(corners[c] / W);
      double dc = (double)(abs(x - cx) + abs(y - cy));
      if (dc < dmin) dmin = dc;
    }
    int sx = (int)(vor[i].nearest_seed % W);
    int sy = (int)(vor[i].nearest_seed / W);
    double ds = (double)(abs(x - sx) + abs(y - sy));
    CHECK(approx_eq(vor[i].agg_cost, dmin));
    CHECK(approx_eq(ds, dmin));
  }
  free(vor);

  // OD Cost Matrix between 4 corners with max_cost = 60.0:
  // adjacent corners are at distance 49 (included), opposite corners at 98 (excluded).
  pg_bpath_cost_row *cm = NULL;
  size_t ncm = 0;
  CHECK(pg_bpath_run_cost_matrix(ws, &pg, corners, 4, corners, 4, 60.0, ebuf,
                                  NULL, &cm, &ncm, err, sizeof(err)) == 0);
  CHECK(ncm == 12); // 4 self (d=0) + 8 adjacent (d=49), 4 opposite (d=98) pruned
  for (size_t i = 0; i < ncm; ++i) {
    if (cm[i].start_vid == cm[i].end_vid) {
      CHECK(approx_eq(cm[i].agg_cost, 0.0));
    } else {
      CHECK(approx_eq(cm[i].agg_cost, 49.0));
    }
  }
  free(cm);

  free(ebuf);
  bpath_workspace_destroy(ws);
  pg_bpath_graph_free(&pg);
  printf("  [PASS] test_grid_isochrone_voronoi_matrix\n");
}

int main(void) {
  printf("Running pg_bpath_core standalone test suite...\n");
  test_osm_ids_and_filtering();
  test_grid_isochrone_voronoi_matrix();
  printf("ALL pg_bpath_core TESTS PASSED.\n");
  return 0;
}
