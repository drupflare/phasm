/**
 * The link between PHP's bytes and the host's JavaScript.
 *
 * cfwlink_addr() gives the address and length of a string's bytes, so the host can read them in
 * place. cfwlink_new() gives a fresh zero-filled string the host writes into. cfwlink_slices()
 * builds what preg_match, preg_match_all and preg_split return from the match offsets the host
 * found, so the host never sends a result back through the JSON bridge.
 *
 * MINIT keeps the originals callable as cfw_orig_<name>. zend_disable_functions() runs after MINIT
 * (main/main.c), so a copy made here survives the removal that disable_functions performs. The copy
 * owns its own function name and arg_info because zend_function_dtor() frees both.
 */

#ifdef HAVE_CONFIG_H
	#include "config.h"
#endif

#include "php.h"
#include "zend_exceptions.h"
#include "ext/standard/info.h"
#include <stdio.h>
#include <string.h>

#define CFW_PREG_PATTERN_ORDER 1
#define CFW_PREG_SET_ORDER 2
#define CFW_PREG_OFFSET_CAPTURE 256
#define CFW_PREG_UNMATCHED_AS_NULL 512
#define CFW_SPLIT_NO_EMPTY 1
#define CFW_SPLIT_DELIM_CAPTURE 2
#define CFW_SPLIT_OFFSET_CAPTURE 4

#define CFW_SHAPE_MATCH 0
#define CFW_SHAPE_MATCH_ALL 1
#define CFW_SHAPE_SPLIT 2

static const char* const cfwlink_originals[] = {
	"preg_match",	   "preg_match_all",	  "preg_replace",  "preg_split",
	"preg_last_error", "preg_last_error_msg", "base64_decode", NULL,
};

/* offsets are packed as host-endian int32, which is little-endian on both x86 and wasm32 */
static zend_long cfw_off(const char* p, size_t i) {
	int32_t v;
	memcpy(&v, p + i * 4, 4);
	return v;
}

/* group g of match m; the pair is (start, end), -1 for a group that did not match */
static void cfw_pair(
	const char* off, size_t m, size_t g, size_t groups, zend_long* s, zend_long* e
) {
	size_t base = (m * groups + g) * 2;
	*s = cfw_off(off, base);
	*e = cfw_off(off, base + 1);
}

/* groups up to the last one that matched, as preg_match and set order report them */
static size_t cfw_count(const char* off, size_t m, size_t groups) {
	size_t c = groups;
	zend_long s, e;
	while (c > 1) {
		cfw_pair(off, m, c - 1, groups, &s, &e);
		if (s != -1) break;
		c--;
	}
	return c;
}

static bool cfw_offsets_valid(zend_string* subject, const char* off, size_t pairs) {
	for (size_t i = 0; i < pairs; i++) {
		zend_long s = cfw_off(off, i * 2), e = cfw_off(off, i * 2 + 1);
		if (s == -1 && e == -1) continue;
		if (s < 0 || e < s || (size_t) e > ZSTR_LEN(subject)) return false;
	}
	return true;
}

/* every match has a whole-match pair, and split copies the text between matches, so they are in
 * order */
static bool cfw_matches_valid(const char* off, size_t matches, size_t groups, bool ordered) {
	zend_long last = 0, s, e;
	for (size_t m = 0; m < matches; m++) {
		cfw_pair(off, m, 0, groups, &s, &e);
		if (s < 0 || (ordered && s < last)) return false;
		last = e;
	}
	return true;
}

/* a group's value; an unmatched one is "" or null, with offset -1 */
static void cfw_put_value(
	zval* dst, zend_string* subject, zend_long s, zend_long e, bool as_null, bool offcap
) {
	zval v;
	if (s < 0) {
		if (as_null)
			ZVAL_NULL(&v);
		else
			ZVAL_EMPTY_STRING(&v);
	}
	else {
		ZVAL_STR(&v, zend_string_init(ZSTR_VAL(subject) + s, e - s, 0));
	}
	if (!offcap) {
		ZVAL_COPY_VALUE(dst, &v);
		return;
	}
	array_init(dst);
	add_next_index_zval(dst, &v);
	add_next_index_long(dst, s);
}

/* one preg_match result, or one set-order entry: name key then index key, as populate_subpat_array
 */
static void cfw_match_array(
	zval* dst, zend_string* subject, const char* off, size_t m, size_t groups, zend_string** names,
	size_t count, bool as_null, bool offcap
) {
	array_init(dst);
	for (size_t g = 0; g < count; g++) {
		zend_long s, e;
		zval v;
		cfw_pair(off, m, g, groups, &s, &e);
		cfw_put_value(&v, subject, s, e, as_null, offcap);
		if (names[g]) {
			zend_hash_update(Z_ARRVAL_P(dst), names[g], &v);
			Z_TRY_ADDREF_P(&v);
		}
		zend_hash_index_update(Z_ARRVAL_P(dst), g, &v);
	}
}

/* one piece of preg_split; a piece with start -1 is an unset delimiter group, which PHP reports as
 * "" at -1 */
static void cfw_split_piece(zval* rv, zend_string* subject, zend_long s, zend_long e, bool offcap) {
	zval v;
	if (s < 0)
		ZVAL_EMPTY_STRING(&v);
	else
		ZVAL_STR(&v, zend_string_init(ZSTR_VAL(subject) + s, e - s, 0));
	if (!offcap) {
		add_next_index_zval(rv, &v);
		return;
	}
	zval pair;
	array_init(&pair);
	add_next_index_zval(&pair, &v);
	add_next_index_long(&pair, s);
	add_next_index_zval(rv, &pair);
}

/* input has a name per group (string or null), in group order; returns false if the shape is wrong
 */
static bool cfw_names(HashTable* ht, size_t groups, zend_string** out) {
	for (size_t g = 0; g < groups; g++) {
		zval* z = zend_hash_index_find(ht, g);
		if (!z) return false;
		if (Z_TYPE_P(z) == IS_STRING)
			out[g] = Z_STR_P(z);
		else if (Z_TYPE_P(z) == IS_NULL)
			out[g] = NULL;
		else
			return false;
	}
	return true;
}

/* preg_split's loop, as php_pcre.c runs it; the matches are already the ones the matcher found */
static void cfw_split(
	zval* rv, zend_string* subject, const char* off, size_t matches, size_t groups, zend_long flags,
	zend_long limit
) {
	bool no_empty = flags & CFW_SPLIT_NO_EMPTY;
	bool delim = flags & CFW_SPLIT_DELIM_CAPTURE;
	bool offcap = flags & CFW_SPLIT_OFFSET_CAPTURE;
	zend_long lim = limit == 0 ? -1 : limit;
	zend_long last = 0, s, e;

	array_init(rv);
	for (size_t m = 0; m < matches && (lim == -1 || lim > 1); m++) {
		cfw_pair(off, m, 0, groups, &s, &e);
		if (!no_empty || s != last) {
			cfw_split_piece(rv, subject, last, s, offcap);
			if (lim != -1) lim--;
		}
		if (delim) {
			size_t count = cfw_count(off, m, groups);
			for (size_t g = 1; g < count; g++) {
				zend_long gs, ge;
				cfw_pair(off, m, g, groups, &gs, &ge);
				if (!no_empty || gs != ge) cfw_split_piece(rv, subject, gs, ge, offcap);
			}
		}
		last = e;
	}
	if (!no_empty || last < (zend_long) ZSTR_LEN(subject)) {
		cfw_split_piece(rv, subject, last, ZSTR_LEN(subject), offcap);
	}
}

/**
 * Builds the result of one preg call from match offsets. Returns null, with nothing built, when the
 * input does not describe a match set; the caller then runs the original function.
 *
 * $offsets packs (start, end) int32 pairs, one per group of each match, in group order. $names has
 * one entry per group: the group's name or null. $shape selects preg_match (0), preg_match_all (1)
 * or preg_split (2). $limit applies to preg_split only.
 */
PHP_FUNCTION(cfwlink_slices) {
	zend_string* subject;
	zend_string* offsets;
	HashTable* names_ht;
	zend_long flags, shape;
	zend_long limit = -1;

	ZEND_PARSE_PARAMETERS_START(5, 6)
	Z_PARAM_STR(subject)
	Z_PARAM_STR(offsets)
	Z_PARAM_ARRAY_HT(names_ht)
	Z_PARAM_LONG(flags)
	Z_PARAM_LONG(shape)
	Z_PARAM_OPTIONAL
	Z_PARAM_LONG(limit)
	ZEND_PARSE_PARAMETERS_END();

	size_t groups = zend_hash_num_elements(names_ht);
	size_t len = ZSTR_LEN(offsets);
	if (groups < 1 || len % (groups * 8) != 0 || shape < 0 || shape > CFW_SHAPE_SPLIT)
		RETURN_NULL();

	size_t matches = len / (groups * 8);
	const char* off = ZSTR_VAL(offsets);
	if (!cfw_offsets_valid(subject, off, matches * groups)) RETURN_NULL();
	if (!cfw_matches_valid(off, matches, groups, shape == CFW_SHAPE_SPLIT)) RETURN_NULL();

	zend_string** names = emalloc(sizeof(zend_string*) * groups);
	if (!cfw_names(names_ht, groups, names)) {
		efree(names);
		RETURN_NULL();
	}
	bool as_null = flags & CFW_PREG_UNMATCHED_AS_NULL;
	bool offcap = flags & CFW_PREG_OFFSET_CAPTURE;

	if (shape == CFW_SHAPE_SPLIT) {
		cfw_split(return_value, subject, off, matches, groups, flags, limit);
		efree(names);
		return;
	}

	if (shape == CFW_SHAPE_MATCH) {
		if (matches > 1) {
			efree(names);
			RETURN_NULL();
		}
		if (matches == 0) {
			array_init(return_value);
		}
		else {
			size_t count = as_null ? groups : cfw_count(off, 0, groups);
			cfw_match_array(return_value, subject, off, 0, groups, names, count, as_null, offcap);
		}
		efree(names);
		return;
	}

	array_init(return_value);
	if (flags & CFW_PREG_SET_ORDER) {
		for (size_t m = 0; m < matches; m++) {
			zval item;
			size_t count = as_null ? groups : cfw_count(off, m, groups);
			cfw_match_array(&item, subject, off, m, groups, names, count, as_null, offcap);
			add_next_index_zval(return_value, &item);
		}
	}
	else {
		for (size_t g = 0; g < groups; g++) {
			zval column;
			array_init(&column);
			for (size_t m = 0; m < matches; m++) {
				zend_long s, e;
				zval cell;
				cfw_pair(off, m, g, groups, &s, &e);
				cfw_put_value(&cell, subject, s, e, as_null, offcap);
				add_next_index_zval(&column, &cell);
			}
			if (names[g]) {
				zend_hash_update(Z_ARRVAL_P(return_value), names[g], &column);
				Z_TRY_ADDREF_P(&column);
			}
			zend_hash_index_update(Z_ARRVAL_P(return_value), g, &column);
		}
	}
	efree(names);
}

/* returns [address, length] of the string's bytes; the host reads them in place */
PHP_FUNCTION(cfwlink_addr) {
	zend_string* s;
	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_STR(s)
	ZEND_PARSE_PARAMETERS_END();

	array_init(return_value);
	add_next_index_long(return_value, (zend_long) (uintptr_t) ZSTR_VAL(s));
	add_next_index_long(return_value, (zend_long) ZSTR_LEN(s));
}

/* a new refcount-1 string of $length zero bytes, so the host can write into it without sharing */
PHP_FUNCTION(cfwlink_new) {
	zend_long n;
	ZEND_PARSE_PARAMETERS_START(1, 1)
	Z_PARAM_LONG(n)
	ZEND_PARSE_PARAMETERS_END();

	if (n < 0) {
		zend_argument_value_error(1, "must be greater than or equal to 0");
		RETURN_THROWS();
	}
	zend_string* s = zend_string_alloc(n, 0);
	memset(ZSTR_VAL(s), 0, n + 1);
	RETURN_NEW_STR(s);
}

/* the copy owns what zend_function_dtor() frees: the name, arg_info, attributes and doc comment */
static bool cfwlink_copy_original(const char* name) {
	size_t nlen = strlen(name);
	zend_function* orig = zend_hash_str_find_ptr(CG(function_table), name, nlen);
	if (!orig || orig->type != ZEND_INTERNAL_FUNCTION) return false;

	char key[64];
	int klen = snprintf(key, sizeof key, "cfw_orig_%s", name);
	if (klen < 0 || (size_t) klen >= sizeof key) return false;

	zend_function* copy = pemalloc(sizeof(zend_internal_function), 1);
	memcpy(copy, orig, sizeof(zend_internal_function));
	copy->common.function_name = zend_string_init_interned(key, klen, 1);

	if (orig->internal_function.arg_info &&
		(orig->common.fn_flags & (ZEND_ACC_HAS_RETURN_TYPE | ZEND_ACC_HAS_TYPE_HINTS))) {
		uint32_t n = orig->common.num_args + 1;
		if (orig->common.fn_flags & ZEND_ACC_VARIADIC) n++;
		/* 8.6 renamed the element type, so it is taken from the field */
		__typeof__(copy->internal_function.arg_info) src = orig->internal_function.arg_info - 1;
		for (uint32_t i = 0; i < n; i++) {
			if (ZEND_TYPE_HAS_NAME(src[i].type) || ZEND_TYPE_HAS_LIST(src[i].type)) {
				/* a class-typed argument would need its name addref'd; none of the seven has one */
				return false;
			}
		}
		__typeof__(src) dup = malloc(sizeof(*src) * n);
		memcpy(dup, src, sizeof(*src) * n);
		copy->internal_function.arg_info = dup + 1;
	}
	if (orig->common.doc_comment)
		copy->common.doc_comment = zend_string_copy(orig->common.doc_comment);
	if (orig->common.attributes) {
		GC_ADDREF(orig->common.attributes);
		copy->common.attributes = orig->common.attributes;
	}

	return zend_hash_str_add_ptr(CG(function_table), key, klen, copy) != NULL;
}

PHP_MINIT_FUNCTION(cfwlink) {
	for (size_t i = 0; cfwlink_originals[i]; i++) {
		if (!cfwlink_copy_original(cfwlink_originals[i])) {
			zend_error(
				E_CORE_ERROR, "cfwlink: cannot keep %s() past disable_functions",
				cfwlink_originals[i]
			);
			return FAILURE;
		}
	}
	return SUCCESS;
}

/* hand-written arginfo: without it the engine prints "Missing arginfo" on every startup */
ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_cfwlink_addr, 0, 1, IS_ARRAY, 0)
ZEND_ARG_TYPE_INFO(0, subject, IS_STRING, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_cfwlink_new, 0, 1, IS_STRING, 0)
ZEND_ARG_TYPE_INFO(0, length, IS_LONG, 0)
ZEND_END_ARG_INFO()

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_MASK_EX(arginfo_cfwlink_slices, 0, 5, MAY_BE_ARRAY | MAY_BE_NULL)
ZEND_ARG_TYPE_INFO(0, subject, IS_STRING, 0)
ZEND_ARG_TYPE_INFO(0, offsets, IS_STRING, 0)
ZEND_ARG_TYPE_INFO(0, names, IS_ARRAY, 0)
ZEND_ARG_TYPE_INFO(0, flags, IS_LONG, 0)
ZEND_ARG_TYPE_INFO(0, shape, IS_LONG, 0)
ZEND_ARG_TYPE_INFO_WITH_DEFAULT_VALUE(0, limit, IS_LONG, 0, "-1")
ZEND_END_ARG_INFO()

static const zend_function_entry cfwlink_functions[] = {
	ZEND_FE(cfwlink_addr, arginfo_cfwlink_addr) ZEND_FE(cfwlink_new, arginfo_cfwlink_new)
		ZEND_FE(cfwlink_slices, arginfo_cfwlink_slices) ZEND_FE_END
};

static const zend_module_dep cfwlink_deps[] = {ZEND_MOD_REQUIRED("standard")
												   ZEND_MOD_REQUIRED("pcre") ZEND_MOD_END};

zend_module_entry cfwlink_module_entry = {
	STANDARD_MODULE_HEADER_EX,
	NULL,
	cfwlink_deps,
	"cfwlink",
	cfwlink_functions,
	PHP_MINIT(cfwlink),
	NULL,
	NULL,
	NULL,
	NULL,
	"0.1",
	STANDARD_MODULE_PROPERTIES
};

#ifdef ZEND_COMPILE_DL_EXT
ZEND_GET_MODULE(cfwlink)
#endif
