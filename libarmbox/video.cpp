/*
 * (C) 2002-2003 Andreas Oberritter <obi@tuxbox.org>
 * (C) 2010-2013, 2015 Stefan Seyfried
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <errno.h>
#include <ctype.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>

#include <pthread.h>

#include <linux/dvb/video.h>
#include <linux/fb.h>
#include "video_lib.h"
#include "hal_debug.h"
#include "hdmi_cec.h"

#include <hardware_caps.h>
#include <proc_tools.h>

extern "C"
{
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

#define hal_debug(args...) _hal_debug(HAL_DEBUG_VIDEO, this, args)
#define hal_info(args...) _hal_info(HAL_DEBUG_VIDEO, this, args)
#define hal_debug_c(args...) _hal_debug(HAL_DEBUG_VIDEO, NULL, args)
#define hal_info_c(args...) _hal_info(HAL_DEBUG_VIDEO, NULL, args)

#define fop(cmd, args...) ({					\
		int _r;						\
		if (fd >= 0) {					\
			if ((_r = ::cmd(fd, args)) < 0)		\
				hal_info(#cmd"(fd, "#args")\n");\
			else					\
				hal_debug(#cmd"(fd, "#args")\n");\
		}						\
		else { _r = fd; }				\
		_r;						\
	})

#ifndef VIDEO_GET_SIZE
#define VIDEO_GET_SIZE _IOR('o', 55, video_size_t)
#endif
#ifndef VIDEO_GET_FRAME_RATE
#define VIDEO_GET_FRAME_RATE _IOR('o', 56, unsigned int)
#endif

enum
{
	ENCODER,
	AUX
};

cVideo *videoDecoder = NULL;
cVideo *pipVideoDecoder[3] = { NULL, NULL, NULL };

int system_rev = 0;

static bool stillpicture = false;

#if BOXMODEL_HISILICON
/* HiSilicon takes no picture from memory on a decoder with live audio, and
 * starting the audio removes one shown before (radio mode): still pictures
 * therefore go to the second decoder, which is the one for PiP. */
#define STILL_DEVNUM 1
static int still_fd = -1;
#endif

static const char *VDEV[] =
{
	"/dev/dvb/adapter0/video0",
	"/dev/dvb/adapter0/video1",
	"/dev/dvb/adapter0/video2",
	"/dev/dvb/adapter0/video3"
};
static const char *VMPEG_aspect[] =
{
	"/proc/stb/vmpeg/0/aspect",
	"/proc/stb/vmpeg/1/aspect",
	"/proc/stb/vmpeg/2/aspect",
	"/proc/stb/vmpeg/3/aspect"
};

static const char *VMPEG_xres[] =
{
	"/proc/stb/vmpeg/0/xres",
	"/proc/stb/vmpeg/1/xres",
	"/proc/stb/vmpeg/2/xres",
	"/proc/stb/vmpeg/3/xres"
};

static const char *VMPEG_yres[] =
{
	"/proc/stb/vmpeg/0/yres",
	"/proc/stb/vmpeg/1/yres",
	"/proc/stb/vmpeg/2/yres",
	"/proc/stb/vmpeg/3/yres"
};

static const char *VMPEG_dst_height[] =
{
	"/proc/stb/vmpeg/0/dst_height",
	"/proc/stb/vmpeg/1/dst_height",
	"/proc/stb/vmpeg/2/dst_height",
	"/proc/stb/vmpeg/3/dst_height"
};

static const char *VMPEG_dst_width[] =
{
	"/proc/stb/vmpeg/0/dst_width",
	"/proc/stb/vmpeg/1/dst_width",
	"/proc/stb/vmpeg/2/dst_width",
	"/proc/stb/vmpeg/3/dst_width"
};

static const char *VMPEG_dst_top[] =
{
	"/proc/stb/vmpeg/0/dst_top",
	"/proc/stb/vmpeg/1/dst_top",
	"/proc/stb/vmpeg/2/dst_top",
	"/proc/stb/vmpeg/3/dst_top"
};

static const char *VMPEG_dst_left[] =
{
	"/proc/stb/vmpeg/0/dst_left",
	"/proc/stb/vmpeg/1/dst_left",
	"/proc/stb/vmpeg/2/dst_left",
	"/proc/stb/vmpeg/3/dst_left"
};

static const char *VMPEG_dst_apply[] =
{
	"/proc/stb/vmpeg/0/dst_apply",
	"/proc/stb/vmpeg/1/dst_apply",
	"/proc/stb/vmpeg/2/dst_apply",
	"/proc/stb/vmpeg/3/dst_apply"
};

static const char *VMPEG_framerate[] =
{
	"/proc/stb/vmpeg/0/framerate",
	"/proc/stb/vmpeg/1/framerate",
	"/proc/stb/vmpeg/2/framerate",
	"/proc/stb/vmpeg/3/framerate"
};

static const char *VMPEG_visible[] =
{
	"/proc/stb/vmpeg/0/visible",
	"/proc/stb/vmpeg/1/visible",
	"/proc/stb/vmpeg/2/visible",
	"/proc/stb/vmpeg/3/visible"
};

static const char *vid_modes[] =
{
	"pal",      // VIDEO_STD_NTSC
	"pal",      // VIDEO_STD_SECAM
	"pal",      // VIDEO_STD_PAL
	"480p",     // VIDEO_STD_480P
	"576p50",   // VIDEO_STD_576P
	"720p60",   // VIDEO_STD_720P60
	"1080i60",  // VIDEO_STD_1080I60
	"720p50",   // VIDEO_STD_720P50
	"1080i50",  // VIDEO_STD_1080I50
	"1080p30",  // VIDEO_STD_1080P30
	"1080p24",  // VIDEO_STD_1080P24
	"1080p25",  // VIDEO_STD_1080P25
	"1080p50",  // VIDEO_STD_1080P50
	"1080p60",  // VIDEO_STD_1080P60
	"1080p2397",// VIDEO_STD_1080P2397
	"1080p2997",// VIDEO_STD_1080P2997
	"2160p24",  // VIDEO_STD_2160P24
	"2160p25",  // VIDEO_STD_2160P25
	"2160p30",  // VIDEO_STD_2160P30
	"2160p50",  // VIDEO_STD_2160P50
	"720p50"    // VIDEO_STD_AUTO
};

#define VIDEO_STREAMTYPE_MPEG2 0
#define VIDEO_STREAMTYPE_MPEG4_H264 1
#define VIDEO_STREAMTYPE_VC1 3
#define VIDEO_STREAMTYPE_MPEG4_Part2 4
#define VIDEO_STREAMTYPE_VC1_SM 5
#define VIDEO_STREAMTYPE_MPEG1 6
#define VIDEO_STREAMTYPE_H265_HEVC 7
#define VIDEO_STREAMTYPE_AVS 16
#if LIBAVCODEC_VERSION_INT > AV_VERSION_INT(58, 133, 100)
static void get_packet_defaults(AVPacket *pkt)
{
	memset(pkt, 0, sizeof(*pkt));

	pkt->pts = AV_NOPTS_VALUE;
	pkt->dts = AV_NOPTS_VALUE;
	pkt->pos = -1;
}
#endif
ssize_t write_all(int fd, const void *buf, size_t count)
{
	int retval;
	char *ptr = (char *)buf;
	size_t handledcount = 0;
	while (handledcount < count)
	{
		retval = write(fd, &ptr[handledcount], count - handledcount);
		if (retval == 0)
			return -1;
		if (retval < 0)
		{
			if (errno == EINTR)
				continue;
			return retval;
		}
		handledcount += retval;
	}
	return handledcount;
}

void init_parameters(AVFrame *in_frame, AVCodecContext *codec_context)
{
	/* put sample parameters */
	codec_context->bit_rate = 400000;
	/* resolution must be a multiple of two */
	codec_context->width = (in_frame->width / 2) * 2;
	codec_context->height = (in_frame->height / 2) * 2;
	/* frames per second */
	codec_context->time_base = (AVRational)
	{
		1, 60
	};
	codec_context->gop_size = 10; /* emit one intra frame every ten frames */
	codec_context->max_b_frames = 1;
	codec_context->pix_fmt = AV_PIX_FMT_YUV420P;
#if BOXMODEL_HISILICON
	/* a single picture gets quantizer 5 whatever the bit rate says, fix a finer one */
	codec_context->flags |= AV_CODEC_FLAG_QSCALE;
	codec_context->global_quality = 3 * FF_QP2LAMBDA;
#endif
}

void write_frame(AVFrame *in_frame, int fd)
{
	if (in_frame == NULL)
		return;
	static const unsigned char pes_header[] = {0x0, 0x0, 0x1, 0xe0, 0x00, 0x00, 0x80, 0x80, 0x5, 0x21, 0x0, 0x1, 0x0, 0x1};

#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(59,0,100)
	AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
#else
	const AVCodec *codec = avcodec_find_encoder(AV_CODEC_ID_MPEG2VIDEO);
#endif
	if (codec)
	{
		AVCodecContext *codec_context = avcodec_alloc_context3(codec);
		if (codec_context)
		{
			init_parameters(in_frame, codec_context);
			if (avcodec_open2(codec_context, codec, 0) != -1)
			{
				AVPacket pkt;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(58, 133, 100)
				av_init_packet(&pkt);
#else
				get_packet_defaults(&pkt);
#endif
				/* encode the image */
				in_frame->quality = codec_context->global_quality;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(57,37,100)
				int got_output = 0;
				int ret = avcodec_encode_video2(codec_context, &pkt, in_frame, &got_output);
				if (ret != -1)
				{
#else
				int ret = avcodec_send_frame(codec_context, in_frame);
				if (!ret)
				{
					/* signalling end of stream */
					ret = avcodec_send_frame(codec_context, NULL);
				}
				if (!ret)
				{
#endif
					int i = 1;
					/* get the delayed frames */
					in_frame->pts = i;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(57,37,100)
					ret = avcodec_encode_video2(codec_context, &pkt, 0, &got_output);
					if (ret != -1 && got_output)
					{
#else
					ret = avcodec_receive_packet(codec_context, &pkt);
					if (!ret)
					{
#endif
						if ((pkt.data[3] >> 4) != 0xE)
						{
							write_all(fd, pes_header, sizeof(pes_header));
						}
						else
						{
							pkt.data[4] = pkt.data[5] = 0x00;
						}
						write_all(fd, pkt.data, pkt.size);
#if BOXMODEL_HISILICON
						/* The decoder starts on a picture only when the next one
						 * begins behind it. A single one waits there until
						 * VIDEO_STOP, which now and then loses it. */
						write_all(fd, pes_header, sizeof(pes_header));
						write_all(fd, pkt.data, pkt.size);
#endif
						av_packet_unref(&pkt);
					}
				}
			}
#if LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(57, 83, 100)
			avcodec_close(codec_context);
			av_free(codec_context);
#else
			avcodec_free_context(&codec_context);
#endif
		}
	}
}

int decode_frame(AVCodecContext *codecContext, AVPacket &packet, int fd)
{
	AVFrame *frame = av_frame_alloc();
	if (frame)
	{
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(57,37,100)
		int decode_ok = 0;
		if ((avcodec_decode_video2(codecContext, frame, &decode_ok, &packet)) < 0 || !decode_ok)
		{
			av_frame_free(&frame);
			return -1;
		}
#else
		int ret;
		ret = avcodec_send_packet(codecContext, &packet);
		// In particular, we don't expect AVERROR(EAGAIN), because we read all
		// decoded frames with avcodec_receive_frame() until done.
		if (ret < 0)
		{
			av_frame_free(&frame);
			return -1;
		}
		ret = avcodec_receive_frame(codecContext, frame);
		if (ret < 0)
		{
			av_frame_free(&frame);
			return -1;
		}
#endif
		AVFrame *dest_frame = av_frame_alloc();
		if (dest_frame)
		{
			dest_frame->height = (frame->height / 2) * 2;
			dest_frame->width = (frame->width / 2) * 2;
			dest_frame->format = AV_PIX_FMT_YUV420P;
			/* validate dimensions before swscale to prevent assertion failure */
			if (frame->width <= 0 || frame->height <= 0 || dest_frame->width <= 0 || dest_frame->height <= 0)
			{
				av_frame_free(&dest_frame);
				av_frame_free(&frame);
				return -1;
			}
			av_frame_get_buffer(dest_frame, 32);
			struct SwsContext *convert = NULL;
			/* validate pixel format before swscale */
			AVPixelFormat src_fmt = (AVPixelFormat)frame->format;
			if (src_fmt >= 0 && src_fmt < AV_PIX_FMT_NB && av_pix_fmt_desc_get(src_fmt) != NULL)
				convert = sws_getContext(frame->width, frame->height, src_fmt, dest_frame->width, dest_frame->height, AV_PIX_FMT_YUVJ420P, SWS_FAST_BILINEAR, NULL, NULL, NULL);
			if (convert)
			{
				sws_scale(convert, frame->data, frame->linesize, 0, frame->height, dest_frame->data, dest_frame->linesize);
				sws_freeContext(convert);
			}
			write_frame(dest_frame, fd);
			av_frame_free(&dest_frame);
		}
		av_frame_free(&frame);
	}
	return 0;

}

AVCodecContext *open_codec(AVMediaType mediaType, AVFormatContext *formatContext)
{
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(59,0,100)
	AVCodec *codec = NULL;
#else
	const AVCodec *codec = NULL;
#endif
	AVCodecContext *codecContext = NULL;
	int stream_index;
#if LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(57,25,101)
	stream_index = av_find_best_stream(formatContext, mediaType, -1, -1, NULL, 0);
	if (stream_index >= 0)
	{
		codecContext = formatContext->streams[stream_index]->codec;
		if (codecContext)
		{
			codec = avcodec_find_decoder(codecContext->codec_id);
			if (codec)
			{
				if ((avcodec_open2(codecContext, codec, NULL)) != 0)
				{
					return NULL;
				}
			}
			return codecContext;
		}
	}
	return NULL;
#else
	stream_index = av_find_best_stream(formatContext, mediaType, -1, -1, &codec, 0);
	if (stream_index >= 0)
	{
		codec = avcodec_find_decoder(formatContext->streams[stream_index]->codecpar->codec_id);
		if (codec)
		{
			codecContext = avcodec_alloc_context3(codec);
		}
		if (codecContext)
		{
			if ((avcodec_open2(codecContext, codec, NULL)) != 0)
			{
				return NULL;
			}
			return codecContext;
		}
	}
	return NULL;
#endif
}

int image_to_mpeg2(const char *image_name, int fd)
{
	int ret = 0;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(58, 9, 100)
	av_register_all();
	avcodec_register_all();
#endif

	AVFormatContext *formatContext = avformat_alloc_context();
	if (formatContext && (ret = avformat_open_input(&formatContext, image_name, NULL, NULL)) == 0)
	{
		AVCodecContext *codecContext = open_codec(AVMEDIA_TYPE_VIDEO, formatContext);
		if (codecContext)
		{
			AVPacket packet;
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(58, 133, 100)
			av_init_packet(&packet);
#else
			get_packet_defaults(&packet);
#endif
			if ((ret = av_read_frame(formatContext, &packet)) != -1)
			{
				if ((ret = decode_frame(codecContext, packet, fd)) != 1)
				{
					/* add sequence end code to have a real mpeg file */
					uint8_t endcode[] = { 0, 0, 1, 0xb7 };
					write_all(fd, endcode, sizeof(endcode));
				}
				av_packet_unref(&packet);
			}
#if LIBAVFORMAT_VERSION_INT < AV_VERSION_INT(57, 83, 100)
			avcodec_close(codecContext);
			av_free(codecContext);
#else
			avcodec_free_context(&codecContext);
#endif
		}
		avformat_close_input(&formatContext);
	}
	av_free(formatContext);
	return ret;
}

#ifndef VIDEO_SOURCE_HDMI
#define VIDEO_SOURCE_HDMI 2
#endif

void cVideo::open_AVInput_Device(void)
{
	hal_debug("%s\n", __func__);

	if (fdd) /* already open */
		return;

	fop(ioctl, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_HDMI);
	fop(ioctl, VIDEO_PLAY);
	fdd = true;
}

void cVideo::close_AVInput_Device(void)
{
	hal_debug("%s\n", __func__);

	if (fdd)
	{
		fop(ioctl, VIDEO_STOP);
		fop(ioctl, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_DEMUX);
	}
	fdd = false;
}

void cVideo::setAVInput(int val)
{
	hal_info("%s - switching to: %s\n", __func__, val == AUX ? "AUX" : "ENCODER");

	if (val == AUX)
	{
		setBlank(1);
		open_AVInput_Device();
	}
	else
	{
		if (fdd)
		{
			close_AVInput_Device();
			setBlank(0);
		}
	}

#if 0 // not working
	int input_fd = open("/proc/stb/avs/0/input", O_WRONLY);
	if (input_fd)
	{
		const char *input[] = {"encoder", "aux"};
		write(input_fd, input[val], strlen(input[val]));
		close(input_fd);
	}
#endif
}

cVideo::cVideo(int, void *, void *, unsigned int unit)
{
	hal_debug("%s unit %u\n", __func__, unit);

	brightness = -1;
	contrast = -1;
	saturation = -1;
	hue = -1;
	video_standby = 0;
	blank_mode = 0;
	hw_caps_t *hwcaps = get_hwcaps();
	if (unit > (unsigned int) hwcaps->pip_devs)
	{
		hal_info("%s: unit %d out of range, setting to 0\n", __func__, unit);
		devnum = 0;
	}
	else
		devnum = unit;
	fd = -1;
	fdd = false;
	openDevice();
#if 0
	setAVInput(ENCODER);
#endif
}

cVideo::~cVideo(void)
{
#if 0
	if (fd >= 0)
		setAVInput(AUX);
#endif
	if (hdmi_cec::getInstance()->standby_cec_activ && fd >= 0)
		hdmi_cec::getInstance()->SetCECState(true);

	closeDevice();
}

void cVideo::openDevice(void)
{
#if BOXMODEL_HISILICON
	/* PiP needs the decoder a still picture sits on */
	if (devnum == STILL_DEVNUM)
		CloseStill();
#endif
	int n = 0;
	hal_debug("#%d: %s\n", devnum, __func__);
	/* todo: this fd checking is racy, should be protected by a lock */
	if (fd != -1) /* already open */
		return;
retry:
	if ((fd = open(VDEV[devnum], O_RDWR | O_CLOEXEC)) < 0)
	{
		if (errno == EBUSY)
		{
			/* sometimes we get busy quickly after close() */
			usleep(50000);
			if (++n < 10)
				goto retry;
		}
		hal_info("#%d: %s cannot open %s: %m, retries %d\n", devnum, __func__, VDEV[devnum], n);
	}
	playstate = VIDEO_STOPPED;
}

void cVideo::closeDevice(void)
{
	hal_debug("%s\n", __func__);
	/* looks like sometimes close is unhappy about non-empty buffers */
//	Start();
	if (fd >= 0)
		close(fd);
	fd = -1;
	playstate = VIDEO_STOPPED;
}

int cVideo::setAspectRatio(int aspect, int mode)
{
	static const char *a[] = { "n/a", "4:3", "14:9", "16:9" };
//	static const char *m[] = { "panscan", "letterbox", "bestfit", "nonlinear", "(unset)" };
#if BOXMODEL_OSMINI4K || BOXMODEL_OSMIO4K || BOXMODEL_OSMIO4KPLUS
	static const char *m[] = { "letterbox", "panscan", "scale", "(unset)", "(unset)" };
#else
	static const char *m[] = { "letterbox", "panscan", "bestfit", "nonlinear", "(unset)" };
#endif
	int n;

	int mo = (mode < 0 || mode > 3) ? 4 : mode;
	hal_debug("%s: a:%d m:%d %s\n", __func__, aspect, mode, m[mo]);

	if (aspect > 3 || aspect == 0)
		hal_info("%s: invalid aspect: %d\n", __func__, aspect);
	else if (aspect > 0) /* -1 == don't set */
	{
		hal_debug("%s: /proc/stb/video/aspect -> %s\n", __func__, a[aspect]);
		n = proc_put("/proc/stb/video/aspect", a[aspect], strlen(a[aspect]));
		if (n < 0)
			hal_info("%s: proc_put /proc/stb/video/aspect (%m)\n", __func__);
	}

	if (mode == -1)
		return 0;
#if BOXMODEL_OSMINI4K || BOXMODEL_OSMIO4K || BOXMODEL_OSMIO4KPLUS
	hal_debug("%s: /proc/stb/video/policy2 -> %s\n", __func__, m[mo]);
	n = proc_put("/proc/stb/video/policy2", m[mo], strlen(m[mo]));
#else
	hal_debug("%s: /proc/stb/video/policy -> %s\n", __func__, m[mo]);
	n = proc_put("/proc/stb/video/policy", m[mo], strlen(m[mo]));
#endif
	if (n < 0)
		return 1;
	return 0;
}

int cVideo::getAspectRatio(void)
{
	video_size_t s;
	if (fd == -1)
	{
		/* in movieplayer mode, fd is not opened -> fall back to procfs. The
		   file holds the display aspect in the codes of an MPEG sequence
		   header, 2 for 4:3, 3 for 16:9 and 4 for 2.21:1 (read on an H7 with
		   4:3 and 16:9 films, MPEG-2 and H.264), where the ioctl below gives
		   1, 3 and 5: told in those, as every reader of this expects them. */
		int n = proc_get_hex(VMPEG_aspect[devnum]);
		if (n == 2)
			return 1;
		if (n == 4)
			return 5;
		return n;
	}
	if (fop(ioctl, VIDEO_GET_SIZE, &s) < 0)
	{
		hal_info("%s: VIDEO_GET_SIZE %m\n", __func__);
		return -1;
	}
	hal_debug("#%d: %s: %d\n", devnum, __func__, s.aspect_ratio);
	return s.aspect_ratio * 2 + 1;
}

int cVideo::setCroppingMode(int /*vidDispMode_t format*/)
{
	return 0;
#if 0
	croppingMode = format;
	const char *format_string[] = { "norm", "letterbox", "unknown", "mode_1_2", "mode_1_4", "mode_2x", "scale", "disexp" };
	const char *f;
	if (format >= VID_DISPMODE_NORM && format <= VID_DISPMODE_DISEXP)
		f = format_string[format];
	else
		f = "ILLEGAL format!";
	hal_debug("%s(%d) => %s\n", __FUNCTION__, format, f);
	return fop(ioctl, MPEG_VID_SET_DISPMODE, format);
#endif
}

int cVideo::Start(void * /*PcrChannel*/, unsigned short /*PcrPid*/, unsigned short /*VideoPid*/, void * /*hChannel*/)
{
	hal_debug("#%d: %s playstate=%d\n", devnum, __func__, playstate);
#if 0
	if (playstate == VIDEO_PLAYING)
		return 0;
	if (playstate == VIDEO_FREEZED) /* in theory better, but not in practice :-) */
		fop(ioctl, MPEG_VID_CONTINUE);
#endif
	/* implicitly do StopPicture() on video->Start() */
	if (stillpicture)
	{
		hal_info("%s: stillpicture == true, doing implicit StopPicture()\n", __func__);
		stillpicture = false;
		Stop(1);
	}
	playstate = VIDEO_PLAYING;
	fop(ioctl, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_DEMUX);
	int res = fop(ioctl, VIDEO_PLAY);
#if BOXMODEL_HISILICON
	fop(ioctl, VIDEO_CONTINUE);
#endif
	if (brightness > -1)
	{
		SetControl(VIDEO_CONTROL_BRIGHTNESS, brightness);
		brightness = -1;
	}
	if (contrast > -1)
	{
		SetControl(VIDEO_CONTROL_CONTRAST, contrast);
		contrast = -1;
	}
	if (saturation > -1)
	{
		SetControl(VIDEO_CONTROL_SATURATION, saturation);
		saturation = -1;
	}
	if (hue > -1)
	{
		SetControl(VIDEO_CONTROL_HUE, hue);
		hue = -1;
	}
	blank_mode = 0;
	return res;
}

int cVideo::Stop(bool blank)
{
	hal_debug("#%d: %s(%d)\n", devnum, __func__, blank);
	if (stillpicture)
	{
		hal_debug("%s: stillpicture == true\n", __func__);
		return -1;
	}
	playstate = blank ? VIDEO_STOPPED : VIDEO_FREEZED;
	blank_mode = blank;
	return fop(ioctl, VIDEO_STOP, blank ? 1 : 0);
}

int cVideo::setBlank(int enable)
{
	fop(ioctl, VIDEO_PLAY);
	fop(ioctl, VIDEO_CONTINUE);
	if (enable)
	{
		video_still_picture sp = { NULL, 0 };
		fop(ioctl, VIDEO_STILLPICTURE, &sp);
		return Stop(1);
	}
	else
		return Start();
}

int cVideo::SetVideoSystem(int video_system, bool remember)
{
	hal_debug("%s(%d, %d)\n", __func__, video_system, remember);
	char current[32];

	if (video_system > VIDEO_STD_MAX)
	{
		hal_info("%s: video_system (%d) > VIDEO_STD_MAX (%d)\n", __func__, video_system, VIDEO_STD_MAX);
		return -1;
	}
	int ret = proc_get("/proc/stb/video/videomode", current, 32);
	if (strcmp(current, vid_modes[video_system]) == 0)
	{
		hal_info("%s: video_system %d (%s) already set, skipping\n", __func__, video_system, current);
		return 0;
	}
	hal_info("%s: old: '%s' new: '%s'\n", __func__, current, vid_modes[video_system]);
	bool stopped = false;
	if (playstate == VIDEO_PLAYING)
	{
		hal_info("%s: playstate == VIDEO_PLAYING, stopping video\n", __func__);
		Stop();
		stopped = true;
	}
	ret = proc_put("/proc/stb/video/videomode", vid_modes[video_system], strlen(vid_modes[video_system]));
	if (stopped)
		Start();

	return ret;
}

int cVideo::GetVideoSystem(void)
{
	char current[32];
	proc_get("/proc/stb/video/videomode", current, 32);
	for (int i = 0; vid_modes[i]; i++)
	{
		if (strcmp(current, vid_modes[i]) == 0)
			return i;
	}
	hal_info("%s: could not find '%s' mode, returning VIDEO_STD_720P50\n", __func__, current);
	return VIDEO_STD_720P50;
}

void cVideo::GetVideoSystemFormatName(cs_vs_format_t *format, int system)
{
	if (system == -1)
		system = GetVideoSystem();
	if (system < 0 || system > VIDEO_STD_1080P50)
	{
		hal_info("%s: invalid system %d\n", __func__, system);
		strcpy(format->format, "invalid");
	}
	else
		strcpy(format->format, vid_modes[system]);
}

int cVideo::getPlayState(void)
{
	return playstate;
}

void cVideo::SetVideoMode(analog_mode_t mode)
{
	hal_debug("#%d: %s(%d)\n", devnum, __func__, mode);
	if (!(mode & ANALOG_SCART_MASK))
	{
		hal_debug("%s: non-SCART mode ignored\n", __func__);
		return;
	}
	const char *m;
	switch (mode)
	{
		case ANALOG_SD_YPRPB_SCART:
			m = "yuv";
			break;
		case ANALOG_SD_RGB_SCART:
			m = "rgb";
			break;
		default:
			hal_info("%s unknown mode %d\n", __func__, mode);
			m = "rgb";
			break; /* default to rgb */
	}
	proc_put("/proc/stb/avs/0/colorformat", m, strlen(m));
}

bool cVideo::ShowPicture(const char *fname)
{
	bool ret = false;
	hal_debug("%s(%s)\n", __func__, fname);
	if (video_standby)
	{
		/* does not work and the driver does not seem to like it */
		hal_info("%s: video_standby == true\n", __func__);
		return ret;
	}
	/* in movieplayer mode, fd is not opened */
	if (fd == -1)
	{
		hal_info("%s: decoder not opened\n", __func__);
		return ret;
	}

	struct stat st;
	if (stat(fname, &st))
	{
		return ret;
	}
	closeDevice();
	openDevice();
	if (fd >= 0)
	{
		usleep(50000);//workaround for switch to radiomode
		int dec = fd;
#if BOXMODEL_HISILICON
		CloseStill();
		still_fd = open(VDEV[STILL_DEVNUM], O_RDWR | O_CLOEXEC);
		if (still_fd < 0)
		{
			hal_info("%s: cannot open %s: %m\n", __func__, VDEV[STILL_DEVNUM]);
			return ret;
		}
		dec = still_fd;
		/* full screen, PiP leaves its small window behind */
		proc_put(VMPEG_dst_left[STILL_DEVNUM], "0", 1);
		proc_put(VMPEG_dst_top[STILL_DEVNUM], "0", 1);
		proc_put(VMPEG_dst_width[STILL_DEVNUM], "2d0", 3);	/* 720 */
		proc_put(VMPEG_dst_height[STILL_DEVNUM], "240", 3);	/* 576 */
		proc_put(VMPEG_dst_apply[STILL_DEVNUM], "1", 1);
		proc_put(VMPEG_visible[STILL_DEVNUM], "1", 1);
#endif
		stillpicture = true;
		ioctl(dec, VIDEO_SET_STREAMTYPE, VIDEO_STREAMTYPE_MPEG2); // set to mpeg2
		ioctl(dec, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_MEMORY);
		ioctl(dec, VIDEO_PLAY);
		ioctl(dec, VIDEO_CONTINUE);
		ioctl(dec, VIDEO_CLEAR_BUFFER);
		image_to_mpeg2(fname, dec);
		unsigned char iframe[8192];
		memset(iframe, 0xff, sizeof(iframe));
		write_all(dec, iframe, 8192);
		/* VIDEO_STOP freezes what the decoder shows by then. The E4HD 4K
		 * Ultra and the identical Protek 4K take longer to put the picture
		 * out, e.g. after a web TV channel in another format; stopped after
		 * 150 ms, the plane stays black. */
#if BOXMODEL_E4HDULTRA || BOXMODEL_PROTEK4K
		usleep(500000);
#else
		usleep(150000);
#endif
		ioctl(dec, VIDEO_STOP, 0);
		ioctl(dec, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_DEMUX);
		ret = true;
	}
	return ret;
}

void cVideo::StopPicture()
{
	hal_debug("%s\n", __func__);
	stillpicture = false;
	CloseStill();
	Stop(1);
	closeDevice();
	openDevice();
}

/* A still picture on the second decoder stays until it is closed, whatever the
 * first one plays meanwhile. Nothing to do where pictures use the first. */
void cVideo::CloseStill()
{
#if BOXMODEL_HISILICON
	if (still_fd < 0)
		return;
	close(still_fd);
	/* The window keeps the frozen picture after close(), and the handle that
	   froze it ignores the blanking stop (it still reports success): only a
	   new one takes the picture off. */
	still_fd = open(VDEV[STILL_DEVNUM], O_RDWR | O_CLOEXEC);
	if (still_fd >= 0)
	{
		ioctl(still_fd, VIDEO_STOP, 1);
		close(still_fd);
		still_fd = -1;
	}
	else
		hal_info("%s: cannot open %s: %m\n", __func__, VDEV[STILL_DEVNUM]);
	stillpicture = false;
#endif
}

/* Whether PiP can have its decoder: the box has it, and neither a PiP nor a
 * still picture is on it. */
bool cVideo::PipDecoderFree(unsigned int pip)
{
	if (pip > 2 || pipVideoDecoder[pip] || access(VDEV[pip + 1], F_OK))
		return false;
#if BOXMODEL_HISILICON
	if (pip + 1 == STILL_DEVNUM && still_fd >= 0)
		return false;
#endif
	return true;
}

void cVideo::Standby(unsigned int bOn)
{
	hal_debug("%s(%d)\n", __func__, bOn);
	if (bOn)
	{
		CloseStill();
		closeDevice();
#if 0
		setAVInput(AUX);
#endif
	}
	else
	{
		openDevice();
#if 0
		setAVInput(ENCODER);
#endif
	}
	video_standby = bOn;
	hdmi_cec::getInstance()->SetCECState(video_standby);
}

int cVideo::getBlank(void)
{
#if 0
	int ret = proc_get_hex(VMPEG_xres[devnum]);
	hal_debug("%s => %d\n", __func__, !ret);
	return !ret;
#else
	hal_debug("%s => %d\n", __func__, blank_mode);
	return blank_mode;
#endif
}

void cVideo::QuadPiP(bool active, int _x, int _y, int _w, int _h)
{
	char buffer[64];
	int _a = 1;
	if (active)
	{
#if BOXMODEL_VUSOLO4K || BOXMODEL_VUDUO4K || BOXMODEL_VUDUO4KSE || BOXMODEL_VUULTIMO4K || BOXMODEL_VUUNO4KSE || BOXMODEL_VUUNO4K
		proc_put("/proc/stb/video/decodermode", "mosaic", strlen("mosaic"));
#endif
		for (unsigned int i = 0; i < 4; i++)
		{
			sprintf(buffer, "%x", _x);
			proc_put(VMPEG_dst_left[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", _y);
			proc_put(VMPEG_dst_top[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", _w);
			proc_put(VMPEG_dst_width[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", _h);
			proc_put(VMPEG_dst_height[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", _a);
			proc_put(VMPEG_dst_apply[i], buffer, strlen(buffer));
		}
	}
	else
	{
		for (unsigned int i = 0; i < 4; i++)
		{
			sprintf(buffer, "%x", 0);
			proc_put(VMPEG_dst_left[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", 0);
			proc_put(VMPEG_dst_top[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", 0);
			proc_put(VMPEG_dst_width[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", 0);
			proc_put(VMPEG_dst_height[i], buffer, strlen(buffer));
			sprintf(buffer, "%x", _a);
			proc_put(VMPEG_dst_apply[i], buffer, strlen(buffer));
		}
#if BOXMODEL_VUSOLO4K || BOXMODEL_VUDUO4K || BOXMODEL_VUDUO4KSE || BOXMODEL_VUULTIMO4K || BOXMODEL_VUUNO4KSE || BOXMODEL_VUUNO4K
		proc_put("/proc/stb/video/decodermode", "normal", strlen("normal"));
#endif
	}
}

void cVideo::ShowPig(int _x)
{
	char buffer[64];
	sprintf(buffer, "%d", _x);
	proc_put(VMPEG_visible[devnum], buffer, strlen(buffer));
#if BOXMODEL_HISILICON
	if (_x == 0)
		Pig(-2, -2, -2, -2);
#endif

}

void cVideo::Pig(int x, int y, int w, int h, int osd_w, int osd_h, int startx, int starty, int endx, int endy)
{
	char buffer[64];
	int _x, _y, _w, _h;
	/* the target "coordinates" seem to be in a PAL sized plane
	 * TODO: check this in the driver sources */
	int xres = 720; /* proc_get_hex("/proc/stb/vmpeg/0/xres") */
	int yres = 576; /* proc_get_hex("/proc/stb/vmpeg/0/yres") */
	hal_debug("#%d %s: x:%d y:%d w:%d h:%d ow:%d oh:%d\n", devnum, __func__, x, y, w, h, osd_w, osd_h);
	if (x == -1 && y == -1 && w == -1 && h == -1)
	{
		_w = xres;
		_h = yres;
		_x = 0;
		_y = 0;
	}
#if BOXMODEL_HISILICON
	// reset with 0,0,0,0 or -1,-1,-1,-1 does not work.
	// smallest pig size after activation is 18x23 pixel, so move black box outsize the screen
	else if (x == -2 && y == -2 && w == -2 && h == -2)
	{
		_w = 0;
		_h = 0;
		_x = xres;
		_y = yres;
	}
#endif
	else
	{
		// need to do some additional adjustments because osd border is handled by blitter
		x += startx;
		x *= endx - startx + 1;
		y += starty;
		y *= endy - starty + 1;
		w *= endx - startx + 1;
		h *= endy - starty + 1;
		_x = x * xres / osd_w;
		_w = w * xres / osd_w;
		_y = y * yres / osd_h;
		_h = h * yres / osd_h;
		_x /= 1280;
		_y /= 720;
		_w /= 1280;
		_h /= 720;
	}
	hal_debug("#%d %s: x:%d y:%d w:%d h:%d xr:%d yr:%d\n", devnum, __func__, _x, _y, _w, _h, xres, yres);
	sprintf(buffer, "%x", _x);
	proc_put(VMPEG_dst_left[devnum], buffer, strlen(buffer));

	sprintf(buffer, "%x", _y);
	proc_put(VMPEG_dst_top[devnum], buffer, strlen(buffer));

	sprintf(buffer, "%x", _w);
	proc_put(VMPEG_dst_width[devnum], buffer, strlen(buffer));

	sprintf(buffer, "%x", _h);
	proc_put(VMPEG_dst_height[devnum], buffer, strlen(buffer));

	sprintf(buffer, "%x", 1);
	proc_put(VMPEG_dst_apply[devnum], buffer, strlen(buffer));
}

static inline int rate2csapi(int rate)
{
	switch (rate)
	{
		case 23976:
			return 0;
		case 24000:
			return 1;
		case 25000:
			return 2;
		case 29970:
			return 3;
		case 30000:
			return 4;
		case 50000:
			return 5;
		case 59940:
			return 6;
		case 60000:
			return 7;
		default:
			break;
	}
	return -1;
}

void cVideo::getPictureInfo(int &width, int &height, int &rate)
{
	video_size_t s;
	int r;
	if (fd == -1)
	{
		/* in movieplayer mode, fd is not opened -> fall back to procfs */
		char buf[16];
		int n = proc_get(VMPEG_framerate[devnum], buf, 16);
		if (n > 0)
			sscanf(buf, "%i", &r);
		width = proc_get_hex(VMPEG_xres[devnum]);
		height = proc_get_hex(VMPEG_yres[devnum]);
		rate = rate2csapi(r);
		return;
	}
	ioctl(fd, VIDEO_GET_SIZE, &s);
	ioctl(fd, VIDEO_GET_FRAME_RATE, &r);
	rate = rate2csapi(r);
	height = s.h;
	width = s.w;
	hal_debug("#%d: %s: rate: %d, width: %d height: %d\n", devnum, __func__, rate, width, height);
}

void cVideo::SetSyncMode(AVSYNC_TYPE mode)
{
	hal_debug("%s %d\n", __func__, mode);
	/*
	 * { 0, LOCALE_OPTIONS_OFF },
	 * { 1, LOCALE_OPTIONS_ON  },
	 * { 2, LOCALE_AUDIOMENU_AVSYNC_AM }
	 */
};

int cVideo::SetStreamType(VIDEO_FORMAT type)
{
	static const char *VF[] =
	{
		"VIDEO_FORMAT_MPEG2",
		"VIDEO_FORMAT_MPEG4",
		"VIDEO_FORMAT_VC1",
		"VIDEO_FORMAT_JPEG",
		"VIDEO_FORMAT_GIF",
		"VIDEO_FORMAT_PNG"
	};
	int t;
	hal_debug("#%d: %s type=%s\n", devnum, __func__, VF[type]);

	switch (type)
	{
		case VIDEO_FORMAT_MPEG4_H264:
			t = VIDEO_STREAMTYPE_MPEG4_H264;
			break;
		case VIDEO_FORMAT_MPEG4_H265:
			t = VIDEO_STREAMTYPE_H265_HEVC;
			break;
		case VIDEO_FORMAT_AVS:
			t = VIDEO_STREAMTYPE_AVS;
			break;
		case VIDEO_FORMAT_VC1:
			t = VIDEO_STREAMTYPE_VC1;
			break;
		case VIDEO_FORMAT_MPEG2:
		default:
			t = VIDEO_STREAMTYPE_MPEG2;
			break;
	}

	if (ioctl(fd, VIDEO_SET_STREAMTYPE, t) < 0)
		hal_info("%s VIDEO_SET_STREAMTYPE(%d) failed: %m\n", __func__, t);
	return 0;
}

int64_t cVideo::GetPTS(void)
{
	int64_t pts = 0;
	if (ioctl(fd, VIDEO_GET_PTS, &pts) < 0)
		hal_info("%s: GET_PTS failed (%m)\n", __func__);
	return pts;
}

void cVideo::SetDemux(cDemux *)
{
	hal_debug("#%d %s not implemented yet\n", devnum, __func__);
}

void cVideo::SetControl(int control, int value)
{
	const char *p = NULL;
	switch (control)
	{
		case VIDEO_CONTROL_BRIGHTNESS:
			brightness = value;
			p = "/proc/stb/vmpeg/0/pep_brightness";
			break;
		case VIDEO_CONTROL_CONTRAST:
			contrast = value;
			p = "/proc/stb/vmpeg/0/pep_contrast";
			break;
		case VIDEO_CONTROL_SATURATION:
			saturation = value;
			p = "/proc/stb/vmpeg/0/pep_saturation";
			break;
		case VIDEO_CONTROL_HUE:
			hue = value;
			p = "/proc/stb/vmpeg/0/pep_hue";
			break;
		case VIDEO_CONTROL_SHARPNESS:
			sharpness = value;
			p = "/proc/stb/vmpeg/0/pep_sharpness";
			break;
		case VIDEO_CONTROL_BLOCK_NOISE_REDUCTION:
			block_noise_reduction = value;
			p = "/proc/stb/vmpeg/0/pep_block_noise_reduction";
			break;
		case VIDEO_CONTROL_MOSQUITO_NOISE_REDUCTION:
			mosquito_noise_reduction = value;
			p = "/proc/stb/vmpeg/0/pep_mosquito_noise_reduction";
			break;
		case VIDEO_CONTROL_DIGITAL_CONTOUR_REMOVAL:
			digital_contour_removal = value;
			p = "/proc/stb/vmpeg/0/pep_digital_contour_removal";
			break;
		case VIDEO_CONTROL_AUTO_FLESH:
			auto_flesh = value;
			p = "/proc/stb/vmpeg/0/pep_auto_flesh";
			break;
		case VIDEO_CONTROL_GREEN_BOOST:
			green_boost = value;
			p = "/proc/stb/vmpeg/0/pep_green_boost";
			break;
		case VIDEO_CONTROL_BLUE_BOOST:
			blue_boost = value;
			p = "/proc/stb/vmpeg/0/pep_blue_boost";
			break;
		case VIDEO_CONTROL_DYNAMIC_CONTRAST:
			dynamic_contrast = value;
			p = "/proc/stb/vmpeg/0/pep_dynamic_contrast";
			break;
		case VIDEO_CONTROL_SCALER_SHARPNESS:
			scaler_sharpness = value;
			p = "/proc/stb/vmpeg/0/pep_scaler_sharpness";
			break;
		case VIDEO_CONTROL_ZAPPING_MODE:
			zapping_mode = value;
			const char *mode_zapping[] = { "mute", "hold", "mutetilllock", "holdtilllock"};
			proc_put("/proc/stb/video/zapmode", mode_zapping[zapping_mode], strlen(mode_zapping[zapping_mode]));
			break;
	}
	if (p)
	{
		char buf[20];
		int fix_value = value * 256;
		int len = snprintf(buf, sizeof(buf), "%.8X", fix_value);
		if (len < (int) sizeof(buf))
			proc_put(p, buf, len);
	}
}

#if BOXMODEL_VUPLUS_ARM
void cVideo::SetHDMIColorimetry(HDMI_COLORIMETRY hdmi_colorimetry)
{
	const char *p = NULL;
	switch (hdmi_colorimetry)
	{
		case HDMI_COLORIMETRY_AUTO:
			p = "Edit(Auto)";
			break;
		case HDMI_COLORIMETRY_BT709:
			p = "Itu_R_BT_709";
			break;
		case HDMI_COLORIMETRY_BT470:
			p = "Itu_R_BT_470_2_BG";
			break;
	}
	if (p)
		proc_put("/proc/stb/video/hdmi_colorspace", p, strlen(p));
}
#else
void cVideo::SetHDMIColorimetry(HDMI_COLORIMETRY hdmi_colorimetry)
{
	const char *p = NULL;
	switch (hdmi_colorimetry)
	{
		case HDMI_COLORIMETRY_AUTO:
			p = "auto";
			break;
		case HDMI_COLORIMETRY_BT2020NCL:
			p = "bt2020ncl";
			break;
		case HDMI_COLORIMETRY_BT2020CL:
			p = "bt2020cl";
			break;
		case HDMI_COLORIMETRY_BT709:
			p = "bt709";
			break;
	}
	if (p)
		proc_put("/proc/stb/video/hdmi_colorimetry", p, strlen(p));
}
#endif

bool getvideo2(unsigned char *video, int xres, int yres)
{
	bool ret = false;
	if (video == NULL)
		return ret;
	char videosnapshot[] = "/dev/dvb/adapter0/video0";
	int fd_video = open(videosnapshot, O_RDONLY);
	if (fd_video < 0)
	{
		perror(videosnapshot);
		return ret;
	}
	const size_t want = (size_t) xres * yres * 3;
	const ssize_t r = read(fd_video, video, want);
	close(fd_video);
	if (r <= 0)
		return ret;
	/* A short frame is kept with the rest cleared, so that no byte of the
	   buffer goes on as malloc() left it. */
	if ((size_t) r < want)
		memset(video + r, 0, want - (size_t) r);
	ret = true;
	return ret;
}
static bool swscale(unsigned char *src, unsigned char *dst, int sw, int sh, int dw, int dh, AVPixelFormat sfmt)
{
	bool ret = false;
	struct SwsContext *scale = NULL;

	/* validate parameters to prevent assertion failure in FFmpeg */
	if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0)
	{
		hal_info_c("%s: invalid dimensions sw=%d sh=%d dw=%d dh=%d\n", __func__, sw, sh, dw, dh);
		return ret;
	}
	if (sfmt < 0 || sfmt >= AV_PIX_FMT_NB || av_pix_fmt_desc_get(sfmt) == NULL)
	{
		hal_info_c("%s: invalid pixel format %d\n", __func__, sfmt);
		return ret;
	}

	scale = sws_getCachedContext(scale, sw, sh, sfmt, dw, dh, AV_PIX_FMT_RGB32, SWS_BICUBIC, 0, 0, 0);
	if (!scale)
	{
		hal_info_c("%s: ERROR setting up SWS context\n", __func__);
		return ret;
	}
	AVFrame *sframe = av_frame_alloc();
	AVFrame *dframe = av_frame_alloc();
	if (sframe && dframe)
	{
		/* Every step has to succeed, as a failed one leaves dst as it was
		   handed in. sws_scale() reports a failure as 0 rows up to FFmpeg
		   4.4 and as a negative code since. */
		ret = av_image_fill_arrays(sframe->data, sframe->linesize, &(src)[0], sfmt, sw, sh, 1) >= 0
			&& av_image_fill_arrays(dframe->data, dframe->linesize, &(dst)[0], AV_PIX_FMT_RGB32, dw, dh, 1) >= 0
			&& sws_scale(scale, sframe->data, sframe->linesize, 0, sh, dframe->data, dframe->linesize) > 0;
	}
	else
	{
		hal_info_c("%s: could not alloc sframe (%p) or dframe (%p)\n", __func__, sframe, dframe);
		ret = false;
	}

	if (sframe)
	{
		av_frame_free(&sframe);
		sframe = NULL;
	}
	if (dframe)
	{
		av_frame_free(&dframe);
		dframe = NULL;
	}
	if (scale)
	{
		sws_freeContext(scale);
		scale = NULL;
	}
	hal_info_c("%s: %s scale %ix%i to %ix%i\n", ret ? " " : "ERROR", __func__, sw, sh, dw, dh);

	return ret;
}

// grabing the osd picture
/* The framebuffer under the name udev gives it, then under the devfs name
   this code first used. The images of this tree have only /dev/fb0, /dev/fb
   being a link to it, so no screenshot carried the OSD. */
static int open_osd_fb(int flags)
{
	int fb = open("/dev/fb0", flags);
	if (fb == -1)
		fb = open("/dev/fb/0", flags);
	return fb;
}

void get_osd_size(int &xres, int &yres, int &bits_per_pixel)
{
	int fb = open_osd_fb(O_RDONLY);
	if (fb == -1)
	{
		fprintf(stderr, "Framebuffer failed\n");
		return;
	}

	struct fb_var_screeninfo var_screeninfo;
	if (ioctl(fb, FBIOGET_VSCREENINFO, &var_screeninfo) == -1)
	{
		fprintf(stderr, "Framebuffer: <FBIOGET_VSCREENINFO failed>\n");
		close(fb);
		return;
	}
	close(fb);

	bits_per_pixel = var_screeninfo.bits_per_pixel;
	xres = var_screeninfo.xres;
	yres = var_screeninfo.yres;
	fprintf(stderr, "... Framebuffer-Size: %d x %d\n", xres, yres);

}
/* osd_data holds want_w * want_h pixels, sized from an earlier read of the
   mode: a mode neutrino changed since then is not copied, and the page
   stays as it was handed in. */
void get_osd_buf(unsigned char *osd_data, int want_w, int want_h)
{
	struct fb_fix_screeninfo fix_screeninfo;
	struct fb_var_screeninfo var_screeninfo;

	int fb = open_osd_fb(O_RDONLY);
	if (fb == -1)
	{
		fprintf(stderr, "Framebuffer failed\n");
		return;
	}

	if (ioctl(fb, FBIOGET_FSCREENINFO, &fix_screeninfo) == -1)
	{
		fprintf(stderr, "Framebuffer: <FBIOGET_FSCREENINFO failed>\n");
		close(fb);
		return;
	}

	if (ioctl(fb, FBIOGET_VSCREENINFO, &var_screeninfo) == -1)
	{
		fprintf(stderr, "Framebuffer: <FBIOGET_VSCREENINFO failed>\n");
		close(fb);
		return;
	}

	void *lfb = (unsigned char *)mmap(0, fix_screeninfo.smem_len, PROT_READ, MAP_SHARED, fb, 0);
	if (lfb == MAP_FAILED)
	{
		fprintf(stderr, "Framebuffer: <Memmapping failed>\n");
		close(fb);
		return;
	}

	if (var_screeninfo.bits_per_pixel == 32)
	{
		fprintf(stderr, "Grabbing 32bit Framebuffer ...\n");
		/* Row by row from the page on display: a line can be longer than
		   the picture is wide, and osd_data holds xres * yres pixels and no
		   more, which one copy of line_length * yres bytes overran. */
		const size_t row = (size_t) var_screeninfo.xres * 4;
		const size_t end = (size_t) (var_screeninfo.yoffset + var_screeninfo.yres) * fix_screeninfo.line_length;
		if ((int) var_screeninfo.xres == want_w && (int) var_screeninfo.yres == want_h &&
		    fix_screeninfo.line_length >= row && end <= fix_screeninfo.smem_len)
			for (unsigned int y = 0; y < var_screeninfo.yres; y++)
				memcpy(osd_data + y * row,
				       (unsigned char *) lfb + (size_t) (var_screeninfo.yoffset + y) * fix_screeninfo.line_length, row);
	}

	if (munmap(lfb, fix_screeninfo.smem_len) == -1)
	{
		perror("Error un-mmapping");
	}

	close(fb);
}

inline void rgb24torgb32(unsigned char *src, unsigned char *dest, int picsize)
{
	for (int i = 0; i < picsize; i++)
	{
		*dest++ = *src++;
		*dest++ = *src++;
		*dest++ = *src++;
		*dest++ = 255;
	}
}

/* TODO: PIP */
bool cVideo::GetScreenImage(unsigned char *&out_data, int &xres, int &yres, bool get_video, bool get_osd, bool scale_to_video)
{
#define VDEC_PIXFMT AV_PIX_FMT_BGR24

	hal_info("%s: out_data 0x%p xres %d yres %d vid %d osd %d scale %d\n",
		__func__, out_data, xres, yres, get_video, get_osd, scale_to_video);
	int aspect = 0;
	getPictureInfo(xres, yres, aspect); /* aspect is dummy here */
	aspect = getAspectRatio();
	if (xres < 1 || yres < 1)
		get_video = false;

	int osd_w = 0;
	int osd_h = 0;
	int bits_per_pixel = 0;
	if (get_osd)
	{
		get_osd_size(osd_w, osd_h, bits_per_pixel);
		if (osd_w < 1 || osd_h < 1 || bits_per_pixel != 32)
			get_osd = false;
		if (!scale_to_video && get_osd)
		{
			xres = osd_w;
			yres = osd_h;
		}
	}
	/* Neither a video frame nor an OSD of 32 bits: nothing would be written
	   into the buffer below, and it would go back as malloc() left it. */
	if (!get_video && !get_osd)
		return false;
	/* The grab below is the picture as it is displayed, and the decoded size
	   of an SD picture is 720 x 576 whatever its shape: a picture of the
	   video's size takes its width from the aspect the decoder reports (the
	   codes neutrino reads: 1 4:3, 2 14:9, 3 16:9, 4 20:9, 5 2.21:1), or else
	   it came out squeezed. A code it does not know leaves the decoded width.
	   Only with the decoder open: in the movie player getAspectRatio() reads
	   /proc/stb/vmpeg/0/aspect, whose codes were read on an H7 alone, and the
	   ARM boxes with another chip may fill that file differently. */
	if (get_video && fd != -1 && (!get_osd || scale_to_video))
	{
		static const struct { int code, num, den; } shape[] =
		{
			{ 1, 4, 3 }, { 2, 14, 9 }, { 3, 16, 9 }, { 4, 20, 9 }, { 5, 221, 100 }
		};
		for (size_t i = 0; i < sizeof(shape) / sizeof(shape[0]); i++)
			if (aspect == shape[i].code)
				xres = (yres * shape[i].num / shape[i].den + 1) & ~1;
	}

	unsigned char *osd_data = NULL;
	out_data = (unsigned char *)malloc(xres * yres * 4);/* will be freed by caller */
	if (out_data == NULL)
		return false;

	if (get_video)
	{
		const int grab_w = 1920;
		const int grab_h = 1080; //hd51 video0 is always 1920x1080
		unsigned char *video_src = (unsigned char *)malloc(grab_w * grab_h * 3);
		if (video_src == NULL)
		{
			free(out_data);
			return false;
		}
		if (getvideo2(video_src, grab_w, grab_h) == false)
		{
			free(out_data);
			free(video_src);
			return false;
		}
		if (grab_w != xres || grab_h != yres) /* scale video into data... */
		{
			bool ret = swscale(video_src, out_data, grab_w, grab_h, xres, yres, VDEC_PIXFMT);
			if (!ret)
			{
				free(out_data);
				free(video_src);
				return false;
			}
		}
		else /* get_video and no fancy scaling needed */
		{
			rgb24torgb32(video_src, out_data, grab_w * grab_h);
		}
		free(video_src);
	}

	if (get_osd)
	{
		// cleared, so a page the copy below cannot read is transparent
		osd_data = (unsigned char *)calloc(osd_w * osd_h, 4);
		if (osd_data == NULL)
		{
			free(out_data);
			return false;
		}
		get_osd_buf(osd_data, osd_w, osd_h);
	}

	if (get_osd && (osd_w != xres || osd_h != yres))
	{
		/* rescale osd */
		unsigned char *osd_src = (unsigned char *)malloc(xres * yres * 4);
		if (osd_src)
		{
			bool ret = swscale(osd_data, osd_src, osd_w, osd_h, xres, yres, AV_PIX_FMT_RGB32);
			if (!ret)
			{
				free(out_data);
				free(osd_data);
				free(osd_src);
				return false;
			}
			free(osd_data);
			osd_data = NULL;
			osd_data = osd_src;
		}
		else
		{
			free(out_data);
			free(osd_data);
			return false;
		}
	}

	if (get_video && get_osd)
	{
		/* alpha blend osd onto out_data (video). TODO: maybe libavcodec can do this? */
		uint32_t *d = (uint32_t *)out_data;
		uint32_t *pixpos = (uint32_t *) osd_data;
		for (int count = 0; count < yres; count++)
		{
			for (int count2 = 0; count2 < xres; count2++)
			{
				uint32_t pix = *pixpos;
				if ((pix & 0xff000000) == 0xff000000)
					*d = pix;
				else
				{
					uint8_t *in = (uint8_t *)(pixpos);
					uint8_t *out = (uint8_t *)d;
					int a = in[3]; /* TODO: big/little endian? */
					*out = (*out + ((*in - *out) * a) / 256);
					in++;
					out++;
					*out = (*out + ((*in - *out) * a) / 256);
					in++;
					out++;
					*out = (*out + ((*in - *out) * a) / 256);
				}
				d++;
				pixpos++;
			}
		}
	}
	else if (get_osd) /* only get_osd, out_data is not yet populated */
		memcpy(out_data, osd_data, xres * yres * sizeof(uint32_t));

	if (osd_data)
		free(osd_data);

	return true;
}

bool cVideo::SetCECMode(VIDEO_HDMI_CEC_MODE _deviceType)
{
	return hdmi_cec::getInstance()->SetCECMode(_deviceType);
}

void cVideo::SetCECAutoStandby(bool state)
{
	hdmi_cec::getInstance()->SetCECAutoStandby(state);
}

void cVideo::SetCECAutoView(bool state)
{
	hdmi_cec::getInstance()->SetCECAutoView(state);
}

int cVideo::GetAudioDestination()
{
	return (int)hdmi_cec::getInstance()->GetAudioDestination();
}

void cVideo::SetAudioDestination(int audio_dest)
{
	hdmi_cec::getInstance()->SetAudioDestination(audio_dest);
}

void cVideo::SetCECEventCallback(void (*callback)(int))
{
	hdmi_cec::getInstance()->SetEventCallback(callback);
}

bool cVideo::IsCECEventCurrent(int event)
{
	return hdmi_cec::getInstance()->EventCurrent(event);
}
