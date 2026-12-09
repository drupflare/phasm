/* Vectors for cfwmysql_quote_string, the MySQL literal quoter behind src/ext/pdo_cfwmysql. No PHP
 * and no wasm: run by tools/test-pdo-cfwmysql.sh. The expected strings are what
 * mysql_real_escape_string produces with NO_BACKSLASH_ESCAPES off, which is what PDO::quote()
 * returns on pdo_mysql. */

#include "../src/ext/pdo_cfwmysql/cfwmysql_core.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

static void expect(const char* name, const char* in, size_t n, const char* want) {
	char out[256];
	size_t got = cfwmysql_quote_string(in, n, out);

	if (got != strlen(want) || memcmp(out, want, got) != 0) {
		printf(
			"FAIL %s: wrote %zu bytes [%.*s], wanted %zu [%s]\n", name, got, (int) got, out,
			strlen(want), want
		);
		failures++;
		return;
	}
	printf("PASS %s\n", name);
}

int main(void) {
	expect("empty string", "", 0, "''");
	expect("plain ascii is unchanged", "hello world", 11, "'hello world'");
	expect("single quote is backslashed", "it's", 4, "'it\\'s'");
	expect("double quote is backslashed", "say \"hi\"", 8, "'say \\\"hi\\\"'");
	expect("backslash is doubled", "a\\b", 3, "'a\\\\b'");
	expect("newline", "a\nb", 3, "'a\\nb'");
	expect("carriage return", "a\rb", 3, "'a\\rb'");
	expect("NUL is written as \\0", "a\0b", 3, "'a\\0b'");
	expect(
		"ctrl-Z is written as \\Z",
		"a\x1a"
		"b",
		3, "'a\\Zb'"
	);
	expect("tab is kept raw, not escaped", "a\tb", 3, "'a\tb'");
	expect("utf-8 bytes pass through", "caf\xc3\xa9", 5, "'caf\xc3\xa9'");
	expect("embedded length is honoured", "abc\0def", 7, "'abc\\0def'");
	expect("percent and underscore stay raw", "50% _x", 6, "'50% _x'");
	expect("0x text is quoted, not a literal", "0x41", 4, "'0x41'");

	char big[64];
	char out[cfwmysql_quoted_max(sizeof(big))];
	memset(big, '\'', sizeof(big));
	size_t got = cfwmysql_quote_string(big, sizeof(big), out);
	if (got == cfwmysql_quoted_max(sizeof(big))) {
		printf("PASS worst case (every byte escaped) fills its bound exactly\n");
	}
	else {
		printf("FAIL worst case wrote %zu, bound is %zu\n", got, cfwmysql_quoted_max(sizeof(big)));
		failures++;
	}

	return failures == 0 ? 0 : 1;
}
