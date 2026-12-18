#include "bpath_pg_core.h"

#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG_BPATH_PI 3.14159265358979323846
#define PG_BPATH_EARTH_RADIUS_M 6371008.8

static void set_err(char *errbuf, size_t errbuf_sz, const char *msg) {
  if (errbuf && errbuf_sz > 0) {
    snprintf(errbuf, errbuf_sz, "%s", msg);
  }
}

static inline uint64_t hash_i64(int64_t k) {
  uint64_t x = (uint64_t)k;
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ULL;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebULL;
  x ^= x >> 31;
  return x;
}

static inline uint64_t hash_u32(uint32_t k) {
  uint64_t x = (uint64_t)k;
  x ^= x >> 16;
  x *= 0x45d9f3bULL;
  x ^= x >> 16;
  return x;
}

static inline float u32_bits_to_f32(uint32_t u) {
  float f = 0.0f;
  memcpy(&f, &u, sizeof(f));
  return f;
}

static size_t next_pow2(size_t v) {
  size_t p = 16;
  while (p < v && p <= (SIZE_MAX >> 1)) {
    p <<= 1;
  }
  return p;
}

// -----------------------------------------------------------------------------
// 64-bit BIGINT -> uint32_t open-addressing hash map
// -----------------------------------------------------------------------------

typedef struct {
  int64_t *keys;
  uint32_t *vals;
  size_t cap;
  size_t mask;
  size_t count;
} vid_map;

static int vid_map_init(vid_map *m, size_t initial_cap) {
  size_t cap = next_pow2(initial_cap);
  m->keys = (int64_t *)malloc(cap * sizeof(int64_t));
  m->vals = (uint32_t *)malloc(cap * sizeof(uint32_t));
  if (!m->keys || !m->vals) {
    free(m->keys);
    free(m->vals);
    m->keys = NULL;
    m->vals = NULL;
    return -1;
  }
  for (size_t i = 0; i < cap; ++i) {
    m->vals[i] = NODE_MAX;
  }
  m->cap = cap;
  m->mask = cap - 1;
  m->count = 0;
  return 0;
}

static void vid_map_free(vid_map *m) {
  free(m->keys);
  free(m->vals);
  m->keys = NULL;
  m->vals = NULL;
  m->cap = 0;
  m->mask = 0;
  m->count = 0;
}

static int vid_map_grow(vid_map *m) {
  if (m->cap > (SIZE_MAX >> 1)) {
    return -1;
  }
  size_t new_cap = m->cap << 1;
  int64_t *nk = (int64_t *)malloc(new_cap * sizeof(int64_t));
  uint32_t *nv = (uint32_t *)malloc(new_cap * sizeof(uint32_t));
  if (!nk || !nv) {
    free(nk);
    free(nv);
    return -1;
  }
  for (size_t i = 0; i < new_cap; ++i) {
    nv[i] = NODE_MAX;
  }
  size_t nmask = new_cap - 1;
  for (size_t i = 0; i < m->cap; ++i) {
    if (m->vals[i] != NODE_MAX) {
      size_t slot = (size_t)hash_i64(m->keys[i]) & nmask;
      while (nv[slot] != NODE_MAX) {
        slot = (slot + 1) & nmask;
      }
      nk[slot] = m->keys[i];
      nv[slot] = m->vals[i];
    }
  }
  free(m->keys);
  free(m->vals);
  m->keys = nk;
  m->vals = nv;
  m->cap = new_cap;
  m->mask = nmask;
  return 0;
}

static int vid_map_get_or_insert(vid_map *m, int64_t vid, node_t *out_idx) {
  if ((m->count + 1) * 2 >= m->cap) {
    if (vid_map_grow(m) != 0) {
      return -1;
    }
  }
  size_t slot = (size_t)hash_i64(vid) & m->mask;
  while (m->vals[slot] != NODE_MAX) {
    if (m->keys[slot] == vid) {
      *out_idx = (node_t)m->vals[slot];
      return 0;
    }
    slot = (slot + 1) & m->mask;
  }
  if (m->count >= (size_t)(NODE_MAX - 1)) {
    return -1;
  }
  node_t idx = (node_t)m->count++;
  m->keys[slot] = vid;
  m->vals[slot] = (uint32_t)idx;
  *out_idx = idx;
  return 0;
}

static bool ht_lookup_i64(const int64_t *ht_keys, const uint32_t *ht_vals,
                          size_t ht_mask, int64_t vid, uint32_t *out_idx) {
  if (!ht_vals || !ht_keys) {
    return false;
  }
  size_t slot = (size_t)hash_i64(vid) & ht_mask;
  while (ht_vals[slot] != NODE_MAX) {
    if (ht_keys[slot] == vid) {
      if (out_idx) {
        *out_idx = ht_vals[slot];
      }
      return true;
    }
    slot = (slot + 1) & ht_mask;
  }
  return false;
}

bool pg_bpath_vid_lookup(const pg_bpath_graph *pg, int64_t vid,
                         node_t *out_idx) {
  if (!pg || pg->g.n == 0) {
    return false;
  }
  uint32_t idx = 0;
  if (!ht_lookup_i64(pg->ht_keys, pg->ht_vals, pg->ht_mask, vid, &idx)) {
    return false;
  }
  if (out_idx) {
    *out_idx = (node_t)idx;
  }
  return true;
}

bool pg_bpath_compact_vid_lookup(const pg_bpath_compact_graph *cpg, int64_t vid,
                                 uint32_t *out_idx) {
  if (!cpg || cpg->cg.n == 0) {
    return false;
  }
  return ht_lookup_i64(cpg->ht_keys, cpg->ht_vals, cpg->ht_mask, vid, out_idx);
}

void pg_bpath_graph_free(pg_bpath_graph *pg) {
  if (!pg) {
    return;
  }
  free(pg->g.offset);
  free(pg->g.edges);
  free(pg->arc_edge_id);
  free(pg->idx_to_vid);
  free(pg->ht_keys);
  free(pg->ht_vals);
  memset(pg, 0, sizeof(*pg));
}

void pg_bpath_coords_free(pg_bpath_coords *coords) {
  if (!coords) {
    return;
  }
  free(coords->x);
  free(coords->y);
  memset(coords, 0, sizeof(*coords));
}

void pg_bpath_compact_graph_free(pg_bpath_compact_graph *cpg) {
  if (!cpg) {
    return;
  }
  bpath_compact_graph_free(&cpg->cg);
  free(cpg->arc_edge_id);
  free(cpg->idx_to_vid);
  free(cpg->ht_keys);
  free(cpg->ht_vals);
  memset(cpg, 0, sizeof(*cpg));
}

// -----------------------------------------------------------------------------
// Graph Builders (Standard, Spatial XY for A*, Continental Compact 8B/arc)
// -----------------------------------------------------------------------------

int pg_bpath_graph_build(const pg_bpath_raw_edge *raw, size_t n_raw,
                         bool directed, pg_bpath_graph *out, char *errbuf,
                         size_t errbuf_sz) {
  memset(out, 0, sizeof(*out));
  out->directed = directed ? 1u : 0u;

  if (n_raw == 0) {
    return 0;
  }
  if (!raw) {
    set_err(errbuf, errbuf_sz, "pg_bpath: raw edge buffer is NULL");
    return -1;
  }

  vid_map vm;
  size_t init_cap = n_raw < 64 ? 64 : (n_raw > (1u << 22) ? (1u << 22) : n_raw);
  if (vid_map_init(&vm, init_cap) != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating vertex map");
    return -1;
  }

  size_t n_arcs = 0;
  double sum_w = 0.0;

  for (size_t i = 0; i < n_raw; ++i) {
    const pg_bpath_raw_edge *e = &raw[i];
    if (isnan(e->cost) || isinf(e->cost)) {
      vid_map_free(&vm);
      set_err(errbuf, errbuf_sz,
              "pg_bpath: non-finite edge cost (NaN or Infinity) is not allowed");
      return -1;
    }
    if (e->has_reverse_cost &&
        (isnan(e->reverse_cost) || isinf(e->reverse_cost))) {
      vid_map_free(&vm);
      set_err(
          errbuf, errbuf_sz,
          "pg_bpath: non-finite reverse_cost (NaN or Infinity) is not allowed");
      return -1;
    }

    bool use_fwd = (e->cost >= 0.0);
    bool use_rev = (e->has_reverse_cost && e->reverse_cost >= 0.0);
    if (!use_fwd && !use_rev) {
      continue;
    }

    node_t u_idx = 0, v_idx = 0;
    if (vid_map_get_or_insert(&vm, e->source, &u_idx) != 0 ||
        vid_map_get_or_insert(&vm, e->target, &v_idx) != 0) {
      vid_map_free(&vm);
      set_err(errbuf, errbuf_sz,
              "pg_bpath: out of memory or vertex count exceeds uint32_t");
      return -1;
    }

    if (directed) {
      if (use_fwd) {
        n_arcs += 1;
        sum_w += e->cost;
      }
      if (use_rev) {
        n_arcs += 1;
        sum_w += e->reverse_cost;
      }
    } else {
      if (use_fwd) {
        n_arcs += 2;
        sum_w += 2.0 * e->cost;
      }
      if (use_rev) {
        n_arcs += 2;
        sum_w += 2.0 * e->reverse_cost;
      }
    }
  }

  if (vm.count == 0 || n_arcs == 0) {
    vid_map_free(&vm);
    return 0;
  }
  if (n_arcs >= (size_t)(NODE_MAX - 1)) {
    vid_map_free(&vm);
    set_err(errbuf, errbuf_sz, "pg_bpath: directed arc count exceeds uint32_t");
    return -1;
  }

  node_t n = (node_t)vm.count;
  node_t m = (node_t)n_arcs;

  node_t *offset = (node_t *)calloc((size_t)n + 1, sizeof(node_t));
  Edge *edges = (Edge *)malloc((size_t)m * sizeof(Edge));
  int64_t *arc_edge_id = (int64_t *)malloc((size_t)m * sizeof(int64_t));
  int64_t *idx_to_vid = (int64_t *)malloc((size_t)n * sizeof(int64_t));
  node_t *cursor = (node_t *)malloc((size_t)n * sizeof(node_t));

  if (!offset || !edges || !arc_edge_id || !idx_to_vid || !cursor) {
    free(offset);
    free(edges);
    free(arc_edge_id);
    free(idx_to_vid);
    free(cursor);
    vid_map_free(&vm);
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating CSR arrays");
    return -1;
  }

  for (size_t i = 0; i < vm.cap; ++i) {
    if (vm.vals[i] != NODE_MAX) {
      idx_to_vid[vm.vals[i]] = vm.keys[i];
    }
  }

  out->g.n = n;
  out->g.m = m;
  out->g.offset = offset;
  out->g.edges = edges;
  out->g.mean_weight = (weight_t)(sum_w / (double)m);
  out->arc_edge_id = arc_edge_id;
  out->idx_to_vid = idx_to_vid;
  out->ht_mask = vm.mask;
  out->ht_keys = vm.keys;
  out->ht_vals = vm.vals;
  out->mem_bytes = ((size_t)n + 1) * sizeof(node_t) +
                   (size_t)m * (sizeof(Edge) + sizeof(int64_t)) +
                   (size_t)n * sizeof(int64_t) +
                   vm.cap * (sizeof(int64_t) + sizeof(uint32_t));

  for (size_t i = 0; i < n_raw; ++i) {
    const pg_bpath_raw_edge *e = &raw[i];
    bool use_fwd = (e->cost >= 0.0);
    bool use_rev = (e->has_reverse_cost && e->reverse_cost >= 0.0);
    if (!use_fwd && !use_rev) {
      continue;
    }
    node_t u = 0, v = 0;
    pg_bpath_vid_lookup(out, e->source, &u);
    pg_bpath_vid_lookup(out, e->target, &v);
    if (directed) {
      if (use_fwd) {
        offset[u + 1]++;
      }
      if (use_rev) {
        offset[v + 1]++;
      }
    } else {
      if (use_fwd) {
        offset[u + 1]++;
        offset[v + 1]++;
      }
      if (use_rev) {
        offset[v + 1]++;
        offset[u + 1]++;
      }
    }
  }

  for (node_t u = 0; u < n; ++u) {
    offset[u + 1] += offset[u];
    cursor[u] = offset[u];
  }

  for (size_t i = 0; i < n_raw; ++i) {
    const pg_bpath_raw_edge *e = &raw[i];
    bool use_fwd = (e->cost >= 0.0);
    bool use_rev = (e->has_reverse_cost && e->reverse_cost >= 0.0);
    if (!use_fwd && !use_rev) {
      continue;
    }
    node_t u = 0, v = 0;
    pg_bpath_vid_lookup(out, e->source, &u);
    pg_bpath_vid_lookup(out, e->target, &v);

    if (directed) {
      if (use_fwd) {
        node_t pos = cursor[u]++;
        edges[pos].v = v;
        edges[pos].w = (weight_t)e->cost;
        arc_edge_id[pos] = e->id;
      }
      if (use_rev) {
        node_t pos = cursor[v]++;
        edges[pos].v = u;
        edges[pos].w = (weight_t)e->reverse_cost;
        arc_edge_id[pos] = e->id;
      }
    } else {
      if (use_fwd) {
        node_t pu = cursor[u]++;
        edges[pu].v = v;
        edges[pu].w = (weight_t)e->cost;
        arc_edge_id[pu] = e->id;

        node_t pv = cursor[v]++;
        edges[pv].v = u;
        edges[pv].w = (weight_t)e->cost;
        arc_edge_id[pv] = e->id;
      }
      if (use_rev) {
        node_t pv = cursor[v]++;
        edges[pv].v = u;
        edges[pv].w = (weight_t)e->reverse_cost;
        arc_edge_id[pv] = e->id;

        node_t pu = cursor[u]++;
        edges[pu].v = v;
        edges[pu].w = (weight_t)e->reverse_cost;
        arc_edge_id[pu] = e->id;
      }
    }
  }

  free(cursor);
  return 0;
}

int pg_bpath_graph_build_xy(const pg_bpath_raw_edge_xy *raw, size_t n_raw,
                            bool directed, pg_bpath_graph *out_pg,
                            pg_bpath_coords *out_coords, char *errbuf,
                            size_t errbuf_sz) {
  memset(out_pg, 0, sizeof(*out_pg));
  memset(out_coords, 0, sizeof(*out_coords));
  if (n_raw == 0) {
    out_pg->directed = directed ? 1u : 0u;
    return 0;
  }
  if (!raw) {
    set_err(errbuf, errbuf_sz, "pg_bpath: raw XY edge buffer is NULL");
    return -1;
  }

  pg_bpath_raw_edge *plain =
      (pg_bpath_raw_edge *)malloc(n_raw * sizeof(pg_bpath_raw_edge));
  if (!plain) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating edge copy");
    return -1;
  }
  for (size_t i = 0; i < n_raw; ++i) {
    if (!isfinite(raw[i].x1) || !isfinite(raw[i].y1) || !isfinite(raw[i].x2) ||
        !isfinite(raw[i].y2)) {
      free(plain);
      set_err(errbuf, errbuf_sz,
              "pg_bpath: non-finite vertex coordinates (x1, y1, x2, y2)");
      return -1;
    }
    plain[i].id = raw[i].id;
    plain[i].source = raw[i].source;
    plain[i].target = raw[i].target;
    plain[i].cost = raw[i].cost;
    plain[i].reverse_cost = raw[i].reverse_cost;
    plain[i].has_reverse_cost = raw[i].has_reverse_cost;
  }

  int rc = pg_bpath_graph_build(plain, n_raw, directed, out_pg, errbuf,
                                errbuf_sz);
  free(plain);
  if (rc != 0 || out_pg->g.n == 0) {
    return rc;
  }

  double *xs = (double *)calloc((size_t)out_pg->g.n, sizeof(double));
  double *ys = (double *)calloc((size_t)out_pg->g.n, sizeof(double));
  if (!xs || !ys) {
    free(xs);
    free(ys);
    pg_bpath_graph_free(out_pg);
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating coordinates");
    return -1;
  }

  for (size_t i = 0; i < n_raw; ++i) {
    node_t u = 0, v = 0;
    if (pg_bpath_vid_lookup(out_pg, raw[i].source, &u)) {
      xs[u] = raw[i].x1;
      ys[u] = raw[i].y1;
    }
    if (pg_bpath_vid_lookup(out_pg, raw[i].target, &v)) {
      xs[v] = raw[i].x2;
      ys[v] = raw[i].y2;
    }
  }

  out_coords->x = xs;
  out_coords->y = ys;
  out_coords->n = out_pg->g.n;
  return 0;
}

int pg_bpath_compact_graph_build(const pg_bpath_raw_edge *raw, size_t n_raw,
                                 bool directed, pg_bpath_compact_graph *out,
                                 char *errbuf, size_t errbuf_sz) {
  memset(out, 0, sizeof(*out));
  out->directed = directed ? 1u : 0u;
  if (n_raw == 0) {
    return 0;
  }

  pg_bpath_graph tmp;
  if (pg_bpath_graph_build(raw, n_raw, directed, &tmp, errbuf, errbuf_sz) != 0) {
    return -1;
  }
  if (tmp.g.n == 0) {
    pg_bpath_graph_free(&tmp);
    return 0;
  }

  bpath_status st = bpath_compact_graph_from_csr(&tmp.g, &out->cg);
  if (st != BPATH_OK) {
    pg_bpath_graph_free(&tmp);
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  // Free the 16 B/arc Edge[] + offset[] immediately; keep compact 8 B/arc cg.
  free(tmp.g.offset);
  free(tmp.g.edges);

  out->arc_edge_id = tmp.arc_edge_id;
  out->idx_to_vid = tmp.idx_to_vid;
  out->ht_mask = tmp.ht_mask;
  out->ht_keys = tmp.ht_keys;
  out->ht_vals = tmp.ht_vals;
  out->directed = tmp.directed;

  size_t ht_cap = out->ht_mask + 1;
  out->mem_bytes = bpath_compact_graph_memory_bytes(&out->cg) +
                   (size_t)out->cg.m * sizeof(int64_t) +
                   (size_t)out->cg.n * sizeof(int64_t) +
                   ht_cap * (sizeof(int64_t) + sizeof(uint32_t));
  return 0;
}

// -----------------------------------------------------------------------------
// Arc Lookups (Full & Compact)
// -----------------------------------------------------------------------------

bool pg_bpath_find_arc(const pg_bpath_graph *pg, node_t u, node_t v,
                       int64_t *out_edge_id, double *out_cost) {
  if (!pg || u >= pg->g.n || v >= pg->g.n) {
    return false;
  }
  bool found = false;
  double best_w = 0.0;
  int64_t best_id = 0;
  node_t beg = pg->g.offset[u];
  node_t end = pg->g.offset[u + 1];
  for (node_t e = beg; e < end; ++e) {
    if (pg->g.edges[e].v == v) {
      double w = (double)pg->g.edges[e].w;
      int64_t eid = pg->arc_edge_id[e];
      if (!found || w < best_w || (w == best_w && eid < best_id)) {
        found = true;
        best_w = w;
        best_id = eid;
      }
    }
  }
  if (found) {
    if (out_edge_id) {
      *out_edge_id = best_id;
    }
    if (out_cost) {
      *out_cost = best_w;
    }
  }
  return found;
}

bool pg_bpath_compact_find_arc(const pg_bpath_compact_graph *cpg, uint32_t u,
                               uint32_t v, int64_t *out_edge_id,
                               double *out_cost) {
  if (!cpg || u >= cpg->cg.n || v >= cpg->cg.n) {
    return false;
  }
  bool found = false;
  double best_w = 0.0;
  int64_t best_id = 0;
  uint32_t beg = cpg->cg.offset[u];
  uint32_t end = cpg->cg.offset[u + 1];
  for (uint32_t e = beg; e < end; ++e) {
    uint64_t packed = cpg->cg.arcs[e];
    uint32_t dst = (uint32_t)packed;
    if (dst == v) {
      uint32_t hi = (uint32_t)(packed >> 32);
      double w =
          cpg->cg.int_packed ? (double)hi : (double)u32_bits_to_f32(hi);
      int64_t eid = cpg->arc_edge_id[e];
      if (!found || w < best_w || (w == best_w && eid < best_id)) {
        found = true;
        best_w = w;
        best_id = eid;
      }
    }
  }
  if (found) {
    if (out_edge_id) {
      *out_edge_id = best_id;
    }
    if (out_cost) {
      *out_cost = best_w;
    }
  }
  return found;
}

// -----------------------------------------------------------------------------
// Turn Table & FIFO Time-Dependent Profile Table Builders
// -----------------------------------------------------------------------------

int pg_bpath_turn_table_build(const pg_bpath_graph *pg,
                              const pg_bpath_raw_turn *raw, size_t n_raw,
                              double u_turn_penalty, bpath_turn_table *out,
                              char *errbuf, size_t errbuf_sz) {
  memset(out, 0, sizeof(*out));
  if (!pg) {
    set_err(errbuf, errbuf_sz, "pg_bpath: graph is NULL");
    return -1;
  }
  if (isnan(u_turn_penalty)) {
    set_err(errbuf, errbuf_sz, "pg_bpath: u_turn_penalty cannot be NaN");
    return -1;
  }
  weight_t utp =
      (u_turn_penalty < 0.0 || isinf(u_turn_penalty)) ? WEIGHT_MAX
                                                      : (weight_t)u_turn_penalty;

  bpath_turn_rule *rules = NULL;
  size_t n_valid = 0;
  if (n_raw > 0) {
    if (!raw) {
      set_err(errbuf, errbuf_sz, "pg_bpath: raw turn buffer is NULL");
      return -1;
    }
    rules = (bpath_turn_rule *)malloc(n_raw * sizeof(bpath_turn_rule));
    if (!rules) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating turn rules");
      return -1;
    }
    for (size_t i = 0; i < n_raw; ++i) {
      if (isnan(raw[i].penalty)) {
        free(rules);
        set_err(errbuf, errbuf_sz, "pg_bpath: turn penalty cannot be NaN");
        return -1;
      }
      node_t u = 0, v = 0, w = 0;
      if (!pg_bpath_vid_lookup(pg, raw[i].from_vid, &u) ||
          !pg_bpath_vid_lookup(pg, raw[i].via_vid, &v) ||
          !pg_bpath_vid_lookup(pg, raw[i].to_vid, &w)) {
        continue;
      }
      weight_t pen = (raw[i].penalty < 0.0 || isinf(raw[i].penalty))
                         ? WEIGHT_MAX
                         : (weight_t)raw[i].penalty;
      rules[n_valid].u = u;
      rules[n_valid].v = v;
      rules[n_valid].w = w;
      rules[n_valid].penalty = pen;
      n_valid++;
    }
  }

  bpath_status st = bpath_turn_table_create(rules, n_valid, utp, out);
  free(rules);
  if (st != BPATH_OK) {
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }
  return 0;
}

static int cmp_raw_profile_pt(const void *a, const void *b) {
  const pg_bpath_raw_profile_pt *pa = (const pg_bpath_raw_profile_pt *)a;
  const pg_bpath_raw_profile_pt *pb = (const pg_bpath_raw_profile_pt *)b;
  if (pa->edge_id != pb->edge_id) {
    return (pa->edge_id > pb->edge_id) - (pa->edge_id < pb->edge_id);
  }
  return (pa->t > pb->t) - (pa->t < pb->t);
}

void pg_bpath_td_table_free(pg_bpath_td_table *td) {
  if (!td) {
    return;
  }
  if (td->profiles) {
    for (size_t i = 0; i < td->n_profiles; ++i) {
      bpath_profile_free(&td->profiles[i]);
    }
    free(td->profiles);
  }
  free((void *)td->arc_prof);
  memset(td, 0, sizeof(*td));
}

int pg_bpath_td_table_build(const pg_bpath_graph *pg,
                            const pg_bpath_raw_profile_pt *raw, size_t n_raw,
                            double period, pg_bpath_td_table *out, char *errbuf,
                            size_t errbuf_sz) {
  memset(out, 0, sizeof(*out));
  if (!pg) {
    set_err(errbuf, errbuf_sz, "pg_bpath: graph is NULL");
    return -1;
  }
  if (!isfinite(period) || period < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: period must be finite and non-negative");
    return -1;
  }
  out->n_arcs = pg->g.m;
  out->period = period;
  if (pg->g.m == 0) {
    return 0;
  }

  const bpath_profile **arc_prof =
      (const bpath_profile **)calloc((size_t)pg->g.m, sizeof(bpath_profile *));
  if (!arc_prof) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: out of memory allocating arc profile table");
    return -1;
  }
  out->arc_prof = arc_prof;
  if (n_raw == 0) {
    return 0;
  }
  if (!raw) {
    pg_bpath_td_table_free(out);
    set_err(errbuf, errbuf_sz, "pg_bpath: raw profile buffer is NULL");
    return -1;
  }

  pg_bpath_raw_profile_pt *sorted =
      (pg_bpath_raw_profile_pt *)malloc(n_raw * sizeof(pg_bpath_raw_profile_pt));
  if (!sorted) {
    pg_bpath_td_table_free(out);
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory sorting profile points");
    return -1;
  }
  memcpy(sorted, raw, n_raw * sizeof(pg_bpath_raw_profile_pt));
  qsort(sorted, n_raw, sizeof(pg_bpath_raw_profile_pt), cmp_raw_profile_pt);

  // Count distinct edge IDs in profiles.
  size_t n_groups = 1;
  for (size_t i = 1; i < n_raw; ++i) {
    if (sorted[i].edge_id != sorted[i - 1].edge_id) {
      n_groups++;
    }
  }

  bpath_profile *profiles =
      (bpath_profile *)calloc(n_groups, sizeof(bpath_profile));
  vid_map eid_to_prof;
  if (!profiles || vid_map_init(&eid_to_prof, n_groups * 2 + 16) != 0) {
    free(profiles);
    free(sorted);
    pg_bpath_td_table_free(out);
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating profiles");
    return -1;
  }
  out->profiles = profiles;
  out->n_profiles = n_groups;

  size_t gidx = 0;
  size_t i = 0;
  while (i < n_raw) {
    size_t j = i + 1;
    while (j < n_raw && sorted[j].edge_id == sorted[i].edge_id) {
      j++;
    }
    size_t glen = j - i;
    bpath_profile_point *pts =
        (bpath_profile_point *)malloc(glen * sizeof(bpath_profile_point));
    if (!pts) {
      vid_map_free(&eid_to_prof);
      free(sorted);
      pg_bpath_td_table_free(out);
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building profile");
      return -1;
    }
    for (size_t k = 0; k < glen; ++k) {
      pts[k].t = sorted[i + k].t;
      pts[k].w = sorted[i + k].cost;
    }
    bpath_status st =
        bpath_profile_create(pts, glen, period, &profiles[gidx]);
    free(pts);
    if (st != BPATH_OK) {
      vid_map_free(&eid_to_prof);
      free(sorted);
      pg_bpath_td_table_free(out);
      set_err(errbuf, errbuf_sz,
              "pg_bpath: invalid or non-FIFO travel-time profile (requires slope >= -1.0 and non-negative finite costs)");
      return -1;
    }
    node_t dummy = 0;
    if (vid_map_get_or_insert(&eid_to_prof, sorted[i].edge_id, &dummy) != 0) {
      vid_map_free(&eid_to_prof);
      free(sorted);
      pg_bpath_td_table_free(out);
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory indexing profiles");
      return -1;
    }
    gidx++;
    i = j;
  }
  free(sorted);

  // Bind each CSR arc 0..m-1 to its profile pointer (if present).
  for (node_t a = 0; a < pg->g.m; ++a) {
    uint32_t pidx = 0;
    if (ht_lookup_i64(eid_to_prof.keys, eid_to_prof.vals, eid_to_prof.mask,
                      pg->arc_edge_id[a], &pidx)) {
      arc_prof[a] = &profiles[pidx];
    }
  }
  vid_map_free(&eid_to_prof);
  return 0;
}

// -----------------------------------------------------------------------------
// Shared Helpers: Unique Vertex Collection & Vertex-Path Emission
// -----------------------------------------------------------------------------

static int collect_unique_indices_raw(const int64_t *ht_keys,
                                      const uint32_t *ht_vals, size_t ht_mask,
                                      uint32_t n_nodes, const int64_t *vids,
                                      size_t n_vids, uint32_t **out_idxs,
                                      size_t *out_n) {
  *out_idxs = NULL;
  *out_n = 0;
  if (n_vids == 0 || !vids || n_nodes == 0) {
    return 0;
  }
  uint32_t *idxs = (uint32_t *)malloc(n_vids * sizeof(uint32_t));
  size_t cap = next_pow2(n_vids * 2 + 16);
  uint32_t *seen = (uint32_t *)malloc(cap * sizeof(uint32_t));
  if (!idxs || !seen) {
    free(idxs);
    free(seen);
    return -1;
  }
  for (size_t i = 0; i < cap; ++i) {
    seen[i] = NODE_MAX;
  }
  size_t mask = cap - 1;
  size_t cnt = 0;
  for (size_t i = 0; i < n_vids; ++i) {
    uint32_t idx = 0;
    if (!ht_lookup_i64(ht_keys, ht_vals, ht_mask, vids[i], &idx)) {
      continue;
    }
    size_t slot = (size_t)hash_u32(idx) & mask;
    bool dup = false;
    while (seen[slot] != NODE_MAX) {
      if (seen[slot] == idx) {
        dup = true;
        break;
      }
      slot = (slot + 1) & mask;
    }
    if (!dup) {
      seen[slot] = idx;
      idxs[cnt++] = idx;
    }
  }
  free(seen);
  *out_idxs = idxs;
  *out_n = cnt;
  return 0;
}

static int emit_vertex_path_rows(const pg_bpath_graph *pg,
                                 const node_t *path_nodes, node_t path_len,
                                 int64_t end_vid, const bpath_turn_table *tt,
                                 pg_bpath_path_row **out_rows,
                                 size_t *out_nrows) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (path_len == 0) {
    return 0;
  }
  pg_bpath_path_row *rows =
      (pg_bpath_path_row *)malloc((size_t)path_len * sizeof(pg_bpath_path_row));
  if (!rows) {
    return -1;
  }
  double agg = 0.0;
  for (node_t k = 0; k < path_len; ++k) {
    node_t u = path_nodes[k];
    int64_t eid = -1;
    double step_cost = 0.0;
    if (k + 1 < path_len) {
      node_t v = path_nodes[k + 1];
      pg_bpath_find_arc(pg, u, v, &eid, &step_cost);
      if (tt && k > 0) {
        weight_t pen = bpath_turn_table_penalty(tt, path_nodes[k - 1], u, v);
        if (pen < WEIGHT_MAX) {
          step_cost += (double)pen;
        }
      }
    }
    rows[k].seq = (int32_t)(k + 1);
    rows[k].path_seq = (int32_t)(k + 1);
    rows[k].end_vid = end_vid;
    rows[k].node = pg->idx_to_vid[u];
    rows[k].edge = eid;
    rows[k].cost = step_cost;
    rows[k].agg_cost = agg;
    agg += step_cost;
  }
  *out_rows = rows;
  *out_nrows = (size_t)path_len;
  return 0;
}

static int make_self_path_row(int64_t vid, pg_bpath_path_row **out_rows,
                              size_t *out_nrows, char *errbuf,
                              size_t errbuf_sz) {
  pg_bpath_path_row *r =
      (pg_bpath_path_row *)malloc(sizeof(pg_bpath_path_row));
  if (!r) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory");
    return -1;
  }
  r->seq = 1;
  r->path_seq = 1;
  r->end_vid = vid;
  r->node = vid;
  r->edge = -1;
  r->cost = 0.0;
  r->agg_cost = 0.0;
  *out_rows = r;
  *out_nrows = 1;
  return 0;
}

// -----------------------------------------------------------------------------
// v0.2 Optimized P2P, 1-to-Many, Bi-Dijkstra, ALT/Bi-ALT, A*, TRSP, TD
// -----------------------------------------------------------------------------

int pg_bpath_run_dijkstra_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, int64_t end_vid,
                              node_t *path_buf, pg_bpath_path_row **out_rows,
                              size_t *out_nrows, char *errbuf,
                              size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!ws || !pg || pg->g.n == 0) {
    return 0;
  }

  node_t s_idx = 0, t_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx) ||
      !pg_bpath_vid_lookup(pg, end_vid, &t_idx)) {
    return 0;
  }
  if (s_idx == t_idx) {
    return make_self_path_row(start_vid, out_rows, out_nrows, errbuf, errbuf_sz);
  }

  node_t *pbuf = path_buf;
  bool own_buf = false;
  if (!pbuf) {
    pbuf = (node_t *)malloc((size_t)pg->g.n * sizeof(node_t));
    if (!pbuf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating path buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_path_result res;
  bpath_status st = bpath_shortest_path_ws(ws, &pg->g, s_idx, t_idx, pbuf,
                                           pg->g.n, &res);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(pbuf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  int rc = 0;
  if (res.found && res.path_len > 0) {
    rc = emit_vertex_path_rows(pg, pbuf, res.path_len, end_vid, NULL, out_rows,
                               out_nrows);
  }
  if (own_buf) {
    free(pbuf);
  }
  if (rc != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building path rows");
    return -1;
  }
  return 0;
}

int pg_bpath_run_dijkstra_1tm(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, const int64_t *end_vids,
                              size_t n_ends, pg_bpath_path_row **out_rows,
                              size_t *out_nrows, char *errbuf,
                              size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!ws || !pg || pg->g.n == 0 || n_ends == 0 || !end_vids) {
    return 0;
  }

  node_t s_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx)) {
    return 0;
  }

  uint32_t *t_idxs = NULL;
  size_t n_t = 0;
  if (collect_unique_indices_raw(pg->ht_keys, pg->ht_vals, pg->ht_mask,
                                 (uint32_t)pg->g.n, end_vids, n_ends, &t_idxs,
                                 &n_t) != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory deduplicating targets");
    return -1;
  }
  if (n_t == 0) {
    free(t_idxs);
    return 0;
  }

  bpath_opts opts = bpath_opts_default();
  opts.targets = (const node_t *)t_idxs;
  opts.len_targets = (node_t)n_t;
  opts.flags = BPATH_BOUND_INCLUSIVE | BPATH_STOP_ALL_TARGETS;

  // v0.2 zero-copy: pass out_buf = NULL, out_cap = 0, then reconstruct each
  // target's path via O(1) bpath_sparse_node_ws(ws, ...) with zero settled_map!
  node_t n_settled = 0;
  bpath_result res;
  bpath_status st = bpath_query_sparse_ws(ws, &pg->g, &s_idx, NULL, 1, &opts,
                                          NULL, 0, &n_settled, &res);
  if (st != BPATH_OK) {
    free(t_idxs);
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  pg_bpath_path_row *rows = NULL;
  size_t nrows = 0, cap_rows = 0;
  int32_t seq = 0;

  size_t chain_cap = 64;
  node_t *chain = (node_t *)malloc(chain_cap * sizeof(node_t));
  if (!chain) {
    free(t_idxs);
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating chain buffer");
    return -1;
  }

  int rc = 0;
  for (size_t i = 0; i < n_t; ++i) {
    node_t ti = (node_t)t_idxs[i];
    weight_t d_cur = 0.0;
    node_t pr_cur = NODE_MAX;
    if (!bpath_sparse_node_ws(ws, ti, &d_cur, &pr_cur, NULL)) {
      continue; // unreachable
    }

    size_t plen = 0;
    node_t cur = ti;
    while (true) {
      if (plen == chain_cap) {
        size_t ncap = chain_cap * 2;
        node_t *tmp = (node_t *)realloc(chain, ncap * sizeof(node_t));
        if (!tmp) {
          rc = -1;
          break;
        }
        chain = tmp;
        chain_cap = ncap;
      }
      chain[plen++] = cur;
      if (cur == s_idx || pr_cur == NODE_MAX || pr_cur == cur) {
        break;
      }
      if (plen > (size_t)pg->g.n) {
        rc = -1;
        break;
      }
      cur = pr_cur;
      if (!bpath_sparse_node_ws(ws, cur, &d_cur, &pr_cur, NULL)) {
        rc = -1;
        break;
      }
    }
    if (rc != 0) {
      break;
    }

    if (nrows + plen > cap_rows) {
      size_t ncap = cap_rows == 0 ? 64 : cap_rows;
      while (ncap < nrows + plen) {
        ncap *= 2;
      }
      pg_bpath_path_row *tmp =
          (pg_bpath_path_row *)realloc(rows, ncap * sizeof(pg_bpath_path_row));
      if (!tmp) {
        rc = -1;
        break;
      }
      rows = tmp;
      cap_rows = ncap;
    }

    int64_t end_vid = pg->idx_to_vid[ti];
    for (size_t k = 0; k < plen; ++k) {
      node_t u = chain[plen - 1 - k];
      weight_t agg = 0.0;
      bpath_sparse_node_ws(ws, u, &agg, NULL, NULL);

      int64_t eid = -1;
      double step_cost = 0.0;
      if (k + 1 < plen) {
        node_t v = chain[plen - 2 - k];
        if (!pg_bpath_find_arc(pg, u, v, &eid, &step_cost)) {
          weight_t next_d = 0.0;
          bpath_sparse_node_ws(ws, v, &next_d, NULL, NULL);
          eid = -1;
          step_cost = (double)next_d - (double)agg;
        }
      }

      pg_bpath_path_row *r = &rows[nrows++];
      r->seq = ++seq;
      r->path_seq = (int32_t)(k + 1);
      r->end_vid = end_vid;
      r->node = pg->idx_to_vid[u];
      r->edge = eid;
      r->cost = step_cost;
      r->agg_cost = (double)agg;
    }
  }

  free(chain);
  free(t_idxs);
  if (rc != 0) {
    free(rows);
    set_err(errbuf, errbuf_sz, "pg_bpath: path reconstruction failed");
    return -1;
  }

  *out_rows = rows;
  *out_nrows = nrows;
  return 0;
}

int pg_bpath_run_dijkstra_bidir(bpath_workspace *ws, const pg_bpath_graph *pg,
                                const bpath_bi_graph *bi, int64_t start_vid,
                                int64_t end_vid, node_t *path_buf,
                                pg_bpath_path_row **out_rows, size_t *out_nrows,
                                char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!ws || !pg || !bi || pg->g.n == 0) {
    return 0;
  }

  node_t s_idx = 0, t_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx) ||
      !pg_bpath_vid_lookup(pg, end_vid, &t_idx)) {
    return 0;
  }
  if (s_idx == t_idx) {
    return make_self_path_row(start_vid, out_rows, out_nrows, errbuf, errbuf_sz);
  }

  node_t *pbuf = path_buf;
  bool own_buf = false;
  if (!pbuf) {
    pbuf = (node_t *)malloc((size_t)pg->g.n * sizeof(node_t));
    if (!pbuf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating path buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_path_result res;
  bpath_status st = bpath_shortest_path_bidirectional_ws(ws, bi, s_idx, t_idx,
                                                         pbuf, pg->g.n, &res);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(pbuf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  int rc = 0;
  if (res.found && res.path_len > 0) {
    rc = emit_vertex_path_rows(pg, pbuf, res.path_len, end_vid, NULL, out_rows,
                               out_nrows);
  }
  if (own_buf) {
    free(pbuf);
  }
  if (rc != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building path rows");
    return -1;
  }
  return 0;
}

int pg_bpath_run_alt(bpath_workspace *ws, const pg_bpath_graph *pg,
                     const bpath_bi_graph *bi, const bpath_landmarks *lm,
                     int64_t start_vid, int64_t end_vid, bool bidirectional,
                     node_t *path_buf, pg_bpath_path_row **out_rows,
                     size_t *out_nrows, char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!ws || !pg || !lm || pg->g.n == 0) {
    return 0;
  }

  node_t s_idx = 0, t_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx) ||
      !pg_bpath_vid_lookup(pg, end_vid, &t_idx)) {
    return 0;
  }
  if (s_idx == t_idx) {
    return make_self_path_row(start_vid, out_rows, out_nrows, errbuf, errbuf_sz);
  }

  node_t *pbuf = path_buf;
  bool own_buf = false;
  if (!pbuf) {
    pbuf = (node_t *)malloc((size_t)pg->g.n * sizeof(node_t));
    if (!pbuf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating path buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_path_result res;
  bpath_status st;
  if (bidirectional && bi) {
    st = bpath_shortest_path_bidirectional_alt_ws(ws, bi, lm, s_idx, t_idx,
                                                  pbuf, pg->g.n, &res);
  } else {
    st = bpath_shortest_path_alt_ws(ws, &pg->g, lm, s_idx, t_idx, pbuf, pg->g.n,
                                    &res);
  }
  if (st != BPATH_OK) {
    if (own_buf) {
      free(pbuf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  int rc = 0;
  if (res.found && res.path_len > 0) {
    rc = emit_vertex_path_rows(pg, pbuf, res.path_len, end_vid, NULL, out_rows,
                               out_nrows);
  }
  if (own_buf) {
    free(pbuf);
  }
  if (rc != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building path rows");
    return -1;
  }
  return 0;
}

typedef struct {
  const pg_bpath_coords *coords;
  double gx;
  double gy;
  double g_lat_rad;
  double g_cos_lat;
  double factor;
  pg_bpath_heur_mode mode;
} astar_heur_ctx;

static weight_t astar_heur_cb(node_t u, void *user_ctx) {
  const astar_heur_ctx *ctx = (const astar_heur_ctx *)user_ctx;
  if (u >= ctx->coords->n || ctx->factor <= 0.0) {
    return (weight_t)0.0;
  }
  double ux = ctx->coords->x[u];
  double uy = ctx->coords->y[u];
  double h = 0.0;
  switch (ctx->mode) {
  case PG_BPATH_HEUR_MANHATTAN:
    h = fabs(ux - ctx->gx) + fabs(uy - ctx->gy);
    break;
  case PG_BPATH_HEUR_HAVERSINE: {
    double lat1 = uy * (PG_BPATH_PI / 180.0);
    double dlat = ctx->g_lat_rad - lat1;
    double dlon = (ctx->gx - ux) * (PG_BPATH_PI / 180.0);
    double s1 = sin(0.5 * dlat);
    double s2 = sin(0.5 * dlon);
    double a = s1 * s1 + cos(lat1) * ctx->g_cos_lat * s2 * s2;
    if (a < 0.0) {
      a = 0.0;
    } else if (a > 1.0) {
      a = 1.0;
    }
    h = 2.0 * PG_BPATH_EARTH_RADIUS_M * asin(sqrt(a));
    break;
  }
  case PG_BPATH_HEUR_EUCLIDEAN:
  default:
    h = hypot(ux - ctx->gx, uy - ctx->gy);
    break;
  }
  double scaled = h * ctx->factor;
  return (isfinite(scaled) && scaled > 0.0) ? (weight_t)scaled : (weight_t)0.0;
}

int pg_bpath_run_astar(bpath_workspace *ws, const pg_bpath_graph *pg,
                       const pg_bpath_coords *coords, int64_t start_vid,
                       int64_t end_vid, pg_bpath_heur_mode heur_mode,
                       double factor, node_t *path_buf,
                       pg_bpath_path_row **out_rows, size_t *out_nrows,
                       char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!isfinite(factor) || factor < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: heuristic factor must be finite and non-negative");
    return -1;
  }
  if (!ws || !pg || !coords || pg->g.n == 0) {
    return 0;
  }

  node_t s_idx = 0, t_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx) ||
      !pg_bpath_vid_lookup(pg, end_vid, &t_idx)) {
    return 0;
  }
  if (s_idx == t_idx) {
    return make_self_path_row(start_vid, out_rows, out_nrows, errbuf, errbuf_sz);
  }

  node_t *pbuf = path_buf;
  bool own_buf = false;
  if (!pbuf) {
    pbuf = (node_t *)malloc((size_t)pg->g.n * sizeof(node_t));
    if (!pbuf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating path buffer");
      return -1;
    }
    own_buf = true;
  }

  astar_heur_ctx ctx;
  ctx.coords = coords;
  ctx.gx = coords->x[t_idx];
  ctx.gy = coords->y[t_idx];
  ctx.g_lat_rad = ctx.gy * (PG_BPATH_PI / 180.0);
  ctx.g_cos_lat = cos(ctx.g_lat_rad);
  ctx.factor = factor;
  ctx.mode = heur_mode;

  bpath_path_result res;
  bpath_status st = bpath_shortest_path_astar_ws(ws, &pg->g, s_idx, t_idx,
                                                 astar_heur_cb, &ctx, pbuf,
                                                 pg->g.n, &res);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(pbuf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  int rc = 0;
  if (res.found && res.path_len > 0) {
    rc = emit_vertex_path_rows(pg, pbuf, res.path_len, end_vid, NULL, out_rows,
                               out_nrows);
  }
  if (own_buf) {
    free(pbuf);
  }
  if (rc != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building path rows");
    return -1;
  }
  return 0;
}

int pg_bpath_run_trsp(bpath_workspace *ws, const pg_bpath_graph *pg,
                      const bpath_turn_table *tt, int64_t start_vid,
                      int64_t end_vid, node_t *path_buf,
                      pg_bpath_path_row **out_rows, size_t *out_nrows,
                      char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!ws || !pg || pg->g.n == 0) {
    return 0;
  }

  node_t s_idx = 0, t_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx) ||
      !pg_bpath_vid_lookup(pg, end_vid, &t_idx)) {
    return 0;
  }
  if (s_idx == t_idx) {
    return make_self_path_row(start_vid, out_rows, out_nrows, errbuf, errbuf_sz);
  }

  node_t cap = pg->g.n;
  node_t *pbuf = path_buf;
  bool own_buf = false;
  if (!pbuf) {
    pbuf = (node_t *)malloc((size_t)cap * sizeof(node_t));
    if (!pbuf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating path buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_path_result res;
  bpath_status st = bpath_shortest_path_with_turns_ws(ws, &pg->g, tt, s_idx,
                                                      t_idx, pbuf, cap, &res);
  // P-turn loops can revisit vertices and exceed g.n; retry cleanly if needed.
  if (st == BPATH_ERR_TRUNCATED && res.found && res.path_len > cap) {
    node_t *big = (node_t *)malloc((size_t)res.path_len * sizeof(node_t));
    if (!big) {
      if (own_buf) {
        free(pbuf);
      }
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory growing TRSP buffer");
      return -1;
    }
    if (own_buf) {
      free(pbuf);
    }
    pbuf = big;
    own_buf = true;
    cap = res.path_len;
    st = bpath_shortest_path_with_turns_ws(ws, &pg->g, tt, s_idx, t_idx, pbuf,
                                           cap, &res);
  }

  if (st != BPATH_OK) {
    if (own_buf) {
      free(pbuf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  int rc = 0;
  if (res.found && res.path_len > 0) {
    rc = emit_vertex_path_rows(pg, pbuf, res.path_len, end_vid, tt, out_rows,
                               out_nrows);
  }
  if (own_buf) {
    free(pbuf);
  }
  if (rc != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building TRSP rows");
    return -1;
  }
  return 0;
}

typedef struct {
  const pg_bpath_graph *pg;
  const pg_bpath_td_table *td;
} td_eval_ctx;

static weight_t td_eval_cb(node_t arc_idx, weight_t depart_t, void *user_ctx) {
  const td_eval_ctx *ctx = (const td_eval_ctx *)user_ctx;
  if (ctx->td && arc_idx < ctx->td->n_arcs && ctx->td->arc_prof &&
      ctx->td->arc_prof[arc_idx] != NULL) {
    return (weight_t)bpath_profile_eval(ctx->td->arc_prof[arc_idx],
                                        (double)depart_t);
  }
  return ctx->pg->g.edges[arc_idx].w;
}

int pg_bpath_run_td_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                        const pg_bpath_td_table *td, int64_t start_vid,
                        int64_t end_vid, double departure_time,
                        node_t *path_buf, pg_bpath_td_path_row **out_rows,
                        size_t *out_nrows, char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!isfinite(departure_time) || departure_time < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: departure_time must be finite and non-negative");
    return -1;
  }
  if (!ws || !pg || pg->g.n == 0) {
    return 0;
  }

  node_t s_idx = 0, t_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx) ||
      !pg_bpath_vid_lookup(pg, end_vid, &t_idx)) {
    return 0;
  }
  if (s_idx == t_idx) {
    pg_bpath_td_path_row *r =
        (pg_bpath_td_path_row *)malloc(sizeof(pg_bpath_td_path_row));
    if (!r) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory");
      return -1;
    }
    r->seq = 1;
    r->path_seq = 1;
    r->node = start_vid;
    r->edge = -1;
    r->cost = 0.0;
    r->agg_cost = 0.0;
    r->arrival_time = departure_time;
    *out_rows = r;
    *out_nrows = 1;
    return 0;
  }

  node_t *pbuf = path_buf;
  bool own_buf = false;
  if (!pbuf) {
    pbuf = (node_t *)malloc((size_t)pg->g.n * sizeof(node_t));
    if (!pbuf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating path buffer");
      return -1;
    }
    own_buf = true;
  }

  td_eval_ctx ctx;
  ctx.pg = pg;
  ctx.td = td;

  bpath_path_result res;
  bpath_status st = bpath_shortest_path_time_dependent_ws(
      ws, &pg->g, s_idx, t_idx, (weight_t)departure_time, td_eval_cb, &ctx,
      pbuf, pg->g.n, &res);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(pbuf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  if (res.found && res.path_len > 0) {
    pg_bpath_td_path_row *rows = (pg_bpath_td_path_row *)malloc(
        (size_t)res.path_len * sizeof(pg_bpath_td_path_row));
    if (!rows) {
      if (own_buf) {
        free(pbuf);
      }
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building TD rows");
      return -1;
    }
    double cur_t = departure_time;
    for (node_t k = 0; k < res.path_len; ++k) {
      node_t u = pbuf[k];
      int64_t best_eid = -1;
      double best_w = 0.0;
      if (k + 1 < res.path_len) {
        node_t v = pbuf[k + 1];
        bool found = false;
        node_t beg = pg->g.offset[u];
        node_t end = pg->g.offset[u + 1];
        for (node_t e = beg; e < end; ++e) {
          if (pg->g.edges[e].v == v) {
            double w = (double)td_eval_cb(e, (weight_t)cur_t, &ctx);
            int64_t eid = pg->arc_edge_id[e];
            if (!found || w < best_w || (w == best_w && eid < best_eid)) {
              found = true;
              best_w = w;
              best_eid = eid;
            }
          }
        }
      }
      rows[k].seq = (int32_t)(k + 1);
      rows[k].path_seq = (int32_t)(k + 1);
      rows[k].node = pg->idx_to_vid[u];
      rows[k].edge = best_eid;
      rows[k].cost = best_w;
      rows[k].agg_cost = cur_t - departure_time;
      rows[k].arrival_time = cur_t;
      cur_t += best_w;
    }
    *out_rows = rows;
    *out_nrows = (size_t)res.path_len;
  }

  if (own_buf) {
    free(pbuf);
  }
  return 0;
}

// -----------------------------------------------------------------------------
// Driving Distance, OD Cost Matrix (v0.2 zero settled_map!), Voronoi
// -----------------------------------------------------------------------------

int pg_bpath_run_driving_distance(bpath_workspace *ws, const pg_bpath_graph *pg,
                                  const int64_t *start_vids, size_t n_starts,
                                  double distance, size_t max_nodes,
                                  bpath_entry *entry_buf,
                                  pg_bpath_dd_row **out_rows, size_t *out_nrows,
                                  char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (isnan(distance) || distance < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: distance budget must be finite and non-negative");
    return -1;
  }
  if (!ws || !pg || pg->g.n == 0 || n_starts == 0 || !start_vids) {
    return 0;
  }

  uint32_t *s_idxs = NULL;
  size_t n_s = 0;
  if (collect_unique_indices_raw(pg->ht_keys, pg->ht_vals, pg->ht_mask,
                                 (uint32_t)pg->g.n, start_vids, n_starts,
                                 &s_idxs, &n_s) != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory deduplicating sources");
    return -1;
  }
  if (n_s == 0) {
    free(s_idxs);
    return 0;
  }

  bpath_entry *buf = entry_buf;
  bool own_buf = false;
  if (!buf) {
    buf = (bpath_entry *)malloc((size_t)pg->g.n * sizeof(bpath_entry));
    if (!buf) {
      free(s_idxs);
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating entry buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_opts opts = bpath_opts_default();
  opts.budget = isinf(distance) ? BPATH_UNBOUNDED : (weight_t)distance;
  opts.max_settled =
      (max_nodes > 0 && max_nodes < (size_t)pg->g.n) ? (node_t)max_nodes : 0;
  opts.flags = BPATH_BOUND_INCLUSIVE;

  node_t n_settled = 0;
  bpath_result res;
  bpath_status st = bpath_query_sparse_ws(
      ws, &pg->g, (const node_t *)s_idxs, NULL, (node_t)n_s, &opts, buf,
      pg->g.n, &n_settled, &res);
  free(s_idxs);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  pg_bpath_dd_row *rows = NULL;
  if (n_settled > 0) {
    rows =
        (pg_bpath_dd_row *)malloc((size_t)n_settled * sizeof(pg_bpath_dd_row));
    if (!rows) {
      if (own_buf) {
        free(buf);
      }
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating output rows");
      return -1;
    }
    for (node_t i = 0; i < n_settled; ++i) {
      const bpath_entry *e = &buf[i];
      int64_t eid = -1;
      double step_cost = 0.0;
      if (e->pr != NODE_MAX && e->pr != e->v) {
        pg_bpath_find_arc(pg, e->pr, e->v, &eid, &step_cost);
      }
      rows[i].seq = (int32_t)(i + 1);
      rows[i].from_v =
          (e->root < pg->g.n) ? pg->idx_to_vid[e->root] : pg->idx_to_vid[e->v];
      rows[i].node = pg->idx_to_vid[e->v];
      rows[i].edge = eid;
      rows[i].cost = step_cost;
      rows[i].agg_cost = (double)e->d;
    }
  }

  if (own_buf) {
    free(buf);
  }
  *out_rows = rows;
  *out_nrows = (size_t)n_settled;
  return 0;
}

int pg_bpath_run_cost_matrix(bpath_workspace *ws, const pg_bpath_graph *pg,
                             const int64_t *start_vids, size_t n_starts,
                             const int64_t *end_vids, size_t n_ends,
                             double max_cost, void (*cancel_cb)(void),
                             pg_bpath_cost_row **out_rows, size_t *out_nrows,
                             char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (isnan(max_cost) || max_cost < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: max_cost must be non-negative (or NULL for unbounded)");
    return -1;
  }
  if (!ws || !pg || pg->g.n == 0 || n_starts == 0 || n_ends == 0 ||
      !start_vids || !end_vids) {
    return 0;
  }

  uint32_t *s_idxs = NULL, *t_idxs = NULL;
  size_t n_s = 0, n_t = 0;
  if (collect_unique_indices_raw(pg->ht_keys, pg->ht_vals, pg->ht_mask,
                                 (uint32_t)pg->g.n, start_vids, n_starts,
                                 &s_idxs, &n_s) != 0 ||
      collect_unique_indices_raw(pg->ht_keys, pg->ht_vals, pg->ht_mask,
                                 (uint32_t)pg->g.n, end_vids, n_ends, &t_idxs,
                                 &n_t) != 0) {
    free(s_idxs);
    free(t_idxs);
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory deduplicating OD vertices");
    return -1;
  }
  if (n_s == 0 || n_t == 0) {
    free(s_idxs);
    free(t_idxs);
    return 0;
  }

  size_t max_rows = n_s * n_t;
  pg_bpath_cost_row *rows =
      (pg_bpath_cost_row *)malloc(max_rows * sizeof(pg_bpath_cost_row));
  if (!rows) {
    free(s_idxs);
    free(t_idxs);
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating matrix rows");
    return -1;
  }

  bpath_opts opts = bpath_opts_default();
  opts.budget = isinf(max_cost) ? BPATH_UNBOUNDED : (weight_t)max_cost;
  opts.targets = (const node_t *)t_idxs;
  opts.len_targets = (node_t)n_t;
  opts.flags = BPATH_BOUND_INCLUSIVE | BPATH_STOP_ALL_TARGETS;

  // v0.2 zero-copy OD matrix: zero entry_buf writes + O(1) bpath_sparse_node_ws
  // lookup per target (eliminates settled_map completely!).
  size_t nrows = 0;
  for (size_t i = 0; i < n_s; ++i) {
    if (cancel_cb) {
      cancel_cb();
    }
    node_t s_idx = (node_t)s_idxs[i];
    node_t n_settled = 0;
    bpath_result res;
    bpath_status st = bpath_query_sparse_ws(ws, &pg->g, &s_idx, NULL, 1, &opts,
                                            NULL, 0, &n_settled, &res);
    if (st != BPATH_OK) {
      free(rows);
      free(s_idxs);
      free(t_idxs);
      set_err(errbuf, errbuf_sz, bpath_status_str(st));
      return -1;
    }
    int64_t svid = pg->idx_to_vid[s_idx];
    for (size_t j = 0; j < n_t; ++j) {
      weight_t d = 0.0;
      if (bpath_sparse_node_ws(ws, (node_t)t_idxs[j], &d, NULL, NULL)) {
        rows[nrows].start_vid = svid;
        rows[nrows].end_vid = pg->idx_to_vid[t_idxs[j]];
        rows[nrows].agg_cost = (double)d;
        nrows++;
      }
    }
  }

  free(s_idxs);
  free(t_idxs);
  *out_rows = rows;
  *out_nrows = nrows;
  return 0;
}

int pg_bpath_run_voronoi(bpath_workspace *ws, const pg_bpath_graph *pg,
                         const int64_t *seed_vids, size_t n_seeds,
                         double max_cost, bpath_entry *entry_buf,
                         pg_bpath_voronoi_row **out_rows, size_t *out_nrows,
                         char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (isnan(max_cost) || max_cost < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: max_cost must be non-negative (or NULL for unbounded)");
    return -1;
  }
  if (!ws || !pg || pg->g.n == 0 || n_seeds == 0 || !seed_vids) {
    return 0;
  }

  uint32_t *s_idxs = NULL;
  size_t n_s = 0;
  if (collect_unique_indices_raw(pg->ht_keys, pg->ht_vals, pg->ht_mask,
                                 (uint32_t)pg->g.n, seed_vids, n_seeds, &s_idxs,
                                 &n_s) != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory deduplicating seeds");
    return -1;
  }
  if (n_s == 0) {
    free(s_idxs);
    return 0;
  }

  bpath_entry *buf = entry_buf;
  bool own_buf = false;
  if (!buf) {
    buf = (bpath_entry *)malloc((size_t)pg->g.n * sizeof(bpath_entry));
    if (!buf) {
      free(s_idxs);
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating entry buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_opts opts = bpath_opts_default();
  opts.budget = isinf(max_cost) ? BPATH_UNBOUNDED : (weight_t)max_cost;
  opts.flags = BPATH_BOUND_INCLUSIVE;

  node_t n_settled = 0;
  bpath_result res;
  bpath_status st = bpath_query_sparse_ws(
      ws, &pg->g, (const node_t *)s_idxs, NULL, (node_t)n_s, &opts, buf,
      pg->g.n, &n_settled, &res);
  free(s_idxs);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  pg_bpath_voronoi_row *rows = NULL;
  if (n_settled > 0) {
    rows = (pg_bpath_voronoi_row *)malloc((size_t)n_settled *
                                          sizeof(pg_bpath_voronoi_row));
    if (!rows) {
      if (own_buf) {
        free(buf);
      }
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating voronoi rows");
      return -1;
    }
    for (node_t i = 0; i < n_settled; ++i) {
      const bpath_entry *e = &buf[i];
      int64_t eid = -1;
      double step_cost = 0.0;
      if (e->pr != NODE_MAX && e->pr != e->v) {
        pg_bpath_find_arc(pg, e->pr, e->v, &eid, &step_cost);
      }
      rows[i].node = pg->idx_to_vid[e->v];
      rows[i].nearest_seed =
          (e->root < pg->g.n) ? pg->idx_to_vid[e->root] : pg->idx_to_vid[e->v];
      rows[i].edge = eid;
      rows[i].agg_cost = (double)e->d;
    }
  }

  if (own_buf) {
    free(buf);
  }
  *out_rows = rows;
  *out_nrows = (size_t)n_settled;
  return 0;
}

// -----------------------------------------------------------------------------
// v0.2 Continental Compact Mode Runners (8 B/arc float32)
// -----------------------------------------------------------------------------

int pg_bpath_run_compact_p2p(bpath_compact_workspace *cws,
                             const pg_bpath_compact_graph *cpg,
                             int64_t start_vid, int64_t end_vid,
                             uint32_t *path_buf, pg_bpath_path_row **out_rows,
                             size_t *out_nrows, char *errbuf,
                             size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!cws || !cpg || cpg->cg.n == 0) {
    return 0;
  }

  uint32_t s_idx = 0, t_idx = 0;
  if (!pg_bpath_compact_vid_lookup(cpg, start_vid, &s_idx) ||
      !pg_bpath_compact_vid_lookup(cpg, end_vid, &t_idx)) {
    return 0;
  }
  if (s_idx == t_idx) {
    return make_self_path_row(start_vid, out_rows, out_nrows, errbuf, errbuf_sz);
  }

  uint32_t *pbuf = path_buf;
  bool own_buf = false;
  if (!pbuf) {
    pbuf = (uint32_t *)malloc((size_t)cpg->cg.n * sizeof(uint32_t));
    if (!pbuf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating path buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_compact_path_result res;
  bpath_status st = bpath_shortest_path_compact(cws, &cpg->cg, s_idx, t_idx,
                                                pbuf, cpg->cg.n, &res);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(pbuf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  if (res.found && res.path_len > 0) {
    pg_bpath_path_row *rows = (pg_bpath_path_row *)malloc(
        (size_t)res.path_len * sizeof(pg_bpath_path_row));
    if (!rows) {
      if (own_buf) {
        free(pbuf);
      }
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building compact rows");
      return -1;
    }
    double agg = 0.0;
    for (uint32_t k = 0; k < res.path_len; ++k) {
      uint32_t u = pbuf[k];
      int64_t eid = -1;
      double step_cost = 0.0;
      if (k + 1 < res.path_len) {
        pg_bpath_compact_find_arc(cpg, u, pbuf[k + 1], &eid, &step_cost);
      }
      rows[k].seq = (int32_t)(k + 1);
      rows[k].path_seq = (int32_t)(k + 1);
      rows[k].end_vid = end_vid;
      rows[k].node = cpg->idx_to_vid[u];
      rows[k].edge = eid;
      rows[k].cost = step_cost;
      rows[k].agg_cost = agg;
      agg += step_cost;
    }
    *out_rows = rows;
    *out_nrows = (size_t)res.path_len;
  }

  if (own_buf) {
    free(pbuf);
  }
  return 0;
}

int pg_bpath_run_compact_driving_distance(
    bpath_compact_workspace *cws, const pg_bpath_compact_graph *cpg,
    const int64_t *start_vids, size_t n_starts, double distance,
    bpath_compact_entry *entry_buf, pg_bpath_dd_row **out_rows,
    size_t *out_nrows, char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (isnan(distance) || distance < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: distance budget must be finite and non-negative");
    return -1;
  }
  if (!cws || !cpg || cpg->cg.n == 0 || n_starts == 0 || !start_vids) {
    return 0;
  }

  uint32_t *s_idxs = NULL;
  size_t n_s = 0;
  if (collect_unique_indices_raw(cpg->ht_keys, cpg->ht_vals, cpg->ht_mask,
                                 cpg->cg.n, start_vids, n_starts, &s_idxs,
                                 &n_s) != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory deduplicating sources");
    return -1;
  }
  if (n_s == 0) {
    free(s_idxs);
    return 0;
  }

  bpath_compact_entry *buf = entry_buf;
  bool own_buf = false;
  if (!buf) {
    buf = (bpath_compact_entry *)malloc((size_t)cpg->cg.n *
                                        sizeof(bpath_compact_entry));
    if (!buf) {
      free(s_idxs);
      set_err(errbuf, errbuf_sz,
              "pg_bpath: out of memory allocating compact entry buffer");
      return -1;
    }
    own_buf = true;
  }

  float budget = (isinf(distance) || distance >= (double)FLT_MAX)
                     ? FLT_MAX
                     : (float)distance;
  uint32_t n_settled = 0;
  bpath_result res;
  bpath_status st = bpath_driving_distance_compact(
      cws, &cpg->cg, s_idxs, (uint32_t)n_s, budget, buf, cpg->cg.n, &n_settled,
      &res);
  free(s_idxs);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  pg_bpath_dd_row *rows = NULL;
  if (n_settled > 0) {
    rows =
        (pg_bpath_dd_row *)malloc((size_t)n_settled * sizeof(pg_bpath_dd_row));
    if (!rows) {
      if (own_buf) {
        free(buf);
      }
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating output rows");
      return -1;
    }
    for (uint32_t i = 0; i < n_settled; ++i) {
      const bpath_compact_entry *e = &buf[i];
      int64_t eid = -1;
      double step_cost = 0.0;
      if (e->pr != UINT32_MAX && e->pr != e->v) {
        pg_bpath_compact_find_arc(cpg, e->pr, e->v, &eid, &step_cost);
      }
      rows[i].seq = (int32_t)(i + 1);
      rows[i].from_v =
          (e->root < cpg->cg.n) ? cpg->idx_to_vid[e->root] : cpg->idx_to_vid[e->v];
      rows[i].node = cpg->idx_to_vid[e->v];
      rows[i].edge = eid;
      rows[i].cost = step_cost;
      rows[i].agg_cost = (double)e->d;
    }
  }

  if (own_buf) {
    free(buf);
  }
  *out_rows = rows;
  *out_nrows = (size_t)n_settled;
  return 0;
}

int pg_bpath_run_compact_voronoi(bpath_compact_workspace *cws,
                                 const pg_bpath_compact_graph *cpg,
                                 const int64_t *seed_vids, size_t n_seeds,
                                 double max_cost,
                                 bpath_compact_entry *entry_buf,
                                 pg_bpath_voronoi_row **out_rows,
                                 size_t *out_nrows, char *errbuf,
                                 size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (isnan(max_cost) || max_cost < 0.0) {
    set_err(errbuf, errbuf_sz,
            "pg_bpath: max_cost must be non-negative (or NULL for unbounded)");
    return -1;
  }
  if (!cws || !cpg || cpg->cg.n == 0 || n_seeds == 0 || !seed_vids) {
    return 0;
  }

  uint32_t *s_idxs = NULL;
  size_t n_s = 0;
  if (collect_unique_indices_raw(cpg->ht_keys, cpg->ht_vals, cpg->ht_mask,
                                 cpg->cg.n, seed_vids, n_seeds, &s_idxs,
                                 &n_s) != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory deduplicating seeds");
    return -1;
  }
  if (n_s == 0) {
    free(s_idxs);
    return 0;
  }

  bpath_compact_entry *buf = entry_buf;
  bool own_buf = false;
  if (!buf) {
    buf = (bpath_compact_entry *)malloc((size_t)cpg->cg.n *
                                        sizeof(bpath_compact_entry));
    if (!buf) {
      free(s_idxs);
      set_err(errbuf, errbuf_sz,
              "pg_bpath: out of memory allocating compact entry buffer");
      return -1;
    }
    own_buf = true;
  }

  float budget = (isinf(max_cost) || max_cost >= (double)FLT_MAX)
                     ? FLT_MAX
                     : (float)max_cost;
  uint32_t n_settled = 0;
  bpath_result res;
  bpath_status st = bpath_voronoi_compact(
      cws, &cpg->cg, s_idxs, (uint32_t)n_s, budget, buf, cpg->cg.n, &n_settled,
      &res);
  free(s_idxs);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  pg_bpath_voronoi_row *rows = NULL;
  if (n_settled > 0) {
    rows = (pg_bpath_voronoi_row *)malloc((size_t)n_settled *
                                          sizeof(pg_bpath_voronoi_row));
    if (!rows) {
      if (own_buf) {
        free(buf);
      }
      set_err(errbuf, errbuf_sz,
              "pg_bpath: out of memory allocating compact voronoi rows");
      return -1;
    }
    for (uint32_t i = 0; i < n_settled; ++i) {
      const bpath_compact_entry *e = &buf[i];
      int64_t eid = -1;
      double step_cost = 0.0;
      if (e->pr != UINT32_MAX && e->pr != e->v) {
        pg_bpath_compact_find_arc(cpg, e->pr, e->v, &eid, &step_cost);
      }
      rows[i].node = cpg->idx_to_vid[e->v];
      rows[i].nearest_seed =
          (e->root < cpg->cg.n) ? cpg->idx_to_vid[e->root] : cpg->idx_to_vid[e->v];
      rows[i].edge = eid;
      rows[i].agg_cost = (double)e->d;
    }
  }

  if (own_buf) {
    free(buf);
  }
  *out_rows = rows;
  *out_nrows = (size_t)n_settled;
  return 0;
}
