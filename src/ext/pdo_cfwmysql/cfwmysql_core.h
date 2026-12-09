#ifndef CFWMYSQL_CORE_H
#define CFWMYSQL_CORE_H

/* No PHP dependency: tools/test-pdo-cfwmysql-quote.c includes this file on its own. */

#include <stddef.h>

/* every byte may become two, plus the quotes */
static inline size_t cfwmysql_quoted_max(size_t n) {
	return 2 * n + 2;
}

/* Writes a MySQL string literal for in[0..n) into out and returns its length. out must hold
 * cfwmysql_quoted_max(n) bytes. The escapes are the ones the worker's literal decoder
 * (worker/src/db/sql/literal.ts) reads back: \0 \n \r \Z, and a backslash before anything else. */
static inline size_t cfwmysql_quote_string(const char* in, size_t n, char* out) {
	size_t o = 0;
	out[o++] = '\'';
	for (size_t i = 0; i < n; i++) {
		char c = in[i];
		char e;
		switch (c) {
			case '\0': e = '0'; break;
			case '\n': e = 'n'; break;
			case '\r': e = 'r'; break;
			case '\x1a': e = 'Z'; break;
			case '\\':
			case '\'':
			case '"': e = c; break;
			default: out[o++] = c; continue;
		}
		out[o++] = '\\';
		out[o++] = e;
	}
	out[o++] = '\'';
	return o;
}

#endif
