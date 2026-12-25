#ifndef __NVMPI_H__
#define __NVMPI_H__
#include <stdlib.h>
#include <stdbool.h>

//Smallest size of the encoded buffers on the capture plane in bytes (the
//size 01_video_encode requests). The encoder asks for the size of one raw
//picture when that is larger; packets handed to the encoder must hold
//nvmpi_encoder_get_packet_size() bytes
#define NVMPI_ENC_CHUNK_SIZE (2*1024*1024)

typedef struct nvmpictx nvmpictx;

typedef enum {
	NV_PIX_NV12,
	NV_PIX_YUV420,
	NV_PIX_P010       /**< 10-bit 4:2:0, two planes (Y + interleaved UV), 16 bits per component */
}nvPixFormat;

typedef enum {
	NV_VIDEO_CodingUnused,
	NV_VIDEO_CodingH264,             /**< H.264 */
	NV_VIDEO_CodingMPEG4,              /**< MPEG-4 */
	NV_VIDEO_CodingMPEG2,              /**< MPEG-2 */
	NV_VIDEO_CodingVP8,                /**< VP8 */
	NV_VIDEO_CodingVP9,                /**< VP9 */
	NV_VIDEO_CodingHEVC,               /**< H.265/HEVC */
	NV_VIDEO_CodingAV1,                /**< AV1 */
} nvCodingType;

//colour description written to the stream's VUI (H.264/HEVC)
typedef enum {
	NV_COLORSPACE_UNSET = 0,   /**< nothing signalled (the encoder's default) */
	NV_COLORSPACE_BT601,
	NV_COLORSPACE_BT709,
	NV_COLORSPACE_BT2020,      /**< 10-bit input only */
} nvColorSpace;

typedef struct _NVSIZE{
	unsigned int width;
	unsigned int height;
}nvSize;

typedef struct _NVRECT{
	unsigned int left;
	unsigned int top;
	unsigned int width;    /**< 0 = crop disabled */
	unsigned int height;
}nvRect;

//VIC transform applied after crop and scale. Rotation is clockwise.
typedef enum {
	NV_TRANSFORM_NONE = 0,
	NV_TRANSFORM_ROTATE90,
	NV_TRANSFORM_ROTATE180,
	NV_TRANSFORM_ROTATE270,
	NV_TRANSFORM_FLIP_H,   /**< horizontal mirror */
	NV_TRANSFORM_FLIP_V,   /**< vertical mirror */
} nvTransform;

typedef struct _NVENCPARAM{
	unsigned int width;
	unsigned int height;
	unsigned int profile;
	unsigned int level;
	unsigned int bitrate;
	unsigned int peak_bitrate;
	char enableLossless;
	char mode_vbr;
	char insert_spspps_idr;
	unsigned int iframe_interval;
	unsigned int idr_interval;
	unsigned int fps_n;
	unsigned int fps_d;
	int capture_num;
	unsigned int max_b_frames;
	unsigned int refs;
	unsigned int qmax;
	unsigned int qmin;
	unsigned int hw_preset_type;
	unsigned int vbv_buffer_size; //virtual buffer size of the encoder
	nvCodingType codingType;
	//raw input format fed to the encoder. NV_PIX_YUV420 (default, 8-bit) or
	//NV_PIX_P010 (10-bit, HEVC only -> Main 10). Appended last to keep field
	//offsets of existing users stable; rebuild callers together with the lib.
	nvPixFormat inputPixFormat;
	//non-zero: raw frames arrive via nvmpi_encoder_put_dmabuf. NV12, or P010
	//when inputPixFormat is NV_PIX_P010 (HEVC Main 10 only)
	char useDmabufInput;
	//non-zero: constant QP, rate control off (H.264/HEVC). The bitrate
	//fields are ignored; every I/P/B frame is coded with qp_i/qp_p/qp_b
	char mode_cqp;
	unsigned int qp_i;
	unsigned int qp_p;
	unsigned int qp_b;
	//HEVC: non-zero selects the High tier of `level` (Main tier otherwise)
	char level_high_tier;
	//non-zero: two-pass rate control (constant bitrate mode only)
	char two_pass_cbr;
	//nvColorSpace of the raw frames; other than NV_COLORSPACE_UNSET it is
	//written to the VUI, with full_range selecting full instead of limited range
	unsigned int colorspace;
	char full_range;
} nvEncParam;

//external pitch-linear NV12/P010 dmabuf (e.g. Vulkan export); all planes in
//one fd, pitch in bytes must be a multiple of 256
typedef struct _NVDMABUFFRAME{
	int fd;
	unsigned long totalSize;
	unsigned int num_planes;
	unsigned int width[3];
	unsigned int height[3];
	unsigned int pitch[3];
	unsigned int offset[3];
	unsigned int psize[3];
	time_t timestamp;
} nvDmaBufFrame;

typedef struct _NVDECPARAM{
	int frame_pool_size;
	nvCodingType codingType;
	nvPixFormat pixFormat;
	nvSize resized;
	//appended last to keep field offsets of existing users stable
	nvRect srcCrop;          /**< rect in visible-frame coords; all-zero = off */
	unsigned int transform;  /**< nvTransform, applied after crop and resize */
} nvDecParam;

typedef struct _NVPACKET{
	unsigned long flags;
	unsigned long payload_size;
	unsigned char *payload;
	unsigned long  pts;
	//NVMPI_pkt pointer. used by encoder
	void* privData;
} nvPacket;

typedef struct _NVFRAME{
	unsigned long flags;
	unsigned long payload_size[3];
	unsigned char *payload[3];
	unsigned int linesize[3];
	nvPixFormat type;
	unsigned int width;
	unsigned int height;
	time_t timestamp;
}nvFrame;

#ifdef __cplusplus
extern "C" {
#endif

	nvmpictx* nvmpi_create_decoder(nvDecParam* param);

	int nvmpi_decoder_put_packet(nvmpictx* ctx, nvPacket* packet);

	int nvmpi_decoder_get_frame(nvmpictx* ctx, nvFrame* frame,bool wait);

	int nvmpi_decoder_close(nvmpictx* ctx);

	nvmpictx* nvmpi_create_encoder(nvEncParam* param);
	//size in bytes a packet queued with nvmpi_encoder_qEmptyPacket must hold
	unsigned long nvmpi_encoder_get_packet_size(nvmpictx* ctx);
	//add frame to encoder
	int nvmpi_encoder_put_frame(nvmpictx* ctx, nvFrame* frame);
	//zero-copy: queue an external dmabuf as the next raw frame (requires
	//useDmabufInput). The lib dups and registers the fd on first sight of
	//each buffer (keyed by dmabuf inode), so the caller may close its fd
	//after return. The buffer MEMORY must stay untouched while its V4L2
	//buffer is in flight: the blit reads it only when the encoder reaches
	//it, so the producer pool must span the queue depth (capture_num + 2).
	//NULL flushes.
	int nvmpi_encoder_put_dmabuf(nvmpictx* ctx, nvDmaBufFrame* frame);
	//get filled packet from encoder
	int nvmpi_encoder_get_packet(nvmpictx* ctx, nvPacket** packet);
	//get empty packet with allocated buffer from encoder packet pool
	int nvmpi_encoder_dqEmptyPacket(nvmpictx* ctx, nvPacket** packet);
	//add empty packet with allocated buffer  to  encoder packet pool
	void nvmpi_encoder_qEmptyPacket(nvmpictx* ctx, nvPacket* packet);
	//close encoder
	int nvmpi_encoder_close(nvmpictx* ctx);

#ifdef __cplusplus
}
#endif

#endif /*__NVMPI_H__*/
