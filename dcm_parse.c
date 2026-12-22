/*
 *  DICOM reader - see dcm_parse.h. Written from DICOM PS3.5 (data structures
 *  and encoding: data elements, value representations, transfer syntaxes,
 *  encapsulation, RLE) and PS3.3 C.7.6.3 (Image Pixel module).
 *
 *  Copyright (c) 2026 Bevara Technologies, LLC, LGPL-3.0-or-later.
 */

#include "dcm_parse.h"
#include "dcm_reader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zlib.h>

/* ---- reading the data set ---- */

unsigned int dcm_u16(const unsigned char *p, int big)
{
	return big ? ((unsigned int)p[0] << 8 | p[1]) : ((unsigned int)p[1] << 8 | p[0]);
}

unsigned int dcm_u32(const unsigned char *p, int big)
{
	return big ? ((unsigned int)p[0] << 24 | (unsigned int)p[1] << 16 | (unsigned int)p[2] << 8 | p[3])
	           : ((unsigned int)p[3] << 24 | (unsigned int)p[2] << 16 | (unsigned int)p[1] << 8 | p[0]);
}

/* the value representations whose length takes four bytes (PS3.5 7.1.2) */
static int long_vr(const char *vr)
{
	static const char *list[] = {"OB", "OD", "OF", "OL", "OV", "OW", "SQ", "SV", "UC", "UN", "UR", "UT", "UV"};
	size_t i;
	for (i = 0; i < sizeof(list) / sizeof(list[0]); i++)
		if (vr[0] == list[i][0] && vr[1] == list[i][1])
			return 1;
	return 0;
}

/* Reads the header of the next element. Items and delimiters (group FFFE)
 * never carry a VR, whatever the transfer syntax. */
int dcm_next_element(DCMReader *r, DCMElement *e)
{
	const unsigned char *p;
	if (r->pos + 8 > r->size)
		return 0;
	p = r->data + r->pos;
	e->group = dcm_u16(p, r->big_endian);
	e->element = dcm_u16(p + 2, r->big_endian);
	e->vr[0] = e->vr[1] = e->vr[2] = 0;
	if (e->group == 0xFFFE || !r->explicit_vr)
	{
		e->length = dcm_u32(p + 4, r->big_endian);
		r->pos += 8;
	}
	else
	{
		e->vr[0] = (char)p[4];
		e->vr[1] = (char)p[5];
		if (long_vr(e->vr))
		{
			if (r->pos + 12 > r->size)
				return 0;
			e->length = dcm_u32(p + 8, r->big_endian);
			r->pos += 12;
		}
		else
		{
			e->length = dcm_u16(p + 6, r->big_endian);
			r->pos += 8;
		}
	}
	e->value = r->pos;
	if (e->length != DCM_UNDEFINED && e->length > r->size - r->pos)
		return 0;
	return 1;
}

/* Skips a value of undefined length: a sequence of items, each of defined
 * length or made of elements up to an item delimiter, closed by a sequence
 * delimiter. The elements of an item may themselves be sequences. */
int dcm_skip_undefined(DCMReader *r, int depth)
{
	DCMElement e;
	if (depth > 32)
		return 0;
	while (dcm_next_element(r, &e))
	{
		if (e.group == 0xFFFE && e.element == 0xE0DD)  /* sequence delimiter */
			return 1;
		if (e.group == 0xFFFE && e.element == 0xE000)  /* item */
		{
			if (e.length != DCM_UNDEFINED)
			{
				r->pos += e.length;
				continue;
			}
			/* the elements of the item, up to its delimiter */
			for (;;)
			{
				DCMElement f;
				if (!dcm_next_element(r, &f))
					return 0;
				if (f.group == 0xFFFE && f.element == 0xE00D)
					break;
				if (f.length == DCM_UNDEFINED)
				{
					if (!dcm_skip_undefined(r, depth + 1))
						return 0;
				}
				else
					r->pos += f.length;
			}
			continue;
		}
		return 0;
	}
	return 0;
}

/* ---- values ---- */

static void copy_string(char *dst, size_t cap, const unsigned char *src, unsigned int len)
{
	size_t n = len < cap - 1 ? len : cap - 1;
	memcpy(dst, src, n);
	dst[n] = 0;
	/* UI values are padded with a NUL, the others with a space */
	while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == 0))
		dst[--n] = 0;
	/* leading spaces are not significant either */
	{
		size_t s = 0;
		while (dst[s] == ' ')
			s++;
		if (s)
			memmove(dst, dst + s, strlen(dst + s) + 1);
	}
}

/* the first value of a DS or IS string (several are separated by '\') */
static int first_number(const unsigned char *src, unsigned int len, double *out)
{
	char buf[64];
	char *end;
	unsigned int i;
	copy_string(buf, sizeof(buf), src, len);
	for (i = 0; buf[i]; i++)
		if (buf[i] == '\\')
		{
			buf[i] = 0;
			break;
		}
	if (!buf[0])
		return 0;
	*out = strtod(buf, &end);
	return end != buf;
}

static unsigned int us_value(const DCMReader *r, const DCMElement *e)
{
	return e->length >= 2 ? dcm_u16(r->data + e->value, r->big_endian) : 0;
}

/* ---- transfer syntaxes ---- */

static int set_coding(DCMImage *im, DCMReader *r, int *deflated)
{
	const char *ts = im->transfer_syntax;
	*deflated = 0;
	r->explicit_vr = 1;
	r->big_endian = 0;
	im->coding = DCM_NATIVE;
	if (!strcmp(ts, "1.2.840.10008.1.2"))
		r->explicit_vr = 0;
	else if (!strcmp(ts, "1.2.840.10008.1.2.1"))
		;
	else if (!strcmp(ts, "1.2.840.10008.1.2.2"))
		r->big_endian = 1;
	else if (!strcmp(ts, "1.2.840.10008.1.2.1.99"))
		*deflated = 1;
	else if (!strcmp(ts, "1.2.840.10008.1.2.5"))
		im->coding = DCM_RLE;
	else if (!strcmp(ts, "1.2.840.10008.1.2.4.50") || !strcmp(ts, "1.2.840.10008.1.2.4.51") ||
	         !strcmp(ts, "1.2.840.10008.1.2.4.57") || !strcmp(ts, "1.2.840.10008.1.2.4.70"))
		im->coding = DCM_JPEG;
	else if (!strcmp(ts, "1.2.840.10008.1.2.4.80") || !strcmp(ts, "1.2.840.10008.1.2.4.81"))
		im->coding = DCM_JPEGLS;
	else if (!strcmp(ts, "1.2.840.10008.1.2.4.90") || !strcmp(ts, "1.2.840.10008.1.2.4.91") ||
	         !strcmp(ts, "1.2.840.10008.1.2.4.201") || !strcmp(ts, "1.2.840.10008.1.2.4.202") ||
	         !strcmp(ts, "1.2.840.10008.1.2.4.203"))
		im->coding = DCM_J2K;
	else
	{
		snprintf(im->message, sizeof(im->message), "transfer syntax %s", ts);
		return DCM_ERR_UNSUPPORTED;
	}
	im->big_endian = r->big_endian;
	return DCM_OK;
}

/* The data set of the deflated transfer syntax is a raw deflate stream
 * (RFC 1951, no zlib header) that starts after the file meta information. */
static int inflate_rest(DCMImage *im, DCMReader *r)
{
	z_stream z;
	size_t cap = (r->size - r->pos) * 4 + 4096, len = 0;
	unsigned char *out = (unsigned char *)malloc(cap);
	int res;
	if (!out)
		return DCM_ERR_MEMORY;
	memset(&z, 0, sizeof(z));
	if (inflateInit2(&z, -15) != Z_OK)
	{
		free(out);
		return DCM_ERR_MEMORY;
	}
	z.next_in = (Bytef *)(r->data + r->pos);
	z.avail_in = (uInt)(r->size - r->pos);
	for (;;)
	{
		if (len == cap)
		{
			unsigned char *bigger;
			if (cap > ((size_t)1 << 30))
				break;
			bigger = (unsigned char *)realloc(out, cap * 2);
			if (!bigger)
				break;
			out = bigger;
			cap *= 2;
		}
		z.next_out = out + len;
		z.avail_out = (uInt)(cap - len);
		res = inflate(&z, Z_NO_FLUSH);
		len = cap - z.avail_out;
		if (res == Z_STREAM_END)
			break;
		if (res != Z_OK && res != Z_BUF_ERROR)
			break;
		if (res == Z_BUF_ERROR && z.avail_in == 0)
			break;
	}
	inflateEnd(&z);
	if (!len)
	{
		free(out);
		snprintf(im->message, sizeof(im->message), "the deflated data set does not inflate");
		return DCM_ERR_FORMAT;
	}
	im->owned[0] = out;
	r->data = out;
	r->size = len;
	r->pos = 0;
	return DCM_OK;
}

/* ---- encapsulated pixel data ---- */

/* The Extended Offset Table and its lengths (PS3.3 C.7.6.3.1.8): 64-bit
 * values, for pixel data over 4 GB. NULL without one. */
typedef struct
{
	const unsigned char *offsets, *lengths;
	size_t offsets_count, lengths_count;
} ExtendedTable;

/* Entry k of a table of 64-bit values; what does not fit in memory is not in
 * this file either. */
static size_t table_u64(const unsigned char *table, size_t k)
{
	return dcm_u32(table + 8 * k + 4, 0) ? (size_t)-1 : dcm_u32(table + 8 * k, 0);
}

/* The next fragment, whose value is at e->value: 0 at the end of the
 * sequence, -1 if there is something else in its place. */
static int next_fragment(DCMReader *r, DCMElement *e)
{
	if (!dcm_next_element(r, e))
		return 0;
	if (e->group == 0xFFFE && e->element == 0xE0DD)
		return 0;
	if (e->group != 0xFFFE || e->element != 0xE000 || e->length == DCM_UNDEFINED)
		return -1;
	r->pos += e->length;
	return 1;
}

/* Whether a fragment starts at this offset of a table. */
static int fragment_at(const DCMReader *r, size_t start, size_t offset)
{
	DCMReader at = *r;
	DCMElement e;
	if (offset >= r->size - start)
		return 0;
	at.pos = start + offset;
	return next_fragment(&at, &e) > 0;
}

/* Whether a fragment closes its frame: JPEG, JPEG-LS and JPEG 2000
 * codestreams alike end with an end of image marker, possibly followed by
 * the pad byte of an odd length. The marker may be cut in two by a fragment:
 * end has the last two bytes before the padding, then the last one of all,
 * and is to be zeroed at the start of a frame. */
static int ends_frame(unsigned char end[3], const unsigned char *fragment, size_t length)
{
	size_t n = length;
	while (n > 0 && fragment[n - 1] == 0)
		n--;
	if (n > 0)
	{
		end[0] = n > 1 ? fragment[n - 2] : end[2];
		end[1] = fragment[n - 1];
	}
	if (length)
		end[2] = fragment[length - 1];
	return end[0] == 0xFF && end[1] == 0xD9;
}

/* The fragments of a frame (PS3.5 A.4), number k from 0: after the Basic
 * Offset Table, each frame is one fragment or several. With a single frame,
 * all of them. Otherwise a frame starts and stops where a table says, the
 * Extended one or the Basic one; without a table, or with one that does not
 * lead to a fragment, frames are counted: one fragment each if there are as
 * many of both, up to the marker that closes the codestream if not. RLE
 * frames are always a single fragment. */
static int encapsulated_frame(DCMImage *im, DCMReader *r, const ExtendedTable *table, unsigned int k)
{
	DCMElement e;
	DCMReader at;
	size_t start, total = 0, end = 0, limit = (size_t)-1, first = 0, fragments = 0, exact = 0;
	const unsigned char *bot;
	unsigned char *joined;
	size_t bot_entries;
	unsigned char tail[3] = {0, 0, 0};
	int found = 0, res, single = im->coding == DCM_RLE, by_marker = im->frames > 1;

	/* the Basic Offset Table */
	if (!dcm_next_element(r, &e) || e.group != 0xFFFE || e.element != 0xE000 || e.length == DCM_UNDEFINED)
		return DCM_ERR_FORMAT;
	bot = r->data + e.value;
	bot_entries = e.length / 4;
	r->pos += e.length;
	start = r->pos;

	/* no frame is without a fragment */
	im->present = 1;
	if (im->frames > 1)
	{
		for (at = *r; next_fragment(&at, &e) > 0;)
			fragments++;
		im->present = fragments < im->frames ? (unsigned int)fragments : im->frames;
	}
	if (k >= im->frames || (k && k >= im->present))
		return DCM_ERR_ITEM;

	if (k == 0)
	{
		if (im->frames > 1 && bot_entries > 1)
		{
			limit = dcm_u32(bot + 4, 0);
			by_marker = 0;
		}
	}
	else
	{
		if (table->offsets_count > k)
		{
			first = table_u64(table->offsets, k);
			if (table->offsets_count > k + 1)
				limit = table_u64(table->offsets, k + 1);
			if (table->lengths_count > k)
				exact = table_u64(table->lengths, k);
			found = 1;
		}
		else if (bot_entries > k)
		{
			first = dcm_u32(bot + 4 * k, 0);
			if (bot_entries > k + 1)
				limit = dcm_u32(bot + 4 * (k + 1), 0);
			found = 1;
		}
		if (found)
		{
			/* both ends are to be where a fragment starts */
			if (limit > first && fragment_at(r, start, first) && (limit == (size_t)-1 || fragment_at(r, start, limit)))
				by_marker = 0;
			else
			{
				found = 0;
				first = exact = 0;
				limit = (size_t)-1;
			}
		}
		if (!found)
		{
			unsigned int frame = 0;
			at = *r;
			if (fragments == im->frames)
				single = 1;
			while (frame < k && next_fragment(&at, &e) > 0)
				if (single || ends_frame(tail, r->data + e.value, e.length))
				{
					memset(tail, 0, sizeof(tail));
					frame++;
					first = at.pos - start;
				}
			if (frame < k)
				return DCM_ERR_ITEM;
		}
	}

	/* how far it goes, then its bytes */
	at = *r;
	at.pos = start + first;
	while ((res = next_fragment(&at, &e)))
	{
		if (res < 0)
			return DCM_ERR_FORMAT;
		if (e.value - 8 - start >= limit)
			break;
		total += e.length;
		end = at.pos;
		if (single || (by_marker && ends_frame(tail, r->data + e.value, e.length)))
			break;
	}
	if (!total)
		return k ? DCM_ERR_ITEM : DCM_ERR_FORMAT;
	joined = (unsigned char *)malloc(total);
	if (!joined)
		return DCM_ERR_MEMORY;
	total = 0;
	at.pos = start + first;
	while (at.pos < end && next_fragment(&at, &e) > 0)
	{
		memcpy(joined + total, r->data + e.value, e.length);
		total += e.length;
	}
	im->owned[1] = joined;
	im->frame = joined;
	im->frame_size = exact && exact < total ? exact : total;
	return DCM_OK;
}

/* the bytes of a native frame */
static size_t native_size(const DCMImage *im)
{
	size_t bytes = (size_t)im->rows * im->columns * im->samples * (im->bits_allocated / 8);
	/* YBR_FULL_422 stores two luma samples and one pair of chroma per two pixels */
	return strcmp(im->photometric, "YBR_FULL_422") ? bytes : bytes * 2 / 3;
}

/* ---- the data set ---- */

int dcm_parse(const unsigned char *data, size_t size, unsigned int item, DCMImage *im)
{
	DCMReader r;
	DCMElement e;
	ExtendedTable table;
	unsigned int k = item ? item - 1 : 0;
	int res, deflated = 0, have_ts = 0, missing = 0;

	memset(&table, 0, sizeof(table));
	memset(im, 0, sizeof(*im));
	im->samples = 1;
	im->frames = 1;
	im->rescale_slope = 1.0;
	strcpy(im->voi_function, "LINEAR");
	strcpy(im->transfer_syntax, "1.2.840.10008.1.2");

	memset(&r, 0, sizeof(r));
	r.data = data;
	r.size = size;
	r.explicit_vr = 1;

	/* the 128-byte preamble and the prefix; a bare data set has neither */
	if (size >= 132 && !memcmp(data + 128, "DICM", 4))
	{
		r.pos = 132;
		/* the file meta information: group 0002, explicit VR little endian */
		while (r.pos + 8 <= size && dcm_u16(data + r.pos, 0) == 0x0002)
		{
			if (!dcm_next_element(&r, &e) || e.length == DCM_UNDEFINED)
			{
				snprintf(im->message, sizeof(im->message), "broken file meta information");
				return DCM_ERR_FORMAT;
			}
			if (e.element == 0x0010)
			{
				copy_string(im->transfer_syntax, sizeof(im->transfer_syntax), data + e.value, e.length);
				have_ts = 1;
			}
			r.pos += e.length;
		}
		if (!have_ts)
		{
			snprintf(im->message, sizeof(im->message), "no transfer syntax in the file meta information");
			return DCM_ERR_FORMAT;
		}
	}
	else
	{
		/* A data set without meta information: implicit VR little endian,
		 * the default transfer syntax - unless what follows the first tag
		 * looks like a VR. */
		if (size < 8)
			return DCM_ERR_FORMAT;
		r.pos = 0;
		if (data[4] >= 'A' && data[4] <= 'Z' && data[5] >= 'A' && data[5] <= 'Z')
			strcpy(im->transfer_syntax, "1.2.840.10008.1.2.1");
		if (dcm_u16(data, 0) > 0x7FE0 || dcm_u16(data, 0) == 0)
			return DCM_ERR_FORMAT;
	}

	res = set_coding(im, &r, &deflated);
	if (res)
		return res;
	if (deflated)
	{
		res = inflate_rest(im, &r);
		if (res)
			return res;
	}

	im->dataset = r.data + r.pos;
	im->dataset_size = r.size - r.pos;
	im->explicit_vr = r.explicit_vr;

	while (dcm_next_element(&r, &e))
	{
		const unsigned char *v = r.data + e.value;
		if (e.group == 0x7FE0 && e.element == 0x0010)
		{
			if (e.length == DCM_UNDEFINED)
			{
				if (im->coding == DCM_NATIVE)
					return DCM_ERR_FORMAT;
				res = encapsulated_frame(im, &r, &table, k);
				missing = res == DCM_ERR_ITEM;
				if (res && !missing)
				{
					if (!im->message[0])
						snprintf(im->message, sizeof(im->message), "broken encapsulated pixel data");
					return res;
				}
			}
			else
			{
				if (im->coding != DCM_NATIVE)
					return DCM_ERR_FORMAT;
				im->frame = v;
				im->frame_size = e.length;
			}
			break;
		}
		if (e.group == 0x7FE0 && e.length != DCM_UNDEFINED)
		{
			if (e.element == 0x0001)
			{
				table.offsets = v;
				table.offsets_count = e.length / 8;
			}
			else if (e.element == 0x0002)
			{
				table.lengths = v;
				table.lengths_count = e.length / 8;
			}
		}
		if (e.group == 0x0018 && e.element == 0x1063)
		{
			double d;
			if (first_number(v, e.length, &d) && d > 0)
				im->frame_time = d;
		}
		if (e.length == DCM_UNDEFINED)
		{
			if (!dcm_skip_undefined(&r, 0))
				return DCM_ERR_FORMAT;
			continue;
		}
		if (e.group == 0x0028)
		{
			double d;
			switch (e.element)
			{
			case 0x0002: im->samples = us_value(&r, &e); break;
			case 0x0004: copy_string(im->photometric, sizeof(im->photometric), v, e.length); break;
			case 0x0006: im->planar = (int)us_value(&r, &e); break;
			case 0x0008: if (first_number(v, e.length, &d) && d >= 1) im->frames = (unsigned int)d; break;
			case 0x0010: im->rows = us_value(&r, &e); break;
			case 0x0011: im->columns = us_value(&r, &e); break;
			case 0x0100: im->bits_allocated = us_value(&r, &e); break;
			case 0x0101: im->bits_stored = us_value(&r, &e); break;
			case 0x0102: im->high_bit = us_value(&r, &e); break;
			case 0x0103: im->pixel_signed = us_value(&r, &e) == 1; break;
			case 0x1050: if (first_number(v, e.length, &d)) { im->window_center = d; im->has_window |= 1; } break;
			case 0x1051: if (first_number(v, e.length, &d)) { im->window_width = d; im->has_window |= 2; } break;
			case 0x1052: if (first_number(v, e.length, &d)) im->rescale_intercept = d; break;
			case 0x1053: if (first_number(v, e.length, &d) && d != 0) im->rescale_slope = d; break;
			case 0x1056: copy_string(im->voi_function, sizeof(im->voi_function), v, e.length); break;
			case 0x1101: case 0x1102: case 0x1103:
				if (e.length >= 6)
				{
					int c = (int)e.element - 0x1101;
					unsigned int n = dcm_u16(v, r.big_endian);
					im->lut_entries[c] = n ? n : 65536;
					/* the first mapped value is US or SS, as the pixels are */
					im->lut_first[c] = (int)dcm_u16(v + 2, r.big_endian);
					im->lut_bits[c] = dcm_u16(v + 4, r.big_endian);
				}
				break;
			case 0x1201: case 0x1202: case 0x1203:
				im->lut_data[e.element - 0x1201] = v;
				im->lut_size[e.element - 0x1201] = e.length;
				break;
			default: break;
			}
		}
		r.pos += e.length;
	}

	/* a window needs both its centre and its width, and a positive width */
	im->has_window = (im->has_window == 3) && im->window_width >= 1;
	if (im->pixel_signed)
		for (res = 0; res < 3; res++)
			if (im->lut_first[res] >= 32768)
				im->lut_first[res] -= 65536;

	if (!im->frame && !missing)
	{
		snprintf(im->message, sizeof(im->message), "no pixel data");
		return DCM_ERR_FORMAT;
	}
	if (!im->rows || !im->columns || im->rows > 65535 || im->columns > 65535)
	{
		snprintf(im->message, sizeof(im->message), "no image size");
		return DCM_ERR_FORMAT;
	}
	if (!im->bits_allocated)
		im->bits_allocated = 16;
	if (!im->bits_stored || im->bits_stored > im->bits_allocated)
		im->bits_stored = im->bits_allocated;
	if (im->high_bit < im->bits_stored - 1 || im->high_bit >= im->bits_allocated)
		im->high_bit = im->bits_stored - 1;
	if (!im->photometric[0])
		strcpy(im->photometric, im->samples == 3 ? "RGB" : "MONOCHROME2");
	if (im->samples != 1 && im->samples != 3)
	{
		snprintf(im->message, sizeof(im->message), "%u samples per pixel", im->samples);
		return DCM_ERR_UNSUPPORTED;
	}
	/* what a frame takes once decoded, in a 32-bit address space: 16-bit
	 * samples, or 3 bytes of RGB per pixel, whichever is larger */
	if ((unsigned long long)im->rows * im->columns * im->samples * 2 > (1ull << 29) ||
	    (unsigned long long)im->rows * im->columns * 3 > (1ull << 29))
	{
		snprintf(im->message, sizeof(im->message), "%ux%u is too large", im->columns, im->rows);
		return DCM_ERR_UNSUPPORTED;
	}
	if (!strcmp(im->photometric, "PALETTE COLOR"))
	{
		int c;
		for (c = 0; c < 3; c++)
			if (im->lut_bits[c] != 8 && im->lut_bits[c] != 16)
			{
				snprintf(im->message, sizeof(im->message), "palette entries of %u bits", im->lut_bits[c]);
				return DCM_ERR_FORMAT;
			}
	}
	if (im->coding == DCM_NATIVE || im->coding == DCM_RLE)
	{
		if (im->bits_allocated != 8 && im->bits_allocated != 16)
		{
			snprintf(im->message, sizeof(im->message), "%u bits allocated", im->bits_allocated);
			return DCM_ERR_UNSUPPORTED;
		}
	}
	if (im->coding == DCM_NATIVE)
	{
		/* one frame after another, without padding between them */
		size_t bytes = native_size(im);
		im->present = im->frames;
		if (im->frames > 1 && im->frame_size / bytes < im->frames)
			im->present = im->frame_size >= bytes ? (unsigned int)(im->frame_size / bytes) : 1;
		if (k >= im->present)
			missing = 1;
		else if (k)
		{
			im->frame += k * bytes;
			im->frame_size = bytes;
		}
	}
	if (missing)
	{
		im->frame = NULL;
		im->frame_size = 0;
		snprintf(im->message, sizeof(im->message), "there is no frame %u, the file has %u", item, im->present);
		return DCM_ERR_ITEM;
	}
	im->item = k + 1;
	return DCM_OK;
}

void dcm_free(DCMImage *im)
{
	free(im->owned[0]);
	free(im->owned[1]);
	im->owned[0] = im->owned[1] = NULL;
}

int dcm_is_grey(const DCMImage *im)
{
	return im->samples == 1 && strcmp(im->photometric, "PALETTE COLOR") != 0;
}

/* ---- native and RLE pixels ---- */

/* RLE Lossless (PS3.5 G): a 64-byte header of 15 segment offsets, one
 * segment per byte of each sample, most significant byte first, each
 * segment PackBits-coded. The decoded frame is laid out as a native one,
 * little endian and colour-by-pixel. */
static unsigned char *rle_frame(const DCMImage *im)
{
	const unsigned char *f = im->frame;
	size_t pixels = (size_t)im->rows * im->columns;
	unsigned int bytes = im->bits_allocated / 8, segments, s;
	unsigned char *out;

	if (im->frame_size < 64)
		return NULL;
	segments = dcm_u32(f, 0);
	if (segments != im->samples * bytes || segments > 15)
		return NULL;
	out = (unsigned char *)calloc(pixels, (size_t)im->samples * bytes);
	if (!out)
		return NULL;
	for (s = 0; s < segments; s++)
	{
		size_t pos = dcm_u32(f + 4 + 4 * s, 0);
		size_t end = (s + 1 < segments) ? dcm_u32(f + 8 + 4 * s, 0) : im->frame_size;
		unsigned int sample = s / bytes, byte = bytes - 1 - (s % bytes);  /* little-endian place */
		size_t n = 0;
		if (end > im->frame_size || pos > end)
			break;
		while (pos < end && n < pixels)
		{
			int c = (signed char)f[pos++];
			if (c >= 0)
			{
				int k;
				for (k = 0; k <= c && pos < end && n < pixels; k++, n++)
					out[(n * im->samples + sample) * bytes + byte] = f[pos++];
				pos += (size_t)(c + 1 - k);
			}
			else if (c != -128)
			{
				int k;
				unsigned char b;
				if (pos >= end)
					break;
				b = f[pos++];
				for (k = 0; k < 1 - c && n < pixels; k++, n++)
					out[(n * im->samples + sample) * bytes + byte] = b;
			}
		}
	}
	return out;
}

/* where sample c of pixel i is: one plane after another, or pixel by pixel
 * (always the latter once RLE is decoded) */
static size_t native_index(const DCMImage *im, int planar, size_t i, unsigned int c, size_t pixels)
{
	return planar ? (size_t)c * pixels + i : i * im->samples + c;
}

static unsigned int native_value(const unsigned char *frame, size_t index, unsigned int bytes, int big)
{
	return bytes == 1 ? frame[index] : dcm_u16(frame + index * 2, big);
}

/* the native frame, or the decoded RLE one, and how to read it */
static const unsigned char *frame_bytes(const DCMImage *im, unsigned char **owned, int *big, int *planar)
{
	*owned = NULL;
	*big = im->big_endian;
	*planar = im->planar;
	if (im->coding == DCM_RLE)
	{
		*owned = rle_frame(im);
		*big = 0;
		*planar = 0;
		return *owned;
	}
	if (im->coding != DCM_NATIVE)
		return NULL;
	return im->frame_size >= native_size(im) ? im->frame : NULL;
}

int dcm_grey16(const DCMImage *im, unsigned short *out)
{
	size_t pixels = (size_t)im->rows * im->columns, i;
	unsigned int bytes = im->bits_allocated / 8;
	unsigned int shift = im->high_bit + 1 - im->bits_stored;
	unsigned char *owned;
	int big, planar;
	const unsigned char *frame;

	if (!dcm_is_grey(im))
		return DCM_ERR_UNSUPPORTED;
	frame = frame_bytes(im, &owned, &big, &planar);
	if (!frame)
		return im->coding == DCM_RLE ? DCM_ERR_FORMAT : DCM_ERR_FORMAT;
	for (i = 0; i < pixels; i++)
		out[i] = (unsigned short)(native_value(frame, i, bytes, big) >> shift);
	free(owned);
	return DCM_OK;
}

static unsigned char clamp8(int v)
{
	return v <= 0 ? 0 : v >= 255 ? 255 : (unsigned char)v;
}

/* PALETTE COLOR: each stored value indexes three tables (PS3.3 C.7.6.3.1.5);
 * below the first mapped value the first entry, above the last the last. */
static int palette(const DCMImage *im, const unsigned char *frame, int big, unsigned char *out)
{
	size_t pixels = (size_t)im->rows * im->columns, i;
	unsigned int bytes = im->bits_allocated / 8, c;
	for (c = 0; c < 3; c++)
		if (!im->lut_data[c] || !im->lut_entries[c] || im->lut_size[c] < (size_t)im->lut_entries[c] * (im->lut_bits[c] > 8 ? 2 : 1))
			return DCM_ERR_FORMAT;
	for (i = 0; i < pixels; i++)
	{
		int v = (int)native_value(frame, i, bytes, big);
		if (im->pixel_signed && bytes == 2 && v >= 32768)
			v -= 65536;
		else if (im->pixel_signed && bytes == 1 && v >= 128)
			v -= 256;
		for (c = 0; c < 3; c++)
		{
			long k = (long)v - im->lut_first[c];
			unsigned int e;
			if (k < 0)
				k = 0;
			if (k >= (long)im->lut_entries[c])
				k = (long)im->lut_entries[c] - 1;
			if (im->lut_bits[c] > 8)
			{
				e = dcm_u16(im->lut_data[c] + 2 * k, big);
				e >>= im->lut_bits[c] - 8;
			}
			else
				e = im->lut_data[c][k];
			out[3 * i + c] = (unsigned char)e;
		}
	}
	return DCM_OK;
}

int dcm_rgb8(const DCMImage *im, unsigned char *out)
{
	size_t pixels = (size_t)im->rows * im->columns, i;
	unsigned int bytes = im->bits_allocated / 8, c;
	unsigned int shift = im->bits_stored > 8 ? im->bits_stored - 8 : 0;
	unsigned char *owned;
	int big, planar, res = DCM_OK;
	const unsigned char *frame;

	if (dcm_is_grey(im))
		return DCM_ERR_UNSUPPORTED;
	frame = frame_bytes(im, &owned, &big, &planar);
	if (!frame)
		return DCM_ERR_FORMAT;

	if (!strcmp(im->photometric, "PALETTE COLOR"))
		res = palette(im, frame, big, out);
	else if (im->samples != 3)
		res = DCM_ERR_UNSUPPORTED;
	else if (!strcmp(im->photometric, "RGB"))
	{
		for (i = 0; i < pixels; i++)
			for (c = 0; c < 3; c++)
				out[3 * i + c] = (unsigned char)(native_value(frame, native_index(im, planar, i, c, pixels), bytes, big) >> shift);
	}
	else if (!strcmp(im->photometric, "YBR_FULL") || (!strcmp(im->photometric, "YBR_FULL_422") && bytes == 1))
	{
		/* full-range YCbCr (PS3.3 C.7.6.3.1.2) with the ITU-R BT.601
		 * coefficients, in integer tables truncated as DCMTK computes them,
		 * so that both give the same pixels */
		int sub = !strcmp(im->photometric, "YBR_FULL_422");
		int rcr[256], gcb[256], gcr[256], bcb[256], l;
		for (l = 0; l < 256; l++)
		{
			rcr[l] = (int)(1.4020 * l - 0.7010 * 255);
			gcb[l] = (int)(0.3441 * l);
			gcr[l] = (int)(0.7141 * l - 0.5291 * 255);
			bcb[l] = (int)(1.7720 * l - 0.8859 * 255);
		}
		for (i = 0; i < pixels; i++)
		{
			int y, cb, cr;
			if (sub)
			{
				/* Y0 Y1 Cb Cr for each pair of pixels of a row */
				size_t row = i / im->columns, col = i % im->columns;
				size_t pair = (row * ((im->columns + 1) / 2) + col / 2) * 4;
				y = frame[pair + (col & 1)];
				cb = frame[pair + 2];
				cr = frame[pair + 3];
			}
			else
			{
				y = (int)(native_value(frame, native_index(im, planar, i, 0, pixels), bytes, big) >> shift) & 0xFF;
				cb = (int)(native_value(frame, native_index(im, planar, i, 1, pixels), bytes, big) >> shift) & 0xFF;
				cr = (int)(native_value(frame, native_index(im, planar, i, 2, pixels), bytes, big) >> shift) & 0xFF;
			}
			out[3 * i] = clamp8(y + rcr[cr]);
			out[3 * i + 1] = clamp8(y - gcb[cb] - gcr[cr]);
			out[3 * i + 2] = clamp8(y + bcb[cb]);
		}
	}
	else
		res = DCM_ERR_UNSUPPORTED;
	free(owned);
	return res;
}
