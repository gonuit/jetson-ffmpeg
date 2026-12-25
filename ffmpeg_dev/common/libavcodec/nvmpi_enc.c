#include <nvmpi.h>
#include "avcodec.h"
#include "internal.h"
#include <stdio.h>
#include <unistd.h>
#include "libavutil/avstring.h"
#include "libavutil/avutil.h"
#include "libavutil/common.h"
#include "libavutil/imgutils.h"
#include "libavutil/log.h"
#include "libavutil/opt.h"
#include "libavutil/mem.h"

#include "version.h"

//compatibility with ffmpeg 8.0+. FF_PROFILE renamed with AV_PROFILE
#if (LIBAVCODEC_VERSION_MAJOR >= 62 && LIBAVCODEC_VERSION_MINOR>= 11) || (LIBAVCODEC_VERSION_MAJOR >= 100)
#define FF_PROFILE_H264_INTRA AV_PROFILE_H264_INTRA
#define FF_PROFILE_UNKNOWN AV_PROFILE_UNKNOWN
#define FF_PROFILE_H264_HIGH AV_PROFILE_H264_HIGH
#define FF_PROFILE_H264_BASELINE AV_PROFILE_H264_BASELINE
#define FF_PROFILE_H264_MAIN AV_PROFILE_H264_MAIN
#define FF_PROFILE_HEVC_MAIN AV_PROFILE_HEVC_MAIN
#define FF_PROFILE_HEVC_MAIN_10 AV_PROFILE_HEVC_MAIN_10
#endif

#if (LIBAVCODEC_VERSION_MAJOR >= 58 && LIBAVCODEC_VERSION_MINOR>= 134) || (LIBAVCODEC_VERSION_MAJOR >= 59)
#define NVMPI_FF_NEW_API
#include "encode.h"
#endif
#if (LIBAVCODEC_VERSION_MAJOR >= 60)
#include "codec_internal.h"
#include "hwconfig.h"
#include "libavutil/hwcontext.h"
#include "libavutil/hwcontext_drm.h"
#define NVMPI_DRM_PRIME_INPUT
#endif

static const AVRational NVENC_TIMEBASE = {1, 1000000};

//the closed-source nv v4l2 plugin prints a banner to stdout when the encoder
//device is opened, which corrupts piped output (-f mp4 pipe:1). Shadow stdout
//with stderr while the device is created.
static int nvmpi_shadow_stdout(void)
{
	int fd;
	fflush(stdout);
	fd = dup(1);
	if(fd >= 0) dup2(2, 1);
	return fd;
}

static void nvmpi_restore_stdout(int fd)
{
	if(fd < 0) return;
	fflush(stdout);
	dup2(fd, 1);
	close(fd);
}

#define OPT_packet_pool_size_MIN 1
#define OPT_packet_pool_size_MAX 32
#define OPT_packet_pool_size_DEFAULT 10

//values of the rc option
#define NVMPI_RC_CBR 0
#define NVMPI_RC_VBR 1
#define NVMPI_RC_CQP 2

typedef struct {
	const AVClass *class;
	nvmpictx* ctx;
	int num_capture_buffers;
	int packet_pool_size;
	int profile;
	int level;
	int rc;
	int preset;
	int tier;
	int qp;
	int qp_i;
	int qp_p;
	int qp_b;
	int twopass;
	int packet_size; //bytes of one packet, set by the encoder at creation
	int encoder_flushing;
	AVFrame *frame; //tmp frame
	//drm_prime input: refs held while frames sit queued in V4L2
	int hw_input;
	enum AVPixelFormat hw_sw_format;
	AVFrame **held_frames;
	int held_count;
	int held_pos;
}nvmpiEncodeContext;

nvPacket* nvmpienc_nvPacket_alloc(AVCodecContext *avctx, int bufSize);
void nvmpienc_nvPacket_free(nvPacket* nPkt);
int nvmpienc_nvPacket_reset(nvPacket* nPkt, AVCodecContext *avctx, int bufSize);
int nvmpienc_initPktPool(AVCodecContext *avctx, int pktNum);
int nvmpienc_deinitPktPool(AVCodecContext *avctx);

//alloc nvPacket and AVPacket buffer;
nvPacket* nvmpienc_nvPacket_alloc(AVCodecContext *avctx, int bufSize)
{
	AVPacket* pkt = av_packet_alloc();
	nvPacket* nPkt = (nvPacket*)malloc(sizeof(nvPacket));
	int res;
	memset(nPkt, 0, sizeof(nvPacket));
#if LIBAVCODEC_VERSION_MAJOR >= 60
	if((res = ff_get_encode_buffer(avctx, pkt, bufSize, 0)))
#else
	if((res = ff_alloc_packet2(avctx,pkt,bufSize,bufSize)))
#endif
	{
		av_packet_free(&pkt);
		free(nPkt);
		return NULL;
	}
	nPkt->privData = pkt;
	nPkt->payload = pkt->data;
	return nPkt;
}

void nvmpienc_nvPacket_free(nvPacket* nPkt)
{
	AVPacket* pkt = nPkt->privData;
	av_packet_free(&pkt);
	free(nPkt);
}

int nvmpienc_nvPacket_reset(nvPacket* nPkt, AVCodecContext *avctx, int bufSize)
{
	AVPacket* pkt = nPkt->privData;
	int res;
#if LIBAVCODEC_VERSION_MAJOR >= 60
	if((res = ff_get_encode_buffer(avctx, pkt, bufSize, 0)))
#else
	if((res = ff_alloc_packet2(avctx,pkt,bufSize,bufSize)))
#endif
	{
		return -1;
	}
	nPkt->payload = pkt->data;
	nPkt->payload_size = 0;
	nPkt->flags = 0;
	nPkt->pts = 0;
	return 0;
}

//must call after nvmpi_create_encoder() to preallocate buffers
int nvmpienc_initPktPool(AVCodecContext *avctx, int pktNum)
{
	nvmpiEncodeContext * nvmpi_context = avctx->priv_data;
	nvmpi_context->packet_size = nvmpi_encoder_get_packet_size(nvmpi_context->ctx);
	//TODO free allocated mem on error
	for(int i=0;i<pktNum;i++)
	{
		nvPacket* nPkt = nvmpienc_nvPacket_alloc(avctx, nvmpi_context->packet_size);
		nvmpi_encoder_qEmptyPacket(nvmpi_context->ctx, nPkt);
	}
	return 0;
}

//must call before nvmpi_encoder_close() too free buffers memory
int nvmpienc_deinitPktPool(AVCodecContext *avctx)
{
	nvmpiEncodeContext * nvmpi_context = avctx->priv_data;
	nvmpictx *ctx = nvmpi_context->ctx;
	nvPacket* nPkt;
	
	while(nvmpi_encoder_dqEmptyPacket(ctx, &nPkt) == 0)
	{
		AVPacket* pkt = nPkt->privData;
		av_packet_free(&pkt);
		free(nPkt);
	}
	while(nvmpi_encoder_get_packet(ctx, &nPkt) == 0)
	{
		AVPacket* pkt = nPkt->privData;
		av_packet_free(&pkt);
		free(nPkt);
	}
	
	//TODO check that all mem returned to nothing
	return 0;
}

//minimal AV1 OBU walk to locate the sequence header OBU (type 1) in a temporal unit.
//returns the OBU start offset and stores its full length (header + size field + payload)
//in *obu_len, or returns -1 if not found or malformed.
static int nvmpienc_av1_find_seq_header(const uint8_t *buf, int size, int *obu_len)
{
	int pos = 0;
	while(pos < size)
	{
		int start = pos;
		uint8_t hdr = buf[pos++];
		int type = (hdr >> 3) & 0xF;
		int64_t obu_size;
		if(hdr & 0x80) return -1; //obu_forbidden_bit
		if(hdr & 0x4) //obu_extension_flag
		{
			if(pos >= size) return -1;
			pos++;
		}
		if(hdr & 0x2) //obu_has_size_field
		{
			int shift = 0, byte;
			obu_size = 0;
			do {
				if(pos >= size || shift > 56) return -1;
				byte = buf[pos++];
				obu_size |= (int64_t)(byte & 0x7F) << shift;
				shift += 7;
			} while(byte & 0x80);
		}
		else
		{
			obu_size = size - pos; //only valid for the last OBU of the temporal unit
		}
		if(pos + obu_size > size) return -1;
		if(type == 1) //OBU_SEQUENCE_HEADER
		{
			*obu_len = (int)(pos + obu_size - start);
			return start;
		}
		pos += obu_size;
	}
	return -1;
}

static av_cold int nvmpi_encode_init(AVCodecContext *avctx)
{
	nvmpiEncodeContext * nvmpi_context = avctx->priv_data;

	nvEncParam param={0};

	param.width=avctx->width;
	param.height=avctx->height;
	param.bitrate=avctx->bit_rate;
	param.vbv_buffer_size = avctx->rc_buffer_size;
	//TODO use rc_initial_buffer_occupancy or ignore?
	param.mode_vbr=0;
	param.idr_interval=60;
	param.iframe_interval=30;
	param.peak_bitrate=avctx->rc_max_rate;
	param.fps_n=avctx->framerate.num;
	param.fps_d=avctx->framerate.den;
	param.profile=nvmpi_context->profile& ~FF_PROFILE_H264_INTRA;
	if(avctx->codec->id == AV_CODEC_ID_HEVC)
		param.profile=(nvmpi_context->profile == FF_PROFILE_UNKNOWN)?0:nvmpi_context->profile;
	param.level=nvmpi_context->level;
	param.level_high_tier=nvmpi_context->tier;
	param.two_pass_cbr=nvmpi_context->twopass;
	param.capture_num=nvmpi_context->num_capture_buffers;
	//param.packet_pool_size=nvmpi_context->packet_pool_size;
	param.hw_preset_type=nvmpi_context->preset;
	param.insert_spspps_idr=(avctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER)?0:1;
	//10-bit input (HEVC only -> Main 10); everything else feeds 8-bit yuv420p
	param.inputPixFormat=(avctx->pix_fmt == AV_PIX_FMT_P010LE)?NV_PIX_P010:NV_PIX_YUV420;

	//constant QP: -rc cqp, or any of the QP options without -rc
	if(nvmpi_context->rc==NVMPI_RC_CQP ||
	   (nvmpi_context->rc<0 && (nvmpi_context->qp>=0 || nvmpi_context->qp_i>=0 ||
	                            nvmpi_context->qp_p>=0 || nvmpi_context->qp_b>=0)))
	{
		int qp_i = nvmpi_context->qp_i>=0 ? nvmpi_context->qp_i : nvmpi_context->qp;
		int qp_p = nvmpi_context->qp_p>=0 ? nvmpi_context->qp_p : nvmpi_context->qp;
		int qp_b = nvmpi_context->qp_b>=0 ? nvmpi_context->qp_b : nvmpi_context->qp;
		if(avctx->codec->id == AV_CODEC_ID_AV1)
		{
			av_log(avctx, AV_LOG_ERROR, "constant QP is available for h264_nvmpi and hevc_nvmpi only\n");
			return AVERROR(EINVAL);
		}
		if(qp_i<0 || qp_p<0 || qp_b<0)
		{
			av_log(avctx, AV_LOG_ERROR, "constant QP needs -qp, or all of -qp_i, -qp_p and -qp_b\n");
			return AVERROR(EINVAL);
		}
		param.mode_cqp=1;
		param.qp_i=qp_i;
		param.qp_p=qp_p;
		param.qp_b=qp_b;
	}
	else if(nvmpi_context->qp>=0 || nvmpi_context->qp_i>=0 || nvmpi_context->qp_p>=0 || nvmpi_context->qp_b>=0)
	{
		av_log(avctx, AV_LOG_ERROR, "the QP options need -rc cqp\n");
		return AVERROR(EINVAL);
	}

	//colour description of the frames -> VUI (H.264/HEVC)
	switch(avctx->colorspace)
	{
		case AVCOL_SPC_BT709:
			param.colorspace=NV_COLORSPACE_BT709;
			break;
		case AVCOL_SPC_BT470BG:
		case AVCOL_SPC_SMPTE170M:
			param.colorspace=NV_COLORSPACE_BT601;
			break;
		case AVCOL_SPC_BT2020_NCL:
			param.colorspace=NV_COLORSPACE_BT2020;
			break;
		default:
			if(avctx->colorspace != AVCOL_SPC_UNSPECIFIED)
				av_log(avctx, AV_LOG_WARNING, "the encoder cannot signal this colorspace, the stream carries none\n");
			break;
	}
	param.full_range=(avctx->color_range == AVCOL_RANGE_JPEG);

#ifdef NVMPI_DRM_PRIME_INPUT
	nvmpi_context->hw_input = (avctx->pix_fmt == AV_PIX_FMT_DRM_PRIME);
	if(nvmpi_context->hw_input)
	{
		nvmpi_context->hw_sw_format = AV_PIX_FMT_NV12;
		if(avctx->hw_frames_ctx)
		{
			AVHWFramesContext *hwf = (AVHWFramesContext*)avctx->hw_frames_ctx->data;
			if(hwf->sw_format == AV_PIX_FMT_P010LE && avctx->codec->id == AV_CODEC_ID_HEVC)
				nvmpi_context->hw_sw_format = AV_PIX_FMT_P010LE;
			else if(hwf->sw_format != AV_PIX_FMT_NV12)
			{
				av_log(avctx, AV_LOG_ERROR, "drm_prime input must carry NV12%s, got %s\n",
					avctx->codec->id == AV_CODEC_ID_HEVC ? " or P010" : "",
					av_get_pix_fmt_name(hwf->sw_format));
				return AVERROR(EINVAL);
			}
		}
		param.useDmabufInput = 1;
		param.inputPixFormat = (nvmpi_context->hw_sw_format == AV_PIX_FMT_P010LE) ?
			NV_PIX_P010 : NV_PIX_NV12;
		//frames stay queued in V4L2 until their buffer slot recycles
		nvmpi_context->held_count = nvmpi_context->num_capture_buffers + 2;
		nvmpi_context->held_frames = av_calloc(nvmpi_context->held_count, sizeof(AVFrame*));
		if(!nvmpi_context->held_frames) return AVERROR(ENOMEM);
	}
#endif

	nvmpi_context->frame = av_frame_alloc();
	if (!nvmpi_context->frame) return AVERROR(ENOMEM);

	if(nvmpi_context->rc==NVMPI_RC_VBR){
		param.mode_vbr=1;
	}

	if(avctx->qmin >= 0 && avctx->qmax >= 0){
		param.qmin=avctx->qmin;
		param.qmax=avctx->qmax;
	}

	if (avctx->refs >= 0){
		param.refs=avctx->refs;

	}

	if(avctx->max_b_frames > 0 && avctx->max_b_frames < 3){
		param.max_b_frames=avctx->max_b_frames;
	}

	if(avctx->gop_size>0){
		param.idr_interval=param.iframe_interval=avctx->gop_size;

	}

	if(avctx->codec->id == AV_CODEC_ID_AV1)
	{
		//AV1 has no SPS/PPS and no H.264/HEVC-style profile/level controls in the HW
		param.profile=0;
		param.level=0;
		param.insert_spspps_idr=0;
	}

	//TODO should replace it. must gen extradata directly without calling for encoder
	if ((avctx->flags & AV_CODEC_FLAG_GLOBAL_HEADER) && (avctx->codec->id == AV_CODEC_ID_H264 || avctx->codec->id == AV_CODEC_ID_H265 || avctx->codec->id == AV_CODEC_ID_AV1))
	{
		uint8_t *dst[4];
		int linesize[4];
		nvFrame _nvframe={0};
		nvPacket *nPkt;
		nvmpictx *_ctx;
		int i;
		int ret;
		int64_t shiftPts = 1000000/param.fps_n;
		if(avctx->codec->id == AV_CODEC_ID_H264) param.codingType = NV_VIDEO_CodingH264;
		else if(avctx->codec->id == AV_CODEC_ID_AV1) param.codingType = NV_VIDEO_CodingAV1;
		else param.codingType = NV_VIDEO_CodingHEVC;
		//the pre-run feeds dummy CPU frames; with drm_prime input the
		//throwaway encoder runs in CPU mode at the same bit depth so the
		//extradata (SPS profile) matches
		enum AVPixelFormat dummyFmt = avctx->pix_fmt;
		char savedDmabufInput = param.useDmabufInput;
		nvPixFormat savedPixFormat = param.inputPixFormat;
		if(nvmpi_context->hw_input)
		{
			param.useDmabufInput = 0;
			if(param.inputPixFormat == NV_PIX_P010)
				dummyFmt = AV_PIX_FMT_P010LE;
			else
			{
				dummyFmt = AV_PIX_FMT_YUV420P;
				param.inputPixFormat = NV_PIX_YUV420;
			}
		}
		ret = av_image_alloc(dst, linesize,avctx->width,avctx->height,dummyFmt,1);
		if(ret < 0)
		{
			av_frame_free(&nvmpi_context->frame);
			return ret;
		}

		int saved_stdout = nvmpi_shadow_stdout();
		nvmpi_context->ctx = nvmpi_create_encoder(&param);
		nvmpi_restore_stdout(saved_stdout);
		_ctx = nvmpi_context->ctx;
		if(!_ctx)
		{
			av_freep(&dst[0]);
			av_frame_free(&nvmpi_context->frame);
			av_log(avctx, AV_LOG_ERROR, "failed to create the nvmpi encoder (is the codec hardware available?)\n");
			return AVERROR_EXTERNAL;
		}
		nvmpienc_initPktPool(avctx,nvmpi_context->packet_pool_size);
		i=0;
		_nvframe.timestamp=0;

		while(true)
		{
			_nvframe.payload[0]=dst[0];
			_nvframe.payload[1]=dst[1];
			_nvframe.payload[2]=dst[2];
			_nvframe.payload_size[0]=linesize[0]*avctx->height;
			_nvframe.payload_size[1]=linesize[1]*avctx->height/2;
			_nvframe.payload_size[2]=linesize[2]*avctx->height/2;
			_nvframe.linesize[0]=linesize[0];
			_nvframe.linesize[1]=linesize[1];
			_nvframe.linesize[2]=linesize[2];
			_nvframe.timestamp+=shiftPts;

			nvmpi_encoder_put_frame(_ctx,&_nvframe);

			ret=nvmpi_encoder_get_packet(_ctx,&nPkt);

			if(ret<0)
				continue;

			if(param.codingType == NV_VIDEO_CodingAV1)
			{
				//AV1 extradata is the sequence header OBU from the first temporal unit
				int obu_len = 0;
				int obu_off = nvmpienc_av1_find_seq_header(nPkt->payload, nPkt->payload_size, &obu_len);
				if(obu_off < 0)
				{
					av_log(avctx, AV_LOG_WARNING, "no AV1 sequence header OBU in first encoded packet, extradata not set\n");
				}
				else
				{
					avctx->extradata_size = obu_len;
					avctx->extradata	= av_mallocz( avctx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE );
					memcpy( avctx->extradata, nPkt->payload+obu_off, avctx->extradata_size);
					memset( avctx->extradata + avctx->extradata_size, 0, AV_INPUT_BUFFER_PADDING_SIZE );
				}
			}
			else
			{
			//find idr index
			while(i + 4 < nPkt->payload_size)
			{
				//check if nal start code
				if(nPkt->payload[i] == 0 && nPkt->payload[i+1] == 0 && nPkt->payload[i+2] == 0 && nPkt->payload[i+3] == 0x01)
				{
					if(param.codingType == NV_VIDEO_CodingH264)
					{
						//h264 idr
						if(nPkt->payload[i+4] == 0x65) break;
					}
					else // NV_VIDEO_CodingHEVC:
					{
						//h265 idr
						if(nPkt->payload[i+4] == 0x26 || nPkt->payload[i+4] == 0x28) break;
					}
				}
				i++;
			}

			if(i + 4 >= nPkt->payload_size)
			{
				av_log(avctx, AV_LOG_WARNING, "no IDR NAL in first encoded packet, extradata not set\n");
			}
			else
			{
			avctx->extradata_size=i;
			avctx->extradata	= av_mallocz( avctx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE );
			memcpy( avctx->extradata, nPkt->payload,avctx->extradata_size);
			memset( avctx->extradata + avctx->extradata_size, 0, AV_INPUT_BUFFER_PADDING_SIZE );
			}
			}
			
			nvmpienc_nvPacket_free(nPkt);
			nPkt = nvmpienc_nvPacket_alloc(avctx, nvmpi_context->packet_size);

			//return buffer to pool. Must happen before put_frame(NULL): the
			//flush can only complete if the DQ thread has a free packet slot.
			nvmpi_encoder_qEmptyPacket(nvmpi_context->ctx, nPkt);
			//send eos
			nvmpi_encoder_put_frame(nvmpi_context->ctx,NULL);
			
			break;
		}
		
		//drain encoder
		while(true)
		{
			ret=nvmpi_encoder_get_packet(_ctx,&nPkt);
			if(ret < 0)
			{
				if(ret == -2) break; //got eos
				//usleep(1000);
				continue;
			}
			nvmpienc_nvPacket_free(nPkt);
			nPkt = nvmpienc_nvPacket_alloc(avctx, nvmpi_context->packet_size);
			nvmpi_encoder_qEmptyPacket(nvmpi_context->ctx, nPkt);
		}
		
		av_freep(&dst[0]); //free allocated image planes
		nvmpienc_deinitPktPool(avctx);
		nvmpi_encoder_close(nvmpi_context->ctx);
		nvmpi_context->ctx = NULL;

		if(nvmpi_context->hw_input)
		{
			param.useDmabufInput = savedDmabufInput;
			param.inputPixFormat = savedPixFormat;
		}
	}

	int saved_stdout = nvmpi_shadow_stdout();
	if(avctx->codec->id == AV_CODEC_ID_H264)
	{
		param.codingType = NV_VIDEO_CodingH264;
		nvmpi_context->ctx=nvmpi_create_encoder(&param);
	}
	else if(avctx->codec->id == AV_CODEC_ID_HEVC)
	{
		param.codingType = NV_VIDEO_CodingHEVC;
		nvmpi_context->ctx=nvmpi_create_encoder(&param);
	}
	else if(avctx->codec->id == AV_CODEC_ID_AV1)
	{
		param.codingType = NV_VIDEO_CodingAV1;
		nvmpi_context->ctx=nvmpi_create_encoder(&param);
	}
	//else TODO
	nvmpi_restore_stdout(saved_stdout);

	if(!nvmpi_context->ctx)
	{
		av_frame_free(&nvmpi_context->frame);
		av_log(avctx, AV_LOG_ERROR, "failed to create the nvmpi encoder (is the codec hardware available?)\n");
		return AVERROR_EXTERNAL;
	}
	nvmpienc_initPktPool(avctx,nvmpi_context->packet_pool_size);

	return 0;
}

#ifdef NVMPI_DRM_PRIME_INPUT
//zero-copy: hand the frame's dmabuf fd to the encoder. Needs a single-object
//descriptor with plane layout; the HW requires 256-aligned pitches to import.
static int nvmpienc_send_drm_frame(AVCodecContext *avctx, const AVFrame *frame)
{
	nvmpiEncodeContext *nvmpi_context = avctx->priv_data;
	const AVDRMFrameDescriptor *desc = (const AVDRMFrameDescriptor*)frame->data[0];
	nvDmaBufFrame dbf = {0};
	int l, p, np = 0, res;

	if(frame->hw_frames_ctx)
	{
		AVHWFramesContext *hwf = (AVHWFramesContext*)frame->hw_frames_ctx->data;
		if(hwf->sw_format != nvmpi_context->hw_sw_format)
		{
			av_log(avctx, AV_LOG_ERROR, "drm_prime frame carries %s, encoder was opened for %s\n",
				av_get_pix_fmt_name(hwf->sw_format),
				av_get_pix_fmt_name(nvmpi_context->hw_sw_format));
			return AVERROR(EINVAL);
		}
	}
	if(desc->nb_objects != 1)
	{
		av_log(avctx, AV_LOG_ERROR, "drm_prime frame spans %d dmabuf objects, only single-object buffers can be imported\n",
			desc->nb_objects);
		return AVERROR(EINVAL);
	}
	for(l = 0; l < desc->nb_layers; l++)
		for(p = 0; p < desc->layers[l].nb_planes && np < 3; p++, np++)
		{
			dbf.pitch[np] = desc->layers[l].planes[p].pitch;
			dbf.offset[np] = desc->layers[l].planes[p].offset;
		}
	if(np != 2)
	{
		av_log(avctx, AV_LOG_ERROR, "drm_prime frame describes %d planes, expected 2 (NV12/P010); "
			"the producer did not export the plane layout\n", np);
		return AVERROR(EINVAL);
	}
	if(dbf.pitch[0] % 256 || dbf.pitch[1] % 256)
	{
		av_log(avctx, AV_LOG_ERROR, "drm_prime plane pitch %u/%u is not 256-aligned, the encoder cannot import it zero-copy; "
			"allocate the source image with a 256-aligned row pitch (e.g. pad the width to a multiple of 256)\n",
			dbf.pitch[0], dbf.pitch[1]);
		return AVERROR(EINVAL);
	}

	dbf.fd = desc->objects[0].fd;
	dbf.totalSize = desc->objects[0].size;
	dbf.num_planes = 2;
	dbf.width[0] = avctx->width;
	dbf.height[0] = avctx->height;
	dbf.width[1] = avctx->width / 2;
	dbf.height[1] = (avctx->height + 1) / 2;
	dbf.psize[0] = (dbf.offset[1] > dbf.offset[0]) ? dbf.offset[1] - dbf.offset[0] : dbf.pitch[0] * dbf.height[0];
	dbf.psize[1] = (dbf.totalSize > dbf.offset[1]) ? dbf.totalSize - dbf.offset[1] : dbf.pitch[1] * dbf.height[1];
	dbf.timestamp = av_rescale_q(frame->pts, avctx->time_base, NVENC_TIMEBASE);

	res = nvmpi_encoder_put_dmabuf(nvmpi_context->ctx, &dbf);
	if(res < 0) return AVERROR_EXTERNAL;

	//hold a ref while the V4L2 buffer is in flight
	if(nvmpi_context->held_frames[nvmpi_context->held_pos])
		av_frame_free(&nvmpi_context->held_frames[nvmpi_context->held_pos]);
	nvmpi_context->held_frames[nvmpi_context->held_pos] = av_frame_clone(frame);
	nvmpi_context->held_pos = (nvmpi_context->held_pos + 1) % nvmpi_context->held_count;

	return 0;
}
#endif

static int ff_nvmpi_send_frame(AVCodecContext *avctx,const AVFrame *frame)
{
	nvmpiEncodeContext * nvmpi_context = avctx->priv_data;
	nvFrame _nvframe={0};
	int res;

	if (nvmpi_context->encoder_flushing)
		return AVERROR_EOF;

	if(frame)
	{
#ifdef NVMPI_DRM_PRIME_INPUT
		if(nvmpi_context->hw_input)
			return nvmpienc_send_drm_frame(avctx, frame);
#endif
		_nvframe.payload[0]=frame->data[0];
		_nvframe.payload[1]=frame->data[1];
		_nvframe.payload[2]=frame->data[2];

		_nvframe.payload_size[0]=frame->linesize[0]*frame->height;
		_nvframe.payload_size[1]=frame->linesize[1]*frame->height/2;
		_nvframe.payload_size[2]=frame->linesize[2]*frame->height/2;

		_nvframe.linesize[0]=frame->linesize[0];
		_nvframe.linesize[1]=frame->linesize[1];
		_nvframe.linesize[2]=frame->linesize[2];

		//_nvframe.timestamp=frame->pts;
		_nvframe.timestamp=av_rescale_q(frame->pts, avctx->time_base, NVENC_TIMEBASE);
		//_nvframe.timestamp=frame->pts*avctx->time_base.num*1000*1000/avctx->time_base.den;

		res=nvmpi_encoder_put_frame(nvmpi_context->ctx,&_nvframe);

		if(res<0)
			return res;
	}
	else
	{
		nvmpi_context->encoder_flushing = 1;
		nvmpi_encoder_put_frame(nvmpi_context->ctx,NULL);
	}

	return 0;
}

static int ff_nvmpi_receive_packet(AVCodecContext *avctx, AVPacket *pkt)
{
	nvmpiEncodeContext * nvmpi_context = avctx->priv_data;
	nvPacket *nPkt;
	AVPacket *aPkt;
	int res;
	
	res = nvmpi_encoder_get_packet(nvmpi_context->ctx,&nPkt);
	if(res<0)
	{
		//If the encoder is in flushing state, then get_packet will block and return either a packet or EOF
		if(nvmpi_context->encoder_flushing) return AVERROR_EOF;
		return AVERROR(EAGAIN); //nvmpi get_packet returns -1 if no packets are pending
	}
	
	aPkt = (AVPacket*)(nPkt->privData);
	//aPkt->dts=aPkt->pts=nPkt->pts;
	aPkt->dts = aPkt->pts = av_rescale_q(nPkt->pts, NVENC_TIMEBASE, avctx->time_base);
	av_shrink_packet(aPkt, nPkt->payload_size);
	if(nPkt->flags& AV_PKT_FLAG_KEY) aPkt->flags = AV_PKT_FLAG_KEY;
	av_packet_move_ref(pkt, aPkt);
	
	if(nvmpienc_nvPacket_reset(nPkt, avctx, nvmpi_context->packet_size))
	{
		nvmpienc_nvPacket_free(nPkt);
		return AVERROR(ENOMEM);
	}
	
	nvmpi_encoder_qEmptyPacket(nvmpi_context->ctx, nPkt);

	return 0;
}

/*
 * //old avcodec .encode2 api. TODO: remove it
static int ff_nvmpi_encode_frame(AVCodecContext *avctx, AVPacket *pkt,const AVFrame *frame, int *got_packet)
{
	int res;
	*got_packet = 0;

	res = ff_nvmpi_send_frame(avctx, frame);

	if(res < 0)
	{
		if(res != AVERROR_EOF && res != AVERROR(EAGAIN)) return res;
	}

	res = ff_nvmpi_receive_packet(avctx, pkt);
	if(res<0) return res;
	
	*got_packet = 1;

	return 0;
}
*/

#ifdef NVMPI_FF_NEW_API
static int ff_nvmpi_receive_packet_async(AVCodecContext *avctx, AVPacket *pkt)
{
	int res;
	nvmpiEncodeContext * nvmpi_context = avctx->priv_data;
	AVFrame *frame = nvmpi_context->frame;
	bool needSendFrame = true;
	
	if (!frame->buf[0])
	{
		res = ff_encode_get_frame(avctx, frame);
		if (res < 0)
		{
			if(res == AVERROR(EAGAIN)) needSendFrame = false;
			else if(res == AVERROR_EOF) frame = NULL;
			else return res;
		}
	}
	
	if(needSendFrame)
	{
		res = ff_nvmpi_send_frame(avctx, frame);
		if (res < 0)
		{
			if(res != AVERROR_EOF && res != AVERROR(EAGAIN)) return res;
		}
		else av_frame_unref(frame);
	}

	res = ff_nvmpi_receive_packet(avctx, pkt);
	if(res<0) return res;

	return 0;
}
#endif

static void nvmpienc_free_held_frames(nvmpiEncodeContext *nvmpi_context)
{
	int i;
	if(!nvmpi_context->held_frames) return;
	for(i = 0; i < nvmpi_context->held_count; i++)
		if(nvmpi_context->held_frames[i])
			av_frame_free(&nvmpi_context->held_frames[i]);
	av_freep(&nvmpi_context->held_frames);
}

static av_cold int nvmpi_encode_close(AVCodecContext *avctx)
{
	nvmpiEncodeContext *nvmpi_context = avctx->priv_data;

	if(!nvmpi_context->ctx)
	{
		av_frame_free(&nvmpi_context->frame);
		nvmpienc_free_held_frames(nvmpi_context);
		return 0;
	}

	//drain encoder
	{
		int ret;
		nvPacket *nPkt;
		if(!nvmpi_context->encoder_flushing)
		{
			nvmpi_context->encoder_flushing = 1;
			nvmpi_encoder_put_frame(nvmpi_context->ctx,NULL);
		}
		
		while(1)
		{
			ret=nvmpi_encoder_get_packet(nvmpi_context->ctx,&nPkt);
			if(ret < 0)
			{
				if(ret == -2) break; //got eos
				//usleep(1000);
				continue;
			}
			nvmpienc_nvPacket_free(nPkt);
			nPkt = nvmpienc_nvPacket_alloc(avctx, nvmpi_context->packet_size);
			nvmpi_encoder_qEmptyPacket(nvmpi_context->ctx, nPkt);
		}
	}
	
	nvmpienc_deinitPktPool(avctx);
	nvmpi_encoder_close(nvmpi_context->ctx);
	av_frame_free(&nvmpi_context->frame);
	//dmabuf refs may only be dropped once the encoder released its buffers
	nvmpienc_free_held_frames(nvmpi_context);

	return 0;
}

#if LIBAVCODEC_VERSION_MAJOR >= 60
static const FFCodecDefault defaults[] = {
#else
static const AVCodecDefault defaults[] = {
#endif
	{ "b", "2M" },
	{ "qmin", "-1" },
	{ "qmax", "-1" },
	{ "qdiff", "-1" },
	{ "qblur", "-1" },
	{ "qcomp", "-1" },
	{ "g", "50" },
	{ "bf", "0" },
	{ "refs", "0" },
	{ NULL },
};


#define OFFSET(x) offsetof(nvmpiEncodeContext, x)
#define VE AV_OPT_FLAG_VIDEO_PARAM | AV_OPT_FLAG_ENCODING_PARAM

#define NVMPI_OPTS_BUFFERS \
	{ "num_capture_buffers", "Number of buffers in the capture context", OFFSET(num_capture_buffers), AV_OPT_TYPE_INT, {.i64 = 10 }, 1, 32, VE, "num_capture_buffers" }, \
	{ "packet_pool_size", "Number of packets that could be buffered in the encoder before user must read it with avcodec_receive_packet()", OFFSET(packet_pool_size), AV_OPT_TYPE_INT, {.i64 = OPT_packet_pool_size_DEFAULT }, OPT_packet_pool_size_MIN, OPT_packet_pool_size_MAX, VE, "packet_pool_size" },

#define NVMPI_OPTS_LEVEL(MAX) \
	{ "level",          "Profile Level",        OFFSET(level),  AV_OPT_TYPE_INT,   { .i64 = 0  }, 0, MAX, VE, "level" }, \
	{ "auto",           "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 0  }, 0, 0,  VE, "level" }, \
	{ "1.0",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 10 }, 0, 0,  VE, "level" },

#define NVMPI_OPTS_LEVEL_2_TO_5_1 \
	{ "2.0",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 20 }, 0, 0,  VE, "level" }, \
	{ "2.1",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 21 }, 0, 0,  VE, "level" }, \
	{ "3.0",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 30 }, 0, 0,  VE, "level" }, \
	{ "3.1",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 31 }, 0, 0,  VE, "level" }, \
	{ "4.0",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 40 }, 0, 0,  VE, "level" }, \
	{ "4.1",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 41 }, 0, 0,  VE, "level" }, \
	{ "5.0",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 50 }, 0, 0,  VE, "level" }, \
	{ "5.1",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 51 }, 0, 0,  VE, "level" },

#define NVMPI_OPTS_RC_BITRATE \
	{ "rc",           "Override the preset rate-control",   OFFSET(rc),           AV_OPT_TYPE_INT,   { .i64 = -1 },                                  -1, INT_MAX, VE, "rc" }, \
	{ "cbr",          "Constant bitrate mode",              0,                    AV_OPT_TYPE_CONST, { .i64 = NVMPI_RC_CBR },            0, 0, VE, "rc" }, \
	{ "vbr",          "Variable bitrate mode",              0,                    AV_OPT_TYPE_CONST, { .i64 = NVMPI_RC_VBR },            0, 0, VE, "rc" },

//constant QP and two-pass rate control: H.264 and HEVC
#define NVMPI_OPTS_RC_QP \
	{ "cqp",          "Constant QP mode (rate control off)", 0,                   AV_OPT_TYPE_CONST, { .i64 = NVMPI_RC_CQP },            0, 0, VE, "rc" }, \
	{ "qp",           "Constant QP of every frame (implies -rc cqp)", OFFSET(qp), AV_OPT_TYPE_INT,   { .i64 = -1 }, -1, 51, VE, "qp" }, \
	{ "qp_i",         "Constant QP of I frames (default: qp)", OFFSET(qp_i),      AV_OPT_TYPE_INT,   { .i64 = -1 }, -1, 51, VE, "qp_i" }, \
	{ "qp_p",         "Constant QP of P frames (default: qp)", OFFSET(qp_p),      AV_OPT_TYPE_INT,   { .i64 = -1 }, -1, 51, VE, "qp_p" }, \
	{ "qp_b",         "Constant QP of B frames (default: qp)", OFFSET(qp_b),      AV_OPT_TYPE_INT,   { .i64 = -1 }, -1, 51, VE, "qp_b" }, \
	{ "twopass",      "Two-pass rate control (constant bitrate mode only)", OFFSET(twopass), AV_OPT_TYPE_BOOL, { .i64 = 0 }, 0, 1, VE, "twopass" },

#define NVMPI_OPTS_PRESET \
	{ "preset",          "Set the encoding preset",            OFFSET(preset),       AV_OPT_TYPE_INT,   { .i64 = 3 }, 1, 4, VE, "preset" }, \
	{ "default",         "",                                   0,                    AV_OPT_TYPE_CONST, { .i64 = 3 }, 0, 0, VE, "preset" }, \
	{ "slow",            "",                        0,                    AV_OPT_TYPE_CONST, { .i64 = 4 },            0, 0, VE, "preset" }, \
	{ "medium",          "",                        0,                    AV_OPT_TYPE_CONST, { .i64 = 3 },            0, 0, VE, "preset" }, \
	{ "fast",            "",                        0,                    AV_OPT_TYPE_CONST, { .i64 = 2 },            0, 0, VE, "preset" }, \
	{ "ultrafast",       "",                        0,                    AV_OPT_TYPE_CONST, { .i64 = 1 },            0, 0, VE, "preset" },

static const AVOption options[] = {
	NVMPI_OPTS_BUFFERS
	/// Profile,

	{ "profile",  "Set the encoding profile", OFFSET(profile), AV_OPT_TYPE_INT,   { .i64 = FF_PROFILE_UNKNOWN },       FF_PROFILE_UNKNOWN, FF_PROFILE_H264_HIGH, VE, "profile" },
	{ "baseline", "",                         0,               AV_OPT_TYPE_CONST, { .i64 = FF_PROFILE_H264_BASELINE }, 0, 0, VE, "profile" },
	{ "main",     "",                         0,               AV_OPT_TYPE_CONST, { .i64 = FF_PROFILE_H264_MAIN },     0, 0, VE, "profile" },
	{ "high",     "",                         0,               AV_OPT_TYPE_CONST, { .i64 = FF_PROFILE_H264_HIGH },     0, 0, VE, "profile" },

	/// Profile Level
	NVMPI_OPTS_LEVEL(51)
	{ "1.1",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 11 }, 0, 0,  VE, "level" },
	{ "1.2",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 12 }, 0, 0,  VE, "level" },
	{ "1.3",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 13 }, 0, 0,  VE, "level" },
	{ "2.2",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 22 }, 0, 0,  VE, "level" },
	{ "3.2",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 32 }, 0, 0,  VE, "level" },
	{ "4.2",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 42 }, 0, 0,  VE, "level" },
	NVMPI_OPTS_LEVEL_2_TO_5_1

	NVMPI_OPTS_RC_BITRATE
	NVMPI_OPTS_RC_QP

	NVMPI_OPTS_PRESET
	{ NULL }
};

//HEVC: its own profiles, and the levels and tiers of v4l2_mpeg_video_h265_level
static const AVOption hevc_options[] = {
	NVMPI_OPTS_BUFFERS

	{ "profile",  "Set the encoding profile (main10 needs p010le input)", OFFSET(profile), AV_OPT_TYPE_INT, { .i64 = FF_PROFILE_UNKNOWN }, FF_PROFILE_UNKNOWN, FF_PROFILE_HEVC_MAIN_10, VE, "profile" },
	{ "main",     "",                         0,               AV_OPT_TYPE_CONST, { .i64 = FF_PROFILE_HEVC_MAIN },     0, 0, VE, "profile" },
	{ "main10",   "",                         0,               AV_OPT_TYPE_CONST, { .i64 = FF_PROFILE_HEVC_MAIN_10 },  0, 0, VE, "profile" },

	NVMPI_OPTS_LEVEL(62)
	NVMPI_OPTS_LEVEL_2_TO_5_1
	{ "5.2",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 52 }, 0, 0,  VE, "level" },
	{ "6.0",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 60 }, 0, 0,  VE, "level" },
	{ "6.1",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 61 }, 0, 0,  VE, "level" },
	{ "6.2",            "",                     0,              AV_OPT_TYPE_CONST, { .i64 = 62 }, 0, 0,  VE, "level" },

	{ "tier",     "Set the encoding tier of the level", OFFSET(tier), AV_OPT_TYPE_INT, { .i64 = 0 }, 0, 1, VE, "tier" },
	{ "main",     "",                         0,               AV_OPT_TYPE_CONST, { .i64 = 0 }, 0, 0, VE, "tier" },
	{ "high",     "",                         0,               AV_OPT_TYPE_CONST, { .i64 = 1 }, 0, 0, VE, "tier" },

	NVMPI_OPTS_RC_BITRATE
	NVMPI_OPTS_RC_QP

	NVMPI_OPTS_PRESET
	{ NULL }
};

//AV1 has no H.264/HEVC-style profile/level controls in the HW encoder
static const AVOption av1_options[] = {
	NVMPI_OPTS_BUFFERS

	NVMPI_OPTS_RC_BITRATE

	NVMPI_OPTS_PRESET
	{ NULL }
};


#define NVMPI_ENC_CLASS(NAME, OPTS) \
	static const AVClass nvmpi_ ## NAME ## _enc_class = { \
		.class_name = #NAME "_nvmpi_encoder", \
		.item_name  = av_default_item_name, \
		.option     = OPTS, \
		.version    = LIBAVUTIL_VERSION_INT, \
	};


#if LIBAVCODEC_VERSION_MAJOR >= 60
	#define NVMPI_ENC(NAME, LONGNAME, CODEC, OPTS, PIXFMTS) \
		NVMPI_ENC_CLASS(NAME, OPTS) \
		FFCodec ff_ ## NAME ## _nvmpi_encoder = { \
			.p.name           = #NAME "_nvmpi" , \
			CODEC_LONG_NAME("nvmpi " LONGNAME " encoder wrapper"), \
			.p.type           = AVMEDIA_TYPE_VIDEO, \
			.p.id             = CODEC , \
			.priv_data_size = sizeof(nvmpiEncodeContext), \
			.p.priv_class     = &nvmpi_ ## NAME ##_enc_class, \
			.init           = nvmpi_encode_init, \
			FF_CODEC_RECEIVE_PACKET_CB(ff_nvmpi_receive_packet_async), \
			.close          = nvmpi_encode_close, \
			.p.pix_fmts       = PIXFMTS,\
			.p.capabilities   = AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_DELAY, \
			.defaults       = defaults,\
			.hw_configs     = nvmpi_enc_hw_configs, \
			.p.wrapper_name   = "nvmpi", \
		};
#else
	#ifdef NVMPI_FF_NEW_API
		#define NVMPI_ENC_API_CALLS \
				.receive_packet = ff_nvmpi_receive_packet_async
	#else
		#define NVMPI_ENC_API_CALLS \
				.send_frame     = ff_nvmpi_send_frame, \
				.receive_packet = ff_nvmpi_receive_packet
	#endif
	
	#define NVMPI_ENC(NAME, LONGNAME, CODEC, OPTS, PIXFMTS) \
		NVMPI_ENC_CLASS(NAME, OPTS) \
		AVCodec ff_ ## NAME ## _nvmpi_encoder = { \
			.name           = #NAME "_nvmpi" , \
			.long_name      = NULL_IF_CONFIG_SMALL("nvmpi " LONGNAME " encoder wrapper"), \
			.type           = AVMEDIA_TYPE_VIDEO, \
			.id             = CODEC , \
			.priv_data_size = sizeof(nvmpiEncodeContext), \
			.priv_class     = &nvmpi_ ## NAME ##_enc_class, \
			.init           = nvmpi_encode_init, \
			NVMPI_ENC_API_CALLS, \
			.close          = nvmpi_encode_close, \
			.pix_fmts       = PIXFMTS,\
			.capabilities   = AV_CODEC_CAP_HARDWARE | AV_CODEC_CAP_DELAY, \
			.defaults       = defaults,\
			.wrapper_name   = "nvmpi", \
		};
#endif

#ifdef NVMPI_DRM_PRIME_INPUT
#define NVMPI_PIX_FMTS_8BIT (const enum AVPixelFormat[]) { AV_PIX_FMT_YUV420P, AV_PIX_FMT_DRM_PRIME, AV_PIX_FMT_NONE }
//10-bit input is HEVC-only: the Orin encoder has no 10-bit AV1 mode (it silently
//encodes 8-bit) and H.264 HW is 8-bit; see the format table in v4l2_nv_extensions.h
#define NVMPI_PIX_FMTS_HEVC (const enum AVPixelFormat[]) { AV_PIX_FMT_YUV420P, AV_PIX_FMT_P010LE, AV_PIX_FMT_DRM_PRIME, AV_PIX_FMT_NONE }

static const AVCodecHWConfigInternal *const nvmpi_enc_hw_configs[] = {
	HW_CONFIG_ENCODER_FRAMES(DRM_PRIME, DRM),
	NULL,
};
#else
#define NVMPI_PIX_FMTS_8BIT (const enum AVPixelFormat[]) { AV_PIX_FMT_YUV420P, AV_PIX_FMT_NONE }
//10-bit input is HEVC-only: the Orin encoder has no 10-bit AV1 mode (it silently
//encodes 8-bit) and H.264 HW is 8-bit; see the format table in v4l2_nv_extensions.h
#define NVMPI_PIX_FMTS_HEVC (const enum AVPixelFormat[]) { AV_PIX_FMT_YUV420P, AV_PIX_FMT_P010LE, AV_PIX_FMT_NONE }
#endif

NVMPI_ENC(h264, "H.264", AV_CODEC_ID_H264, options, NVMPI_PIX_FMTS_8BIT);
NVMPI_ENC(hevc, "HEVC", AV_CODEC_ID_HEVC, hevc_options, NVMPI_PIX_FMTS_HEVC);
NVMPI_ENC(av1, "AV1", AV_CODEC_ID_AV1, av1_options, NVMPI_PIX_FMTS_8BIT);
