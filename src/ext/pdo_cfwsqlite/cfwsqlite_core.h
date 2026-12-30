#ifndef CFWSQLITE_CORE_H
#define CFWSQLITE_CORE_H

/* No PHP dependency: tools/test-pdo-cfwsqlite-core.c includes this file on its own. */

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>

typedef struct {
	size_t start;
	size_t len;
	bool call; /* a '(' follows the word, after optional blanks */
} cfwsqlite_word;

static inline bool cfwsqlite_is_word_char(char c) {
	return isalnum((unsigned char) c) || c == '_' || c == '$';
}

/* Skips a quoted run that starts at s[i] and ends with the same quote; a doubled quote stays
 * inside. Returns the index after the run. */
static inline size_t cfwsqlite_skip_quoted(const char* s, size_t n, size_t i, char q) {
	i++;
	while (i < n) {
		if (s[i] == q) {
			if (i + 1 < n && s[i + 1] == q) {
				i += 2;
				continue;
			}
			return i + 1;
		}
		i++;
	}
	return n;
}

/* Finds the next bare word that starts with a letter or underscore, skipping string literals,
 * quoted names and comments. *pos is advanced past the word. */
static inline bool cfwsqlite_next_word(const char* s, size_t n, size_t* pos, cfwsqlite_word* w) {
	size_t i = *pos;

	while (i < n) {
		char c = s[i];

		if (c == '\'' || c == '"' || c == '`') {
			i = cfwsqlite_skip_quoted(s, n, i, c);
			continue;
		}
		if (c == '[') {
			while (i < n && s[i] != ']') {
				i++;
			}
			i++;
			continue;
		}
		if (c == '-' && i + 1 < n && s[i + 1] == '-') {
			while (i < n && s[i] != '\n') {
				i++;
			}
			continue;
		}
		if (c == '/' && i + 1 < n && s[i + 1] == '*') {
			i += 2;
			while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) {
				i++;
			}
			i += 2;
			continue;
		}
		if (isdigit((unsigned char) c)) {
			while (i < n && cfwsqlite_is_word_char(s[i])) {
				i++;
			}
			continue;
		}
		if (isalpha((unsigned char) c) || c == '_') {
			size_t b = i, j;

			while (i < n && cfwsqlite_is_word_char(s[i])) {
				i++;
			}
			j = i;
			while (j < n && isspace((unsigned char) s[j])) {
				j++;
			}
			w->start = b;
			w->len = i - b;
			w->call = j < n && s[j] == '(';
			*pos = i;
			return true;
		}
		i++;
	}
	*pos = n;
	return false;
}

static inline bool cfwsqlite_word_is(const char* s, const cfwsqlite_word* w, const char* lit) {
	size_t len = strlen(lit);

	return w->len == len && strncasecmp(s + w->start, lit, len) == 0;
}

/* true when only blanks and semicolons follow pos */
static inline bool cfwsqlite_trailing_ok(const char* s, size_t n, size_t pos) {
	for (; pos < n; pos++) {
		if (!isspace((unsigned char) s[pos]) && s[pos] != ';') {
			return false;
		}
	}
	return true;
}

/* Rows come back from these; everything else is held or run for its counters. */
static inline bool cfwsqlite_is_read(const char* s, size_t n) {
	size_t pos = 0;
	cfwsqlite_word w;

	if (!cfwsqlite_next_word(s, n, &pos, &w)) {
		return false;
	}
	return cfwsqlite_word_is(s, &w, "select") || cfwsqlite_word_is(s, &w, "pragma") ||
		   cfwsqlite_word_is(s, &w, "explain") || cfwsqlite_word_is(s, &w, "values");
}

/* The message of a SQLITE_CONSTRAINT failure, which PDO reports as SQLSTATE 23000. */
static inline bool cfwsqlite_is_constraint(const char* msg, size_t n) {
	static const char needle[] = "constraint failed";
	size_t len = sizeof(needle) - 1;

	for (size_t i = 0; i + len <= n; i++) {
		if (strncmp(msg + i, needle, len) == 0) {
			return true;
		}
	}
	return false;
}

#endif
