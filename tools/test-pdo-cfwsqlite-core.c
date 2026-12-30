/* Vectors for the statement scanner behind src/ext/pdo_cfwsqlite. No PHP and no wasm: run by
 * tools/test-pdo-cfwsqlite.sh. The scanner has to skip literals, quoted names and comments, or a
 * string that happens to contain "md5(" would refuse a stock Drupal query. */

#include "../src/ext/pdo_cfwsqlite/cfwsqlite_core.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

static void check(const char* name, bool ok) {
	printf("%s %s\n", ok ? "PASS" : "FAIL", name);
	if (!ok) {
		failures++;
	}
}

/* counts the call tokens in sql; *first_is holds when the first one reads as first */
static size_t calls_in(const char* sql, const char* first, bool* first_is) {
	size_t n = strlen(sql), pos = 0, count = 0;
	cfwsqlite_word w;

	*first_is = first == NULL;
	while (cfwsqlite_next_word(sql, n, &pos, &w)) {
		if (!w.call) {
			continue;
		}
		if (count == 0 && first) {
			*first_is = w.len == strlen(first) && strncmp(sql + w.start, first, w.len) == 0;
		}
		count++;
	}
	return count;
}

static bool first_call_is(const char* sql, const char* first) {
	bool is;

	return calls_in(sql, first, &is) == 1 && is;
}

static bool no_calls(const char* sql) {
	bool is;

	return calls_in(sql, NULL, &is) == 0;
}

static bool word_at(const char* sql, size_t at, const char* lit) {
	cfwsqlite_word w = {at, strlen(lit), false};

	return cfwsqlite_word_is(sql, &w, lit);
}

int main(void) {
	cfwsqlite_word w;
	size_t pos = 0;
	const char* begin = "  BEGIN TRANSACTION;";

	check("single-quoted literal hides a call", no_calls("select 'if(' , x"));
	check("doubled quote stays inside the literal", no_calls("select 'it''s md5(x)' from t"));
	check("double-quoted name hides a call", no_calls("select \"concat\"(x) from t"));
	check("backtick name hides a call", no_calls("select `concat(a)` from t"));
	check("bracket name hides a call", no_calls("select [length(x)] from t"));
	check("line comment hides a call", no_calls("-- md5(x)\nselect 1"));
	check("block comment hides a call", no_calls("select 1 /* rand( */"));
	check("number then word is not a call", no_calls("select 1e5, x"));

	check("call before a blank is found", first_call_is("SELECT if (a, b, c)", "if"));
	check("call names keep their case", first_call_is("select Substring(x, 1, 2)", "Substring"));
	check("word inside a word is not split", first_call_is("select mylength(x)", "mylength"));

	check(
		"first word of BEGIN",
		cfwsqlite_next_word(begin, strlen(begin), &pos, &w) && cfwsqlite_word_is(begin, &w, "begin")
	);
	check("word_is is case-insensitive", word_at("Commit", 0, "COMMIT"));
	check(
		"word_is rejects a longer word",
		!cfwsqlite_word_is("commits", &(cfwsqlite_word){0, 7, false}, "commit")
	);
	check("trailing semicolon and blanks are fine", cfwsqlite_trailing_ok("COMMIT ;  ", 10, 6));
	check("trailing word is refused", !cfwsqlite_trailing_ok("COMMIT x", 8, 6));

	check("select reads", cfwsqlite_is_read("  select 1", 10));
	check("pragma reads", cfwsqlite_is_read("PRAGMA table_info(t)", 20));
	check("insert writes", !cfwsqlite_is_read("insert into t values (1)", 25));
	check(
		"with is held as a write",
		!cfwsqlite_is_read("with x as (select 1) insert into t select * from x", 50)
	);

	check(
		"unique constraint is a constraint failure",
		cfwsqlite_is_constraint("UNIQUE constraint failed: t.id", 31)
	);
	check(
		"missing table is not a constraint failure",
		!cfwsqlite_is_constraint("no such table: x", 16)
	);

	printf("%d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
}
