#include "bpath_pg_core.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static size_t next_pow2(size_t v) {
  size_t p = 16;
  while (p < v && p <= (SIZE_MAX >> 1)) {
    p <<= 1;
  }
  return p;
}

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

bool pg_bpath_vid_lookup(const pg_bpath_graph *pg, int64_t vid,
                         node_t *out_idx) {
  if (!pg || !pg->ht_vals || pg->g.n == 0) {
    return false;
  }
  size_t slot = (size_t)hash_i64(vid) & pg->ht_mask;
  while (pg->ht_vals[slot] != NODE_MAX) {
    if (pg->ht_keys[slot] == vid) {
      if (out_idx) {
        *out_idx = (node_t)pg->ht_vals[slot];
      }
      return true;
    }
    slot = (slot + 1) & pg->ht_mask;
  }
  return false;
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

  // Pass 1: validate weights, count active directed arcs, map vertex IDs.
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

  // Populate idx_to_vid from hash map.
  for (size_t i = 0; i < vm.cap; ++i) {
    if (vm.vals[i] != NODE_MAX) {
      idx_to_vid[vm.vals[i]] = vm.keys[i];
    }
  }

  // Transfer hash table ownership into out so lookup helper works immediately.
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

  // Pass 2a: compute out-degrees.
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

  // Prefix sum -> CSR offsets.
  for (node_t u = 0; u < n; ++u) {
    offset[u + 1] += offset[u];
    cursor[u] = offset[u];
  }

  // Pass 2b: scatter edges into contiguous CSR slots.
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

// Compact sublinear hash table mapping settled vertex node_t -> index in settled[].
typedef struct {
  node_t *keys;
  node_t *vals;
  size_t mask;
} settled_map;

static int settled_map_build(settled_map *sm, const bpath_entry *settled,
                             node_t n_settled) {
  size_t cap = next_pow2((size_t)n_settled * 2 + 16);
  sm->keys = (node_t *)malloc(cap * sizeof(node_t));
  sm->vals = (node_t *)malloc(cap * sizeof(node_t));
  if (!sm->keys || !sm->vals) {
    free(sm->keys);
    free(sm->vals);
    sm->keys = NULL;
    sm->vals = NULL;
    return -1;
  }
  for (size_t i = 0; i < cap; ++i) {
    sm->vals[i] = NODE_MAX;
  }
  sm->mask = cap - 1;
  for (node_t i = 0; i < n_settled; ++i) {
    size_t slot = (size_t)hash_u32((uint32_t)settled[i].v) & sm->mask;
    while (sm->vals[slot] != NODE_MAX) {
      slot = (slot + 1) & sm->mask;
    }
    sm->keys[slot] = settled[i].v;
    sm->vals[slot] = i;
  }
  return 0;
}

static void settled_map_free(settled_map *sm) {
  free(sm->keys);
  free(sm->vals);
  sm->keys = NULL;
  sm->vals = NULL;
  sm->mask = 0;
}

static inline node_t settled_map_find(const settled_map *sm, node_t v) {
  size_t slot = (size_t)hash_u32((uint32_t)v) & sm->mask;
  while (sm->vals[slot] != NODE_MAX) {
    if (sm->keys[slot] == v) {
      return sm->vals[slot];
    }
    slot = (slot + 1) & sm->mask;
  }
  return NODE_MAX;
}

// Deduplicate vertex IDs that exist in pg into internal node_t array.
static int collect_unique_indices(const pg_bpath_graph *pg, const int64_t *vids,
                                  size_t n_vids, node_t **out_idxs,
                                  size_t *out_n) {
  *out_idxs = NULL;
  *out_n = 0;
  if (n_vids == 0 || !vids || pg->g.n == 0) {
    return 0;
  }
  node_t *idxs = (node_t *)malloc(n_vids * sizeof(node_t));
  size_t cap = next_pow2(n_vids * 2 + 16);
  node_t *seen = (node_t *)malloc(cap * sizeof(node_t));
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
    node_t idx = 0;
    if (!pg_bpath_vid_lookup(pg, vids[i], &idx)) {
      continue;
    }
    size_t slot = (size_t)hash_u32((uint32_t)idx) & mask;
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

// Reconstruct a single path from start_idx to target_idx using settled_map and
// append rows in pgRouting pgr_dijkstra convention:
//   row k < len-1: node = path[k], edge = arc(path[k]->path[k+1]),
//                  cost = w(arc), agg_cost = d[path[k]]
//   last row:      node = target, edge = -1, cost = 0.0, agg_cost = d[target]
static int append_reconstructed_path(const pg_bpath_graph *pg,
                                     const bpath_entry *settled,
                                     const settled_map *sm, node_t start_idx,
                                     node_t target_idx, int64_t end_vid,
                                     pg_bpath_path_row **rows, size_t *nrows,
                                     size_t *cap_rows, int32_t *seq_counter) {
  node_t pos = settled_map_find(sm, target_idx);
  if (pos == NODE_MAX) {
    return 0; // unreachable
  }

  // Walk predecessors back to start_idx (guarding against cycles with g.n bound).
  size_t p_cap = 64;
  size_t p_len = 0;
  node_t *chain = (node_t *)malloc(p_cap * sizeof(node_t));
  if (!chain) {
    return -1;
  }

  node_t cur_pos = pos;
  while (true) {
    if (p_len == p_cap) {
      size_t ncap = p_cap * 2;
      node_t *tmp = (node_t *)realloc(chain, ncap * sizeof(node_t));
      if (!tmp) {
        free(chain);
        return -1;
      }
      chain = tmp;
      p_cap = ncap;
    }
    chain[p_len++] = cur_pos;
    node_t cur_v = settled[cur_pos].v;
    node_t pr = settled[cur_pos].pr;
    if (cur_v == start_idx || pr == NODE_MAX || pr == cur_v) {
      break;
    }
    node_t pr_pos = settled_map_find(sm, pr);
    if (pr_pos == NODE_MAX || p_len > (size_t)pg->g.n) {
      free(chain);
      return -1;
    }
    cur_pos = pr_pos;
  }

  if (*nrows + p_len > *cap_rows) {
    size_t ncap = *cap_rows == 0 ? 64 : *cap_rows;
    while (ncap < *nrows + p_len) {
      ncap *= 2;
    }
    pg_bpath_path_row *tmp =
        (pg_bpath_path_row *)realloc(*rows, ncap * sizeof(pg_bpath_path_row));
    if (!tmp) {
      free(chain);
      return -1;
    }
    *rows = tmp;
    *cap_rows = ncap;
  }

  // Emit forward from start_idx to target_idx.
  for (size_t k = 0; k < p_len; ++k) {
    node_t idx_in_settled = chain[p_len - 1 - k];
    node_t u = settled[idx_in_settled].v;
    double agg = (double)settled[idx_in_settled].d;

    int64_t eid = -1;
    double step_cost = 0.0;
    if (k + 1 < p_len) {
      node_t next_pos = chain[p_len - 2 - k];
      node_t v = settled[next_pos].v;
      if (!pg_bpath_find_arc(pg, u, v, &eid, &step_cost)) {
        eid = -1;
        step_cost = (double)settled[next_pos].d - agg;
      }
    }

    pg_bpath_path_row *r = &(*rows)[(*nrows)++];
    r->seq = ++(*seq_counter);
    r->path_seq = (int32_t)(k + 1);
    r->end_vid = end_vid;
    r->node = pg->idx_to_vid[u];
    r->edge = eid;
    r->cost = step_cost;
    r->agg_cost = agg;
  }

  free(chain);
  return 0;
}

int pg_bpath_run_dijkstra_p2p(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, int64_t end_vid,
                              bpath_entry *entry_buf,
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
    pg_bpath_path_row *r =
        (pg_bpath_path_row *)malloc(sizeof(pg_bpath_path_row));
    if (!r) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory");
      return -1;
    }
    r->seq = 1;
    r->path_seq = 1;
    r->end_vid = end_vid;
    r->node = start_vid;
    r->edge = -1;
    r->cost = 0.0;
    r->agg_cost = 0.0;
    *out_rows = r;
    *out_nrows = 1;
    return 0;
  }

  bpath_entry *buf = entry_buf;
  bool own_buf = false;
  if (!buf) {
    buf = (bpath_entry *)malloc((size_t)pg->g.n * sizeof(bpath_entry));
    if (!buf) {
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating entry buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_opts opts = bpath_opts_default();
  opts.targets = &t_idx;
  opts.len_targets = 1;
  opts.flags = BPATH_BOUND_INCLUSIVE | BPATH_STOP_ANY_TARGET;

  node_t n_settled = 0;
  bpath_result res;
  bpath_status st = bpath_query_sparse_ws(ws, &pg->g, &s_idx, NULL, 1, &opts,
                                          buf, pg->g.n, &n_settled, &res);
  if (st != BPATH_OK) {
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  settled_map sm;
  if (settled_map_build(&sm, buf, n_settled) != 0) {
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building settled map");
    return -1;
  }

  pg_bpath_path_row *rows = NULL;
  size_t nrows = 0, cap_rows = 0;
  int32_t seq = 0;
  int rc = append_reconstructed_path(pg, buf, &sm, s_idx, t_idx, end_vid, &rows,
                                     &nrows, &cap_rows, &seq);
  settled_map_free(&sm);
  if (own_buf) {
    free(buf);
  }
  if (rc != 0) {
    free(rows);
    set_err(errbuf, errbuf_sz, "pg_bpath: path reconstruction failed");
    return -1;
  }

  *out_rows = rows;
  *out_nrows = nrows;
  return 0;
}

int pg_bpath_run_dijkstra_1tm(bpath_workspace *ws, const pg_bpath_graph *pg,
                              int64_t start_vid, const int64_t *end_vids,
                              size_t n_ends, bpath_entry *entry_buf,
                              pg_bpath_path_row **out_rows, size_t *out_nrows,
                              char *errbuf, size_t errbuf_sz) {
  *out_rows = NULL;
  *out_nrows = 0;
  if (!ws || !pg || pg->g.n == 0 || n_ends == 0 || !end_vids) {
    return 0;
  }

  node_t s_idx = 0;
  if (!pg_bpath_vid_lookup(pg, start_vid, &s_idx)) {
    return 0;
  }

  node_t *t_idxs = NULL;
  size_t n_t = 0;
  if (collect_unique_indices(pg, end_vids, n_ends, &t_idxs, &n_t) != 0) {
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory deduplicating targets");
    return -1;
  }
  if (n_t == 0) {
    free(t_idxs);
    return 0;
  }

  bpath_entry *buf = entry_buf;
  bool own_buf = false;
  if (!buf) {
    buf = (bpath_entry *)malloc((size_t)pg->g.n * sizeof(bpath_entry));
    if (!buf) {
      free(t_idxs);
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating entry buffer");
      return -1;
    }
    own_buf = true;
  }

  bpath_opts opts = bpath_opts_default();
  opts.targets = t_idxs;
  opts.len_targets = (node_t)n_t;
  opts.flags = BPATH_BOUND_INCLUSIVE | BPATH_STOP_ALL_TARGETS;

  node_t n_settled = 0;
  bpath_result res;
  bpath_status st = bpath_query_sparse_ws(ws, &pg->g, &s_idx, NULL, 1, &opts,
                                          buf, pg->g.n, &n_settled, &res);
  if (st != BPATH_OK) {
    free(t_idxs);
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, bpath_status_str(st));
    return -1;
  }

  settled_map sm;
  if (settled_map_build(&sm, buf, n_settled) != 0) {
    free(t_idxs);
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building settled map");
    return -1;
  }

  pg_bpath_path_row *rows = NULL;
  size_t nrows = 0, cap_rows = 0;
  int32_t seq = 0;
  int rc = 0;
  for (size_t i = 0; i < n_t; ++i) {
    node_t ti = t_idxs[i];
    rc = append_reconstructed_path(pg, buf, &sm, s_idx, ti, pg->idx_to_vid[ti],
                                   &rows, &nrows, &cap_rows, &seq);
    if (rc != 0) {
      break;
    }
  }

  settled_map_free(&sm);
  free(t_idxs);
  if (own_buf) {
    free(buf);
  }
  if (rc != 0) {
    free(rows);
    set_err(errbuf, errbuf_sz, "pg_bpath: path reconstruction failed");
    return -1;
  }

  *out_rows = rows;
  *out_nrows = nrows;
  return 0;
}

int pg_bpath_run_driving_distance(bpath_workspace *ws, const pg_bpath_graph *pg,
                                  const int64_t *start_vids, size_t n_starts,
                                  double distance, bpath_entry *entry_buf,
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

  node_t *s_idxs = NULL;
  size_t n_s = 0;
  if (collect_unique_indices(pg, start_vids, n_starts, &s_idxs, &n_s) != 0) {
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
  opts.flags = BPATH_BOUND_INCLUSIVE;

  node_t n_settled = 0;
  bpath_result res;
  bpath_status st =
      bpath_query_sparse_ws(ws, &pg->g, s_idxs, NULL, (node_t)n_s, &opts, buf,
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
    rows = (pg_bpath_dd_row *)malloc((size_t)n_settled * sizeof(pg_bpath_dd_row));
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
                             double max_cost, bpath_entry *entry_buf,
                             void (*cancel_cb)(void),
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

  node_t *s_idxs = NULL, *t_idxs = NULL;
  size_t n_s = 0, n_t = 0;
  if (collect_unique_indices(pg, start_vids, n_starts, &s_idxs, &n_s) != 0 ||
      collect_unique_indices(pg, end_vids, n_ends, &t_idxs, &n_t) != 0) {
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

  bpath_entry *buf = entry_buf;
  bool own_buf = false;
  if (!buf) {
    buf = (bpath_entry *)malloc((size_t)pg->g.n * sizeof(bpath_entry));
    if (!buf) {
      free(s_idxs);
      free(t_idxs);
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating entry buffer");
      return -1;
    }
    own_buf = true;
  }

  size_t max_rows = n_s * n_t;
  pg_bpath_cost_row *rows =
      (pg_bpath_cost_row *)malloc(max_rows * sizeof(pg_bpath_cost_row));
  if (!rows) {
    free(s_idxs);
    free(t_idxs);
    if (own_buf) {
      free(buf);
    }
    set_err(errbuf, errbuf_sz, "pg_bpath: out of memory allocating matrix rows");
    return -1;
  }

  bpath_opts opts = bpath_opts_default();
  opts.budget = isinf(max_cost) ? BPATH_UNBOUNDED : (weight_t)max_cost;
  opts.targets = t_idxs;
  opts.len_targets = (node_t)n_t;
  opts.flags = BPATH_BOUND_INCLUSIVE | BPATH_STOP_ALL_TARGETS;

  size_t nrows = 0;
  for (size_t i = 0; i < n_s; ++i) {
    if (cancel_cb) {
      cancel_cb();
    }
    node_t s_idx = s_idxs[i];
    node_t n_settled = 0;
    bpath_result res;
    bpath_status st = bpath_query_sparse_ws(ws, &pg->g, &s_idx, NULL, 1, &opts,
                                            buf, pg->g.n, &n_settled, &res);
    if (st != BPATH_OK) {
      free(rows);
      free(s_idxs);
      free(t_idxs);
      if (own_buf) {
        free(buf);
      }
      set_err(errbuf, errbuf_sz, bpath_status_str(st));
      return -1;
    }
    settled_map sm;
    if (settled_map_build(&sm, buf, n_settled) != 0) {
      free(rows);
      free(s_idxs);
      free(t_idxs);
      if (own_buf) {
        free(buf);
      }
      set_err(errbuf, errbuf_sz, "pg_bpath: out of memory building settled map");
      return -1;
    }
    int64_t svid = pg->idx_to_vid[s_idx];
    for (size_t j = 0; j < n_t; ++j) {
      node_t pos = settled_map_find(&sm, t_idxs[j]);
      if (pos != NODE_MAX) {
        rows[nrows].start_vid = svid;
        rows[nrows].end_vid = pg->idx_to_vid[t_idxs[j]];
        rows[nrows].agg_cost = (double)buf[pos].d;
        nrows++;
      }
    }
    settled_map_free(&sm);
  }

  free(s_idxs);
  free(t_idxs);
  if (own_buf) {
    free(buf);
  }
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

  node_t *s_idxs = NULL;
  size_t n_s = 0;
  if (collect_unique_indices(pg, seed_vids, n_seeds, &s_idxs, &n_s) != 0) {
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
  bpath_status st =
      bpath_query_sparse_ws(ws, &pg->g, s_idxs, NULL, (node_t)n_s, &opts, buf,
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
