/* A PDO driver named "sqlite". Statements run on the Durable Object's SQLite through the cfwSqlExec
 * and cfwSqlTxn bridges (durabledb's do-sqlite.ts), so no sqlite3 library is linked. Placeholders
 * are bound, never spliced: the values travel as a params list. A transaction is held in this
 * driver until commit, then replayed in one host transaction, because the object refuses BEGIN and
 * COMMIT as SQL. Drupal's own SQLite driver does the same, which is why the host door takes a
 * statement list. Functions Drupal registers through createFunction() are mapped to SQLite
 * built-ins where one exists; a query that calls one that does not is refused by name. */

#include "php.h"
#include "ext/standard/info.h"
#include "ext/pdo/php_pdo.h"
#include "ext/pdo/php_pdo_driver.h"
#include "zend_smart_str.h"
#include "php_pdo_cfwsqlite.h"
#include "cfwsqlite_core.h"

#include <string.h>

/* the most writes one transaction holds; each write replays the held list to get its counters */
#define CFWSQLITE_TX_MAX 100
#define CFWSQLITE_SP_MAX 64

typedef struct {
	zval exec_host; /* cfw_host('cfwSqlExec') */
	zval txn_host;	/* cfw_host('cfwSqlTxn') */
	bool in_tx;
	bool implicit_tx; /* a SAVEPOINT outside a transaction opened it, so its RELEASE commits */
	zval held;		  /* list of ['sql' => ..., 'params' => [...]] written since BEGIN */
	struct {
		zend_string* name;
		zend_long at; /* held writes before this savepoint */
	} sp[CFWSQLITE_SP_MAX];
	size_t nsp;
	HashTable* functions;  /* lowercased names the caller registered */
	HashTable* collations; /* lowercased names the caller registered */
	zend_long insert_id;
	zend_long errcode;
	zend_string* errmsg; /* NULL when the last operation succeeded */
} cfwsqlite_dbh;

typedef struct {
	zend_string* sql;  /* the text sent, with named placeholders rewritten to ? */
	zval params;	   /* bound values, keyed by placeholder position */
	zend_long nparams; /* one more than the highest position bound */
	zval columns;	   /* array of names from a result set; UNDEF otherwise */
	zval rows;		   /* array of row arrays; UNDEF otherwise */
	zend_long nrows;
	zend_long cursor; /* index of the current row; -1 before the first fetch */
} cfwsqlite_stmt;

static zend_class_entry* cfwsqlite_ce;

/* functions and collations Drupal registers, mapped onto the SQLite built-in of the same effect */
static const struct {
	const char* from;
	const char* to;
} cfwsqlite_fn_map[] = {
	{"if", "iif"}, {"substring", "substr"}, {"pow", "pow"}, {"exp", "exp"}, {"length", "length"},
};

static const struct {
	const char* from;
	const char* to;
} cfwsqlite_collation_map[] = {
	{"nocase_utf8", "NOCASE"},
};

static void cfwsqlite_set_state(char* slot, const char* state) {
	memcpy(slot, state, 5);
	slot[5] = '\0';
}

static void cfwsqlite_clear(pdo_dbh_t* dbh, pdo_stmt_t* stmt) {
	cfwsqlite_set_state(dbh->error_code, PDO_ERR_NONE);
	if (stmt) {
		cfwsqlite_set_state(stmt->error_code, PDO_ERR_NONE);
	}
}

static void cfwsqlite_fail(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, zend_long errcode, const char* state, const char* msg,
	size_t len
) {
	cfwsqlite_dbh* H = dbh->driver_data;

	if (H->errmsg) {
		zend_string_release(H->errmsg);
	}
	H->errcode = errcode;
	H->errmsg = zend_string_init(msg, len, 0);

	cfwsqlite_set_state(dbh->error_code, state);
	if (stmt) {
		cfwsqlite_set_state(stmt->error_code, state);
	}
}

static void cfwsqlite_fail_bridge(pdo_dbh_t* dbh, pdo_stmt_t* stmt) {
	static const char msg[] = "the cfw SQLite bridge did not answer";

	cfwsqlite_fail(dbh, stmt, 1, "HY000", msg, sizeof(msg) - 1);
}

static zval* cfwsqlite_field(HashTable* ht, const char* key) {
	return zend_hash_str_find(ht, key, strlen(key));
}

/* Records the bridge's message for a failed reply. A constraint failure is SQLSTATE 23000. */
static void cfwsqlite_fail_reply(pdo_dbh_t* dbh, pdo_stmt_t* stmt, HashTable* ht) {
	zval* err = cfwsqlite_field(ht, "error");
	const char* text = "the cfw SQLite bridge refused the statement";
	size_t len = strlen(text);

	if (err && Z_TYPE_P(err) == IS_STRING) {
		text = Z_STRVAL_P(err);
		len = Z_STRLEN_P(err);
	}
	if (cfwsqlite_is_constraint(text, len)) {
		cfwsqlite_fail(dbh, stmt, 19, "23000", text, len);
	}
	else {
		cfwsqlite_fail(dbh, stmt, 1, "HY000", text, len);
	}
}

static bool cfwsqlite_reply_ok(pdo_dbh_t* dbh, pdo_stmt_t* stmt, HashTable* ht) {
	zval* ok = cfwsqlite_field(ht, "ok");

	if (ok && zend_is_true(ok)) {
		return true;
	}
	cfwsqlite_fail_reply(dbh, stmt, ht);
	return false;
}

/* Sends one request through cfw_call(host, payload). The reply is the decoded bridge answer. */
static bool cfwsqlite_call(zval* host, zval* payload, zval* reply) {
	zval fn, args[2];
	bool ok;

	ZVAL_COPY_VALUE(&args[0], host);
	ZVAL_COPY_VALUE(&args[1], payload);
	ZVAL_STRING(&fn, "cfw_call");

	ZVAL_UNDEF(reply);
	ok = call_user_function(NULL, NULL, &fn, reply, 2, args) == SUCCESS && !EG(exception) &&
		 Z_TYPE_P(reply) == IS_ARRAY;
	if (!ok) {
		zval_ptr_dtor(reply);
		ZVAL_UNDEF(reply);
	}
	zval_ptr_dtor(&fn);
	return ok;
}

/* One statement on the object's SQLite. out receives rows, changes and lastInsertRowid. */
static bool cfwsqlite_exec_call(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, const char* sql, size_t len, zval* params, zval* out
) {
	cfwsqlite_dbh* H = dbh->driver_data;
	zval payload, reply;
	bool ok;

	array_init(&payload);
	add_assoc_stringl_ex(&payload, "sql", sizeof("sql") - 1, (char*) sql, len);
	Z_TRY_ADDREF_P(params);
	add_assoc_zval_ex(&payload, "params", sizeof("params") - 1, params);

	ok = cfwsqlite_call(&H->exec_host, &payload, &reply);
	zval_ptr_dtor(&payload);
	if (!ok) {
		cfwsqlite_fail_bridge(dbh, stmt);
		return false;
	}
	if (!cfwsqlite_reply_ok(dbh, stmt, Z_ARRVAL(reply))) {
		zval_ptr_dtor(&reply);
		return false;
	}
	ZVAL_COPY_VALUE(out, &reply);
	return true;
}

/* The held writes, optionally with one read, replayed in one host transaction. commit false is the
 * speculative path: the host rolls back, and the read is what the caller sees its own writes in. */
static bool cfwsqlite_txn_call(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, zval* statements, bool commit, zval* read, zval* reply
) {
	cfwsqlite_dbh* H = dbh->driver_data;
	zval payload;
	bool ok;

	array_init(&payload);
	Z_TRY_ADDREF_P(statements);
	add_assoc_zval_ex(&payload, "statements", sizeof("statements") - 1, statements);
	add_assoc_bool_ex(&payload, "commit", sizeof("commit") - 1, commit);
	if (read) {
		Z_TRY_ADDREF_P(read);
		add_assoc_zval_ex(&payload, "read", sizeof("read") - 1, read);
	}
	else {
		add_assoc_null_ex(&payload, "read", sizeof("read") - 1);
	}

	ok = cfwsqlite_call(&H->txn_host, &payload, reply);
	zval_ptr_dtor(&payload);
	if (!ok) {
		cfwsqlite_fail_bridge(dbh, stmt);
		return false;
	}
	return cfwsqlite_reply_ok(dbh, stmt, Z_ARRVAL_P(reply));
}

/* Keeps the first `keep` held writes. */
static void cfwsqlite_held_truncate(cfwsqlite_dbh* H, zend_long keep) {
	zval kept, *v;
	zend_long i = 0;

	array_init(&kept);
	ZEND_HASH_FOREACH_VAL(Z_ARRVAL(H->held), v) {
		if (i++ >= keep) {
			break;
		}
		Z_TRY_ADDREF_P(v);
		add_next_index_zval(&kept, v);
	}
	ZEND_HASH_FOREACH_END();
	zval_ptr_dtor(&H->held);
	ZVAL_COPY_VALUE(&H->held, &kept);
}

static void cfwsqlite_sp_drop(cfwsqlite_dbh* H, size_t from) {
	for (size_t i = from; i < H->nsp; i++) {
		zend_string_release(H->sp[i].name);
	}
	H->nsp = from;
}

/* Forgets the transaction: held writes, savepoints and the open flag. */
static void cfwsqlite_end(cfwsqlite_dbh* H) {
	cfwsqlite_sp_drop(H, 0);
	zval_ptr_dtor(&H->held);
	array_init(&H->held);
	H->in_tx = false;
	H->implicit_tx = false;
}

static bool cfwsqlite_commit(pdo_dbh_t* dbh) {
	cfwsqlite_dbh* H = dbh->driver_data;
	zval reply;
	bool ok = true;

	cfwsqlite_clear(dbh, NULL);
	if (!H->in_tx) {
		cfwsqlite_fail(
			dbh, NULL, 1, "25000", "there is no active transaction",
			sizeof("there is no active transaction") - 1
		);
		return false;
	}
	if (zend_hash_num_elements(Z_ARRVAL(H->held)) > 0) {
		ok = cfwsqlite_txn_call(dbh, NULL, &H->held, true, NULL, &reply);
		if (ok) {
			zval_ptr_dtor(&reply);
		}
	}
	/* the host rolled a failed replay back, so the transaction ends either way */
	cfwsqlite_end(H);
	return ok;
}

static bool cfwsqlite_begin(pdo_dbh_t* dbh) {
	cfwsqlite_dbh* H = dbh->driver_data;

	cfwsqlite_clear(dbh, NULL);
	if (H->in_tx) {
		cfwsqlite_fail(
			dbh, NULL, 1, "25001", "there is already a transaction in progress",
			sizeof("there is already a transaction in progress") - 1
		);
		return false;
	}
	H->in_tx = true;
	return true;
}

static bool cfwsqlite_rollback(pdo_dbh_t* dbh) {
	cfwsqlite_dbh* H = dbh->driver_data;

	cfwsqlite_clear(dbh, NULL);
	if (!H->in_tx) {
		cfwsqlite_fail(
			dbh, NULL, 1, "25000", "there is no active transaction",
			sizeof("there is no active transaction") - 1
		);
		return false;
	}
	cfwsqlite_end(H);
	return true;
}

static bool cfwsqlite_handle_begin(pdo_dbh_t* dbh) {
	return cfwsqlite_begin(dbh);
}

static bool cfwsqlite_handle_commit(pdo_dbh_t* dbh) {
	return cfwsqlite_commit(dbh);
}

static bool cfwsqlite_handle_rollback(pdo_dbh_t* dbh) {
	return cfwsqlite_rollback(dbh);
}

static bool cfwsqlite_in_transaction(pdo_dbh_t* dbh) {
	cfwsqlite_dbh* H = dbh->driver_data;

	return H->in_tx;
}

/* Finds the savepoint called name, searching the newest first. Returns -1 when there is none. */
static ssize_t cfwsqlite_sp_find(cfwsqlite_dbh* H, const char* s, size_t len) {
	for (size_t i = H->nsp; i > 0; i--) {
		zend_string* n = H->sp[i - 1].name;

		if (ZSTR_LEN(n) == len && zend_binary_strcasecmp(ZSTR_VAL(n), len, s, len) == 0) {
			return (ssize_t) i - 1;
		}
	}
	return -1;
}

static bool cfwsqlite_savepoint_missing(pdo_dbh_t* dbh, const char* s, size_t len) {
	static const char prefix[] = "no such savepoint: ";
	zend_string* msg = zend_strpprintf(0, "%s%.*s", prefix, (int) len, s);

	cfwsqlite_fail(dbh, NULL, 1, "HY000", ZSTR_VAL(msg), ZSTR_LEN(msg));
	zend_string_release(msg);
	return false;
}

static bool cfwsqlite_savepoint(pdo_dbh_t* dbh, const char* s, size_t len) {
	cfwsqlite_dbh* H = dbh->driver_data;

	if (!H->in_tx) {
		if (!cfwsqlite_begin(dbh)) {
			return false;
		}
		H->implicit_tx = true;
	}
	if (H->nsp == CFWSQLITE_SP_MAX) {
		cfwsqlite_fail(
			dbh, NULL, 1, "HY000", "too many nested savepoints",
			sizeof("too many nested savepoints") - 1
		);
		return false;
	}
	H->sp[H->nsp].name = zend_string_init(s, len, 0);
	H->sp[H->nsp].at = zend_hash_num_elements(Z_ARRVAL(H->held));
	H->nsp++;
	return true;
}

static bool cfwsqlite_release(pdo_dbh_t* dbh, const char* s, size_t len) {
	cfwsqlite_dbh* H = dbh->driver_data;
	ssize_t i;

	cfwsqlite_clear(dbh, NULL);
	i = cfwsqlite_sp_find(H, s, len);
	if (i < 0) {
		return cfwsqlite_savepoint_missing(dbh, s, len);
	}
	cfwsqlite_sp_drop(H, (size_t) i);
	if (H->nsp == 0 && H->implicit_tx) {
		return cfwsqlite_commit(dbh);
	}
	return true;
}

static bool cfwsqlite_rollback_to(pdo_dbh_t* dbh, const char* s, size_t len) {
	cfwsqlite_dbh* H = dbh->driver_data;
	ssize_t i;

	cfwsqlite_clear(dbh, NULL);
	i = cfwsqlite_sp_find(H, s, len);
	if (i < 0) {
		return cfwsqlite_savepoint_missing(dbh, s, len);
	}
	cfwsqlite_held_truncate(H, H->sp[i].at);
	cfwsqlite_sp_drop(H, (size_t) i + 1);
	return true;
}

static bool cfwsqlite_eat(const char* sql, size_t len, size_t* pos, const char* lit) {
	cfwsqlite_word w;
	size_t p = *pos;

	if (!cfwsqlite_next_word(sql, len, &p, &w) || !cfwsqlite_word_is(sql, &w, lit)) {
		return false;
	}
	*pos = p;
	return true;
}

static bool cfwsqlite_malformed(pdo_dbh_t* dbh) {
	cfwsqlite_fail(
		dbh, NULL, 1, "HY000", "malformed transaction statement",
		sizeof("malformed transaction statement") - 1
	);
	return false;
}

static void cfwsqlite_eat_mode(const char* sql, size_t len, size_t* pos) {
	static const char* const modes[] = {"deferred", "immediate", "exclusive"};

	for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		if (cfwsqlite_eat(sql, len, pos, modes[i])) {
			return;
		}
	}
}

/* Runs a transaction-control statement here instead of on the object. Returns false with the error
 * recorded when the statement is one of these and fails. Any other statement returns true with
 * *handled false, and the caller runs it. */
static bool cfwsqlite_txn_stmt(pdo_dbh_t* dbh, const char* sql, size_t len, bool* handled) {
	size_t pos = 0;
	cfwsqlite_word w, name;

	*handled = false;
	if (!cfwsqlite_next_word(sql, len, &pos, &w)) {
		return true;
	}
	if (cfwsqlite_word_is(sql, &w, "begin")) {
		*handled = true;
		cfwsqlite_eat_mode(sql, len, &pos);
		cfwsqlite_eat(sql, len, &pos, "transaction");
		if (!cfwsqlite_trailing_ok(sql, len, pos)) {
			return cfwsqlite_malformed(dbh);
		}
		return cfwsqlite_begin(dbh);
	}
	if (cfwsqlite_word_is(sql, &w, "commit") || cfwsqlite_word_is(sql, &w, "end")) {
		*handled = true;
		cfwsqlite_eat(sql, len, &pos, "transaction");
		if (!cfwsqlite_trailing_ok(sql, len, pos)) {
			return cfwsqlite_malformed(dbh);
		}
		return cfwsqlite_commit(dbh);
	}
	if (cfwsqlite_word_is(sql, &w, "rollback")) {
		*handled = true;
		if (cfwsqlite_eat(sql, len, &pos, "to")) {
			cfwsqlite_eat(sql, len, &pos, "savepoint");
			if (!cfwsqlite_next_word(sql, len, &pos, &name) ||
				!cfwsqlite_trailing_ok(sql, len, pos)) {
				return cfwsqlite_malformed(dbh);
			}
			return cfwsqlite_rollback_to(dbh, sql + name.start, name.len);
		}
		cfwsqlite_eat(sql, len, &pos, "transaction");
		if (!cfwsqlite_trailing_ok(sql, len, pos)) {
			return cfwsqlite_malformed(dbh);
		}
		return cfwsqlite_rollback(dbh);
	}
	if (cfwsqlite_word_is(sql, &w, "savepoint")) {
		*handled = true;
		if (!cfwsqlite_next_word(sql, len, &pos, &name) || !cfwsqlite_trailing_ok(sql, len, pos)) {
			return cfwsqlite_malformed(dbh);
		}
		return cfwsqlite_savepoint(dbh, sql + name.start, name.len);
	}
	if (cfwsqlite_word_is(sql, &w, "release")) {
		*handled = true;
		cfwsqlite_eat(sql, len, &pos, "savepoint");
		if (!cfwsqlite_next_word(sql, len, &pos, &name) || !cfwsqlite_trailing_ok(sql, len, pos)) {
			return cfwsqlite_malformed(dbh);
		}
		return cfwsqlite_release(dbh, sql + name.start, name.len);
	}
	return true;
}

static bool cfwsqlite_is_registered(HashTable* ht, const char* lower, size_t len) {
	zend_string* key = zend_string_init(lower, len, 0);
	bool found = zend_hash_exists(ht, key);

	zend_string_release(key);
	return found;
}

/* The built-in a Drupal function maps to, or NULL. */
static const char* cfwsqlite_fn_target(const char* name, size_t len) {
	for (size_t i = 0; i < sizeof(cfwsqlite_fn_map) / sizeof(cfwsqlite_fn_map[0]); i++) {
		if (strlen(cfwsqlite_fn_map[i].from) == len &&
			strncasecmp(cfwsqlite_fn_map[i].from, name, len) == 0) {
			return cfwsqlite_fn_map[i].to;
		}
	}
	return NULL;
}

static const char* cfwsqlite_collation_target(const char* name, size_t len) {
	for (size_t i = 0; i < sizeof(cfwsqlite_collation_map) / sizeof(cfwsqlite_collation_map[0]);
		 i++) {
		if (strlen(cfwsqlite_collation_map[i].from) == len &&
			strncasecmp(cfwsqlite_collation_map[i].from, name, len) == 0) {
			return cfwsqlite_collation_map[i].to;
		}
	}
	return NULL;
}

/* Rewrites the registered names a statement uses onto their built-ins. A registered function with
 * no built-in is refused by name, when it is called or used as the GLOB or REGEXP operator, which
 * SQLite would otherwise run as its own function. Returns NULL with the error recorded. */
static zend_string* cfwsqlite_rewrite(pdo_dbh_t* dbh, const char* sql, size_t len) {
	cfwsqlite_dbh* H = dbh->driver_data;
	smart_str out = {0};
	size_t pos = 0, copied = 0;
	cfwsqlite_word w;
	bool after_collate = false;

	while (cfwsqlite_next_word(sql, len, &pos, &w)) {
		const char* target = NULL;
		bool registered_fn = false, registered_coll = false;
		char lower[64];

		if (after_collate) {
			after_collate = false;
			if (w.len < sizeof(lower)) {
				memcpy(lower, sql + w.start, w.len);
				zend_str_tolower(lower, w.len);
				registered_coll = cfwsqlite_is_registered(H->collations, lower, w.len);
				if (registered_coll) {
					target = cfwsqlite_collation_target(lower, w.len);
				}
			}
			if (registered_coll && !target) {
				smart_str_free(&out);
				cfwsqlite_fail(
					dbh, NULL, 1, "HY000", "this collation has no SQLite built-in",
					sizeof("this collation has no SQLite built-in") - 1
				);
				return NULL;
			}
		}
		else if (cfwsqlite_word_is(sql, &w, "collate")) {
			after_collate = true;
		}
		else if (w.len < sizeof(lower)) {
			memcpy(lower, sql + w.start, w.len);
			zend_str_tolower(lower, w.len);
			registered_fn = cfwsqlite_is_registered(H->functions, lower, w.len);
			if (registered_fn) {
				target = cfwsqlite_fn_target(lower, w.len);
				if (!target && (w.call || strncmp(lower, "glob", w.len) == 0 ||
								strncmp(lower, "regexp", w.len) == 0)) {
					smart_str_free(&out);
					cfwsqlite_fail(
						dbh, NULL, 1, "HY000",
						"cfw SQLite cannot call this PHP function; it has no built-in",
						sizeof("cfw SQLite cannot call this PHP function; it has no built-in") - 1
					);
					return NULL;
				}
			}
		}

		if (target) {
			smart_str_appendl(&out, sql + copied, w.start - copied);
			smart_str_appends(&out, target);
			copied = w.start + w.len;
		}
	}
	smart_str_appendl(&out, sql + copied, len - copied);
	smart_str_0(&out);
	return smart_str_extract(&out);
}

/* One write inside a transaction: held, then replayed speculatively for its counters. */
static bool cfwsqlite_tx_write(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, const char* sql, size_t len, zval* params, zval* out
) {
	cfwsqlite_dbh* H = dbh->driver_data;
	zval pair, reply, *results, *last;
	zend_long idx;

	if (zend_hash_num_elements(Z_ARRVAL(H->held)) >= CFWSQLITE_TX_MAX) {
		cfwsqlite_fail(
			dbh, stmt, 1105, "HY000", "a transaction holds at most 100 writes on this object",
			sizeof("a transaction holds at most 100 writes on this object") - 1
		);
		return false;
	}

	array_init(&pair);
	add_assoc_stringl_ex(&pair, "sql", sizeof("sql") - 1, (char*) sql, len);
	Z_TRY_ADDREF_P(params);
	add_assoc_zval_ex(&pair, "params", sizeof("params") - 1, params);
	idx = zend_hash_num_elements(Z_ARRVAL(H->held));
	add_next_index_zval(&H->held, &pair);

	if (!cfwsqlite_txn_call(dbh, stmt, &H->held, false, NULL, &reply)) {
		cfwsqlite_held_truncate(H, idx);
		return false;
	}
	results = cfwsqlite_field(Z_ARRVAL(reply), "results");
	last = results && Z_TYPE_P(results) == IS_ARRAY
			   ? zend_hash_index_find(
					 Z_ARRVAL_P(results), zend_hash_num_elements(Z_ARRVAL_P(results)) - 1
				 )
			   : NULL;
	if (!last) {
		zval_ptr_dtor(&reply);
		cfwsqlite_held_truncate(H, idx);
		cfwsqlite_fail_bridge(dbh, stmt);
		return false;
	}
	ZVAL_COPY(out, last);
	zval_ptr_dtor(&reply);
	return true;
}

/* A read inside a transaction sees the held writes through one speculative replay. */
static bool cfwsqlite_tx_read(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, const char* sql, size_t len, zval* params, zval* out
) {
	cfwsqlite_dbh* H = dbh->driver_data;
	zval probe, reply, *result;

	if (zend_hash_num_elements(Z_ARRVAL(H->held)) == 0) {
		return cfwsqlite_exec_call(dbh, stmt, sql, len, params, out);
	}
	array_init(&probe);
	add_assoc_stringl_ex(&probe, "sql", sizeof("sql") - 1, (char*) sql, len);
	Z_TRY_ADDREF_P(params);
	add_assoc_zval_ex(&probe, "params", sizeof("params") - 1, params);

	if (!cfwsqlite_txn_call(dbh, stmt, &H->held, false, &probe, &reply)) {
		zval_ptr_dtor(&probe);
		return false;
	}
	zval_ptr_dtor(&probe);
	result = cfwsqlite_field(Z_ARRVAL(reply), "readResult");
	if (!result || Z_TYPE_P(result) != IS_ARRAY) {
		zval_ptr_dtor(&reply);
		cfwsqlite_fail_bridge(dbh, stmt);
		return false;
	}
	ZVAL_COPY(out, result);
	zval_ptr_dtor(&reply);
	return true;
}

/* Runs one statement and leaves an ExecSqlResult-shaped array in out. Transaction verbs are run
 * here, and a registered function is mapped before anything reaches the object. */
static bool cfwsqlite_execute(
	pdo_dbh_t* dbh, pdo_stmt_t* stmt, const char* sql, size_t len, zval* params, zval* out
) {
	cfwsqlite_dbh* H = dbh->driver_data;
	zend_string* mapped;
	bool handled, ok;

	if (!cfwsqlite_txn_stmt(dbh, sql, len, &handled)) {
		return false;
	}
	if (handled) {
		array_init(out);
		add_assoc_long(out, "changes", 0);
		add_assoc_long(out, "lastInsertRowid", H->insert_id);
		return true;
	}

	mapped = cfwsqlite_rewrite(dbh, sql, len);
	if (!mapped) {
		return false;
	}
	if (!H->in_tx) {
		ok = cfwsqlite_exec_call(dbh, stmt, ZSTR_VAL(mapped), ZSTR_LEN(mapped), params, out);
	}
	else if (cfwsqlite_is_read(ZSTR_VAL(mapped), ZSTR_LEN(mapped))) {
		ok = cfwsqlite_tx_read(dbh, stmt, ZSTR_VAL(mapped), ZSTR_LEN(mapped), params, out);
	}
	else {
		ok = cfwsqlite_tx_write(dbh, stmt, ZSTR_VAL(mapped), ZSTR_LEN(mapped), params, out);
	}
	zend_string_release(mapped);
	if (ok) {
		zval* id = cfwsqlite_field(Z_ARRVAL_P(out), "lastInsertRowid");
		if (id && Z_TYPE_P(id) == IS_LONG && !cfwsqlite_is_read(sql, len)) {
			H->insert_id = Z_LVAL_P(id);
		}
	}
	return ok;
}

static void cfwsqlite_stmt_release(cfwsqlite_stmt* S) {
	zval_ptr_dtor(&S->rows);
	zval_ptr_dtor(&S->columns);
	ZVAL_UNDEF(&S->rows);
	ZVAL_UNDEF(&S->columns);
	S->nrows = 0;
	S->cursor = -1;
}

static zval* cfwsqlite_current_row(cfwsqlite_stmt* S) {
	if (S->cursor < 0 || Z_TYPE(S->rows) != IS_ARRAY) {
		return NULL;
	}
	return zend_hash_index_find(Z_ARRVAL(S->rows), S->cursor);
}

/* The bound values as one list, positions with no value bound filled with NULL. */
static void cfwsqlite_param_list(cfwsqlite_stmt* S, zval* list) {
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

static int cfwsqlite_stmt_executer(pdo_stmt_t* stmt) {
	cfwsqlite_stmt* S = stmt->driver_data;
	zval list, out, *values, *columns, *count;
	HashTable* ht;
	bool is_read;

	cfwsqlite_stmt_release(S);
	cfwsqlite_clear(stmt->dbh, stmt);
	cfwsqlite_param_list(S, &list);

	if (!cfwsqlite_execute(stmt->dbh, stmt, ZSTR_VAL(S->sql), ZSTR_LEN(S->sql), &list, &out)) {
		zval_ptr_dtor(&list);
		/* PDO raises from the statement's state, so a refusal the dbh recorded must reach it */
		cfwsqlite_set_state(stmt->error_code, stmt->dbh->error_code);
		return 0;
	}
	zval_ptr_dtor(&list);
	ht = Z_ARRVAL(out);
	is_read = cfwsqlite_is_read(ZSTR_VAL(S->sql), ZSTR_LEN(S->sql));
	values = cfwsqlite_field(ht, "values");
	columns = cfwsqlite_field(ht, "columns");

	if (values && Z_TYPE_P(values) == IS_ARRAY && columns && Z_TYPE_P(columns) == IS_ARRAY &&
		zend_hash_num_elements(Z_ARRVAL_P(columns)) > 0 &&
		(is_read || zend_hash_num_elements(Z_ARRVAL_P(values)) > 0)) {
		zval* name;

		ZVAL_COPY(&S->rows, values);
		S->nrows = zend_hash_num_elements(Z_ARRVAL(S->rows));
		array_init(&S->columns);
		ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(columns), name) {
			add_next_index_str(
				&S->columns,
				Z_TYPE_P(name) == IS_STRING ? zend_string_copy(Z_STR_P(name)) : ZSTR_EMPTY_ALLOC()
			);
		}
		ZEND_HASH_FOREACH_END();
		stmt->row_count = S->nrows;
		php_pdo_stmt_set_column_count(stmt, (int) zend_hash_num_elements(Z_ARRVAL(S->columns)));
	}
	else {
		count = cfwsqlite_field(ht, "changes");
		stmt->row_count = count && Z_TYPE_P(count) == IS_LONG ? Z_LVAL_P(count) : 0;
		php_pdo_stmt_set_column_count(stmt, 0);
	}

	zval_ptr_dtor(&out);
	return 1;
}

static int cfwsqlite_stmt_fetcher(
	pdo_stmt_t* stmt, enum pdo_fetch_orientation ori, zend_long offset
) {
	cfwsqlite_stmt* S = stmt->driver_data;

	if (ori != PDO_FETCH_ORI_NEXT) {
		pdo_raise_impl_error(stmt->dbh, stmt, "IM001", "cfw SQLite statements fetch forward only");
		return 0;
	}
	if (S->cursor + 1 >= S->nrows) {
		return 0;
	}
	S->cursor++;
	return 1;
}

static int cfwsqlite_stmt_describer(pdo_stmt_t* stmt, int colno) {
	cfwsqlite_stmt* S = stmt->driver_data;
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

/* Values come back as the object stored them, so an INTEGER column is an int, as PDO's own driver
 * returns it when ATTR_STRINGIFY_FETCHES is off. */
static int cfwsqlite_stmt_get_col(
	pdo_stmt_t* stmt, int colno, zval* result, enum pdo_param_type* type
) {
	cfwsqlite_stmt* S = stmt->driver_data;
	zval* row = cfwsqlite_current_row(S);
	zval* value =
		row && Z_TYPE_P(row) == IS_ARRAY ? zend_hash_index_find(Z_ARRVAL_P(row), colno) : NULL;

	if (!value) {
		ZVAL_NULL(result);
		return 1;
	}
	ZVAL_COPY_DEREF(result, value);
	return 1;
}

static int cfwsqlite_stmt_get_column_meta(pdo_stmt_t* stmt, zend_long colno, zval* return_value) {
	if (!stmt->columns || colno < 0 || colno >= stmt->column_count) {
		return FAILURE;
	}
	array_init(return_value);
	add_assoc_str(return_value, "name", zend_string_copy(stmt->columns[colno].name));
	add_assoc_long(return_value, "pdo_type", PDO_PARAM_STR);
	return SUCCESS;
}

/* The object answers one rowset per statement, so there is never a second one. */
static int cfwsqlite_stmt_next_rowset(pdo_stmt_t* stmt) {
	return 0;
}

static int cfwsqlite_stmt_cursor_closer(pdo_stmt_t* stmt) {
	cfwsqlite_stmt* S = stmt->driver_data;

	cfwsqlite_stmt_release(S);
	return 1;
}

static int cfwsqlite_stmt_dtor(pdo_stmt_t* stmt) {
	cfwsqlite_stmt* S = stmt->driver_data;

	if (S) {
		cfwsqlite_stmt_release(S);
		zval_ptr_dtor(&S->params);
		if (S->sql) {
			zend_string_release(S->sql);
		}
		efree(S);
		stmt->driver_data = NULL;
	}
	return 1;
}

/* Binds one value the way PDO's own driver does for its declared type. LOB is refused: the object
 * stores no binary literal through this door. */
static zval cfwsqlite_bound_value(zval* v, enum pdo_param_type type) {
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
		ZVAL_LONG(&out, zend_is_true(d) ? 1 : 0);
	}
	else {
		ZVAL_STR(&out, zval_get_string(d));
	}
	return out;
}

static int cfwsqlite_param_hook(
	pdo_stmt_t* stmt, struct pdo_bound_param_data* param, enum pdo_param_event event_type
) {
	cfwsqlite_stmt* S = stmt->driver_data;
	zval bound;

	if (event_type != PDO_PARAM_EVT_EXEC_PRE || !param->is_param || param->paramno < 0) {
		return 1;
	}
	if (PDO_PARAM_TYPE(param->param_type) == PDO_PARAM_LOB) {
		pdo_raise_impl_error(
			stmt->dbh, stmt, "IM001", "PDO::PARAM_LOB is not supported by the cfw SQLite driver"
		);
		return 0;
	}
	bound = cfwsqlite_bound_value(&param->parameter, PDO_PARAM_TYPE(param->param_type));
	zend_hash_index_update(Z_ARRVAL(S->params), param->paramno, &bound);
	if (param->paramno + 1 > S->nparams) {
		S->nparams = param->paramno + 1;
	}
	return 1;
}

static const struct pdo_stmt_methods cfwsqlite_stmt_methods = {
	cfwsqlite_stmt_dtor,
	cfwsqlite_stmt_executer,
	cfwsqlite_stmt_fetcher,
	cfwsqlite_stmt_describer,
	cfwsqlite_stmt_get_col,
	cfwsqlite_param_hook,
	NULL, /* set_attribute: no statement attributes */
	NULL, /* get_attribute: no statement attributes */
	cfwsqlite_stmt_get_column_meta,
	cfwsqlite_stmt_next_rowset,
	cfwsqlite_stmt_cursor_closer,
};

static bool cfwsqlite_handle_preparer(
	pdo_dbh_t* dbh, zend_string* sql, pdo_stmt_t* stmt, zval* driver_options
) {
	cfwsqlite_stmt* S = ecalloc(1, sizeof(cfwsqlite_stmt));
	zend_string* rewritten = NULL;
	int ret;

	S->cursor = -1;
	ZVAL_UNDEF(&S->rows);
	ZVAL_UNDEF(&S->columns);
	array_init(&S->params);
	stmt->driver_data = S;
	stmt->methods = &cfwsqlite_stmt_methods;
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

static zend_long cfwsqlite_handle_doer(pdo_dbh_t* dbh, const zend_string* sql) {
	zval params, out;
	zend_long count = -1;

	cfwsqlite_clear(dbh, NULL);
	array_init(&params);
	if (cfwsqlite_execute(dbh, NULL, ZSTR_VAL(sql), ZSTR_LEN(sql), &params, &out)) {
		zval* changes = cfwsqlite_field(Z_ARRVAL(out), "changes");

		count = changes && Z_TYPE_P(changes) == IS_LONG ? Z_LVAL_P(changes) : 0;
		zval_ptr_dtor(&out);
	}
	zval_ptr_dtor(&params);
	return count;
}

/* Quotes a value as an SQLite text literal; a single quote doubles. PARAM_LOB is refused. */
static zend_string* cfwsqlite_handle_quoter(
	pdo_dbh_t* dbh, const zend_string* unquoted, enum pdo_param_type paramtype
) {
	zend_string* out;
	size_t o = 0;

	if (PDO_PARAM_TYPE(paramtype) == PDO_PARAM_LOB) {
		static const char msg[] = "PDO::PARAM_LOB is not supported by the cfw SQLite driver";

		cfwsqlite_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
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

/* Emulation is what PDO does when the driver cannot bind, and this one binds, so asking for it is
 * refused with an error PDO raises. Turning it off is what this driver already does. */
static bool cfwsqlite_set_attribute(pdo_dbh_t* dbh, zend_long attr, zval* val) {
	switch (attr) {
		case PDO_ATTR_EMULATE_PREPARES:
			if (zend_is_true(val)) {
				static const char msg[] =
					"emulated prepares are not supported by the cfw SQLite driver";

				cfwsqlite_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
				return false;
			}
			return true;
		default: return false;
	}
}

static zend_string* cfwsqlite_handle_last_id(pdo_dbh_t* dbh, const zend_string* name) {
	cfwsqlite_dbh* H = dbh->driver_data;

	return zend_strpprintf(0, ZEND_LONG_FMT, H->insert_id);
}

static void cfwsqlite_handle_fetch_err(pdo_dbh_t* dbh, pdo_stmt_t* stmt, zval* info) {
	cfwsqlite_dbh* H = dbh->driver_data;

	if (!H->errmsg) {
		return;
	}
	add_next_index_long(info, H->errcode);
	add_next_index_str(info, zend_string_copy(H->errmsg));
}

static int cfwsqlite_get_attribute(pdo_dbh_t* dbh, zend_long attr, zval* val) {
	switch (attr) {
		case PDO_ATTR_SERVER_VERSION:
		case PDO_ATTR_CLIENT_VERSION: {
			zval params, out, *v;
			int ok = 0;

			array_init(&params);
			static const char version_sql[] = "SELECT sqlite_version() AS v";

			if (cfwsqlite_exec_call(
					dbh, NULL, version_sql, sizeof(version_sql) - 1, &params, &out
				)) {
				zval* rows = cfwsqlite_field(Z_ARRVAL(out), "rows");
				zval* row = rows ? zend_hash_index_find(Z_ARRVAL_P(rows), 0) : NULL;

				v = row && Z_TYPE_P(row) == IS_ARRAY ? cfwsqlite_field(Z_ARRVAL_P(row), "v") : NULL;
				if (v && Z_TYPE_P(v) == IS_STRING) {
					ZVAL_COPY(val, v);
					ok = 1;
				}
				zval_ptr_dtor(&out);
			}
			zval_ptr_dtor(&params);
			return ok;
		}
		case PDO_ATTR_EMULATE_PREPARES: ZVAL_FALSE(val); return 1;
		default: return 0;
	}
}

static void cfwsqlite_handle_closer(pdo_dbh_t* dbh) {
	cfwsqlite_dbh* H = dbh->driver_data;

	if (!H) {
		return;
	}
	cfwsqlite_sp_drop(H, 0);
	zval_ptr_dtor(&H->exec_host);
	zval_ptr_dtor(&H->txn_host);
	zval_ptr_dtor(&H->held);
	if (H->functions) {
		zend_hash_destroy(H->functions);
		FREE_HASHTABLE(H->functions);
	}
	if (H->collations) {
		zend_hash_destroy(H->collations);
		FREE_HASHTABLE(H->collations);
	}
	if (H->errmsg) {
		zend_string_release(H->errmsg);
	}
	efree(H);
	dbh->driver_data = NULL;
}

/* Records a name the caller registered. The callback is never called: the object runs no PHP. */
static bool cfwsqlite_register(HashTable* ht, zend_string* name) {
	zend_string* key = zend_string_tolower(name);
	zval t;

	ZVAL_TRUE(&t);
	zend_hash_update(ht, key, &t);
	zend_string_release(key);
	return true;
}

static pdo_dbh_t* cfwsqlite_this(zval* this_zv) {
	return Z_PDO_DBH_P(this_zv);
}

ZEND_BEGIN_ARG_INFO_EX(arginfo_cfwsqlite_create_function, 0, 0, 2)
ZEND_ARG_INFO(0, function_name)
ZEND_ARG_INFO(0, callback)
ZEND_ARG_INFO(0, num_args)
ZEND_ARG_INFO(0, flags)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_INFO_EX(arginfo_cfwsqlite_create_collation, 0, 0, 2)
ZEND_ARG_INFO(0, collation_name)
ZEND_ARG_INFO(0, callback)
ZEND_END_ARG_INFO()

ZEND_FUNCTION(cfwsqlite_create_function) {
	zend_string* name;
	zval* callback;
	zend_long argc = -1, flags = 0;
	pdo_dbh_t* dbh;

	ZEND_PARSE_PARAMETERS_START(2, 4)
	Z_PARAM_STR(name)
	Z_PARAM_ZVAL(callback)
	Z_PARAM_OPTIONAL
	Z_PARAM_LONG(argc)
	Z_PARAM_LONG(flags)
	ZEND_PARSE_PARAMETERS_END();

	if (!zend_is_callable(callback, 0, NULL)) {
		zend_argument_type_error(2, "must be a valid callback");
		RETURN_THROWS();
	}
	dbh = cfwsqlite_this(ZEND_THIS);
	RETURN_BOOL(cfwsqlite_register(((cfwsqlite_dbh*) dbh->driver_data)->functions, name));
}

ZEND_FUNCTION(cfwsqlite_create_collation) {
	zend_string* name;
	zval* callback;
	pdo_dbh_t* dbh;

	ZEND_PARSE_PARAMETERS_START(2, 2)
	Z_PARAM_STR(name)
	Z_PARAM_ZVAL(callback)
	ZEND_PARSE_PARAMETERS_END();

	if (!zend_is_callable(callback, 0, NULL)) {
		zend_argument_type_error(2, "must be a valid callback");
		RETURN_THROWS();
	}
	dbh = cfwsqlite_this(ZEND_THIS);
	RETURN_BOOL(cfwsqlite_register(((cfwsqlite_dbh*) dbh->driver_data)->collations, name));
}

/* Pdo\Sqlite carries the registration methods, as stock pdo_sqlite does. The PDO-class aliases
 * (sqliteCreateFunction and friends) are left out: PHP 8.5 deprecates them, and the target is 8.5.
 */
static const zend_function_entry cfwsqlite_class_methods[] = {ZEND_NAMED_FE(
	createFunction, zif_cfwsqlite_create_function, arginfo_cfwsqlite_create_function
) ZEND_NAMED_FE(createCollation, zif_cfwsqlite_create_collation, arginfo_cfwsqlite_create_collation)
																  PHP_FE_END};

static const struct pdo_dbh_methods cfwsqlite_dbh_methods = {
	cfwsqlite_handle_closer,
	cfwsqlite_handle_preparer,
	cfwsqlite_handle_doer,
	cfwsqlite_handle_quoter,
	cfwsqlite_handle_begin,
	cfwsqlite_handle_commit,
	cfwsqlite_handle_rollback,
	cfwsqlite_set_attribute,
	cfwsqlite_handle_last_id,
	cfwsqlite_handle_fetch_err,
	cfwsqlite_get_attribute,
	NULL, /* check_liveness: the object is always reachable */
	NULL, /* get_driver_methods: the registration methods live on Pdo\Sqlite */
	NULL, /* persistent_shutdown */
	cfwsqlite_in_transaction,
	NULL, /* get_gc */
	NULL, /* scanner: PDO's own parser */
};

static bool cfwsqlite_has_function(const char* name) {
	zval fn;
	bool ok;

	ZVAL_STRING(&fn, name);
	ok = zend_is_callable(&fn, 0, NULL);
	zval_ptr_dtor(&fn);
	return ok;
}

/* Fetches one bridge function from cfw_host(), which the worker installs on the module. */
static bool cfwsqlite_host(const char* name, zval* host) {
	zval fn, arg, out;
	bool ok;

	ZVAL_STRING(&fn, "cfw_host");
	ZVAL_STRING(&arg, name);
	ZVAL_UNDEF(&out);
	ok = call_user_function(NULL, NULL, &fn, &out, 1, &arg) == SUCCESS &&
		 zend_is_callable(&out, 0, NULL);
	zval_ptr_dtor(&fn);
	zval_ptr_dtor(&arg);
	if (!ok) {
		zval_ptr_dtor(&out);
		return false;
	}
	ZVAL_COPY_VALUE(host, &out);
	return true;
}

static int cfwsqlite_handle_factory(pdo_dbh_t* dbh, zval* driver_options) {
	cfwsqlite_dbh* H = ecalloc(1, sizeof(cfwsqlite_dbh));

	dbh->driver_data = H;
	/* PDO describes result columns at execute, so getColumnMeta() before a fetch finds them */
	dbh->alloc_own_columns = 1;
	ZVAL_UNDEF(&H->exec_host);
	ZVAL_UNDEF(&H->txn_host);
	array_init(&H->held);
	H->functions = zend_new_array(0);
	H->collations = zend_new_array(0);

	if (dbh->is_persistent) {
		static const char msg[] =
			"persistent connections are not supported by the cfw SQLite driver";

		cfwsqlite_fail(dbh, NULL, 0, "IM001", msg, sizeof(msg) - 1);
		cfwsqlite_handle_closer(dbh);
		return 0;
	}

	if (!cfwsqlite_has_function("cfw_host") || !cfwsqlite_has_function("cfw_call")) {
		static const char msg[] = "the worker's cfw_call helpers are not loaded";

		cfwsqlite_fail(dbh, NULL, 0, "HY000", msg, sizeof(msg) - 1);
		cfwsqlite_handle_closer(dbh);
		return 0;
	}
	if (!cfwsqlite_host("cfwSqlExec", &H->exec_host) ||
		!cfwsqlite_host("cfwSqlTxn", &H->txn_host)) {
		static const char msg[] = "no cfwSqlExec and cfwSqlTxn host bridges are installed";

		cfwsqlite_fail(dbh, NULL, 0, "HY000", msg, sizeof(msg) - 1);
		cfwsqlite_handle_closer(dbh);
		return 0;
	}

	/* the DSN's path is ignored: the Durable Object is the database */
	dbh->methods = &cfwsqlite_dbh_methods;
	return 1;
}

/* the harness builds this driver as cfwsqlite, because PHP builds that ship pdo_sqlite own "sqlite"
 */
#ifndef CFWSQLITE_DRIVER_NAME
	#define CFWSQLITE_DRIVER_NAME sqlite
#endif
#define CFWSQLITE_STR_(x) #x
#define CFWSQLITE_STR(x) CFWSQLITE_STR_(x)
#define CFWSQLITE_NAME CFWSQLITE_STR(CFWSQLITE_DRIVER_NAME)

const pdo_driver_t pdo_cfwsqlite_driver = {
	CFWSQLITE_NAME, sizeof(CFWSQLITE_NAME) - 1, PDO_DRIVER_API, cfwsqlite_handle_factory
};

PHP_MINIT_FUNCTION(pdo_cfwsqlite) {
	zend_class_entry ce;

	INIT_NS_CLASS_ENTRY(ce, "Pdo", "Sqlite", cfwsqlite_class_methods);
	cfwsqlite_ce = zend_register_internal_class_ex(&ce, php_pdo_get_dbh_ce());
	cfwsqlite_ce->create_object = pdo_dbh_new;

	if (php_pdo_register_driver(&pdo_cfwsqlite_driver) == FAILURE) {
		return FAILURE;
	}
	return php_pdo_register_driver_specific_ce(&pdo_cfwsqlite_driver, cfwsqlite_ce);
}

PHP_MSHUTDOWN_FUNCTION(pdo_cfwsqlite) {
	php_pdo_unregister_driver(&pdo_cfwsqlite_driver);
	return SUCCESS;
}

/* the image's own pdo_sqlite would collide with this module, so the harness overrides the name */
#ifndef CFWSQLITE_MODULE_NAME
	#define CFWSQLITE_MODULE_NAME pdo_sqlite
#endif

zend_module_entry pdo_cfwsqlite_module_entry = {
	STANDARD_MODULE_HEADER,
	CFWSQLITE_STR(CFWSQLITE_MODULE_NAME),
	NULL,
	PHP_MINIT(pdo_cfwsqlite),
	PHP_MSHUTDOWN(pdo_cfwsqlite),
	NULL,
	NULL,
	NULL,
	"0.1.0",
	STANDARD_MODULE_PROPERTIES
};

#ifdef ZEND_COMPILE_DL_EXT
ZEND_GET_MODULE(pdo_cfwsqlite)
#endif
