/*
 *  What a filter says of the file it reads, for the page: a JSON text set as
 *  the string property "Metadata" of its output pid, which the solver hands
 *  to the tag (metadata() in the page).
 *
 *    { "common": { "make": ..., "date": ... },     the same names in every filter
 *      "<standard>": { ... },                      the fields of the file, as its standard names them
 *      "blobs": [ { "name": ..., "size": ... } ],  what is too large to be in the answer
 *      "contents": { ... } }                       what the file holds, see json_contents()
 *
 *  A growing text buffer, and the escaping JSON asks for. Nothing here depends
 *  on GPAC, so what uses it builds natively too. An allocation failure marks
 *  the text as failed: whoever sends it checks "failed" once, at the end.
 *
 *  Copyright (c) 2026 Bevara Technologies, LLC, LGPL-3.0-or-later.
 */

#ifndef _META_JSON_H_
#define _META_JSON_H_

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct
{
	char *text;
	size_t len, cap;
	int failed;
} JSONText;

static inline void json_bytes(JSONText *j, const char *s, size_t n)
{
	if (j->failed)
		return;
	if (j->len + n + 1 > j->cap)
	{
		size_t cap = (j->len + n + 1) * 2;
		char *bigger = (char *)realloc(j->text, cap);
		if (!bigger)
		{
			j->failed = 1;
			return;
		}
		j->text = bigger;
		j->cap = cap;
	}
	memcpy(j->text + j->len, s, n);
	j->len += n;
	j->text[j->len] = 0;
}

static inline void json_put(JSONText *j, const char *s)
{
	json_bytes(j, s, strlen(s));
}

static inline void json_free(JSONText *j)
{
	free(j->text);
	memset(j, 0, sizeof(*j));
}

/* a comma, unless what comes next is the first of its object or array */
static inline void json_comma(JSONText *j)
{
	char last = j->len ? j->text[j->len - 1] : 0;
	if (last && last != '{' && last != '[' && last != ':')
		json_put(j, ",");
}

/* the length of the UTF-8 sequence that starts at s, 0 if it is not one
 * (overlong forms, surrogates and values over U+10FFFF included) */
static inline size_t json_utf8_length(const unsigned char *s, size_t n)
{
	size_t len = s[0] < 0x80 ? 1 : s[0] >= 0xC2 && s[0] < 0xE0 ? 2 : (s[0] & 0xF0) == 0xE0 ? 3 : s[0] >= 0xF0 && s[0] < 0xF5 ? 4 : 0, i;
	if (!len || len > n)
		return 0;
	for (i = 1; i < len; i++)
		if ((s[i] & 0xC0) != 0x80)
			return 0;
	if ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] > 0x9F) || (s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] > 0x8F))
		return 0;
	return len;
}

static inline int json_is_utf8(const unsigned char *s, size_t n)
{
	size_t i = 0;
	while (i < n)
	{
		size_t l = json_utf8_length(s + i, n - i);
		if (!l)
			return 0;
		i += l;
	}
	return 1;
}

/* A string value. The bytes are UTF-8, or one character each (ISO 8859-1)
 * when latin1 is set. */
static inline void json_string(JSONText *j, const char *text, size_t n, int latin1)
{
	const unsigned char *s = (const unsigned char *)text;
	size_t i;
	json_put(j, "\"");
	for (i = 0; i < n; i++)
	{
		char out[8];
		if (s[i] == '"' || s[i] == '\\')
			snprintf(out, sizeof(out), "\\%c", s[i]);
		else if (s[i] < 0x20 || s[i] == 0x7F || (s[i] >= 0x80 && latin1))
			snprintf(out, sizeof(out), "\\u%04X", s[i]);
		else
		{
			out[0] = (char)s[i];
			out[1] = 0;
		}
		json_put(j, out);
	}
	json_put(j, "\"");
}

/* The name of a member, with the comma before it if one is needed. */
static inline void json_key(JSONText *j, const char *name)
{
	json_comma(j);
	json_string(j, name, strlen(name), 0);
	json_put(j, ":");
}

/* 17 significant digits give a double back exactly; fewer are used when they
 * do too, so that 0.1 does not read 0.10000000000000001. JSON has no infinity
 * and no NaN: the caller filters them out. */
static inline void json_number(JSONText *j, double v)
{
	char out[40];
	int digits;
	for (digits = 15; digits <= 17; digits++)
	{
		snprintf(out, sizeof(out), "%.*g", digits, v);
		if (strtod(out, NULL) == v)
			break;
	}
	json_put(j, out);
}

/* { "name": ..., "size": ... }, an entry of "blobs" */
static inline void json_blob(JSONText *blobs, const char *name, size_t size)
{
	json_comma(blobs);
	json_put(blobs, "{");
	json_key(blobs, "name");
	json_string(blobs, name, strlen(name), 0);
	json_key(blobs, "size");
	json_number(blobs, (double)size);
	json_put(blobs, "}");
}

/* The start of the member "contents": what the file holds, for contents() in
 * the page.
 *
 *    "contents": { "kind": "frame", "count": 120,   how many, and of what kind
 *                  "item": 3, "main": 1,            the one that leaves with this text, and
 *                                                   the one shown when none is asked for
 *                  "width": 512, "height": 512,     what all of them have in common
 *                  "list": [ { "name": "iv" }, ... ],   what is particular to each, in order
 *                  "shown": { "width": ... } }      what is known of "item" only
 *
 * Items are counted from 1. item is 0 when the one asked for is not in the
 * file: the text then leaves without a picture, and the page can tell why.
 * count is 0, and left out, when finding it out would cost too much. The
 * caller adds the members it has, and closes the object. */
static inline void json_contents(JSONText *j, const char *kind, unsigned int count, unsigned int item, unsigned int main)
{
	json_key(j, "contents");
	json_put(j, "{");
	json_key(j, "kind");
	json_string(j, kind, strlen(kind), 0);
	if (count)
	{
		json_key(j, "count");
		json_number(j, count);
	}
	json_key(j, "item");
	json_number(j, item);
	json_key(j, "main");
	json_number(j, main);
}

/* Whether s is made of the characters of set only: strspn(), which the minimal
 * solvers do not export to the filters. */
static inline int json_only(const char *s, const char *set)
{
	while (*s && strchr(set, *s))
		s++;
	return !*s;
}

#endif
