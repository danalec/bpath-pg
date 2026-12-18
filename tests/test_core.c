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
      {10, A, B, 5.0, -1.0, 1},
      {12, A, B, 2.5, -1.0, 1},
      {11, A, B, 2.5, 4.0, 1},
      {20, B, C, -3.0, 1.5, 1},
      {30, B, D, 3.0, 10.0, 1},
      {40, C, D, 0.0, -1.0, 1},
      {50, D, E, 1.25, -1.0, 1},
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

  rc = pg_bpath_run_dijkstra_p2p(ws, &pg, A, C, NULL, &rows, &nrows, err,
                                 sizeof(err));
  CHECK(rc == 0 && nrows == 0 && rows == NULL);

  rc = pg_bpath_run_dijkstra_p2p(ws, &pg, C, E, NULL, &rows, &nrows, err,
                                 sizeof(err));
  CHECK(rc == 0 && nrows == 3);
  CHECK(rows[0].node == C && rows[0].edge == 40 && approx_eq(rows[0].cost, 0.0));
  CHECK(rows[1].node == D && rows[1].edge == 50 && approx_eq(rows[1].agg_cost, 0.0));
  CHECK(rows[2].node == E && rows[2].edge == -1 && approx_eq(rows[2].agg_cost, 1.25));
  free(rows);

  int64_t targets[] = {A, B, E, 999999};
  rc = pg_bpath_run_dijkstra_1tm(ws, &pg, C, targets, 4, &rows, &nrows, err,
                                 sizeof(err));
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

  pg_bpath_raw_edge bad[] = {{1, 1, 2, NAN, -1.0, 0}};
  pg_bpath_graph bad_pg;
  CHECK(pg_bpath_graph_build(bad, 1, true, &bad_pg, err, sizeof(err)) != 0);

  bpath_workspace_destroy(ws);
  pg_bpath_graph_free(&pg);
  printf("  [PASS] test_osm_ids_and_filtering\n");
}

// Test 2: Undirected grid (50x50 = 2,500 nodes): driving distance, kNN cap,
// OD cost matrix (zero settled_map), and exact multi-source Voronoi catchment.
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

  int64_t center = 25 * W + 25;
  pg_bpath_dd_row *dd = NULL;
  size_t ndd = 0;
  CHECK(pg_bpath_run_driving_distance(ws, &pg, &center, 1, 10.0, 0, ebuf, &dd,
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

  // Cardinality-capped kNN (max_nodes = 25 -> exact L1 radius 3 has 25 nodes)
  CHECK(pg_bpath_run_driving_distance(ws, &pg, &center, 1, (double)WEIGHT_MAX,
                                      25, ebuf, &dd, &ndd, err,
                                      sizeof(err)) == 0);
  CHECK(ndd == 25);
  CHECK(approx_eq(dd[24].agg_cost, 3.0));
  free(dd);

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

  pg_bpath_cost_row *cm = NULL;
  size_t ncm = 0;
  CHECK(pg_bpath_run_cost_matrix(ws, &pg, corners, 4, corners, 4, 60.0, NULL,
                                 &cm, &ncm, err, sizeof(err)) == 0);
  CHECK(ncm == 12);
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

// Test 3: v0.2 Goal-Directed P2P (Bidirectional Dijkstra, ALT, Bi-ALT, A*)
static void test_v02_bidir_alt_astar(void) {
  const int W = 40, H = 40;
  const size_t n_edges = (size_t)(W - 1) * H + (size_t)W * (H - 1);
  pg_bpath_raw_edge_xy *raw =
      (pg_bpath_raw_edge_xy *)malloc(n_edges * sizeof(pg_bpath_raw_edge_xy));
  CHECK(raw != NULL);

  size_t k = 0;
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      int64_t u = (int64_t)y * W + x;
      if (x + 1 < W) {
        int64_t eid = (int64_t)(k + 1);
        double w = 1.0 + (double)((x * 7 + y * 13) % 5) * 0.25;
        raw[k++] = (pg_bpath_raw_edge_xy){eid, u, u + 1, w, w,
                                          (double)x, (double)y, (double)(x + 1),
                                          (double)y, 1};
      }
      if (y + 1 < H) {
        int64_t eid = (int64_t)(k + 1);
        double w = 1.0 + (double)((x * 11 + y * 5) % 7) * 0.25;
        raw[k++] = (pg_bpath_raw_edge_xy){eid, u, u + W, w, w,
                                          (double)x, (double)y, (double)x,
                                          (double)(y + 1), 1};
      }
    }
  }

  pg_bpath_graph pg;
  pg_bpath_coords coords;
  char err[256] = {0};
  CHECK(pg_bpath_graph_build_xy(raw, k, true, &pg, &coords, err, sizeof(err)) ==
        0);
  free(raw);

  bpath_workspace *ws = bpath_workspace_create();
  bpath_bi_graph bi;
  bpath_landmarks lm;
  CHECK(bpath_bi_graph_from_csr(&pg.g, 0, &bi) == BPATH_OK);
  CHECK(bpath_landmarks_build_ws(ws, &bi, 8, &lm) == BPATH_OK);

  int64_t src = 0;
  int64_t dst = (int64_t)(H - 1) * W + (W - 1);
  pg_bpath_path_row *r_uni = NULL, *r_bi = NULL, *r_alt = NULL, *r_bialt = NULL,
                    *r_ae = NULL, *r_am = NULL;
  size_t n_uni = 0, n_bi = 0, n_alt = 0, n_bialt = 0, n_ae = 0, n_am = 0;

  CHECK(pg_bpath_run_dijkstra_p2p(ws, &pg, src, dst, NULL, &r_uni, &n_uni, err,
                                  sizeof(err)) == 0);
  CHECK(pg_bpath_run_dijkstra_bidir(ws, &pg, &bi, src, dst, NULL, &r_bi, &n_bi,
                                    err, sizeof(err)) == 0);
  CHECK(pg_bpath_run_alt(ws, &pg, &bi, &lm, src, dst, false, NULL, &r_alt,
                         &n_alt, err, sizeof(err)) == 0);
  CHECK(pg_bpath_run_alt(ws, &pg, &bi, &lm, src, dst, true, NULL, &r_bialt,
                         &n_bialt, err, sizeof(err)) == 0);
  CHECK(pg_bpath_run_astar(ws, &pg, &coords, src, dst, PG_BPATH_HEUR_EUCLIDEAN,
                           1.0, NULL, &r_ae, &n_ae, err, sizeof(err)) == 0);
  CHECK(pg_bpath_run_astar(ws, &pg, &coords, src, dst, PG_BPATH_HEUR_MANHATTAN,
                           1.0, NULL, &r_am, &n_am, err, sizeof(err)) == 0);

  CHECK(n_uni > 1 && n_bi > 1 && n_alt > 1 && n_bialt > 1 && n_ae > 1 &&
        n_am > 1);
  double d_ref = r_uni[n_uni - 1].agg_cost;
  CHECK(approx_eq(r_bi[n_bi - 1].agg_cost, d_ref));
  CHECK(approx_eq(r_alt[n_alt - 1].agg_cost, d_ref));
  CHECK(approx_eq(r_bialt[n_bialt - 1].agg_cost, d_ref));
  CHECK(approx_eq(r_ae[n_ae - 1].agg_cost, d_ref));
  CHECK(approx_eq(r_am[n_am - 1].agg_cost, d_ref));

  free(r_uni);
  free(r_bi);
  free(r_alt);
  free(r_bialt);
  free(r_ae);
  free(r_am);
  bpath_landmarks_free(&lm);
  bpath_bi_graph_free(&bi);
  bpath_workspace_destroy(ws);
  pg_bpath_coords_free(&coords);
  pg_bpath_graph_free(&pg);
  printf("  [PASS] test_v02_bidir_alt_astar (SIMD kernel: %s)\n",
         bpath_kernel_str(bpath_detected_kernel()));
}

// Test 4: v0.2 TRSP (forbidden turn, turn penalty, U-turn prohibition, P-loop)
static void test_v02_trsp_and_ploop(void) {
  // P-loop graph:
  //   1 -> 2 (cost 1)
  //   2 -> 3 (cost 1)  [direct turn 1->2->3 forbidden!]
  //   2 -> 4 (cost 1), 4 -> 5 (cost 1), 5 -> 2 (cost 1) [loop back to 2]
  //   Valid shortest path 1 -> 3: 1 -> 2 -> 4 -> 5 -> 2 -> 3 (cost 5, revisits 2!)
  pg_bpath_raw_edge raw[] = {
      {1, 1, 2, 1.0, -1.0, 1},
      {2, 2, 3, 1.0, -1.0, 1},
      {3, 2, 4, 1.0, -1.0, 1},
      {4, 4, 5, 1.0, -1.0, 1},
      {5, 5, 2, 1.0, -1.0, 1},
  };
  pg_bpath_graph pg;
  char err[256] = {0};
  CHECK(pg_bpath_graph_build(raw, 5, true, &pg, err, sizeof(err)) == 0);

  pg_bpath_raw_turn rules[] = {
      {1, 2, 3, -1.0}, // forbidden turn 1 -> 2 -> 3
  };
  bpath_turn_table tt;
  CHECK(pg_bpath_turn_table_build(&pg, rules, 1, -1.0, &tt, err, sizeof(err)) ==
        0);

  bpath_workspace *ws = bpath_workspace_create();
  pg_bpath_path_row *rows = NULL;
  size_t nrows = 0;
  CHECK(pg_bpath_run_trsp(ws, &pg, &tt, 1, 3, NULL, &rows, &nrows, err,
                          sizeof(err)) == 0);
  CHECK(nrows == 6); // 1 -> 2 -> 4 -> 5 -> 2 -> 3 (exceeds n=5!)
  CHECK(rows[0].node == 1 && rows[1].node == 2 && rows[2].node == 4 &&
        rows[3].node == 5 && rows[4].node == 2 && rows[5].node == 3);
  CHECK(approx_eq(rows[5].agg_cost, 5.0));
  free(rows);
  bpath_turn_table_free(&tt);

  // Finite turn penalty (+2.5 on 1 -> 2 -> 3): total 1 + 1 + 2.5 = 4.5 (< 5.0 P-loop)
  pg_bpath_raw_turn pen_rules[] = {
      {1, 2, 3, 2.5},
  };
  CHECK(pg_bpath_turn_table_build(&pg, pen_rules, 1, 0.0, &tt, err,
                                  sizeof(err)) == 0);
  CHECK(pg_bpath_run_trsp(ws, &pg, &tt, 1, 3, NULL, &rows, &nrows, err,
                          sizeof(err)) == 0);
  CHECK(nrows == 3);
  CHECK(rows[0].node == 1 && rows[1].node == 2 && rows[2].node == 3);
  CHECK(approx_eq(rows[1].cost, 3.5)); // edge 2->3 (1.0) + penalty (2.5)
  CHECK(approx_eq(rows[2].agg_cost, 4.5));
  free(rows);

  bpath_turn_table_free(&tt);
  bpath_workspace_destroy(ws);
  pg_bpath_graph_free(&pg);
  printf("  [PASS] test_v02_trsp_and_ploop\n");
}

// Test 5: v0.2 Periodic FIFO Time-Dependent Routing + Non-FIFO Rejection
static void test_v02_fifo_time_dependent(void) {
  // Two routes from 1 -> 3:
  //   Highway: edge 10 (1 -> 2, static 5.0) + edge 20 (2 -> 3, static 5.0)
  //   Arterial: edge 30 (1 -> 3, static 20.0)
  // Rush-hour profile on edge 10 (period 100): t=0 -> 5, t=40 -> 30, t=80 -> 5.
  pg_bpath_raw_edge raw[] = {
      {10, 1, 2, 5.0, -1.0, 1},
      {20, 2, 3, 5.0, -1.0, 1},
      {30, 1, 3, 20.0, -1.0, 1},
  };
  pg_bpath_graph pg;
  char err[256] = {0};
  CHECK(pg_bpath_graph_build(raw, 3, true, &pg, err, sizeof(err)) == 0);

  pg_bpath_raw_profile_pt pts[] = {
      {10, 0.0, 5.0},
      {10, 40.0, 30.0},
      {10, 80.0, 5.0},
  };
  pg_bpath_td_table td;
  CHECK(pg_bpath_td_table_build(&pg, pts, 3, 100.0, &td, err, sizeof(err)) ==
        0);

  bpath_workspace *ws = bpath_workspace_create();
  pg_bpath_td_path_row *rows = NULL;
  size_t nrows = 0;

  // Off-peak depart at t = 0: highway takes 5 + 5 = 10 -> arrival 10
  CHECK(pg_bpath_run_td_p2p(ws, &pg, &td, 1, 3, 0.0, NULL, &rows, &nrows, err,
                            sizeof(err)) == 0);
  CHECK(nrows == 3 && rows[1].node == 2);
  CHECK(approx_eq(rows[2].agg_cost, 10.0));
  CHECK(approx_eq(rows[2].arrival_time, 10.0));
  free(rows);

  // Rush hour depart at t = 40: highway takes 30 + 5 = 35, arterial takes 20!
  CHECK(pg_bpath_run_td_p2p(ws, &pg, &td, 1, 3, 40.0, NULL, &rows, &nrows, err,
                            sizeof(err)) == 0);
  CHECK(nrows == 2 && rows[0].edge == 30);
  CHECK(approx_eq(rows[1].agg_cost, 20.0));
  CHECK(approx_eq(rows[1].arrival_time, 60.0));
  free(rows);
  pg_bpath_td_table_free(&td);

  // Non-FIFO profile (slope = -2.0 < -1.0) must be rejected cleanly
  pg_bpath_raw_profile_pt bad_pts[] = {
      {10, 0.0, 20.0},
      {10, 5.0, 10.0},
  };
  CHECK(pg_bpath_td_table_build(&pg, bad_pts, 2, 100.0, &td, err,
                                sizeof(err)) != 0);

  bpath_workspace_destroy(ws);
  pg_bpath_graph_free(&pg);
  printf("  [PASS] test_v02_fifo_time_dependent\n");
}

// Test 6: v0.2 Continental 8 B/arc Compact Mode parity & memory savings
static void test_v02_compact_mode(void) {
  const int W = 30, H = 30;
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
        raw[k++] = (pg_bpath_raw_edge){eid, u, u + 1, 2.0, 2.0, 1};
      }
      if (y + 1 < H) {
        int64_t eid = (int64_t)(k + 1);
        raw[k++] = (pg_bpath_raw_edge){eid, u, u + W, 3.0, 3.0, 1};
      }
    }
  }

  pg_bpath_graph pg;
  pg_bpath_compact_graph cpg;
  char err[256] = {0};
  CHECK(pg_bpath_graph_build(raw, k, true, &pg, err, sizeof(err)) == 0);
  CHECK(pg_bpath_compact_graph_build(raw, k, true, &cpg, err, sizeof(err)) ==
        0);
  free(raw);
  CHECK(cpg.mem_bytes < pg.mem_bytes);

  bpath_workspace *ws = bpath_workspace_create();
  bpath_compact_workspace *cws = bpath_compact_workspace_create();

  int64_t src = 0, dst = (int64_t)(H - 1) * W + (W - 1);
  pg_bpath_path_row *r_full = NULL, *r_cmp = NULL;
  size_t n_full = 0, n_cmp = 0;
  CHECK(pg_bpath_run_dijkstra_p2p(ws, &pg, src, dst, NULL, &r_full, &n_full,
                                  err, sizeof(err)) == 0);
  CHECK(pg_bpath_run_compact_p2p(cws, &cpg, src, dst, NULL, &r_cmp, &n_cmp, err,
                                 sizeof(err)) == 0);
  CHECK(n_full > 1 && n_cmp > 1);
  CHECK(approx_eq(r_full[n_full - 1].agg_cost, r_cmp[n_cmp - 1].agg_cost));
  free(r_full);
  free(r_cmp);

  pg_bpath_dd_row *dd_full = NULL, *dd_cmp = NULL;
  size_t ndd_full = 0, ndd_cmp = 0;
  int64_t center = 15 * W + 15;
  CHECK(pg_bpath_run_driving_distance(ws, &pg, &center, 1, 20.0, 0, NULL,
                                      &dd_full, &ndd_full, err,
                                      sizeof(err)) == 0);
  CHECK(pg_bpath_run_compact_driving_distance(cws, &cpg, &center, 1, 20.0, NULL,
                                              &dd_cmp, &ndd_cmp, err,
                                              sizeof(err)) == 0);
  CHECK(ndd_full == ndd_cmp && ndd_cmp > 10);
  free(dd_full);
  free(dd_cmp);

  int64_t seeds[2] = {0, dst};
  pg_bpath_voronoi_row *v_full = NULL, *v_cmp = NULL;
  size_t nv_full = 0, nv_cmp = 0;
  CHECK(pg_bpath_run_voronoi(ws, &pg, seeds, 2, (double)WEIGHT_MAX, NULL,
                             &v_full, &nv_full, err, sizeof(err)) == 0);
  CHECK(pg_bpath_run_compact_voronoi(cws, &cpg, seeds, 2, (double)WEIGHT_MAX,
                                     NULL, &v_cmp, &nv_cmp, err,
                                     sizeof(err)) == 0);
  CHECK(nv_full == (size_t)(W * H) && nv_cmp == nv_full);
  free(v_full);
  free(v_cmp);

  bpath_compact_workspace_destroy(cws);
  bpath_workspace_destroy(ws);
  pg_bpath_compact_graph_free(&cpg);
  pg_bpath_graph_free(&pg);
  printf("  [PASS] test_v02_compact_mode\n");
}

int main(void) {
  printf("Running pg_bpath_core v0.2.0 standalone test suite...\n");
  test_osm_ids_and_filtering();
  test_grid_isochrone_voronoi_matrix();
  test_v02_bidir_alt_astar();
  test_v02_trsp_and_ploop();
  test_v02_fifo_time_dependent();
  test_v02_compact_mode();
  printf("ALL pg_bpath_core v0.2.0 TESTS PASSED.\n");
  return 0;
}
