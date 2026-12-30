/* A PDO driver named "pgsql". Every statement runs on the Durable Object's PostgreSQL bridge
 * through cfw_call(cfw_host('cfwPgExec'), ...), so no libpq is linked. Placeholders are bound: ?
 * and :name reach the bridge as ? with a params list, which bindPlaceholders in the worker rewrites
 * to $n. Transactions are the bridge's own session: BEGIN, COMMIT and ROLLBACK go across as SQL. */

#include "php.h"
#include "ext/standard/info.h"
#include "ext/pdo/php_pdo.h"
#include "ext/pdo/php_pdo_driver.h"
#include "php_pdo_cfwpgsql.h"

#include <string.h>

typedef struct {
	zval host; /* cfw_host('cfwPgExec'), the bridge function */
	zend_long errcode;
	zend_string* errmsg; /* NULL when the last operation succeeded */
} cfwpgsql_dbh;

typedef struct {
	zend_string* sql; /* the text sent, with named placeholders rewritten to ? */
	zval params;	  /* bound values, keyed by placeholder position */
	zend_long nparams;
	zval columns; /* array of names from a result set; UNDEF otherwise */
	zval rows;	  /* array of rows, each a list of text or NULL; UNDEF otherwise */
	zend_long nrows;
	zend_long cursor; /* index of the current row; -1 before the first fetch */
} cfwpgsql_stmt;

static zend_class_entry* cfwpgsql_ce;

static void cfwpgsql_set_state(char* slot, const char* state) {
	memcpy(slot, state, 5);
	slot[5] = '\0';
}

static void cfwpgsql_clear(pdo_dbh_t* dbh, pdo_stmt_t* stmt) {
	cfwpgsql_set_state(dbh->error_code, PDO_ERR_NONE);
	if (stmt) {
		cfwpgsql_set_state(stmt->error_code, PDO_ERR_NONE);
	}
}

static void cfwpgsql_fail(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, zend_long errcode, const char* state, const char* msg,
	size_t len
) {
	cfwpgsql_dbh* H = dbh->driver_data;

	if (H->errmsg) {
		zend_string_release(H->errmsg);
	}
	H->errcode = errcode;
	H->errmsg = zend_string_init(msg, len, 0);

	cfwpgsql_set_state(dbh->error_code, state);
	if (stmt) {
		cfwpgsql_set_state(stmt->error_code, state);
	}
}

static void cfwpgsql_fail_bridge(pdo_dbh_t* dbh, pdo_stmt_t* stmt) {
	static const char msg[] = "the cfw PostgreSQL bridge did not answer";

	cfwpgsql_fail(dbh, stmt, 0, "HY000", msg, sizeof(msg) - 1);
}

static zval* cfwpgsql_field(HashTable* ht, const char* key) {
	return zend_hash_str_find(ht, key, strlen(key));
}

/* Sends one request through cfw_call(cfwPgExec, ['sql' => ..., 'params' => [...]]). */
static bool cfwpgsql_call(pdo_dbh_t* dbh, const char* sql, size_t len, zval* params, zval* reply) {
	cfwpgsql_dbh* H = dbh->driver_data;
	zval fn, args[2], payload;
	bool ok;

	array_init(&payload);
	add_assoc_stringl_ex(&payload, "sql", sizeof("sql") - 1, (char*) sql, len);
	if (params) {
		Z_TRY_ADDREF_P(params);
		add_assoc_zval_ex(&payload, "params", sizeof("params") - 1, params);
	}

	ZVAL_COPY_VALUE(&args[0], &H->host);
	ZVAL_COPY_VALUE(&args[1], &payload);
	ZVAL_STRING(&fn, "cfw_call");

	ZVAL_UNDEF(reply);
	ok = call_user_function(NULL, NULL, &fn, reply, 2, args) == SUCCESS && !EG(exception) &&
		 Z_TYPE_P(reply) == IS_ARRAY;
	if (!ok) {
		zval_ptr_dtor(reply);
		ZVAL_UNDEF(reply);
	}
	zval_ptr_dtor(&fn);
	zval_ptr_dtor(&payload);
	return ok;
}

/* Returns false and records the bridge's SQLSTATE and message when the reply is not ok. */
static bool cfwpgsql_reply_ok(pdo_dbh_t* dbh, pdo_stmt_t* stmt, HashTable* ht) {
	zval* ok = cfwpgsql_field(ht, "ok");
	zval* state = cfwpgsql_field(ht, "sqlstate");
	zval* msg = cfwpgsql_field(ht, "message");
	const char* st = "HY000";
	const char* text = "the cfw PostgreSQL bridge refused the statement";
	size_t len = strlen(text);

	if (ok && zend_is_true(ok)) {
		return true;
	}
	if (state && Z_TYPE_P(state) == IS_STRING && Z_STRLEN_P(state) == 5) {
		st = Z_STRVAL_P(state);
	}
	if (msg && Z_TYPE_P(msg) == IS_STRING) {
		text = Z_STRVAL_P(msg);
		len = Z_STRLEN_P(msg);
	}
	cfwpgsql_fail(dbh, stmt, 0, st, text, len);
	return false;
}

/* Runs one statement; on success reply holds the decoded PgReply and the caller owns it. */
static bool cfwpgsql_exec(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, const char* sql, size_t len, zval* params, zval* reply
) {
	if (!cfwpgsql_call(dbh, sql, len, params, reply)) {
		cfwpgsql_fail_bridge(dbh, stmt);
		return false;
	}
	if (!cfwpgsql_reply_ok(dbh, stmt, Z_ARRVAL_P(reply))) {
		zval_ptr_dtor(reply);
		ZVAL_UNDEF(reply);
		return false;
	}
	return true;
}

/* The row count of a command tag: its last number, as in "INSERT 0 1" or "SELECT 3". */
static zend_long cfwpgsql_tag_count(HashTable* ht) {
	zval* tag = cfwpgsql_field(ht, "tag");
	const char* s;
	size_t n;
	zend_long count = 0;
	size_t i;

	if (!tag || Z_TYPE_P(tag) != IS_STRING) {
		return 0;
	}
	s = Z_STRVAL_P(tag);
	n = Z_STRLEN_P(tag);
	i = n;
	while (i > 0 && s[i - 1] != ' ') {
		i--;
	}
	for (size_t j = i; j < n; j++) {
		if (s[j] < '0' || s[j] > '9') {
			return 0;
		}
		count = count * 10 + (s[j] - '0');
	}
	return count;
}

static void cfwpgsql_stmt_release(cfwpgsql_stmt* S) {
	zval_ptr_dtor(&S->rows);
	zval_ptr_dtor(&S->columns);
	ZVAL_UNDEF(&S->rows);
	ZVAL_UNDEF(&S->columns);
	S->nrows = 0;
	S->cursor = -1;
}

static zval* cfwpgsql_current_row(cfwpgsql_stmt* S) {
	if (S->cursor < 0 || Z_TYPE(S->rows) != IS_ARRAY) {
		return NULL;
	}
	return zend_hash_index_find(Z_ARRVAL(S->rows), S->cursor);
}

static void cfwpgsql_param_list(cfwpgsql_stmt* S, zval* list) {
	array_init(list);
	for (zend_long i = 0; i < S->nparams; i++) {
		zval* v = zend_hash_index_find(Z_ARRVAL(S->params), i);

		if (v) {
			Z_TRY_ADDREF_P(v);
			add_next_index_zval(list, v);
		}
		else {
			add_next_index_null(list);
		}
	}
}

static int cfwpgsql_stmt_executer(pdo_stmt_t* stmt) {
	cfwpgsql_stmt* S = stmt->driver_data;
	zval params, reply, *rows, *cols;
	HashTable* ht;

	cfwpgsql_stmt_release(S);
	cfwpgsql_clear(stmt->dbh, stmt);
	cfwpgsql_param_list(S, &params);

	if (!cfwpgsql_exec(stmt->dbh, stmt, ZSTR_VAL(S->sql), ZSTR_LEN(S->sql), &params, &reply)) {
		zval_ptr_dtor(&params);
		return 0;
	}
	zval_ptr_dtor(&params);
	ht = Z_ARRVAL(reply);
	rows = cfwpgsql_field(ht, "rows");
	cols = cfwpgsql_field(ht, "columns");

	/* a command reports an empty column list, so only a statement that names columns is a rowset */
	if (rows && Z_TYPE_P(rows) == IS_ARRAY && cols && Z_TYPE_P(cols) == IS_ARRAY &&
		zend_hash_num_elements(Z_ARRVAL_P(cols)) > 0) {
		zval names;
		zval* col;

		ZVAL_COPY(&S->rows, rows);
		S->nrows = zend_hash_num_elements(Z_ARRVAL(S->rows));
		array_init(&names);
		ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(cols), col) {
			zval* name = Z_TYPE_P(col) == IS_ARRAY ? cfwpgsql_field(Z_ARRVAL_P(col), "name") : NULL;

			if (name && Z_TYPE_P(name) == IS_STRING) {
				add_next_index_str(&names, zend_string_copy(Z_STR_P(name)));
			}
			else {
				add_next_index_str(&names, ZSTR_EMPTY_ALLOC());
			}
		}
		ZEND_HASH_FOREACH_END();
		ZVAL_COPY_VALUE(&S->columns, &names);
		stmt->row_count = S->nrows;
		php_pdo_stmt_set_column_count(stmt, (int) zend_hash_num_elements(Z_ARRVAL(S->columns)));
	}
	else {
		stmt->row_count = cfwpgsql_tag_count(ht);
		php_pdo_stmt_set_column_count(stmt, 0);
	}

	zval_ptr_dtor(&reply);
	return 1;
}

static int cfwpgsql_stmt_fetcher(
	pdo_stmt_t* stmt, enum pdo_fetch_orientation ori, zend_long offset
) {
	cfwpgsql_stmt* S = stmt->driver_data;

	if (ori != PDO_FETCH_ORI_NEXT) {
		pdo_raise_impl_error(
			stmt->dbh, stmt, "IM001", "cfw PostgreSQL statements fetch forward only"
		);
		return 0;
	}
	if (S->cursor + 1 >= S->nrows) {
		return 0;
	}
	S->cursor++;
	return 1;
}

static int cfwpgsql_stmt_describer(pdo_stmt_t* stmt, int colno) {
	cfwpgsql_stmt* S = stmt->driver_data;
	zval* name = NULL;

	if (Z_TYPE(S->columns) == IS_ARRAY) {
		name = zend_hash_index_find(Z_ARRVAL(S->columns), colno);
	}
	stmt->columns[colno].name =
		name && Z_TYPE_P(name) == IS_STRING ? zend_string_copy(Z_STR_P(name)) : ZSTR_EMPTY_ALLOC();
	stmt->columns[colno].maxlen = 0;
	stmt->columns[colno].precision = 0;
	return 1;
}

/* Every value comes back as text, or NULL, as pdo_pgsql returns it. */
static int cfwpgsql_stmt_get_col(
	pdo_stmt_t* stmt, int colno, zval* result, enum pdo_param_type* type
) {
	cfwpgsql_stmt* S = stmt->driver_data;
	zval* row = cfwpgsql_current_row(S);
	zval* value =
		row && Z_TYPE_P(row) == IS_ARRAY ? zend_hash_index_find(Z_ARRVAL_P(row), colno) : NULL;

	if (!value || Z_TYPE_P(value) == IS_NULL) {
		ZVAL_NULL(result);
		return 1;
	}
	ZVAL_COPY(result, value);
	return 1;
}

static int cfwpgsql_stmt_get_column_meta(pdo_stmt_t* stmt, zend_long colno, zval* return_value) {
	if (!stmt->columns || colno < 0 || colno >= stmt->column_count) {
		return FAILURE;
	}
	array_init(return_value);
	add_assoc_str(return_value, "name", zend_string_copy(stmt->columns[colno].name));
	add_assoc_long(return_value, "pdo_type", PDO_PARAM_STR);
	return SUCCESS;
}

/* The bridge answers one rowset per statement, so there is never a second one. */
static int cfwpgsql_stmt_next_rowset(pdo_stmt_t* stmt) {
	return 0;
}

static int cfwpgsql_stmt_cursor_closer(pdo_stmt_t* stmt) {
	cfwpgsql_stmt* S = stmt->driver_data;

	cfwpgsql_stmt_release(S);
	return 1;
}

static int cfwpgsql_stmt_dtor(pdo_stmt_t* stmt) {
	cfwpgsql_stmt* S = stmt->driver_data;

	if (S) {
		cfwpgsql_stmt_release(S);
		zval_ptr_dtor(&S->params);
		if (S->sql) {
			zend_string_release(S->sql);
		}
		efree(S);
		stmt->driver_data = NULL;
	}
	return 1;
}

/* Binds one value for its declared type, as PDO's own driver does. LOB is refused. */
static zval cfwpgsql_bound_value(zval* v, enum pdo_param_type type) {
	zval out;
	zval* d = v;

	ZVAL_DEREF(d);
	if (type == PDO_PARAM_NULL || Z_TYPE_P(d) == IS_NULL) {
		ZVAL_NULL(&out);
	}
	else if (type == PDO_PARAM_INT) {
		ZVAL_LONG(&out, zval_get_long(d));
	}
	else if (type == PDO_PARAM_BOOL) {
		ZVAL_BOOL(&out, zend_is_true(d));
	}
	else {
		ZVAL_STR(&out, zval_get_string(d));
	}
	return out;
}

static int cfwpgsql_param_hook(
	pdo_stmt_t* stmt, struct pdo_bound_param_data* param, enum pdo_param_event event_type
) {
	cfwpgsql_stmt* S = stmt->driver_data;
	zval bound;

	if (event_type != PDO_PARAM_EVT_EXEC_PRE || !param->is_param || param->paramno < 0) {
		return 1;
	}
	if (PDO_PARAM_TYPE(param->param_type) == PDO_PARAM_LOB) {
		pdo_raise_impl_error(
			stmt->dbh, stmt, "IM001", "PDO::PARAM_LOB is not supported by the cfw PostgreSQL driver"
		);
		return 0;
	}
	bound = cfwpgsql_bound_value(&param->parameter, PDO_PARAM_TYPE(param->param_type));
	zend_hash_index_update(Z_ARRVAL(S->params), param->paramno, &bound);
	if (param->paramno + 1 > S->nparams) {
		S->nparams = param->paramno + 1;
	}
	return 1;
}

static const struct pdo_stmt_methods cfwpgsql_stmt_methods = {
	cfwpgsql_stmt_dtor,
	cfwpgsql_stmt_executer,
	cfwpgsql_stmt_fetcher,
	cfwpgsql_stmt_describer,
	cfwpgsql_stmt_get_col,
	cfwpgsql_param_hook,
	NULL, /* set_attribute: no statement attributes */
	NULL, /* get_attribute: no statement attributes */
	cfwpgsql_stmt_get_column_meta,
	cfwpgsql_stmt_next_rowset,
	cfwpgsql_stmt_cursor_closer,
};

static bool cfwpgsql_handle_preparer(
	pdo_dbh_t* dbh, zend_string* sql, pdo_stmt_t* stmt, zval* driver_options
) {
	cfwpgsql_stmt* S = ecalloc(1, sizeof(cfwpgsql_stmt));
	zend_string* rewritten = NULL;
	int ret;

	S->cursor = -1;
	ZVAL_UNDEF(&S->rows);
	ZVAL_UNDEF(&S->columns);
	array_init(&S->params);
	stmt->driver_data = S;
	stmt->methods = &cfwpgsql_stmt_methods;
	stmt->supports_placeholders = PDO_PLACEHOLDER_POSITIONAL;

	ret = pdo_parse_params(stmt, sql, &rewritten);
	if (ret == -1) {
		zval_ptr_dtor(&S->params);
		efree(S);
		stmt->driver_data = NULL;
		return false;
	}
	S->sql = ret == 1 ? rewritten : zend_string_copy(sql);
	return true;
}

static zend_long cfwpgsql_handle_doer(pdo_dbh_t* dbh, const zend_string* sql) {
	zval params, reply;
	zend_long count = -1;

	cfwpgsql_clear(dbh, NULL);
	array_init(&params);
	if (cfwpgsql_exec(dbh, NULL, ZSTR_VAL(sql), ZSTR_LEN(sql), &params, &reply)) {
		count = cfwpgsql_tag_count(Z_ARRVAL(reply));
		zval_ptr_dtor(&reply);
	}
	zval_ptr_dtor(&params);
	return count;
}

/* Quotes a value as a PostgreSQL string literal. With standard_conforming_strings a backslash is an
 * ordinary character, so only the single quote doubles. PARAM_LOB is refused. */
static zend_string* cfwpgsql_handle_quoter(
	pdo_dbh_t* dbh, const zend_string* unquoted, enum pdo_param_type paramtype
) {
	zend_string* out;
	size_t o = 0;

	if (PDO_PARAM_TYPE(paramtype) == PDO_PARAM_LOB) {
		static const char msg[] = "PDO::PARAM_LOB is not supported by the cfw PostgreSQL driver";

		cfwpgsql_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
		return NULL;
	}

	out = zend_string_alloc(2 * ZSTR_LEN(unquoted) + 2, 0);
	ZSTR_VAL(out)[o++] = '\'';
	for (size_t i = 0; i < ZSTR_LEN(unquoted); i++) {
		char c = ZSTR_VAL(unquoted)[i];
		if (c == '\'') {
			ZSTR_VAL(out)[o++] = '\'';
		}
		ZSTR_VAL(out)[o++] = c;
	}
	ZSTR_VAL(out)[o++] = '\'';
	ZSTR_VAL(out)[o] = '\0';
	ZSTR_LEN(out) = o;
	return out;
}

static bool cfwpgsql_txn(pdo_dbh_t* dbh, const char* sql, size_t len) {
	zval reply;

	cfwpgsql_clear(dbh, NULL);
	if (!cfwpgsql_exec(dbh, NULL, sql, len, NULL, &reply)) {
		return false;
	}
	zval_ptr_dtor(&reply);
	return true;
}

static bool cfwpgsql_handle_begin(pdo_dbh_t* dbh) {
	return cfwpgsql_txn(dbh, "BEGIN", sizeof("BEGIN") - 1);
}

static bool cfwpgsql_handle_commit(pdo_dbh_t* dbh) {
	return cfwpgsql_txn(dbh, "COMMIT", sizeof("COMMIT") - 1);
}

static bool cfwpgsql_handle_rollback(pdo_dbh_t* dbh) {
	return cfwpgsql_txn(dbh, "ROLLBACK", sizeof("ROLLBACK") - 1);
}

/* Emulation is refused with an error PDO raises: the driver binds natively. Turning it off is fine.
 */
static bool cfwpgsql_set_attribute(pdo_dbh_t* dbh, zend_long attr, zval* val) {
	switch (attr) {
		case PDO_ATTR_EMULATE_PREPARES:
			if (zend_is_true(val)) {
				static const char msg[] =
					"emulated prepares are not supported by the cfw PostgreSQL driver";

				cfwpgsql_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
				return false;
			}
			return true;
		default: return false;
	}
}

/* currval() of a named sequence, as pdo_pgsql answers. A call without a name has no sequence to
 * read, so it is refused. */
static zend_string* cfwpgsql_handle_last_id(pdo_dbh_t* dbh, const zend_string* name) {
	static const char sql[] = "SELECT currval($1)";
	zval params, reply, *rows, *row, *value;
	zend_string* out = NULL;

	if (!name) {
		cfwpgsql_fail(
			dbh, NULL, 0, "IM001", "lastInsertId needs a sequence name",
			sizeof("lastInsertId needs a sequence name") - 1
		);
		return NULL;
	}
	array_init(&params);
	add_next_index_str(&params, zend_string_copy((zend_string*) name));
	if (cfwpgsql_exec(dbh, NULL, sql, sizeof(sql) - 1, &params, &reply)) {
		rows = cfwpgsql_field(Z_ARRVAL(reply), "rows");
		row = rows ? zend_hash_index_find(Z_ARRVAL_P(rows), 0) : NULL;
		value = row && Z_TYPE_P(row) == IS_ARRAY ? zend_hash_index_find(Z_ARRVAL_P(row), 0) : NULL;
		if (value && Z_TYPE_P(value) == IS_STRING) {
			out = zend_string_copy(Z_STR_P(value));
		}
		zval_ptr_dtor(&reply);
	}
	zval_ptr_dtor(&params);
	return out;
}

static void cfwpgsql_handle_fetch_err(pdo_dbh_t* dbh, pdo_stmt_t* stmt, zval* info) {
	cfwpgsql_dbh* H = dbh->driver_data;

	if (!H->errmsg) {
		return;
	}
	add_next_index_long(info, H->errcode);
	add_next_index_str(info, zend_string_copy(H->errmsg));
}

static int cfwpgsql_get_attribute(pdo_dbh_t* dbh, zend_long attr, zval* val) {
	switch (attr) {
		case PDO_ATTR_SERVER_VERSION:
		case PDO_ATTR_CLIENT_VERSION: {
			static const char sql[] = "SELECT current_setting('server_version')";
			zval reply, *rows, *row, *value;
			int ok = 0;

			if (cfwpgsql_exec(dbh, NULL, sql, sizeof(sql) - 1, NULL, &reply)) {
				rows = cfwpgsql_field(Z_ARRVAL(reply), "rows");
				row = rows ? zend_hash_index_find(Z_ARRVAL_P(rows), 0) : NULL;
				value = row && Z_TYPE_P(row) == IS_ARRAY ? zend_hash_index_find(Z_ARRVAL_P(row), 0)
														 : NULL;
				if (value && Z_TYPE_P(value) == IS_STRING) {
					ZVAL_COPY(val, value);
					ok = 1;
				}
				zval_ptr_dtor(&reply);
			}
			return ok;
		}
		case PDO_ATTR_EMULATE_PREPARES: ZVAL_FALSE(val); return 1;
		default: return 0;
	}
}

static void cfwpgsql_handle_closer(pdo_dbh_t* dbh) {
	cfwpgsql_dbh* H = dbh->driver_data;

	if (!H) {
		return;
	}
	zval_ptr_dtor(&H->host);
	if (H->errmsg) {
		zend_string_release(H->errmsg);
	}
	efree(H);
	dbh->driver_data = NULL;
}

static const struct pdo_dbh_methods cfwpgsql_dbh_methods = {
	cfwpgsql_handle_closer,
	cfwpgsql_handle_preparer,
	cfwpgsql_handle_doer,
	cfwpgsql_handle_quoter,
	cfwpgsql_handle_begin,
	cfwpgsql_handle_commit,
	cfwpgsql_handle_rollback,
	cfwpgsql_set_attribute,
	cfwpgsql_handle_last_id,
	cfwpgsql_handle_fetch_err,
	cfwpgsql_get_attribute,
	NULL, /* check_liveness: the object is always reachable */
	NULL, /* get_driver_methods */
	NULL, /* persistent_shutdown */
	NULL, /* in_transaction: PDO tracks it */
	NULL, /* get_gc */
	NULL, /* scanner: PDO's own parser */
};

static bool cfwpgsql_has_function(const char* name) {
	zval fn;
	bool ok;

	ZVAL_STRING(&fn, name);
	ok = zend_is_callable(&fn, 0, NULL);
	zval_ptr_dtor(&fn);
	return ok;
}

static int cfwpgsql_handle_factory(pdo_dbh_t* dbh, zval* driver_options) {
	cfwpgsql_dbh* H = ecalloc(1, sizeof(cfwpgsql_dbh));
	zval fn, arg, host;
	bool ok;

	dbh->driver_data = H;
	dbh->alloc_own_columns = 1;

	if (dbh->is_persistent) {
		static const char msg[] =
			"persistent connections are not supported by the cfw PostgreSQL driver";

		cfwpgsql_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
		cfwpgsql_handle_closer(dbh);
		return 0;
	}

	if (!cfwpgsql_has_function("cfw_host") || !cfwpgsql_has_function("cfw_call")) {
		static const char msg[] = "the worker's cfw_call helpers are not loaded";

		cfwpgsql_fail(dbh, NULL, 0, "HY000", msg, sizeof(msg) - 1);
		cfwpgsql_handle_closer(dbh);
		return 0;
	}

	ZVAL_UNDEF(&host);
	ZVAL_STRING(&fn, "cfw_host");
	ZVAL_STRING(&arg, "cfwPgExec");
	ok = call_user_function(NULL, NULL, &fn, &host, 1, &arg) == SUCCESS &&
		 zend_is_callable(&host, 0, NULL);
	zval_ptr_dtor(&fn);
	zval_ptr_dtor(&arg);
	if (!ok) {
		static const char msg[] = "no cfwPgExec host bridge is installed";

		zval_ptr_dtor(&host);
		cfwpgsql_fail(dbh, NULL, 0, "HY000", msg, sizeof(msg) - 1);
		cfwpgsql_handle_closer(dbh);
		return 0;
	}
	ZVAL_COPY_VALUE(&H->host, &host);

	/* the DSN is ignored: the Durable Object is the database */
	dbh->methods = &cfwpgsql_dbh_methods;
	return 1;
}

/* the harness builds this driver as cfwpgsql, because PHP builds that ship pdo_pgsql own "pgsql" */
#ifndef CFWPGSQL_DRIVER_NAME
	#define CFWPGSQL_DRIVER_NAME pgsql
#endif
#define CFWPGSQL_STR_(x) #x
#define CFWPGSQL_STR(x) CFWPGSQL_STR_(x)
#define CFWPGSQL_NAME CFWPGSQL_STR(CFWPGSQL_DRIVER_NAME)

const pdo_driver_t pdo_cfwpgsql_driver = {
	CFWPGSQL_NAME, sizeof(CFWPGSQL_NAME) - 1, PDO_DRIVER_API, cfwpgsql_handle_factory
};

PHP_MINIT_FUNCTION(pdo_cfwpgsql) {
	zend_class_entry ce;

	INIT_NS_CLASS_ENTRY(ce, "Pdo", "Pgsql", NULL);
	cfwpgsql_ce = zend_register_internal_class_ex(&ce, php_pdo_get_dbh_ce());
	cfwpgsql_ce->create_object = pdo_dbh_new;

	if (php_pdo_register_driver(&pdo_cfwpgsql_driver) == FAILURE) {
		return FAILURE;
	}
	return php_pdo_register_driver_specific_ce(&pdo_cfwpgsql_driver, cfwpgsql_ce);
}

PHP_MSHUTDOWN_FUNCTION(pdo_cfwpgsql) {
	php_pdo_unregister_driver(&pdo_cfwpgsql_driver);
	return SUCCESS;
}

/* the image's own pdo_pgsql would collide with this module, so the harness overrides the name */
#ifndef CFWPGSQL_MODULE_NAME
	#define CFWPGSQL_MODULE_NAME pdo_pgsql
#endif

zend_module_entry pdo_cfwpgsql_module_entry = {
	STANDARD_MODULE_HEADER,
	CFWPGSQL_STR(CFWPGSQL_MODULE_NAME),
	NULL,
	PHP_MINIT(pdo_cfwpgsql),
	PHP_MSHUTDOWN(pdo_cfwpgsql),
	NULL,
	NULL,
	NULL,
	"0.1.0",
	STANDARD_MODULE_PROPERTIES
};

#ifdef ZEND_COMPILE_DL_EXT
ZEND_GET_MODULE(pdo_cfwpgsql)
#endif
