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
#include <stdlib.h>
#include <string.h>
#include <time.h>

PG_MODULE_MAGIC;

#define PG_BPATH_VERSION_STR "0.1.0"
#define PG_BPATH_FETCH_BATCH 65536L
#define PG_BPATH_MAX_CACHED_GRAPHS 64

typedef struct {
  char *name; // allocated with strdup()
  pg_bpath_graph pg;
  bpath_workspace *ws;
  bpath_entry *entry_buf;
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
// Fast Datum extraction helpers (supporting INT2/INT4/INT8 and FLOAT4/FLOAT8/
// INT2/INT4/INT8/NUMERIC)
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

// Extract a PostgreSQL BIGINT[] array into a malloc'd int64_t array (skipping NULLs).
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
// Batched SPI edge loader -> pg_bpath_graph
// -----------------------------------------------------------------------------

static void load_graph_from_sql(const char *edges_sql, bool directed,
                                pg_bpath_graph *out_pg) {
  memset(out_pg, 0, sizeof(*out_pg));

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

        // Resolve by pgRouting canonical names first, fall back to positional 1..4/5.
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

    char errbuf[256];
    errbuf[0] = '\0';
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
// Session-level cached CSR graph table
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
  pg_bpath_graph_free(&slot->pg);
  if (slot->ws) {
    bpath_workspace_destroy(slot->ws);
  }
  free(slot->entry_buf);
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

// -----------------------------------------------------------------------------
// SQL Entry Points
// -----------------------------------------------------------------------------

PG_FUNCTION_INFO_V1(bpath_pg_version);
Datum bpath_pg_version(PG_FUNCTION_ARGS) {
  ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
  InitMaterializedSRF(fcinfo, 0);
  Datum values[4];
  bool nulls[4] = {false, false, false, false};

  values[0] = CStringGetTextDatum(PG_BPATH_VERSION_STR);
  values[1] = CStringGetTextDatum(
      "bpath (2-level bitmap Dial ring + IEEE-754 Base-16/Base-2 Radix Heap)");
  values[2] = Int32GetDatum((int32)(sizeof(node_t) * 8));
  values[3] = Int32GetDatum((int32)(sizeof(weight_t) * 8));
  tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  return (Datum)0;
}

// --- Stateless Dijkstra P2P ---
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

// --- Stateless Dijkstra 1-to-many ---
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
    if (pg_bpath_run_dijkstra_1tm(ws, &pg, start_vid, end_vids, n_ends, NULL,
                                  &tmp_rows, &nrows, errbuf, sizeof(errbuf)) != 0) {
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

// --- Stateless Driving Distance (Single Source) ---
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
    if (pg_bpath_run_driving_distance(ws, &pg, &start_vid, 1, distance, NULL,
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

// --- Stateless Driving Distance (Multi-Source) ---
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
                                      NULL, &tmp_rows, &nrows, errbuf,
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

// --- Stateless OD Cost Matrix ---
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
                                 n_ends, max_cost, NULL, pg_check_interrupts_cb,
                                 &tmp_rows, &nrows, errbuf, sizeof(errbuf)) != 0) {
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

// --- Stateless Multi-Source Voronoi ---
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
// Session-Cached Graph Management & Queries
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
  bpath_entry *volatile ebuf = NULL;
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
    if (pg.g.n > 0) {
      ebuf = (bpath_entry *)malloc((size_t)pg.g.n * sizeof(bpath_entry));
      if (!ebuf) {
        ereport(ERROR,
                (errcode(ERRCODE_OUT_OF_MEMORY),
                 errmsg("pg_bpath: failed to allocate entry buffer for cached graph")));
      }
      pg.mem_bytes += (size_t)pg.g.n * sizeof(bpath_entry);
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
    target->name = name_copy;
    target->pg = pg;
    target->ws = ws;
    target->entry_buf = ebuf;
    target->load_ms = elapsed_ms;

    // Transfer ownership so PG_CATCH does not double-free on post-store errors.
    memset(&pg, 0, sizeof(pg));
    ws = NULL;
    ebuf = NULL;
    name_copy = NULL;

    ReturnSetInfo *rsinfo = (ReturnSetInfo *)fcinfo->resultinfo;
    InitMaterializedSRF(fcinfo, 0);
    Datum values[6];
    bool nulls[6] = {false, false, false, false, false, false};
    values[0] = CStringGetTextDatum(target->name);
    values[1] = Int64GetDatum((int64)target->pg.g.n);
    values[2] = Int64GetDatum((int64)target->pg.g.m);
    values[3] = BoolGetDatum(target->pg.directed != 0);
    values[4] = Int64GetDatum((int64)target->pg.mem_bytes);
    values[5] = Float8GetDatum(target->load_ms);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
  PG_CATCH();
  {
    free(name_copy);
    free(ebuf);
    if (ws) {
      bpath_workspace_destroy(ws);
    }
    pg_bpath_graph_free(&pg);
    PG_RE_THROW();
  }
  PG_END_TRY();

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
    values[1] = Int64GetDatum((int64)s->pg.g.n);
    values[2] = Int64GetDatum((int64)s->pg.g.m);
    values[3] = BoolGetDatum(s->pg.directed != 0);
    values[4] = Int64GetDatum((int64)s->pg.mem_bytes);
    values[5] = Float8GetDatum(s->load_ms);
    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
  }
  return (Datum)0;
}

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
    if (pg_bpath_run_dijkstra_p2p(slot->ws, &slot->pg, start_vid, end_vid,
                                  slot->entry_buf, &tmp_rows, &nrows, errbuf,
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

PG_FUNCTION_INFO_V1(pg_bpath_cached_dijkstra_1tm);
Datum pg_bpath_cached_dijkstra_1tm(PG_FUNCTION_ARGS) {
  char *graph_name = text_to_cstring(PG_GETARG_TEXT_PP(0));
  int64_t start_vid = PG_GETARG_INT64(1);
  ArrayType *end_arr = PG_GETARG_ARRAYTYPE_P(2);
  cached_graph_slot *slot = require_cached_graph(graph_name);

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
                                  n_ends, slot->entry_buf, &tmp_rows, &nrows,
                                  errbuf, sizeof(errbuf)) != 0) {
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
    if (pg_bpath_run_driving_distance(slot->ws, &slot->pg, &start_vid, 1,
                                      distance, slot->entry_buf, &tmp_rows,
                                      &nrows, errbuf, sizeof(errbuf)) != 0) {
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
    if (pg_bpath_run_driving_distance(slot->ws, &slot->pg, start_vids, n_starts,
                                      distance, slot->entry_buf, &tmp_rows,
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
    free(start_vids);
  }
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
                                 end_vids, n_ends, max_cost, slot->entry_buf,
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
    if (pg_bpath_run_voronoi(slot->ws, &slot->pg, seed_vids, n_seeds, max_cost,
                             slot->entry_buf, &tmp_rows, &nrows, errbuf,
                             sizeof(errbuf)) != 0) {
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
