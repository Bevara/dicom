/*
 *  Walking through a DICOM data set, element by element: what dcm_parse.c and
 *  dcm_json.c share. PS3.5, 7.1 (data elements) and 7.5 (sequences).
 *
 *  Copyright (c) 2026 Bevara Technologies, LLC, LGPL-3.0-or-later.
 */

#ifndef _DCM_READER_H_
#define _DCM_READER_H_

#include <stddef.h>

typedef struct
{
	const unsigned char *data;
	size_t size, pos;
	int explicit_vr, big_endian;
} DCMReader;

typedef struct
{
	unsigned int group, element;
	char vr[3];
	unsigned int length;   /* 0xFFFFFFFF: undefined */
	size_t value;          /* where the value starts */
} DCMElement;

#define DCM_UNDEFINED 0xFFFFFFFFu

unsigned int dcm_u16(const unsigned char *p, int big);
unsigned int dcm_u32(const unsigned char *p, int big);

/* Reads the header of the next element and moves to its value: 0 at the end
 * of the data, or if the value would run past it. */
int dcm_next_element(DCMReader *r, DCMElement *e);

/* Skips a value of undefined length, its delimiter included. */
int dcm_skip_undefined(DCMReader *r, int depth);

#endif
