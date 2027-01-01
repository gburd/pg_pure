/*
 * pg_pure.c
 *		A PostgreSQL procedural language whose functions are written in
 *		Pure (https://agraef.github.io/pure-lang/), embedding libpure.
 *
 * The module backs two SQL languages that differ only in trust, each with its
 * own backend-local interpreter:
 *
 *	 pg_pure			 trusted; for roles granted USAGE. Its interpreter is
 *					 created with libpure's --safe mode and armed after the SPI
 *					 bridge and the allowlisted modules are set up, so a function
 *					 body cannot escape the language (no extern, inline C, eval,
 *					 evalcmd, native/off-allowlist using, or dangerous prelude
 *					 functions). DESIGN.md section 9.
 *	 pg_pureu	 untrusted; superuser only. Its interpreter is unrestricted, so
 *					 Pure code may call any C function through extern -- the
 *					 plperlu analogue.
 *
 * A function body is a single Pure expression over the SQL argument names.
 * It is compiled once per backend as
 *		__pg_pure_<oid> a b = (<body>);
 * cached per (oid, xmin, tid), and every call is a pure_appxv of the cached
 * closure. The parentheses around <body> keep a stray ';' in the body from
 * leaking a global definition into the interpreter.
 *
 * Everything pg_pure adds to Pure lives in the "sql" namespace: sql::query,
 * sql::exec, sql::notice, sql::warning, sql::null, sql::error.
 *
 * The Pure/PostgreSQL boundary rules (DESIGN.md section 4) are correctness
 * invariants: no PostgreSQL ERROR may longjmp through Pure frames (SPI runs
 * under PG_TRY in an internal subtransaction and turns a SQL error into the
 * Pure exception sql::error), and no Pure exception may escape into
 * PostgreSQL (the x-variants hand the exception back and the handler turns it
 * into ereport after Pure has returned).
 */
#include "postgres.h"

#include <ctype.h>
#include <math.h>

#include "access/htup_details.h"
#include "access/xact.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/trigger.h"
#include "executor/spi.h"
#include "executor/execExpr.h"
#include "common/shortest_dec.h"
#include "fmgr.h"
#include "funcapi.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "parser/parse_coerce.h"
#include "storage/ipc.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/hsearch.h"
#include "utils/numeric.h"
#include "utils/portal.h"
#include "utils/resowner.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"

/*
 * max_stack_depth moved from tcop/tcopprot.h (PG <= 17) to miscadmin.h (PG
 * 18). Include tcopprot.h unconditionally; on 18 it is harmless.
 */
#include "tcop/tcopprot.h"

#include <pure/runtime.h>

PG_MODULE_MAGIC;

PG_FUNCTION_INFO_V1(pg_pure_call_handler);
PG_FUNCTION_INFO_V1(pg_pure_inline_handler);
PG_FUNCTION_INFO_V1(pg_pure_validator);
PG_FUNCTION_INFO_V1(pg_pureu_call_handler);
PG_FUNCTION_INFO_V1(pg_pureu_inline_handler);
PG_FUNCTION_INFO_V1(pg_pureu_validator);

void		_PG_init(void);

/* GUC: modules every interpreter loads. */
static char *pg_pure_using = NULL;

/*
 * Two interpreters per backend (backends are processes): an unrestricted one
 * for pg_pureu, and a sandboxed (--safe, armed) one for the trusted pg_pure.
 * They must not be shared: once armed, the safe interpreter refuses the
 * externs the untrusted setup needs. Each is created on first use of its
 * language, or inherited from the postmaster when pg_pure is preloaded.
 * Each has its own symbol table, so the numbers of pg_pure's symbols are kept
 * with it.
 */
typedef struct Interp
{
	pure_interp *ip;
	int32_t		sym_null;		/* sql::null */
	int32_t		sym_error;		/* sql::error */
} Interp;

static Interp interps[2];		/* untrusted, trusted */

typedef struct CachedFunc
{
	MemoryContext cxt;			/* holds this struct and domain_extra */
	Oid			fn_oid;
	TransactionId fn_xmin;
	ItemPointerData fn_tid;
	char		name[64];		/* the Pure function's name, never reused */
	pure_expr  *fun;			/* the compiled closure, pure_new'd */
	pure_interp *ip;			/* the interpreter it was compiled in */
	int			use_count;		/* calls of it now on the stack */
	bool		stale;			/* replaced; free it when use_count drops to 0 */
	int			nargs;
	Oid			argtypes[FUNC_MAX_ARGS];
	Oid			rettype;
	bool		retset;			/* RETURNS SETOF: the body yields a list */
	void	   *domain_extra;	/* cached domain constraints, if rettype is one */
	struct CachedFunc *next;
} CachedFunc;

static CachedFunc *func_cache = NULL;
static uint64 last_function_id = 0;

/*
 * State of the pg_pure call now running. SQL run by a body can call pg_pure
 * again, in either language, so enter_call() saves all of this and
 * leave_call() puts it back, on an ERROR exit too. Without that, a trusted
 * body would resume in the untrusted interpreter its query switched to.
 */
typedef struct CallState
{
	bool		active;			/* a call is on the stack */
	bool		running;		/* see let_pure_run() */
	bool		cancelled;		/* SQL the body ran was cancelled */
	pure_interp *ip;			/* the interpreter to switch back to */
	Interp	   *interp;			/* the one this call runs in */
	uint64		id;				/* names the SPI session, or 0 if none is open */
	CachedFunc *func;			/* the function being run, if any */
	pure_expr  *result;			/* what it returned, freed when the call ends */
	ErrorData  *pg_error;		/* last SQL error handed to Pure */
} CallState;

static CallState current = {0};
static uint64 last_call_id = 0;

/*
 * A cursor-backed stream is valid only within the call that opened it, so each
 * records that call's id. The Portal is always looked up by name, never held.
 */
#define PG_PURE_MAX_STREAMS		64
#define PG_PURE_STREAM_BATCH	64

typedef struct StreamState
{
	uint64		call_id;		/* the call that opened it, or 0 if free */
	char		portal[64];
	bool		done;			/* the cursor reached its end */
	bool		broken;			/* a fetch failed, so rows were skipped */
} StreamState;

static StreamState streams[PG_PURE_MAX_STREAMS];

static pure_expr *datum_to_pure(Datum d, bool isnull, Oid type);
static bool pure_to_datum(pure_expr *x, Oid type, Datum *d, bool *isnull, bool *overflow);
static void free_function(CachedFunc *cf);

/* --- cooperative cancel ------------------------------------------------ */

static int
interrupt_hook(void)
{
	/* Read-only check of PostgreSQL's flags; no ereport from inside Pure. */
	return current.running &&
		(current.cancelled || QueryCancelPending || ProcDiePending ||
		 TransactionTimeoutPending) ? 2 : 0;
}

static void
pg_pure_exit(int code, Datum arg)
{
	/* A FATAL error inside SQL called from Pure leaves Pure code running. */
	if (current.active)
		return;
	for (int i = 0; i < 2; i++)
		if (interps[i].ip)
		{
			current.interp = &interps[i];	/* for finalizers that call sql:: */
			pure_delete_interp(interps[i].ip);
			interps[i].ip = NULL;
		}
}

/* --- call state -------------------------------------------------------- */

/*
 * Pure raises a cancel and a stack overflow as exceptions, which unwind to the
 * nearest Pure handler. That is safe only while no PostgreSQL frame with
 * cleanup to do, such as a PG_TRY block, lies in between. So both are on only
 * while Pure code runs directly, and off while PostgreSQL code, which checks
 * for itself, runs below it. The stack limit counts from PostgreSQL's own stack
 * base and leaves a quarter of max_stack_depth to SQL at the deepest point.
 */
static void
let_pure_run(bool on)
{
	pg_stack_base_t base = set_stack_base();

	restore_stack_base(base);
	current.running = on;
	pure_set_stack_limit(base, on ? (size_t) max_stack_depth * 1024 / 4 * 3 : INT_MAX);
}

/* Apply a Pure function. On failure returns NULL and sets *exc. */
static pure_expr *
call_pure(pure_expr *fun, int nargs, pure_expr **args, pure_expr **exc)
{
	pure_expr  *res;

	let_pure_run(true);
	res = pure_appxv(fun, nargs, args, exc);
	let_pure_run(false);
	return res;
}

/* Evaluate Pure source. lasterr() is empty afterwards unless it failed. */
static pure_expr *
eval_pure(const char *source)
{
	pure_expr  *res;

	clear_lasterr();
	let_pure_run(true);
	res = pure_eval(source);
	let_pure_run(false);
	return res;
}

static void
enter_call(CallState *save)
{
	*save = current;
	save->ip = pure_current_interp();
	memset(&current, 0, sizeof current);
	current.active = true;
}

/*
 * Undo enter_call(). Runs on success and on ERROR, so it must not ereport. On
 * ERROR the transaction abort has dropped or will drop this call's portals,
 * so only the stream slots need freeing.
 */
static void
leave_call(const CallState *save)
{
	for (int i = 0; i < PG_PURE_MAX_STREAMS; i++)
		if (current.id != 0 && streams[i].call_id == current.id)
			streams[i].call_id = 0;
	/* Freeing a value can run a Pure finalizer, which must not run SQL now. */
	current.id = 0;
	if (current.result)
	{
		let_pure_run(true);
		pure_free(current.result);
		let_pure_run(false);
	}
	if (current.func && --current.func->use_count == 0 && current.func->stale)
		free_function(current.func);
	if (current.pg_error)
		FreeErrorData(current.pg_error);

	current = *save;
	if (save->ip)
		pure_switch_interp(save->ip);
	let_pure_run(current.running);
}

static void
connect_spi(void)
{
	int			rc = SPI_connect();

	if (rc != SPI_OK_CONNECT)
		elog(ERROR, "SPI_connect failed: %s", SPI_result_code_string(rc));
	current.id = ++last_call_id;
}

/* Close this call's cursors, then SPI. A stream forced later finds no call. */
static void
disconnect_spi(void)
{
	for (int i = 0; i < PG_PURE_MAX_STREAMS; i++)
	{
		if (streams[i].call_id == current.id)
		{
			Portal		p = SPI_cursor_find(streams[i].portal);

			if (PortalIsValid(p))
				SPI_cursor_close(p);
			streams[i].call_id = 0;
		}
	}
	current.id = 0;
	SPI_finish();
}

/* --- text -------------------------------------------------------------- */

/* Pure strings are UTF-8, whatever the database encoding. Both may ereport. */
static char *
to_utf8(const char *s)
{
	return pg_server_to_any(s, strlen(s), PG_UTF8);
}

static char *
from_utf8(const char *s)
{
	return pg_any_to_server(s, strlen(s), PG_UTF8);
}

/* A value as Pure prints it, cut short, for an error message. */
static char *
show(pure_expr *x)
{
	pure_expr  *exc = NULL;
	pure_expr  *text = call_pure(pure_symbol(pure_sym("str")), 1, &x, &exc);
	const char *utf8;
	char	   *s = pstrdup("?");

	if (text && pure_is_string(text, &utf8))
	{
		int			len;

		s = from_utf8(utf8);
		len = strlen(s);
		if (len > 1000)
			s = psprintf("%.*s...", pg_mbcliplen(s, len, 1000), s);
		else
			s = pstrdup(s);
	}
	if (text)
		pure_freenew(text);
	if (exc)
		pure_freenew(exc);
	return s;
}

/* --- errors ------------------------------------------------------------ */

/*
 * An SQL error message as Pure code sees it. Converting its encoding could
 * fail, and this runs where nothing may, so outside a UTF-8 database any other
 * than ASCII characters become question marks.
 */
static char
message_char(char c)
{
	return IS_HIGHBIT_SET(c) && GetDatabaseEncoding() != PG_UTF8 ? '?' : c;
}

static bool
same_message(const char *pure, const char *pg)
{
	while (*pg && *pure == message_char(*pg))
		pure++, pg++;
	return *pure == '\0' && *pg == '\0';
}


/*
 * Is exc the Pure exception run_sql() threw for the saved SQL error? A body
 * may catch that one and later throw an sql::error of its own, which must not
 * be reported as the first.
 */
static bool
is_saved_sql_error(pure_expr *exc)
{
	pure_expr  *f1,
			   *f2,
			   *state,
			   *msg;
	const char *s,
			   *m;
	int32_t		sym;

	/* sql::error state msg is the nested application ((sql::error st) msg). */
	return exc && current.pg_error &&
		pure_is_app(exc, &f1, &msg) && pure_is_app(f1, &f2, &state) &&
		pure_is_symbol(f2, &sym) && sym == current.interp->sym_error &&
		pure_is_string(state, &s) && pure_is_string(msg, &m) &&
		strcmp(s, unpack_sql_state(current.pg_error->sqlerrcode)) == 0 &&
		same_message(m, current.pg_error->message ? current.pg_error->message : "");
}

/*
 * Turn a failed Pure evaluation into a PostgreSQL ERROR. Does not return. Any
 * open SPI connection is left to the transaction abort.
 */
static void
report_pure_failure(const char *lang, const char *what, pure_expr *exc)
{
	char	   *msg;

	/*
	 * An uncaught SQL error keeps its SQLSTATE, detail and context. A cancelled
	 * body ends with that error even if it caught it.
	 */
	if (current.cancelled || is_saved_sql_error(exc))
	{
		if (exc)
			pure_freenew(exc);	/* x-variants return it unreferenced */
		ReThrowError(current.pg_error);
	}
	/* Cancel/terminate: let PostgreSQL raise its own error. */
	CHECK_FOR_INTERRUPTS();
	if (exc)
	{
		pure_new(exc);
		msg = show(exc);
		pure_free(exc);
	}
	else
		msg = pstrdup("failed match");
	ereport(ERROR,
			(errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
			 errmsg("%s: %s: %s", lang, what, msg)));
}

/*
 * Throw sql::error state msg to the running Pure code. This unwinds Pure's
 * frames, not PostgreSQL's, so no PG_TRY block may be open. Does not return.
 */
static void
throw_sql_error(const char *sqlstate, const char *msg)
{
	pure_expr  *e = pure_symbol(current.interp->sym_error);
	char	   *m = strdup(msg);

	for (char *c = m; c && *c; c++)
		*c = message_char(*c);
	e = pure_app(e, pure_string_dup(sqlstate));
	e = pure_app(e, pure_string(m ? m : strdup("")));
	pure_throw(e);
	pg_unreachable();
}

/* Run a function's compiled body. Raises an ERROR if it fails. */
static pure_expr *
run_body(const char *lang, const char *what, pure_expr *fun, int nargs, pure_expr **args)
{
	pure_expr  *exc = NULL;
	pure_expr  *res = call_pure(fun, nargs, args, &exc);

	if (res && current.cancelled)
	{
		pure_freenew(res);
		res = NULL;
	}
	if (!res)
		report_pure_failure(lang, what, exc);
	return res;
}

static bool
is_sql_null(pure_expr *x)
{
	int32_t		sym;

	return pure_is_symbol(x, &sym) && sym == current.interp->sym_null;
}

/* --- SPI plan cache ---------------------------------------------------- */

/*
 * A repeated query (the same text and the same inferred parameter types,
 * e.g. a sql::query called in a loop) is planned once and the saved plan is
 * reused. SPI_keepplan moves the plan into CacheMemoryContext, so it outlives
 * the per-call SPI_connect/SPI_finish and the internal subtransaction each
 * query runs in. PostgreSQL's plan cache revalidates a saved plan on its own
 * when search_path, the current role, or a referenced object changes, so the
 * cache key is only the query text and the parameter type Oids: the same text
 * with int parameters and with double parameters needs, and gets, different
 * plans.
 */
#define PG_PURE_PLAN_CACHE_MAX	128

typedef struct PlanCacheEntry
{
	char		key[NAMEDATALEN * 4];	/* argcount:oids:sql */
	SPIPlanPtr	plan;
	int			users;			/* executions in progress; do not evict */
	uint64		last_used;
} PlanCacheEntry;

static HTAB *plan_cache = NULL;
static uint64 plan_cache_clock = 0;

/*
 * Build the cache key for a query: the parameter count, the parameter type
 * Oids, then the SQL text. Including the Oids keeps differently-typed uses of
 * the same text in separate entries, which is a correctness requirement, not
 * an optimization. Returns false if the key would not fit the fixed buffer
 * (a very long query); the caller then skips the cache.
 */
static bool
plan_cache_key(char *buf, size_t buflen, const char *sql, int nargs,
			   const Oid *argtypes)
{
	StringInfoData k;
	bool		fits;

	initStringInfo(&k);
	appendStringInfo(&k, "%d:", nargs);
	for (int i = 0; i < nargs; i++)
		appendStringInfo(&k, "%u,", argtypes[i]);
	appendStringInfoChar(&k, ':');
	appendStringInfoString(&k, sql);
	fits = (k.len < (int) buflen);
	if (fits)
		memcpy(buf, k.data, k.len + 1);
	pfree(k.data);
	return fits;
}

/*
 * Make room in a full cache by dropping the least recently used plan that is
 * not running. A query can call a function that fills the cache, so the plan
 * of an outer query may well be the oldest one. Returns false if all are
 * running.
 */
static bool
evict_plan(void)
{
	HASH_SEQ_STATUS seq;
	PlanCacheEntry *e;
	PlanCacheEntry *victim = NULL;
	SPIPlanPtr	plan;

	hash_seq_init(&seq, plan_cache);
	while ((e = hash_seq_search(&seq)) != NULL)
		if (e->users == 0 && (!victim || e->last_used < victim->last_used))
			victim = e;
	if (!victim)
		return false;
	plan = victim->plan;
	hash_search(plan_cache, victim->key, HASH_REMOVE, NULL);
	SPI_freeplan(plan);
	return true;
}

/*
 * Return the cache entry for (sql, argtypes), planning the query on a miss,
 * or NULL if it cannot be cached. The caller must count itself in
 * entry->users while the plan runs. Must run with SPI connected.
 */
static PlanCacheEntry *
cached_plan(const char *sql, int nargs, Oid *argtypes)
{
	char		key[NAMEDATALEN * 4];
	PlanCacheEntry *entry;
	SPIPlanPtr	plan;

	if (!plan_cache_key(key, sizeof key, sql, nargs, argtypes))
		return NULL;

	if (plan_cache == NULL)
	{
		HASHCTL		ctl;

		memset(&ctl, 0, sizeof ctl);
		ctl.keysize = sizeof ((PlanCacheEntry *) 0)->key;
		ctl.entrysize = sizeof(PlanCacheEntry);
		ctl.hcxt = TopMemoryContext;
		plan_cache = hash_create("pg_pure SPI plans", 32, &ctl,
								 HASH_ELEM | HASH_STRINGS | HASH_CONTEXT);
	}

	entry = hash_search(plan_cache, key, HASH_FIND, NULL);
	if (entry == NULL)
	{
		if (hash_get_num_entries(plan_cache) >= PG_PURE_PLAN_CACHE_MAX &&
			!evict_plan())
			return NULL;
		plan = SPI_prepare(sql, nargs, argtypes);
		if (plan == NULL || SPI_keepplan(plan) != 0)
			return NULL;
		entry = hash_search(plan_cache, key, HASH_ENTER, NULL);
		entry->plan = plan;
		entry->users = 0;
	}
	entry->last_used = ++plan_cache_clock;
	return entry;
}

/* --- SQL called from Pure ---------------------------------------------- */

/* The parameters of one query, as SPI wants them. */
typedef struct QueryParams
{
	int			n;
	Oid		   *types;
	Datum	   *values;
	char	   *nulls;
} QueryParams;

/*
 * Convert Pure values used as query parameters, inferring each SQL type from
 * the value's shape: sql::null (NULL), machine int (INT8), double (FLOAT8),
 * string (TEXT) or bigint (NUMERIC). A parameter reaches the server as a
 * Datum, never spliced into the SQL text, so it cannot inject SQL.
 */
static void
convert_params(QueryParams *p, pure_expr **elems, int n)
{
	p->n = n;
	p->types = palloc(sizeof(Oid) * (n ? n : 1));
	p->values = palloc0(sizeof(Datum) * (n ? n : 1));
	p->nulls = palloc(n ? n : 1);
	for (int i = 0; i < n; i++)
	{
		pure_expr  *x = elems[i];
		double		f;
		const char *s;
		bool		isnull,
					overflow;

		p->nulls[i] = ' ';
		if (is_sql_null(x))
		{
			p->types[i] = TEXTOID;
			p->nulls[i] = 'n';
			continue;
		}
		if (pure_is_string(x, &s))
			p->types[i] = TEXTOID;
		else if (pure_is_double(x, &f))
			p->types[i] = FLOAT8OID;
		else if (pure_is_int(x, NULL))
			p->types[i] = INT8OID;
		else if (pure_is_mpz(x, NULL))
			p->types[i] = NUMERICOID;
		else
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("unsupported pg_pure query parameter"),
					 errdetail("A parameter must be an int, a double, a string, a bigint, or sql::null.")));
		if (!pure_to_datum(x, p->types[i], &p->values[i], &isnull, &overflow))
			ereport(ERROR,
					(errcode(overflow ? ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE
							 : ERRCODE_DATATYPE_MISMATCH),
					 errmsg("pg_pure query parameter does not fit its inferred type")));
	}
}

/*
 * Convert SPI_tuptable to a Pure list and free it: a one-column row is the
 * bare value, a multi-column row a tuple. A statement that returns no rows at
 * all (an INSERT without RETURNING) has no tuptable and yields []. Works in
 * cxt, since SPI leaves its own, longer-lived context current.
 */
static pure_expr *
take_rows(MemoryContext cxt)
{
	SPITupleTable *tt = SPI_tuptable;
	MemoryContext oldcxt;
	MemoryContext rowcxt;
	pure_expr **rows;
	pure_expr **cols;
	pure_expr  *result;
	int			nc;

	if (tt == NULL)
		return pure_listv(0, NULL);
	nc = tt->tupdesc->natts;
	rows = MemoryContextAllocHuge(cxt, sizeof(pure_expr *) * (tt->numvals + 1));
	cols = MemoryContextAlloc(cxt, sizeof(pure_expr *) * (nc ? nc : 1));
	rowcxt = AllocSetContextCreate(cxt, "pg_pure row", ALLOCSET_SMALL_SIZES);
	oldcxt = MemoryContextSwitchTo(rowcxt);
	for (uint64 i = 0; i < tt->numvals; i++)
	{
		CHECK_FOR_INTERRUPTS();
		for (int c = 0; c < nc; c++)
		{
			bool		isnull;
			Datum		d = SPI_getbinval(tt->vals[i], tt->tupdesc, c + 1, &isnull);

			cols[c] = datum_to_pure(d, isnull, TupleDescAttr(tt->tupdesc, c)->atttypid);
		}
		rows[i] = nc == 1 ? cols[0] : pure_tuplev(nc, cols);
		MemoryContextReset(rowcxt);
	}
	MemoryContextSwitchTo(oldcxt);
	result = pure_listv(tt->numvals, rows);
	SPI_freetuptable(tt);
	return result;
}

/* What run_sql() is to do. */
typedef enum SqlOp
{
	SQL_QUERY,					/* run it, return the rows */
	SQL_EXEC,					/* run it, return the row count */
	SQL_OPEN,					/* open a cursor, return its stream slot */
	SQL_FETCH,					/* fetch the next batch from stream slot */
	SQL_NOTICE,					/* send sql as a NOTICE */
	SQL_WARNING					/* send sql as a WARNING */
} SqlOp;

/* The part of run_sql() that may ereport. Sets *used to a plan it runs. */
static pure_expr *
do_sql(SqlOp op, const char *sql, pure_expr **elems, int nelems, int slot,
	   PlanCacheEntry *volatile *used)
{
	QueryParams p;
	SPIPlanPtr	plan = NULL;
	MemoryContext cxt = CurrentMemoryContext;
	Portal		portal;
	pure_expr  *result;
	int			rc;

	if (op == SQL_NOTICE || op == SQL_WARNING)
	{
		ereport(op == SQL_NOTICE ? NOTICE : WARNING, errmsg_internal("%s", sql));
		return pure_tuplel(0);
	}
	if (op == SQL_FETCH)
	{
		portal = SPI_cursor_find(streams[slot].portal);
		if (!PortalIsValid(portal))
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_CURSOR_STATE),
					 errmsg("pg_pure stream: the cursor is no longer open")));
		if (streams[slot].broken)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_CURSOR_STATE),
					 errmsg("pg_pure stream: an earlier fetch failed")));
		streams[slot].broken = true;
		SPI_cursor_fetch(portal, true, PG_PURE_STREAM_BATCH);
		streams[slot].done = SPI_processed < PG_PURE_STREAM_BATCH;
		result = take_rows(cxt);
		streams[slot].broken = false;
		return result;
	}

	/* Without parameters the text may hold several statements; do not cache. */
	convert_params(&p, elems, nelems);
	if (p.n > 0 || op == SQL_OPEN)
	{
		PlanCacheEntry *entry = cached_plan(sql, p.n, p.types);

		if (entry)
		{
			entry->users++;
			*used = entry;
			plan = entry->plan;
		}
	}
	if (op == SQL_OPEN)
	{
		if (plan == NULL)
			plan = SPI_prepare(sql, p.n, p.types);
		if (plan == NULL)
			elog(ERROR, "SPI_prepare failed: %s", SPI_result_code_string(SPI_result));
		portal = SPI_cursor_open(NULL, plan, p.values, p.nulls, false);
		if (portal == NULL)
			elog(ERROR, "SPI_cursor_open failed: %s", SPI_result_code_string(SPI_result));
		/* Planning may have run a function that opened streams of its own. */
		for (slot = 0; slot < PG_PURE_MAX_STREAMS; slot++)
			if (streams[slot].call_id == 0)
				break;
		if (slot == PG_PURE_MAX_STREAMS)
			ereport(ERROR,
					(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
					 errmsg("too many open pg_pure streams")));
		strlcpy(streams[slot].portal, portal->name, sizeof streams[slot].portal);
		streams[slot].call_id = current.id;
		streams[slot].done = false;
		streams[slot].broken = false;
		return pure_int(slot);
	}
	if (plan)
		rc = SPI_execute_plan(plan, p.values, p.nulls, false, 0);
	else if (p.n > 0)
		rc = SPI_execute_with_args(sql, p.n, p.types, p.values, p.nulls, false, 0);
	else
		rc = SPI_execute(sql, false, 0);
	if (rc < 0)
		elog(ERROR, "SPI_execute failed: %s", SPI_result_code_string(rc));
	if (op == SQL_QUERY)
		return take_rows(cxt);
	if (SPI_tuptable)
		SPI_freetuptable(SPI_tuptable);
	return pure_int64((int64_t) SPI_processed);
}

/*
 * Every call from Pure into PostgreSQL that can fail goes through here. It
 * runs in an internal subtransaction, as in PL/Python, so that if Pure code
 * catches the error and carries on, the locks, pins and memory the failed
 * command held are gone. A cursor opened here survives: releasing the
 * subtransaction hands its portals to the parent.
 *
 * An error becomes the Pure exception sql::error "SQLSTATE" "message", thrown
 * only after all PostgreSQL cleanup is done. If nothing catches it,
 * report_pure_failure() re-raises the original. text and params are Pure
 * values rather than C strings because the caller's frame keeps those alive
 * while the SQL runs other Pure code.
 */
static pure_expr *
run_sql(SqlOp op, pure_expr *text, pure_expr *params, int slot)
{
	pure_expr  *volatile result = NULL;
	PlanCacheEntry *volatile used = NULL;
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	MemoryContext volatile tmpcxt = NULL;
	int			level = GetCurrentTransactionNestLevel();
	const char *sql = "";
	pure_expr **elems = NULL;
	size_t		n = 0;

	if (current.id == 0)
		throw_sql_error("55000", "pg_pure: no SQL can run outside a function call");
	if (current.cancelled)
		throw_sql_error("57014", "pg_pure: the statement was cancelled");
	if (text && !pure_is_string(text, &sql))
		throw_sql_error("42804", "pg_pure: an SQL statement or message must be a string");
	if (params && !pure_is_listv(params, &n, &elems))
		throw_sql_error("42804", "pg_pure query parameters must be a list");

	let_pure_run(false);
	PG_TRY();
	{
		tmpcxt = AllocSetContextCreate(oldcxt, "pg_pure SQL", ALLOCSET_SMALL_SIZES);
		BeginInternalSubTransaction(NULL);
		MemoryContextSwitchTo(tmpcxt);
		result = do_sql(op, from_utf8(sql), elems, (int) n, slot, &used);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		/* CopyErrorData must not run in ErrorContext. */
		MemoryContextSwitchTo(TopMemoryContext);
		edata = CopyErrorData();
		FlushErrorState();
		if (GetCurrentTransactionNestLevel() > level)
			RollbackAndReleaseCurrentSubTransaction();
		if (current.pg_error)
			FreeErrorData(current.pg_error);
		current.pg_error = edata;
		current.cancelled = edata->sqlerrcode == ERRCODE_QUERY_CANCELED;
		if (result)
			pure_freenew(result);
		result = NULL;
	}
	PG_END_TRY();
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;
	if (tmpcxt)
		MemoryContextDelete(tmpcxt);
	if (used)
		used->users--;
	free(elems);
	let_pure_run(true);

	if (!result)
		throw_sql_error(unpack_sql_state(current.pg_error->sqlerrcode),
						current.pg_error->message ? current.pg_error->message : "");
	return result;
}

PGDLLEXPORT pure_expr *pg_pure_spi_query(pure_expr *sql, pure_expr *params);
PGDLLEXPORT pure_expr *pg_pure_spi_exec(pure_expr *sql, pure_expr *params);
PGDLLEXPORT pure_expr *pg_pure_spi_stream_open(pure_expr *sql, pure_expr *params);
PGDLLEXPORT pure_expr *pg_pure_spi_stream_fetch(int32_t slot);
PGDLLEXPORT pure_expr *pg_pure_notice(pure_expr *msg);
PGDLLEXPORT pure_expr *pg_pure_warning(pure_expr *msg);

pure_expr *
pg_pure_spi_query(pure_expr *sql, pure_expr *params)
{
	return run_sql(SQL_QUERY, sql, params, 0);
}

pure_expr *
pg_pure_spi_exec(pure_expr *sql, pure_expr *params)
{
	return run_sql(SQL_EXEC, sql, params, 0);
}

pure_expr *
pg_pure_notice(pure_expr *msg)
{
	return run_sql(SQL_NOTICE, msg, NULL, 0);
}

pure_expr *
pg_pure_warning(pure_expr *msg)
{
	return run_sql(SQL_WARNING, msg, NULL, 0);
}

/*
 * Open the cursor behind sql::stream and return its slot, which the lazy Pure
 * wrapper (see sql_prelude) passes to pg_pure_spi_stream_fetch.
 */
pure_expr *
pg_pure_spi_stream_open(pure_expr *sql, pure_expr *params)
{
	return run_sql(SQL_OPEN, sql, params, 0);
}

/* Return the next batch of a stream as a Pure list, or [] at the end. */
pure_expr *
pg_pure_spi_stream_fetch(int32_t slot)
{
	if (slot < 0 || slot >= PG_PURE_MAX_STREAMS || current.id == 0 ||
		streams[slot].call_id != current.id)
		throw_sql_error("55000",
						"pg_pure stream used outside the function call that opened it");
	if (streams[slot].done)
		return pure_listv(0, NULL);
	return run_sql(SQL_FETCH, NULL, NULL, slot);
}

/* --- type mapping ------------------------------------------------------ */

/* The most fractional digits a numeric can store; not in a public header. */
#define PG_PURE_NUMERIC_MAX_SCALE	16383

/*
 * Values are converted with libpure's constructors only, never pure_eval():
 * when no evaluation is running, pure_eval() frees every value not yet
 * referenced, including the arguments already built for the coming call.
 */

static bool
type_supported(Oid t)
{
	/* A domain is supported exactly when its base type is. */
	t = getBaseType(t);
	switch (t)
	{
		case INT2OID:
		case INT4OID:
		case INT8OID:
		case FLOAT4OID:
		case FLOAT8OID:
		case BOOLOID:
		case TEXTOID:
		case VARCHAROID:
		case NUMERICOID:
		case FLOAT8ARRAYOID:
		case BYTEAOID:
			return true;
		default:
			return false;
	}
}

/*
 * numeric -> Pure. An integral numeric becomes a Pure bigint (exact); a
 * fractional one becomes an exact rational num % den in lowest terms, as the
 * math module writes it. NaN and +/-Infinity have no rational form and become
 * doubles. Nothing is rounded.
 */
static pure_expr *
numeric_to_pure(Datum d)
{
	Numeric		n = DatumGetNumeric(d);
	char	   *s;
	char	   *dot;
	mpz_t		num,
				den,
				gcd;
	pure_expr  *x;

	if (numeric_is_nan(n) || numeric_is_inf(n))
		return pure_double(DatumGetFloat8(DirectFunctionCall1(numeric_float8, d)));

	/* Read the digits as an integer over a power of ten. */
	s = DatumGetCString(DirectFunctionCall1(numeric_out, d));
	dot = strchr(s, '.');
	mpz_init(den);
	mpz_ui_pow_ui(den, 10, dot ? strlen(dot + 1) : 0);
	if (dot)
		memmove(dot, dot + 1, strlen(dot));
	if (mpz_init_set_str(num, s, 10) != 0)
		elog(ERROR, "could not parse numeric \"%s\"", s);
	pfree(s);

	mpz_init(gcd);
	mpz_gcd(gcd, num, den);
	mpz_divexact(num, num, gcd);
	mpz_divexact(den, den, gcd);
	mpz_clear(gcd);
	if (mpz_cmp_ui(den, 1) == 0)
		x = pure_mpz(num);
	else
	{
		pure_expr  *args[2];
		pure_expr  *exc = NULL;

		args[0] = pure_mpz(num);
		args[1] = pure_mpz(den);

		x = pure_appxv(pure_symbol(pure_sym("%")), 2, args, &exc);
		if (exc)
			pure_freenew(exc);
	}
	mpz_clear(num);
	mpz_clear(den);
	if (!x)
		elog(ERROR, "could not build a Pure rational");
	return x;
}

/* libpure returns no matrix if it cannot allocate one. */
static pure_expr *
check_matrix(pure_expr *x)
{
	if (!x)
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("out of memory"),
				 errdetail("Failed to create a Pure matrix.")));
	return x;
}

/*
 * float8[] -> Pure double matrix. A 1-D SQL array of n elements becomes a
 * 1-by-n Pure matrix (a row vector); a 2-D n-by-m array becomes an n-by-m
 * matrix. Higher dimensions and arrays containing NULL are rejected: a Pure
 * double matrix is a dense rectangle of doubles with no null slot. The SQL
 * array's own element order is row-major, which is what matrix_from_double_array
 * expects.
 */
static pure_expr *
float8array_to_pure(Datum d)
{
	ArrayType  *a = DatumGetArrayTypeP(d);
	int			ndim = ARR_NDIM(a);
	int		   *dims = ARR_DIMS(a);

	if (ndim == 0)
		return matrix_from_double_array(0, 0, NULL);
	if (ndim > 2)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("pg_pure: float8[] with more than 2 dimensions is not supported")));
	if (array_contains_nulls(a))
		ereport(ERROR,
				(errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
				 errmsg("pg_pure: a float8[] passed to Pure must not contain NULL elements")));

	/* Without NULLs the elements are a plain C array; it is copied. */
	return check_matrix(matrix_from_double_array(ndim == 1 ? 1 : dims[0],
												 ndim == 1 ? dims[0] : dims[1],
												 ARR_DATA_PTR(a)));
}

/*
 * bytea -> Pure. The bytes become a 1-by-n Pure int matrix, each element one
 * byte value (0..255). An int matrix holds any byte, including NUL, which a
 * Pure string cannot, so this round-trips arbitrary binary data. An empty
 * bytea becomes an empty matrix.
 */
static pure_expr *
bytea_to_pure(Datum d)
{
	bytea	   *b = DatumGetByteaPP(d);
	uint32_t	n = (uint32_t) VARSIZE_ANY_EXHDR(b);
	unsigned char *p = (unsigned char *) VARDATA_ANY(b);
	int		   *ints;
	pure_expr  *x;

	if (n == 0)
		return matrix_from_int_array(0, 0, NULL);
	ints = MemoryContextAllocHuge(CurrentMemoryContext, sizeof(int) * (Size) n);
	for (uint32_t i = 0; i < n; i++)
		ints[i] = p[i];
	x = matrix_from_int_array(1, n, ints);	/* copies ints */
	pfree(ints);
	return check_matrix(x);
}

static pure_expr *
datum_to_pure(Datum d, bool isnull, Oid type)
{
	Oid			out;
	bool		isvarlena;
	char	   *s;
	pure_expr  *x;

	if (isnull)
		return pure_symbol(current.interp->sym_null);
	type = getBaseType(type);	/* a domain converts as its base type */
	switch (type)
	{
		case INT2OID:
			return pure_int(DatumGetInt16(d));
		case INT4OID:
			return pure_int(DatumGetInt32(d));
		case INT8OID:
			return pure_int64(DatumGetInt64(d));
		case FLOAT4OID:
			return pure_double(DatumGetFloat4(d));
		case FLOAT8OID:
			return pure_double(DatumGetFloat8(d));
		case BOOLOID:
			return pure_int(DatumGetBool(d) ? 1 : 0);
		case NUMERICOID:
			return numeric_to_pure(d);
		case FLOAT8ARRAYOID:
			return float8array_to_pure(d);
		case BYTEAOID:
			return bytea_to_pure(d);
		default:
			/* text, varchar, and in rows any other type: its text form */
			getTypeOutputInfo(type, &out, &isvarlena);
			s = OidOutputFunctionCall(out, d);
			x = pure_string_dup(to_utf8(s));
			pfree(s);
			return x;
	}
}

/*
 * Extract a 64-bit integer from a Pure int or bigint. Returns false if x is
 * neither; sets *overflow, and returns false, for a bigint that does not fit.
 */
static bool
pure_to_int64(pure_expr *x, int64 *out, bool *overflow)
{
	int32_t		i;
	mpz_t		z;

	if (pure_is_int(x, &i))
	{
		*out = i;
		return true;
	}
	if (!pure_is_mpz(x, &z))
		return false;
	*overflow = !mpz_fits_slong_p(z);
	*out = mpz_get_si(z);
	mpz_clear(z);
	return !*overflow;
}

/* z * 10^-scale in decimal notation, exactly. */
static char *
mpz_to_decimal(const mpz_t z, int scale)
{
	StringInfoData buf;
	char	   *digits = palloc(mpz_sizeinbase(z, 10) + 2);
	char	   *p = digits;
	int			len;

	mpz_get_str(digits, 10, z);
	initStringInfo(&buf);
	if (*p == '-')
		appendStringInfoChar(&buf, *p++);
	len = strlen(p);
	if (len <= scale)
	{
		appendStringInfoString(&buf, "0.");
		appendStringInfoSpaces(&buf, scale - len);
		for (char *c = strchr(buf.data, '.') + 1; *c; c++)
			*c = '0';
		appendStringInfoString(&buf, p);
	}
	else
	{
		appendBinaryStringInfo(&buf, p, len - scale);
		if (scale > 0)
			appendStringInfo(&buf, ".%s", p + len - scale);
	}
	pfree(digits);
	return buf.data;
}

/*
 * num/den (den > 0) in decimal notation. The expansion ends exactly when den
 * has no prime factor but 2 and 5, and then needs as many fractional digits as
 * the larger of the two exponents; that case is exact. Any other fraction is
 * rounded, half away from zero, to the most digits numeric displays.
 */
static char *
rational_to_decimal(mpz_t num, mpz_t den, bool *overflow)
{
	mpz_t		rest,
				five,
				pow;
	unsigned long twos = mpz_scan1(den, 0);
	unsigned long fives;
	unsigned long scale;
	char	   *decimal = NULL;

	mpz_init(rest);
	mpz_init(pow);
	mpz_init_set_ui(five, 5);
	mpz_tdiv_q_2exp(rest, den, twos);
	fives = mpz_remove(rest, rest, five);
	scale = Max(twos, fives);
	if (mpz_cmp_ui(rest, 1) == 0 && scale > PG_PURE_NUMERIC_MAX_SCALE)
		*overflow = true;
	else
	{
		if (mpz_cmp_ui(rest, 1) != 0)
			scale = NUMERIC_MAX_DISPLAY_SCALE;
		mpz_ui_pow_ui(pow, 10, scale);
		mpz_mul(num, num, pow);
		/* Rounding adds half the divisor; an exact quotient is unchanged. */
		mpz_tdiv_q_2exp(pow, den, 1);
		if (mpz_sgn(num) < 0)
			mpz_sub(num, num, pow);
		else
			mpz_add(num, num, pow);
		mpz_tdiv_q(num, num, den);
		decimal = mpz_to_decimal(num, (int) scale);
	}
	mpz_clear(rest);
	mpz_clear(five);
	mpz_clear(pow);
	return decimal;
}

static bool
pure_to_numeric(pure_expr *x, Datum *d, bool *overflow)
{
	mpz_t		z[2];
	double		f;
	int32_t		i;
	char	   *decimal = NULL;

	if (pure_is_int(x, &i))
	{
		*d = NumericGetDatum(int64_to_numeric(i));
		return true;
	}
	/* float8_numeric() would keep 15 digits, too few for some doubles. */
	if (pure_is_double(x, &f))
		decimal = double_to_shortest_decimal(f);
	else if (pure_is_mpz(x, &z[0]))
	{
		decimal = mpz_to_decimal(z[0], 0);
		mpz_clear(z[0]);
	}
	else if (pure_is_rationalz(x, z))
	{
		if (mpz_sgn(z[1]) > 0)
			decimal = rational_to_decimal(z[0], z[1], overflow);
		mpz_clear(z[0]);
		mpz_clear(z[1]);
	}
	if (!decimal)
		return false;
	/* This may ereport, so the mpz values are gone by now. */
	*d = DirectFunctionCall3(numeric_in, CStringGetDatum(decimal),
							 ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
	pfree(decimal);
	return true;
}

/*
 * Get the dimensions of a Pure matrix and return its number of elements, which
 * must not exceed limit. matrix_size() is no help: it wraps at 2^32.
 */
static int
matrix_elements(pure_expr *x, Size limit, int *rows, int *cols)
{
	pure_expr  *dim = matrix_dim(x);
	pure_expr **de = NULL;
	size_t		ndims = 0;
	bool		ok;

	ok = dim && pure_is_tuplev(dim, &ndims, &de) && ndims == 2 &&
		pure_is_int(de[0], rows) && pure_is_int(de[1], cols);
	free(de);
	if (dim)
		pure_freenew(dim);
	if (!ok || *rows < 0 || *cols < 0 || (uint64) *rows * (uint64) *cols > limit)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("a Pure matrix is too large to convert")));
	return *rows * *cols;
}

/*
 * A Pure double matrix becomes a float8[]: a 1-row matrix a 1-D array, any
 * other shape a 2-D n-by-m array. Anything else, a symbolic or int matrix
 * included, is a type mismatch.
 */
static bool
pure_to_float8array(pure_expr *x, Datum *d)
{
	void	   *mp;
	int			rows,
				cols,
				sz;
	double	   *buf;
	Datum	   *elems;

	if (!pure_is_double_matrix(x, &mp))
		return false;
	sz = matrix_elements(x, MaxArraySize, &rows, &cols);
	buf = palloc(sizeof(double) * (sz ? sz : 1));
	matrix_to_double_array(buf, x); /* row-major; respects stride */
	elems = palloc(sizeof(Datum) * (sz ? sz : 1));
	for (int i = 0; i < sz; i++)
		elems[i] = Float8GetDatum(buf[i]);
	if (rows <= 1)
		*d = PointerGetDatum(construct_array(elems, sz, FLOAT8OID,
											 sizeof(float8), FLOAT8PASSBYVAL, 'd'));
	else
	{
		int			dims[2] = {rows, cols};
		int			lbs[2] = {1, 1};

		*d = PointerGetDatum(construct_md_array(elems, NULL, 2, dims, lbs, FLOAT8OID,
												sizeof(float8), FLOAT8PASSBYVAL, 'd'));
	}
	pfree(buf);
	pfree(elems);
	return true;
}

/*
 * Pure -> bytea. The value must be a Pure int matrix; an element outside
 * 0..255 does not fit a byte and sets *overflow.
 */
static bool
pure_to_bytea(pure_expr *x, Datum *d, bool *overflow)
{
	void	   *mp;
	int			rows,
				cols,
				sz;
	int		   *ints;
	bytea	   *b;

	if (!pure_is_int_matrix(x, &mp))
		return false;
	sz = matrix_elements(x, MaxAllocSize - VARHDRSZ, &rows, &cols);
	b = palloc(VARHDRSZ + (Size) sz);
	SET_VARSIZE(b, VARHDRSZ + sz);
	ints = MemoryContextAllocHuge(CurrentMemoryContext, sizeof(int) * ((Size) sz + 1));
	matrix_to_int_array(ints, x);	/* respects stride */
	for (int i = 0; i < sz && !*overflow; i++)
	{
		*overflow = ints[i] < 0 || ints[i] > 255;
		VARDATA(b)[i] = (char) ints[i];
	}
	pfree(ints);
	*d = PointerGetDatum(b);
	return !*overflow;
}

/*
 * Pure -> Datum, range-checked. Returns false if x has no representation in
 * type, and sets *overflow if that is because x is the right kind of value but
 * too large. type must be a supported base type.
 */
static bool
pure_to_datum(pure_expr *x, Oid type, Datum *d, bool *isnull, bool *overflow)
{
	int32_t		i;
	double		f;
	const char *s;
	int64		n;

	*overflow = false;
	*isnull = is_sql_null(x);
	*d = (Datum) 0;
	if (*isnull)
		return true;
	switch (type)
	{
		case INT2OID:
			if (!pure_to_int64(x, &n, overflow))
				return false;
			*overflow = n < PG_INT16_MIN || n > PG_INT16_MAX;
			*d = Int16GetDatum((int16) n);
			return !*overflow;
		case INT4OID:
			if (!pure_to_int64(x, &n, overflow))
				return false;
			*overflow = n < PG_INT32_MIN || n > PG_INT32_MAX;
			*d = Int32GetDatum((int32) n);
			return !*overflow;
		case INT8OID:
			if (!pure_to_int64(x, &n, overflow))
				return false;
			*d = Int64GetDatum(n);
			return true;
		case BOOLOID:
			if (!pure_is_int(x, &i))
				return false;
			*d = BoolGetDatum(i != 0);
			return true;
		case FLOAT4OID:
		case FLOAT8OID:
			if (!pure_is_double(x, &f))
			{
				/* As in SQL, an exact number becomes the nearest float. */
				if (pure_is_int(x, &i))
					f = i;
				else if (pure_to_numeric(x, d, overflow))
					f = DatumGetFloat8(DirectFunctionCall1(numeric_float8, *d));
				else
					return false;
			}
			if (type == FLOAT8OID)
				*d = Float8GetDatum(f);
			else
			{
				float4		f4 = (float4) f;

				*overflow = (isinf(f4) && !isinf(f)) || (f4 == 0 && f != 0);
				*d = Float4GetDatum(f4);
			}
			return !*overflow;
		case NUMERICOID:
			return pure_to_numeric(x, d, overflow);
		case TEXTOID:
		case VARCHAROID:

			/*
			 * A text result must be a Pure string. An application that no rule
			 * matched is a normal form (not a string), and turning it into
			 * text with str would hide a type error as wrong text.
			 */
			if (!pure_is_string(x, &s))
				return false;
			*d = CStringGetTextDatum(from_utf8(s)); /* varchar has the same layout */
			return true;
		case FLOAT8ARRAYOID:
			return pure_to_float8array(x, d);
		case BYTEAOID:
			return pure_to_bytea(x, d, overflow);
	}
	return false;
}

/*
 * Convert x for storage as type/typmod, applying what an assignment would:
 * the length or scale limit, then a domain's constraints. A type outside the
 * mapping table is accepted from a Pure string, read by its input function.
 * what names the value in an error. extra and cxt are domain_check()'s cache.
 */
static Datum
convert_for_storage(pure_expr *x, Oid type, int32 typmod, bool *isnull,
					const char *lang, const char *what,
					void **extra, MemoryContext cxt)
{
	Oid			base = getBaseTypeAndTypmod(type, &typmod);
	Oid			func;
	Datum		d = (Datum) 0;
	const char *s;
	bool		overflow = false;

	if (!type_supported(base) && pure_is_string(x, &s))
	{
		Oid			input,
					ioparam;

		getTypeInputInfo(base, &input, &ioparam);
		d = OidInputFunctionCall(input, pstrdup(from_utf8(s)), ioparam, typmod);
		*isnull = false;
	}
	else if (!pure_to_datum(x, base, &d, isnull, &overflow))
	{
		char	   *shown = show(x);

		if (overflow)
			ereport(ERROR,
					(errcode(ERRCODE_NUMERIC_VALUE_OUT_OF_RANGE),
					 errmsg("%s: %s %s is out of range for %s",
							lang, what, shown, format_type_be(type))));
		ereport(ERROR,
				(errcode(ERRCODE_DATATYPE_MISMATCH),
				 errmsg("%s: %s %s cannot be converted to %s",
						lang, what, shown, format_type_be(type)),
				 errhint("Check the argument types your rules expect; an "
						 "unmatched application stays unevaluated in Pure.")));
	}
	else if (!*isnull && typmod >= 0 &&
			 find_typmod_coercion_function(base, &func) == COERCION_PATH_FUNC)
		d = OidFunctionCall3(func, d, Int32GetDatum(typmod), BoolGetDatum(false));

	if (type != base)
		domain_check(d, *isnull, type, extra, cxt);
	return d;
}

/* --- interpreters ------------------------------------------------------ */

/*
 * What pg_pure adds to Pure. sql::null and sql::error are declared as symbols,
 * or they would be variables in patterns. The __pg_pure_ functions serve
 * call_trigger(): they turn (key, value) lists into records and list the
 * columns whose value the body changed.
 */
static const char sql_prelude[] =
"namespace sql;\n"
"nonfix null;\n"
"public error query exec notice warning;\n"
"extern expr* pg_pure_spi_query(expr*, expr*) = query_;\n"
"extern expr* pg_pure_spi_exec(expr*, expr*) = exec_;\n"
"extern expr* pg_pure_spi_stream_open(expr*, expr*) = stream_open_;\n"
"extern expr* pg_pure_spi_stream_fetch(int) = stream_fetch_;\n"
"extern expr* pg_pure_notice(expr*) = notice_;\n"
"extern expr* pg_pure_warning(expr*) = warning_;\n"
"query (q::string, ps::list) = query_ q (map force ps);\n"
"query q::string = query_ q [];\n"
"exec (q::string, ps::list) = exec_ q (map force ps);\n"
"exec q::string = exec_ q [];\n"
"notice m::string = notice_ m;\n"
"warning m::string = warning_ m;\n"
"stream (q::string, ps::list) = stream_go (stream_open_ q (map force ps));\n"
"stream q::string = stream_go (stream_open_ q []);\n"
"stream_go h = stream_rows (stream_fetch_ h) h;\n"
"stream_rows [] h = [];\n"
"stream_rows [r] h = r : stream_go h &;\n"
"stream_rows (r:rs) h = r : stream_rows rs h &;\n"
"namespace;\n"
"__pg_pure_record sql::null = sql::null;\n"
"__pg_pure_record xs = record {k=>v | (k,v) = xs};\n"
"__pg_pure_changes sql::null _ = [];\n"
"__pg_pure_changes new r = [k=>v | (k=>v) = list r; ~(member new k && new!k === v)] if recordp r;\n"
"__pg_pure_changes _ _ = [] otherwise;\n"
"__pg_pure_trigger f n o t = [r, __pg_pure_changes new r]\n"
"  when new = __pg_pure_record n; r = f new (__pg_pure_record o) (__pg_pure_record t) end;\n";

/*
 * Load the modules pg_pure.using lists into the active interpreter. The
 * trusted one is not armed yet, so a module may declare externs; it is then
 * allowed by name, so that a body may say "using <module>;". Returns NULL, or
 * what went wrong.
 */
static const char *
load_modules(bool trusted)
{
	char	   *list = pstrdup(pg_pure_using ? pg_pure_using : "");

	for (char *tok = strtok(list, " ,\t"); tok; tok = strtok(NULL, " ,\t"))
	{
		char	   *cmd = psprintf("using %s;", tok);
		pure_expr  *x;

		x = eval_pure(cmd);
		if (!x && *lasterr())
			return psprintf("cannot load module \"%s\": %s", tok, lasterr());
		if (x)
			pure_freenew(x);
		if (trusted)
			pure_safe_allow_using(tok);
	}
	return NULL;
}

/*
 * Return the interpreter for the given trust, creating it on first use. The
 * trusted one is armed last: from then on it refuses externs and the other
 * ways out of the language.
 */
static Interp *
ensure_interp(bool trusted)
{
	static bool exit_registered = false;
	char	   *argv[] = {"pg_pure", trusted ? "--safe" : NULL, NULL};
	Interp	   *interp = &interps[trusted];
	pure_interp *ip;
	pure_expr  *x;
	int32_t		two = 0;
	const char *problem = NULL;

	/* A backend that inherited its interpreters needs the callback too. */
	if (IsUnderPostmaster && !exit_registered)
	{
		on_proc_exit(pg_pure_exit, 0);
		exit_registered = true;
	}
	if (interp->ip)
		return interp;

	ip = pure_create_interp(trusted ? 2 : 1, argv);
	if (!ip)
		ereport(ERROR,
				(errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
				 errmsg("pg_pure: cannot create the Pure interpreter")));
	pure_switch_interp(ip);

	x = eval_pure("1+1");
	if (!x || !pure_is_int(x, &two) || two != 2)
		problem = "the Pure prelude did not load; set PURELIB in the "
			"server's environment to the directory holding prelude.pure";
	if (x)
		pure_freenew(x);
	if (!problem)
	{
		x = eval_pure(sql_prelude);
		if (*lasterr())
			problem = pstrdup(lasterr());
		if (x)
			pure_freenew(x);
	}
	if (!problem)
		problem = load_modules(trusted);
	if (problem)
	{
		pure_delete_interp(ip);
		ereport(ERROR,
				(errcode(ERRCODE_EXTERNAL_ROUTINE_EXCEPTION),
				 errmsg("pg_pure: cannot set up the %s interpreter: %s",
						trusted ? "trusted" : "untrusted", problem)));
	}
	if (trusted)
		pure_safe_arm();

	interp->sym_null = pure_sym("sql::null");
	interp->sym_error = pure_sym("sql::error");
	pure_set_interrupt_hook(interrupt_hook);
	interp->ip = ip;
	return interp;
}

/* --- function cache ---------------------------------------------------- */

/*
 * Return NULL if body is one Pure expression as far as its brackets show, else
 * what is wrong. A body is compiled as "name args = (body);", so to define
 * anything at top level, where the next function would see it, it must first
 * close that parenthesis. This follows libpure's lexer: a bracket in a string
 * or a comment does not count, and neither may be left open. Pragma lines,
 * inline code and lines with control characters are read by rules of their
 * own, so they are refused. So is a comment right after an operator, where the
 * lexer may take the slash as part of the operator.
 */
static const char *
check_body(const char *body)
{
	const char *p = body;
	char		prev = ' ';		/* what the next token directly follows */
	int			depth = 0;

	while (*p)
	{
		if (p[0] == '/' && (p[1] == '/' || p[1] == '*'))
		{
			if (IS_HIGHBIT_SET(prev) ||
				(prev > ' ' && !isalnum((unsigned char) prev) && !strchr("()[]{};,\"_", prev)))
				return "the body has a comment right after an operator; put a space between them";
			if (p[1] == '/')
				p += strcspn(p, "\n");
			else
			{
				p = strstr(p + 2, "*/");
				if (!p)
					return "the body leaves a comment open";
				p += 2;
			}
			prev = ' ';
		}
		else if (*p == '"')
		{
			for (p++; *p != '"'; p++)
			{
				if (*p == '\0' || *p == '\n')
					return "the body leaves a string open";
				if (*p == '\\' && p[1])
					p++;
			}
			p++;
			prev = '"';
		}
		else if (strncmp(p, "%<", 2) == 0)
			return "the body contains inline code";
		else if (strncmp(p, "#!", 2) == 0 && (p == body || p[-1] == '\n'))
			return "the body contains a #! pragma";
		else if (((unsigned char) *p < ' ' && !strchr("\t\n\r\f\v", *p)) || *p == 0x7f)
			return "the body contains a control character";
		else
		{
			if (*p == '(' || *p == '[' || *p == '{')
				depth++;
			else if ((*p == ')' || *p == ']' || *p == '}') && --depth < 0)
				return "the body closes a bracket it did not open";
			prev = *p++;
		}
	}
	return depth > 0 ? "the body leaves a bracket open" : NULL;
}

/*
 * If source starts with a "using ...;" declaration, return the text after it,
 * else NULL. Only names, commas and simple strings may appear before the
 * semicolon: a comment there could hide where the declaration ends. Sets *bad
 * if the declaration is not of that form.
 */
static char *
skip_using(char *source, bool *bad)
{
	char	   *p = source + strspn(source, " \t\r\n");

	*bad = false;
	if (strncmp(p, "using", 5) != 0 || p[5] == '\0' || !strchr(" \t\r\n", p[5]))
		return NULL;
	*bad = true;
	for (p += 5; *p != ';'; p++)
	{
		if (*p == '"')
		{
			p = strpbrk(p + 1, "\"\\\n");
			if (!p || *p != '"')
				return NULL;
		}
		else if (*p == '\0' ||
				 (!isalnum((unsigned char) *p) && !IS_HIGHBIT_SET(*p) &&
				  !strchr("_:, \t\r\n", *p)))
			return NULL;
	}
	*bad = false;
	return p + 1;
}

/*
 * Can s, in UTF-8, name a parameter? It becomes part of the Pure source, so it
 * must be one identifier, and not one declared as an operator or a constant
 * ("or", "true"), which would not be a variable there.
 */
static bool
is_parameter_name(const char *s)
{
	int32_t		sym;
	pure_expr  *x;
	bool		ok;

	if (isdigit((unsigned char) *s) || *s == '\0')
		return false;
	for (const char *p = s; *p; p++)
		if (!isalnum((unsigned char) *p) && *p != '_' && !IS_HIGHBIT_SET(*p))
			return false;
	sym = pure_getsym(s);
	if (sym <= 0)
		return true;
	x = pure_const(sym);
	ok = varp(x);
	pure_freenew(x);
	return ok;
}

/* Drop a Pure function's rules. Must not ereport. */
static void
undefine(const char *name)
{
	char		cmd[80];

	snprintf(cmd, sizeof cmd, "clear %s\n", name);
	free(pure_evalcmd(cmd));
}

/* Must not ereport: leave_call() uses it while handling an ERROR. */
static void
free_function(CachedFunc *cf)
{
	pure_interp *active = pure_current_interp();

	for (CachedFunc **p = &func_cache; *p; p = &(*p)->next)
		if (*p == cf)
		{
			*p = cf->next;
			break;
		}
	pure_switch_interp(cf->ip);
	pure_free(cf->fun);
	undefine(cf->name);
	pure_switch_interp(active);
	MemoryContextDelete(cf->cxt);
}

/*
 * Compile source as the Pure function name with the given parameters, in the
 * active interpreter. what describes it in errors. The result is not in the
 * cache yet.
 */
static CachedFunc *
define_function(const char *lang, const char *what, const char *name,
				const char *params, char *source)
{
	StringInfoData def;
	MemoryContext cxt;
	CachedFunc *cf;
	pure_expr  *fun;
	const char *bad;
	bool		bad_using;
	char	   *rest;

	params = to_utf8(params);
	source = to_utf8(source);

	/* "using" declarations must stand at top level, before the definition. */
	initStringInfo(&def);
	while ((rest = skip_using(source, &bad_using)) != NULL)
	{
		appendBinaryStringInfo(&def, source, rest - source);
		appendStringInfoChar(&def, '\n');
		source = rest;
	}
	bad = bad_using ? "a using declaration may hold only module names" :
		check_body(source);
	if (bad)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("%s: %s must be a single expression", lang, what),
				 errdetail("%s.", bad)));

	/* The newline ends a // comment on the body's last line. */
	appendStringInfo(&def, "%s %s = (%s\n);\n%s;", name, params, source, name);
	fun = eval_pure(def.data);
	if (!fun || *lasterr())
	{
		char	   *e = *lasterr() ? pstrdup(from_utf8(lasterr())) : "no value";

		if (fun)
			pure_freenew(fun);
		undefine(name);
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("%s: cannot compile %s", lang, what),
				 errdetail("%s", e)));
	}
	pfree(def.data);

	cxt = AllocSetContextCreate(TopMemoryContext, "pg_pure function",
								ALLOCSET_SMALL_SIZES);
	cf = MemoryContextAllocZero(cxt, sizeof(CachedFunc));
	cf->cxt = cxt;
	strlcpy(cf->name, name, sizeof cf->name);
	cf->ip = pure_current_interp();
	cf->fun = pure_new(fun);
	return cf;
}

/*
 * Return the compiled form of a function in the active interpreter, compiling
 * it if it is new or was replaced. A replaced version that is still running is
 * freed when its last call ends.
 */
static CachedFunc *
get_function(const char *lang, Oid fn_oid)
{
	pure_interp *ip = pure_current_interp();
	HeapTuple	tup;
	Form_pg_proc proc;
	CachedFunc *cf;
	CachedFunc *old;
	char	  **argnames;
	Oid		   *argtypes;
	char	   *argmodes;
	int			nargs;
	bool		is_trigger;
	StringInfoData params;
	char		name[64];

	tup = SearchSysCache1(PROCOID, ObjectIdGetDatum(fn_oid));
	if (!HeapTupleIsValid(tup))
		elog(ERROR, "cache lookup failed for function %u", fn_oid);
	proc = (Form_pg_proc) GETSTRUCT(tup);

	for (old = func_cache; old; old = old->next)
		if (old->fn_oid == fn_oid && old->ip == ip && !old->stale)
			break;
	if (old && old->fn_xmin == HeapTupleHeaderGetRawXmin(tup->t_data) &&
		ItemPointerEquals(&old->fn_tid, &tup->t_self))
	{
		ReleaseSysCache(tup);
		return old;
	}

	is_trigger = proc->prorettype == TRIGGEROID;
	if (!is_trigger && proc->prorettype != VOIDOID && !type_supported(proc->prorettype))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("%s functions cannot return type %s",
						lang, format_type_be(proc->prorettype)),
				 proc->proretset ?
				 errdetail("RETURNS TABLE(...) and SETOF composite are not yet supported.") : 0));

	initStringInfo(&params);
	nargs = get_func_arg_info(tup, &argtypes, &argnames, &argmodes);
	for (int i = 0; i < nargs; i++)
	{
		if (argmodes && argmodes[i] != PROARGMODE_IN)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("%s functions support only IN arguments", lang)));
		if (!type_supported(argtypes[i]))
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("%s functions cannot take type %s",
							lang, format_type_be(argtypes[i]))));
		if (!argnames || !argnames[i] || !*argnames[i])
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
					 errmsg("%s function arguments must be named", lang)));
		if (!is_parameter_name(to_utf8(argnames[i])))
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_FUNCTION_DEFINITION),
					 errmsg("%s: argument name \"%s\" is not a Pure variable name",
							lang, argnames[i])));
		appendStringInfo(&params, "%s ", argnames[i]);
	}
	if (is_trigger)
		appendStringInfoString(&params, "new old tg");
	else if (nargs == 0)
		appendStringInfoString(&params, "()");

	snprintf(name, sizeof name, "__pg_pure_%u_" UINT64_FORMAT, fn_oid, ++last_function_id);
	cf = define_function(lang, psprintf("function \"%s\"", NameStr(proc->proname)),
						 name, params.data,
						 TextDatumGetCString(SysCacheGetAttrNotNull(PROCOID, tup,
																	Anum_pg_proc_prosrc)));
	cf->fn_oid = fn_oid;
	cf->fn_xmin = HeapTupleHeaderGetRawXmin(tup->t_data);
	cf->fn_tid = tup->t_self;
	cf->nargs = nargs;
	if (nargs > 0)
		memcpy(cf->argtypes, argtypes, sizeof(Oid) * nargs);
	cf->rettype = proc->prorettype;
	cf->retset = proc->proretset;
	cf->next = func_cache;
	func_cache = cf;
	ReleaseSysCache(tup);

	if (old)
	{
		old->stale = true;
		if (old->use_count == 0)
			free_function(old);
	}
	return cf;
}

/* --- triggers ---------------------------------------------------------- */

static pure_expr *
text_to_pure(const char *s)
{
	return pure_string_dup(to_utf8(s));
}

static pure_expr *
field(const char *key, pure_expr *value)
{
	pure_expr  *kv[2] = {text_to_pure(key), value};

	return pure_tuplev(2, kv);
}

/*
 * The columns of a row as a Pure list of (name, value) pairs, or sql::null if
 * there is no row. A type outside the mapping table appears in its text form.
 * Stored generated columns are included only if the caller asks: in a BEFORE
 * trigger the new row does not have them yet. Virtual ones never are.
 */
static pure_expr *
row_fields(HeapTuple tuple, TupleDesc desc, bool generated)
{
	pure_expr **fields;
	int			n = 0;

	if (!tuple)
		return pure_symbol(current.interp->sym_null);
	fields = palloc(sizeof(pure_expr *) * (desc->natts + 1));
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute att = TupleDescAttr(desc, i);
		Datum		d;
		bool		isnull;

		if (att->attisdropped ||
			(att->attgenerated &&
			 !(generated && att->attgenerated == ATTRIBUTE_GENERATED_STORED)))
			continue;
		d = heap_getattr(tuple, i + 1, desc, &isnull);
		fields[n++] = field(NameStr(att->attname),
							datum_to_pure(d, isnull, att->atttypid));
	}
	return pure_listv(n, fields);
}

/* The tg record's fields (DESIGN.md section 2.5). */
static pure_expr *
trigger_fields(TriggerData *td)
{
	Trigger    *trig = td->tg_trigger;
	TriggerEvent ev = td->tg_event;
	pure_expr **args = palloc(sizeof(pure_expr *) * (trig->tgnargs + 1));
	pure_expr  *fields[7];

	for (int i = 0; i < trig->tgnargs; i++)
		args[i] = text_to_pure(trig->tgargs[i]);
	fields[0] = field("name", text_to_pure(trig->tgname));
	fields[1] = field("when", text_to_pure(TRIGGER_FIRED_BEFORE(ev) ? "BEFORE" :
											  TRIGGER_FIRED_AFTER(ev) ? "AFTER" :
											  "INSTEAD OF"));
	fields[2] = field("level", text_to_pure(TRIGGER_FIRED_FOR_ROW(ev) ? "ROW" :
											   "STATEMENT"));
	fields[3] = field("op", text_to_pure(TRIGGER_FIRED_BY_INSERT(ev) ? "INSERT" :
											TRIGGER_FIRED_BY_UPDATE(ev) ? "UPDATE" :
											TRIGGER_FIRED_BY_DELETE(ev) ? "DELETE" :
											"TRUNCATE"));
	fields[4] = field("table_name",
					  text_to_pure(RelationGetRelationName(td->tg_relation)));
	fields[5] = field("table_schema",
					  text_to_pure(get_namespace_name(RelationGetNamespace(td->tg_relation))));
	fields[6] = field("args", pure_listv(trig->tgnargs, args));
	return pure_listv(7, fields);
}

/*
 * Apply the changes a trigger body made, a list of name=>value pairs, to the
 * row. Columns the body left alone keep their stored value, so a column of any
 * type survives a round trip through the body.
 */
static HeapTuple
apply_changes(const char *lang, pure_expr *changes, TupleDesc desc, HeapTuple tuple)
{
	Datum	   *values = palloc0(sizeof(Datum) * desc->natts);
	bool	   *nulls = palloc0(sizeof(bool) * desc->natts);
	bool	   *replace = palloc0(sizeof(bool) * desc->natts);
	int32_t		nil = pure_sym("[]");
	int32_t		sym;
	bool		changed = false;

	while (!(pure_is_symbol(changes, &sym) && sym == nil))
	{
		pure_expr  *cons,
				   *pair,
				   *f,
				   *arrow,
				   *key,
				   *value;
		const char *name;
		Form_pg_attribute att;
		int			n;

		if (!pure_is_app(changes, &f, &changes) || !pure_is_app(f, &cons, &pair) ||
			!pure_is_app(pair, &f, &value) || !pure_is_app(f, &arrow, &key))
			elog(ERROR, "malformed trigger result");
		if (!pure_is_string(key, &name))
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("%s: a trigger record must have strings as keys", lang)));
		name = from_utf8(name);
		n = SPI_fnumber(desc, name);
		if (n == SPI_ERROR_NOATTRIBUTE)
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_COLUMN),
					 errmsg("%s: the trigger record has no column \"%s\" in the row",
							lang, name)));
		if (n < 0)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("%s: cannot set system column \"%s\" from a trigger",
							lang, name)));
		att = TupleDescAttr(desc, n - 1);
		if (att->attgenerated)
			ereport(ERROR,
					(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
					 errmsg("%s: cannot set generated column \"%s\" from a trigger",
							lang, name)));
		values[n - 1] = convert_for_storage(value, att->atttypid, att->atttypmod,
											&nulls[n - 1], lang,
											psprintf("column \"%s\" value", name),
											NULL, CurrentMemoryContext);
		replace[n - 1] = true;
		changed = true;
	}
	return changed ? heap_modify_tuple(tuple, desc, values, nulls, replace) : tuple;
}

/*
 * Run a trigger function. PostgreSQL uses the returned row only for a row
 * trigger that is not AFTER: a null pointer skips the operation, and for
 * DELETE any row lets it go ahead. The result is never an SQL NULL.
 */
static Datum
call_trigger(const char *lang, CachedFunc *cf, TriggerData *td)
{
	TupleDesc	desc = RelationGetDescr(td->tg_relation);
	TriggerEvent ev = td->tg_event;
	bool		is_row = TRIGGER_FIRED_FOR_ROW(ev);
	HeapTuple	newtup = NULL;
	HeapTuple	oldtup = NULL;
	pure_expr  *args[4];
	pure_expr **parts = NULL;
	pure_expr  *res,
			   *ret,
			   *changes;
	size_t		n;

	/* For UPDATE, tg_trigtuple is the old row; for INSERT it is the new. */
	if (is_row && TRIGGER_FIRED_BY_UPDATE(ev))
		newtup = td->tg_newtuple;
	else if (is_row && TRIGGER_FIRED_BY_INSERT(ev))
		newtup = td->tg_trigtuple;
	if (is_row && !TRIGGER_FIRED_BY_INSERT(ev))
		oldtup = td->tg_trigtuple;

	args[0] = cf->fun;
	args[1] = row_fields(newtup, desc, !TRIGGER_FIRED_BEFORE(ev));
	args[2] = row_fields(oldtup, desc, true);
	args[3] = trigger_fields(td);
	connect_spi();
	SPI_register_trigger_data(td);
	res = run_body(lang, "uncaught exception",
				   pure_symbol(pure_sym("__pg_pure_trigger")), 4, args);
	current.result = pure_new(res);
	disconnect_spi();

	/* The wrapper returns [what the body returned, changed columns]. */
	if (!pure_is_listv(res, &n, &parts) || n != 2)
		elog(ERROR, "malformed trigger result");
	ret = parts[0];
	changes = parts[1];
	free(parts);

	if (!is_row || TRIGGER_FIRED_AFTER(ev) || is_sql_null(ret))
		return PointerGetDatum(NULL);
	if (!record_check(ret))
		ereport(ERROR,
				(errcode(ERRCODE_E_R_I_E_TRIGGER_PROTOCOL_VIOLATED),
				 errmsg("%s: a row trigger must return a record or sql::null", lang)));
	if (!newtup)
		return PointerGetDatum(oldtup);
	return PointerGetDatum(apply_changes(lang, changes, desc, newtup));
}

/* --- entry points ------------------------------------------------------ */

/*
 * Materialize mode collects every row before a LIMIT applies, so an unbounded
 * stream must fail at some point instead of filling the disk.
 */
#define PG_PURE_MAX_SET_ROWS	UINT64CONST(100000000)

/*
 * Collect current.result, a Pure list or lazy stream, as the rows of a
 * set-returning function. The list is walked one cell at a time and each cell
 * is dropped once stored, so a stream is never held in memory as a whole.
 */
static void
return_set(const char *lang, FunctionCallInfo fcinfo, CachedFunc *cf)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	MemoryContext oldcxt = CurrentMemoryContext;
	MemoryContext rowcxt;
	TupleDesc	desc;
	Tuplestorestate *store;
	int32_t		nil = pure_sym("[]");
	int32_t		cons = pure_sym(":");
	pure_expr  *force = pure_new(pure_symbol(pure_sym("force")));

	MemoryContextSwitchTo(rsinfo->econtext->ecxt_per_query_memory);
	desc = CreateTemplateTupleDesc(1);
	TupleDescInitEntry(desc, 1, "value", cf->rettype, -1, 0);
#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(desc);
#endif
	store = tuplestore_begin_heap(true, false, work_mem);
	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = store;
	rsinfo->setDesc = desc;

	rowcxt = AllocSetContextCreate(oldcxt, "pg_pure row", ALLOCSET_SMALL_SIZES);
	MemoryContextSwitchTo(rowcxt);
	for (uint64 nrows = 0;; nrows++)
	{
		pure_expr  *cell;
		pure_expr  *f,
				   *op,
				   *head,
				   *tail;
		int32_t		sym;
		Datum		value;
		bool		isnull;

		/* Forcing a lazy tail overwrites it with its value. */
		(void) run_body(lang, "uncaught exception", force, 1, &current.result);
		cell = current.result;
		CHECK_FOR_INTERRUPTS();
		if (pure_is_symbol(cell, &sym) && sym == nil)
			break;
		if (nrows >= PG_PURE_MAX_SET_ROWS)
			ereport(ERROR,
					(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
					 errmsg("%s set-returning function produced more than " UINT64_FORMAT " rows",
							lang, PG_PURE_MAX_SET_ROWS),
					 errhint("A lazy or infinite Pure stream must be bounded in the body, e.g. take n stream.")));
		if (!pure_is_app(cell, &f, &tail) || !pure_is_app(f, &op, &head) ||
			!pure_is_symbol(op, &sym) || sym != cons)
			ereport(ERROR,
					(errcode(ERRCODE_DATATYPE_MISMATCH),
					 errmsg("%s set-returning function must yield a list, got %s",
							lang, show(cell))));
		value = convert_for_storage(head, cf->rettype, -1, &isnull, lang,
									"row value", &cf->domain_extra, cf->cxt);
		tuplestore_putvalues(store, desc, &value, &isnull);

		current.result = pure_new(tail);
		pure_free(cell);
		MemoryContextReset(rowcxt);
	}
	pure_free(force);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(rowcxt);
}

static Datum
call_function(const char *lang, FunctionCallInfo fcinfo)
{
	CachedFunc *cf = get_function(lang, fcinfo->flinfo->fn_oid);
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	pure_expr  *args[FUNC_MAX_ARGS];
	pure_expr  *res;

	cf->use_count++;
	current.func = cf;
	if (CALLED_AS_TRIGGER(fcinfo))
		return call_trigger(lang, cf, (TriggerData *) fcinfo->context);
	if (cf->rettype == TRIGGEROID)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("trigger functions can only be called as triggers")));
	if (cf->retset && (!rsinfo || !IsA(rsinfo, ReturnSetInfo) ||
					   !(rsinfo->allowedModes & SFRM_Materialize)))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("%s set-returning function called in a context that cannot accept a set",
						lang)));

	/* Convert arguments outside of any Pure call: they may ereport. */
	for (int i = 0; i < cf->nargs; i++)
		args[i] = datum_to_pure(fcinfo->args[i].value, fcinfo->args[i].isnull,
								cf->argtypes[i]);
	if (cf->nargs == 0)
		args[0] = pure_tuplel(0);

	connect_spi();
	res = run_body(lang, "uncaught exception", cf->fun, Max(cf->nargs, 1), args);
	current.result = pure_new(res);
	if (cf->retset)
		return_set(lang, fcinfo, cf);
	disconnect_spi();

	if (cf->retset || cf->rettype == VOIDOID)
	{
		fcinfo->isnull = cf->retset;
		return (Datum) 0;
	}
	/* SPI is closed, so the result lands in the caller's memory context. */
	return convert_for_storage(current.result, cf->rettype, -1, &fcinfo->isnull,
							   lang, "result", &cf->domain_extra, cf->cxt);
}

/* A DO block is a function that leave_call() drops after its only call. */
static Datum
call_inline(const char *lang, FunctionCallInfo fcinfo)
{
	InlineCodeBlock *block = (InlineCodeBlock *) PG_GETARG_POINTER(0);
	CachedFunc *cf;
	pure_expr  *arg,
			   *res;
	char		name[64];

	snprintf(name, sizeof name, "__pg_pure_do_" UINT64_FORMAT, ++last_function_id);
	cf = define_function(lang, "DO block", name, "()", pstrdup(block->source_text));
	cf->stale = true;
	cf->use_count = 1;
	current.func = cf;

	arg = pure_tuplel(0);
	connect_spi();
	res = run_body(lang, "uncaught exception in DO block", cf->fun, 1, &arg);
	current.result = pure_new(res);
	disconnect_spi();
	PG_RETURN_VOID();
}

static Datum
call_validator(const char *lang, FunctionCallInfo fcinfo)
{
	(void) get_function(lang, PG_GETARG_OID(0));
	PG_RETURN_VOID();
}

/*
 * Run a handler with the interpreter for the given trust active, and put the
 * state of the surrounding call back afterwards, whichever way it ends.
 */
static Datum
run_call(Datum (*handler) (const char *lang, FunctionCallInfo fcinfo),
		 const char *lang, bool trusted, FunctionCallInfo fcinfo)
{
	CallState	save;
	volatile Datum result = (Datum) 0;

	enter_call(&save);
	PG_TRY();
	{
		current.interp = ensure_interp(trusted);
		pure_switch_interp(current.interp->ip);
		result = handler(lang, fcinfo);
	}
	PG_FINALLY();
	{
		leave_call(&save);
	}
	PG_END_TRY();
	return result;
}

static Datum
run_validator(const char *lang, bool trusted, FunctionCallInfo fcinfo)
{
	if (!CheckFunctionValidatorAccess(fcinfo->flinfo->fn_oid, PG_GETARG_OID(0)) ||
		!check_function_bodies)
		PG_RETURN_VOID();
	return run_call(call_validator, lang, trusted, fcinfo);
}

Datum
pg_pure_call_handler(PG_FUNCTION_ARGS)
{
	return run_call(call_function, "pg_pure", true, fcinfo);
}

Datum
pg_pure_inline_handler(PG_FUNCTION_ARGS)
{
	return run_call(call_inline, "pg_pure", true, fcinfo);
}

Datum
pg_pure_validator(PG_FUNCTION_ARGS)
{
	return run_validator("pg_pure", true, fcinfo);
}

Datum
pg_pureu_call_handler(PG_FUNCTION_ARGS)
{
	return run_call(call_function, "pg_pureu", false, fcinfo);
}

Datum
pg_pureu_inline_handler(PG_FUNCTION_ARGS)
{
	return run_call(call_inline, "pg_pureu", false, fcinfo);
}

Datum
pg_pureu_validator(PG_FUNCTION_ARGS)
{
	return run_validator("pg_pureu", false, fcinfo);
}

void
_PG_init(void)
{
	if (IsBinaryUpgrade)
		return;

	DefineCustomStringVariable("pg_pure.using",
							   "Pure modules every interpreter loads.",
							   "A space- or comma-separated list passed to a "
							   "Pure \"using\" declaration when the interpreter "
							   "is created. The default, math, provides exact "
							   "rationals.",
							   &pg_pure_using,
							   "math",
							   PGC_SIGHUP,
							   GUC_SUPERUSER_ONLY,
							   NULL, NULL, NULL);
	MarkGUCPrefixReserved("pg_pure");

	/*
	 * When preloaded, create both interpreters in the postmaster and run a
	 * function in each, so that backends inherit them, with the prelude code
	 * already compiled, through fork. DESIGN.md section 3.
	 */
	if (process_shared_preload_libraries_in_progress)
	{
		MemoryContext oldcxt = CurrentMemoryContext;

		PG_TRY();
		{
			for (int t = 0; t < 2; t++)
			{
				pure_expr  *w;

				pure_switch_interp(ensure_interp(t == 1)->ip);
				w = eval_pure("__pg_pure_warm x y = (x*y+1); __pg_pure_warm 6 7;");
				if (w)
					pure_freenew(w);
				undefine("__pg_pure_warm");
			}
		}
		PG_CATCH();
		{
			ErrorData  *edata;

			/* A bad setting must not keep the server down. */
			MemoryContextSwitchTo(oldcxt);
			edata = CopyErrorData();
			FlushErrorState();
			ereport(WARNING,
					(errmsg("pg_pure is not preloaded: %s", edata->message),
					 errdetail("Each backend will try again when it first needs it.")));
			FreeErrorData(edata);
		}
		PG_END_TRY();
	}
}
