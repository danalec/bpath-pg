#include "postgres.h"

#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/numeric.h"

#include "bpath_pg_core.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

PG_MODULE_MAGIC;

#define PG_BPATH_VERSION_STR "0.2.0"
#define PG_BPATH_FETCH_BATCH 65536L
#define PG_BPATH_MAX_CACHED_GRAPHS 64

typedef struct {
  char *name; // allocated with strdup()
  bool is_compact;

  // Full 64-bit IEEE-754 graph + optional v0.2 accelerators
  pg_bpath_graph pg;
  bpath_workspace *ws;
  bpath_entry *entry_buf; // lazy
  node_t *path_buf;       // lazy
  bool has_bi;
  bpath_bi_graph bi;
  bool has_lm;
  bpath_landmarks lm;
  bool has_coords;
  pg_bpath_coords coords;
  bool has_turns;
  bpath_turn_table turns;
  bool has_td;
  pg_bpath_td_table td;

  // Continental 8 B/arc float32 compact mode
  pg_bpath_compact_graph cpg;
  bpath_compact_workspace *cws;
  bpath_compact_entry *compact_entry_buf; // lazy
  uint32_t *compact_path_buf;             // lazy

  double load_ms;
} cached_graph_slot;

static cached_graph_slot g_cache[PG_BPATH_MAX_CACHED_GRAPHS];
static size_t g_cache_count = 0;

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static void pg_check_interrupts_cb(void) { CHECK_FOR_INTERRUPTS(); }

// -----------------------------------------------------------------------------
// Fast Datum extraction helpers
// -----------------------------------------------------------------------------

static int64_t datum_to_i64(Datum d, Oid typid, const char *col_name) {
  switch (typid) {
  case INT8OID:
    return DatumGetInt64(d);
  case INT4OID:
    return (int64_t)DatumGetInt32(d);
  case INT2OID:
    return (int64_t)DatumGetInt16(d);
  default:
    ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
                    errmsg("pg_bpath: column \"%s\" must be integer (int2/int4/int8), got OID %u",
                           col_name, (unsigned)typid)));
    return 0;
  }
}

static double datum_to_f64(Datum d, Oid typid, const char *col_name) {
  switch (typid) {
  case FLOAT8OID:
    return DatumGetFloat8(d);
  case FLOAT4OID:
    return (double)DatumGetFloat4(d);
  case INT8OID:
    return (double)DatumGetInt64(d);
  case INT4OID:
    return (double)DatumGetInt32(d);
  case INT2OID:
    return (double)DatumGetInt16(d);
  case NUMERICOID:
    return DatumGetFloat8(DirectFunctionCall1(numeric_float8, d));
  default:
    ereport(ERROR,
            (errcode(ERRCODE_DATATYPE_MISMATCH),
             errmsg("pg_bpath: column \"%s\" must be numeric/float/int, got OID %u",
                    col_name, (unsigned)typid)));
    return 0.0;
  }
}

static pg_bpath_heur_mode parse_heuristic_mode(const char *s) {
  if (!s || strcasecmp(s, "euclidean") == 0 || strcasecmp(s, "l2") == 0) {
    return PG_BPATH_HEUR_EUCLIDEAN;
  }
  if (strcasecmp(s, "manhattan") == 0 || strcasecmp(s, "l1") == 0) {
    return PG_BPATH_HEUR_MANHATTAN;
  }
  if (strcasecmp(s, "haversine") == 0 || strcasecmp(s, "spherical") == 0) {
    return PG_BPATH_HEUR_HAVERSINE;
  }
  ereport(ERROR,
          (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
           errmsg("pg_bpath: unknown heuristic \"%s\" (expected 'euclidean', 'manhattan', or 'haversine')",
                  s)));
  return PG_BPATH_HEUR_EUCLIDEAN;
}

static int64_t *extract_int64_array(ArrayType *arr, size_t *out_n) {
  *out_n = 0;
  if (!arr) {
    return NULL;
  }
  if (ARR_ELEMTYPE(arr) != INT8OID) {
    ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
                    errmsg("pg_bpath: expected BIGINT[] array")));
  }
  Datum *elems = NULL;
  bool *nulls = NULL;
  int nelems = 0;
  deconstruct_array(arr, INT8OID, sizeof(int64), true, TYPALIGN_DOUBLE, &elems,
                    &nulls, &nelems);
  if (nelems <= 0) {
    if (elems) {
      pfree(elems);
    }
    if (nulls) {
      pfree(nulls);
    }
    return NULL;
  }
  int64_t *out = (int64_t *)malloc((size_t)nelems * sizeof(int64_t));
  if (!out) {
    pfree(elems);
    pfree(nulls);
    ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                    errmsg("pg_bpath: out of memory extracting BIGINT[]")));
  }
  size_t cnt = 0;
  for (int i = 0; i < nelems; ++i) {
    if (!nulls[i]) {
      out[cnt++] = DatumGetInt64(elems[i]);
    }
  }
  pfree(elems);
  pfree(nulls);
  *out_n = cnt;
  return out;
}

// -----------------------------------------------------------------------------
// Batched SPI Loaders (Edges, Spatial XY Edges, Turn Rules, FIFO Profiles)
// -----------------------------------------------------------------------------

static pg_bpath_raw_edge *fetch_raw_edges_from_sql(const char *edges_sql,
                                                   size_t *out_n) {
  *out_n = 0;
  pg_bpath_raw_edge *volatile raw = NULL;
  volatile size_t n_raw = 0;
  volatile size_t cap_raw = 0;
  volatile bool spi_connected = false;
  volatile Portal portal = NULL;
  volatile SPIPlanPtr plan = NULL;

  PG_TRY();
  {
    if (SPI_connect() != SPI_OK_CONNECT) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                      errmsg("pg_bpath: SPI_connect failed")));
    }
    spi_connected = true;

    plan = SPI_prepare(edges_sql, 0, NULL);
    if (!plan) {
      ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
                      errmsg("pg_bpath: failed to prepare edges_sql: %s",
                             SPI_result_code_string(SPI_result))));
    }

    portal = SPI_cursor_open(NULL, plan, NULL, NULL, true);
    if (!portal) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                      errmsg("pg_bpath: SPI_cursor_open failed")));
    }

    int col_id = -1, col_src = -1, col_tgt = -1, col_cost = -1, col_rcost = -1;
    Oid oid_id = InvalidOid, oid_src = InvalidOid, oid_tgt = InvalidOid,
        oid_cost = InvalidOid, oid_rcost = InvalidOid;
    bool cols_resolved = false;

    while (true) {
      CHECK_FOR_INTERRUPTS();
      SPI_cursor_fetch(portal, true, PG_BPATH_FETCH_BATCH);
      uint64 nrows = SPI_processed;
      if (nrows == 0 || !SPI_tuptable) {
        if (SPI_tuptable) {
          SPI_freetuptable(SPI_tuptable);
        }
        break;
      }

      TupleDesc tupdesc = SPI_tuptable->tupdesc;
      if (!cols_resolved) {
        int natts = tupdesc->natts;
        if (natts < 4) {
          ereport(ERROR,
                  (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                   errmsg("pg_bpath: edges_sql must return at least 4 columns (id, source, target, cost [, reverse_cost])")));
        }

        col_id = SPI_fnumber(tupdesc, "id");
        col_src = SPI_fnumber(tupdesc, "source");
        col_tgt = SPI_fnumber(tupdesc, "target");
        col_cost = SPI_fnumber(tupdesc, "cost");
        col_rcost = SPI_fnumber(tupdesc, "reverse_cost");

        if (col_id == SPI_ERROR_NOATTRIBUTE || col_src == SPI_ERROR_NOATTRIBUTE ||
            col_tgt == SPI_ERROR_NOATTRIBUTE || col_cost == SPI_ERROR_NOATTRIBUTE) {
          col_id = 1;
          col_src = 2;
          col_tgt = 3;
          col_cost = 4;
          col_rcost = (natts >= 5) ? 5 : -1;
        } else if (col_rcost == SPI_ERROR_NOATTRIBUTE) {
          col_rcost = -1;
        }

        oid_id = SPI_gettypeid(tupdesc, col_id);
        oid_src = SPI_gettypeid(tupdesc, col_src);
        oid_tgt = SPI_gettypeid(tupdesc, col_tgt);
        oid_cost = SPI_gettypeid(tupdesc, col_cost);
        if (col_rcost > 0) {
          oid_rcost = SPI_gettypeid(tupdesc, col_rcost);
        }
        cols_resolved = true;
      }

      if (n_raw + (size_t)nrows > cap_raw) {
        size_t ncap = cap_raw == 0 ? (nrows < 1024 ? 1024 : (size_t)nrows)
                                   : cap_raw * 2;
        while (ncap < n_raw + (size_t)nrows) {
          ncap *= 2;
        }
        pg_bpath_raw_edge *tmp = (pg_bpath_raw_edge *)realloc(
            raw, ncap * sizeof(pg_bpath_raw_edge));
        if (!tmp) {
          ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                          errmsg("pg_bpath: out of memory growing raw edge buffer")));
        }
        raw = tmp;
        cap_raw = ncap;
      }

      for (uint64 r = 0; r < nrows; ++r) {
        HeapTuple tup = SPI_tuptable->vals[r];
        bool isnull = false;

        Datum d_id = SPI_getbinval(tup, tupdesc, col_id, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in edge \"id\" column")));
        }
        Datum d_src = SPI_getbinval(tup, tupdesc, col_src, &isnull);
        if (isnull) {
          ereport(ERROR,
                  (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                   errmsg("pg_bpath: NULL value in edge \"source\" column")));
        }
        Datum d_tgt = SPI_getbinval(tup, tupdesc, col_tgt, &isnull);
        if (isnull) {
          ereport(ERROR,
                  (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                   errmsg("pg_bpath: NULL value in edge \"target\" column")));
        }
        Datum d_cost = SPI_getbinval(tup, tupdesc, col_cost, &isnull);
        if (isnull) {
          ereport(ERROR,
                  (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                   errmsg("pg_bpath: NULL value in edge \"cost\" column")));
        }

        pg_bpath_raw_edge *e = &raw[n_raw++];
        e->id = datum_to_i64(d_id, oid_id, "id");
        e->source = datum_to_i64(d_src, oid_src, "source");
        e->target = datum_to_i64(d_tgt, oid_tgt, "target");
        e->cost = datum_to_f64(d_cost, oid_cost, "cost");
        e->reverse_cost = -1.0;
        e->has_reverse_cost = 0u;

        if (col_rcost > 0) {
          Datum d_rc = SPI_getbinval(tup, tupdesc, col_rcost, &isnull);
          if (!isnull) {
            e->reverse_cost = datum_to_f64(d_rc, oid_rcost, "reverse_cost");
            e->has_reverse_cost = 1u;
          }
        }
      }

      SPI_freetuptable(SPI_tuptable);
    }

    SPI_cursor_close(portal);
    portal = NULL;
    SPI_freeplan(plan);
    plan = NULL;
    SPI_finish();
    spi_connected = false;
  }
  PG_CATCH();
  {
    free(raw);
    if (portal) {
      SPI_cursor_close(portal);
    }
    if (plan) {
      SPI_freeplan(plan);
    }
    if (spi_connected) {
      SPI_finish();
    }
    PG_RE_THROW();
  }
  PG_END_TRY();

  *out_n = n_raw;
  return raw;
}

static void load_graph_from_sql(const char *edges_sql, bool directed,
                                pg_bpath_graph *out_pg) {
  memset(out_pg, 0, sizeof(*out_pg));
  size_t n_raw = 0;
  pg_bpath_raw_edge *volatile raw = fetch_raw_edges_from_sql(edges_sql, &n_raw);
  PG_TRY();
  {
    char errbuf[256] = {0};
    if (pg_bpath_graph_build(raw, n_raw, directed, out_pg, errbuf,
                             sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("%s", errbuf)));
    }
    free(raw);
    raw = NULL;
  }
  PG_CATCH();
  {
    free(raw);
    pg_bpath_graph_free(out_pg);
    PG_RE_THROW();
  }
  PG_END_TRY();
}

static void load_compact_graph_from_sql(const char *edges_sql, bool directed,
                                        pg_bpath_compact_graph *out_cpg) {
  memset(out_cpg, 0, sizeof(*out_cpg));
  size_t n_raw = 0;
  pg_bpath_raw_edge *volatile raw = fetch_raw_edges_from_sql(edges_sql, &n_raw);
  PG_TRY();
  {
    char errbuf[256] = {0};
    if (pg_bpath_compact_graph_build(raw, n_raw, directed, out_cpg, errbuf,
                                     sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("%s", errbuf)));
    }
    free(raw);
    raw = NULL;
  }
  PG_CATCH();
  {
    free(raw);
    pg_bpath_compact_graph_free(out_cpg);
    PG_RE_THROW();
  }
  PG_END_TRY();
}

static void load_graph_xy_from_sql(const char *edges_sql, bool directed,
                                   pg_bpath_graph *out_pg,
                                   pg_bpath_coords *out_coords) {
  memset(out_pg, 0, sizeof(*out_pg));
  memset(out_coords, 0, sizeof(*out_coords));

  pg_bpath_raw_edge_xy *volatile raw = NULL;
  volatile size_t n_raw = 0;
  volatile size_t cap_raw = 0;
  volatile bool spi_connected = false;
  volatile Portal portal = NULL;
  volatile SPIPlanPtr plan = NULL;

  PG_TRY();
  {
    if (SPI_connect() != SPI_OK_CONNECT) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                      errmsg("pg_bpath: SPI_connect failed")));
    }
    spi_connected = true;

    plan = SPI_prepare(edges_sql, 0, NULL);
    if (!plan) {
      ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
                      errmsg("pg_bpath: failed to prepare edges_sql: %s",
                             SPI_result_code_string(SPI_result))));
    }

    portal = SPI_cursor_open(NULL, plan, NULL, NULL, true);
    if (!portal) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                      errmsg("pg_bpath: SPI_cursor_open failed")));
    }

    int col_id = -1, col_src = -1, col_tgt = -1, col_cost = -1, col_rcost = -1;
    int col_x1 = -1, col_y1 = -1, col_x2 = -1, col_y2 = -1;
    Oid oid_id = InvalidOid, oid_src = InvalidOid, oid_tgt = InvalidOid,
        oid_cost = InvalidOid, oid_rcost = InvalidOid;
    Oid oid_x1 = InvalidOid, oid_y1 = InvalidOid, oid_x2 = InvalidOid,
        oid_y2 = InvalidOid;
    bool cols_resolved = false;

    while (true) {
      CHECK_FOR_INTERRUPTS();
      SPI_cursor_fetch(portal, true, PG_BPATH_FETCH_BATCH);
      uint64 nrows = SPI_processed;
      if (nrows == 0 || !SPI_tuptable) {
        if (SPI_tuptable) {
          SPI_freetuptable(SPI_tuptable);
        }
        break;
      }

      TupleDesc tupdesc = SPI_tuptable->tupdesc;
      if (!cols_resolved) {
        int natts = tupdesc->natts;
        if (natts < 8) {
          ereport(ERROR,
                  (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                   errmsg("pg_bpath: A* edges_sql must return (id, source, target, cost [, reverse_cost], x1, y1, x2, y2)")));
        }

        col_id = SPI_fnumber(tupdesc, "id");
        col_src = SPI_fnumber(tupdesc, "source");
        col_tgt = SPI_fnumber(tupdesc, "target");
        col_cost = SPI_fnumber(tupdesc, "cost");
        col_rcost = SPI_fnumber(tupdesc, "reverse_cost");
        col_x1 = SPI_fnumber(tupdesc, "x1");
        col_y1 = SPI_fnumber(tupdesc, "y1");
        col_x2 = SPI_fnumber(tupdesc, "x2");
        col_y2 = SPI_fnumber(tupdesc, "y2");

        if (col_id == SPI_ERROR_NOATTRIBUTE || col_src == SPI_ERROR_NOATTRIBUTE ||
            col_tgt == SPI_ERROR_NOATTRIBUTE || col_cost == SPI_ERROR_NOATTRIBUTE ||
            col_x1 == SPI_ERROR_NOATTRIBUTE || col_y1 == SPI_ERROR_NOATTRIBUTE ||
            col_x2 == SPI_ERROR_NOATTRIBUTE || col_y2 == SPI_ERROR_NOATTRIBUTE) {
          col_id = 1;
          col_src = 2;
          col_tgt = 3;
          col_cost = 4;
          if (natts >= 9) {
            col_rcost = 5;
            col_x1 = 6;
            col_y1 = 7;
            col_x2 = 8;
            col_y2 = 9;
          } else {
            col_rcost = -1;
            col_x1 = 5;
            col_y1 = 6;
            col_x2 = 7;
            col_y2 = 8;
          }
        } else if (col_rcost == SPI_ERROR_NOATTRIBUTE) {
          col_rcost = -1;
        }

        oid_id = SPI_gettypeid(tupdesc, col_id);
        oid_src = SPI_gettypeid(tupdesc, col_src);
        oid_tgt = SPI_gettypeid(tupdesc, col_tgt);
        oid_cost = SPI_gettypeid(tupdesc, col_cost);
        if (col_rcost > 0) {
          oid_rcost = SPI_gettypeid(tupdesc, col_rcost);
        }
        oid_x1 = SPI_gettypeid(tupdesc, col_x1);
        oid_y1 = SPI_gettypeid(tupdesc, col_y1);
        oid_x2 = SPI_gettypeid(tupdesc, col_x2);
        oid_y2 = SPI_gettypeid(tupdesc, col_y2);
        cols_resolved = true;
      }

      if (n_raw + (size_t)nrows > cap_raw) {
        size_t ncap = cap_raw == 0 ? (nrows < 1024 ? 1024 : (size_t)nrows)
                                   : cap_raw * 2;
        while (ncap < n_raw + (size_t)nrows) {
          ncap *= 2;
        }
        pg_bpath_raw_edge_xy *tmp = (pg_bpath_raw_edge_xy *)realloc(
            raw, ncap * sizeof(pg_bpath_raw_edge_xy));
        if (!tmp) {
          ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                          errmsg("pg_bpath: out of memory growing XY edge buffer")));
        }
        raw = tmp;
        cap_raw = ncap;
      }

      for (uint64 r = 0; r < nrows; ++r) {
        HeapTuple tup = SPI_tuptable->vals[r];
        bool isnull = false;

        Datum d_id = SPI_getbinval(tup, tupdesc, col_id, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"id\"")));
        }
        Datum d_src = SPI_getbinval(tup, tupdesc, col_src, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"source\"")));
        }
        Datum d_tgt = SPI_getbinval(tup, tupdesc, col_tgt, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"target\"")));
        }
        Datum d_cost = SPI_getbinval(tup, tupdesc, col_cost, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"cost\"")));
        }
        Datum d_x1 = SPI_getbinval(tup, tupdesc, col_x1, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"x1\"")));
        }
        Datum d_y1 = SPI_getbinval(tup, tupdesc, col_y1, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"y1\"")));
        }
        Datum d_x2 = SPI_getbinval(tup, tupdesc, col_x2, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"x2\"")));
        }
        Datum d_y2 = SPI_getbinval(tup, tupdesc, col_y2, &isnull);
        if (isnull) {
          ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                          errmsg("pg_bpath: NULL value in \"y2\"")));
        }

        pg_bpath_raw_edge_xy *e = &raw[n_raw++];
        e->id = datum_to_i64(d_id, oid_id, "id");
        e->source = datum_to_i64(d_src, oid_src, "source");
        e->target = datum_to_i64(d_tgt, oid_tgt, "target");
        e->cost = datum_to_f64(d_cost, oid_cost, "cost");
        e->reverse_cost = -1.0;
        e->has_reverse_cost = 0u;
        if (col_rcost > 0) {
          Datum d_rc = SPI_getbinval(tup, tupdesc, col_rcost, &isnull);
          if (!isnull) {
            e->reverse_cost = datum_to_f64(d_rc, oid_rcost, "reverse_cost");
            e->has_reverse_cost = 1u;
          }
        }
        e->x1 = datum_to_f64(d_x1, oid_x1, "x1");
        e->y1 = datum_to_f64(d_y1, oid_y1, "y1");
        e->x2 = datum_to_f64(d_x2, oid_x2, "x2");
        e->y2 = datum_to_f64(d_y2, oid_y2, "y2");
      }

      SPI_freetuptable(SPI_tuptable);
    }

    SPI_cursor_close(portal);
    portal = NULL;
    SPI_freeplan(plan);
    plan = NULL;
    SPI_finish();
    spi_connected = false;

    char errbuf[256] = {0};
    if (pg_bpath_graph_build_xy(raw, n_raw, directed, out_pg, out_coords,
                                errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("%s", errbuf)));
    }
    free(raw);
    raw = NULL;
  }
  PG_CATCH();
  {
    free(raw);
    pg_bpath_coords_free(out_coords);
    pg_bpath_graph_free(out_pg);
    if (portal) {
      SPI_cursor_close(portal);
    }
    if (plan) {
      SPI_freeplan(plan);
    }
    if (spi_connected) {
      SPI_finish();
    }
    PG_RE_THROW();
  }
  PG_END_TRY();
}

static void load_turns_from_sql(const pg_bpath_graph *pg,
                                const char *restrictions_sql,
                                double u_turn_penalty, bpath_turn_table *out_tt) {
  memset(out_tt, 0, sizeof(*out_tt));
  pg_bpath_raw_turn *volatile raw = NULL;
  volatile size_t n_raw = 0;
  volatile size_t cap_raw = 0;
  volatile bool spi_connected = false;
  volatile Portal portal = NULL;
  volatile SPIPlanPtr plan = NULL;

  PG_TRY();
  {
    if (restrictions_sql && restrictions_sql[0] != '\0') {
      if (SPI_connect() != SPI_OK_CONNECT) {
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_bpath: SPI_connect failed")));
      }
      spi_connected = true;

      plan = SPI_prepare(restrictions_sql, 0, NULL);
      if (!plan) {
        ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
                        errmsg("pg_bpath: failed to prepare restrictions_sql: %s",
                               SPI_result_code_string(SPI_result))));
      }

      portal = SPI_cursor_open(NULL, plan, NULL, NULL, true);
      if (!portal) {
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_bpath: SPI_cursor_open failed")));
      }

      int col_u = -1, col_v = -1, col_w = -1, col_p = -1;
      Oid oid_u = InvalidOid, oid_v = InvalidOid, oid_w = InvalidOid,
          oid_p = InvalidOid;
      bool cols_resolved = false;

      while (true) {
        CHECK_FOR_INTERRUPTS();
        SPI_cursor_fetch(portal, true, PG_BPATH_FETCH_BATCH);
        uint64 nrows = SPI_processed;
        if (nrows == 0 || !SPI_tuptable) {
          if (SPI_tuptable) {
            SPI_freetuptable(SPI_tuptable);
          }
          break;
        }

        TupleDesc tupdesc = SPI_tuptable->tupdesc;
        if (!cols_resolved) {
          int natts = tupdesc->natts;
          if (natts < 3) {
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_bpath: restrictions_sql must return (from_node, via_node, to_node [, cost])")));
          }
          col_u = SPI_fnumber(tupdesc, "from_node");
          col_v = SPI_fnumber(tupdesc, "via_node");
          col_w = SPI_fnumber(tupdesc, "to_node");
          col_p = SPI_fnumber(tupdesc, "cost");
          if (col_p == SPI_ERROR_NOATTRIBUTE) {
            col_p = SPI_fnumber(tupdesc, "penalty");
          }
          if (col_u == SPI_ERROR_NOATTRIBUTE || col_v == SPI_ERROR_NOATTRIBUTE ||
              col_w == SPI_ERROR_NOATTRIBUTE) {
            col_u = 1;
            col_v = 2;
            col_w = 3;
            col_p = (natts >= 4) ? 4 : -1;
          } else if (col_p == SPI_ERROR_NOATTRIBUTE) {
            col_p = -1;
          }
          oid_u = SPI_gettypeid(tupdesc, col_u);
          oid_v = SPI_gettypeid(tupdesc, col_v);
          oid_w = SPI_gettypeid(tupdesc, col_w);
          if (col_p > 0) {
            oid_p = SPI_gettypeid(tupdesc, col_p);
          }
          cols_resolved = true;
        }

        if (n_raw + (size_t)nrows > cap_raw) {
          size_t ncap = cap_raw == 0 ? (nrows < 256 ? 256 : (size_t)nrows)
                                     : cap_raw * 2;
          while (ncap < n_raw + (size_t)nrows) {
            ncap *= 2;
          }
          pg_bpath_raw_turn *tmp = (pg_bpath_raw_turn *)realloc(
              raw, ncap * sizeof(pg_bpath_raw_turn));
          if (!tmp) {
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                            errmsg("pg_bpath: out of memory growing turn rules")));
          }
          raw = tmp;
          cap_raw = ncap;
        }

        for (uint64 r = 0; r < nrows; ++r) {
          HeapTuple tup = SPI_tuptable->vals[r];
          bool isnull = false;
          Datum d_u = SPI_getbinval(tup, tupdesc, col_u, &isnull);
          if (isnull) {
            continue;
          }
          Datum d_v = SPI_getbinval(tup, tupdesc, col_v, &isnull);
          if (isnull) {
            continue;
          }
          Datum d_w = SPI_getbinval(tup, tupdesc, col_w, &isnull);
          if (isnull) {
            continue;
          }

          double pen = -1.0; // NULL / omitted cost => forbidden turn
          if (col_p > 0) {
            Datum d_p = SPI_getbinval(tup, tupdesc, col_p, &isnull);
            if (!isnull) {
              pen = datum_to_f64(d_p, oid_p, "cost");
            }
          }

          pg_bpath_raw_turn *rt = &raw[n_raw++];
          rt->from_vid = datum_to_i64(d_u, oid_u, "from_node");
          rt->via_vid = datum_to_i64(d_v, oid_v, "via_node");
          rt->to_vid = datum_to_i64(d_w, oid_w, "to_node");
          rt->penalty = pen;
        }

        SPI_freetuptable(SPI_tuptable);
      }

      SPI_cursor_close(portal);
      portal = NULL;
      SPI_freeplan(plan);
      plan = NULL;
      SPI_finish();
      spi_connected = false;
    }

    char errbuf[256] = {0};
    if (pg_bpath_turn_table_build(pg, raw, n_raw, u_turn_penalty, out_tt,
                                  errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("%s", errbuf)));
    }
    free(raw);
    raw = NULL;
  }
  PG_CATCH();
  {
    free(raw);
    bpath_turn_table_free(out_tt);
    if (portal) {
      SPI_cursor_close(portal);
    }
    if (plan) {
      SPI_freeplan(plan);
    }
    if (spi_connected) {
      SPI_finish();
    }
    PG_RE_THROW();
  }
  PG_END_TRY();
}

static void load_profiles_from_sql(const pg_bpath_graph *pg,
                                   const char *profiles_sql, double period,
                                   pg_bpath_td_table *out_td) {
  memset(out_td, 0, sizeof(*out_td));
  pg_bpath_raw_profile_pt *volatile raw = NULL;
  volatile size_t n_raw = 0;
  volatile size_t cap_raw = 0;
  volatile bool spi_connected = false;
  volatile Portal portal = NULL;
  volatile SPIPlanPtr plan = NULL;

  PG_TRY();
  {
    if (profiles_sql && profiles_sql[0] != '\0') {
      if (SPI_connect() != SPI_OK_CONNECT) {
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_bpath: SPI_connect failed")));
      }
      spi_connected = true;

      plan = SPI_prepare(profiles_sql, 0, NULL);
      if (!plan) {
        ereport(ERROR, (errcode(ERRCODE_SYNTAX_ERROR),
                        errmsg("pg_bpath: failed to prepare profiles_sql: %s",
                               SPI_result_code_string(SPI_result))));
      }

      portal = SPI_cursor_open(NULL, plan, NULL, NULL, true);
      if (!portal) {
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_bpath: SPI_cursor_open failed")));
      }

      int col_eid = -1, col_t = -1, col_cost = -1;
      Oid oid_eid = InvalidOid, oid_t = InvalidOid, oid_cost = InvalidOid;
      bool cols_resolved = false;

      while (true) {
        CHECK_FOR_INTERRUPTS();
        SPI_cursor_fetch(portal, true, PG_BPATH_FETCH_BATCH);
        uint64 nrows = SPI_processed;
        if (nrows == 0 || !SPI_tuptable) {
          if (SPI_tuptable) {
            SPI_freetuptable(SPI_tuptable);
          }
          break;
        }

        TupleDesc tupdesc = SPI_tuptable->tupdesc;
        if (!cols_resolved) {
          int natts = tupdesc->natts;
          if (natts < 3) {
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("pg_bpath: profiles_sql must return 3 columns (edge_id, t, cost)")));
          }
          col_eid = SPI_fnumber(tupdesc, "edge_id");
          if (col_eid == SPI_ERROR_NOATTRIBUTE) {
            col_eid = SPI_fnumber(tupdesc, "id");
          }
          col_t = SPI_fnumber(tupdesc, "t");
          col_cost = SPI_fnumber(tupdesc, "cost");
          if (col_eid == SPI_ERROR_NOATTRIBUTE ||
              col_t == SPI_ERROR_NOATTRIBUTE ||
              col_cost == SPI_ERROR_NOATTRIBUTE) {
            col_eid = 1;
            col_t = 2;
            col_cost = 3;
          }
          oid_eid = SPI_gettypeid(tupdesc, col_eid);
          oid_t = SPI_gettypeid(tupdesc, col_t);
          oid_cost = SPI_gettypeid(tupdesc, col_cost);
          cols_resolved = true;
        }

        if (n_raw + (size_t)nrows > cap_raw) {
          size_t ncap = cap_raw == 0 ? (nrows < 256 ? 256 : (size_t)nrows)
                                     : cap_raw * 2;
          while (ncap < n_raw + (size_t)nrows) {
            ncap *= 2;
          }
          pg_bpath_raw_profile_pt *tmp = (pg_bpath_raw_profile_pt *)realloc(
              raw, ncap * sizeof(pg_bpath_raw_profile_pt));
          if (!tmp) {
            ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                            errmsg("pg_bpath: out of memory growing profiles")));
          }
          raw = tmp;
          cap_raw = ncap;
        }

        for (uint64 r = 0; r < nrows; ++r) {
          HeapTuple tup = SPI_tuptable->vals[r];
          bool isnull = false;
          Datum d_eid = SPI_getbinval(tup, tupdesc, col_eid, &isnull);
          if (isnull) {
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                            errmsg("pg_bpath: NULL value in profile \"edge_id\"")));
          }
          Datum d_t = SPI_getbinval(tup, tupdesc, col_t, &isnull);
          if (isnull) {
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                            errmsg("pg_bpath: NULL value in profile \"t\"")));
          }
          Datum d_cost = SPI_getbinval(tup, tupdesc, col_cost, &isnull);
          if (isnull) {
            ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                            errmsg("pg_bpath: NULL value in profile \"cost\"")));
          }

          pg_bpath_raw_profile_pt *pt = &raw[n_raw++];
          pt->edge_id = datum_to_i64(d_eid, oid_eid, "edge_id");
          pt->t = datum_to_f64(d_t, oid_t, "t");
          pt->cost = datum_to_f64(d_cost, oid_cost, "cost");
        }

        SPI_freetuptable(SPI_tuptable);
      }

      SPI_cursor_close(portal);
      portal = NULL;
      SPI_freeplan(plan);
      plan = NULL;
      SPI_finish();
      spi_connected = false;
    }

    char errbuf[256] = {0};
    if (pg_bpath_td_table_build(pg, raw, n_raw, period, out_td, errbuf,
                                sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION), errmsg("%s", errbuf)));
    }
    free(raw);
    raw = NULL;
  }
  PG_CATCH();
  {
    free(raw);
    pg_bpath_td_table_free(out_td);
    if (portal) {
      SPI_cursor_close(portal);
    }
    if (plan) {
      SPI_freeplan(plan);
    }
    if (spi_connected) {
      SPI_finish();
    }
    PG_RE_THROW();
  }
  PG_END_TRY();
}

// -----------------------------------------------------------------------------
// Session-level cached CSR graph table + lazy helpers
// -----------------------------------------------------------------------------

static cached_graph_slot *find_cached_graph(const char *name) {
  for (size_t i = 0; i < g_cache_count; ++i) {
    if (strcmp(g_cache[i].name, name) == 0) {
      return &g_cache[i];
    }
  }
  return NULL;
}

static void free_cached_slot(cached_graph_slot *slot) {
  free(slot->name);
  if (slot->has_lm) {
    bpath_landmarks_free(&slot->lm);
  }
  if (slot->has_bi) {
    bpath_bi_graph_free(&slot->bi);
  }
  if (slot->has_coords) {
    pg_bpath_coords_free(&slot->coords);
  }
  if (slot->has_turns) {
    bpath_turn_table_free(&slot->turns);
  }
  if (slot->has_td) {
    pg_bpath_td_table_free(&slot->td);
  }
  pg_bpath_graph_free(&slot->pg);
  if (slot->ws) {
    bpath_workspace_destroy(slot->ws);
  }
  free(slot->entry_buf);
  free(slot->path_buf);

  pg_bpath_compact_graph_free(&slot->cpg);
  if (slot->cws) {
    bpath_compact_workspace_destroy(slot->cws);
  }
  free(slot->compact_entry_buf);
  free(slot->compact_path_buf);
  memset(slot, 0, sizeof(*slot));
}

static cached_graph_slot *require_cached_graph(const char *name) {
  cached_graph_slot *slot = find_cached_graph(name);
  if (!slot) {
    ereport(ERROR,
            (errcode(ERRCODE_UNDEFINED_OBJECT),
             errmsg("pg_bpath: cached graph \"%s\" not found in current session (call bpath_graph_load first)",
                    name)));
  }
  return slot;
}

static void require_full_graph(const cached_graph_slot *slot, const char *fn) {
  if (slot->is_compact) {
    ereport(ERROR,
            (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
             errmsg("pg_bpath: %s requires a full 64-bit cached graph (graph \"%s\" was loaded in compact 8 B/arc mode)",
                    fn, slot->name)));
  }
}

static bpath_entry *ensure_entry_buf(cached_graph_slot *slot) {
  if (!slot->entry_buf && slot->pg.g.n > 0) {
    slot->entry_buf =
        (bpath_entry *)malloc((size_t)slot->pg.g.n * sizeof(bpath_entry));
    if (!slot->entry_buf) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: out of memory allocating entry buffer")));
    }
  }
  return slot->entry_buf;
}

static node_t *ensure_path_buf(cached_graph_slot *slot) {
  if (!slot->path_buf && slot->pg.g.n > 0) {
    slot->path_buf = (node_t *)malloc((size_t)slot->pg.g.n * sizeof(node_t));
    if (!slot->path_buf) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: out of memory allocating path buffer")));
    }
  }
  return slot->path_buf;
}

static bpath_compact_entry *ensure_compact_entry_buf(cached_graph_slot *slot) {
  if (!slot->compact_entry_buf && slot->cpg.cg.n > 0) {
    slot->compact_entry_buf = (bpath_compact_entry *)malloc(
        (size_t)slot->cpg.cg.n * sizeof(bpath_compact_entry));
    if (!slot->compact_entry_buf) {
      ereport(ERROR,
              (errcode(ERRCODE_OUT_OF_MEMORY),
               errmsg("pg_bpath: out of memory allocating compact entry buffer")));
    }
  }
  return slot->compact_entry_buf;
}

static uint32_t *ensure_compact_path_buf(cached_graph_slot *slot) {
  if (!slot->compact_path_buf && slot->cpg.cg.n > 0) {
    slot->compact_path_buf =
        (uint32_t *)malloc((size_t)slot->cpg.cg.n * sizeof(uint32_t));
    if (!slot->compact_path_buf) {
      ereport(ERROR,
              (errcode(ERRCODE_OUT_OF_MEMORY),
               errmsg("pg_bpath: out of memory allocating compact path buffer")));
    }
  }
  return slot->compact_path_buf;
}

static void ensure_bi_graph(cached_graph_slot *slot) {
  if (slot->has_bi || slot->pg.g.n == 0) {
    return;
  }
  bpath_status st = bpath_bi_graph_from_csr(&slot->pg.g, 0, &slot->bi);
  if (st != BPATH_OK) {
    ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                    errmsg("pg_bpath: failed to build reverse CSR: %s",
                           bpath_status_str(st))));
  }
  slot->has_bi = true;
}

static size_t slot_memory_bytes(const cached_graph_slot *s) {
  if (s->is_compact) {
    size_t mem = s->cpg.mem_bytes;
    if (s->compact_entry_buf) {
      mem += (size_t)s->cpg.cg.n * sizeof(bpath_compact_entry);
    }
    if (s->compact_path_buf) {
      mem += (size_t)s->cpg.cg.n * sizeof(uint32_t);
    }
    return mem;
  }
  size_t mem = s->pg.mem_bytes;
  if (s->entry_buf) {
    mem += (size_t)s->pg.g.n * sizeof(bpath_entry);
  }
  if (s->path_buf) {
    mem += (size_t)s->pg.g.n * sizeof(node_t);
  }
  if (s->has_bi) {
    mem += ((size_t)s->bi.rev.n + 1) * sizeof(node_t) +
           (size_t)s->bi.rev.m * sizeof(Edge);
  }
  if (s->has_lm) {
    mem += (size_t)s->lm.n * (size_t)s->lm.k * 2 * sizeof(double) +
           (size_t)s->lm.k * (sizeof(node_t) + 2 * sizeof(double));
  }
  if (s->has_coords) {
    mem += (size_t)s->coords.n * 2 * sizeof(double);
  }
  if (s->has_turns) {
    mem += s->turns.len * sizeof(bpath_turn_rule);
  }
  return mem;
}

// -----------------------------------------------------------------------------
// Materialized SRF emitters
// -----------------------------------------------------------------------------

static void emit_p2p_rows(FunctionCallInfo fcinfo, const pg_bpath_path_row *rows,
                          size_t nrows) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[6];
  bool nulls[6] = {false, false, false, false, false, false};

  for (size_t i = 0; i < nrows; ++i) {
    values[0] = Int32GetDatum(rows[i].seq);
    values[1] = Int32GetDatum(rows[i].path_seq);
    values[2] = Int64GetDatum(rows[i].node);
    values[3] = Int64GetDatum(rows[i].edge);
    values[4] = Float8GetDatum(rows[i].cost);
    values[5] = Float8GetDatum(rows[i].agg_cost);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
}

static void emit_td_p2p_rows(FunctionCallInfo fcinfo,
                             const pg_bpath_td_path_row *rows, size_t nrows) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[7];
  bool nulls[7] = {false, false, false, false, false, false, false};

  for (size_t i = 0; i < nrows; ++i) {
    values[0] = Int32GetDatum(rows[i].seq);
    values[1] = Int32GetDatum(rows[i].path_seq);
    values[2] = Int64GetDatum(rows[i].node);
    values[3] = Int64GetDatum(rows[i].edge);
    values[4] = Float8GetDatum(rows[i].cost);
    values[5] = Float8GetDatum(rows[i].agg_cost);
    values[6] = Float8GetDatum(rows[i].arrival_time);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
}

static void emit_1tm_rows(FunctionCallInfo fcinfo, const pg_bpath_path_row *rows,
                          size_t nrows) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[7];
  bool nulls[7] = {false, false, false, false, false, false, false};

  for (size_t i = 0; i < nrows; ++i) {
    values[0] = Int32GetDatum(rows[i].seq);
    values[1] = Int32GetDatum(rows[i].path_seq);
    values[2] = Int64GetDatum(rows[i].end_vid);
    values[3] = Int64GetDatum(rows[i].node);
    values[4] = Int64GetDatum(rows[i].edge);
    values[5] = Float8GetDatum(rows[i].cost);
    values[6] = Float8GetDatum(rows[i].agg_cost);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
}

static void emit_dd_rows(FunctionCallInfo fcinfo, const pg_bpath_dd_row *rows,
                         size_t nrows) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[6];
  bool nulls[6] = {false, false, false, false, false, false};

  for (size_t i = 0; i < nrows; ++i) {
    values[0] = Int32GetDatum(rows[i].seq);
    values[1] = Int64GetDatum(rows[i].from_v);
    values[2] = Int64GetDatum(rows[i].node);
    values[3] = Int64GetDatum(rows[i].edge);
    values[4] = Float8GetDatum(rows[i].cost);
    values[5] = Float8GetDatum(rows[i].agg_cost);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
}

static void emit_cost_rows(FunctionCallInfo fcinfo,
                           const pg_bpath_cost_row *rows, size_t nrows) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[3];
  bool nulls[3] = {false, false, false};

  for (size_t i = 0; i < nrows; ++i) {
    values[0] = Int64GetDatum(rows[i].start_vid);
    values[1] = Int64GetDatum(rows[i].end_vid);
    values[2] = Float8GetDatum(rows[i].agg_cost);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
}

static void emit_voronoi_rows(FunctionCallInfo fcinfo,
                              const pg_bpath_voronoi_row *rows, size_t nrows) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[4];
  bool nulls[4] = {false, false, false, false};

  for (size_t i = 0; i < nrows; ++i) {
    values[0] = Int64GetDatum(rows[i].node);
    values[1] = Int64GetDatum(rows[i].nearest_seed);
    values[2] = Int64GetDatum(rows[i].edge);
    values[3] = Float8GetDatum(rows[i].agg_cost);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
}

static void emit_graph_meta_row(FunctionCallInfo fcinfo,
                                const cached_graph_slot *s) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[6];
  bool nulls[6] = {false, false, false, false, false, false};
  values[0] = CStringGetTextDatum(s->name);
  values[1] = Int64GetDatum(s->is_compact ? (int64)s->cpg.cg.n : (int64)s->pg.g.n);
  values[2] = Int64GetDatum(s->is_compact ? (int64)s->cpg.cg.m : (int64)s->pg.g.m);
  values[3] = BoolGetDatum(s->is_compact ? (s->cpg.directed != 0)
                                         : (s->pg.directed != 0));
  values[4] = Int64GetDatum((int64)slot_memory_bytes(s));
  values[5] = Float8GetDatum(s->load_ms);
  tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

// -----------------------------------------------------------------------------
// Metadata Entry Points
// -----------------------------------------------------------------------------

PG_FUNCTION_INFO_V1(bpath_pg_version);
Datum bpath_pg_version(PG_FUNCTION_ARGS) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[4];
  bool nulls[4] = {false, false, false, false};

  char engine_desc[256];
  snprintf(engine_desc, sizeof(engine_desc),
           "bpath v0.2.0 (Dial2 + Radix16 + Bi-ALT + A* + TRSP + FIFO-TD + Compact8B | SIMD: %s)",
           bpath_kernel_str(bpath_detected_kernel()));

  values[0] = CStringGetTextDatum(PG_BPATH_VERSION_STR);
  values[1] = CStringGetTextDatum(engine_desc);
  values[2] = Int32GetDatum((int32)(sizeof(node_t) * 8));
  values[3] = Int32GetDatum((int32)(sizeof(weight_t) * 8));
  tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_simd_kernel);
Datum pg_bpath_simd_kernel(PG_FUNCTION_ARGS) {
  (void)fcinfo;
  PG_RETURN_TEXT_P(
      cstring_to_text(bpath_kernel_str(bpath_detected_kernel())));
}

// -----------------------------------------------------------------------------
// Stateless SQL Entry Points (v0.1 + v0.2)
// -----------------------------------------------------------------------------

PG_FUNCTION_INFO_V1(pg_bpath_dijkstra_p2p);
Datum pg_bpath_dijkstra_p2p(PG_FUNCTION_ARGS) {
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  bool directed = PG_GETARG_BOOL(3);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_dijkstra_p2p(ws, &pg, start_vid, end_vid, NULL, &tmp_rows,
                                  &nrows, errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_dijkstra_1tm);
Datum pg_bpath_dijkstra_1tm(PG_FUNCTION_ARGS) {
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  ArrayType *end_arr = PG_GETARG_ARRAYTYPE_P(2);
  bool directed = PG_GETARG_BOOL(3);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  int64_t *volatile end_vids = NULL;
  size_t n_ends = 0;
  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    end_vids = extract_int64_array(end_arr, &n_ends);
    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_dijkstra_1tm(ws, &pg, start_vid, end_vids, n_ends,
                                  &tmp_rows, &nrows, errbuf,
                                  sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_1tm_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(end_vids);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_bidir_dijkstra);
Datum pg_bpath_bidir_dijkstra(PG_FUNCTION_ARGS) {
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  bool directed = PG_GETARG_BOOL(3);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_bi_graph bi;
  memset(&bi, 0, sizeof(bi));
  volatile bool has_bi = false;
  bpath_workspace *volatile ws = NULL;
  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    load_graph_from_sql(edges_sql, directed, &pg);
    if (pg.g.n > 0) {
      bpath_status st = bpath_bi_graph_from_csr(&pg.g, 0, &bi);
      if (st != BPATH_OK) {
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                        errmsg("pg_bpath: %s", bpath_status_str(st))));
      }
      has_bi = true;
      ws = bpath_workspace_create();
      if (!ws) {
        ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                        errmsg("pg_bpath: failed to create bpath workspace")));
      }
      char errbuf[256] = {0};
      pg_bpath_path_row *tmp_rows = NULL;
      if (pg_bpath_run_dijkstra_bidir(ws, &pg, &bi, start_vid, end_vid, NULL,
                                      &tmp_rows, &nrows, errbuf,
                                      sizeof(errbuf)) != 0) {
        ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
      }
      rows = tmp_rows;
    }
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    if (has_bi) {
      bpath_bi_graph_free(&bi);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_astar);
Datum pg_bpath_astar(PG_FUNCTION_ARGS) {
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  bool directed = PG_GETARG_BOOL(3);
  char *heur_str = text_to_cstring(PG_GETARG_TEXT_PP(4));
  double factor = PG_GETARG_FLOAT8(5);
  pg_bpath_heur_mode hmode = parse_heuristic_mode(heur_str);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  pg_bpath_coords coords;
  memset(&coords, 0, sizeof(coords));
  bpath_workspace *volatile ws = NULL;
  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    load_graph_xy_from_sql(edges_sql, directed, &pg, &coords);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_astar(ws, &pg, &coords, start_vid, end_vid, hmode, factor,
                           NULL, &tmp_rows, &nrows, errbuf,
                           sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_coords_free(&coords);
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_trsp);
Datum pg_bpath_trsp(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(2) || PG_ARGISNULL(3)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  char *restrictions_sql =
      PG_ARGISNULL(1) ? NULL : text_to_cstring(PG_GETARG_TEXT_PP(1));
  int64_t start_vid = PG_GETARG_INT64(2);
  int64_t end_vid = PG_GETARG_INT64(3);
  bool directed = PG_ARGISNULL(4) ? true : PG_GETARG_BOOL(4);
  double u_turn_penalty = PG_ARGISNULL(5) ? 0.0 : PG_GETARG_FLOAT8(5);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_turn_table tt;
  memset(&tt, 0, sizeof(tt));
  bpath_workspace *volatile ws = NULL;
  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    load_graph_from_sql(edges_sql, directed, &pg);
    load_turns_from_sql(&pg, restrictions_sql, u_turn_penalty, &tt);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_trsp(ws, &pg, &tt, start_vid, end_vid, NULL, &tmp_rows,
                          &nrows, errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    bpath_turn_table_free(&tt);
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_td_dijkstra);
Datum pg_bpath_td_dijkstra(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(2) || PG_ARGISNULL(3) ||
      PG_ARGISNULL(4)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  char *profiles_sql =
      PG_ARGISNULL(1) ? NULL : text_to_cstring(PG_GETARG_TEXT_PP(1));
  int64_t start_vid = PG_GETARG_INT64(2);
  int64_t end_vid = PG_GETARG_INT64(3);
  double departure_time = PG_GETARG_FLOAT8(4);
  double period = PG_ARGISNULL(5) ? 86400.0 : PG_GETARG_FLOAT8(5);
  bool directed = PG_ARGISNULL(6) ? true : PG_GETARG_BOOL(6);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  pg_bpath_td_table td;
  memset(&td, 0, sizeof(td));
  bpath_workspace *volatile ws = NULL;
  pg_bpath_td_path_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    load_graph_from_sql(edges_sql, directed, &pg);
    load_profiles_from_sql(&pg, profiles_sql, period, &td);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_td_path_row *tmp_rows = NULL;
    if (pg_bpath_run_td_p2p(ws, &pg, &td, start_vid, end_vid, departure_time,
                            NULL, &tmp_rows, &nrows, errbuf,
                            sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_td_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_td_table_free(&td);
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_driving_distance_1);
Datum pg_bpath_driving_distance_1(PG_FUNCTION_ARGS) {
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  double distance = PG_GETARG_FLOAT8(2);
  bool directed = PG_GETARG_BOOL(3);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  pg_bpath_dd_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_dd_row *tmp_rows = NULL;
    if (pg_bpath_run_driving_distance(ws, &pg, &start_vid, 1, distance, 0, NULL,
                                      &tmp_rows, &nrows, errbuf,
                                      sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_dd_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_driving_distance_m);
Datum pg_bpath_driving_distance_m(PG_FUNCTION_ARGS) {
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  ArrayType *start_arr = PG_GETARG_ARRAYTYPE_P(1);
  double distance = PG_GETARG_FLOAT8(2);
  bool directed = PG_GETARG_BOOL(3);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  int64_t *volatile start_vids = NULL;
  size_t n_starts = 0;
  pg_bpath_dd_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    start_vids = extract_int64_array(start_arr, &n_starts);
    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_dd_row *tmp_rows = NULL;
    if (pg_bpath_run_driving_distance(ws, &pg, start_vids, n_starts, distance,
                                      0, NULL, &tmp_rows, &nrows, errbuf,
                                      sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_dd_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(start_vids);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_knn);
Datum pg_bpath_knn(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int32 max_nodes_i = PG_GETARG_INT32(2);
  double max_cost = PG_ARGISNULL(3) ? (double)WEIGHT_MAX : PG_GETARG_FLOAT8(3);
  bool directed = PG_ARGISNULL(4) ? true : PG_GETARG_BOOL(4);
  if (max_nodes_i <= 0) {
    ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                    errmsg("pg_bpath: max_nodes must be positive")));
  }

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  pg_bpath_dd_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_dd_row *tmp_rows = NULL;
    if (pg_bpath_run_driving_distance(ws, &pg, &start_vid, 1, max_cost,
                                      (size_t)max_nodes_i, NULL, &tmp_rows,
                                      &nrows, errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_dd_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_dijkstra_cost);
Datum pg_bpath_dijkstra_cost(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  ArrayType *start_arr = PG_GETARG_ARRAYTYPE_P(1);
  ArrayType *end_arr = PG_GETARG_ARRAYTYPE_P(2);
  bool directed = PG_ARGISNULL(3) ? true : PG_GETARG_BOOL(3);
  double max_cost = PG_ARGISNULL(4) ? (double)WEIGHT_MAX : PG_GETARG_FLOAT8(4);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  int64_t *volatile start_vids = NULL;
  int64_t *volatile end_vids = NULL;
  size_t n_starts = 0, n_ends = 0;
  pg_bpath_cost_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    start_vids = extract_int64_array(start_arr, &n_starts);
    end_vids = extract_int64_array(end_arr, &n_ends);
    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_cost_row *tmp_rows = NULL;
    if (pg_bpath_run_cost_matrix(ws, &pg, start_vids, n_starts, end_vids,
                                 n_ends, max_cost, pg_check_interrupts_cb,
                                 &tmp_rows, &nrows, errbuf,
                                 sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_cost_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(start_vids);
    free(end_vids);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_voronoi);
Datum pg_bpath_voronoi(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
  ArrayType *seed_arr = PG_GETARG_ARRAYTYPE_P(1);
  double max_cost = PG_ARGISNULL(2) ? (double)WEIGHT_MAX : PG_GETARG_FLOAT8(2);
  bool directed = PG_ARGISNULL(3) ? true : PG_GETARG_BOOL(3);

  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  int64_t *volatile seed_vids = NULL;
  size_t n_seeds = 0;
  pg_bpath_voronoi_row *volatile rows = NULL;
  size_t nrows = 0;

  PG_TRY();
  {
    seed_vids = extract_int64_array(seed_arr, &n_seeds);
    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to create bpath workspace")));
    }
    char errbuf[256] = {0};
    pg_bpath_voronoi_row *tmp_rows = NULL;
    if (pg_bpath_run_voronoi(ws, &pg, seed_vids, n_seeds, max_cost, NULL,
                             &tmp_rows, &nrows, errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_voronoi_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(seed_vids);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
  }
  PG_END_TRY();
  return (Datum)0;
}

// -----------------------------------------------------------------------------
// Session-Cached Graph Management & Accelerators
// -----------------------------------------------------------------------------

PG_FUNCTION_INFO_V1(pg_bpath_graph_load);
Datum pg_bpath_graph_load(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(1));
  bool directed = PG_GETARG_BOOL(2);

  double t0 = now_ms();
  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  bpath_workspace *volatile ws = NULL;
  char *volatile name_copy = NULL;

  PG_TRY();
  {
    cached_graph_slot *existing = find_cached_graph(graph_name);
    if (!existing && g_cache_count >= PG_BPATH_MAX_CACHED_GRAPHS) {
      ereport(ERROR,
              (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
               errmsg("pg_bpath: session graph cache full (max %d graphs); call bpath_graph_drop first",
                      PG_BPATH_MAX_CACHED_GRAPHS)));
    }

    load_graph_from_sql(edges_sql, directed, &pg);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to allocate workspace for cached graph")));
    }
    name_copy = strdup(graph_name);
    if (!name_copy) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: out of memory copying graph name")));
    }

    double elapsed_ms = now_ms() - t0;
    cached_graph_slot *target = existing;
    if (target) {
      free_cached_slot(target);
    } else {
      target = &g_cache[g_cache_count++];
    }
    memset(target, 0, sizeof(*target));
    target->name = name_copy;
    target->is_compact = false;
    target->pg = pg;
    target->ws = ws;
    target->load_ms = elapsed_ms;

    memset(&pg, 0, sizeof(pg));
    ws = NULL;
    name_copy = NULL;

    emit_graph_meta_row(fcinfo, target);
  }
  PG_CATCH();
  {
    free(name_copy);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
    PG_RE_THROW();
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_graph_load_compact);
Datum pg_bpath_graph_load_compact(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(1));
  bool directed = PG_GETARG_BOOL(2);

  double t0 = now_ms();
  pg_bpath_compact_graph cpg;
  memset(&cpg, 0, sizeof(cpg));
  bpath_compact_workspace *volatile cws = NULL;
  char *volatile name_copy = NULL;

  PG_TRY();
  {
    cached_graph_slot *existing = find_cached_graph(graph_name);
    if (!existing && g_cache_count >= PG_BPATH_MAX_CACHED_GRAPHS) {
      ereport(ERROR,
              (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
               errmsg("pg_bpath: session graph cache full (max %d graphs); call bpath_graph_drop first",
                      PG_BPATH_MAX_CACHED_GRAPHS)));
    }

    load_compact_graph_from_sql(edges_sql, directed, &cpg);
    cws = bpath_compact_workspace_create();
    if (!cws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to allocate compact workspace")));
    }
    name_copy = strdup(graph_name);
    if (!name_copy) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: out of memory copying graph name")));
    }

    double elapsed_ms = now_ms() - t0;
    cached_graph_slot *target = existing;
    if (target) {
      free_cached_slot(target);
    } else {
      target = &g_cache[g_cache_count++];
    }
    memset(target, 0, sizeof(*target));
    target->name = name_copy;
    target->is_compact = true;
    target->cpg = cpg;
    target->cws = cws;
    target->load_ms = elapsed_ms;

    memset(&cpg, 0, sizeof(cpg));
    cws = NULL;
    name_copy = NULL;

    emit_graph_meta_row(fcinfo, target);
  }
  PG_CATCH();
  {
    free(name_copy);
    if (cws) {
      bpath_compact_workspace_destroy(cws);
    }
    pg_bpath_compact_graph_free(&cpg);
    PG_RE_THROW();
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_graph_load_xy);
Datum pg_bpath_graph_load_xy(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  char *edges_sql = text_to_cstring(PG_GETARG_TEXT_PP(1));
  bool directed = PG_GETARG_BOOL(2);

  double t0 = now_ms();
  pg_bpath_graph pg;
  memset(&pg, 0, sizeof(pg));
  pg_bpath_coords coords;
  memset(&coords, 0, sizeof(coords));
  bpath_workspace *volatile ws = NULL;
  char *volatile name_copy = NULL;

  PG_TRY();
  {
    cached_graph_slot *existing = find_cached_graph(graph_name);
    if (!existing && g_cache_count >= PG_BPATH_MAX_CACHED_GRAPHS) {
      ereport(ERROR,
              (errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
               errmsg("pg_bpath: session graph cache full (max %d graphs); call bpath_graph_drop first",
                      PG_BPATH_MAX_CACHED_GRAPHS)));
    }

    load_graph_xy_from_sql(edges_sql, directed, &pg, &coords);
    ws = bpath_workspace_create();
    if (!ws) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: failed to allocate workspace")));
    }
    name_copy = strdup(graph_name);
    if (!name_copy) {
      ereport(ERROR, (errcode(ERRCODE_OUT_OF_MEMORY),
                      errmsg("pg_bpath: out of memory copying graph name")));
    }

    double elapsed_ms = now_ms() - t0;
    cached_graph_slot *target = existing;
    if (target) {
      free_cached_slot(target);
    } else {
      target = &g_cache[g_cache_count++];
    }
    memset(target, 0, sizeof(*target));
    target->name = name_copy;
    target->is_compact = false;
    target->pg = pg;
    target->ws = ws;
    target->coords = coords;
    target->has_coords = (coords.n > 0);
    target->load_ms = elapsed_ms;

    memset(&pg, 0, sizeof(pg));
    memset(&coords, 0, sizeof(coords));
    ws = NULL;
    name_copy = NULL;

    emit_graph_meta_row(fcinfo, target);
  }
  PG_CATCH();
  {
    free(name_copy);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_coords_free(&coords);
    pg_bpath_graph_free(&pg);
    PG_RE_THROW();
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_graph_build_landmarks);
Datum pg_bpath_graph_build_landmarks(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int32 k_in = PG_GETARG_INT32(1);
  if (k_in <= 0 || k_in > 64) {
    ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                    errmsg("pg_bpath: landmark count k must be between 1 and 64")));
  }
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_graph_build_landmarks");

  double t0 = now_ms();
  ensure_bi_graph(slot);

  bpath_landmarks new_lm;
  memset(&new_lm, 0, sizeof(new_lm));
  if (slot->pg.g.n > 0) {
    node_t k = (node_t)k_in;
    if (k > slot->pg.g.n) {
      k = slot->pg.g.n;
    }
    bpath_status st = bpath_landmarks_build_ws(slot->ws, &slot->bi, k, &new_lm);
    if (st != BPATH_OK) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR),
                      errmsg("pg_bpath: landmark build failed: %s",
                             bpath_status_str(st))));
    }
    if (slot->has_lm) {
      bpath_landmarks_free(&slot->lm);
    }
    slot->lm = new_lm;
    slot->has_lm = true;
  }
  double elapsed_ms = now_ms() - t0;

  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[4];
  bool nulls[4] = {false, false, false, false};
  size_t lm_mem = slot->has_lm
                      ? ((size_t)slot->lm.n * (size_t)slot->lm.k * 2 *
                             sizeof(double) +
                         (size_t)slot->lm.k *
                             (sizeof(node_t) + 2 * sizeof(double)))
                      : 0;
  values[0] = CStringGetTextDatum(slot->name);
  values[1] = Int32GetDatum(slot->has_lm ? (int32)slot->lm.k : 0);
  values[2] = Int64GetDatum((int64)lm_mem);
  values[3] = Float8GetDatum(elapsed_ms);
  tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_graph_load_turns);
Datum pg_bpath_graph_load_turns(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0)) {
    ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                    errmsg("pg_bpath: graph_name cannot be NULL")));
  }
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  char *restrictions_sql =
      PG_ARGISNULL(1) ? NULL : text_to_cstring(PG_GETARG_TEXT_PP(1));
  double u_turn_penalty = PG_ARGISNULL(2) ? 0.0 : PG_GETARG_FLOAT8(2);

  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_graph_load_turns");

  double t0 = now_ms();
  bpath_turn_table new_tt;
  load_turns_from_sql(&slot->pg, restrictions_sql, u_turn_penalty, &new_tt);
  if (slot->has_turns) {
    bpath_turn_table_free(&slot->turns);
  }
  slot->turns = new_tt;
  slot->has_turns = true;
  double elapsed_ms = now_ms() - t0;

  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[3];
  bool nulls[3] = {false, false, false};
  values[0] = CStringGetTextDatum(slot->name);
  values[1] = Int64GetDatum((int64)slot->turns.len);
  values[2] = Float8GetDatum(elapsed_ms);
  tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_graph_load_profiles);
Datum pg_bpath_graph_load_profiles(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0)) {
    ereport(ERROR, (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                    errmsg("pg_bpath: graph_name cannot be NULL")));
  }
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  char *profiles_sql =
      PG_ARGISNULL(1) ? NULL : text_to_cstring(PG_GETARG_TEXT_PP(1));
  double period = PG_ARGISNULL(2) ? 86400.0 : PG_GETARG_FLOAT8(2);

  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_graph_load_profiles");

  double t0 = now_ms();
  pg_bpath_td_table new_td;
  load_profiles_from_sql(&slot->pg, profiles_sql, period, &new_td);
  if (slot->has_td) {
    pg_bpath_td_table_free(&slot->td);
  }
  slot->td = new_td;
  slot->has_td = true;
  double elapsed_ms = now_ms() - t0;

  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[4];
  bool nulls[4] = {false, false, false, false};
  values[0] = CStringGetTextDatum(slot->name);
  values[1] = Int64GetDatum((int64)slot->td.n_profiles);
  values[2] = Float8GetDatum(slot->td.period);
  values[3] = Float8GetDatum(elapsed_ms);
  tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_graph_drop);
Datum pg_bpath_graph_drop(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  for (size_t i = 0; i < g_cache_count; ++i) {
    if (strcmp(g_cache[i].name, graph_name) == 0) {
      free_cached_slot(&g_cache[i]);
      if (i + 1 < g_cache_count) {
        g_cache[i] = g_cache[g_cache_count - 1];
        memset(&g_cache[g_cache_count - 1], 0, sizeof(cached_graph_slot));
      }
      g_cache_count--;
      PG_RETURN_BOOL(true);
    }
  }
  PG_RETURN_BOOL(false);
}

PG_FUNCTION_INFO_V1(pg_bpath_graph_list);
Datum pg_bpath_graph_list(PG_FUNCTION_ARGS) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[6];
  bool nulls[6] = {false, false, false, false, false, false};

  for (size_t i = 0; i < g_cache_count; ++i) {
    cached_graph_slot *s = &g_cache[i];
    values[0] = CStringGetTextDatum(s->name);
    values[1] = Int64GetDatum(s->is_compact ? (int64)s->cpg.cg.n
                                            : (int64)s->pg.g.n);
    values[2] = Int64GetDatum(s->is_compact ? (int64)s->cpg.cg.m
                                            : (int64)s->pg.g.m);
    values[3] = BoolGetDatum(s->is_compact ? (s->cpg.directed != 0)
                                           : (s->pg.directed != 0));
    values[4] = Int64GetDatum((int64)slot_memory_bytes(s));
    values[5] = Float8GetDatum(s->load_ms);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
  return (Datum)0;
}

// -----------------------------------------------------------------------------
// Session-Cached Routing Queries (v0.1 + v0.2)
// -----------------------------------------------------------------------------

PG_FUNCTION_INFO_V1(pg_bpath_cached_dijkstra_p2p);
Datum pg_bpath_cached_dijkstra_p2p(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);

  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    int rc = 0;
    if (slot->is_compact) {
      uint32_t *pbuf = ensure_compact_path_buf(slot);
      rc = pg_bpath_run_compact_p2p(slot->cws, &slot->cpg, start_vid, end_vid,
                                    pbuf, &tmp_rows, &nrows, errbuf,
                                    sizeof(errbuf));
    } else if (slot->has_lm && slot->has_bi) {
      node_t *pbuf = ensure_path_buf(slot);
      rc = pg_bpath_run_alt(slot->ws, &slot->pg, &slot->bi, &slot->lm,
                            start_vid, end_vid, true, pbuf, &tmp_rows, &nrows,
                            errbuf, sizeof(errbuf));
    } else if (slot->has_bi) {
      node_t *pbuf = ensure_path_buf(slot);
      rc = pg_bpath_run_dijkstra_bidir(slot->ws, &slot->pg, &slot->bi,
                                       start_vid, end_vid, pbuf, &tmp_rows,
                                       &nrows, errbuf, sizeof(errbuf));
    } else {
      node_t *pbuf = ensure_path_buf(slot);
      rc = pg_bpath_run_dijkstra_p2p(slot->ws, &slot->pg, start_vid, end_vid,
                                     pbuf, &tmp_rows, &nrows, errbuf,
                                     sizeof(errbuf));
    }
    if (rc != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_dijkstra_1tm);
Datum pg_bpath_cached_dijkstra_1tm(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  ArrayType *end_arr = PG_GETARG_ARRAYTYPE_P(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_dijkstra(1-to-many)");

  int64_t *volatile end_vids = NULL;
  size_t n_ends = 0;
  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    end_vids = extract_int64_array(end_arr, &n_ends);
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_dijkstra_1tm(slot->ws, &slot->pg, start_vid, end_vids,
                                  n_ends, &tmp_rows, &nrows, errbuf,
                                  sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_1tm_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(end_vids);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_bidir_dijkstra);
Datum pg_bpath_cached_bidir_dijkstra(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_bidir_dijkstra");

  ensure_bi_graph(slot);
  node_t *pbuf = ensure_path_buf(slot);

  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_dijkstra_bidir(slot->ws, &slot->pg, &slot->bi, start_vid,
                                    end_vid, pbuf, &tmp_rows, &nrows, errbuf,
                                    sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_alt);
Datum pg_bpath_cached_alt(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  bool bidirectional = PG_GETARG_BOOL(3);
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_alt");

  if (!slot->has_lm) {
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_bpath: landmarks not built for graph \"%s\" (call bpath_graph_build_landmarks first)",
                    slot->name)));
  }
  if (bidirectional) {
    ensure_bi_graph(slot);
  }
  node_t *pbuf = ensure_path_buf(slot);

  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_alt(slot->ws, &slot->pg, slot->has_bi ? &slot->bi : NULL,
                         &slot->lm, start_vid, end_vid, bidirectional, pbuf,
                         &tmp_rows, &nrows, errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_astar);
Datum pg_bpath_cached_astar(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  char *heur_str = text_to_cstring(PG_GETARG_TEXT_PP(3));
  double factor = PG_GETARG_FLOAT8(4);
  pg_bpath_heur_mode hmode = parse_heuristic_mode(heur_str);

  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_astar");
  if (!slot->has_coords) {
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_bpath: graph \"%s\" has no vertex coordinates (load via bpath_graph_load_xy)",
                    slot->name)));
  }
  node_t *pbuf = ensure_path_buf(slot);

  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_astar(slot->ws, &slot->pg, &slot->coords, start_vid,
                           end_vid, hmode, factor, pbuf, &tmp_rows, &nrows,
                           errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_trsp);
Datum pg_bpath_cached_trsp(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_trsp");
  if (!slot->has_turns) {
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_bpath: no turn table loaded for graph \"%s\" (call bpath_graph_load_turns first)",
                    slot->name)));
  }
  node_t *pbuf = ensure_path_buf(slot);

  pg_bpath_path_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_path_row *tmp_rows = NULL;
    if (pg_bpath_run_trsp(slot->ws, &slot->pg, &slot->turns, start_vid, end_vid,
                          pbuf, &tmp_rows, &nrows, errbuf,
                          sizeof(errbuf)) != 0) {
      ereport(ERROR, (errcode(ERRCODE_INTERNAL_ERROR), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_td_dijkstra);
Datum pg_bpath_cached_td_dijkstra(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int64_t end_vid = PG_GETARG_INT64(2);
  double departure_time = PG_GETARG_FLOAT8(3);
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_td_dijkstra");
  if (!slot->has_td) {
    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("pg_bpath: no travel-time profiles loaded for graph \"%s\" (call bpath_graph_load_profiles first)",
                    slot->name)));
  }
  node_t *pbuf = ensure_path_buf(slot);

  pg_bpath_td_path_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_td_path_row *tmp_rows = NULL;
    if (pg_bpath_run_td_p2p(slot->ws, &slot->pg, &slot->td, start_vid, end_vid,
                            departure_time, pbuf, &tmp_rows, &nrows, errbuf,
                            sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_td_p2p_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_driving_distance_1);
Datum pg_bpath_cached_driving_distance_1(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  double distance = PG_GETARG_FLOAT8(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);

  pg_bpath_dd_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_dd_row *tmp_rows = NULL;
    int rc = 0;
    if (slot->is_compact) {
      bpath_compact_entry *ebuf = ensure_compact_entry_buf(slot);
      rc = pg_bpath_run_compact_driving_distance(
          slot->cws, &slot->cpg, &start_vid, 1, distance, ebuf, &tmp_rows,
          &nrows, errbuf, sizeof(errbuf));
    } else {
      bpath_entry *ebuf = ensure_entry_buf(slot);
      rc = pg_bpath_run_driving_distance(slot->ws, &slot->pg, &start_vid, 1,
                                         distance, 0, ebuf, &tmp_rows, &nrows,
                                         errbuf, sizeof(errbuf));
    }
    if (rc != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_dd_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_driving_distance_m);
Datum pg_bpath_cached_driving_distance_m(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  ArrayType *start_arr = PG_GETARG_ARRAYTYPE_P(1);
  double distance = PG_GETARG_FLOAT8(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);

  int64_t *volatile start_vids = NULL;
  size_t n_starts = 0;
  pg_bpath_dd_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    start_vids = extract_int64_array(start_arr, &n_starts);
    char errbuf[256] = {0};
    pg_bpath_dd_row *tmp_rows = NULL;
    int rc = 0;
    if (slot->is_compact) {
      bpath_compact_entry *ebuf = ensure_compact_entry_buf(slot);
      rc = pg_bpath_run_compact_driving_distance(
          slot->cws, &slot->cpg, start_vids, n_starts, distance, ebuf,
          &tmp_rows, &nrows, errbuf, sizeof(errbuf));
    } else {
      bpath_entry *ebuf = ensure_entry_buf(slot);
      rc = pg_bpath_run_driving_distance(slot->ws, &slot->pg, start_vids,
                                         n_starts, distance, 0, ebuf, &tmp_rows,
                                         &nrows, errbuf, sizeof(errbuf));
    }
    if (rc != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_dd_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(start_vids);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_knn);
Datum pg_bpath_cached_knn(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  int32 max_nodes_i = PG_GETARG_INT32(2);
  double max_cost = PG_ARGISNULL(3) ? (double)WEIGHT_MAX : PG_GETARG_FLOAT8(3);
  if (max_nodes_i <= 0) {
    ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                    errmsg("pg_bpath: max_nodes must be positive")));
  }
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_knn");
  bpath_entry *ebuf = ensure_entry_buf(slot);

  pg_bpath_dd_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    char errbuf[256] = {0};
    pg_bpath_dd_row *tmp_rows = NULL;
    if (pg_bpath_run_driving_distance(slot->ws, &slot->pg, &start_vid, 1,
                                      max_cost, (size_t)max_nodes_i, ebuf,
                                      &tmp_rows, &nrows, errbuf,
                                      sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_dd_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  { free(rows); }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_dijkstra_cost);
Datum pg_bpath_cached_dijkstra_cost(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(1) || PG_ARGISNULL(2)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  ArrayType *start_arr = PG_GETARG_ARRAYTYPE_P(1);
  ArrayType *end_arr = PG_GETARG_ARRAYTYPE_P(2);
  double max_cost = PG_ARGISNULL(3) ? (double)WEIGHT_MAX : PG_GETARG_FLOAT8(3);
  cached_graph_slot *slot = require_cached_graph(graph_name);
  require_full_graph(slot, "bpath_cached_dijkstra_cost");

  int64_t *volatile start_vids = NULL;
  int64_t *volatile end_vids = NULL;
  size_t n_starts = 0, n_ends = 0;
  pg_bpath_cost_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    start_vids = extract_int64_array(start_arr, &n_starts);
    end_vids = extract_int64_array(end_arr, &n_ends);
    char errbuf[256] = {0};
    pg_bpath_cost_row *tmp_rows = NULL;
    if (pg_bpath_run_cost_matrix(slot->ws, &slot->pg, start_vids, n_starts,
                                 end_vids, n_ends, max_cost,
                                 pg_check_interrupts_cb, &tmp_rows, &nrows,
                                 errbuf, sizeof(errbuf)) != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_cost_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(start_vids);
    free(end_vids);
  }
  PG_END_TRY();
  return (Datum)0;
}

PG_FUNCTION_INFO_V1(pg_bpath_cached_voronoi);
Datum pg_bpath_cached_voronoi(PG_FUNCTION_ARGS) {
  if (PG_ARGISNULL(0) || PG_ARGISNULL(1)) {
    InitMaterializedSRF(fcinfo, 0);
    return (Datum)0;
  }
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  ArrayType *seed_arr = PG_GETARG_ARRAYTYPE_P(1);
  double max_cost = PG_ARGISNULL(2) ? (double)WEIGHT_MAX : PG_GETARG_FLOAT8(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);

  int64_t *volatile seed_vids = NULL;
  size_t n_seeds = 0;
  pg_bpath_voronoi_row *volatile rows = NULL;
  size_t nrows = 0;
  PG_TRY();
  {
    seed_vids = extract_int64_array(seed_arr, &n_seeds);
    char errbuf[256] = {0};
    pg_bpath_voronoi_row *tmp_rows = NULL;
    int rc = 0;
    if (slot->is_compact) {
      bpath_compact_entry *ebuf = ensure_compact_entry_buf(slot);
      rc = pg_bpath_run_compact_voronoi(slot->cws, &slot->cpg, seed_vids,
                                        n_seeds, max_cost, ebuf, &tmp_rows,
                                        &nrows, errbuf, sizeof(errbuf));
    } else {
      bpath_entry *ebuf = ensure_entry_buf(slot);
      rc = pg_bpath_run_voronoi(slot->ws, &slot->pg, seed_vids, n_seeds,
                                max_cost, ebuf, &tmp_rows, &nrows, errbuf,
                                sizeof(errbuf));
    }
    if (rc != 0) {
      ereport(ERROR,
              (errcode(ERRCODE_INVALID_PARAMETER_VALUE), errmsg("%s", errbuf)));
    }
    rows = tmp_rows;
    emit_voronoi_rows(fcinfo, rows, nrows);
  }
  PG_FINALLY();
  {
    free(rows);
    free(seed_vids);
  }
  PG_END_TRY();
  return (Datum)0;
}
