/* A PDO driver named "mysql". Every statement runs on the Durable Object's MySQL bridge through the
 * `cfw_call` helper in src/site/php/host-helpers.php, so no socket, libmysqlclient or mysqlnd is
 * linked. Prepares are emulated: PDO's own parser substitutes quoted values through the quoter
 * below, because the bridge takes one {sql} string and no bind parameters. */

#include "php.h"
#include "ext/standard/info.h"
#include "ext/pdo/php_pdo.h"
#include "ext/pdo/php_pdo_driver.h"
#include "php_pdo_cfwmysql.h"
#include "cfwmysql_core.h"

#include <string.h>

/* what SELECT VERSION() answers; matches MYSQL_SERVER_VERSION in worker/src/do/mysql-bridge.ts */
#define CFWMYSQL_SERVER_VERSION "8.0.17-drupflare"

/* the mysqlnd values of php_pdo_mysql_int.h, which Pdo\Mysql::ATTR_* carries on PHP 8.4 and later
 */
#define CFWMYSQL_ATTR_USE_BUFFERED_QUERY (PDO_ATTR_DRIVER_SPECIFIC + 0)
#define CFWMYSQL_ATTR_FOUND_ROWS (PDO_ATTR_DRIVER_SPECIFIC + 4)
#define CFWMYSQL_ATTR_MULTI_STATEMENTS (PDO_ATTR_DRIVER_SPECIFIC + 12)

static const struct {
	const char* name;
	zend_long value;
} cfwmysql_class_attrs[] = {
	{"ATTR_USE_BUFFERED_QUERY", 1000},
	{"ATTR_LOCAL_INFILE", 1001},
	{"ATTR_INIT_COMMAND", 1002},
	{"ATTR_COMPRESS", 1003},
	{"ATTR_FOUND_ROWS", 1004},
	{"ATTR_IGNORE_SPACE", 1005},
	{"ATTR_SSL_KEY", 1006},
	{"ATTR_SSL_CERT", 1007},
	{"ATTR_SSL_CA", 1008},
	{"ATTR_SSL_CAPATH", 1009},
	{"ATTR_SSL_CIPHER", 1010},
	{"ATTR_SERVER_PUBLIC_KEY", 1011},
	{"ATTR_MULTI_STATEMENTS", 1012},
	{"ATTR_SSL_VERIFY_SERVER_CERT", 1013},
	{"ATTR_LOCAL_INFILE_DIRECTORY", 1014},
};

typedef struct {
	zval host; /* cfw_host('cfwMysqlExec'), the bridge function */
	zend_long insert_id;
	zend_long errcode;
	zend_string* errmsg; /* NULL when the last operation succeeded */
} cfwmysql_dbh;

typedef struct {
	zval columns; /* array of names from a rows reply; UNDEF otherwise */
	zval rows;	  /* array of row arrays; UNDEF otherwise */
	zend_long nrows;
	zend_long cursor; /* index of the current row; -1 before the first fetch */
} cfwmysql_stmt;

static zend_class_entry* cfwmysql_ce;

/* every SQLSTATE is five characters, checked at the bridge boundary */
static void cfwmysql_set_state(char* slot, const char* state) {
	memcpy(slot, state, 5);
	slot[5] = '\0';
}

static void cfwmysql_clear(pdo_dbh_t* dbh, pdo_stmt_t* stmt) {
	cfwmysql_set_state(dbh->error_code, PDO_ERR_NONE);
	if (stmt) {
		cfwmysql_set_state(stmt->error_code, PDO_ERR_NONE);
	}
}

static void cfwmysql_fail(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, zend_long errcode, const char* state, const char* msg,
	size_t len
) {
	cfwmysql_dbh* H = dbh->driver_data;

	if (H->errmsg) {
		zend_string_release(H->errmsg);
	}
	H->errcode = errcode;
	H->errmsg = zend_string_init(msg, len, 0);

	cfwmysql_set_state(dbh->error_code, state);
	if (stmt) {
		cfwmysql_set_state(stmt->error_code, state);
	}
}

static void cfwmysql_fail_bridge(pdo_dbh_t* dbh, pdo_stmt_t* stmt) {
	static const char msg[] = "the cfw MySQL bridge did not answer";

	cfwmysql_fail(dbh, stmt, 1105, "HY000", msg, sizeof(msg) - 1);
}

static zval* cfwmysql_field(HashTable* ht, const char* key) {
	return zend_hash_str_find(ht, key, strlen(key));
}

static bool cfwmysql_is_kind(HashTable* ht, const char* kind) {
	zval* k = cfwmysql_field(ht, "kind");

	return k && Z_TYPE_P(k) == IS_STRING && strcmp(Z_STRVAL_P(k), kind) == 0;
}

/* Sends one statement through cfw_call(cfw_host('cfwMysqlExec'), ['sql' => $sql]). The reply is
 * the decoded bridge answer. false means no array came back, and the caller reports it. */
static bool cfwmysql_exchange(pdo_dbh_t* dbh, const char* sql, size_t len, zval* reply) {
	cfwmysql_dbh* H = dbh->driver_data;
	zval fn, args[2], payload;
	bool ok;

	array_init(&payload);
	add_assoc_stringl_ex(&payload, "sql", sizeof("sql") - 1, (char*) sql, len);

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

/* Returns false and records the bridge's SQL error or refusal when the reply is not ok. */
static bool cfwmysql_reply_ok(pdo_dbh_t* dbh, pdo_stmt_t* stmt, HashTable* ht) {
	zval* ok = cfwmysql_field(ht, "ok");
	zval *code, *state, *msg;
	zend_long errcode = 1105;
	const char* st = "HY000";
	const char* text = "the cfw MySQL bridge refused the statement";

	if (ok && zend_is_true(ok)) {
		return true;
	}

	code = cfwmysql_field(ht, "errno");
	state = cfwmysql_field(ht, "sqlstate");
	msg = cfwmysql_field(ht, "error");
	if (code && Z_TYPE_P(code) == IS_LONG) {
		errcode = Z_LVAL_P(code);
	}
	if (state && Z_TYPE_P(state) == IS_STRING && Z_STRLEN_P(state) == 5) {
		st = Z_STRVAL_P(state);
	}
	if (msg && Z_TYPE_P(msg) == IS_STRING) {
		text = Z_STRVAL_P(msg);
	}

	cfwmysql_fail(dbh, stmt, errcode, st, text, strlen(text));
	return false;
}

/* Rows for a read, affected rows for a write. A write also records its insert id. */
static zend_long cfwmysql_affected(cfwmysql_dbh* H, HashTable* ht) {
	zval* v;

	if (cfwmysql_is_kind(ht, "write")) {
		zval* id = cfwmysql_field(ht, "insertId");

		if (id && Z_TYPE_P(id) == IS_LONG) {
			H->insert_id = Z_LVAL_P(id);
		}
		v = cfwmysql_field(ht, "affected");
		return v && Z_TYPE_P(v) == IS_LONG ? Z_LVAL_P(v) : 0;
	}
	if (cfwmysql_is_kind(ht, "rows")) {
		v = cfwmysql_field(ht, "rows");
		return v && Z_TYPE_P(v) == IS_ARRAY ? zend_hash_num_elements(Z_ARRVAL_P(v)) : 0;
	}
	return 0;
}

static void cfwmysql_stmt_release(cfwmysql_stmt* S) {
	zval_ptr_dtor(&S->rows);
	zval_ptr_dtor(&S->columns);
	ZVAL_UNDEF(&S->rows);
	ZVAL_UNDEF(&S->columns);
	S->nrows = 0;
	S->cursor = -1;
}

static zval* cfwmysql_current_row(cfwmysql_stmt* S) {
	if (S->cursor < 0 || Z_TYPE(S->rows) != IS_ARRAY) {
		return NULL;
	}
	return zend_hash_index_find(Z_ARRVAL(S->rows), S->cursor);
}

static int cfwmysql_stmt_executer(pdo_stmt_t* stmt) {
	cfwmysql_stmt* S = stmt->driver_data;
	zend_string* sql = stmt->active_query_string ? stmt->active_query_string : stmt->query_string;
	zval reply;
	HashTable* ht;
	zval *rows, *cols;

	cfwmysql_stmt_release(S);
	cfwmysql_clear(stmt->dbh, stmt);

	if (!cfwmysql_exchange(stmt->dbh, ZSTR_VAL(sql), ZSTR_LEN(sql), &reply)) {
		cfwmysql_fail_bridge(stmt->dbh, stmt);
		return 0;
	}

	ht = Z_ARRVAL(reply);
	if (!cfwmysql_reply_ok(stmt->dbh, stmt, ht)) {
		zval_ptr_dtor(&reply);
		return 0;
	}

	if (cfwmysql_is_kind(ht, "rows")) {
		rows = cfwmysql_field(ht, "rows");
		cols = cfwmysql_field(ht, "columns");
		if (!rows || Z_TYPE_P(rows) != IS_ARRAY || !cols || Z_TYPE_P(cols) != IS_ARRAY) {
			cfwmysql_fail(
				stmt->dbh, stmt, 1105, "HY000", "the bridge sent a malformed rows reply",
				sizeof("the bridge sent a malformed rows reply") - 1
			);
			zval_ptr_dtor(&reply);
			return 0;
		}
		ZVAL_COPY(&S->rows, rows);
		ZVAL_COPY(&S->columns, cols);
		S->nrows = zend_hash_num_elements(Z_ARRVAL(S->rows));
		stmt->row_count = S->nrows;
		php_pdo_stmt_set_column_count(stmt, (int) zend_hash_num_elements(Z_ARRVAL(S->columns)));
	}
	else {
		stmt->row_count = cfwmysql_affected(stmt->dbh->driver_data, ht);
		php_pdo_stmt_set_column_count(stmt, 0);
	}

	zval_ptr_dtor(&reply);
	return 1;
}

static int cfwmysql_stmt_fetcher(
	pdo_stmt_t* stmt, enum pdo_fetch_orientation ori, zend_long offset
) {
	cfwmysql_stmt* S = stmt->driver_data;

	if (ori != PDO_FETCH_ORI_NEXT) {
		pdo_raise_impl_error(stmt->dbh, stmt, "IM001", "cfw MySQL statements fetch forward only");
		return 0;
	}
	if (S->cursor + 1 >= S->nrows) {
		return 0;
	}
	S->cursor++;
	return 1;
}

static int cfwmysql_stmt_describer(pdo_stmt_t* stmt, int colno) {
	cfwmysql_stmt* S = stmt->driver_data;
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

/* Every value comes back as a string except NULL, whatever ATTR_STRINGIFY_FETCHES says. */
static int cfwmysql_stmt_get_col(
	pdo_stmt_t* stmt, int colno, zval* result, enum pdo_param_type* type
) {
	cfwmysql_stmt* S = stmt->driver_data;
	zval* row = cfwmysql_current_row(S);
	zval* value = row ? zend_hash_index_find(Z_ARRVAL_P(row), colno) : NULL;

	if (!value || Z_TYPE_P(value) == IS_NULL) {
		ZVAL_NULL(result);
		return 1;
	}
	ZVAL_STR(result, zval_get_string(value));
	return 1;
}

static int cfwmysql_stmt_get_column_meta(pdo_stmt_t* stmt, zend_long colno, zval* return_value) {
	if (!stmt->columns || colno < 0 || colno >= stmt->column_count) {
		return FAILURE;
	}
	array_init(return_value);
	add_assoc_str(return_value, "name", zend_string_copy(stmt->columns[colno].name));
	add_assoc_long(return_value, "pdo_type", PDO_PARAM_STR);
	return SUCCESS;
}

/* The bridge answers one rowset per statement, so there is never a second one. */
static int cfwmysql_stmt_next_rowset(pdo_stmt_t* stmt) {
	return 0;
}

static int cfwmysql_stmt_cursor_closer(pdo_stmt_t* stmt) {
	cfwmysql_stmt* S = stmt->driver_data;

	zval_ptr_dtor(&S->rows);
	ZVAL_UNDEF(&S->rows);
	S->nrows = 0;
	S->cursor = -1;
	return 1;
}

static int cfwmysql_stmt_dtor(pdo_stmt_t* stmt) {
	cfwmysql_stmt* S = stmt->driver_data;

	if (S) {
		cfwmysql_stmt_release(S);
		efree(S);
		stmt->driver_data = NULL;
	}
	return 1;
}

static const struct pdo_stmt_methods cfwmysql_stmt_methods = {
	cfwmysql_stmt_dtor,
	cfwmysql_stmt_executer,
	cfwmysql_stmt_fetcher,
	cfwmysql_stmt_describer,
	cfwmysql_stmt_get_col,
	NULL, /* param_hook: PDO emulates every bind */
	NULL, /* set_attribute: no statement attributes */
	NULL, /* get_attribute: no statement attributes */
	cfwmysql_stmt_get_column_meta,
	cfwmysql_stmt_next_rowset,
	cfwmysql_stmt_cursor_closer,
};

static bool cfwmysql_handle_preparer(
	pdo_dbh_t* dbh, zend_string* sql, pdo_stmt_t* stmt, zval* driver_options
) {
	cfwmysql_stmt* S = ecalloc(1, sizeof(cfwmysql_stmt));

	S->cursor = -1;
	stmt->driver_data = S;
	stmt->methods = &cfwmysql_stmt_methods;
	stmt->supports_placeholders = PDO_PLACEHOLDER_NONE;
	return true;
}

static zend_long cfwmysql_handle_doer(pdo_dbh_t* dbh, const zend_string* sql) {
	zval reply;
	zend_long count = -1;

	cfwmysql_clear(dbh, NULL);
	if (!cfwmysql_exchange(dbh, ZSTR_VAL(sql), ZSTR_LEN(sql), &reply)) {
		cfwmysql_fail_bridge(dbh, NULL);
		return -1;
	}

	if (cfwmysql_reply_ok(dbh, NULL, Z_ARRVAL(reply))) {
		count = cfwmysql_affected(dbh->driver_data, Z_ARRVAL(reply));
	}
	zval_ptr_dtor(&reply);
	return count;
}

/* Quotes a value the way the worker's lexer reads it back. PDO::PARAM_LOB is refused: the bridge
 * has no binary literal, and a 0x or b'' form would reach the translator as an unsupported token.
 */
static zend_string* cfwmysql_handle_quoter(
	pdo_dbh_t* dbh, const zend_string* unquoted, enum pdo_param_type paramtype
) {
	zend_string* out;

	if (paramtype == PDO_PARAM_LOB) {
		static const char msg[] = "PDO::PARAM_LOB is not supported by the cfw MySQL driver";

		cfwmysql_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
		return NULL;
	}

	out = zend_string_alloc(cfwmysql_quoted_max(ZSTR_LEN(unquoted)), 0);
	ZSTR_LEN(out) = cfwmysql_quote_string(ZSTR_VAL(unquoted), ZSTR_LEN(unquoted), ZSTR_VAL(out));
	ZSTR_VAL(out)[ZSTR_LEN(out)] = '\0';
	return out;
}

static bool cfwmysql_run_txn(pdo_dbh_t* dbh, const char* sql, size_t len) {
	zval reply;
	bool ok;

	cfwmysql_clear(dbh, NULL);
	if (!cfwmysql_exchange(dbh, sql, len, &reply)) {
		cfwmysql_fail_bridge(dbh, NULL);
		return false;
	}

	ok = cfwmysql_reply_ok(dbh, NULL, Z_ARRVAL(reply));
	zval_ptr_dtor(&reply);
	return ok;
}

static bool cfwmysql_handle_begin(pdo_dbh_t* dbh) {
	return cfwmysql_run_txn(dbh, "START TRANSACTION", sizeof("START TRANSACTION") - 1);
}

static bool cfwmysql_handle_commit(pdo_dbh_t* dbh) {
	return cfwmysql_run_txn(dbh, "COMMIT", sizeof("COMMIT") - 1);
}

static bool cfwmysql_handle_rollback(pdo_dbh_t* dbh) {
	return cfwmysql_run_txn(dbh, "ROLLBACK", sizeof("ROLLBACK") - 1);
}

/* Only the values Drupal sets are accepted. Emulation and buffering are the only modes the bridge
 * has, so a request for the other one is refused rather than silently ignored. */
static bool cfwmysql_set_attribute(pdo_dbh_t* dbh, zend_long attr, zval* val) {
	switch (attr) {
		case PDO_ATTR_EMULATE_PREPARES:
		case CFWMYSQL_ATTR_USE_BUFFERED_QUERY:
		case CFWMYSQL_ATTR_FOUND_ROWS: return zend_is_true(val);
		case CFWMYSQL_ATTR_MULTI_STATEMENTS: return !zend_is_true(val);
		default: return false;
	}
}

static zend_string* cfwmysql_handle_last_id(pdo_dbh_t* dbh, const zend_string* name) {
	cfwmysql_dbh* H = dbh->driver_data;

	return zend_strpprintf(0, ZEND_LONG_FMT, H->insert_id);
}

static void cfwmysql_handle_fetch_err(pdo_dbh_t* dbh, pdo_stmt_t* stmt, zval* info) {
	cfwmysql_dbh* H = dbh->driver_data;

	if (!H->errmsg) {
		return;
	}
	add_next_index_long(info, H->errcode);
	add_next_index_str(info, zend_string_copy(H->errmsg));
}

static int cfwmysql_get_attribute(pdo_dbh_t* dbh, zend_long attr, zval* val) {
	switch (attr) {
		case PDO_ATTR_SERVER_VERSION: ZVAL_STRING(val, CFWMYSQL_SERVER_VERSION); return 1;
		case PDO_ATTR_EMULATE_PREPARES:
		case CFWMYSQL_ATTR_USE_BUFFERED_QUERY:
		case CFWMYSQL_ATTR_FOUND_ROWS: ZVAL_TRUE(val); return 1;
		case CFWMYSQL_ATTR_MULTI_STATEMENTS: ZVAL_FALSE(val); return 1;
		default: return 0;
	}
}

static void cfwmysql_handle_closer(pdo_dbh_t* dbh) {
	cfwmysql_dbh* H = dbh->driver_data;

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

static const struct pdo_dbh_methods cfwmysql_dbh_methods = {
	cfwmysql_handle_closer,
	cfwmysql_handle_preparer,
	cfwmysql_handle_doer,
	cfwmysql_handle_quoter,
	cfwmysql_handle_begin,
	cfwmysql_handle_commit,
	cfwmysql_handle_rollback,
	cfwmysql_set_attribute,
	cfwmysql_handle_last_id,
	cfwmysql_handle_fetch_err,
	cfwmysql_get_attribute,
	NULL, /* check_liveness: the object is always reachable */
	NULL, /* get_driver_methods */
	NULL, /* persistent_shutdown */
	NULL, /* in_transaction: PDO tracks it */
	NULL, /* get_gc */
	NULL, /* scanner: PDO's own parser */
};

/* Runs USE for the DSN's dbname. The bridge refuses a backtick in a name, and so does this. */
static bool cfwmysql_use_database(pdo_dbh_t* dbh, const char* name) {
	zend_string* sql;
	zval reply;
	bool ok;

	if (strchr(name, '`')) {
		static const char msg[] = "a database name may not contain a backtick";

		cfwmysql_fail(dbh, NULL, 1049, "42000", msg, sizeof(msg) - 1);
		return false;
	}

	sql = zend_strpprintf(0, "USE `%s`", name);
	ok = cfwmysql_exchange(dbh, ZSTR_VAL(sql), ZSTR_LEN(sql), &reply);
	if (!ok) {
		cfwmysql_fail_bridge(dbh, NULL);
	}
	else {
		ok = cfwmysql_reply_ok(dbh, NULL, Z_ARRVAL(reply));
		zval_ptr_dtor(&reply);
	}
	zend_string_release(sql);
	return ok;
}

static bool cfwmysql_has_function(const char* name) {
	zval fn;
	bool ok;

	ZVAL_STRING(&fn, name);
	ok = zend_is_callable(&fn, 0, NULL);
	zval_ptr_dtor(&fn);
	return ok;
}

static int cfwmysql_handle_factory(pdo_dbh_t* dbh, zval* driver_options) {
	cfwmysql_dbh* H = ecalloc(1, sizeof(cfwmysql_dbh));
	struct pdo_data_src_parser vars[] = {{"dbname", NULL, 0}};
	zval fn, arg, host;
	bool ok;

	dbh->driver_data = H;
	/* PDO describes result columns at execute, so getColumnMeta() before a fetch finds them */
	dbh->alloc_own_columns = 1;

	if (dbh->is_persistent) {
		static const char msg[] =
			"persistent connections are not supported by the cfw MySQL driver";

		cfwmysql_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
		cfwmysql_handle_closer(dbh);
		return 0;
	}

	if (!cfwmysql_has_function("cfw_host") || !cfwmysql_has_function("cfw_call")) {
		static const char msg[] = "the worker's cfw_call helpers are not loaded";

		cfwmysql_fail(dbh, NULL, 0, "HY000", msg, sizeof(msg) - 1);
		cfwmysql_handle_closer(dbh);
		return 0;
	}

	ZVAL_UNDEF(&host);
	ZVAL_STRING(&fn, "cfw_host");
	ZVAL_STRING(&arg, "cfwMysqlExec");
	ok = call_user_function(NULL, NULL, &fn, &host, 1, &arg) == SUCCESS &&
		 zend_is_callable(&host, 0, NULL);
	zval_ptr_dtor(&fn);
	zval_ptr_dtor(&arg);
	if (!ok) {
		static const char msg[] = "no cfwMysqlExec host bridge is installed";

		zval_ptr_dtor(&host);
		cfwmysql_fail(dbh, NULL, 0, "HY000", msg, sizeof(msg) - 1);
		cfwmysql_handle_closer(dbh);
		return 0;
	}
	ZVAL_COPY_VALUE(&H->host, &host);

	/* host, port, user and password are ignored: the Durable Object is the address. */
	php_pdo_parse_data_source(dbh->data_source, dbh->data_source_len, vars, 1);
	if (vars[0].optval) {
		ok = cfwmysql_use_database(dbh, vars[0].optval);
		if (vars[0].freeme) {
			efree(vars[0].optval);
		}
		if (!ok) {
			cfwmysql_handle_closer(dbh);
			return 0;
		}
	}

	dbh->methods = &cfwmysql_dbh_methods;
	return 1;
}

const pdo_driver_t pdo_cfwmysql_driver = {PDO_DRIVER_HEADER(mysql), cfwmysql_handle_factory};

PHP_MINIT_FUNCTION(pdo_cfwmysql) {
	zend_class_entry ce;
	size_t i;

	INIT_NS_CLASS_ENTRY(ce, "Pdo", "Mysql", NULL);
	cfwmysql_ce = zend_register_internal_class_ex(&ce, php_pdo_get_dbh_ce());
	cfwmysql_ce->create_object = pdo_dbh_new;

	for (i = 0; i < sizeof(cfwmysql_class_attrs) / sizeof(cfwmysql_class_attrs[0]); i++) {
		zend_declare_class_constant_long(
			cfwmysql_ce, cfwmysql_class_attrs[i].name, strlen(cfwmysql_class_attrs[i].name),
			cfwmysql_class_attrs[i].value
		);
	}

	if (php_pdo_register_driver(&pdo_cfwmysql_driver) == FAILURE) {
		return FAILURE;
	}
	return php_pdo_register_driver_specific_ce(&pdo_cfwmysql_driver, cfwmysql_ce);
}

PHP_MSHUTDOWN_FUNCTION(pdo_cfwmysql) {
	php_pdo_unregister_driver(&pdo_cfwmysql_driver);
	return SUCCESS;
}

zend_module_entry pdo_cfwmysql_module_entry = {
	STANDARD_MODULE_HEADER,
	"pdo_cfwmysql",
	NULL,
	PHP_MINIT(pdo_cfwmysql),
	PHP_MSHUTDOWN(pdo_cfwmysql),
	NULL,
	NULL,
	NULL,
	"0.1.0",
	STANDARD_MODULE_PROPERTIES
};

#ifdef ZEND_COMPILE_DL_EXT
ZEND_GET_MODULE(pdo_cfwmysql)
#endif
