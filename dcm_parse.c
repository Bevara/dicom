/*
 *  DICOM reader - see dcm_parse.h. Written from DICOM PS3.5 (data structures
 *  and encoding: data elements, value representations, transfer syntaxes,
 *  encapsulation, RLE) and PS3.3 C.7.6.3 (Image Pixel module).
 *
 *  Copyright (c) 2026 Bevara Technologies, LLC, LGPL-3.0-or-later.
 */

#include "dcm_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zlib.h>

/* ---- reading the data set ---- */

typedef struct
{
	const unsigned char *data;
	size_t size, pos;
	int explicit_vr, big_endian;
} Reader;

typedef struct
{
	unsigned int group, element;
	char vr[3];
	unsigned int length;   /* 0xFFFFFFFF: undefined */
	size_t value;          /* where the value starts */
} Element;

#define UNDEFINED 0xFFFFFFFFu

static unsigned int u16_at(const unsigned char *p, int big)
{
	return big ? ((unsigned int)p[0] << 8 | p[1]) : ((unsigned int)p[1] << 8 | p[0]);
}

static unsigned int u32_at(const unsigned char *p, int big)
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
static int next_element(Reader *r, Element *e)
{
	const unsigned char *p;
	if (r->pos + 8 > r->size)
		return 0;
	p = r->data + r->pos;
	e->group = u16_at(p, r->big_endian);
	e->element = u16_at(p + 2, r->big_endian);
	e->vr[0] = e->vr[1] = e->vr[2] = 0;
	if (e->group == 0xFFFE || !r->explicit_vr)
	{
		e->length = u32_at(p + 4, r->big_endian);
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
			e->length = u32_at(p + 8, r->big_endian);
			r->pos += 12;
		}
		else
		{
			e->length = u16_at(p + 6, r->big_endian);
			r->pos += 8;
		}
	}
	e->value = r->pos;
	if (e->length != UNDEFINED && e->length > r->size - r->pos)
		return 0;
	return 1;
}

/* Skips a value of undefined length: a sequence of items, each of defined
 * length or made of elements up to an item delimiter, closed by a sequence
 * delimiter. The elements of an item may themselves be sequences. */
static int skip_undefined(Reader *r, int depth)
{
	Element e;
	if (depth > 32)
		return 0;
	while (next_element(r, &e))
	{
		if (e.group == 0xFFFE && e.element == 0xE0DD)  /* sequence delimiter */
			return 1;
		if (e.group == 0xFFFE && e.element == 0xE000)  /* item */
		{
			if (e.length != UNDEFINED)
			{
				r->pos += e.length;
				continue;
			}
			/* the elements of the item, up to its delimiter */
			for (;;)
			{
				Element f;
				if (!next_element(r, &f))
					return 0;
				if (f.group == 0xFFFE && f.element == 0xE00D)
					break;
				if (f.length == UNDEFINED)
				{
					if (!skip_undefined(r, depth + 1))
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

static unsigned int us_value(const Reader *r, const Element *e)
{
	return e->length >= 2 ? u16_at(r->data + e->value, r->big_endian) : 0;
}

/* ---- transfer syntaxes ---- */

static int set_coding(DCMImage *im, Reader *r, int *deflated)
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
static int inflate_rest(DCMImage *im, Reader *r)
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

/* The fragments of the first frame (PS3.5 A.4): after the Basic Offset
 * Table, each frame is one fragment or several. With a single frame, all of
 * them; otherwise those before the second offset of the table or, without
 * a table, up to the end of image marker that closes JPEG, JPEG-LS and
 * JPEG 2000 codestreams alike. RLE frames are always a single fragment. */
static int first_frame(DCMImage *im, Reader *r)
{
	Element e;
	size_t start, total = 0, limit = (size_t)-1;
	unsigned char *joined;
	unsigned int bot_entries = 0;
	size_t bot_pos = 0;

	/* the Basic Offset Table */
	if (!next_element(r, &e) || e.group != 0xFFFE || e.element != 0xE000 || e.length == UNDEFINED)
		return DCM_ERR_FORMAT;
	bot_pos = e.value;
	bot_entries = e.length / 4;
	r->pos += e.length;
	start = r->pos;
	if (im->frames > 1 && bot_entries > 1)
		limit = u32_at(r->data + bot_pos + 4, 0);

	joined = (unsigned char *)malloc(r->size - r->pos);
	if (!joined)
		return DCM_ERR_MEMORY;
	while (next_element(r, &e))
	{
		size_t offset = e.value - 8 - start;
		if (e.group == 0xFFFE && e.element == 0xE0DD)
			break;
		if (e.group != 0xFFFE || e.element != 0xE000 || e.length == UNDEFINED)
		{
			free(joined);
			return DCM_ERR_FORMAT;
		}
		if (offset >= limit)
			break;
		memcpy(joined + total, r->data + e.value, e.length);
		total += e.length;
		r->pos += e.length;
		if (im->coding == DCM_RLE)
			break;
		if (im->frames > 1 && bot_entries <= 1)
		{
			/* end of image, possibly followed by the pad byte of an odd length */
			size_t n = total;
			while (n > 0 && joined[n - 1] == 0)
				n--;
			if (n >= 2 && joined[n - 2] == 0xFF && joined[n - 1] == 0xD9)
				break;
		}
	}
	if (!total)
	{
		free(joined);
		return DCM_ERR_FORMAT;
	}
	im->owned[1] = joined;
	im->frame = joined;
	im->frame_size = total;
	return DCM_OK;
}

/* ---- the data set ---- */

int dcm_parse(const unsigned char *data, size_t size, DCMImage *im)
{
	Reader r;
	Element e;
	int res, deflated = 0, have_ts = 0;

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
		while (r.pos + 8 <= size && u16_at(data + r.pos, 0) == 0x0002)
		{
			if (!next_element(&r, &e) || e.length == UNDEFINED)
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
		if (u16_at(data, 0) > 0x7FE0 || u16_at(data, 0) == 0)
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

	while (next_element(&r, &e))
	{
		const unsigned char *v = r.data + e.value;
		if (e.group == 0x7FE0 && e.element == 0x0010)
		{
			if (e.length == UNDEFINED)
			{
				if (im->coding == DCM_NATIVE)
					return DCM_ERR_FORMAT;
				res = first_frame(im, &r);
				if (res)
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
		if (e.length == UNDEFINED)
		{
			if (!skip_undefined(&r, 0))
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
					unsigned int n = u16_at(v, r.big_endian);
					im->lut_entries[c] = n ? n : 65536;
					/* the first mapped value is US or SS, as the pixels are */
					im->lut_first[c] = (int)u16_at(v + 2, r.big_endian);
					im->lut_bits[c] = u16_at(v + 4, r.big_endian);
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

	if (!im->frame)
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
	segments = u32_at(f, 0);
	if (segments != im->samples * bytes || segments > 15)
		return NULL;
	out = (unsigned char *)calloc(pixels, (size_t)im->samples * bytes);
	if (!out)
		return NULL;
	for (s = 0; s < segments; s++)
	{
		size_t pos = u32_at(f + 4 + 4 * s, 0);
		size_t end = (s + 1 < segments) ? u32_at(f + 8 + 4 * s, 0) : im->frame_size;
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
	return bytes == 1 ? frame[index] : u16_at(frame + index * 2, big);
}

/* the native frame, or the decoded RLE one, and how to read it */
static const unsigned char *frame_bytes(const DCMImage *im, unsigned char **owned, int *big, int *planar)
{
	size_t need = (size_t)im->rows * im->columns * im->samples * (im->bits_allocated / 8);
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
	/* YBR_FULL_422 stores two luma samples and one pair of chroma per two pixels */
	if (!strcmp(im->photometric, "YBR_FULL_422"))
		need = need * 2 / 3;
	return im->frame_size >= need ? im->frame : NULL;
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
				e = u16_at(im->lut_data[c] + 2 * k, big);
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
