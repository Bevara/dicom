/*
 *  The attributes of a DICOM data set as JSON, in the DICOM JSON model
 *  (PS3.18, F.2): "00100010": {"vr": "PN", "Value": [{"Alphabetic": "..."}]}.
 *  See dcm_metadata() in dcm_parse.h.
 *
 *  - The file meta information (group 0002), the group lengths and the pixels
 *    are not part of it, as the model has it.
 *  - Binary values (OB, OW, UN...), and numeric ones over 1 KB such as lookup
 *    tables, are listed in "blobs" with their size instead: "dicom/00282000"
 *    for an ICC profile, "dicom/00880200/0/00282000" inside a sequence.
 *  - Text comes out as UTF-8 when the file declares ASCII, ISO 8859-1 or
 *    UTF-8. The other character sets of Specific Character Set (0008,0005)
 *    need tables that every browser has and this module would have to carry:
 *    such a value leaves as {"vr": ..., "raw": <one character per byte>,
 *    "charset": <the attribute>}, and the tag converts it (TextDecoder).
 *
 *  Copyright (c) 2026 Bevara Technologies, LLC, LGPL-3.0-or-later.
 */

#include "dcm_parse.h"
#include "dcm_reader.h"
#include "dcm_dict.h"
#include "meta_json.h"

#define MAX_NUMERIC 1024   /* bytes of a numeric value given in full */
#define MAX_DEPTH 32       /* sequences inside sequences */

typedef struct
{
	JSONText out, blobs;
	int pixel_signed;
	char path[512];        /* of the item being read, for the names of the blobs */

	/* what goes to "common", from the data set itself, not its sequences */
	struct { const unsigned char *v; unsigned int len; } date[3], time[3], date_time, zone, make, model;
	char charset[128];     /* of the data set */
} JSONWriter;

/* ---- value representations ---- */

static const char *dictionary_vr(unsigned int group, unsigned int element, int pixel_signed)
{
	unsigned int g, i, last;
	if (group & 1)   /* private: only the names of its creators are known */
		return element >= 0x10 && element <= 0xFF ? "LO" : "UN";
	if ((group & 0xFF00) == 0x5000 || (group & 0xFF00) == 0x6000)
		if (group < 0x5020 || group >= 0x6000)
			group &= 0xFF00;
	for (g = 0; dict_group[g].group < group; g++)
		;
	if (dict_group[g].group != group || group == 0xFFFF)
		return "UN";
	last = dict_group[g + 1].first;
	for (i = dict_group[g].first; i < last; i++)
		if (dict_element[i] == element)
		{
			const char *vr = dict_vr[dict_vr_of[i]];
			return strcmp(vr, "XS") ? vr : pixel_signed ? "SS" : "US";
		}
	return "UN";
}

static int one_of(const char *vr, const char *list)
{
	for (; *list; list += 3)
		if (vr[0] == list[0] && vr[1] == list[1])
			return 1;
	return 0;
}

/* ---- text ---- */

/* Specific Character Set applies to these; the others are ASCII */
#define TEXT_VRS "SH LO UC PN ST LT UT "

/* 0: ISO 8859-1, which holds ASCII; 1: UTF-8; 2: left to the tag */
static int charset_kind(const char *charset)
{
	if (!charset[0] || !strcmp(charset, "ISO_IR 6") || !strcmp(charset, "ISO_IR 100"))
		return 0;
	return !strcmp(charset, "ISO_IR 192") ? 1 : 2;
}

static void trim(const unsigned char **v, unsigned int *len, int leading)
{
	while (*len && ((*v)[*len - 1] == ' ' || (*v)[*len - 1] == 0))
		(*len)--;
	while (leading && *len && **v == ' ')
	{
		(*v)++;
		(*len)--;
	}
}

static int needs_charset(const char *charset, const unsigned char *v, unsigned int len)
{
	unsigned int i;
	if (charset_kind(charset) != 2)
		return 0;
	for (i = 0; i < len; i++)
		if (v[i] >= 0x80 || v[i] == 0x1B)
			return 1;
	return 0;
}

static void put_text(JSONText *j, const char *charset, const unsigned char *v, unsigned int len)
{
	/* bytes that are not the UTF-8 the file announces are shown as ISO 8859-1 */
	int utf8 = charset_kind(charset) == 1 && json_is_utf8(v, len);
	json_string(j, (const char *)v, len, !utf8);
}

static void put_raw(JSONText *j, const char *charset, const unsigned char *v, unsigned int len)
{
	json_key(j, "raw");
	json_string(j, (const char *)v, len, 1);
	json_key(j, "charset");
	json_string(j, charset, strlen(charset), 1);
}

static void put_person_name(JSONText *j, const char *charset, const unsigned char *v, unsigned int len)
{
	static const char *groups[] = {"Alphabetic", "Ideographic", "Phonetic"};
	unsigned int start = 0, i, g = 0;
	json_put(j, "{");
	for (i = 0; i <= len && g < 3; i++)
		if (i == len || v[i] == '=')
		{
			if (i > start)
			{
				json_key(j, groups[g]);
				put_text(j, charset, v + start, i - start);
			}
			start = i + 1;
			g++;
		}
	json_put(j, "}");
}

/* IS and DS: numbers written as text. One that JSON cannot hold as a number
 * stays the text it is, which the model allows. */
static void put_number_text(JSONText *j, const unsigned char *v, unsigned int len)
{
	char buf[64], *end;
	double d;
	if (len < sizeof(buf))
	{
		memcpy(buf, v, len);
		buf[len] = 0;
		if (json_only(buf, "0123456789+-.eE"))
		{
			d = strtod(buf, &end);
			if (!*end && isfinite(d))
			{
				json_number(j, d);
				return;
			}
		}
	}
	json_string(j, (const char *)v, len, 1);
}

static void put_text_values(JSONWriter *w, const char *vr, const char *charset, const unsigned char *v, unsigned int len)
{
	JSONText *j = &w->out;
	int text = one_of(vr, TEXT_VRS);
	int single = one_of(vr, "ST LT UT UR ");
	int leading = one_of(vr, "AE CS DS IS LO SH ");
	unsigned int start = 0, i;

	trim(&v, &len, 0);
	if (!len)
		return;
	if (text && needs_charset(charset, v, len))
	{
		put_raw(j, charset, v, len);
		return;
	}
	json_key(j, "Value");
	json_put(j, "[");
	for (i = 0; i <= len; i++)
		if (i == len || (v[i] == '\\' && !single))
		{
			const unsigned char *s = v + start;
			unsigned int n = i - start;
			trim(&s, &n, leading);
			json_comma(j);
			if (!n)
				json_put(j, "null");
			else if (vr[0] == 'P')
				put_person_name(j, charset, s, n);
			else if (one_of(vr, "IS DS "))
				put_number_text(j, s, n);
			else
				put_text(j, text ? charset : "", s, n);
			start = i + 1;
		}
	json_put(j, "]");
}

/* ---- numbers ---- */

static unsigned int number_size(const char *vr)
{
	if (one_of(vr, "US SS "))
		return 2;
	if (one_of(vr, "UL SL FL AT "))
		return 4;
	return one_of(vr, "FD SV UV ") ? 8 : 0;
}

static void put_numbers(JSONWriter *w, const char *vr, const DCMReader *r, const DCMElement *e)
{
	JSONText *j = &w->out;
	unsigned int size = number_size(vr), i;
	int big = r->big_endian;
	if (e->length < size)
		return;
	json_key(j, "Value");
	json_put(j, "[");
	for (i = 0; i + size <= e->length; i += size)
	{
		const unsigned char *p = r->data + e->value + i;
		char text[32];
		json_comma(j);
		if (size == 2)
		{
			unsigned int v = dcm_u16(p, big);
			json_number(j, vr[0] == 'S' ? (double)(short)v : (double)v);
		}
		else if (vr[0] == 'A')   /* AT, a tag: two 16-bit values */
		{
			snprintf(text, sizeof(text), "\"%04X%04X\"", dcm_u16(p, big), dcm_u16(p + 2, big));
			json_put(j, text);
		}
		else if (size == 4)
		{
			unsigned int v = dcm_u32(p, big);
			float f;
			memcpy(&f, &v, 4);
			if (vr[0] != 'F')
				json_number(j, vr[0] == 'S' ? (double)(int)v : (double)v);
			else if (isfinite(f))
				json_number(j, f);
			else
				json_put(j, isnan(f) ? "\"NaN\"" : f > 0 ? "\"Infinity\"" : "\"-Infinity\"");
		}
		else
		{
			unsigned long long hi = dcm_u32(big ? p : p + 4, big), lo = dcm_u32(big ? p + 4 : p, big), v = hi << 32 | lo;
			double d;
			memcpy(&d, &v, 8);
			if (vr[0] == 'F')
			{
				if (isfinite(d))
					json_number(j, d);
				else
					json_put(j, isnan(d) ? "\"NaN\"" : d > 0 ? "\"Infinity\"" : "\"-Infinity\"");
			}
			else
			{
				/* a string beyond what a double holds exactly, as the model has it */
				int exact = vr[0] == 'S' ? (long long)v < (1ll << 53) && (long long)v > -(1ll << 53) : v < (1ull << 53);
				snprintf(text, sizeof(text), vr[0] == 'S' ? (exact ? "%lld" : "\"%lld\"") : (exact ? "%llu" : "\"%llu\""), v);
				json_put(j, text);
			}
		}
	}
	json_put(j, "]");
}

/* ---- the data set ---- */

static int put_data_set(JSONWriter *w, DCMReader *r, size_t end, const char *charset, int depth);

/* The items of a sequence, whose header has just been read. */
static int put_sequence(JSONWriter *w, DCMReader *r, const DCMElement *e, const char *charset, int depth)
{
	size_t end = e->length == DCM_UNDEFINED ? r->size : e->value + e->length;
	size_t path_len = strlen(w->path);
	unsigned int count = 0;
	int ok = 1;

	if (depth >= MAX_DEPTH)
		return 0;
	while (ok && r->pos < end)
	{
		DCMElement item;
		if (!dcm_next_element(r, &item) || item.group != 0xFFFE)
			ok = 0;
		else if (item.element == 0xE0DD)
			break;
		else
		{
			size_t item_end = item.length == DCM_UNDEFINED ? end : item.value + item.length;
			if (!count)
			{
				json_key(&w->out, "Value");
				json_put(&w->out, "[");
			}
			snprintf(w->path + path_len, sizeof(w->path) - path_len, "/%u/", count++);
			json_comma(&w->out);
			json_put(&w->out, "{");
			ok = item_end <= end && put_data_set(w, r, item_end, charset, depth + 1);
			json_put(&w->out, "}");
		}
	}
	if (count)
		json_put(&w->out, "]");
	w->path[path_len] = 0;
	return ok;
}

static void note_common(JSONWriter *w, unsigned int tag, const unsigned char *v, unsigned int len)
{
#define KEEP(_to) do { w->_to.v = v; w->_to.len = len; } while (0)
	trim(&v, &len, 1);
	if (!len)
		return;
	switch (tag)
	{
	case 0x0008002A: KEEP(date_time); break;   /* Acquisition DateTime */
	case 0x00080022: KEEP(date[0]); break;     /* Acquisition Date, then Time */
	case 0x00080032: KEEP(time[0]); break;
	case 0x00080023: KEEP(date[1]); break;     /* Content Date, then Time */
	case 0x00080033: KEEP(time[1]); break;
	case 0x00080020: KEEP(date[2]); break;     /* Study Date, then Time */
	case 0x00080030: KEEP(time[2]); break;
	case 0x00080201: KEEP(zone); break;        /* Timezone Offset From UTC */
	case 0x00080070: KEEP(make); break;        /* Manufacturer */
	case 0x00081090: KEEP(model); break;       /* Manufacturer's Model Name */
	default: break;
	}
#undef KEEP
}

/* The elements from the reader's position up to end, or to the delimiter of
 * the item they are in. 0 if the data set is broken there: what was read
 * until then is kept, and the walk stops. */
static int put_data_set(JSONWriter *w, DCMReader *r, size_t end, const char *charset, int depth)
{
	DCMElement e;
	char own_charset[128];

	while (r->pos < end)
	{
		const unsigned char *v;
		char key[16], vr[3];
		int ok = 1;

		if (!dcm_next_element(r, &e))
			return 0;
		if (e.group == 0xFFFE)
			return e.element == 0xE00D;
		if (e.length != DCM_UNDEFINED && e.value + e.length > end)
			return 0;
		v = r->data + e.value;

		/* padding, group lengths, and the pixels in all their forms */
		if (e.element == 0 || e.group == 0xFFFC ||
		    (e.group == 0x7FE0 && (e.element == 0x0008 || e.element == 0x0009 || e.element == 0x0010)))
		{
			if (e.length != DCM_UNDEFINED)
				r->pos += e.length;
			else if (!dcm_skip_undefined(r, 0))
				return 0;
			continue;
		}

		/* The representation: the file's, or the dictionary's when the file
		 * does not give it, or could not (UN, PS3.5 6.2.2). */
		strcpy(vr, e.vr);
		if (vr[0] < 'A' || vr[0] > 'Z' || vr[1] < 'A' || vr[1] > 'Z' || !strcmp(vr, "UN"))
			strcpy(vr, dictionary_vr(e.group, e.element, w->pixel_signed));
		if (e.length == DCM_UNDEFINED)
			strcpy(vr, "SQ");   /* pixels aside, nothing else has one */

		snprintf(key, sizeof(key), "%04X%04X", e.group, e.element);
		if (!strcmp(vr, "SQ"))
		{
			DCMReader inside = *r;
			size_t path_len = strlen(w->path);
			/* what is known as UN is in implicit VR little endian */
			if (!strcmp(e.vr, "UN"))
				inside.explicit_vr = inside.big_endian = 0;
			json_key(&w->out, key);
			json_put(&w->out, "{\"vr\":\"SQ\"");
			snprintf(w->path + path_len, sizeof(w->path) - path_len, "%s", key);
			ok = put_sequence(w, &inside, &e, charset, depth);
			w->path[path_len] = 0;
			json_put(&w->out, "}");
			if (!ok && e.length == DCM_UNDEFINED)
				return 0;
			r->pos = e.length == DCM_UNDEFINED ? inside.pos : e.value + e.length;
			continue;
		}
		r->pos += e.length;

		if (e.length && (one_of(vr, "OB OD OF OL OV OW UN ") || (number_size(vr) && e.length > MAX_NUMERIC)))
		{
			char name[sizeof(w->path) + 16];
			snprintf(name, sizeof(name), "%s%s", w->path, key);
			json_blob(&w->blobs, name, e.length);
			continue;
		}
		if (e.group == 0x0008 && e.element == 0x0005)
		{
			unsigned int n = e.length < sizeof(own_charset) - 1 ? e.length : (unsigned int)sizeof(own_charset) - 1;
			memcpy(own_charset, v, n);
			own_charset[n] = 0;
			while (n && own_charset[n - 1] == ' ')
				own_charset[--n] = 0;
			charset = own_charset;
			if (!depth)
				strcpy(w->charset, own_charset);
		}
		if (!depth)
			note_common(w, (unsigned int)e.group << 16 | e.element, v, e.length);

		json_key(&w->out, key);
		json_put(&w->out, "{\"vr\":\"");
		json_put(&w->out, vr);
		json_put(&w->out, "\"");
		if (number_size(vr))
			put_numbers(w, vr, r, &e);
		else if (e.length)
			put_text_values(w, vr, charset, v, e.length);
		json_put(&w->out, "}");
	}
	return 1;
}

/* ---- what every file has in common ---- */

static int digits(const unsigned char *v, unsigned int n)
{
	unsigned int i;
	for (i = 0; i < n; i++)
		if (v[i] < '0' || v[i] > '9')
			return 0;
	return 1;
}

/* YYYYMMDD and HHMM[SS[.FFFFFF]] as ISO 8601: "2026-12-21T10:30:00". The
 * zone is only given if the file has one. */
static int put_date(JSONWriter *w, JSONText *j, const unsigned char *d, unsigned int dn, const unsigned char *t, unsigned int tn)
{
	char out[80];
	int n;
	if (dn != 8 || !digits(d, 8))
		return 0;
	n = snprintf(out, sizeof(out), "%.4s-%.2s-%.2s", d, d + 4, d + 6);
	if (tn >= 4 && digits(t, 4))
	{
		const unsigned char *z = w->zone.v;
		n += snprintf(out + n, sizeof(out) - n, "T%.2s:%.2s", t, t + 2);
		if (tn >= 6 && digits(t + 4, 2))
		{
			n += snprintf(out + n, sizeof(out) - n, ":%.2s", t + 4);
			if (tn > 7 && tn <= 13 && t[6] == '.' && digits(t + 7, tn - 7))
				n += snprintf(out + n, sizeof(out) - n, "%.*s", (int)(tn - 6), t + 6);
		}
		if (w->zone.len == 5 && (z[0] == '+' || z[0] == '-') && digits(z + 1, 4))
			snprintf(out + n, sizeof(out) - n, "%.3s:%.2s", z, z + 3);
	}
	json_key(j, "date");
	json_string(j, out, strlen(out), 0);
	return 1;
}

static void put_common_text(JSONWriter *w, JSONText *j, const char *name, const unsigned char *v, unsigned int len)
{
	if (!len)
		return;
	json_key(j, name);
	if (needs_charset(w->charset, v, len))
	{
		json_put(j, "{");
		put_raw(j, w->charset, v, len);
		json_put(j, "}");
	}
	else
		put_text(j, w->charset, v, len);
}

static void put_common(JSONWriter *w, JSONText *j, const DCMImage *im)
{
	unsigned int i, n = w->date_time.len;
	const unsigned char *dt = w->date_time.v;
	int done = 0;

	json_put(j, "{");
	/* DT is one value, its zone at the end of it */
	if (n >= 8)
	{
		unsigned int zone = n > 13 && (dt[n - 5] == '+' || dt[n - 5] == '-') ? 5 : 0;
		if (zone)
		{
			w->zone.v = dt + n - 5;
			w->zone.len = 5;
		}
		done = put_date(w, j, dt, 8, dt + 8, n - 8 - zone);
	}
	for (i = 0; i < 3 && !done; i++)
		done = put_date(w, j, w->date[i].v, w->date[i].len, w->time[i].v, w->time[i].len);
	put_common_text(w, j, "make", w->make.v, w->make.len);
	put_common_text(w, j, "model", w->model.v, w->model.len);
	json_key(j, "width");
	json_number(j, im->columns);
	json_key(j, "height");
	json_number(j, im->rows);
	json_key(j, "contents");
	json_number(j, im->frames);
	json_put(j, "}");
}

char *dcm_metadata(const DCMImage *im)
{
	JSONWriter *w = (JSONWriter *)calloc(1, sizeof(JSONWriter));
	JSONText all;
	DCMReader r;

	if (!w)
		return NULL;
	memset(&all, 0, sizeof(all));
	r.data = im->dataset;
	r.size = im->dataset_size;
	r.pos = 0;
	r.explicit_vr = im->explicit_vr;
	r.big_endian = im->big_endian;
	w->pixel_signed = im->pixel_signed;
	strcpy(w->path, "dicom/");

	json_put(&w->out, "{");
	put_data_set(w, &r, r.size, "", 0);
	json_put(&w->out, "}");

	json_put(&all, "{\"common\":");
	put_common(w, &all, im);
	json_put(&all, ",\"dicom\":");
	if (w->out.text)
		json_bytes(&all, w->out.text, w->out.len);
	if (w->blobs.len)
	{
		json_put(&all, ",\"blobs\":[");
		json_bytes(&all, w->blobs.text, w->blobs.len);
		json_put(&all, "]");
	}
	json_contents(&all, "frame", im->present, im->item, 1);
	json_key(&all, "width");
	json_number(&all, im->columns);
	json_key(&all, "height");
	json_number(&all, im->rows);
	if (im->frame_time > 0 && im->present > 1)
	{
		json_key(&all, "duration");
		json_number(&all, im->frame_time / 1000);
	}
	json_put(&all, "}}");
	if (w->out.failed || w->blobs.failed || all.failed)
		json_free(&all);
	json_free(&w->out);
	json_free(&w->blobs);
	free(w);
	return all.text;
}
