/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / DICOM demultiplexer filter.
 *
 *  Takes a whole DICOM file and outputs one frame: the first, or the one the
 *  argument "item" names. A compressed frame leaves as it is stored, for the decoder of its transfer syntax: JPEG
 *  (baseline, extended 12-bit, lossless), JPEG-LS, JPEG 2000 and HTJ2K. A
 *  native or RLE frame is read here: colour leaves as RGB, grey as 16-bit
 *  grey with what it takes to display it - Bits Stored, Pixel
 *  Representation, Rescale Slope and Intercept, the first window and the VOI
 *  LUT function, MONOCHROME1 - for a windowing filter to apply. A compressed
 *  grey frame carries the same properties, and asks its decoder for 16-bit
 *  grey by declaring that pixel format.
 *
 *  The attributes of the file - patient, study, device - and the number of its
 *  frames go to the page as a JSON text, the property "Metadata" of the output
 *  pid.
 *
 *  The file layout is read in dcm_parse.c, and turned into JSON in
 *  dcm_json.c, which see nothing of GPAC.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <stdlib.h>
#include <string.h>

#include "dcm_parse.h"

/* GPAC has no grey format deeper than 8 bits, and no codec id for JPEG-LS:
 * these two are shared, by value, with the decoders and the windowing
 * filter. GREY16: one sample per pixel, 16-bit little endian, the stored
 * value right-aligned. */
#ifndef GF_PIXEL_GREY16
#define GF_PIXEL_GREY16 GF_4CC('G', 'R', '1', '6')
#endif
#ifndef GF_CODECID_JPEG_LS
#define GF_CODECID_JPEG_LS GF_4CC('j', 'l', 's', ' ')
#endif

typedef struct
{
	/* the argument: the frame to output, from 1; 0 for the default, the first */
	u32 item;

	GF_FilterPid *ipid, *opid;
	Bool done;
} GF_DCMDmxCtx;

static GF_Err dcmdmx_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_DCMDmxCtx *ctx = (GF_DCMDmxCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
		{
			gf_filter_pid_remove(ctx->opid);
			ctx->opid = NULL;
		}
		ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;
	ctx->ipid = pid;
	/* the whole file in one packet */
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	return GF_OK;
}

static Bool dcmdmx_process_event(GF_Filter *filter, const GF_FilterEvent *evt)
{
	/* nothing to seek in a still picture; let the source run */
	return GF_FALSE;
}

/* what a windowing filter needs to turn stored grey values into display ones */
static void set_grey_properties(GF_FilterPid *opid, const DCMImage *im)
{
	gf_filter_pid_set_property_str(opid, "BitsStored", &PROP_UINT(im->bits_stored));
	gf_filter_pid_set_property_str(opid, "PixelSigned", &PROP_BOOL(im->pixel_signed ? GF_TRUE : GF_FALSE));
	gf_filter_pid_set_property_str(opid, "RescaleSlope", &PROP_DOUBLE(im->rescale_slope));
	gf_filter_pid_set_property_str(opid, "RescaleIntercept", &PROP_DOUBLE(im->rescale_intercept));
	if (im->has_window)
	{
		gf_filter_pid_set_property_str(opid, "WindowCenter", &PROP_DOUBLE(im->window_center));
		gf_filter_pid_set_property_str(opid, "WindowWidth", &PROP_DOUBLE(im->window_width));
		gf_filter_pid_set_property_str(opid, "VOILUTFunction", &PROP_STRING(im->voi_function));
	}
	gf_filter_pid_set_property_str(opid, "GreyInverted", &PROP_BOOL(!strcmp(im->photometric, "MONOCHROME1") ? GF_TRUE : GF_FALSE));
}

static GF_Err dcmdmx_process(GF_Filter *filter)
{
	GF_DCMDmxCtx *ctx = (GF_DCMDmxCtx *)gf_filter_get_udta(filter);
	GF_FilterPacket *pck, *dst;
	const u8 *data;
	u8 *output;
	u32 size, out_size, codec_id = GF_CODECID_RAW, pixfmt, stride;
	DCMImage im;
	char *metadata;
	int res, grey, missing;

	if (ctx->done)
		return GF_EOS;
	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			ctx->done = GF_TRUE;
			if (ctx->opid)
				gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		return GF_OK;
	}
	data = gf_filter_pck_get_data(pck, &size);
	if (!data)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_IO_ERR;
	}

	ctx->done = GF_TRUE;
	res = dcm_parse(data, size, ctx->item, &im);
	/* a frame that is not there: the output pid tells the page what the file
	 * holds, and ends without a packet */
	missing = res == DCM_ERR_ITEM;
	if (missing)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[DCMDmx] %s\n", im.message));
	}
	else if (res)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[DCMDmx] %s%s%s\n",
			res == DCM_ERR_UNSUPPORTED ? "Unsupported DICOM image" : res == DCM_ERR_MEMORY ? "Out of memory" : "Not a valid DICOM image",
			im.message[0] ? ": " : "", im.message));
		dcm_free(&im);
		gf_filter_pid_drop_packet(ctx->ipid);
		/* no output pid yet: without this, the session waits for one */
		gf_filter_setup_failure(filter, res == DCM_ERR_UNSUPPORTED ? GF_NOT_SUPPORTED : GF_NON_COMPLIANT_BITSTREAM);
		return GF_NON_COMPLIANT_BITSTREAM;
	}
	if (im.frames > 1 && !ctx->item)
		GF_LOG(GF_LOG_WARNING, GF_LOG_CONTAINER, ("[DCMDmx] %u frames, the first one is shown\n", im.frames));

	grey = dcm_is_grey(&im);
	switch (im.coding)
	{
	case DCM_JPEG: codec_id = GF_CODECID_JPEG; break;
	case DCM_JPEGLS: codec_id = GF_CODECID_JPEG_LS; break;
	case DCM_J2K: codec_id = GF_CODECID_J2K; break;
	default: break;
	}
	if (codec_id != GF_CODECID_RAW && !grey && strcmp(im.photometric, "PALETTE COLOR") == 0)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[DCMDmx] Compressed PALETTE COLOR frames are not supported\n"));
		dcm_free(&im);
		gf_filter_pid_drop_packet(ctx->ipid);
		gf_filter_setup_failure(filter, GF_NOT_SUPPORTED);
		return GF_NOT_SUPPORTED;
	}
	pixfmt = grey ? GF_PIXEL_GREY16 : GF_PIXEL_RGB;
	stride = im.columns * (grey ? 2 : 3);

	ctx->opid = gf_filter_pid_new(filter);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(codec_id));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(im.columns));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(im.rows));
	/* for a compressed frame, what the decoder is asked to produce */
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(pixfmt));
	if (codec_id == GF_CODECID_RAW)
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(stride));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(1000));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_NB_FRAMES, &PROP_UINT(1));
	if (grey)
		set_grey_properties(ctx->opid, &im);
	/* for the page: the attributes of the file, see meta_json.h */
	metadata = dcm_metadata(&im);
	if (metadata)
	{
		gf_filter_pid_set_property_str(ctx->opid, "Metadata", &PROP_STRING(metadata));
		free(metadata);
	}
	if (missing)
	{
		dcm_free(&im);
		gf_filter_pid_drop_packet(ctx->ipid);
		gf_filter_pid_set_eos(ctx->opid);
		return GF_EOS;
	}

	out_size = (codec_id == GF_CODECID_RAW) ? stride * im.rows : (u32)im.frame_size;
	dst = gf_filter_pck_new_alloc(ctx->opid, out_size, &output);
	if (!dst)
	{
		dcm_free(&im);
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OUT_OF_MEM;
	}
	if (codec_id != GF_CODECID_RAW)
		memcpy(output, im.frame, im.frame_size);
	else
	{
		/* 16-bit grey is little endian, as wasm is */
		res = grey ? dcm_grey16(&im, (unsigned short *)output) : dcm_rgb8(&im, output);
		if (res)
		{
			GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[DCMDmx] %s pixel data\n", res == DCM_ERR_UNSUPPORTED ? "Unsupported" : "Broken"));
			gf_filter_pck_discard(dst);
			dcm_free(&im);
			gf_filter_pid_drop_packet(ctx->ipid);
			gf_filter_pid_set_eos(ctx->opid);
			return GF_NON_COMPLIANT_BITSTREAM;
		}
	}
	dcm_free(&im);
	gf_filter_pid_drop_packet(ctx->ipid);

	gf_filter_pck_set_cts(dst, 0);
	gf_filter_pck_set_duration(dst, 1000);
	gf_filter_pck_set_sap(dst, GF_FILTER_SAP_1);
	gf_filter_pck_send(dst);
	gf_filter_pid_set_eos(ctx->opid);
	return GF_EOS;
}

static const char *dcmdmx_probe_data(const u8 *data, u32 size, GF_FilterProbeScore *score)
{
	if (size >= 132 && !memcmp(data + 128, "DICM", 4))
	{
		*score = GF_FPROBE_SUPPORTED;
		return "application/dicom";
	}
	return NULL;
}

static const GF_FilterCapability DCMDmxCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "dcm|dicom|dic"),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, "application/dicom"),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_JPEG),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_JPEG_LS),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_J2K),
};

#define OFFS(_n) #_n, offsetof(GF_DCMDmxCtx, _n)
static const GF_FilterArgs DCMDmxArgs[] =
	{
		{OFFS(item), "frame to output, from 1; 0 outputs the first one", GF_PROP_UINT, "0", NULL, 0},
		{0}};

GF_FilterRegister DCMDmxRegister = {
	.name = "dcmdmx",
	GF_FS_SET_DESCRIPTION("DICOM demultiplexer")
		GF_FS_SET_HELP("This filter reads DICOM files (.dcm) and outputs one frame, the first unless item says otherwise: native and RLE pixels decoded, JPEG, JPEG-LS, JPEG 2000 and HTJ2K ones as they are stored, for their decoder. Grey frames leave as 16-bit grey with the rescale and window of the file, for a windowing filter.")
			.private_size = sizeof(GF_DCMDmxCtx),
	.args = DCMDmxArgs,
	SETCAPS(DCMDmxCaps),
	.configure_pid = dcmdmx_configure_pid,
	.process = dcmdmx_process,
	.process_event = dcmdmx_process_event,
	.probe_data = dcmdmx_probe_data,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE dcmdmx_register(GF_FilterSession *session)
{
	return &DCMDmxRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_dcmdmx(void)
{
	gf_filter_auto_register("dcmdmx", dcmdmx_register);
}
