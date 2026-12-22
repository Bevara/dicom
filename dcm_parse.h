/*
 *  DICOM reader: the attributes of an image and one of its frames, as stored.
 *  It sees neither GPAC nor any codec, and builds natively too: the GPAC
 *  filter (dmx_dcm.c) hands compressed frames to the decoder of their
 *  transfer syntax, and only reads native and RLE pixels itself.
 *
 *  Copyright (c) 2026 Bevara Technologies, LLC, LGPL-3.0-or-later.
 */

#ifndef _DCM_PARSE_H_
#define _DCM_PARSE_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum
{
	DCM_NATIVE,  /* implicit or explicit VR, little or big endian, deflated */
	DCM_RLE,     /* RLE Lossless, 1.2.840.10008.1.2.5 */
	DCM_JPEG,    /* JPEG baseline, extended, lossless (1.2.840.10008.1.2.4.50 to .70) */
	DCM_JPEGLS,  /* JPEG-LS lossless and near-lossless (.80, .81) */
	DCM_J2K      /* JPEG 2000 and HTJ2K (.90, .91, .201 to .203) */
} DCMCoding;

typedef struct
{
	DCMCoding coding;
	char transfer_syntax[68];
	int big_endian;            /* of native pixels */

	unsigned int rows, columns, samples, frames;
	unsigned int bits_allocated, bits_stored, high_bit;
	int pixel_signed;          /* Pixel Representation 1 */
	int planar;                /* Planar Configuration 1: one plane after another */
	char photometric[20];      /* MONOCHROME1, MONOCHROME2, RGB, PALETTE COLOR, YBR_FULL... */

	int has_window;            /* the first of the windows the file gives */
	double window_center, window_width;
	char voi_function[20];     /* LINEAR (default), LINEAR_EXACT, SIGMOID */
	double rescale_slope, rescale_intercept;

	/* PALETTE COLOR: red, green, blue */
	unsigned int lut_entries[3];
	int lut_first[3];
	unsigned int lut_bits[3];
	const unsigned char *lut_data[3];
	size_t lut_size[3];

	/* Which frame was read, from 1; 0 if the one asked for is not there. The
	 * file may hold fewer frames than Number of Frames says: present is how
	 * many can be read. */
	unsigned int item, present;
	double frame_time;         /* of one frame, in milliseconds; 0 if not given */

	/* that frame: native pixels, or the codestream of a compressed one */
	const unsigned char *frame;
	size_t frame_size;

	/* the data set, once inflated: what follows the file meta information */
	const unsigned char *dataset;
	size_t dataset_size;
	int explicit_vr;

	/* what the reader allocated: an inflated data set, joined fragments */
	unsigned char *owned[2];
	char message[128];
} DCMImage;

/* item: the frame to read, from 1; 0 for the one shown by default, the first.
 * Returns 0, or one of the codes below. dcm_free is to be called either way.
 * With DCM_ERR_ITEM, everything but the frame is known. */
int dcm_parse(const unsigned char *data, size_t size, unsigned int item, DCMImage *image);
void dcm_free(DCMImage *image);

/* Grey frames (one sample per pixel, MONOCHROME1 or MONOCHROME2), native or
 * RLE: rows * columns 16-bit values, the stored ones, right-aligned - signed
 * values keep their two's complement bits, masked to Bits Stored by nobody
 * here. */
int dcm_grey16(const DCMImage *image, unsigned short *out);

/* Colour frames (RGB, YBR_FULL, YBR_FULL_422, PALETTE COLOR), native or RLE:
 * rows * columns * 3 bytes of 8-bit RGB. */
int dcm_rgb8(const DCMImage *image, unsigned char *out);

/* What the file says of itself, as a JSON text to free(): the attributes of
 * the data set in the DICOM JSON model (PS3.18, F.2), and the few that every
 * kind of file has in common. NULL if there is no memory for it. Reads the
 * data set again from its start: the image must not have been freed. */
char *dcm_metadata(const DCMImage *image);

/* 1 for a frame that leaves as grey (and then goes to a windowing filter),
 * 0 for one that leaves as RGB */
int dcm_is_grey(const DCMImage *image);

#define DCM_OK               0
#define DCM_ERR_MEMORY      -1
#define DCM_ERR_FORMAT      -2   /* not DICOM, or a broken data set */
#define DCM_ERR_UNSUPPORTED -3   /* a transfer syntax, photometric interpretation or size it does not handle */
#define DCM_ERR_ITEM        -4   /* the file does not hold the frame asked for */

#ifdef __cplusplus
}
#endif

#endif
