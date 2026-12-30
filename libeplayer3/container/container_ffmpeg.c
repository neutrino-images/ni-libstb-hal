/*
 * Container handling for all stream's handled by ffmpeg
 * konfetti 2010; based on code from crow
 *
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
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

/* ***************************** */
/* Includes                      */
/* ***************************** */
#include "debug.h"
#include "container_drmhandler.h"
#include "container_drm_cdm.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <memory.h>
#include <string.h>
#include <strings.h>

#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/poll.h>
#include <pthread.h>
#include <sys/prctl.h>

#include <ffmpeg/mpeg4audio.h>
#include <libavutil/avstring.h>
#include <libavutil/base64.h>
#include <libavutil/bprint.h>

#include "common.h"
#include "misc.h"
#include "debug.h"
#include "aac.h"
#include "pcm.h"
#include "ffmpeg_metadata.h"
#include "hls_timeline.h"

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */

/* Some STB with old kernels have problem with default
 * read/write functions in ffmpeg which use open/read
 * due to this we set own which use fopen/fread from
 * std library.
 */
#define USE_CUSTOM_IO 1

/* Error Constants */
#define cERR_CONTAINER_FFMPEG_NO_ERROR        0
#define cERR_CONTAINER_FFMPEG_INIT           -1
#define cERR_CONTAINER_FFMPEG_NOT_SUPPORTED  -2
#define cERR_CONTAINER_FFMPEG_INVALID_FILE   -3
#define cERR_CONTAINER_FFMPEG_RUNNING        -4
#define cERR_CONTAINER_FFMPEG_NOMEM          -5
#define cERR_CONTAINER_FFMPEG_OPEN           -6
#define cERR_CONTAINER_FFMPEG_STREAM         -7
#define cERR_CONTAINER_FFMPEG_NULL           -8
#define cERR_CONTAINER_FFMPEG_ERR            -9
#define cERR_CONTAINER_FFMPEG_END_OF_FILE    -10

#define IPTV_AV_CONTEXT_MAX_NUM 2
#if IPTV_AV_CONTEXT_MAX_NUM > HLS_TL_CONTEXTS
#error "hls_timeline.h covers fewer input contexts than this file opens"
#endif

#define HLS_AD_DEBUG_DRIFT_WARN_PTS          22500LL  /* 250 ms at 90 kHz */
#define HLS_AD_DEBUG_DRIFT_RECOVERY_PTS      45000LL  /* 500 ms at 90 kHz */
#define HLS_AD_DEBUG_JUMP_PTS                180000LL /* 2 s at 90 kHz */
#define HLS_AD_DEBUG_LOG_INTERVAL_US         1000000LL

/* ***************************** */
/* Types                         */
/* ***************************** */
typedef enum {RTMP_NATIVE, RTMP_LIBRTMP, RTMP_NONE} eRTMPProtoImplType;

/* ***************************** */
/* Variables                     */
/* ***************************** */

static pthread_mutex_t mutex;

static pthread_t PlayThread;
static int32_t hasPlayThreadStarted = 0;

static AVFormatContext *avContextTab[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};
#ifdef USE_CUSTOM_IO
static int32_t use_custom_io[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
/* the Widevine CDM of an input, instead of keys for ffmpeg */
static ContainerDrmCdm_t *cdmTab[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};
#endif
static AVDictionary *g_avio_opts = NULL;

/* number of streams each input had when its tracks were set up */
static uint32_t hlsInitialStreams[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
/* The playlist each stream of an input comes from, -1 if not known, for
 * the first hlsPlaylistCount streams. The HLS demuxer gives a stream the
 * index of its playlist as id; updateTracksLocked() replaces that id. */
static int32_t *hlsPlaylistOf[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};
static uint32_t hlsPlaylistCount[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
/* The inputs are such that they can be fed by stream type on one
 * timeline. Decided when the play thread starts, for the whole playback. */
static int32_t hlsByType = 0;
/* They are fed that way: the input has shown a discontinuity. Until then
 * every packet goes the way it went without any of this. */
static int32_t hlsActive = 0;
/* The timeline counts the time of transport stream segments in turns of
 * 2^33, as their timestamps wrap. hlsInputTime() of an input with a start
 * time begins at about 0, and the first packets often lie a little before
 * it: given to the timeline as it is, the start of a playback would fall
 * where a turn ends, and the packets around it would be counted a turn
 * apart. Half a turn more keeps that place 13 hours away from the start.
 * The timeline counts that way only when every input has a start time;
 * see hlsInputShift(). */
#define HLS_INPUT_BIAS (1LL << 32)
/* what the timeline had more than hlsInputTime() of the first packet of
 * a context: hlsInputShift() and whole turns of the timestamp wrap. Kept
 * per context: the demuxer of each input adds turns of its own, counted
 * from the first timestamps it read. */
static int64_t hlsEpoch[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
static int32_t hlsEpochSet[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
/* strings a track gave up, kept until the next input is opened */
static char **hlsRetired = NULL;
static uint32_t hlsRetiredCount = 0;
/* the stream that came up later and has a track all the same, -1 for none */
static int32_t hlsLateAudioCtx = -1;
static int32_t hlsLateAudioStream = -1;
/* the last stream for which that did not work out */
static AVStream *hlsLateAudioFailed = NULL;

static int64_t latestPts = 0;

static int32_t restart_audio_resampling = 0;

/* Stall watchdog of http(s) contexts: one av_read_frame() that runs longer
 * than the limit of its context is ended through the interrupt callback
 * (hls.c skips failing segments and reloads the playlist, http reconnects
 * with growing waits, all within one read). A limit of 0: not armed. 32 bit
 * values only: the callback may run in another thread. */
static uint32_t readStallLimitMs[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
static volatile uint32_t readStallStartMs = 0;
static volatile uint32_t readStallActiveMs = 0; /* limit of the running read */

static uint32_t read_stall_now_ms(void)
{
	return (uint32_t)(av_gettime_relative() / 1000);
}

static off_t seek_target_bytes = 0;
static int32_t do_seek_target_bytes = 0;

static int64_t seek_target_seconds = 0;
static int8_t do_seek_target_seconds = 0;
static int64_t prev_seek_time_sec = -1;

/* Held where seek_target_seconds, do_seek_target_seconds and seekRequests
 * (the count of the seeks in seconds asked for) are set, and where the
 * read thread takes all three for a seek. After the seek the read thread
 * sets the flag under it to whether the count moved, so a seek asked for
 * in between stays set and is carried out next. Elsewhere the flag is
 * only tested. */
static pthread_mutex_t seekMutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t seekRequests = 0;

/* ask for a seek to target (AV_TIME_BASE units) */
static void request_seek_seconds(int64_t target)
{
	pthread_mutex_lock(&seekMutex);
	seek_target_seconds = target;
	seekRequests++;
	__atomic_store_n(&do_seek_target_seconds, 1, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&seekMutex);
}

static int32_t seek_target_flag = 0;

/* An audio switch on an HLS/DASH stream made in pause, where the playback
 * refuses to seek: set by the switch, taken when playback goes on or a
 * rewind starts (see container_ffmpeg_pending_audio_switch()). */
static int32_t switchAudioPending = 0;

static int32_t mutexInitialized = 0;

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
typedef struct HlsPlaylistInfo_s
{
	int is_endlist;
	int is_vod;
	int is_event;
	int is_master;
	int is_iframe;
	int is_llhls;
	int has_extinf;
	double dvr_window_sec;
	int found;
	/* master playlist: BANDWIDTH/RESOLUTION of the variants; ffmpeg does not
	 * export RESOLUTION and the stream size is 0 without find_stream_info */
	int nb_variants;
	struct
	{
		int64_t bandwidth;
		int width;
		int height;
	} variants[32];
} HlsPlaylistInfo_t;

static HlsPlaylistInfo_t g_hls_info[IPTV_AV_CONTEXT_MAX_NUM]; /* per AV context */

typedef struct HlsAdDebugState_s
{
	int enabled;
	int verbose;
	int announced;
	int64_t last_video_pts;
	int64_t last_video_dts;
	int64_t last_audio_pts;
	int64_t last_audio_dts;
	int64_t current_video_pts;
	int64_t current_audio_pts;
	int64_t last_drift_log_us;
	uint32_t packet_count;
	int video_codec_id;
	int video_width;
	int video_height;
	int audio_codec_id;
	int audio_sample_rate;
	int audio_channels;
} HlsAdDebugState_t;

/* What the play thread does with one packet of an HLS input */
typedef struct HlsRoute_s
{
	int     active;     /* HLS input: audio and video go by stream type */
	int     kind;       /* HLS_TL_VIDEO, HLS_TL_AUDIO, -1 for anything else */
	int     write;      /* the decoder of that kind takes the packet */
	int     stray;      /* no decoder is fed from the stream of the packet */
	int     wrap_bits;  /* width of the timestamps if they may carry a wrap offset */
	int     has_ref;
	int     evidence;   /* the packet shows that the input has a discontinuity */
	int64_t ref;        /* the time of the packet its place was found by, 90 kHz */
	int64_t delta;      /* what the timeline adds to the times of the packet */
} HlsRoute_t;

static int32_t updateTracksLocked(Context_t *context, char *filename, int32_t initial);
static int read_hls_playlist_info(const char *url, uint32_t timeout_ms, HlsPlaylistInfo_t *info);
static int32_t container_ffmpeg_seek_bytes(off_t pos);
static int32_t container_ffmpeg_seek(Context_t *context, int64_t sec, uint8_t absolute);
static int32_t container_ffmpeg_get_length(Context_t *context, int64_t *length);
static int64_t calcPts(uint32_t avContextIdx, AVStream *stream, int64_t pts);
static int64_t doCalcPts(int64_t start_time, const AVRational time_base, int64_t pts);
static void pcmAnalysisFeed(uint32_t cAVIdx, AVStream *stream, AVPacket *pkt);
static void pcmAnalysisReset(void);
void LinuxDvbBuffSetStamp(void *stamp);
static int32_t container_ffmpeg_stop(Context_t *context);
static void container_ffmpeg_release(void);
static int32_t isHlsInput(const AVFormatContext *ctx);
static int hls_ad_debug_enabled(void);
static int hls_ad_debug_uri_matches(const char *uri);
static int hls_ad_debug_probable_live(const AVFormatContext *ctx, const char *uri);
static void hls_ad_debug_init(HlsAdDebugState_t *state, Context_t *context);
static void hls_ad_debug_packet(HlsAdDebugState_t *state, const char *type, int cAVIdx, int pid, int stream_index, int64_t pts, int64_t dts, int64_t duration, int codec_id, int sample_rate, int channels, int width, int height);

static char *g_graphic_sub_path;

const char *GetGraphicSubPath()
{
	return g_graphic_sub_path;
}

void E2iSendMsg(const char *format, ...)
{
	va_list args;
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
}

void E2iStartMsg(void)
{
	flockfile(stderr);
}

void E2iEndMsg(void)
{
	funlockfile(stderr);
}

/* Progressive playback means that we play local file
 * but this local file can grows up, for example
 * we start playback before download was finished
 */
static int32_t progressive_playback = 0;
void progressive_playback_set(int32_t val)
{
	progressive_playback = val;
}

static void initMutex(void)
{
	pthread_mutex_init(&mutex, NULL);
	mutexInitialized = 1;
}

static void getMutex(const char *filename __attribute__((unused)), const char *function __attribute__((unused)), int32_t line __attribute__((unused)))
{
	ffmpeg_printf(100, "::%d requesting mutex\n", line);

	if (!mutexInitialized)
	{
		initMutex();
	}

	pthread_mutex_lock(&mutex);

	ffmpeg_printf(100, "::%d received mutex\n", line);
}

static void releaseMutex(const char *filename __attribute__((unused)), const char *function __attribute__((unused)), int32_t line __attribute__((unused)))
{
	pthread_mutex_unlock(&mutex);

	ffmpeg_printf(100, "::%d released mutex\n", line);
}

typedef int32_t (* Write_FN)(Context_t *context, void *);

/* the stamp the play thread took before it read the packet it writes;
 * only the play thread uses it, the unbuffered output only */
static void *g_readStamp = NULL;
static int32_t g_checkStamp = 0;

static int32_t Write(Write_FN WriteFun, Context_t *context, void *privateData, int64_t pts __attribute__((unused)))
{
	/* Because Write is blocking we will release mutex which protect
	 * avformat structures, during write time
	 */
	int32_t ret = 0;
	releaseMutex(__FILE__, __FUNCTION__, __LINE__);
	/* a jump since the packet was read: its clear is done or follows, a
	 * packet of the old position must not go out after it (it was read
	 * before the jump and was still being decoded or filtered) */
	if (g_checkStamp && context->playback && (!context->output->subtitle || WriteFun != context->output->subtitle->Write) &&
		__atomic_load_n(&context->playback->stamp, __ATOMIC_SEQ_CST) != g_readStamp)
	{
		ffmpeg_printf(20, "packet of the position before a seek dropped\n");
		getMutex(__FILE__, __FUNCTION__, __LINE__);
		return 0;
	}
	ret = WriteFun(context, privateData);
	getMutex(__FILE__, __FUNCTION__, __LINE__);
	return ret;
}

#include "buff_ffmpeg.c"
#include "wrapped_ffmpeg.c"
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
#include "mpeg4p2_ffmpeg.c"
#endif

#ifdef HAVE_FLV2MPEG4_CONVERTER
#include "flv2mpeg4_ffmpeg.c"
#endif

/* This is also bad solution
 * such configuration should passed maybe
 * via struct
 */
static int32_t wma_software_decode = 0;
static int32_t aac_software_decode = 0;
#ifdef __sh__
static int32_t aac_latm_software_decode = 1;
#else
static int32_t aac_latm_software_decode = 0;
#endif

static int32_t ac3_software_decode = 0;
static int32_t eac3_software_decode = 0;
static int32_t dts_software_decode = 0;
static int32_t amr_software_decode = 1;
static int32_t vorbis_software_decode = 1;
static int32_t opus_software_decode = 1;

static int32_t pcm_resampling = 1;
static int32_t stereo_software_decoder = 0;
static int32_t insert_pcm_as_lpcm = 0;
static int32_t mp3_software_decode = 0;
static int32_t rtmp_proto_impl = 0; // 0 - auto, 1 - native, 2 - librtmp

static int32_t g_sel_program_id = -1;

#ifdef HAVE_FLV2MPEG4_CONVERTER
static int32_t flv2mpeg4_converter = 1;
#else
static int32_t flv2mpeg4_converter = 0;
#endif

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

static void __attribute__((unused)) ffmpeg_silen_callback(void *avcl __attribute__((unused)), int level __attribute__((unused)), const char *fmt __attribute__((unused)), va_list vl __attribute__((unused)))
{
	return;
}

void sel_program_id_set(const int32_t val)
{
	g_sel_program_id = val;
}

void wma_software_decoder_set(const int32_t val)
{
	wma_software_decode = val;
}

void aac_software_decoder_set(const int32_t val)
{
	aac_software_decode = val;
}

void aac_latm_software_decoder_set(const int32_t val)
{
	aac_latm_software_decode = val;
}

void ac3_software_decoder_set(const int32_t val)
{
	ac3_software_decode = val;
}

void eac3_software_decoder_set(const int32_t val)
{
	eac3_software_decode = val;
}

void dts_software_decoder_set(const int32_t val)
{
	dts_software_decode = val;
}

void amr_software_decoder_set(const int32_t val)
{
	amr_software_decode = val;
}

void vorbis_software_decoder_set(const int32_t val)
{
	vorbis_software_decode = val;
}

void opus_software_decoder_set(const int32_t val)
{
	opus_software_decode = val;
}

void stereo_software_decoder_set(const int32_t val)
{
	stereo_software_decoder = val;
}

void insert_pcm_as_lpcm_set(const int32_t val)
{
	insert_pcm_as_lpcm = val;
}

void pcm_resampling_set(const int32_t val)
{
	pcm_resampling = val;
}

void mp3_software_decoder_set(const int32_t val)
{
	mp3_software_decode = val;
}

void rtmp_proto_impl_set(const int32_t val)
{
	rtmp_proto_impl = val;
}

void flv2mpeg4_converter_set(const int32_t val)
{
	flv2mpeg4_converter = val;
}

int32_t ffmpeg_av_dict_set(const char *key, const char *value, int32_t flags)
{
	return av_dict_set(&g_avio_opts, key, value, flags);
}

/*
 * CENC (ClearKey) decryption keys.
 *
 * keys: one or more "KID:KEY" pairs separated by ',', ';' or whitespace,
 * and/or a single "KEY" without KID (default key, used if the KID is
 * unknown). KID and KEY are 16 bytes each, given as hex (dashes as in a
 * UUID are allowed) or base64/base64url (as in ClearKey JSON).
 * Taken from PlaybackHandler_t.decryptionKeys and passed to ffmpeg as:
 *   mov/mp4: decryption_keys / decryption_key
 *   dash:    cenc_decryption_keys / cenc_decryption_key
 *   hls:     seg_format_options (fMP4 segments)
 *
 * Returns the number of keys set, or < 0 if no key could be parsed.
 */
static int parse_key16(const char *s, size_t len, char hex[33])
{
	static const char digits[] = "0123456789abcdef";
	uint8_t bin[16 + 3];
	char tmp[64];
	size_t i, n = 0;

	/* hex, dashes allowed */
	for (i = 0; i < len && n < 32; i++)
	{
		char c = s[i];
		if (c == '-')
			continue;
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
			break;
		hex[n++] = (c >= 'A' && c <= 'F') ? c - 'A' + 'a' : c;
	}
	if (i == len && n == 32)
	{
		hex[32] = '\0';
		return 0;
	}

	/* base64 / base64url, padding optional */
	if (len < 22 || len > 24)
		return -1;
	for (i = 0; i < len; i++)
		tmp[i] = s[i] == '-' ? '+' : s[i] == '_' ? '/' : s[i];
	while (i < 24)
		tmp[i++] = '=';
	tmp[i] = '\0';
	if (av_base64_decode(bin, tmp, sizeof(bin)) != 16)
		return -1;
	for (i = 0; i < 16; i++)
	{
		hex[2 * i] = digits[bin[i] >> 4];
		hex[2 * i + 1] = digits[bin[i] & 0x0f];
	}
	hex[32] = '\0';
	return 0;
}

static int32_t set_decryption_keys(AVDictionary **dict, const char *keys)
{
	AVBPrint kid_keys, seg_opts;
	char default_key[33] = "";
	const char *p = keys;
	int32_t count = 0, err = 0;

	if (!keys || !*keys)
		return 0;

	av_bprint_init(&kid_keys, 0, AV_BPRINT_SIZE_UNLIMITED);
	while (*p)
	{
		const char *tok, *sep;
		size_t len;
		char kid[33], key[33];

		p += strspn(p, ",; \t\r\n");
		if (!*p)
			break;
		tok = p;
		len = strcspn(p, ",; \t\r\n");
		p += len;

		sep = memchr(tok, ':', len);
		if (!sep)
		{
			/* "KID=KEY" is accepted too if the KID is hex (base64 may end with '=') */
			sep = memchr(tok, '=', len);
			if (sep && parse_key16(tok, sep - tok, kid) < 0)
				sep = NULL;
		}

		if (sep)
		{
			if (parse_key16(tok, sep - tok, kid) < 0 || parse_key16(sep + 1, tok + len - sep - 1, key) < 0)
			{
				ffmpeg_err("invalid decryption key '%.*s'\n", (int)len, tok);
				err = -1;
				continue;
			}
			av_bprintf(&kid_keys, "%s%s=%s", kid_keys.len ? ":" : "", kid, key);
		}
		else
		{
			if (parse_key16(tok, len, key) < 0)
			{
				ffmpeg_err("invalid decryption key '%.*s'\n", (int)len, tok);
				err = -1;
				continue;
			}
			strcpy(default_key, key);
		}
		count++;
	}

	if (!av_bprint_is_complete(&kid_keys))
	{
		av_bprint_finalize(&kid_keys, NULL);
		return AVERROR(ENOMEM);
	}

	av_bprint_init(&seg_opts, 0, AV_BPRINT_SIZE_UNLIMITED);
	if (kid_keys.len)
	{
		av_dict_set(dict, "decryption_keys", kid_keys.str, 0);
		av_dict_set(dict, "cenc_decryption_keys", kid_keys.str, 0);
		/* quoted, the value itself contains '=' and ':' */
		av_bprintf(&seg_opts, "decryption_keys='%s'", kid_keys.str);
	}
	if (default_key[0])
	{
		av_dict_set(dict, "decryption_key", default_key, 0);
		av_dict_set(dict, "cenc_decryption_key", default_key, 0);
		av_bprintf(&seg_opts, "%sdecryption_key=%s", seg_opts.len ? ":" : "", default_key);
	}
	if (seg_opts.len && av_bprint_is_complete(&seg_opts))
		av_dict_set(dict, "seg_format_options", seg_opts.str, 0);

	ffmpeg_printf(1, "decryption keys: %d set (kid keys: %s, default key: %s)\n", count,
		kid_keys.len ? "yes" : "no", default_key[0] ? "yes" : "no");

	av_bprint_finalize(&kid_keys, NULL);
	av_bprint_finalize(&seg_opts, NULL);
	return err < 0 && count == 0 ? err : count;
}

static char *Codec2Encoding(int32_t codec_id, int32_t media_type, uint8_t *extradata, int extradata_size, int profile __attribute__((unused)), int32_t *version)
{
	ffmpeg_printf(10, "Codec ID: %d (%.8x)\n", codec_id, codec_id);
	switch (codec_id)
	{
		case AV_CODEC_ID_MPEG1VIDEO:
			return "V_MPEG1";
		case AV_CODEC_ID_MPEG2VIDEO:
			return "V_MPEG2";
		case AV_CODEC_ID_MJPEG:
			return NULL;//"V_MJPEG";
		case AV_CODEC_ID_H263:
		case AV_CODEC_ID_H263P:
		case AV_CODEC_ID_H263I:
			return "V_H263";
		case AV_CODEC_ID_FLV1:
			return flv2mpeg4_converter ? "V_MPEG4" : "V_FLV";
		case AV_CODEC_ID_VP5:
		case AV_CODEC_ID_VP6:
		case AV_CODEC_ID_VP6F:
			return "V_VP6";
		case AV_CODEC_ID_VP8:
			return "V_VP8";
#if LIBAVCODEC_VERSION_MAJOR > 54
		case AV_CODEC_ID_VP9:
			return "V_VP9";
#endif
		case AV_CODEC_ID_RV10:
		case AV_CODEC_ID_RV20:
			return "V_RV20";
		case AV_CODEC_ID_RV30:
			return "V_RV30";
		case AV_CODEC_ID_RV40:
			return "V_RV40";
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(58, 21, 100)
		case AV_CODEC_ID_AVS2:
			return "V_AVS2";
#endif
		case AV_CODEC_ID_MPEG4:
			return "V_MPEG4";
#if LIBAVCODEC_VERSION_MAJOR < 53
		case AV_CODEC_ID_XVID:
#endif
		case AV_CODEC_ID_MSMPEG4V1:
		case AV_CODEC_ID_MSMPEG4V2:
		case AV_CODEC_ID_MSMPEG4V3:
			return "V_MPEG4"; //"V_DIVX3";
		case AV_CODEC_ID_WMV1:
			*version = 1;
			return "V_WMV";
		case AV_CODEC_ID_WMV2:
			*version = 2;
			return "V_WMV";
		case AV_CODEC_ID_WMV3:
			*version = 3;
			return "V_WMV";
		case AV_CODEC_ID_VC1:
			return "V_VC1";
		case AV_CODEC_ID_H264:
#if LIBAVCODEC_VERSION_MAJOR < 54
		case AV_CODEC_ID_FFH264:
#endif
			return "V_MPEG4/ISO/AVC";
#if LIBAVCODEC_VERSION_INT > AV_VERSION_INT(55, 92, 100)
		case AV_CODEC_ID_HEVC:
			// case AV_CODEC_ID_H265:
			return "V_HEVC";
#endif
		case AV_CODEC_ID_AVS:
			return "V_AVS";
		case AV_CODEC_ID_MP2:
			return "A_MPEG/L3";
		case AV_CODEC_ID_MP3:
			return (mp3_software_decode) ? "A_IPCM" : "A_MP3";
		case AV_CODEC_ID_AAC:
			if (extradata_size >= 2)
			{
				MPEG4AudioConfig m4ac;
				int off = avpriv_mpeg4audio_get_config(&m4ac, extradata, extradata_size * 8, 1);
				ffmpeg_printf(1, "aac [%d] off[%d]\n", m4ac.object_type, off);
				if (off < 0)
				{
					return "A_IPCM";
				}
				else if (m4ac.chan_config == 0 && STB_HISILICON != GetSTBType())
				{
					// according to https://wiki.multimedia.cx/index.php/ADTS
					// "MPEG-4 Channel Configuration  - in the case of 0, the channel configuration is sent via an inband PCE"
					// we already have AAC_LATM formatter which will include PCE
					return (aac_latm_software_decode) ? "A_IPCM" : "A_AAC_LATM";
				}
			}
			return (aac_software_decode) ? "A_IPCM" : "A_AAC";
		case AV_CODEC_ID_AAC_LATM:
			return (aac_latm_software_decode) ? "A_IPCM" : "A_AAC_LATM";
		case AV_CODEC_ID_AC3:
			return (ac3_software_decode) ? "A_IPCM" : "A_AC3";
		case AV_CODEC_ID_EAC3:
			return (eac3_software_decode) ? "A_IPCM" : "A_EAC3";
		case AV_CODEC_ID_DTS:
			return (dts_software_decode) ? "A_IPCM" : "A_DTS";
		case AV_CODEC_ID_WMAV1:
			return "A_IPCM";
		case AV_CODEC_ID_WMAV2:
			return (wma_software_decode) ? "A_IPCM" : "A_WMA";
		case AV_CODEC_ID_WMAPRO:
			return (wma_software_decode) ? "A_IPCM" : "A_WMA/PRO";
		case AV_CODEC_ID_WMALOSSLESS:
			return "A_IPCM";
		case AV_CODEC_ID_MLP:
			return "A_IPCM";
		case AV_CODEC_ID_RA_144:
			return "A_IPCM";
		case AV_CODEC_ID_RA_288:
			return "A_IPCM";
		case AV_CODEC_ID_FLAC:
			return "A_IPCM";
		case AV_CODEC_ID_PCM_S8:
		case AV_CODEC_ID_PCM_U8:
		case AV_CODEC_ID_PCM_S16LE:
		case AV_CODEC_ID_PCM_S16BE:
		case AV_CODEC_ID_PCM_U16LE:
		case AV_CODEC_ID_PCM_U16BE:
		case AV_CODEC_ID_PCM_S24LE:
		case AV_CODEC_ID_PCM_S24BE:
		case AV_CODEC_ID_PCM_U24LE:
		case AV_CODEC_ID_PCM_U24BE:
		case AV_CODEC_ID_PCM_S32LE:
		case AV_CODEC_ID_PCM_S32BE:
		case AV_CODEC_ID_PCM_U32LE:
		case AV_CODEC_ID_PCM_U32BE:
			return pcm_resampling ? "A_IPCM" : "A_PCM";
		case AV_CODEC_ID_AMR_NB:
		case AV_CODEC_ID_AMR_WB:
			return amr_software_decode ? "A_IPCM" : "A_AMR";
		case AV_CODEC_ID_VORBIS:
			return vorbis_software_decode ? "A_IPCM" : "A_VORBIS";
		case AV_CODEC_ID_OPUS :
			return opus_software_decode ? "A_IPCM" : "A_OPUS";
		/* In exteplayer3 embedded text subtitle simple printed
		 * to output like other data.  Maybe worth to consider is to use
		 * linux socket or pipe to put
		 */

		/* subtitle */
		case AV_CODEC_ID_SSA:
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(55, 3, 100)
		case AV_CODEC_ID_ASS:
#endif
			return "S_TEXT/ASS"; /* Hellmaster1024: seems to be ASS instead of SSA */
		case AV_CODEC_ID_DVD_SUBTITLE:
		case AV_CODEC_ID_MOV_TEXT:
		case AV_CODEC_ID_DVB_TELETEXT:
//		case CODEC_ID_DVB_TELETEXT:
//			return "S_TEXT/SRT"; /* fixme */
		case AV_CODEC_ID_TEXT: ///< raw UTF-8 text
			return "S_TEXT/UTF-8";
		case AV_CODEC_ID_SRT:
			return "S_TEXT/SRT";
		case AV_CODEC_ID_SUBRIP:
			return "S_TEXT/SUBRIP";
		case AV_CODEC_ID_WEBVTT:
			return "S_TEXT/WEBVTT";
		case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
			return "S_GRAPHIC/PGS";
		case AV_CODEC_ID_DVB_SUBTITLE:
			return "S_GRAPHIC/DVB";
		case AV_CODEC_ID_XSUB:
			return "S_GRAPHIC/XSUB";
		default:
			ffmpeg_err("Codec ID %d (%.8x) not found\n", codec_id, codec_id);
			// Default to injected-pcm for unhandled audio types.
			if (media_type == AVMEDIA_TYPE_AUDIO)
			{
				return "A_IPCM";
			}
			ffmpeg_err("Codec ID %d (%.8x) not found\n", codec_id, codec_id);
	}
	return NULL;
}

static int64_t doCalcPts(int64_t start_time, const AVRational time_base, int64_t pts)
{
	if (time_base.den > 0)
	{
		pts = av_rescale(pts, (int64_t)time_base.num * 90000, time_base.den);
	}

	if (start_time != AV_NOPTS_VALUE)
	{
		pts -= 90000 * start_time / AV_TIME_BASE;
	}

	if (pts & 0x8000000000000000ull)
	{
		pts = INVALID_PTS_VALUE;
	}
	else
	{
		pts &= 0x01FFFFFFFFull; // PES header can handle only 33 bit PTS
	}

	return pts;
}

static int32_t isHlsInput(const AVFormatContext *ctx)
{
	if (!ctx || !ctx->iformat || !ctx->iformat->name)
	{
		return 0;
	}
	return (strstr(ctx->iformat->name, "hls") != NULL) || (strstr(ctx->iformat->name, "applehttp") != NULL);
}

/* The track IDs of the streams of each context, by stream index.
 * AVStream.id belongs to the demuxer, which may find the stream of a packet
 * by it (FFmpeg 8 FLV: the track number, 0 for every stream of a file
 * without multitrack; overwritten, every later video tag made a new stream
 * and playback ended after seconds), so it is read, never changed.
 * Packets are routed to tracks by these IDs. hls.c sets the id to the
 * playlist index, so audio and video of one muxed TS variant share it: an
 * ID is made unique, the index given to a stream without an id included.
 * A new ID lies above the 13 bits of a TS PID and within the 16 bits the
 * track lists of the playback API carry. */
static int *g_trackIds[IPTV_AV_CONTEXT_MAX_NUM];
static uint32_t g_trackIdCount[IPTV_AV_CONTEXT_MAX_NUM];

static void track_ids_reset(uint32_t cAVIdx)
{
	free(g_trackIds[cAVIdx]);
	g_trackIds[cAVIdx] = NULL;
	g_trackIdCount[cAVIdx] = 0;
}

static int32_t trackIdUsed(uint32_t cAVIdx, uint32_t n, int id)
{
	uint32_t j;
	for (j = 0; j < n; j++)
	{
		if (g_trackIds[cAVIdx][j] == id)
			return 1;
	}
	return 0;
}

static int stream_track_id(uint32_t cAVIdx, const AVFormatContext *ctx, const AVStream *stream)
{
	uint32_t idx = (uint32_t)stream->index;
	if (idx >= g_trackIdCount[cAVIdx])
	{
		/* streams added since (HLS, MPEG-TS): extend the table */
		uint32_t n = g_trackIdCount[cAVIdx];
		int *ids = realloc(g_trackIds[cAVIdx], ctx->nb_streams * sizeof(int));
		if (!ids)
			return stream->id ? stream->id : stream->index;
		g_trackIds[cAVIdx] = ids;
		for (; n < ctx->nb_streams; n++)
		{
			int id = ctx->streams[n]->id ? ctx->streams[n]->id : (int)n;
			if (trackIdUsed(cAVIdx, n, id))
			{
				int newId = 0x2000 + (int)n;
				while (trackIdUsed(cAVIdx, n, newId))
					newId++;
				ffmpeg_printf(1, "stream %u: id %d already used, using 0x%x\n", n, id, newId);
				id = newId;
			}
			ids[n] = id;
		}
		g_trackIdCount[cAVIdx] = ctx->nb_streams;
	}
	return g_trackIds[cAVIdx][idx];
}

/* Whether stream is video that Codec2Encoding names an encoding for and
 * not an attached picture (AV_DISPOSITION_ATTACHED_PIC). */
static int32_t isVideoWithEncoding(AVStream *stream)
{
	int32_t version = 0;
	if (get_codecpar(stream)->codec_type != AVMEDIA_TYPE_VIDEO || (stream->disposition & AV_DISPOSITION_ATTACHED_PIC))
		return 0;
	return Codec2Encoding((int32_t)get_codecpar(stream)->codec_id, (int32_t)get_codecpar(stream)->codec_type,
		(uint8_t *)get_codecpar(stream)->extradata, (int)get_codecpar(stream)->extradata_size,
		(int)get_codecpar(stream)->profile, &version) != NULL;
}

static int hls_ad_debug_enabled(void)
{
	static int initialized = 0;
	static int enabled = 0;
	const char *env = getenv("LIBEPLAYER3_HLS_AD_DEBUG");

	if (!initialized)
	{
		if (env && env[0] && strcmp(env, "0") != 0)
		{
			enabled = atoi(env);
			if (enabled <= 0)
			{
				enabled = 1;
			}
		}
		initialized = 1;
	}
	return enabled;
}

static void hls_ad_debug_log(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	fflush(stdout);
}

static void hls_ad_debug_redact_uri(const char *uri, char *buf, size_t len)
{
	const char *query = NULL;
	size_t prefix_len = 0;

	if (!buf || !len)
	{
		return;
	}
	buf[0] = '\0';
	if (!uri)
	{
		return;
	}

	query = strchr(uri, '?');
	if (!query)
	{
		snprintf(buf, len, "%s", uri);
		return;
	}

	prefix_len = (size_t)(query - uri);
	if (prefix_len >= len)
	{
		prefix_len = len - 1;
	}
	memcpy(buf, uri, prefix_len);
	buf[prefix_len] = '\0';
	snprintf(buf + prefix_len, len - prefix_len, "?<redacted>");
}

static int hls_ad_debug_uri_matches(const char *uri)
{
	if (!uri)
	{
		return 0;
	}
	return strstr(uri, "pluto.tv") != NULL ||
	       strstr(uri, "jmp2.uk/plu-") != NULL ||
	       strstr(uri, "serverSideAds=true") != NULL ||
	       strstr(uri, "serversideads=true") != NULL ||
	       strstr(uri, "stitcher") != NULL;
}

static int hls_ad_debug_probable_live(const AVFormatContext *ctx, const char *uri)
{
	int is_local_file = (!uri || strstr(uri, "://") == NULL || strncmp(uri, "file://", 7) == 0);

	if (!ctx || is_local_file || !isHlsInput(ctx))
	{
		return 0;
	}
	if (hls_ad_debug_uri_matches(uri))
	{
		return 1;
	}
	if (ctx->duration == AV_NOPTS_VALUE)
	{
		return 1;
	}
	if (ctx->iformat && (ctx->iformat->flags & AVFMT_TS_DISCONT))
	{
		return 1;
	}
	if (!ctx->pb || !(ctx->pb->seekable & AVIO_SEEKABLE_NORMAL))
	{
		return 1;
	}
	return 0;
}

static int64_t hls_ad_debug_abs_i64(int64_t value)
{
	return value < 0 ? -value : value;
}

static int64_t hls_ad_debug_duration_pts(AVStream *stream, int64_t duration)
{
	if (!stream || duration <= 0)
	{
		return INVALID_PTS_VALUE;
	}
	return av_rescale(duration, (int64_t)stream->time_base.num * 90000, stream->time_base.den);
}

static void hls_ad_debug_init(HlsAdDebugState_t *state, Context_t *context)
{
	const char *uri = NULL;
	char redacted_uri[512];
	AVFormatContext *ctx = avContextTab[0];
	int enabled = hls_ad_debug_enabled();

	memset(state, 0, sizeof(*state));
	state->last_video_pts = INVALID_PTS_VALUE;
	state->last_video_dts = INVALID_PTS_VALUE;
	state->last_audio_pts = INVALID_PTS_VALUE;
	state->last_audio_dts = INVALID_PTS_VALUE;
	state->current_video_pts = INVALID_PTS_VALUE;
	state->current_audio_pts = INVALID_PTS_VALUE;
	state->video_codec_id = -1;
	state->audio_codec_id = -1;

	if (!enabled || !context || !context->playback)
	{
		return;
	}

	uri = context->playback->uri;
	if (!hls_ad_debug_uri_matches(uri) || !hls_ad_debug_probable_live(ctx, uri))
	{
		return;
	}

	state->enabled = enabled;
	state->verbose = enabled > 1;
	state->announced = 1;
	hls_ad_debug_redact_uri(uri, redacted_uri, sizeof(redacted_uri));
	hls_ad_debug_log("[hls-ad-debug] enabled level=%d uri=%s iformat=%s duration=%" PRId64 " seekable=%d ts_discont=%d\n",
		enabled,
		redacted_uri,
		(ctx && ctx->iformat && ctx->iformat->name) ? ctx->iformat->name : "",
		ctx ? ctx->duration : (int64_t)AV_NOPTS_VALUE,
		(ctx && ctx->pb) ? ((ctx->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0) : 0,
		(ctx && ctx->iformat) ? ((ctx->iformat->flags & AVFMT_TS_DISCONT) != 0) : 0);
}

static void hls_ad_debug_stream_change(HlsAdDebugState_t *state, const char *type, int codec_id, int sample_rate, int channels, int width, int height)
{
	if (strcmp(type, "video") == 0)
	{
		if (state->video_codec_id != -1 &&
		    (state->video_codec_id != codec_id || state->video_width != width || state->video_height != height))
		{
			hls_ad_debug_log("[hls-ad-debug] stream_change type=video old_codec=%d new_codec=%d old_size=%dx%d new_size=%dx%d\n",
				state->video_codec_id, codec_id, state->video_width, state->video_height, width, height);
		}
		state->video_codec_id = codec_id;
		state->video_width = width;
		state->video_height = height;
	}
	else
	{
		if (state->audio_codec_id != -1 &&
		    (state->audio_codec_id != codec_id || state->audio_sample_rate != sample_rate || state->audio_channels != channels))
		{
			hls_ad_debug_log("[hls-ad-debug] stream_change type=audio old_codec=%d new_codec=%d old_rate=%d new_rate=%d old_channels=%d new_channels=%d\n",
				state->audio_codec_id, codec_id, state->audio_sample_rate, sample_rate, state->audio_channels, channels);
		}
		state->audio_codec_id = codec_id;
		state->audio_sample_rate = sample_rate;
		state->audio_channels = channels;
	}
}

static void hls_ad_debug_packet(HlsAdDebugState_t *state, const char *type, int cAVIdx, int pid, int stream_index, int64_t pts, int64_t dts, int64_t duration, int codec_id, int sample_rate, int channels, int width, int height)
{
	int64_t *last_pts = NULL;
	int64_t *last_dts = NULL;
	int64_t drift = INVALID_PTS_VALUE;
	int64_t now = av_gettime();
	int anomaly = 0;

	if (!state || !state->enabled)
	{
		return;
	}

	state->packet_count++;
	hls_ad_debug_stream_change(state, type, codec_id, sample_rate, channels, width, height);

	if (strcmp(type, "video") == 0)
	{
		last_pts = &state->last_video_pts;
		last_dts = &state->last_video_dts;
		state->current_video_pts = pts;
	}
	else
	{
		last_pts = &state->last_audio_pts;
		last_dts = &state->last_audio_dts;
		state->current_audio_pts = pts;
	}

	if (*last_pts != INVALID_PTS_VALUE && pts != INVALID_PTS_VALUE &&
	    hls_ad_debug_abs_i64(pts - *last_pts) > HLS_AD_DEBUG_JUMP_PTS)
	{
		anomaly = 1;
		hls_ad_debug_log("[hls-ad-debug] pts_jump type=%s ctx=%d stream=%d pid=%d old=%" PRId64 " new=%" PRId64 " delta=%" PRId64 "\n",
			type, cAVIdx, stream_index, pid, *last_pts, pts, pts - *last_pts);
	}

	if (*last_dts != INVALID_PTS_VALUE && dts != INVALID_PTS_VALUE && dts <= *last_dts)
	{
		anomaly = 1;
		hls_ad_debug_log("[hls-ad-debug] dts_non_monotonic type=%s ctx=%d stream=%d pid=%d old=%" PRId64 " new=%" PRId64 "\n",
			type, cAVIdx, stream_index, pid, *last_dts, dts);
		*last_dts = dts;
	}

	if (state->current_video_pts != INVALID_PTS_VALUE && state->current_audio_pts != INVALID_PTS_VALUE)
	{
		drift = hls_ad_debug_abs_i64(state->current_video_pts - state->current_audio_pts);
		if (drift >= HLS_AD_DEBUG_DRIFT_WARN_PTS &&
		    (now - state->last_drift_log_us >= HLS_AD_DEBUG_LOG_INTERVAL_US))
		{
			anomaly = 1;
			state->last_drift_log_us = now;
			hls_ad_debug_log("[hls-ad-debug] av_drift video=%" PRId64 " audio=%" PRId64 " drift=%" PRId64 "ms=%" PRId64 " recovery_candidate=%d\n",
				state->current_video_pts,
				state->current_audio_pts,
				drift,
				drift / 90,
				drift >= HLS_AD_DEBUG_DRIFT_RECOVERY_PTS);
		}
	}

	if (state->verbose || anomaly || state->packet_count <= 20)
	{
		hls_ad_debug_log("[hls-ad-debug] packet type=%s ctx=%d stream=%d pid=%d pts=%" PRId64 " dts=%" PRId64 " duration=%" PRId64 " codec=%d rate=%d channels=%d size=%dx%d\n",
			type, cAVIdx, stream_index, pid, pts, dts, duration, codec_id, sample_rate, channels, width, height);
	}

	if (pts != INVALID_PTS_VALUE)
	{
		*last_pts = pts;
	}
	if (dts != INVALID_PTS_VALUE && (*last_dts == INVALID_PTS_VALUE || dts > *last_dts))
	{
		*last_dts = dts;
	}
}

/* value of attribute name= in an attribute list, NULL if missing */
static const char *hls_attr(const char *line, const char *name)
{
	size_t n = strlen(name);
	const char *p = strchr(line, ':');
	int quoted = 0;

	while (p && *p)
	{
		if (!quoted && (*p == ':' || *p == ','))
		{
			if (!strncmp(p + 1, name, n) && p[1 + n] == '=')
				return p + 2 + n;
		}
		else if (*p == '"')
		{
			quoted = !quoted;
		}
		p++;
	}
	return NULL;
}

static int read_hls_playlist_info(const char *url, uint32_t timeout_ms, HlsPlaylistInfo_t *info)
{
	if (!url || !info)
	{
		return 0;
	}

	memset(info, 0, sizeof(*info));

	AVIOContext *pb = NULL;
	AVDictionary *opts = NULL;
	/* same http headers, user agent, cookies as the stream itself */
	av_dict_copy(&opts, g_avio_opts, 0);
	if (timeout_ms > 0)
	{
		char num[16];
		snprintf(num, sizeof(num), "%u000", timeout_ms);
		av_dict_set(&opts, "timeout", num, 0);
	}

	if (avio_open2(&pb, url, AVIO_FLAG_READ, NULL, &opts) < 0 || !pb)
	{
		if (opts)
		{
			av_dict_free(&opts);
		}
		return 0;
	}

	char *buf = NULL;
	size_t buf_size = 0;
	size_t cap = 0;
	uint8_t tmp[4096];

	while (1)
	{
		int len = avio_read(pb, tmp, sizeof(tmp));
		if (len <= 0)
		{
			break;
		}
		if (buf_size + (size_t)len + 1 > cap)
		{
			size_t newcap = cap ? cap * 2 : 8192;
			while (newcap < buf_size + (size_t)len + 1)
			{
				newcap *= 2;
			}
			if (newcap > 256 * 1024)
			{
				newcap = 256 * 1024;
			}
			if (newcap <= cap)
			{
				size_t copy_len = cap > buf_size ? (cap - buf_size) : 0;
				if (copy_len > 0)
				{
					memcpy(buf + buf_size, tmp, copy_len);
					buf_size += copy_len;
				}
				break;
			}
			char *newbuf = realloc(buf, newcap);
			if (!newbuf)
			{
				break;
			}
			buf = newbuf;
			cap = newcap;
		}

		size_t copy_len = (size_t)len;
		if (buf_size + copy_len + 1 > cap)
		{
			copy_len = cap > buf_size ? (cap - buf_size) : 0;
		}
		if (copy_len > 0)
		{
			memcpy(buf + buf_size, tmp, copy_len);
			buf_size += copy_len;
		}
		if (buf_size + 1 >= cap)
		{
			break;
		}
	}

	avio_close(pb);
	if (opts)
	{
		av_dict_free(&opts);
	}

	if (!buf || buf_size == 0)
	{
		free(buf);
		return 0;
	}
	buf[buf_size] = '\0';

	double sum = 0.0;
	char *saveptr = NULL;
	char *line = strtok_r(buf, "\n", &saveptr);
	int found = 0;
	while (line)
	{
		size_t l = strlen(line);
		if (l > 0 && line[l - 1] == '\r')
		{
			line[l - 1] = '\0';
		}

		if (strncmp(line, "#EXT-X-PLAYLIST-TYPE:", 21) == 0)
		{
			char *val = line + 21;
			while (*val == ' ' || *val == '\t')
			{
				val++;
			}
			if (!strncasecmp(val, "VOD", 3))
			{
				info->is_vod = 1;
			}
			else if (!strncasecmp(val, "EVENT", 5))
			{
				info->is_event = 1;
			}
			found = 1;
		}
		else if (strncmp(line, "#EXT-X-STREAM-INF", 17) == 0 || strncmp(line, "#EXT-X-MEDIA", 12) == 0)
		{
			info->is_master = 1;
			found = 1;
			if (strncmp(line, "#EXT-X-STREAM-INF:", 18) == 0 && info->nb_variants < (int)(sizeof(info->variants) / sizeof(info->variants[0])))
			{
				const char *bw = hls_attr(line, "BANDWIDTH");
				const char *res = hls_attr(line, "RESOLUTION");
				if (bw)
				{
					int w = 0, h = 0;
					if (res && sscanf(res, "%dx%d", &w, &h) != 2)
						w = h = 0;
					info->variants[info->nb_variants].bandwidth = strtoll(bw, NULL, 10);
					info->variants[info->nb_variants].width = w;
					info->variants[info->nb_variants].height = h;
					info->nb_variants++;
				}
			}
		}
		else if (strncmp(line, "#EXT-X-I-FRAME-STREAM-INF", 26) == 0)
		{
			info->is_master = 1;
			info->is_iframe = 1;
			found = 1;
		}
		else if (strncmp(line, "#EXT-X-PART", 11) == 0 ||
			strncmp(line, "#EXT-X-SERVER-CONTROL", 22) == 0 ||
			strncmp(line, "#EXT-X-PRELOAD-HINT", 20) == 0)
		{
			info->is_llhls = 1;
			found = 1;
		}
		else if (strncmp(line, "#EXT-X-ENDLIST", 14) == 0)
		{
			info->is_endlist = 1;
			found = 1;
		}
		else if (strncmp(line, "#EXTINF:", 8) == 0)
		{
			char *val = line + 8;
			char *end = NULL;
			double d = strtod(val, &end);
			if (d > 0.0)
			{
				sum += d;
				info->has_extinf = 1;
			}
		}

		line = strtok_r(NULL, "\n", &saveptr);
	}

	if (sum > 0.0)
	{
		info->dvr_window_sec = sum;
	}
	info->found = found || info->has_extinf;

	free(buf);
	return info->found;
}

/* A second decoder for the PCM tap (output.h): the packets of an audio
 * track the box's decoder plays (MP3, AAC, AC3 ...) decoded once more, mono
 * S16 to eplayer3_pcm_tap with their PTS; nothing of it is played. Only on
 * the FFMPEG thread. */
static AVStream *anaStream = NULL;
static AVCodecContext *anaCtx = NULL;
static AVFrame *anaFrame = NULL;
static int16_t *anaBuf = NULL;
static int anaBufLen = 0;

static void pcmAnalysisReset(void)
{
	if (anaCtx)
		avcodec_free_context(&anaCtx);
	if (anaFrame)
		av_frame_free(&anaFrame);
	av_freep(&anaBuf);
	anaBufLen = 0;
	anaStream = NULL;
}

static float anaSample(const AVFrame *f, int ch, int channels, int i)
{
	switch (f->format)
	{
		case AV_SAMPLE_FMT_FLTP: return ((const float *)f->extended_data[ch])[i];
		case AV_SAMPLE_FMT_FLT:  return ((const float *)f->data[0])[i * channels + ch];
		case AV_SAMPLE_FMT_S16P: return ((const int16_t *)f->extended_data[ch])[i] / 32768.f;
		case AV_SAMPLE_FMT_S16:  return ((const int16_t *)f->data[0])[i * channels + ch] / 32768.f;
		case AV_SAMPLE_FMT_S32P: return ((const int32_t *)f->extended_data[ch])[i] / 2147483648.f;
		case AV_SAMPLE_FMT_S32:  return ((const int32_t *)f->data[0])[i * channels + ch] / 2147483648.f;
		default: return 0;
	}
}

static void pcmAnalysisFeed(uint32_t cAVIdx, AVStream *stream, AVPacket *pkt)
{
#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
	if (!stream || !pkt || !pkt->data || pkt->size <= 0)
		return;
	if (stream != anaStream)
	{
		pcmAnalysisReset();
		anaStream = stream; /* also when it fails: tried once per track */
		const AVCodec *codec = avcodec_find_decoder(get_codecpar(stream)->codec_id);
		if (!codec || !(anaCtx = avcodec_alloc_context3(codec)) ||
			avcodec_parameters_to_context(anaCtx, get_codecpar(stream)) < 0 ||
			avcodec_open2(anaCtx, codec, NULL) < 0 || !(anaFrame = av_frame_alloc()))
		{
			hal_info("[container_ffmpeg] PCM tap: no decoder for %s\n", avcodec_get_name(get_codecpar(stream)->codec_id));
			if (anaCtx)
				avcodec_free_context(&anaCtx);
			return;
		}
		anaCtx->pkt_timebase = stream->time_base;
	}
	if (!anaCtx || avcodec_send_packet(anaCtx, pkt) < 0)
		return;
	while (avcodec_receive_frame(anaCtx, anaFrame) == 0)
	{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
		int channels = anaFrame->ch_layout.nb_channels;
#else
		int channels = anaFrame->channels;
#endif
		int n = anaFrame->nb_samples;
		if (channels > 0 && n > 0 && anaFrame->sample_rate > 0)
		{
			if (n > anaBufLen)
			{
				av_freep(&anaBuf);
				anaBuf = av_malloc(n * sizeof(int16_t));
				anaBufLen = anaBuf ? n : 0;
			}
			if (anaBuf)
			{
				for (int i = 0; i < n; i++)
				{
					float v = 0;
					for (int c = 0; c < channels; c++)
						v += anaSample(anaFrame, c, channels, i);
					v /= channels;
					anaBuf[i] = (int16_t)(v > 1 ? 32767 : v < -1 ? -32768 : v * 32767);
				}
				PcmTap_t tap = eplayer3_pcm_tap;
				if (tap)
					tap((const uint8_t *)anaBuf, n * sizeof(int16_t), calcPts(cAVIdx, stream, anaFrame->best_effort_timestamp), anaFrame->sample_rate, 1);
			}
		}
		av_frame_unref(anaFrame);
	}
#else
	(void)cAVIdx; (void)stream; (void)pkt;
#endif
}

static int64_t calcPts(uint32_t avContextIdx, AVStream *stream, int64_t pts)
{
	if (!stream || pts == (int64_t)AV_NOPTS_VALUE)
	{
		ffmpeg_err("stream / packet null\n");
		return INVALID_PTS_VALUE;
	}

	return doCalcPts(avContextTab[avContextIdx]->start_time, stream->time_base, pts);
}

/* ***************************** */
/* HLS with discontinuities      */
/* ***************************** */

/* At a discontinuity (server-side inserted advertising, programme
 * boundaries) the transport stream of an HLS input may change its PIDs.
 * The demuxer then hands out the elementary streams under new stream
 * indexes, all with the id of the playlist, and the timestamps begin
 * anew. For such inputs audio and video are therefore not assigned by
 * stream id: the timeline module names the stream that feeds each
 * decoder and the offset onto one continuous output timeline. */

/* Note the playlist of the streams the input brought since the last
 * call. The HLS demuxer gives a stream the index of its playlist as id,
 * and the player leaves that id alone: the track ids it hands out are
 * kept apart (stream_track_id). An id of 0x2000 or above names no
 * playlist. */
static void hlsNotePlaylists(uint32_t cAVIdx)
{
	AVFormatContext *avContext = avContextTab[cAVIdx];
	int32_t *list;
	uint32_t n;

	if (avContext == NULL || hlsPlaylistCount[cAVIdx] >= avContext->nb_streams)
	{
		return;
	}

	list = realloc(hlsPlaylistOf[cAVIdx], avContext->nb_streams * sizeof(*list));
	if (list == NULL)
	{
		/* the new streams stay without a playlist */
		return;
	}

	hlsPlaylistOf[cAVIdx] = list;
	for (n = hlsPlaylistCount[cAVIdx]; n < avContext->nb_streams; n += 1)
	{
		int id = avContext->streams[n]->id;

		list[n] = isHlsInput(avContext) && id >= 0 && id < 0x2000 ? id : -1;
	}
	hlsPlaylistCount[cAVIdx] = avContext->nb_streams;
}

/* Only while no player thread runs. */
static void hlsForgetPlaylists(void)
{
	uint32_t i;

	for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i += 1)
	{
		free(hlsPlaylistOf[i]);
		hlsPlaylistOf[i] = NULL;
		hlsPlaylistCount[i] = 0;
	}
}

/* 90 kHz in 33 bit: how the HLS demuxer hands on the time of transport
 * stream segments, and of audio without a container as well */
static int32_t hlsTsClock(AVStream *stream)
{
	return stream->pts_wrap_bits == 33 && stream->time_base.num == 1 && stream->time_base.den == 90000;
}

/* Video other than a picture attached to the stream: the cover picture
 * of an ID3 tag of audio without a container comes as video as well. */
static int32_t hlsMovingVideo(AVStream *stream)
{
	return get_codecpar(stream)->codec_type == AVMEDIA_TYPE_VIDEO && !(stream->disposition & AV_DISPOSITION_ATTACHED_PIC);
}

/* Returns 1 if the stream comes out of transport stream segments. The
 * demuxer of the segments states the stream type of the transport stream
 * as codec tag, and the HLS demuxer hands it on, also for streams that
 * come up later. Audio without a container has no tag; fragmented MP4
 * counts time otherwise. A stream whose packets the demuxer met before
 * its PMT keeps the tag 0 it had then: it counts if it is video, which
 * audio without a container never brings apart from a cover picture, or
 * if a stream of the same playlist shows the transport stream that way
 * or by its tag. */
static int32_t hlsTsTime(uint32_t cAVIdx, AVStream *stream)
{
	AVFormatContext *avContext = avContextTab[cAVIdx];
	int32_t playlist;
	uint32_t n;

	if (!hlsTsClock(stream))
	{
		return 0;
	}

	if (get_codecpar(stream)->codec_tag != 0 || hlsMovingVideo(stream))
	{
		return 1;
	}

	if ((uint32_t)stream->index >= hlsPlaylistCount[cAVIdx] || (playlist = hlsPlaylistOf[cAVIdx][stream->index]) < 0)
	{
		return 0;
	}

	for (n = 0; n < hlsPlaylistCount[cAVIdx]; n += 1)
	{
		AVStream *other = avContext->streams[n];

		if (hlsPlaylistOf[cAVIdx][n] == playlist && hlsTsClock(other) &&
			(hlsMovingVideo(other) || (get_codecpar(other)->codec_type == AVMEDIA_TYPE_AUDIO && get_codecpar(other)->codec_tag != 0)))
		{
			return 1;
		}
	}

	return 0;
}

/* Returns 1 if the inputs are what the handling of discontinuities is
 * made for: every input is HLS, and its audio and video streams come out
 * of transport stream segments. Segments in another container, or in
 * none, keep their tracks apart and count their time in other ways; such
 * an input, alone or next to one with transport stream segments, is
 * played the way it was without this. */
static int32_t hlsFedByType(void)
{
	uint32_t i;
	uint32_t n;
	int32_t found = 0;

	for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i += 1)
	{
		AVFormatContext *avContext = avContextTab[i];

		if (NULL == avContext)
		{
			continue;
		}

		if (!isHlsInput(avContext))
		{
			return 0;
		}

		found = 1;
		for (n = 0; n < avContext->nb_streams; n += 1)
		{
			AVStream *stream = avContext->streams[n];
			enum AVMediaType type = get_codecpar(stream)->codec_type;

			if ((type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO) && !hlsTsTime(i, stream))
			{
				return 0;
			}
		}
	}

	return found;
}

static int64_t hlsRescale(AVStream *stream, int64_t ts)
{
	if (stream->time_base.den > 0)
	{
		ts = av_rescale(ts, (int64_t)stream->time_base.num * 90000, stream->time_base.den);
	}
	return ts;
}

/* A timestamp in 90 kHz ticks since the start time of its input, which is
 * what calcPts() makes of it before the cut to 33 bits. Inputs that start
 * at different times are brought into one coordinate system this way, the
 * one of the output: the timeline places the packets of all inputs by
 * this time, plus hlsInputShift(). A live input is not probed and has no
 * start time; its timestamps stay as they are. */
static int64_t hlsInputTime(uint32_t avContextIdx, AVStream *stream, int64_t ts)
{
	int64_t start_time = avContextTab[avContextIdx]->start_time;

	ts = hlsRescale(stream, ts);
	if (start_time != AV_NOPTS_VALUE)
	{
		ts -= 90000 * start_time / AV_TIME_BASE;
	}
	return ts;
}

/* What the timeline gets more than hlsInputTime() of a context:
 * HLS_INPUT_BIAS when every open input has a start time. When one has
 * none, the start time of the context, where it has one, so that every
 * input gives the timeline its timestamps as they are. */
static int64_t hlsInputShift(uint32_t avContextIdx)
{
	int64_t start_time = avContextTab[avContextIdx]->start_time;
	uint32_t i;

	for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i += 1)
	{
		if (avContextTab[i] && avContextTab[i]->start_time == AV_NOPTS_VALUE)
		{
			return start_time != AV_NOPTS_VALUE ? 90000 * start_time / AV_TIME_BASE : 0;
		}
	}
	return HLS_INPUT_BIAS;
}

/* Where a timestamp of a packet the timeline module placed lies on the
 * output timeline. That is what calcPts() makes of it, the time since
 * the start of its input, plus what the timeline adds; for a packet that
 * was placed without a discontinuity before it the two are the same.
 * Returns 0 if the time is not known or before the start. It is not cut
 * to the width of a PES timestamp: the choice of the context to read
 * next goes by it, and a context that has passed that width is still
 * ahead of one that has not. */
static int hlsRoutedTime(const HlsRoute_t *route, uint32_t avContextIdx, AVStream *stream, int64_t pts, int64_t *time)
{
	if (!stream || pts == (int64_t)AV_NOPTS_VALUE || !route->has_ref)
	{
		return 0;
	}

	pts = hlsInputTime(avContextIdx, stream, pts) + route->delta;
	if (pts < 0)
	{
		return 0;
	}

	*time = pts;
	return 1;
}

/* calcPts() for a timestamp of a packet the timeline module placed. Any
 * other packet gets what calcPts() returns. */
static int64_t calcRoutedPts(const HlsRoute_t *route, uint32_t avContextIdx, AVStream *stream, int64_t pts)
{
	if (!route->write)
	{
		return calcPts(avContextIdx, stream, pts);
	}

	if (!hlsRoutedTime(route, avContextIdx, stream, pts, &pts))
	{
		return INVALID_PTS_VALUE;
	}

	return pts & 0x01FFFFFFFFull; // PES header can handle only 33 bit PTS
}

/* The time of a packet of a stream no decoder is fed from, on the
 * output timeline like hlsRoutedTime(). Such a packet still tells how
 * far its context has been read, which decides the context that is read
 * next. INVALID_PTS_VALUE if its place on the output timeline is not
 * known. */
static int64_t calcStrayPts(const HlsTimeline_t *timeline, uint32_t avContextIdx, AVStream *stream, int64_t pts)
{
	if (!stream || pts == (int64_t)AV_NOPTS_VALUE || !hlsEpochSet[avContextIdx])
	{
		return INVALID_PTS_VALUE;
	}

	if (!hls_timeline_locate(timeline, hlsInputTime(avContextIdx, stream, pts) + hlsInputShift(avContextIdx), hlsTsTime(avContextIdx, stream) ? 33 : 0, &pts))
	{
		return INVALID_PTS_VALUE;
	}

	pts -= hlsEpoch[avContextIdx];
	if (pts < 0)
	{
		pts = INVALID_PTS_VALUE;
	}

	return pts;
}

/* Returns the encoding of the stream if the decoder of the track can go
 * on with it, NULL if not. A track that is decoded in software or needs
 * a codec context is tied to the stream it was set up for. */
static char *hlsStreamEncoding(Track_t *track, AVStream *stream)
{
	int32_t version = 0;
	char *encoding;

	if (track->avCodecCtx || track->inject_as_pcm || track->inject_raw_pcm)
	{
		return NULL;
	}

	if (get_codecpar(stream)->codec_id == AV_CODEC_ID_MPEG4)
	{
		return NULL;
	}

	encoding = Codec2Encoding((int32_t)get_codecpar(stream)->codec_id, (int32_t)get_codecpar(stream)->codec_type,
		(uint8_t *)get_codecpar(stream)->extradata,
		(int)get_codecpar(stream)->extradata_size,
		(int)get_codecpar(stream)->profile, &version);
	if (encoding == NULL || !strncmp(encoding, "A_IPCM", 6) || !strncmp(encoding, "A_LPCM", 6) || !strncmp(encoding, "A_PCM", 5))
	{
		return NULL;
	}

	return encoding;
}

/* The managers hand out copies of a track's strings to other threads
 * without the container mutex. A string a track gives up while it plays
 * may therefore be in the middle of being copied; it is put aside here
 * and freed when no track of this playback is left. */
static void hlsRetire(char *str)
{
	char **list;

	if (str == NULL)
	{
		return;
	}

	list = realloc(hlsRetired, (hlsRetiredCount + 1) * sizeof(*list));
	if (list == NULL)
	{
		/* stays allocated */
		return;
	}

	hlsRetired = list;
	hlsRetired[hlsRetiredCount++] = str;
}

/* Only while no player thread runs. */
static void hlsFreeRetired(void)
{
	while (hlsRetiredCount > 0)
	{
		free(hlsRetired[--hlsRetiredCount]);
	}
	free(hlsRetired);
	hlsRetired = NULL;
}

/* Let the track go on with another stream of the same input. The track
 * keeps its id, so the track list does not change. */
static void hlsHandOver(Context_t *context, Track_t *track, AVStream *stream, int kind, const char *encoding, const AVPacket *packet)
{
	Manager_t *manager = kind == HLS_TL_VIDEO ? context->manager->video : context->manager->audio;
	char *old = NULL;
	int switched = 0;

	/* other threads ask the manager for what the track says, and it
	 * answers with this lock held */
	manager->Command(context, MANAGER_LOCK, NULL);

	track->stream = stream;
	/* the track setup discards the streams no track uses */
	stream->discard = AVDISCARD_DEFAULT;

	if (kind == HLS_TL_VIDEO)
	{
		AVRational rateRational = get_frame_rate(stream);

		AVRational aspect = stream->sample_aspect_ratio;

		/* what the new stream does not state yet stays as the track has it */
		if (get_codecpar(stream)->width > 0 && get_codecpar(stream)->height > 0)
		{
			track->width  = get_codecpar(stream)->width;
			track->height = get_codecpar(stream)->height;
		}

		if (aspect.num <= 0 || aspect.den <= 0)
		{
			aspect = get_codecpar(stream)->sample_aspect_ratio;
		}
		if (aspect.num > 0 && aspect.den > 0)
		{
			track->aspect_ratio_num = aspect.num;
			track->aspect_ratio_den = aspect.den;
		}

		track->extraData = get_codecpar(stream)->extradata;
		track->extraSize = get_codecpar(stream)->extradata_size;

		if (rateRational.num > 0 && rateRational.den > 0)
		{
			track->frame_rate = (uint32_t)(1000 * (int64_t)(rateRational.num) / (int64_t)(rateRational.den));
			track->TimeScale = track->frame_rate < 23970 ? 1001 : 1000;
		}
	}
	else
	{
		/* The header prepared for the previous stream need not fit. Audio
		 * out of a transport stream brings its header in every frame; the
		 * writer is told so by a marker. */
		const char *marker = NULL;
		size_t markerLen = 0;

		if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC_LATM)
		{
			marker = "LATM";
			markerLen = sizeof("LATM");
		}
		else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC && HasADTSHeader(packet->data, packet->size))
		{
			marker = ADTS_MARKER;
			markerLen = sizeof(ADTS_MARKER);
		}

		if (marker)
		{
			uint8_t *buf = malloc(markerLen);
			if (buf)
			{
				memcpy(buf, marker, markerLen);
				free(track->aacbuf);
				track->aacbuf = buf;
				track->aacbuflen = markerLen;
				track->have_aacheader = 1;
			}
		}
		else if (get_codecpar(stream)->codec_id != AV_CODEC_ID_AAC)
		{
			free(track->aacbuf);
			track->aacbuf = NULL;
			track->aacbuflen = 0;
			track->have_aacheader = -1;
		}
	}

	if (track->Encoding == NULL || strcmp(track->Encoding, encoding) != 0)
	{
		char *copy = strdup(encoding);
		if (copy)
		{
			old = track->Encoding;
			track->Encoding = copy;
			switched = 1;
		}
	}

	manager->Command(context, MANAGER_UNLOCK, NULL);

	if (switched)
	{
		Output_t *output = kind == HLS_TL_VIDEO ? context->output->video : context->output->audio;

		hlsRetire(old);
		/* Another codec: the driver has to be set to the new stream type.
		 * It asks the manager for the encoding, so not with its lock held. */
		if (output)
		{
			output->Command(context, OUTPUT_SWITCH, kind == HLS_TL_VIDEO ? "video" : "audio");
		}
	}
}

static const char *hlsKindName(int kind)
{
	return kind == HLS_TL_VIDEO ? "video" : "audio";
}

/* Log what the timeline module made of a packet: only hand-overs and
 * changes of the timeline, so a stream without discontinuity stays quiet. */
static void hlsLogRoute(int kind, uint32_t cAVIdx, AVStream *stream, int verdict, const HlsTimelineResult_t *res)
{
	const char *event = NULL;

	if (verdict == HLS_TL_DROP && !res->events)
	{
		if (hls_ad_debug_enabled() > 1)
		{
			hls_ad_debug_log("[hls-ad-debug] drop type=%s ctx=%d stream=%d\n", hlsKindName(kind), (int)cAVIdx, stream->index);
		}
		return;
	}

	if (verdict == HLS_TL_IGNORE || !res->events)
	{
		return;
	}

	if (res->events & HLS_TL_EV_HANDOVER)
	{
		hls_ad_debug_log("[hls-ad-debug] handover type=%s ctx=%d old_stream=%d new_stream=%d codec=%d size=%dx%d rate=%d\n",
			hlsKindName(kind), (int)cAVIdx, res->prev_stream, stream->index,
			(int)get_codecpar(stream)->codec_id,
			get_codecpar(stream)->width, get_codecpar(stream)->height,
			get_codecpar(stream)->sample_rate);
	}

	if (res->events & HLS_TL_EV_OPENED)
	{
		event = "open";
	}
	else if (res->events & HLS_TL_EV_SKIP)
	{
		event = "skip";
	}
	else if (res->events & HLS_TL_EV_FOLLOWED)
	{
		event = "follow";
	}
	else if (res->events & HLS_TL_EV_GAP)
	{
		event = "gap";
	}

	if (event)
	{
		hls_ad_debug_log("[hls-ad-debug] timeline event=%s type=%s ctx=%d stream=%d timeline=%u in=%" PRId64 " out=%" PRId64 " offset=%" PRId64 " gap=%" PRId64 "\n",
			event, hlsKindName(kind), (int)cAVIdx, stream->index, res->timeline,
			res->in, res->out, res->offset, res->gap);
	}
}

/* Set up an audio track and start the audio decoder for a stream that
 * came up after the open. Only for an input that had no sound to begin
 * with, as when it was opened inside a section without any: the output
 * was started for video alone then. Called with the container mutex
 * held. Returns the new track, NULL if there is none. */
static Track_t *hlsStartLateAudio(Context_t *context, uint32_t cAVIdx, AVStream *stream)
{
	Track_t *track = NULL;

	if ((uint32_t)stream->index < hlsInitialStreams[cAVIdx] || stream == hlsLateAudioFailed)
	{
		return NULL;
	}

	if (!context->manager->audio || !context->output || !context->output->audio)
	{
		return NULL;
	}

	/* stays set: every later refresh of the track list has to find the
	 * stream again, or the track would count as gone */
	hlsLateAudioCtx = (int32_t)cAVIdx;
	hlsLateAudioStream = stream->index;
	updateTracksLocked(context, context->playback->uri, 0);

	context->manager->audio->Command(context, MANAGER_GET_TRACK, &track);
	if (hls_ad_debug_enabled())
	{
		hls_ad_debug_log("[hls-ad-debug] late_audio ctx=%d stream=%d codec=%d track=%s\n", (int)cAVIdx, stream->index,
			(int)get_codecpar(stream)->codec_id, (track && track->stream == stream) ? "started" : "none");
	}
	if (!track || track->stream != stream)
	{
		/* no encoding the output knows: do not try with every packet */
		hlsLateAudioCtx = -1;
		hlsLateAudioStream = -1;
		hlsLateAudioFailed = stream;
		return NULL;
	}

	/* what the start of the playback does for an input with sound */
	context->output->audio->Command(context, OUTPUT_OPEN, "audio");
	context->output->Command(context, OUTPUT_AVSYNC, NULL);
	context->output->audio->Command(context, OUTPUT_PLAY, "audio");
	if (context->playback->isPaused)
	{
		context->output->audio->Command(context, OUTPUT_PAUSE, "audio");
	}

	return track;
}

/* Decide what happens to a packet of an HLS input. Called with the
 * container mutex held. */
static void hlsRoutePacket(Context_t *context, HlsTimeline_t *timeline, uint32_t cAVIdx, AVPacket *packet, HlsRoute_t *route)
{
	AVFormatContext *avContext = avContextTab[cAVIdx];
	AVStream *stream = avContext->streams[packet->stream_index];
	Manager_t *manager = NULL;
	Track_t *track = NULL;
	HlsTimelineResult_t res;
	char *encoding = NULL;
	int boundCtx = -1;
	int boundStream = -1;
	int verdict;
	int64_t ts;
	int64_t duration = 0;

	memset(route, 0, sizeof(*route));
	route->kind = -1;

	if (!timeline || !hlsByType)
	{
		return;
	}

	hlsNotePlaylists(cAVIdx);
	if ((get_codecpar(stream)->codec_type == AVMEDIA_TYPE_VIDEO || get_codecpar(stream)->codec_type == AVMEDIA_TYPE_AUDIO) &&
		!hlsTsTime(cAVIdx, stream))
	{
		/* a stream that came up later and is of another kind: not for the
		 * timeline, its packets go the way they always went */
		return;
	}
	route->active = 1;

	if ((uint32_t)stream->index >= hlsInitialStreams[cAVIdx] && hlsTsTime(cAVIdx, stream))
	{
		/* the transport stream brought a stream, of whatever kind, that it
		 * did not have when the input was opened: it has started over */
		route->evidence = 1;
	}

	switch (get_codecpar(stream)->codec_type)
	{
		case AVMEDIA_TYPE_VIDEO:
			route->kind = HLS_TL_VIDEO;
			manager = context->manager->video;
			break;
		case AVMEDIA_TYPE_AUDIO:
			route->kind = HLS_TL_AUDIO;
			manager = context->manager->audio;
			break;
		default:
			route->stray = 1;
			return;
	}

	if (manager)
	{
		manager->Command(context, MANAGER_GET_TRACK, &track);
	}

	if (!track && route->kind == HLS_TL_AUDIO)
	{
		track = hlsStartLateAudio(context, cAVIdx, stream);
	}

	if (!track || !track->stream)
	{
		route->stray = 1;
		return;
	}

	/* the track may have been chosen anew since the last packet */
	if (!hls_timeline_bound(timeline, route->kind, &boundCtx, &boundStream) ||
		boundCtx != track->AVIdx || boundStream != ((AVStream *)track->stream)->index)
	{
		hls_timeline_bind(timeline, route->kind, track->AVIdx, ((AVStream *)track->stream)->index);
		if (hls_ad_debug_enabled())
		{
			hls_ad_debug_log("[hls-ad-debug] bind type=%s ctx=%d stream=%d before_ctx=%d before_stream=%d\n",
				hlsKindName(route->kind), track->AVIdx, ((AVStream *)track->stream)->index, boundCtx, boundStream);
		}
	}

	if (track->AVIdx != (int32_t)cAVIdx)
	{
		route->stray = 1;
		return;
	}

	if (stream != track->stream)
	{
		encoding = hlsStreamEncoding(track, stream);
		if (encoding == NULL)
		{
			return;
		}
	}

	ts = packet->dts != (int64_t)AV_NOPTS_VALUE ? packet->dts : packet->pts;
	if (ts != (int64_t)AV_NOPTS_VALUE)
	{
		ts = hlsInputTime(cAVIdx, stream, ts);
		route->has_ref = 1;
		route->ref = ts;
	}
	else
	{
		ts = HLS_TL_NO_TS;
	}

	if (packet->duration > 0)
	{
		duration = hlsRescale(stream, packet->duration);
	}

	/* the wrap offset of the demuxer is known for transport stream time only */
	if (hlsTsTime(cAVIdx, stream))
	{
		route->wrap_bits = 33;
	}

	/* sound can start with any packet, video with a key frame only */
	verdict = hls_timeline_packet(timeline, route->kind, (int)cAVIdx, packet->stream_index,
		ts != HLS_TL_NO_TS ? ts + hlsInputShift(cAVIdx) : ts, duration, route->wrap_bits,
		route->kind == HLS_TL_AUDIO || (packet->flags & AV_PKT_FLAG_KEY) != 0, &res);
	if (hls_ad_debug_enabled())
	{
		hlsLogRoute(route->kind, cAVIdx, stream, verdict, &res);
	}

	if (res.events & (HLS_TL_EV_HANDOVER | HLS_TL_EV_OPENED | HLS_TL_EV_FOLLOWED | HLS_TL_EV_SKIP))
	{
		/* the timestamps started over, or another stream carries the
		 * programme on */
		route->evidence = 1;
	}

	if (!hlsEpochSet[cAVIdx] && res.in != HLS_TL_NO_TS)
	{
		hlsEpoch[cAVIdx] = res.in - ts;
		hlsEpochSet[cAVIdx] = 1;
	}

	/* the stream may take over with a packet that is itself left out */
	if ((res.events & HLS_TL_EV_HANDOVER) && stream != track->stream)
	{
		hlsHandOver(context, track, stream, route->kind, encoding, packet);
	}

	if (verdict != HLS_TL_WRITE)
	{
		/* another track of the same kind, not a packet that was left out */
		route->stray = verdict == HLS_TL_IGNORE;
		return;
	}

	route->write = 1;
	route->delta = res.out - route->ref - hlsEpoch[cAVIdx];
}

/* search for metatdata in context and stream
 * and map it to our metadata.
 */

static char *searchMeta(void *metadata, char *ourTag)
{
#if LIBAVCODEC_VERSION_MAJOR < 54
	AVMetadataTag *tag = NULL;
#else
	AVDictionaryEntry *tag = NULL;
#endif
	int i = 0;

	while (metadata_map[i] != NULL)
	{
		if (strcmp(ourTag, metadata_map[i]) == 0)
		{
#if LIBAVCODEC_VERSION_MAJOR < 54
			while ((tag = av_metadata_get(metadata, "", tag, AV_METADATA_IGNORE_SUFFIX)))
#else
			while ((tag = av_dict_get(metadata, "", tag, AV_DICT_IGNORE_SUFFIX)))
#endif
			{
				if (strcmp(tag->key, metadata_map[ i + 1 ]) == 0)
				{
					return tag->value;
				}
			}
		}
		i++;
	}

	return NULL;
}

/* **************************** */
/* Worker Thread                */
/* **************************** */

/* A stream whose codec is not known yet (codec_id NONE, e.g. a private
 * MPEG-TS stream_type 0x80-0xFF) is left open by update_tracks: the
 * MPEG-TS demuxer skips a discarded stream before it asks for probing, so
 * discarding it at once kept FFmpeg from ever finding the codec. FFmpeg
 * returns no packet of a stream while it probes it; a packet that still
 * comes with codec_id NONE means the probing found nothing: the stream is
 * discarded now (1, the packet is to be dropped). */
static int unprobed_stream_ended(AVStream *stream)
{
	enum AVMediaType type = get_codecpar(stream)->codec_type;
	if (stream->discard == AVDISCARD_ALL ||
		get_codecpar(stream)->codec_id != AV_CODEC_ID_NONE ||
		type == AVMEDIA_TYPE_AUDIO || type == AVMEDIA_TYPE_VIDEO ||
		type == AVMEDIA_TYPE_SUBTITLE)
		return 0;
	stream->discard = AVDISCARD_ALL;
	ffmpeg_printf(10, "stream %d: codec not found by probing, discarded\n", stream->index);
	return 1;
}

/* MPEG-TS stream_type 0x11 is AAC in LATM. FFmpeg leaves its codec to
 * probing; with the short analysis of a live stream the probe can end only
 * at the final flush of avformat_find_stream_info(), and the probed codec
 * is overwritten by the codec context that was not updated (codec none,
 * type unknown). The track was not added: no sound when it is the main
 * audio (DVB-T2 via Tvheadend). Such a track is set to AAC LATM. */
static void mpegts_latm_codec_fix(AVFormatContext *avContext)
{
	uint32_t i;
	if (!avContext || !avContext->iformat || strcmp(avContext->iformat->name, "mpegts"))
		return;
	for (i = 0; i < avContext->nb_streams; i++)
	{
		AVStream *stream = avContext->streams[i];
		AVCodecParameters *par = get_codecpar(stream);
		if (par->codec_id == AV_CODEC_ID_NONE && par->codec_tag == 0x11 &&
			(par->codec_type == AVMEDIA_TYPE_UNKNOWN || par->codec_type == AVMEDIA_TYPE_DATA ||
				par->codec_type == AVMEDIA_TYPE_AUDIO))
		{
			par->codec_type = AVMEDIA_TYPE_AUDIO;
			par->codec_id = AV_CODEC_ID_AAC_LATM;
			ffmpeg_printf(1, "stream %d (pid 0x%x): MPEG-TS type 0x11 without codec after the probe, set to AAC LATM\n",
				stream->index, stream->id);
		}
	}
}

/* Some muxers stamp AAC (and DTS) frames from a coarse clock (1 ms in mkv,
 * some HLS/TS), so the PES PTS jitter around the real sample position
 * (e.g. a +-15 ms sawtooth). Broadcom decoders do their timing per PES and
 * answer such jumps with gaps or drops: an audible periodic stutter. The PTS
 * of these frames are generated from the number of samples written instead,
 * the stream PTS only (re)synchronizes when it is more than 200 ms off
 * (a DASH remux can leave it 80 ms off the sample count). */
#define AUDIO_PTS_DEJITTER_MS 200

typedef struct
{
	int64_t  anchorPts;  // 90 kHz, INVALID_PTS_VALUE - not synchronized
	int64_t  samples;    // samples written since anchorPts
	int32_t  sampleRate;
	int32_t  trackId;
	uint32_t avIdx;
} AudioPtsDejitter_t;

static void audio_pts_dejitter_reset(AudioPtsDejitter_t *s)
{
	s->anchorPts  = INVALID_PTS_VALUE;
	s->samples    = 0;
	s->sampleRate = 0;
	s->trackId    = -1;
	s->avIdx      = 0;
}

/* FFmpeg before 6.1 names the profiles FF_PROFILE_* only */
#ifndef AV_PROFILE_AAC_LD
#define AV_PROFILE_AAC_LD FF_PROFILE_AAC_LD
#endif
#ifndef AV_PROFILE_AAC_ELD
#define AV_PROFILE_AAC_ELD FF_PROFILE_AAC_ELD
#endif

static int32_t audio_frame_samples(const AVPacket *packet, AVStream *stream, int32_t *sampleRate)
{
	static const int32_t adtsSampleRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
	const uint8_t *d = packet->data;

	if (d && packet->size >= 7 && 0xFF == d[0] && 0xF0 == (d[1] & 0xF6))
	{
		uint32_t sfi = (d[2] >> 2) & 0x0F;
		if (sfi < sizeof(adtsSampleRates) / sizeof(adtsSampleRates[0]))
		{
			*sampleRate = adtsSampleRates[sfi];
			return ((d[6] & 0x03) + 1) * 1024;
		}
		return 0;
	}

	if (get_codecpar(stream)->codec_id == AV_CODEC_ID_DTS)
	{
		/* Core frame: NBLKS (7 bits) after the sync word, 32 samples per
		 * block, at the core rate SFREQ. The rate of the stream is the one
		 * of the decoder output: 96 kHz for DTS 96/24 and DTS-HD over a
		 * 48 kHz core, whose frames still have the samples of the core. */
		static const int32_t dtsCoreSampleRates[16] = {0, 8000, 16000, 32000, 0, 0, 11025, 22050,
		                                               44100, 0, 0, 12000, 24000, 48000, 96000, 192000};
		int32_t blocks = -1;
		uint32_t sfreq = 0;

		if (d && packet->size >= 10 && d[0] == 0x7F && d[1] == 0xFE && d[2] == 0x80 && d[3] == 0x01)
		{
			blocks = ((d[4] & 1) << 6) | (d[5] >> 2);
			sfreq = (d[8] >> 2) & 0x0F;
		}
		else if (d && packet->size >= 10 && d[0] == 0xFE && d[1] == 0x7F && d[2] == 0x01 && d[3] == 0x80)
		{
			blocks = ((d[5] & 1) << 6) | (d[4] >> 2);
			sfreq = (d[9] >> 2) & 0x0F;
		}

		if (blocks >= 0)
		{
			*sampleRate = dtsCoreSampleRates[sfreq];
			return *sampleRate > 0 ? (blocks + 1) * 32 : 0;
		}

		*sampleRate = get_codecpar(stream)->sample_rate;
		return *sampleRate > 0 && get_codecpar(stream)->frame_size > 0 ? get_codecpar(stream)->frame_size : 0;
	}

	*sampleRate = get_codecpar(stream)->sample_rate;
	if (*sampleRate <= 0)
		return 0;

	if (get_codecpar(stream)->frame_size > 0)
		return get_codecpar(stream)->frame_size;

	if (packet->duration > 0)
	{
		int32_t samples = (int32_t)av_rescale_q(packet->duration, stream->time_base, (AVRational){1, *sampleRate});
		int32_t profile = get_codecpar(stream)->profile;

		/* a coarse container clock (1 ms in mkv) gives 2016 instead of 2048
		 * samples: AAC frames are 1024 samples, 2048 with SBR */
		if (profile != AV_PROFILE_AAC_LD && profile != AV_PROFILE_AAC_ELD && samples >= 512)
		{
			int32_t snapped = ((samples + 512) / 1024) * 1024;
			if (FFABS(snapped - samples) * 20 <= snapped)
				return snapped;
		}
		return samples;
	}

	return 0;
}

static int64_t audio_pts_dejitter(AudioPtsDejitter_t *s, const AVPacket *packet, AVStream *stream, int32_t trackId, uint32_t avIdx, int64_t pts)
{
	int32_t sampleRate = 0;
	int32_t frameSamples = 0;

	if (pts == INVALID_PTS_VALUE ||
		(frameSamples = audio_frame_samples(packet, stream, &sampleRate)) <= 0)
	{
		audio_pts_dejitter_reset(s);
		return pts;
	}

	if (s->anchorPts != INVALID_PTS_VALUE && s->sampleRate == sampleRate &&
		s->trackId == trackId && s->avIdx == avIdx)
	{
		int64_t expected = (s->anchorPts + av_rescale(s->samples, 90000, sampleRate)) & 0x1FFFFFFFFLL;
		/* difference with 33-bit PTS wrap-around handling */
		int64_t diff = ((pts - expected + 0x100000000LL) & 0x1FFFFFFFFLL) - 0x100000000LL;

		if (FFABS(diff) <= (int64_t)AUDIO_PTS_DEJITTER_MS * 90)
		{
			s->samples += frameSamples;
			return expected;
		}

		ffmpeg_printf(10, "audio PTS resync, diff %" PRId64 " ms\n", diff / 90);
	}

	s->anchorPts  = pts;
	s->samples    = frameSamples;
	s->sampleRate = sampleRate;
	s->trackId    = trackId;
	s->avIdx      = avIdx;
	return pts;
}

static void FFMPEGThread(Context_t *context)
{
	char threadname[17];
	strncpy(threadname, __func__, sizeof(threadname));
	threadname[16] = 0;
	prctl(PR_SET_NAME, (unsigned long)&threadname);
	AVPacket packet;

	int64_t currentVideoPts = -1;
	int64_t currentAudioPts = -1;

	/* lastVideoDts and lastAudioDts
	 * used in isTSLiveMode
	 */
	int64_t lastVideoDts = -1;
	int64_t lastAudioDts = -1;

	int64_t multiContextLastPts[IPTV_AV_CONTEXT_MAX_NUM] = {INVALID_PTS_VALUE, INVALID_PTS_VALUE};

	int64_t showtime = 0;
	int64_t bofcount = 0;
	AudioVideoOut_t avOut;

	g_context = context;

	AudioPtsDejitter_t audioPtsDejitter;
	audio_pts_dejitter_reset(&audioPtsDejitter);
	SwrContext *swr = NULL;
	/* input format the resampler was set up for */
	int32_t swr_in_channels = 0;
	int32_t swr_in_rate = 0;
	int32_t swr_in_format = -1;
	/* the resampler has got a timestamp to count on from */
	int32_t swr_has_pts = 0;
	/* timestamp of the last packet the audio decoder has taken */
	int64_t decoder_pkt_pts = AV_NOPTS_VALUE;
	/* the PCM writer has to renew its header with the next frame it gets */
	int32_t renew_pcm_header = 0;
	AVFrame *decoded_frame = NULL;
	int32_t out_sample_rate = 44100;
	int32_t out_channels = 2;
	uint64_t out_channel_layout = AV_CH_LAYOUT_STEREO;
	/* logged once: the first PCM packet before it is decoded in this
	   playback, and a resampler that cannot be set up until the next
	   restart of the resampler (after a seek or a decoder error) */
	int32_t pcm_first_logged = 0;
	int32_t swr_error_logged = 0;
	uint32_t cAVIdx = 0;
	void *stamp = 0;
	HlsAdDebugState_t hls_ad_debug;
	HlsTimeline_t *hlsTimeline = NULL;
	uint32_t aac_packet_log_count[IPTV_AV_CONTEXT_MAX_NUM] = {0};
	memset(&hls_ad_debug, 0, sizeof(hls_ad_debug));

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
#ifdef __sh__
	Mpeg4P2Context *mpeg4p2_context = NULL;
#else
	Mpeg4P2Context *mpeg4p2_context = mpeg4p2_context_open();
#endif
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
	Flv2Mpeg4Context flv2mpeg4_context;
	memset(&flv2mpeg4_context, 0, sizeof(Flv2Mpeg4Context));
#endif
	ffmpeg_printf(10, "\n");

	while (context->playback->isCreationPhase)
	{
		ffmpeg_printf(10, "Thread waiting for end of init phase...\n");
		usleep(1000);
	}
	ffmpeg_printf(10, "Running!\n");
	hls_ad_debug_init(&hls_ad_debug, context);

	uint32_t hlsIdx = 0;
	/* the track setup of other threads reads this with the mutex held */
	getMutex(__FILE__, __FUNCTION__, __LINE__);
	hlsByType = hlsFedByType();
	releaseMutex(__FILE__, __FUNCTION__, __LINE__);
	if (hlsByType)
	{
		hlsTimeline = hls_timeline_new();
	}
	for (hlsIdx = 0; hlsTimeline && hlsIdx < IPTV_AV_CONTEXT_MAX_NUM; hlsIdx += 1)
	{
		hls_timeline_set_initial(hlsTimeline, (int)hlsIdx, (int)hlsInitialStreams[hlsIdx]);
	}
	hlsActive = 0;
	hlsEpochSet[0] = 0;
	hlsEpochSet[1] = 0;
	hlsLateAudioFailed = NULL;
	if (hlsTimeline && hls_ad_debug_enabled())
	{
		hls_ad_debug_log("[hls-ad-debug] transport stream segments, initial streams ctx0=%u ctx1=%u\n",
			hlsInitialStreams[0], avContextTab[1] ? hlsInitialStreams[1] : 0);
	}

	uint32_t bufferSize = 0;
	context->output->Command(context, OUTPUT_GET_BUFFER_SIZE, &bufferSize);
	ffmpeg_printf(10, "bufferSize [%u]\n", bufferSize);

	int8_t isWaitingForFinish = 0;

	while (context && context->playback && context->playback->isPlaying)
	{
		/* When user press PAUSE we call pause on AUDIO and VIDEO decoders,
		 * we will not wait here because we can still fill
		 * DVB drivers buffers at PAUSE time
		 *
		 */
#ifdef __sh__
		/* ST DVB drivers skip data if they are written during pause
		 * so, we must wait here if there is not buffering queue
		 */
		if (bufferSize == 0 && context->playback->isPaused)
		{
			ffmpeg_printf(20, "paused\n");
			reset_finish_timeout();
			usleep(10000);
			continue;
		}
#endif

		if (context->playback->isSeeking)
		{
			ffmpeg_printf(10, "seeking\n");
			reset_finish_timeout();
			usleep(10000);
			continue;
		}

		getMutex(__FILE__, __FUNCTION__, __LINE__);

		if (!context->playback || !context->playback->isPlaying)
		{
			releaseMutex(__FILE__, __FUNCTION__, __LINE__);
			if (!isWaitingForFinish)
			{
				reset_finish_timeout();
			}
			continue;
		}

		if (context->playback->BackWard && av_gettime() >= showtime)
		{
			context->output->Command(context, OUTPUT_CLEAR, "video");

			if (bofcount == 1)
			{
				showtime = av_gettime();
				usleep(100000);
				continue;
			}

			if (avContextTab[0]->iformat->flags & AVFMT_TS_DISCONT)
			{
				off_t pos = avio_tell(avContextTab[0]->pb);

				if (pos > 0)
				{
					float br;
					if (avContextTab[0]->bit_rate)
						br = avContextTab[0]->bit_rate / 8.0;
					else
						br = 180000.0;
					seek_target_bytes = (double)pos + (double)context->playback->Speed * 8.0 * br;
					if (seek_target_bytes < 0)
						seek_target_bytes = 1;
					do_seek_target_bytes = 1;
				}
			}
			else
			{
				int64_t currPts = -1;
				context->playback->Command(context, PLAYBACK_PTS, &currPts);
				int64_t target = ((double)currPts / 90000.0 + context->playback->Speed) * AV_TIME_BASE;
				if (target < 0)
					target = AV_TIME_BASE;
				request_seek_seconds(target);
			}
			showtime = av_gettime() + 300000;   //jump back every 300ms
		}
		else
		{
			bofcount = 0;
		}

		if (do_seek_target_seconds || do_seek_target_bytes)
		{
			int res = -1;
			int seeked = 0;
			pthread_mutex_lock(&seekMutex);
			int8_t seekSeconds = do_seek_target_seconds;
			int64_t target = seek_target_seconds;
			uint32_t requests = seekRequests;
			pthread_mutex_unlock(&seekMutex);
			isWaitingForFinish = 0;
			if (seekSeconds)
			{
				ffmpeg_printf(10, "seek_target_seconds[%" PRId64 "]\n", target);
				uint32_t i = 0;
				for (; i < IPTV_AV_CONTEXT_MAX_NUM; i += 1)
				{
					multiContextLastPts[i] = INVALID_PTS_VALUE;
					if (NULL != avContextTab[i])
					{
						if (i == 1)
						{
							prev_seek_time_sec = target;
						}
						if (avContextTab[i]->start_time != AV_NOPTS_VALUE)
						{
							target += avContextTab[i]->start_time;
						}
						res = avformat_seek_file(avContextTab[i], -1, INT64_MIN, target, INT64_MAX, 0);
						if (res >= 0)
						{
							seeked = 1;
						}
						if (res < 0 && context->playback->BackWard)
							bofcount = 1;
					}
					else
					{
						break;
					}
				}
				reset_finish_timeout();
			}
			else
			{
				if (container_ffmpeg_seek_bytes(seek_target_bytes) == cERR_CONTAINER_FFMPEG_NO_ERROR)
				{
					seeked = 1;
				}
			}
			/* a seek asked for while this one was carried out stays set */
			pthread_mutex_lock(&seekMutex);
			int8_t again = seekRequests != requests;
			__atomic_store_n(&do_seek_target_seconds, again, __ATOMIC_SEQ_CST);
			__atomic_store_n(&do_seek_target_bytes, 0, __ATOMIC_SEQ_CST);
			pthread_mutex_unlock(&seekMutex);

			restart_audio_resampling = 1;
			audio_pts_dejitter_reset(&audioPtsDejitter);
			currentVideoPts = -1;
			currentAudioPts = -1;
			latestPts = 0;
			seek_target_flag = 0;
			if (seeked)
			{
				/* the input goes on at another place: no time before it counts */
				hls_timeline_reset(hlsTimeline);
				hlsEpochSet[0] = 0;
				hlsEpochSet[1] = 0;
			}

			// flush streams
			uint32_t i = 0;
			for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i += 1)
			{
				if (NULL != avContextTab[i])
				{
					if (i != 1)
					{
						wrapped_avcodec_flush_buffers(i);
					}
				}
				else
				{
					break;
				}
			}
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
			mpeg4p2_context_reset(mpeg4p2_context);
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
			flv2mpeg4_context_reset(&flv2mpeg4_context);
#endif
			if (again)
			{
				/* nothing is read at the place this seek went to: the
				 * seek asked for meanwhile comes first */
				ffmpeg_printf(10, "seek asked for meanwhile: carried out next\n");
				releaseMutex(__FILE__, __FUNCTION__, __LINE__);
				continue;
			}
		}

		int ffmpegStatus = 0;
		if (!isWaitingForFinish)
		{
			if (NULL != avContextTab[1])
			{
				if (prev_seek_time_sec >= 0)
				{
					if (multiContextLastPts[0] != INVALID_PTS_VALUE)
					{
						int64_t target = av_rescale(multiContextLastPts[0], AV_TIME_BASE, 90000);
						avformat_seek_file(avContextTab[1], -1, INT64_MIN, target, INT64_MAX, 0);
						prev_seek_time_sec = -1;
						wrapped_avcodec_flush_buffers(1);
						cAVIdx = 1;
					}
					else
					{
						cAVIdx = 0;
					}
				}
				else
				{
					if (multiContextLastPts[0] != INVALID_PTS_VALUE && multiContextLastPts[1] != INVALID_PTS_VALUE)
					{
						cAVIdx = multiContextLastPts[0] < multiContextLastPts[1] ? 0 : 1;
					}
					else
					{
						cAVIdx = !cAVIdx;
					}
				}
			}
			else
			{
				cAVIdx = 0;
			}
		}

		if (bufferSize > 0)
		{
			LinuxDvbBuffSetStamp(stamp);
		}

		if (!isWaitingForFinish)
		{
			void *readStamp = context->playback->stamp;
			g_checkStamp = bufferSize == 0;
			g_readStamp = readStamp;
			releaseMutex(__FILE__, __FUNCTION__, __LINE__);
			readStallStartMs = read_stall_now_ms();
			readStallActiveMs = readStallLimitMs[cAVIdx];
			ffmpegStatus = av_read_frame(avContextTab[cAVIdx], &packet);
			if (ffmpegStatus < 0 && readStallActiveMs &&
				read_stall_now_ms() - readStallStartMs > readStallActiveMs)
			{
				hal_info("[container_ffmpeg] no packet for more than %u s, read ended (%d)\n", readStallActiveMs / 1000, ffmpegStatus);
			}
			readStallActiveMs = 0;
			int32_t undecryptable = ffmpegStatus == 0 && cdmTab[cAVIdx] != NULL &&
				container_drm_cdm_decrypt(cdmTab[cAVIdx], &packet) < 0;
			getMutex(__FILE__, __FUNCTION__, __LINE__);
			if (undecryptable)
			{
				wrapped_packet_unref(&packet);
				releaseMutex(__FILE__, __FUNCTION__, __LINE__);
				continue;
			}
			/* a jump the packet predates: one made while reading
			 * (PlaybackSeek, a new stamp), or a seek asked for and not
			 * carried out yet, also one asked for before the read, such
			 * as while the decoders were flushed for the last seek. The
			 * packet is from the position before it; written after the
			 * output's clear, it was the first packet there, audio or
			 * video (unbuffered output, which has no stamp check of its
			 * own) */
			if (ffmpegStatus == 0 && (context->playback->isSeeking || readStamp != context->playback->stamp ||
				__atomic_load_n(&do_seek_target_seconds, __ATOMIC_SEQ_CST) ||
				__atomic_load_n(&do_seek_target_bytes, __ATOMIC_SEQ_CST)))
			{
				wrapped_packet_unref(&packet);
				releaseMutex(__FILE__, __FUNCTION__, __LINE__);
				continue;
			}
		}

		if (!isWaitingForFinish && ffmpegStatus == 0 &&
			unprobed_stream_ended(avContextTab[cAVIdx]->streams[packet.stream_index]))
		{
			/* a stream left open for probing whose codec was not found */
			wrapped_packet_unref(&packet);
			releaseMutex(__FILE__, __FUNCTION__, __LINE__);
			continue;
		}

		if (!isWaitingForFinish && (ffmpegStatus == 0))
		{
			int64_t pts            = 0;
			int64_t dts            = 0;
			Track_t *videoTrack    = NULL;
			Track_t *audioTrack    = NULL;
			Track_t *subtitleTrack = NULL;

			context->playback->readCount += packet.size;

			AVStream *packetStream = avContextTab[cAVIdx]->streams[packet.stream_index];
			int32_t pid = stream_track_id(cAVIdx, avContextTab[cAVIdx], packetStream);
			HlsRoute_t hlsRoute;

			hlsRoutePacket(context, hlsTimeline, cAVIdx, &packet, &hlsRoute);
			if (hlsRoute.active && !hlsActive)
			{
				if (hlsRoute.evidence)
				{
					hlsActive = 1;
					if (hls_ad_debug_enabled())
					{
						hls_ad_debug_log("[hls-ad-debug] discontinuity ctx=%d stream=%d: feeding by stream type from here on\n",
							(int)cAVIdx, packet.stream_index);
					}
				}
				else
				{
					/* nothing has shown a discontinuity yet: the packet goes
					 * the way it went without the timeline */
					memset(&hlsRoute, 0, sizeof(hlsRoute));
				}
			}

			if (!hlsRoute.active)
			{
				multiContextLastPts[cAVIdx] = calcPts(cAVIdx, packetStream, packet.pts);
			}
			else if (hlsRoute.write)
			{
				if (!hlsRoutedTime(&hlsRoute, cAVIdx, packetStream, packet.pts, &multiContextLastPts[cAVIdx]))
				{
					multiContextLastPts[cAVIdx] = INVALID_PTS_VALUE;
				}
			}
			else if (hlsRoute.stray)
			{
				multiContextLastPts[cAVIdx] = calcStrayPts(hlsTimeline, cAVIdx, packetStream, packet.pts);
			}
			/* else the remainder of a replaced stream: its time is that of
			 * a section already left and says nothing about the context */
			ffmpeg_printf(200, "Ctx %d PTS: %"PRId64" PTS[1] %"PRId64"\n", cAVIdx, multiContextLastPts[cAVIdx], multiContextLastPts[1]);

			reset_finish_timeout();

			if (hlsRoute.write || packetStream->discard != AVDISCARD_ALL)
			{
				if (context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack) < 0)
				{
					ffmpeg_err("error getting video track\n");
				}

				if (context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack) < 0)
				{
					ffmpeg_err("error getting audio track\n");
				}

				if (context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &subtitleTrack) < 0)
				{
					ffmpeg_err("error getting subtitle track\n");
				}
			}
			else
			{
				ffmpeg_printf(1, "SKIP DISCARDED PACKET packed_size[%d] stream_index[%d] pid[%d]\n", packet.size, (int)packet.stream_index, pid);
			}

			ffmpeg_printf(200, "packet.size %d - index %d\n", packet.size, pid);

			if (videoTrack && (hlsRoute.active ? (hlsRoute.write && hlsRoute.kind == HLS_TL_VIDEO) : ((videoTrack->AVIdx == (int)cAVIdx) && (videoTrack->Id == pid))))
			{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
				AVCodecContext *codec_context = videoTrack->avCodecCtx;
				if (codec_context && codec_context->codec_id == AV_CODEC_ID_MPEG4 && NULL != mpeg4p2_context)
				{
					mpeg4p2_write_packet(context, mpeg4p2_context, videoTrack, cAVIdx, &currentVideoPts, &latestPts, &packet);
					update_max_injected_pts(latestPts);
				}
				else
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
					if (get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index])->codec_id == AV_CODEC_ID_FLV1 && memcmp(videoTrack->Encoding, "V_MPEG4", 7) == 0)
					{
						flv2mpeg4_write_packet(context, &flv2mpeg4_context, videoTrack, cAVIdx, &currentVideoPts, &latestPts, &packet);
						update_max_injected_pts(latestPts);
					}
					else
#endif
					{
						bool skipPacket = false;
						currentVideoPts = videoTrack->pts = pts = calcRoutedPts(&hlsRoute, cAVIdx, videoTrack->stream, packet.pts);
						videoTrack->dts = dts = calcRoutedPts(&hlsRoute, cAVIdx, videoTrack->stream, packet.dts);
						if (hls_ad_debug.enabled)
						{
							__typeof__(get_codecpar(videoTrack->stream)) videoPar = videoTrack->stream ? get_codecpar(videoTrack->stream) : NULL;
							hls_ad_debug_packet(&hls_ad_debug, "video", cAVIdx, pid, packet.stream_index, pts, dts,
								hls_ad_debug_duration_pts(videoTrack->stream, packet.duration),
								videoPar ? (int)videoPar->codec_id : -1,
								0, 0, videoTrack->width, videoTrack->height);
						}

						if ((currentVideoPts != INVALID_PTS_VALUE) && (currentVideoPts > latestPts))
						{
							latestPts = currentVideoPts;
							update_max_injected_pts(latestPts);
						}

						if (context->playback->isTSLiveMode)
						{
							if (dts != INVALID_PTS_VALUE)
							{
								if (dts > lastVideoDts)
								{
									lastVideoDts = dts;
								}
								else
								{
									// skip already injected VIDEO packet
									ffmpeg_printf(200, "skip already injected VIDEO packet\n");
									skipPacket = true;
								}
							}
							else
							{
								// skip VIDEO packet with unknown DTS
								ffmpeg_printf(200, "skip VIDEO packet with unknown DTS\n");
								skipPacket = true;
							}
						}

						if (skipPacket)
						{
							wrapped_packet_unref(&packet);
							releaseMutex(__FILE__, __FUNCTION__, __LINE__);
							continue;
						}

						ffmpeg_printf(200, "VideoTrack index = %d %" PRId64 "\n", pid, currentVideoPts);

						/* A demuxer can replace the codec parameters of a stream while it
						 * is read (an HLS subdemuxer reopened at a discontinuity copies the
						 * new ones into the same stream), which frees the extradata the
						 * track still points to. Take extradata, its size and the picture
						 * size from the stream of this packet whenever they differ. */
						{
							__typeof__(get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index])) vpar = get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index]);
							if (vpar->extradata != videoTrack->extraData || vpar->extradata_size != videoTrack->extraSize ||
								(vpar->width > 0 && (vpar->width != videoTrack->width || vpar->height != videoTrack->height)))
							{
								printf("[eplayer3] video codec parameters changed: %dx%d -> %dx%d, extradata %d -> %d bytes\n",
									videoTrack->width, videoTrack->height, vpar->width, vpar->height,
									videoTrack->extraSize, vpar->extradata_size);
								videoTrack->extraData = vpar->extradata;
								videoTrack->extraSize = vpar->extradata_size;
								if (vpar->width > 0)
								{
									videoTrack->width  = vpar->width;
									videoTrack->height = vpar->height;
								}
							}
						}

						avOut.data       = packet.data;
						avOut.len        = packet.size;
						avOut.pts        = pts;
						avOut.dts        = dts;
						avOut.extradata  = videoTrack->extraData;
						avOut.extralen   = videoTrack->extraSize;
						avOut.frameRate  = videoTrack->frame_rate;
						avOut.timeScale  = videoTrack->TimeScale;
						avOut.width      = videoTrack->width;
						avOut.height     = videoTrack->height;
						avOut.type       = "video";
						avOut.infoFlags  = 0;

						if (avContextTab[cAVIdx]->iformat->flags & AVFMT_TS_DISCONT)
						{
							avOut.infoFlags = 1; // TS container
						}

						if (Write(context->output->video->Write, context, &avOut, pts) < 0)
						{
							ffmpeg_err("writing data to video device failed\n");
						}
					}
			}
			else if (audioTrack && (hlsRoute.active ? (hlsRoute.write && hlsRoute.kind == HLS_TL_AUDIO) : ((audioTrack->AVIdx == (int)cAVIdx) && (audioTrack->Id == pid))))
			{
				uint8_t skipPacket = 0;
				currentAudioPts = audioTrack->pts = pts = calcRoutedPts(&hlsRoute, cAVIdx, audioTrack->stream, packet.pts);
				dts = calcRoutedPts(&hlsRoute, cAVIdx, audioTrack->stream, packet.dts);
				if (hls_ad_debug.enabled)
				{
					__typeof__(get_codecpar(audioTrack->stream)) audioPar = audioTrack->stream ? get_codecpar(audioTrack->stream) : NULL;
					int audioChannels = 0;
					if (audioPar)
					{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
						audioChannels = audioPar->ch_layout.nb_channels;
#else
						audioChannels = audioPar->channels;
#endif
					}
					hls_ad_debug_packet(&hls_ad_debug, "audio", cAVIdx, pid, packet.stream_index, pts, dts,
						hls_ad_debug_duration_pts(audioTrack->stream, packet.duration),
						audioPar ? (int)audioPar->codec_id : -1,
						audioPar ? audioPar->sample_rate : 0,
						audioChannels, 0, 0);
				}

				if ((currentAudioPts != INVALID_PTS_VALUE) && (currentAudioPts > latestPts) && (!videoTrack))
				{
					latestPts = currentAudioPts;
					update_max_injected_pts(latestPts);
				}

				if (context->playback->isTSLiveMode)
				{
					if (dts != INVALID_PTS_VALUE)
					{
						if (dts > lastAudioDts)
						{
							lastAudioDts = dts;
						}
						else
						{
							// skip already injected AUDIO packet
							ffmpeg_printf(200, "skip already injected AUDIO packet\n");
							skipPacket = 1;
						}
					}
					else
					{
						// skip AUDIO packet with unknown PTS
						ffmpeg_printf(200, "skip AUDIO packet with unknown PTS\n");
						skipPacket = 1;
					}
				}

				if (skipPacket)
				{
					wrapped_packet_unref(&packet);
					releaseMutex(__FILE__, __FUNCTION__, __LINE__);
					continue;
				}

				if (audioTrack->inject_raw_pcm != 1 && audioTrack->inject_as_pcm != 1 &&
					(get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_AAC ||
					 get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_AAC_LATM ||
					 get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_DTS))
				{
					pts = audio_pts_dejitter(&audioPtsDejitter, &packet, audioTrack->stream, audioTrack->Id, cAVIdx, pts);
				}

				pcmPrivateData_t pcmExtradata;
				memset(&pcmExtradata, 0, sizeof(pcmExtradata));
				pcmExtradata.bResampling = restart_audio_resampling;

				__typeof__(get_codecpar(audioTrack->stream)) par = audioTrack->stream ? get_codecpar(audioTrack->stream) : NULL;
				if (par)
				{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
					pcmExtradata.channels              = par->ch_layout.nb_channels;
#else
					pcmExtradata.channels              = par->channels;
#endif
					pcmExtradata.bits_per_coded_sample = par->bits_per_coded_sample;
					pcmExtradata.sample_rate           = par->sample_rate;
					pcmExtradata.bit_rate              = par->bit_rate;
					pcmExtradata.block_align           = par->block_align;
					pcmExtradata.frame_size            = par->frame_size;
					pcmExtradata.codec_id              = par->codec_id;
					pcmExtradata.private_data          = par->extradata;
					pcmExtradata.private_size          = par->extradata_size;
				}
				if (aac_debug_enabled() && par && par->codec_id == AV_CODEC_ID_AAC && cAVIdx < IPTV_AV_CONTEXT_MAX_NUM)
				{
					const char *iformat_name = (avContextTab[cAVIdx]->iformat && avContextTab[cAVIdx]->iformat->name) ? avContextTab[cAVIdx]->iformat->name : "";
					int is_hls = isHlsInput(avContextTab[cAVIdx]);
					int is_mpegts = strstr(iformat_name, "mpegts") != NULL;
					if ((is_hls || is_mpegts) && aac_packet_log_count[cAVIdx] < AAC_DEBUG_LOG_LIMIT)
					{
						const char *private_kind = "none";
						if (audioTrack->aacbuf && audioTrack->aacbuflen >= 4 && !strncmp((const char *)audioTrack->aacbuf, ADTS_MARKER, 4))
						{
							private_kind = "ADTS-marker";
						}
						else if (audioTrack->aacbuf)
						{
							private_kind = "ADTS-header";
						}
						ffmpeg_printf(1, "AAC packet ctx=%d stream=%d pid=%d iformat=%s hls=%d mpegts=%d len=%d has_adts=%d private=%s private_size=%u first=%02x %02x %02x %02x %02x %02x %02x %02x\n",
							(int)cAVIdx,
							packet.stream_index,
							pid,
							iformat_name,
							is_hls,
							is_mpegts,
							packet.size,
							HasADTSHeader(packet.data, packet.size),
							private_kind,
							audioTrack->aacbuflen,
							packet.size > 0 ? packet.data[0] : 0,
							packet.size > 1 ? packet.data[1] : 0,
							packet.size > 2 ? packet.data[2] : 0,
							packet.size > 3 ? packet.data[3] : 0,
							packet.size > 4 ? packet.data[4] : 0,
							packet.size > 5 ? packet.data[5] : 0,
							packet.size > 6 ? packet.data[6] : 0,
							packet.size > 7 ? packet.data[7] : 0);
						aac_packet_log_count[cAVIdx]++;
					}
				}

				/* sound alone that goes to the decoder undecoded (MP3, AAC,
				   AC3 ...): decoded once more, only for the PCM tap */
				if (eplayer3_pcm_tap && !videoTrack && !audioTrack->inject_raw_pcm && !audioTrack->inject_as_pcm &&
					!context->playback->BackWard)
					pcmAnalysisFeed(cAVIdx, audioTrack->stream, &packet);

				/* output decision: raw vs encoded pcm */
				ffmpeg_printf(200, "AudioTrack index = %d\n", pid);
				if (audioTrack->inject_raw_pcm == 1)
				{
					ffmpeg_printf(200, "write audio raw pcm\n");
					restart_audio_resampling = 0;

					avOut.data       = packet.data;
					avOut.len        = packet.size;
					avOut.pts        = pts;
					avOut.extradata  = (uint8_t *)&pcmExtradata;
					avOut.extralen   = sizeof(pcmExtradata);
					avOut.frameRate  = 0;
					avOut.timeScale  = 0;
					avOut.width      = 0;
					avOut.height     = 0;
					avOut.type       = "audio";

					if (Write(context->output->audio->Write, context, &avOut, pts) < 0)
					{
						ffmpeg_err("(raw pcm) writing data to audio device failed\n");
					}
				}
				else if (audioTrack->inject_as_pcm == 1 && audioTrack->avCodecCtx)
				{
					AVCodecContext *c = audioTrack->avCodecCtx;

					if (!pcm_first_logged)
					{
						pcm_first_logged = 1;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
						hal_info("[container_ffmpeg] first PCM packet (chlayout resampler): codec %s, %d channel(s), %d Hz, sample format %d\n",
							avcodec_get_name(c->codec_id), c->ch_layout.nb_channels, c->sample_rate, (int)c->sample_fmt);
#else
						hal_info("[container_ffmpeg] first PCM packet: codec %s, %d channel(s), %d Hz, sample format %d\n",
							avcodec_get_name(c->codec_id), c->channels, c->sample_rate, (int)c->sample_fmt);
#endif
					}

					if (restart_audio_resampling)
					{
						restart_audio_resampling = 0;
						renew_pcm_header = 1;
						decoder_pkt_pts = AV_NOPTS_VALUE;
						swr_error_logged = 0;
						if (swr)
						{
							swr_free(&swr);
							swr = NULL;
						}
						if (decoded_frame)
						{
							wrapped_frame_free(&decoded_frame);
							decoded_frame = NULL;
						}
					}
#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
					while (packet.size > 0 || (!packet.size && !packet.data))
#else
					while (packet.size > 0)
#endif
					{
						if (do_seek_target_seconds || do_seek_target_bytes)
						{
							break;
						}

						if (!decoded_frame)
						{
							decoded_frame = wrapped_frame_alloc();
							if (!decoded_frame)
							{
								ffmpeg_err("out of memory\n");
								exit(1);
							}
						}
						else
						{
							wrapped_frame_unref(decoded_frame);
						}
#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
						int ret = avcodec_send_packet(c, &packet);
						if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
						{
							restart_audio_resampling = 1;
							break;
						}

						if (ret >= 0)
						{
							packet.size = 0;
							decoder_pkt_pts = packet.pts;
						}

						ret = avcodec_receive_frame(c, decoded_frame);
						if (ret < 0)
						{
							/* EAGAIN, EOF, or a broken frame: only this frame is
							   lost, the decoder goes on with the next one, and a
							   packet it has refused is still to be sent */
							if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
								ffmpeg_printf(10, "avcodec_receive_frame: %d\n", ret);
							continue;
						}
#else
						int32_t got_frame = 0;
						int32_t len = avcodec_decode_audio4(c, decoded_frame, &got_frame, &packet);
						if (len < 0)
						{
							ffmpeg_err("avcodec_decode_audio4: %d\n", len);
							break;
						}

						packet.data += len;
						packet.size -= len;

						if (!got_frame)
						{
							continue;
						}
#endif

						int32_t e = 0;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
						const int32_t frame_channels = decoded_frame->ch_layout.nb_channels;
#else
						const int32_t frame_channels = decoded_frame->channels;
#endif
						/* the resampler is set up for the format of the first
						   frame: a stream that changes its channels or rate
						   (5.1 to stereo at a programme change) needs a new one */
						if (swr && (frame_channels != swr_in_channels || decoded_frame->sample_rate != swr_in_rate || decoded_frame->format != swr_in_format))
						{
							ffmpeg_printf(10, "audio format changed, new resampler\n");
							swr_free(&swr);
							swr = NULL;
							renew_pcm_header = 1;
						}
						if (!swr)
						{
							swr_in_channels = frame_channels;
							swr_in_rate = decoded_frame->sample_rate;
							swr_in_format = decoded_frame->format;
							swr_has_pts = 0;
							if (insert_pcm_as_lpcm)
							{
								out_sample_rate = 48000;
							}
							else
							{
								int32_t rates[] = { 48000, 96000, 192000, 44100, 88200, 176400, 0 };
								int32_t *rate = rates;
								int32_t in_rate = c->sample_rate;
								while (*rate && ((*rate / in_rate) * in_rate != *rate) && (in_rate / *rate) * *rate != in_rate)
								{
									rate++;
								}
								out_sample_rate = *rate ? *rate : 44100;
							}

							swr = swr_alloc();
							if (!swr)
							{
								ffmpeg_err("swr_alloc failed\n");
								break;
							}
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
							out_channels = c->ch_layout.nb_channels;

							/* a decoder may leave the order unspecified (e.g. G.711
							   from RTSP), which has no mask to hand the resampler */
							if (c->ch_layout.order != AV_CHANNEL_ORDER_NATIVE || c->ch_layout.u.mask == 0)
							{
								int32_t nb_channels = c->ch_layout.nb_channels;
								av_channel_layout_uninit(&c->ch_layout);
								av_channel_layout_default(&c->ch_layout, nb_channels);
							}

							out_channel_layout = c->ch_layout.u.mask;
#else
							out_channels = c->channels;

							if (c->channel_layout == 0)
							{
								c->channel_layout = av_get_default_channel_layout(c->channels);
							}

							out_channel_layout = c->channel_layout;
#endif
							uint8_t downmix = stereo_software_decoder && out_channels > 2 ? 1 : 0;
#ifdef __sh__
							// player2 won't play mono
							if (out_channel_layout == AV_CH_LAYOUT_MONO)
							{
								downmix = 1;
							}
#endif
							if (downmix)
							{
								out_channel_layout = AV_CH_LAYOUT_STEREO_DOWNMIX;
								out_channels = 2;
							}
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
							/* FFmpeg 7 dropped the in_/out_channel_layout masks; the
							   AVChannelLayout options exist since FFmpeg 5.1 */
							AVChannelLayout out_ch_layout = { 0 };
							/* a mask of 0 (a channel count without a default layout,
							   no downmix) makes no layout: the input's is kept then */
							e = av_channel_layout_from_mask(&out_ch_layout, out_channel_layout);
							if (e < 0)
								e = av_channel_layout_copy(&out_ch_layout, &c->ch_layout);
							if (e >= 0)
								e = av_opt_set_chlayout(swr, "in_chlayout",  &c->ch_layout,  0);
							if (e >= 0)
								e = av_opt_set_chlayout(swr, "out_chlayout", &out_ch_layout, 0);
							av_channel_layout_uninit(&out_ch_layout);
#else
							av_opt_set_int(swr, "in_channel_layout",    c->channel_layout,  0);
							av_opt_set_int(swr, "out_channel_layout",   out_channel_layout, 0);
#endif
							av_opt_set_int(swr, "in_sample_rate",       c->sample_rate,     0);
							av_opt_set_int(swr, "out_sample_rate",      out_sample_rate,    0);
							av_opt_set_int(swr, "in_sample_fmt",        c->sample_fmt,      0);
							av_opt_set_int(swr, "out_sample_fmt",       AV_SAMPLE_FMT_S16,  0);

							if (e >= 0)
								e = swr_init(swr);
							if (e < 0)
							{
								/* ffmpeg_err() is compiled out via FFMPEG_SILENT; say it once until the resampler restarts */
								if (!swr_error_logged)
								{
									swr_error_logged = 1;
									hal_info("[container_ffmpeg] resampler setup: %d (ocl=0x%llx isr=%d osr=%d isf=%d osf=%d), PCM audio dropped\n",
										e, (unsigned long long)out_channel_layout, c->sample_rate, out_sample_rate, (int)c->sample_fmt, (int)AV_SAMPLE_FMT_S16);
								}
								swr_free(&swr);
								swr = NULL;
								/* without a resampler there is nothing to convert this frame with */
								break;
							}
						}

						uint8_t *output[8] = {NULL};
						int32_t in_samples = decoded_frame->nb_samples;
						int32_t out_samples = av_rescale_rnd(swr_get_delay(swr, c->sample_rate) + in_samples, out_sample_rate, c->sample_rate, AV_ROUND_UP);
						e = av_samples_alloc(&output[0], NULL, out_channels, out_samples, AV_SAMPLE_FMT_S16, 1);
						if (e < 0)
						{
							ffmpeg_err("av_samples_alloc: %d\n", -e);
							continue;
						}
						int64_t best_effort_ts = wrapped_frame_get_best_effort_timestamp(decoded_frame);
						/* a decoder that makes several frames of one packet
						   (WMA Pro) can leave all of them without a timestamp:
						   a new resampler then starts from the packet's one */
						if (best_effort_ts == AV_NOPTS_VALUE && !swr_has_pts)
						{
							best_effort_ts = decoder_pkt_pts;
						}
						/* a missing timestamp goes to swr_next_pts() as INT64_MIN,
						   which counts on from the samples converted since the last
						   known one; rescaled it would be taken as a real time */
						int64_t next_in_pts = INT64_MIN;
						int64_t next_out_pts = AV_NOPTS_VALUE;
						if (best_effort_ts != AV_NOPTS_VALUE)
						{
							next_in_pts = av_rescale(best_effort_ts,
									((AVStream *) audioTrack->stream)->time_base.num * (int64_t)out_sample_rate * c->sample_rate,
									((AVStream *) audioTrack->stream)->time_base.den);
							swr_has_pts = 1;
						}
						if (swr_has_pts)
						{
							next_out_pts = av_rescale(swr_next_pts(swr, next_in_pts),
									((AVStream *) audioTrack->stream)->time_base.den,
									((AVStream *) audioTrack->stream)->time_base.num * (int64_t)out_sample_rate * c->sample_rate);
						}

						currentAudioPts = audioTrack->pts = pts = calcRoutedPts(&hlsRoute, cAVIdx, audioTrack->stream, next_out_pts);
						/* extended_data: data[] holds only 8 planes */
						out_samples = swr_convert(swr, &output[0], out_samples, (const uint8_t **) decoded_frame->extended_data, in_samples);

						/* resampled PCM: rebuild pcmExtradata from decode context */
						memset(&pcmExtradata, 0, sizeof(pcmExtradata));
						/* what the resampler puts out, which differs from the
						   source when it downmixes */
						pcmExtradata.channels              = out_channels;
						pcmExtradata.bits_per_coded_sample = 16;
						pcmExtradata.sample_rate           = out_sample_rate;
						/* sample format data is always in native-endian order */
#ifdef WORDS_BIGENDIAN
						pcmExtradata.codec_id              = AV_CODEC_ID_PCM_S16BE;
#else
						pcmExtradata.codec_id              = AV_CODEC_ID_PCM_S16LE;
#endif

						avOut.data       = output[0];
						avOut.len        = out_samples * sizeof(int16_t) * out_channels;

						avOut.pts        = pts;
						avOut.extradata  = (unsigned char *) &pcmExtradata;
						avOut.extralen   = sizeof(pcmExtradata);
						avOut.frameRate  = 0;
						avOut.timeScale  = 0;
						avOut.width      = 0;
						avOut.height     = 0;
						avOut.type       = "audio";

						/* the PCM writer renews its header and time base only on
						   bResampling: the packet that asked for it may have given
						   no frame, so keep the request until a frame is written */
						if (renew_pcm_header && !context->playback->BackWard)
						{
							renew_pcm_header = 0;
							pcmExtradata.bResampling = 1;
						}
						if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0)
						{
							ffmpeg_err("writing data to audio device failed\n");
						}
						av_freep(&output[0]);
					}
				}
				else if (audioTrack->have_aacheader == 1)
				{
					ffmpeg_printf(200, "write audio aac\n");
					ffmpeg_printf(200, "> %hhx %hhx %hhx %hhx %x %hhx %hhx\n", packet.data[0], packet.data[1], packet.data[2], packet.data[3], packet.data[4], packet.data[5], packet.data[6]);

					avOut.data       = packet.data;
					avOut.len        = packet.size;
					avOut.pts        = pts;
					avOut.extradata  = audioTrack->aacbuf;
					avOut.extralen   = audioTrack->aacbuflen;
					avOut.frameRate  = 0;
					avOut.timeScale  = 0;
					avOut.width      = 0;
					avOut.height     = 0;
					avOut.type       = "audio";

					if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0)
					{
						ffmpeg_err("(aac) writing data to audio device failed\n");
					}
				}
				else if (pcmExtradata.codec_id == AV_CODEC_ID_VORBIS || pcmExtradata.codec_id == AV_CODEC_ID_OPUS ||
					pcmExtradata.codec_id == AV_CODEC_ID_WMAV1 || pcmExtradata.codec_id == AV_CODEC_ID_WMAV2 ||
					pcmExtradata.codec_id == AV_CODEC_ID_WMAPRO || pcmExtradata.codec_id == AV_CODEC_ID_WMALOSSLESS)
				{
					avOut.data       = packet.data;
					avOut.len        = packet.size;
					avOut.pts        = pts;
					avOut.extradata  = (uint8_t *) &pcmExtradata;
					avOut.extralen   = sizeof(pcmExtradata);
					avOut.frameRate  = 0;
					avOut.timeScale  = 0;
					avOut.width      = 0;
					avOut.height     = 0;
					avOut.type       = "audio";

					if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0)
					{
						ffmpeg_err("writing data to audio device failed\n");
					}
				}
				else
				{
					avOut.data       = packet.data;
					avOut.len        = packet.size;
					avOut.pts        = pts;
					avOut.extradata  = pcmExtradata.private_data;
					avOut.extralen   = pcmExtradata.private_size;
					avOut.frameRate  = 0;
					avOut.timeScale  = 0;
					avOut.width      = 0;
					avOut.height     = 0;
					avOut.type       = "audio";

					if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0)
					{
						ffmpeg_err("writing data to audio device failed\n");
					}
				}
			}
			else if (subtitleTrack && (subtitleTrack->Id == pid) && (!hlsRoute.active || subtitleTrack->stream == packetStream))
			{
				int64_t duration = -1;
				pts = calcPts(cAVIdx, subtitleTrack->stream, packet.pts);
				AVStream *stream = subtitleTrack->stream;

				if (packet.duration != 0)
				{
					// duration in milliseconds
					duration = (int64_t)av_rescale(packet.duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
				}
				else if (get_packet_duration(&packet) != 0 && get_packet_duration(&packet) != AV_NOPTS_VALUE)
				{
					// duration in milliseconds
					duration = (int64_t)av_rescale(get_packet_duration(&packet), (int64_t)stream->time_base.num * 1000, stream->time_base.den);
				}
				if (duration > 0 || duration == -1)
				{
					SubtitleOut_t subOut;
					memset(&subOut, 0, sizeof(subOut));
					subOut.trackId    = pid;
					subOut.data       = (uint8_t *)packet.data;
					subOut.len        = packet.size;
					subOut.pts        = pts;
					subOut.durationMS = duration;
					subOut.extradata  = get_codecpar(stream)->extradata;
					subOut.extralen   = get_codecpar(stream)->extradata_size;
					subOut.width      = get_codecpar(stream)->width;;
					subOut.height     = get_codecpar(stream)->height;;
					if (Write(context->output->subtitle->Write, context, &subOut, pts) < 0)
					{
						ffmpeg_err("writing data to teletext fifo failed\n");
					}
				}
			}
		}
		else
		{
			if (0 != ffmpegStatus)
			{
				static char errbuf[256];

				if (av_strerror(ffmpegStatus, errbuf, sizeof(errbuf)) == 0)
				{
					/* In this way we inform user about error within the core */
					printf("{\"log\":\"Frame read error: '%s'\"}\n", errbuf);
				}

				/*
				if(ffmpegStatus == AVERROR(EAGAIN))
				{
					continue;
				}
				*/
				ffmpegStatus = 0;
			}

			if (!is_finish_timeout() && !context->playback->isTSLiveMode)
			{
				isWaitingForFinish = 1;
				update_finish_timeout();
				releaseMutex(__FILE__, __FUNCTION__, __LINE__);
				usleep(100000);
				continue;
			}
			else
			{
				uint8_t bEndProcess = 1;
				if (context->playback->isTSLiveMode)
				{
					seek_target_bytes = 0;
					do_seek_target_bytes = 1;
					bEndProcess = 0;
				}
				else if (context->playback->isLoopMode == 1)
				{
					int64_t tmpLength = 0;
					if (container_ffmpeg_get_length(context, &tmpLength) == 0 && tmpLength > 0 && get_play_pts() > 0)
					{
						request_seek_seconds(0);
						bEndProcess = 0;
						context->output->Command(context, OUTPUT_CLEAR, NULL);
						context->output->Command(context, OUTPUT_PLAY, NULL);
						printf("{\"log\":\"Loop mode: jump to the start.\"}\n");
					}
				}

				// av_read_frame failed
				ffmpeg_err("no data ->end of file reached ? \n");
				wrapped_packet_unref(&packet);
				releaseMutex(__FILE__, __FUNCTION__, __LINE__);
				if (bEndProcess)
				{
					break; // while
				}
				else
				{
					continue;
				}
			}
		}
		wrapped_packet_unref(&packet);
		releaseMutex(__FILE__, __FUNCTION__, __LINE__);
	} /* while */

	if (swr)
	{
		swr_free(&swr);
	}

	pcmAnalysisReset();

	if (decoded_frame)
	{
		wrapped_frame_free(&decoded_frame);
	}

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
	mpeg4p2_context_close(mpeg4p2_context);
#endif

	hls_timeline_free(hlsTimeline);

	context->playback->isPlaying = 0;
	pthread_mutex_lock(&seekMutex);
	seek_target_seconds = 0;
	__atomic_store_n(&do_seek_target_seconds, 0, __ATOMIC_SEQ_CST);
	pthread_mutex_unlock(&seekMutex);
	PlaybackDieNow(1);

	if (context && context->playback)
	{
		container_ffmpeg_release();
	}

	/* Cleared last: container_ffmpeg_stop() waits for this, so it returns
	 * only once this thread is done with avContextTab[]. */
	hasPlayThreadStarted = 0;
	ffmpeg_printf(10, "terminating\n");
}

/* **************************** */
/* Container part for ffmpeg    */
/* **************************** */

/* FFmpeg's own diagnostics (av_log) go to stderr by default, which is not visible
 * on this platform. Route WARNING and above into the HAL log channel so demuxer /
 * protocol failures (DASH manifest parse errors, http gzip/zlib warnings, ...) are
 * diagnosable; INFO and below are filtered out as too noisy for a long-running player.
 */
static void ffmpeg_av_log_cb(void *avcl, int level, const char *fmt, va_list vl)
{
	char buf[512];
	const char *line;
	size_t len;

	(void)avcl;
	if (level >= AV_LOG_INFO)
		return;
	vsnprintf(buf, sizeof(buf), fmt, vl);
	line = buf;
	while (*line == ' ' || *line == '\t')
		line++;
	len = strlen(line);
	while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r'))
		len--;
	if (len)
		hal_info("[ffmpeg] %.*s\n", (int)len, line);
}

static int32_t terminating = 0;
/* Log the abort trigger once per episode: FFmpeg polls this callback in tight
 * loops, and a stale flag left over from an earlier stop would otherwise be
 * invisible (the open just fails with AVERROR_EXIT). */
static int32_t interruptAbortLogged = 0;
static int32_t interrupt_cb(void *ctx)
{
	PlaybackHandler_t *p = (PlaybackHandler_t *)ctx;
	if (p->abortRequested || PlaybackDieNow(0))
	{
		if (!interruptAbortLogged)
		{
			/* Note: ffmpeg_err() is compiled out via FFMPEG_SILENT — use the
			 * level-gated ffmpeg_printf(), which reaches the HAL log. */
			ffmpeg_printf(1, "interrupt_cb: abort active, open aborted (abortRequested=%u dieNow=%d)\n",
			              p->abortRequested, (int32_t)PlaybackDieNow(0));
			interruptAbortLogged = 1;
		}
		return 1;
	}
	interruptAbortLogged = 0;
	uint32_t stallLimit = readStallActiveMs;
	if (stallLimit)
	{
		uint32_t now = read_stall_now_ms();
		if (p->isPaused)
			readStallStartMs = now; /* the time in pause does not count */
		else if (now - readStallStartMs > stallLimit)
			return 1;
	}
	/* The open and the probe each have openTimeout as a whole. It is not
	 * httpTimeout: that one bounds a single HTTP request (avio timeout)
	 * and catches a server that does not answer, while an HLS open makes
	 * several requests (master and variant playlist, first segments) and
	 * takes longer than one of them from a slow server that does answer. */
	if (p->openStartTimeUs > 0 && p->openTimeout > 0)
	{
		/* Multi-variant HLS also reads the first segment of every variant
		 * (up to 2160p) while opening. */
		int64_t elapsed_us = av_gettime() - p->openStartTimeUs;
		if (elapsed_us > (int64_t)p->openTimeout * 1000)
		{
			/* ffmpeg_err() is compiled out via FFMPEG_SILENT — keep this visible. */
			ffmpeg_printf(2, "interrupt_cb: open/probe timeout after %" PRId64 " ms (limit %u ms)\n",
			              elapsed_us / 1000, p->openTimeout);
			return 1;
		}
	}
	return 0;
}

#ifdef USE_CUSTOM_IO
typedef struct CustomIOCtx_t
{
	FILE *pFile;
	FILE *pMoovFile;
	int64_t iOffset;

	char *szFile;
	uint64_t iFileSize;
	char *szMoovAtomFile;
	uint64_t iMoovAtomOffset;
} CustomIOCtx_t;

CustomIOCtx_t *custom_io_tab[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};

int SAM_ReadFunc(void *ptr, uint8_t *buffer, int lSize)
{
	CustomIOCtx_t *io = (CustomIOCtx_t *)ptr;
	int ret = 0;

	if (!io->pMoovFile)
	{
		ret = (int)fread((void *) buffer, (size_t) 1, (size_t) lSize, io->pFile);
#if (LIBAVFORMAT_VERSION_MAJOR > 58) || ((LIBAVFORMAT_VERSION_MAJOR == 58) && (LIBAVFORMAT_VERSION_MINOR > 79))
		if (ret == 0)
			ret = AVERROR_EOF;
#endif
	}
	else
	{
		if ((uint64_t)io->iOffset < io->iMoovAtomOffset)
		{
			ret = (int)fread((void *) buffer, (size_t) 1, (size_t) lSize, io->pFile);
			buffer += ret;
			lSize -= ret;
		}

		if ((uint64_t)io->iOffset + ret >= io->iMoovAtomOffset)
		{
			if (ret)
			{
				if (fseeko(io->pMoovFile, io->iOffset + ret - io->iMoovAtomOffset, SEEK_SET))
				{
					// something goes wrong
					ffmpeg_err("fseeko on moov atom file fail \n");
					lSize = 0;
				}
			}

			ret += (int)fread((void *) buffer, (size_t) 1, (size_t) lSize, io->pMoovFile);
		}

		io->iOffset += ret;
	}
	return ret;
}

// whence: SEEK_SET, SEEK_CUR, SEEK_END (like fseek) and AVSEEK_SIZE
int64_t SAM_SeekFunc(void *ptr, int64_t pos, int whence)
{
	CustomIOCtx_t *io = (CustomIOCtx_t *)ptr;
	int64_t ret = -1;
	if (!io->pMoovFile)
	{
		if (AVSEEK_SIZE != whence)
		{
			ret = (int64_t)fseeko(io->pFile, (off_t)pos, whence);
			if (ret == 0)
			{
				ret = (int64_t)ftello(io->pFile);
			}
		}
	}
	else
	{
		switch (whence)
		{
			case SEEK_SET:
				ret = pos;
				break;
			case SEEK_CUR:
				ret += pos;
				break;
			case SEEK_END:
				ret = io->iFileSize + pos;
				break;
			case AVSEEK_SIZE:
				return io->iFileSize;
			default:
				return -1;
		}

		if (ret >= 0 && (uint64_t)ret <= io->iFileSize)
		{
			if ((uint64_t)ret < io->iMoovAtomOffset)
			{
				if (!fseeko(io->pFile, (off_t)ret, SEEK_SET))
					io->iOffset = (uint64_t)ret;
				else
					ret = -1;
			}
			else
			{
				if (!fseeko(io->pMoovFile, (off_t)(ret - io->iMoovAtomOffset), SEEK_SET))
					io->iOffset = ret;
				else
					ret = -1;
			}
		}
		else
		{
			ret = -1;
		}
	}
	return ret;
}

AVIOContext *container_ffmpeg_get_avio_context(CustomIOCtx_t *custom_io, size_t avio_ctx_buffer_size)
{
	if (strstr(custom_io->szFile, "file://") == custom_io->szFile)
		custom_io->szFile += 7;

	custom_io->pFile = fopen(custom_io->szFile, "rb");
	if (NULL == custom_io->pFile)
	{
		return NULL;
	}

	if (custom_io->szMoovAtomFile && custom_io->szMoovAtomFile[0] != '\0')
	{
		if (strstr(custom_io->szMoovAtomFile, "file://") == custom_io->szMoovAtomFile)
			custom_io->szMoovAtomFile += 7;

		custom_io->pMoovFile = fopen(custom_io->szMoovAtomFile, "rb");
		if (NULL == custom_io->pMoovFile)
		{
			fclose(custom_io->pFile);
			return NULL;
		}
	}

	AVIOContext *avio_ctx = NULL;
	uint8_t *avio_ctx_buffer = NULL;

	avio_ctx_buffer = av_malloc(avio_ctx_buffer_size);
	if (!avio_ctx_buffer)
	{
		return NULL;
	}
	avio_ctx = avio_alloc_context(avio_ctx_buffer, avio_ctx_buffer_size, 0, custom_io, &SAM_ReadFunc, NULL, &SAM_SeekFunc);
	if (!avio_ctx)
	{
		av_free(avio_ctx_buffer);
		return NULL;
	}
	return avio_ctx;
}
#endif

/* Errors that indicate a transient network/CDN-edge failure rather than a permanent
 * problem with the URL or its format: worth one bounded retry of avformat_open_input(). */
static int open_err_transient(int err)
{
	return err == AVERROR_INVALIDDATA ||
	       err == AVERROR_HTTP_SERVER_ERROR ||
	       err == AVERROR(EAGAIN) ||
	       err == AVERROR(ETIMEDOUT) ||
	       err == AVERROR(ECONNRESET);
}

int32_t container_ffmpeg_init_av_context(Context_t *context, char *filename, uint64_t fileSize, char *moovAtomFile, uint64_t moovAtomOffset, int32_t AVIdx)
{
	int32_t err = 0;
	AVInputFormat *fmt = NULL;

	/* Generation probe: proves this build is the one running and shows exactly what
	 * the options dict held before we touch it. The glue layer pre-sets "headers" to
	 * an empty string for plain HTTP streams, so distinguish missing/empty/set — all
	 * three affect how the gzip declaration below is applied. */
	{
		const AVDictionaryEntry *he = av_dict_get(g_avio_opts, "headers", NULL, 0);

		ffmpeg_printf(2, "init probe: open %s [pre_headers=%s]\n",
		              filename, he == NULL ? "(missing)" : (he->value[0] != '\0' ? he->value : "(empty)"));
	}
	avContextTab[AVIdx] = avformat_alloc_context();
	if (avContextTab[AVIdx] != NULL)
	{
		avContextTab[AVIdx]->interrupt_callback.callback = interrupt_cb;
		avContextTab[AVIdx]->interrupt_callback.opaque = context->playback;
	}
#ifdef USE_CUSTOM_IO
	if (strstr(filename, "://") == 0 || strncmp(filename, "file://", 7) == 0)
	{
		AVIOContext *avio_ctx = NULL;
		custom_io_tab[AVIdx] = malloc(sizeof(CustomIOCtx_t));

		memset(custom_io_tab[AVIdx], 0x00, sizeof(CustomIOCtx_t));

		custom_io_tab[AVIdx]->szFile = filename;
		custom_io_tab[AVIdx]->iFileSize = fileSize;
		custom_io_tab[AVIdx]->szMoovAtomFile = moovAtomFile;
		custom_io_tab[AVIdx]->iMoovAtomOffset = moovAtomOffset;

		avio_ctx = container_ffmpeg_get_avio_context(custom_io_tab[AVIdx], 4096);
		if (avio_ctx)
		{
			if (avContextTab[AVIdx])
			{
				avContextTab[AVIdx]->pb = avio_ctx;
				use_custom_io[AVIdx] = 1;
			}
		}
		else
		{
			free(custom_io_tab[AVIdx]);
			custom_io_tab[AVIdx] = NULL;
			return cERR_CONTAINER_FFMPEG_OPEN;
		}
	}
#endif

	/* Some DRM manifest servers (CDN edges) reject HTTP requests that do
	 * not declare gzip support with 406, so make ffmpeg's http client announce the
	 * capability for such sources; it inflates the response itself when the server
	 * actually compresses (requires an ffmpeg built with zlib). The glue layer may
	 * pre-set "headers" and channel scripts may provide their own
	 * header lines — both are merged with instead of skipping this declaration. */
	{
		const char *dhParams = (context->playback && context->playback->drmhandlerParameters[0]) ?
		                       context->playback->drmhandlerParameters : getenv("LIBEPLAYER3_DRMHANDLER_PARAMETERS");

		if (dhParams != NULL && dhParams[0] != '\0')
		{
			const AVDictionaryEntry *he = av_dict_get(g_avio_opts, "headers", NULL, 0);
			const char *prev = (he != NULL) ? he->value : "";

			if (av_stristr(prev, "accept-encoding") == NULL && strlen(prev) < sizeof("Accept-Encoding: gzip\r\n") + 480u)
			{
				char hdrs[512];
				size_t plen = strlen(prev);

				snprintf(hdrs, sizeof(hdrs), "%s%sAccept-Encoding: gzip\r\n",
				         prev, (plen > 0 && prev[plen - 1] != '\n') ? "\r\n" : "");
				ffmpeg_av_dict_set("headers", hdrs, 0);
				ffmpeg_printf(2, "Accept-Encoding headers enabled for DRM source (%zu pre-set header byte(s))\n", plen);
			}
			else if (av_stristr(prev, "accept-encoding") != NULL)
			{
				ffmpeg_printf(3, "Accept-Encoding already declared in pre-set headers\n");
			}
		}
	}

	AVDictionary *avio_opts = NULL;
	AVDictionary **pavio_opts = NULL;
	av_dict_copy(&avio_opts, g_avio_opts, 0);
	readStallLimitMs[AVIdx] = 0;
	track_ids_reset(AVIdx);

	const char *cdmParameters = NULL;
	if (context->playback && !context->playback->decryptionKeys[0])
	{
		const char *drmhandlerParameters = context->playback->drmhandlerParameters[0] ?
		                            context->playback->drmhandlerParameters : getenv("LIBEPLAYER3_DRMHANDLER_PARAMETERS");

		/* a CDM on the box comes first: it takes the licenses and decrypts
		 * the packets, once the streams are known; the device file is only
		 * for boxes without one */
		if (drmhandlerParameters != NULL && drmhandlerParameters[0] != '\0' &&
			container_drm_cdm_present())
		{
			cdmParameters = drmhandlerParameters;
		}
		else if (drmhandlerParameters != NULL && drmhandlerParameters[0] != '\0')
		{
			char fetchedKeys[sizeof(context->playback->decryptionKeys)] = "";
			int32_t nkeys = container_drmhandler_resolve(filename, drmhandlerParameters,
			                                        fetchedKeys, sizeof(fetchedKeys));

			if (nkeys > 0)
				av_strlcpy(context->playback->decryptionKeys, fetchedKeys,
				           sizeof(context->playback->decryptionKeys));
		}
	}

	if (context->playback && context->playback->decryptionKeys[0])
	{
		if (set_decryption_keys(&avio_opts, context->playback->decryptionKeys) < 0)
		{
			ffmpeg_err("no valid decryption key in '%s'\n", context->playback->decryptionKeys);
		}
	}

	eRTMPProtoImplType rtmpProtoImplType = RTMP_NONE;
	uint8_t numOfRTMPImpl = 0;
	if (strncmp(filename, "ffrtmp", 6) == 0)
	{
		filename = filename + 2;
		rtmpProtoImplType = RTMP_NATIVE;
	}

	if (rtmp_proto_impl == 1)
	{
		rtmpProtoImplType = RTMP_NATIVE;
	}
	else if (rtmp_proto_impl == 2)
	{
		rtmpProtoImplType = RTMP_LIBRTMP;
	}

	if (strncmp(filename, "rtmp://", 7) == 0 ||
		strncmp(filename, "rtmpe://", 8) == 0 ||
		strncmp(filename, "rtmps://", 8) == 0 ||
		strncmp(filename, "rtmpt://", 8) == 0 ||
		strncmp(filename, "rtmpte://", 9) == 0 ||
		strncmp(filename, "rtmpts://", 9) == 0)
	{
		/* At first we need to check which protocol
		 * implementations we have
		 */
		void *opaque = NULL;
		const char *protoName = NULL;
		uint8_t haveNativeProto = 0;

		while ((protoName = avio_enum_protocols(&opaque, 1)))
		{
			if (strcmp("rtmp", protoName) == 0)
			{
				++numOfRTMPImpl;
			}
			else if (strcmp("ffrtmp", protoName) == 0)
			{
				// ffmpeg has patch to have both native and librtmp implementations
				++numOfRTMPImpl;
				haveNativeProto = 2;
			}
			else if (strncmp("rtmpts", protoName, 6) == 0)
			{
				// rtmpts is only available in native implementation
				// rtmpts is listed after rtmp
				haveNativeProto = 1;
			}
		}

		if (haveNativeProto > 0)
		{
			if (numOfRTMPImpl > 1) // we have both
			{
				if (rtmpProtoImplType == RTMP_NONE)
				{
					/* if we have both impl, we will prefer native
					 * unless uri contain param wich can be understandable
					 * only by librtmp
					 */
					if (strstr(filename, " token=") ||
						strstr(filename, " jtv="))
					{
						rtmpProtoImplType = RTMP_LIBRTMP;
					}
					else
					{
						rtmpProtoImplType = RTMP_NATIVE;
					}
				}
			}
			else
			{
				rtmpProtoImplType = RTMP_NATIVE;
			}
		}
		else
		{
			rtmpProtoImplType = RTMP_LIBRTMP;
		}

		if (RTMP_NATIVE == rtmpProtoImplType)
		{
			char *baseUri = strdup(filename);
			char *token  = NULL;

			// check if uri have additional params
			if ((token = strtok(baseUri, " ")) != NULL)
			{
				char *conn = malloc(strlen(filename) + 1);
				char *swfUrl = malloc(strlen(filename) + 1);
				char *swfVfy = malloc(strlen(filename) + 1);
				char *poseq, *key, *value;
				conn[0] = '\0';
				swfUrl[0] = '\0';
				swfVfy[0] = '\0';
				token = NULL;
				while ((token = strtok(token, " ")) != NULL)
				{
					if ((poseq = strchr(token, '=')) != NULL)
					{
						*poseq = '\0';
						key = token;
						value = poseq + 1;
						ffmpeg_printf(20, "rtmp_key = \"%s\", rtmp_value = \"%s\"\n", key, value);
						/* translate librtmp connection parameters to ffmpeg ones routin provided by @mx3L
						 *
						 * librtmp parameters     - https://rtmpdump.mplayerhq.hu/librtmp.3.html
						 * ffmpeg rtmp parameters - https://ffmpeg.org/ffmpeg-protocols.html#rtmp
						 */
						if (!strcasecmp(key, "app"))
						{
							av_dict_set(&avio_opts, "rtmp_app", value, 0);
						}
						else if (!strcasecmp(key, "conn"))
						{
							if (conn[0] != '\0')
							{
								strcat(conn, " ");
							}
							strcat(conn, value);
						}
						else if (!strcasecmp(key, "buffer"))
						{
							av_dict_set(&avio_opts, "rtmp_buffer", value, 0);
						}
						else if (!strcasecmp(key, "flashVer"))
						{
							av_dict_set(&avio_opts, "rtmp_flashver", value, 0);
						}
						else if (!strcasecmp(key, "live"))
						{
							av_dict_set(&avio_opts, "rtmp_live", value, 0);
						}
						else if (!strcasecmp(key, "pageUrl"))
						{
							av_dict_set(&avio_opts, "rtmp_pageurl", value, 0);
						}
						else if (!strcasecmp(key, "playpath"))
						{
							av_dict_set(&avio_opts, "rtmp_playpath", value, 0);
						}
						else if (!strcasecmp(key, "subscribe"))
						{
							av_dict_set(&avio_opts, "rtmp_subscribe", value, 0);
						}
						else if (!strcasecmp(key, "swfUrl"))
						{
							strcpy(swfUrl, value);
						}
						// ffmpeg expects this value to contain url to player swf
						// not a 1|0|TRUE like librtmp
						else if (!strcasecmp(key, "swfVfy"))
						{
							strcpy(swfVfy, value);
						}
						else if (!strcasecmp(key, "tcUrl"))
						{
							av_dict_set(&avio_opts, "rtmp_tcurl", value, 0);
						}
						// timeout is ment for incoming connections
						else if (!strcasecmp(key, "timeout"))
						{
						}
						else
						{
							// threat as direct options
							// for example rtmp_swfhash, rtmp_swfsize
							av_dict_set(&avio_opts, key, value, 0);
						}
					}
					token = NULL;
				}

				if (conn[0] != '\0')
				{
					av_dict_set(&avio_opts, "rtmp_conn", conn, 0);
				}
				free(conn);

				if (swfUrl[0] != '\0')
				{
					if (swfVfy[0] == '1' || !strncasecmp(swfVfy, "true", 4))
					{
						av_dict_set(&avio_opts, "rtmp_swfverify", swfUrl, 0);
					}
					else
					{
						av_dict_set(&avio_opts, "rtmp_swfurl", swfUrl, 0);
					}
				}
				free(swfUrl);
				free(swfVfy);
			}

			if (haveNativeProto == 2)
			{
				int len = strlen(baseUri) + 2 + 1;
				filename = malloc(len);
				snprintf(filename, len, "ff%s", baseUri);
				free(baseUri);
				// memory leak, only once, so does not matter
			}
			else
			{
				filename = baseUri;
				// memory leak, only once, so does not matter
			}
		}
	}
	else if (strncmp(filename, "http://", 7) == 0 || strncmp(filename, "https://", 8) == 0)
	{
		char num[16];

		sprintf(num, "%u000", context->playback->httpTimeout);
		av_dict_set(&avio_opts, "timeout", num, 0); // default is 4s
		/* a read that returns nothing for 3x the timeout, at least 60 s,
		 * is ended; no timeout, no watchdog */
		if (context->playback->httpTimeout)
		{
			uint64_t limit = (uint64_t)context->playback->httpTimeout * 3;
			readStallLimitMs[AVIdx] = limit < 60000 ? 60000 : limit > INT32_MAX ? INT32_MAX : (uint32_t)limit;
		}
		av_dict_set(&avio_opts, "reconnect", "1", 0);
		/* Options of the HLS demuxer, the others leave them unused:
		 * segments behind tracking redirects carry no file extension, others
		 * are named .jpg or .php - the content decides, not the name; a
		 * segment that fails to open is asked for again before it is skipped */
		av_dict_set(&avio_opts, "allowed_segment_extensions", "ALL", 0);
		av_dict_set(&avio_opts, "extension_picky", "0", 0);
		av_dict_set(&avio_opts, "seg_max_retry", "3", 0);
		if (context->playback->isTSLiveMode) // special mode for live TS stream with skip packet
		{
			av_dict_set(&avio_opts, "seekable", "0", 0);
			av_dict_set(&avio_opts, "reconnect_at_eof", "1", 0);
			av_dict_set(&avio_opts, "reconnect_streamed", "1", 0);
		}
		/* Options of hls demuxers that offer them; an ffmpeg without them
		 * leaves them unused.
		 * best_variant_only: load and probe only the variant with the
		 * highest bandwidth (and its renditions), as the program with the
		 * highest bitrate is played anyway.
		 * disc_continuous: timestamps run on across discontinuities, per
		 * playlist. A new clip of a stitched stream (ad breaks) starts at
		 * a timestamp of its own; when that lies ahead of where the old
		 * one ended, the decoders wait for the gap, the position stands
		 * still and the frontend restarts the stream.
		 * live_start_future: a live window that begins at the current time
		 * (segments made on request) is started at its second newest
		 * segment instead of at the edge where segments expire. */
		av_dict_set(&avio_opts, "best_variant_only", "1", 0);
		av_dict_set(&avio_opts, "disc_continuous", "1", 0);
		av_dict_set(&avio_opts, "live_start_future", "1", 0);
	}

	pavio_opts = &avio_opts;

	context->playback->openStartTimeUs = av_gettime();
	/* Some streaming CDNs intermittently return non-media responses while their origin is
	 * degraded - an "upstream error" page under a success status (the probe then fails with
	 * AVERROR_INVALIDDATA and logs nothing) or hard 5xx errors. For http(s) URLs retry the
	 * open a bounded number of times so transient edge failures self-heal instead of surfacing
	 * as an opaque "Invalid data" on the first bad response. avformat_open_input() frees and
	 * NULLs the context on failure, so each attempt starts clean; recreate it with the same
	 * interrupt callback between attempts. */
	if (avContextTab[AVIdx] != NULL)
	{
		int maxAttempts = 1;
		int attempt;
		int waited;

		if (strncmp(filename, "http://", 7) == 0 || strncmp(filename, "https://", 8) == 0)
			maxAttempts = 3;

		for (attempt = 1; attempt <= maxAttempts && avContextTab[AVIdx] != NULL; attempt++)
		{
			/* Each retry attempt gets its own full HTTP open-timeout budget. */
			context->playback->openStartTimeUs = av_gettime();
			if ((err = avformat_open_input(&avContextTab[AVIdx], filename, fmt, pavio_opts)) == 0)
				break;

			if (rtmp_proto_impl == 0 && //err == AVERROR_UNKNOWN &&
			    rtmpProtoImplType == RTMP_NATIVE &&
			    numOfRTMPImpl > 1)
			{
				// retry with librtmp
				err = avformat_open_input(&avContextTab[AVIdx], filename + 2, fmt, pavio_opts);
				if (err == 0)
					break;
			}

			if (attempt < maxAttempts && open_err_transient(err))
			{
				int64_t el_us = av_gettime() - context->playback->openStartTimeUs;

				ffmpeg_printf(1, "avformat_open_input attempt %d/%d failed err=%d elapsed_ms=%" PRId64 ", retrying in 2s\n",
				              attempt, maxAttempts, err, el_us / 1000);
				/* Sleep in small slices so an abort during the backoff is honored promptly. */
				for (waited = 0; waited < 2000 && !context->playback->abortRequested && PlaybackDieNow(0) == 0; waited += 100)
					usleep(100 * 1000);

				avContextTab[AVIdx] = avformat_alloc_context();
				if (avContextTab[AVIdx])
				{
					avContextTab[AVIdx]->interrupt_callback.callback = interrupt_cb;
					avContextTab[AVIdx]->interrupt_callback.opaque = context->playback;
				}
			}
		}
	}

	if (err != 0)
	{
		{
			int64_t el_us = (context->playback->openStartTimeUs > 0) ? av_gettime() - context->playback->openStartTimeUs : 0;

			ffmpeg_printf(2, "avformat_open_input failed err=%d abortRequested=%u dieNow=%d httpTimeout=%u elapsed_ms=%" PRId64 "\n",
			              err, context->playback->abortRequested, (int32_t)PlaybackDieNow(0), context->playback->httpTimeout, el_us / 1000);
		}
		context->playback->openStartTimeUs = 0;
		char error[512];

		av_strerror(err, error, 512);
		context->playback->lastOpenErrorCode = err;
		snprintf(context->playback->lastOpenErrorMessage, PLAYBACK_LAST_ERROR_MSG_SIZE, "%s", error);
		E2iSendMsg("{\"FF_ERROR\":{\"msg\":\"%s\",\"code\":%i}}\n", error, err);

		if (avio_opts != NULL)
		{
			av_dict_free(&avio_opts);
		}
		return cERR_CONTAINER_FFMPEG_OPEN;
	}
	context->playback->openStartTimeUs = 0;
	if (avContextTab[AVIdx] != NULL)
	{
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(59, 0, 100)
		avContextTab[AVIdx]->iformat->flags |= AVFMT_SEEK_TO_PTS;
#endif
		avContextTab[AVIdx]->flags = AVFMT_FLAG_GENPTS;
	}
	printf("minimal Probe: %d\n", context->playback->noprobe);

	if (context->playback->noprobe)
	{
		wrapped_set_max_analyze_duration(avContextTab[AVIdx], 1);
	}


	if (AVIdx >= 0 && AVIdx < (int32_t)(sizeof(g_hls_info) / sizeof(g_hls_info[0])))
	{
		memset(&g_hls_info[AVIdx], 0, sizeof(g_hls_info[AVIdx]));
	}

	int seekable = 0;
	int is_probable_live = 0;
	int is_local_file = (strstr(filename, "://") == NULL) || (strncmp(filename, "file://", 7) == 0);
	HlsPlaylistInfo_t hls_info;
	int have_hls_info = 0;
	int is_hls_input = 0;
	const char *hls_type = "n/a";
	if (avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL)
	{
		seekable = (avContextTab[AVIdx]->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0;
		if (seekable)
		{
			// Verify seekable by doing a no-op seek on the current position.
			int64_t pos = avio_tell(avContextTab[AVIdx]->pb);
			if (pos < 0 || avio_seek(avContextTab[AVIdx]->pb, pos, SEEK_SET) < 0)
			{
				seekable = 0;
			}
		}
	}
	if (avContextTab[AVIdx] != NULL)
	{
		is_hls_input = isHlsInput(avContextTab[AVIdx]) || (filename && strstr(filename, ".m3u8") != NULL);
		if (is_hls_input)
		{
			have_hls_info = read_hls_playlist_info(filename, context->playback ? context->playback->httpTimeout : 0, &hls_info);
			if (AVIdx >= 0 && AVIdx < (int32_t)(sizeof(g_hls_info) / sizeof(g_hls_info[0])))
			{
				g_hls_info[AVIdx] = hls_info;
			}
			if (have_hls_info)
			{
				if (hls_info.is_master)
				{
					hls_type = hls_info.is_iframe ? "master-iframe" : "master";
				}
				else if (hls_info.is_vod && hls_info.is_endlist)
				{
					hls_type = "vod-endlist";
				}
				else if (hls_info.is_vod)
				{
					hls_type = "vod";
				}
				else if (hls_info.is_event)
				{
					hls_type = "event";
				}
				else if (hls_info.is_endlist)
				{
					hls_type = "endlist";
				}
				else if (hls_info.is_llhls)
				{
					hls_type = "llhls";
				}
				else if (hls_info.dvr_window_sec > 0.0)
				{
					hls_type = "live-dvr";
				}
				else
				{
					hls_type = "unknown";
				}
			}
		}
	}
	if (avContextTab[AVIdx] != NULL)
	{
		if (!is_local_file)
		{
			if (!seekable)
			{
				is_probable_live = 1;
			}
			if (avContextTab[AVIdx]->duration == AV_NOPTS_VALUE)
			{
				is_probable_live = 1;
			}
			if (avContextTab[AVIdx]->iformat && (avContextTab[AVIdx]->iformat->flags & AVFMT_TS_DISCONT))
			{
				is_probable_live = 1;
			}
			if (isHlsInput(avContextTab[AVIdx]))
			{
				is_probable_live = 1;
			}
			if (have_hls_info)
			{
				if (hls_info.is_vod || hls_info.is_endlist)
				{
					is_probable_live = 0;
				}
				else if (hls_info.is_event || hls_info.dvr_window_sec > 0.0)
				{
					is_probable_live = 1;
				}
			}
		}
	}
	printf("stream seekable: %d\n", seekable);
	printf("stream live=%d, local=%d, hls_info=%d, hls_type=%s, endlist=%d, dvr=%.3f, master=%d, iframe=%d, llhls=%d\n",
		is_probable_live,
		is_local_file,
		have_hls_info,
		hls_type,
		have_hls_info ? hls_info.is_endlist : 0,
		have_hls_info ? hls_info.dvr_window_sec : 0.0,
		have_hls_info ? hls_info.is_master : 0,
		have_hls_info ? hls_info.is_iframe : 0,
		have_hls_info ? hls_info.is_llhls : 0);

	if (!is_probable_live || !isHlsInput(avContextTab[AVIdx]))
	{
		ffmpeg_printf(1, "avformat_find_stream_info\n");
		context->playback->openStartTimeUs = av_gettime();
		if (avformat_find_stream_info(avContextTab[AVIdx], NULL) < 0)
		{
			ffmpeg_err("Error avformat_find_stream_info\n");
		}
		context->playback->openStartTimeUs = 0;
		mpegts_latm_codec_fix(avContextTab[AVIdx]);
	}

	if (cdmParameters != NULL && avContextTab[AVIdx] != NULL)
	{
		if (container_drm_cdm_open(&cdmTab[AVIdx], avContextTab[AVIdx], filename, cdmParameters,
			interrupt_cb, context->playback) < 0)
		{
			/* nothing of it could be shown */
			const char *msg = "no Widevine license";

			context->playback->lastOpenErrorCode = AVERROR(EACCES);
			snprintf(context->playback->lastOpenErrorMessage, PLAYBACK_LAST_ERROR_MSG_SIZE, "%s", msg);
			av_dict_free(&avio_opts);
			if (!use_custom_io[AVIdx])
				avformat_close_input(&avContextTab[AVIdx]);
			return cERR_CONTAINER_FFMPEG_OPEN;
		}
	}
//for buffered io
	if (avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL && !context->playback->isTSLiveMode)
	{
		ffmpeg_real_read_org = avContextTab[AVIdx]->pb->read_packet;

		if (AVIdx == 0 && !is_local_file)
		{
			if (ffmpeg_buf_size > 0 && ffmpeg_buf_size > FILLBUFDIFF + FILLBUFPAKET)
			{
				if (avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL)
				{
					ffmpeg_buf = av_malloc(ffmpeg_buf_size);

					if (ffmpeg_buf != NULL)
					{
						ffmpeg_printf(10, "buffer size=%d\n", ffmpeg_buf_size);

						ffmpeg_read_org = avContextTab[AVIdx]->pb->read_packet;
						avContextTab[AVIdx]->pb->read_packet = ffmpeg_read;
						ffmpeg_seek_org = avContextTab[AVIdx]->pb->seek;
						avContextTab[AVIdx]->pb->seek = ffmpeg_seek;
						ffmpeg_buf_read = ffmpeg_buf;
						ffmpeg_buf_write = ffmpeg_buf;

						//fill buffer
						ffmpeg_filler(context, -1, NULL, 0);
						ffmpeg_start_fillerTHREAD(context);
					}
				}
			}
		}
		else if (progressive_playback)
		{
			if (avContextTab[AVIdx] != NULL)
				avContextTab[AVIdx]->pb->read_packet = ffmpeg_read_wrapper;
		}
	}
	if (avio_opts != NULL)
	{
		av_dict_free(&avio_opts);
	}
//for buffered io (end)

	return 0;
}

int32_t container_ffmpeg_init(Context_t *context, PlayFiles_t *playFilesNames)
{
	//int32_t err = 0;

	ffmpeg_printf(10, ">\n");

	if (playFilesNames == NULL)
	{
		ffmpeg_err("playFilesNames NULL\n");
		return cERR_CONTAINER_FFMPEG_NULL;
	}

	if (playFilesNames->szFirstFile == NULL)
	{
		ffmpeg_err("playFilesNames->szFirstFile NULL\n");
		return cERR_CONTAINER_FFMPEG_NULL;
	}

	if (context == NULL)
	{
		ffmpeg_err("context NULL\n");
		return cERR_CONTAINER_FFMPEG_NULL;
	}

	ffmpeg_printf(10, "filename %s\n", playFilesNames->szFirstFile);

	if (playFilesNames->szSecondFile)
	{
		ffmpeg_printf(10, "second filename %s\n", playFilesNames->szSecondFile);
	}

	/* container_ffmpeg_stop() gives up on the player thread after 5 s, for
	 * instance while it waits in a name lookup ffmpeg cannot interrupt. That
	 * thread works on avContextTab[] until it clears hasPlayThreadStarted,
	 * so nothing may be opened before. A thread on its way out gets a
	 * second; a stuck one gets the stop request and ends once the lookup
	 * returns. */
	int32_t wait_time = 100;
	while (hasPlayThreadStarted && (--wait_time) > 0)
	{
		usleep(10000);
	}

	if (hasPlayThreadStarted)
	{
		char error[512];
		int32_t err = AVERROR(EBUSY);

		av_strerror(err, error, sizeof(error));
		printf("{\"log\":\"Player thread of the previous stream still running, not opening '%s'\"}\n", playFilesNames->szFirstFile);
		context->playback->lastOpenErrorCode = err;
		snprintf(context->playback->lastOpenErrorMessage, PLAYBACK_LAST_ERROR_MSG_SIZE, "%s", error);
		E2iSendMsg("{\"FF_ERROR\":{\"msg\":\"%s\",\"code\":%i}}\n", error, err);
		PlaybackDieNow(1);
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	/* the tracks of the playback before are gone, and so are their readers */
	hlsFreeRetired();
	hlsForgetPlaylists();

	/* initialize ffmpeg */
	wrapped_register_all();
	avformat_network_init();
		av_log_set_callback(ffmpeg_av_log_cb);

#if FFMPEG_DEBUG_LEVEL >= 10
	av_log_set_flags(AV_LOG_SKIP_REPEATED);
	av_log_set_level(AV_LOG_DEBUG);
#else
	av_log_set_flags(AV_LOG_SKIP_REPEATED);
	av_log_set_level(AV_LOG_INFO);
	//av_log_set_callback(ffmpeg_silen_callback);
#endif

	/* A stop request ends one stream, not the next one. The player thread
	 * of the stopped stream raises it again on its way out; if that thread
	 * outlived container_ffmpeg_stop(), this happens after PlaybackClose()
	 * cleared it, nothing would clear it again, and interrupt_cb() would
	 * end every later open at once with AVERROR_EXIT. */
	PlaybackDieNow(2);
	context->playback->abortRequested = 0;
	int32_t res = container_ffmpeg_init_av_context(context, playFilesNames->szFirstFile, playFilesNames->iFirstFileSize, \
		playFilesNames->szFirstMoovAtomFile, playFilesNames->iFirstMoovAtomOffset, 0);

	if (0 != res)
	{
		return res;
	}

	if (playFilesNames->szSecondFile && playFilesNames->szSecondFile[0] != '\0')
	{
		res = container_ffmpeg_init_av_context(context, playFilesNames->szSecondFile, playFilesNames->iSecondFileSize, \
			playFilesNames->szSecondMoovAtomFile, playFilesNames->iSecondMoovAtomOffset, 1);
	}

	if (0 != res)
	{
		return res;
	}

	terminating = 0;
	latestPts = 0;
	res = container_ffmpeg_update_tracks(context, playFilesNames->szFirstFile, 1);
	return res;
}

/* ***************************** */
/* best stream selection (HLS/DASH)   */
/* ***************************** */

/*
 * Adaptive inputs (HLS master playlists, DASH manifests) expose every
 * variant/representation as its own stream (HLS additionally groups them
 * into one AVProgram per variant). Instead of taking the first one, pick
 * the best one like ffmpeg does: prefer the default/non-impaired
 * disposition, then the highest resolution, then the highest bandwidth.
 *
 * Optional limits (0 = unlimited), e.g. the WebTV resolution setting of
 * the frontend or a box without 4K decoder: PlaybackHandler_t
 * maxVideoWidth / maxVideoHeight / maxVideoBitrate, taken over in
 * container_ffmpeg_update_tracks(). Variants above a limit are only used
 * if nothing else is available.
 */
static int32_t g_video_max_width = 0;
static int32_t g_video_max_height = 0;
static int64_t g_video_max_bitrate = 0;

/* selection cache, so repeated track updates do not switch the variant */
static int32_t g_best_video_idx[IPTV_AV_CONTEXT_MAX_NUM] = {-1, -1};
static int32_t g_best_program_idx[IPTV_AV_CONTEXT_MAX_NUM] = {-1, -1};

static void set_video_limits(const PlaybackHandler_t *playback)
{
	g_video_max_width = playback && playback->maxVideoWidth > 0 ? playback->maxVideoWidth : 0;
	g_video_max_height = playback && playback->maxVideoHeight > 0 ? playback->maxVideoHeight : 0;
	g_video_max_bitrate = playback && playback->maxVideoBitrate > 0 ? playback->maxVideoBitrate : 0;
}

static int32_t isDashInput(const AVFormatContext *ctx)
{
	if (!ctx || !ctx->iformat || !ctx->iformat->name)
		return 0;
	return strncmp(ctx->iformat->name, "dash", 4) == 0;
}

static int32_t isAdaptiveInput(const AVFormatContext *ctx)
{
	return isHlsInput(ctx) || isDashInput(ctx);
}

static int64_t dict_int64(AVDictionary *metadata, const char *key)
{
	AVDictionaryEntry *e = av_dict_get(metadata, key, NULL, 0);
	if (e && e->value)
	{
		long long n = strtoll(e->value, NULL, 10);
		if (n > 0)
			return (int64_t)n;
	}
	return 0;
}

/* bandwidth announced in the playlist/manifest, else the codec bitrate */
static int64_t stream_bitrate(const AVFormatContext *ctx, const AVStream *st)
{
	int64_t bitrate = dict_int64(st->metadata, "variant_bitrate");
	if (bitrate <= 0)
	{
		AVProgram *p = NULL;
		while ((p = av_find_program_from_stream((AVFormatContext *)ctx, p, st->index)) != NULL)
		{
			int64_t b = dict_int64(p->metadata, "variant_bitrate");
			if (b > bitrate)
				bitrate = b;
		}
	}
	if (bitrate <= 0)
		bitrate = get_codecpar((AVStream *)st)->bit_rate;
	return bitrate > 0 ? bitrate : 0;
}

static int stream_disposition_score(const AVStream *st)
{
	/* same weighting as av_find_best_stream() */
	return !(st->disposition & (AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED))
	       + !!(st->disposition & AV_DISPOSITION_DEFAULT);
}

static int stream_audio_channels(AVStream *st)
{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
	return get_codecpar(st)->ch_layout.nb_channels;
#else
	return get_codecpar(st)->channels;
#endif
}

/* video size, from the master playlist if ffmpeg does not know it yet */
static void video_stream_size(const AVFormatContext *ctx, AVStream *st, int *width, int *height)
{
	uint32_t i;
	*width = get_codecpar(st)->width;
	*height = get_codecpar(st)->height;
	if (*width > 0 && *height > 0)
		return;
	for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i++)
	{
		if (avContextTab[i] == ctx)
		{
			int64_t bw = dict_int64(st->metadata, "variant_bitrate");
			int v;
			for (v = 0; bw > 0 && v < g_hls_info[i].nb_variants; v++)
			{
				if (g_hls_info[i].variants[v].bandwidth == bw && g_hls_info[i].variants[v].width > 0)
				{
					*width = g_hls_info[i].variants[v].width;
					*height = g_hls_info[i].variants[v].height;
					return;
				}
			}
			break;
		}
	}
}

static int video_stream_usable(AVStream *st)
{
	int32_t version = 0;
	if (get_codecpar(st)->codec_type != AVMEDIA_TYPE_VIDEO)
		return 0;
	if (st->disposition & AV_DISPOSITION_ATTACHED_PIC)
		return 0;
	return Codec2Encoding((int32_t)get_codecpar(st)->codec_id, (int32_t)get_codecpar(st)->codec_type,
			(uint8_t *)get_codecpar(st)->extradata, (int)get_codecpar(st)->extradata_size,
			(int)get_codecpar(st)->profile, &version) != NULL;
}

static int video_within_limits(const AVFormatContext *ctx, AVStream *st)
{
	int32_t max_w = g_video_max_width;
	int32_t max_h = g_video_max_height;
	int64_t max_b = g_video_max_bitrate;
	int64_t bitrate = stream_bitrate(ctx, st);
	int w, h;

	video_stream_size(ctx, st, &w, &h);
	if (max_w > 0 && w > max_w)
		return 0;
	if (max_h > 0 && h > max_h)
		return 0;
	if (max_b > 0 && bitrate > max_b)
		return 0;
	return 1;
}

/* > 0 if a is a better video choice than b, < 0 if worse, 0 if equal */
static int compare_video_quality(const AVFormatContext *ctx, AVStream *a, AVStream *b)
{
	int wa, ha, wb, hb;
	int64_t pa, pb;

	video_stream_size(ctx, a, &wa, &ha);
	video_stream_size(ctx, b, &wb, &hb);
	pa = (int64_t)wa * ha;
	pb = (int64_t)wb * hb;
	int64_t ba = stream_bitrate(ctx, a);
	int64_t bb = stream_bitrate(ctx, b);

	/* resolution is only meaningful if known for both (live HLS is opened
	 * without avformat_find_stream_info, so it may still be 0) */
	if (pa > 0 && pb > 0 && pa != pb)
		return pa > pb ? 1 : -1;
	if (ba != bb)
		return ba > bb ? 1 : -1;
	if (pa != pb)
		return pa > pb ? 1 : -1;
	return 0;
}

static int video_stream_better(const AVFormatContext *ctx, AVStream *a, AVStream *b)
{
	int fa = video_within_limits(ctx, a);
	int fb = video_within_limits(ctx, b);
	int da, db;

	if (fa != fb)
		return fa;
	if (!fa)
		/* nothing fits the limits: take the smallest one */
		return compare_video_quality(ctx, a, b) < 0;

	da = stream_disposition_score(a);
	db = stream_disposition_score(b);
	if (da != db)
		return da > db;
	return compare_video_quality(ctx, a, b) > 0;
}

/* best video stream, optionally restricted to the given program */
static int32_t find_best_video_stream(const AVFormatContext *ctx, const AVProgram *prog)
{
	int32_t best = -1;
	uint32_t n, count = prog ? prog->nb_stream_indexes : ctx->nb_streams;

	for (n = 0; n < count; n++)
	{
		uint32_t idx = prog ? prog->stream_index[n] : n;
		AVStream *st;
		if (idx >= ctx->nb_streams)
			continue;
		st = ctx->streams[idx];
		if (!video_stream_usable(st))
			continue;
		if (best < 0 || video_stream_better(ctx, st, ctx->streams[best]))
			best = (int32_t)idx;
	}
	return best;
}

static int program_has_stream(const AVProgram *p, uint32_t idx)
{
	uint32_t m;
	for (m = 0; m < p->nb_stream_indexes; m++)
		if (p->stream_index[m] == idx)
			return 1;
	return 0;
}

static int program_has_media(const AVFormatContext *ctx, const AVProgram *p, enum AVMediaType type)
{
	uint32_t m;
	for (m = 0; m < p->nb_stream_indexes; m++)
		if (p->stream_index[m] < ctx->nb_streams &&
			get_codecpar(ctx->streams[p->stream_index[m]])->codec_type == type)
			return 1;
	return 0;
}

/*
 * Select program and video stream of an adaptive input.
 * HLS: every variant is a program -> take the program of the best video
 *      stream (or the highest bandwidth audio-only variant).
 * DASH: one program with all representations -> best video stream.
 */
static void select_best_adaptive_streams(uint32_t cAVIdx, AVFormatContext *ctx, int32_t initial)
{
	int32_t best_video = -1;
	int32_t best_prog = -1;
	uint32_t n;

	if (!initial && g_best_video_idx[cAVIdx] < (int32_t)ctx->nb_streams &&
		g_best_program_idx[cAVIdx] < (int32_t)ctx->nb_programs &&
		(g_best_video_idx[cAVIdx] >= 0 || g_best_program_idx[cAVIdx] >= 0))
	{
		return; /* keep the current selection */
	}

	if (g_sel_program_id > 0)
	{
		for (n = 0; n < ctx->nb_programs; n++)
		{
			if (ctx->programs[n]->id == g_sel_program_id && ctx->programs[n]->nb_stream_indexes)
			{
				best_prog = (int32_t)n;
				break;
			}
		}
	}

	best_video = find_best_video_stream(ctx, best_prog >= 0 ? ctx->programs[best_prog] : NULL);

	if (best_prog < 0 && ctx->nb_programs > 0)
	{
		int64_t best_bw = -1;
		for (n = 0; n < ctx->nb_programs; n++)
		{
			AVProgram *p = ctx->programs[n];
			int64_t bw;
			if (!p->nb_stream_indexes)
				continue;
			if (best_video >= 0 ? !program_has_stream(p, (uint32_t)best_video)
				: !program_has_media(ctx, p, AVMEDIA_TYPE_AUDIO))
				continue;
			bw = dict_int64(p->metadata, "variant_bitrate");
			if (bw > best_bw)
			{
				best_bw = bw;
				best_prog = (int32_t)n;
			}
		}
	}

	g_best_video_idx[cAVIdx] = best_video;
	g_best_program_idx[cAVIdx] = best_prog;

	if (best_video >= 0)
	{
		AVStream *st = ctx->streams[best_video];
		int w, h;
		video_stream_size(ctx, st, &w, &h);
		ffmpeg_printf(1, "cAVIdx[%d]: best video stream %d: %dx%d, bitrate %" PRId64 "%s\n", cAVIdx, best_video,
			w, h, stream_bitrate(ctx, st),
			video_within_limits(ctx, st) ? "" : " (above limits, nothing smaller available)");
	}
	if (best_prog >= 0)
	{
		ffmpeg_printf(1, "cAVIdx[%d]: best program %d (id %d), variant_bitrate %" PRId64 "\n", cAVIdx, best_prog,
			ctx->programs[best_prog]->id, dict_int64(ctx->programs[best_prog]->metadata, "variant_bitrate"));
	}
}

/* Language code for comparisons: codes from the ISO 639-2 local-use range
 * written as 'q' + two-letter code (e.g. "qde" for a German Dolby track)
 * count as that language. */
static const char *audio_base_lang(const char *l)
{
	if (l && l[0] == 'q' && strlen(l) == 3)
		return l + 1;
	return l;
}

static int audio_lang_matches(const AVDictionaryEntry *e, const char *lang)
{
	return e && e->value && !strcasecmp(audio_base_lang(e->value), audio_base_lang(lang));
}

/* > 0 if audio stream a is a better default than b */
static int audio_stream_better(const AVFormatContext *ctx, AVStream *a, AVStream *b, const char *lang)
{
	AVDictionaryEntry *la = av_dict_get(a->metadata, "language", NULL, 0);
	AVDictionaryEntry *lb = av_dict_get(b->metadata, "language", NULL, 0);
	int ma = lang ? audio_lang_matches(la, lang) : 1;
	int mb = lang ? audio_lang_matches(lb, lang) : 1;
	int da = stream_disposition_score(a);
	int db = stream_disposition_score(b);
	int ca = stream_audio_channels(a);
	int cb = stream_audio_channels(b);
	int64_t ba = stream_bitrate(ctx, a);
	int64_t bb = stream_bitrate(ctx, b);

	/* stay with the language of the first track, the frontend chooses
	 * the language itself; only pick the best rendition of it */
	if (ma != mb)
		return ma > mb;
	if (da != db)
		return da > db;
	if (ca != cb)
		return ca > cb;
	if (ba != bb)
		return ba > bb;
	/* same bitrate: prefer AC3 over AAC */
	return get_codecpar(a)->codec_id == AV_CODEC_ID_AC3 &&
	       get_codecpar(b)->codec_id == AV_CODEC_ID_AAC;
}

int32_t container_ffmpeg_update_tracks(Context_t *context, char *filename, int32_t initial)
{
	int32_t ret;

	if (terminating)
	{
		return cERR_CONTAINER_FFMPEG_NO_ERROR;
	}

	getMutex(__FILE__, __FUNCTION__, __LINE__);
	ret = updateTracksLocked(context, filename, initial);
	releaseMutex(__FILE__, __FUNCTION__, __LINE__);

	return ret;
}

/* The managers copy their track lists for other threads. The play thread
 * may add a track to a list or mark its tracks for a refresh; it does
 * that with the container mutex held, so a list is copied with it held
 * as well. */
void container_ffmpeg_tracks_lock(void)
{
	getMutex(__FILE__, __FUNCTION__, __LINE__);
}

void container_ffmpeg_tracks_unlock(void)
{
	releaseMutex(__FILE__, __FUNCTION__, __LINE__);
}

/* The track setup proper. Called with the container mutex held. */
static int32_t updateTracksLocked(Context_t *context, char *filename, int32_t initial)
{
	Track_t *currAudioTrack = NULL;
	Track_t *currSubtitleTrack = NULL;
	uint32_t addedVideoTracksCount = 0;

	if (initial)
	{
		hlsLateAudioCtx = -1;
		hlsLateAudioStream = -1;
	}

	if (initial && context->manager->subtitle)
	{
		context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &currSubtitleTrack);
	}

	if (context->manager->audio)
	{
		context->manager->audio->Command(context, MANAGER_GET_TRACK, &currAudioTrack);
	}

	if (context->manager->video)
	{
		context->manager->video->Command(context, MANAGER_INIT_UPDATE, NULL);
	}

	if (context->manager->audio)
	{
		context->manager->audio->Command(context, MANAGER_INIT_UPDATE, NULL);
	}

#if 0
	if (context->manager->subtitle)
	{
		context->manager->subtitle->Command(context, MANAGER_INIT_UPDATE, NULL);
	}
#endif

	ffmpeg_printf(20, "dump format\n");
	if ((avContextTab[0] != NULL) && (FFMPEG_DEBUG_LEVEL > 0))
		av_dump_format(avContextTab[0], 0, filename, 0);

	uint32_t cAVIdx = 0;

	for (cAVIdx = 0; cAVIdx < IPTV_AV_CONTEXT_MAX_NUM; cAVIdx += 1)
	{
		if (NULL == avContextTab[cAVIdx])
		{
			break;
		}
		AVFormatContext *avContext = avContextTab[cAVIdx];
		uint32_t *stream_index = NULL;
		uint32_t nb_stream_indexes = 0;
		int32_t best_video_idx = -1;
		int32_t is_adaptive = isAdaptiveInput(avContext);

		if (initial)
		{
			hlsInitialStreams[cAVIdx] = avContext->nb_streams;
			hlsPlaylistCount[cAVIdx] = 0;
		}
		hlsNotePlaylists(cAVIdx);

		ffmpeg_printf(1, "cAVIdx[%d]: number of streams: %d\n", cAVIdx, avContext->nb_streams);

		if (is_adaptive)
		{
			set_video_limits(context->playback);
			select_best_adaptive_streams(cAVIdx, avContext, initial);
			best_video_idx = g_best_video_idx[cAVIdx];
			if (g_best_program_idx[cAVIdx] >= 0)
			{
				AVProgram *p = avContext->programs[g_best_program_idx[cAVIdx]];
				stream_index = p->stream_index;
				nb_stream_indexes = p->nb_stream_indexes;
			}
		}
		else if (avContext->nb_programs > 0)
		{
			uint32_t n = 0;
			int64_t best_bitrate = -1;
			ffmpeg_printf(1, "cAVIdx[%d]: stream with multi programs: num of programs %d\n", cAVIdx, avContext->nb_programs);
			for (n = 0; n < avContext->nb_programs; n++)
			{
				AVProgram *p = avContext->programs[n];
				if (p->nb_stream_indexes)
				{
					if (g_sel_program_id > 0)
					{
						if (g_sel_program_id == p->id)
						{
							stream_index = p->stream_index;
							nb_stream_indexes = p->nb_stream_indexes;
							ffmpeg_printf(1, "cAVIdx[%d]: select PROGRAM ID: %d\n", cAVIdx, (int32_t)p->id);
							break;
						}
					}
					else
					{
						/* the HLS demuxer makes one program per variant of
						 * the master playlist, in the order of the playlist,
						 * which need not start with the best one: take the
						 * program with the highest variant bitrate. Without
						 * bitrates (e.g. a TS with several programs) this is
						 * the first program with video of a known width, as
						 * before. A live HLS stream is not probed (no
						 * avformat_find_stream_info), so the width of its
						 * video may still be unknown: with a variant bitrate
						 * a video stream is enough. Only video that
						 * isVideoWithEncoding accepts counts: a variant of a
						 * codec without an encoding, or an audio variant with
						 * a cover picture, would otherwise displace the
						 * others. */
						AVDictionaryEntry *e = av_dict_get(p->metadata, "variant_bitrate", NULL, 0);
						int64_t bitrate = e ? strtoll(e->value, NULL, 10) : 0;
						uint32_t m = 0;
						if (bitrate <= best_bitrate)
							continue;
						for (m = 0; m < p->nb_stream_indexes; m++)
						{
							AVStream *s = avContext->streams[p->stream_index[m]];
							if (isVideoWithEncoding(s) && (bitrate > 0 || get_codecpar(s)->width > 0))
							{
								ffmpeg_printf(1, "cAVIdx[%d]: PROGRAM ID: %d, width [%d], bitrate %lld\n", cAVIdx, (int32_t)p->id, (int32_t)get_codecpar(s)->width, (long long)bitrate);
								stream_index = p->stream_index;
								nb_stream_indexes = p->nb_stream_indexes;
								best_bitrate = bitrate;
								break;
							}
						}
					}
				}
			}
		}
		uint32_t i = 0;
		for (i = 0; i < avContext->nb_chapters; i++)
		{
			Track_t track;
			memset(&track, 0, sizeof(track));
			AVChapter *ch = avContext->chapters[i];
			AVDictionaryEntry *title = av_dict_get(ch->metadata, "title", NULL, 0);
			int chstart = ch->start * av_q2d(ch->time_base);
			int chend = ch->end * av_q2d(ch->time_base);
			char str[256];
			if (title)
				snprintf(str, sizeof(str), "%s (%d - %d)", title->value, chstart, chend);
			else
				snprintf(str, sizeof(str), "%d (%d - %d)", i + 1, chstart, chend);
			chstart = (double) 1000 * ch->start * av_q2d(ch->time_base);
			track.Name      = str;
			track.Encoding  = "chapter";
			track.Id        = avContext->nb_streams + i;
			track.chapter_start = chstart;
			track.chapter_end = chend;
			if (context->manager->chapter)
			{
				ffmpeg_printf(1, "chapter[%d]: MANAGER_ADD track chapter\n", i);
				if (context->manager->chapter->Command(context, MANAGER_ADD, &track) < 0)
				{
					/* konfetti: fixme: is this a reason to return with error? */
					ffmpeg_err("failed to add track %d\n", i);
				}
			}
		}

		uint32_t n = 0;
		for (n = 0; n < avContext->nb_streams; n++)
		{
			Track_t track;
			AVStream *stream = avContext->streams[n];
			int32_t version = 0;
			char *encoding = NULL;

			if (!initial && n >= hlsInitialStreams[cAVIdx] && hlsByType &&
				!((int32_t)cAVIdx == hlsLateAudioCtx && (int32_t)n == hlsLateAudioStream))
			{
				/* A stream that came up after the open carries a later section
				 * of the same programme. The play thread hands the running
				 * tracks over to it; as a track of its own it would only
				 * double them, and its discard flag is the play thread's.
				 * The exception is the stream the play thread got a track
				 * for because the input had no sound until then. */
				continue;
			}

			if (nb_stream_indexes > 0 && stream_index != NULL)
			{
				uint32_t isStreamFromSelProg = 0;
				uint32_t m = 0;
				for (m = 0; m < nb_stream_indexes; m++)
				{
					if (n == stream_index[m])
					{
						isStreamFromSelProg = 1;
						break;
					}
				}

				if (!isStreamFromSelProg)
				{
					stream->discard = AVDISCARD_ALL;
					ffmpeg_printf(1, "cAVIdx[%d]: add DISCARD flag to  stream index[%d]\n", cAVIdx, stream->index);
					continue; // skip this stream
				}
			}

			encoding = Codec2Encoding((int32_t)get_codecpar(stream)->codec_id, (int32_t)get_codecpar(stream)->codec_type, \
				(uint8_t *)get_codecpar(stream)->extradata, \
				(int)get_codecpar(stream)->extradata_size, \
				(int)get_codecpar(stream)->profile, &version);

			if (encoding != NULL && !strncmp(encoding, "A_IPCM", 6) && insert_pcm_as_lpcm)
			{
				encoding = "A_LPCM";
			}

			if (encoding != NULL)
			{
				ffmpeg_printf(1, "%d. encoding = %s - version %d\n", n, encoding, version);
			}


			/* some values in track are unset and therefor copyTrack segfaults.
			 * so set it by default to NULL!
			 */
			memset(&track, 0, sizeof(track));
			track.AVIdx = cAVIdx;

			switch (get_codecpar(stream)->codec_type)
			{
				case AVMEDIA_TYPE_VIDEO:
					ffmpeg_printf(10, "CODEC_TYPE_VIDEO %d\n", get_codecpar(stream)->codec_type);
					// do not discard any stream from second context
					stream->discard = cAVIdx == 0 ? AVDISCARD_ALL : AVDISCARD_DEFAULT; /* by default we discard all video streams */

					if (best_video_idx >= 0 && (int32_t)n != best_video_idx)
					{
						/* other variant/representation of an adaptive stream: do not download it */
						stream->discard = AVDISCARD_ALL;
						ffmpeg_printf(1, "cAVIdx[%d]: skip video stream %d, using best stream %d\n", cAVIdx, n, best_video_idx);
						break;
					}

					if (encoding != NULL)
					{
						track.type           = eTypeES;
						track.version        = version;

						track.width          = get_codecpar(stream)->width;
						track.height         = get_codecpar(stream)->height;

						/* We will return here PAR (Pixel Aspect Ratio) client need to calculate DAR(Display Aspect Ratio)
						 * example: PAR 64:45 DAR 16:9
						 *          Resolution 720x576
						 * Display aspect ratio = (720*64)/(576*45) = 16/9
						 * 0:1 is the value for invalid/unset aspect ratio -> https://trac.ffmpeg.org/ticket/3798
						 */
						track.aspect_ratio_num = stream->sample_aspect_ratio.num;
						track.aspect_ratio_den = stream->sample_aspect_ratio.den;

						if (track.aspect_ratio_num == 0 || track.aspect_ratio_den == 0)
						{
							track.aspect_ratio_num = get_codecpar(stream)->sample_aspect_ratio.num;
							track.aspect_ratio_den = get_codecpar(stream)->sample_aspect_ratio.den;
						}

						track.extraData      = get_codecpar(stream)->extradata;
						track.extraSize      = get_codecpar(stream)->extradata_size;

						track.aacbuf         = 0;
						track.have_aacheader = -1;

						AVRational rateRational = get_frame_rate(stream);
						if (rateRational.den != 0)
						{
							track.frame_rate = (uint32_t)(1000 * (int64_t)(rateRational.num) / (int64_t)(rateRational.den));
						}

						/* fixme: revise this */

						if (track.frame_rate < 23970)
						{
							track.TimeScale = 1001;
						}
						else
						{
							track.TimeScale = 1000;
						}

						ffmpeg_printf(10, "bit_rate       [%" PRId64 "]\n", get_codecpar(stream)->bit_rate);
						ffmpeg_printf(10, "time_base.den  [%d]\n", stream->time_base.den);
						ffmpeg_printf(10, "time_base.num  [%d]\n", stream->time_base.num);
						ffmpeg_printf(10, "width          [%d]\n", get_codecpar(stream)->width);
						ffmpeg_printf(10, "height         [%d]\n", get_codecpar(stream)->height);
						ffmpeg_printf(10, "frame_rate num [%d]\n", rateRational.num);
						ffmpeg_printf(10, "frame_rate den [%d]\n", rateRational.den);

						ffmpeg_printf(10, "frame_rate     [%u]\n", track.frame_rate);
						ffmpeg_printf(10, "TimeScale      [%d]\n", track.TimeScale);

						track.Name      = "und";
						track.Encoding  = encoding;
						track.stream    = stream;
						track.Id        = stream_track_id(cAVIdx, avContext, stream);

						track.duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
						if (stream->duration == AV_NOPTS_VALUE || strncmp(avContext->iformat->name, "dash", 4) == 0)
						{
							ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
							track.duration = (int64_t) avContext->duration / 1000;
						}

						ffmpeg_printf(10, "duration       [%lld]\n", track.duration);

						if (context->manager->video)
						{
							if (get_codecpar(stream)->codec_id == AV_CODEC_ID_MPEG4)
							{
								track.avCodecCtx = wrapped_avcodec_get_context(cAVIdx, stream);
							}
							ffmpeg_printf(1, "cAVIdx[%d]: MANAGER_ADD track VIDEO\n", cAVIdx);
							if (context->manager->video->Command(context, MANAGER_ADD, &track) < 0)
							{
								/* konfetti: fixme: is this a reason to return with error? */
								ffmpeg_err("failed to add track %d\n", n);
							}
							else
							{
								if (addedVideoTracksCount == 0) /* at now we can handle only first video track */
								{
									stream->discard = AVDISCARD_DEFAULT;
								}
								addedVideoTracksCount += 1;
							}
						}
					}
					else
					{
						ffmpeg_err("codec type video but codec unknown %d\n", get_codecpar(stream)->codec_id);
					}
					break;
				case AVMEDIA_TYPE_AUDIO:
					ffmpeg_printf(10, "CODEC_TYPE_AUDIO %d\n", get_codecpar(stream)->codec_type);
					// do not discard any stream from second context
					stream->discard = cAVIdx == 0 ? AVDISCARD_ALL : AVDISCARD_DEFAULT;

					if (encoding != NULL)
					{
						AVDictionaryEntry *lang;
						track.type = eTypeES;

						lang = av_dict_get(stream->metadata, "language", NULL, 0);

						track.Name = lang ? lang->value : "und";

						ffmpeg_printf(10, "Language %s\n", track.Name);

						track.Encoding       = encoding;
						track.stream         = stream;
						track.Id             = stream_track_id(cAVIdx, avContext, stream);
						track.aacbuf         = 0;
						track.have_aacheader = -1;

						track.duration       = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);

						if (stream->duration == AV_NOPTS_VALUE)
						{
							ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
							track.duration = (int64_t) avContext->duration / 1000;
						}

						if (!strncmp(encoding, "A_IPCM", 6) || !strncmp(encoding, "A_LPCM", 6))
						{
							track.inject_as_pcm = 1;
							track.avCodecCtx = wrapped_avcodec_get_context(cAVIdx, stream);
							if (track.avCodecCtx)
							{
								ffmpeg_printf(10, " Handle inject_as_pcm = %d\n", track.inject_as_pcm);

#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(59, 0, 100)
								AVCodec *codec = avcodec_find_decoder(get_codecpar(stream)->codec_id);
#else
								const AVCodec *codec = avcodec_find_decoder(get_codecpar(stream)->codec_id);
#endif

								/* the stored context of a stream is opened once, later
								 * track updates find it open */
								int errorCode = codec ?
										(avcodec_is_open(track.avCodecCtx) ? 0 : avcodec_open2(track.avCodecCtx, codec, NULL)) :
										AVERROR_DECODER_NOT_FOUND;
								if (codec != NULL && !errorCode)
								{
									ffmpeg_printf(10, "AVCODEC__INIT__SUCCESS\n");
								}
								else
								{
									ffmpeg_printf(10, "AVCODEC__INIT__FAILED error[%d]\n", errorCode);
								}
							}
						}
						else if (!strncmp(encoding, "A_PCM", 5))
						{
							track.inject_raw_pcm = 1;
						}
						else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC_LATM)
						{
							const char marker[] = "LATM";
							track.aacbuflen = sizeof(marker) / sizeof(char);
							track.aacbuf = malloc(track.aacbuflen);
							memcpy(track.aacbuf, marker, track.aacbuflen);

							ffmpeg_printf(10, "AV_CODEC_ID_AAC_LATM no extradata ACC header should be available in each frame\n");
							track.have_aacheader = 1;
						}
						else if (!strncmp(encoding, "A_AAC_LATM", 10))
						{
							ffmpeg_printf(10, "AV_CODEC_ID_AAC_LATM extradata will be used in aac writter\n");
						}
						else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC)
						{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 37, 100)
							int audio_channels = get_codecpar(stream)->ch_layout.nb_channels;
#else
							int audio_channels = get_codecpar(stream)->channels;
#endif

							if (aac_debug_enabled())
							{
								const char *iformat_name = (avContext->iformat && avContext->iformat->name) ? avContext->iformat->name : "";
								ffmpeg_printf(1, "AAC track ctx=%d stream=%d iformat=%s hls=%d mpegts=%d extradata_size=%d sample_rate=%d channels=%d profile=%d\n",
									(int)cAVIdx,
									stream->index,
									iformat_name,
									isHlsInput(avContext),
									strstr(iformat_name, "mpegts") != NULL,
									get_codecpar(stream)->extradata_size,
									get_codecpar(stream)->sample_rate,
									audio_channels,
									get_codecpar(stream)->profile);
							}
							ffmpeg_printf(10, "Create AAC ExtraData\n");
							ffmpeg_printf(10, "get_codecpar(stream)->extradata_size %d\n", get_codecpar(stream)->extradata_size);
							//Hexdump(get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);

							/*  extradata:
							    13 10 56 e5 9d 48 00 (anderen cops)
							    object_type: 00010 2 = LC
							    sample_rate: 011 0 6 = 24000
							    chan_config: 0010 2 = Stereo
							    000 0
							    1010110 111 = 0x2b7
							    00101 = SBR
							    1
							    0011 = 48000
							    101 01001000 = 0x548
							    ps = 0
							    0000000
							*/

							int32_t object_type = 2; // LC
							int32_t sample_index = aac_get_sample_rate_index(get_codecpar(stream)->sample_rate);
							int32_t chan_config = get_chan_config(audio_channels);
							if (aac_debug_enabled())
							{
								ffmpeg_printf(1, "aac object_type %d\n", object_type);
								ffmpeg_printf(1, "aac sample_index %d\n", sample_index);
								ffmpeg_printf(1, "aac chan_config %d\n", chan_config);
							}

							int off = -1;
							if (get_codecpar(stream)->extradata_size >= 2)
							{
								MPEG4AudioConfig m4ac;
								off = avpriv_mpeg4audio_get_config(&m4ac, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size * 8, 1);
								if (off >= 0)
								{
									object_type  = m4ac.object_type;
									sample_index = m4ac.sampling_index;
									if (sample_index == 0x0f)
									{
										sample_index = aac_get_sample_rate_index(m4ac.sample_rate);
									}
									chan_config  = m4ac.chan_config;
								}
							}

							if (aac_debug_enabled())
							{
								ffmpeg_printf(1, "aac object_type %d\n", object_type);
								ffmpeg_printf(1, "aac sample_index %d\n", sample_index);
								ffmpeg_printf(1, "aac chan_config %d\n", chan_config);
							}

							if (sample_index >= 13 || (chan_config == 0 && off < 0))
							{
								/*
								 * FFmpeg may not have probed MPEG-TS/HLS codecpar yet. A generated
								 * header with a reserved sample index or unknown channel config can
								 * mute hardware decoders, so keep the marker and require inline ADTS.
								 */
								track.aacbuflen = sizeof(ADTS_MARKER);
								track.aacbuf = malloc(track.aacbuflen);
								memcpy(track.aacbuf, ADTS_MARKER, track.aacbuflen);
								track.have_aacheader = 1;
								if (aac_debug_enabled())
								{
									ffmpeg_printf(1, "AAC track fallback to inline ADTS ctx=%d stream=%d sample_index=%d chan_config=%d off=%d\n",
										(int)cAVIdx,
										stream->index,
										sample_index,
										chan_config,
										off);
								}
							}
							else
							{
								if (off >= 0 && chan_config == 0)   // channel config must be send in the inband PCE
								{
									track.aacbuf = malloc(AAC_HEADER_LENGTH + MAX_PCE_SIZE);

									GetBitContext gb;
									PutBitContext pb;
									init_put_bits(&pb, track.aacbuf + AAC_HEADER_LENGTH, MAX_PCE_SIZE);
									init_get_bits8(&gb, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);
									skip_bits_long(&gb, off + 3);

									put_bits(&pb, 3, 5); //ID_PCE
									track.aacbuflen = AAC_HEADER_LENGTH + (avpriv_copy_pce_data(&pb, &gb) + 3) / 8;
									flush_put_bits(&pb);
								}
								else
								{
									track.aacbuflen = AAC_HEADER_LENGTH;
									track.aacbuf = malloc(AAC_HEADER_LENGTH + 1);
								}

								// https://wiki.multimedia.cx/index.php/ADTS
								object_type -= 1; //ADTS - profile, the MPEG-4 Audio Object Type minus 1

								track.aacbuf[0] = 0xFF;
								track.aacbuf[1] = 0xF1;
								//track.aacbuf[1] |=0x8;
								track.aacbuf[2] = ((object_type & 0x03) << 6)  | (sample_index << 2) | ((chan_config >> 2) & 0x01);
								track.aacbuf[3] = (chan_config & 0x03) << 6;
								//track.aacbuf[3]|= 0x10;
								track.aacbuf[4] = 0x00;
								track.aacbuf[5] = 0x1F;
								track.aacbuf[6] = 0xFC;

								//printf("AAC_HEADER -> ");
								//Hexdump(track.aacbuf,7);
								track.have_aacheader = 1;
							}
						}
#ifdef __sh__
						else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAV1 ||
							get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAV2 ||
							get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAPRO ||
							get_codecpar(stream)->codec_id == AV_CODEC_ID_WMALOSSLESS) //if (get_codecpar(stream)->extradata_size > 0)
						{
							ffmpeg_printf(10, "Create WMA ExtraData\n");

							// type_specific_data
							uint16_t codec_id = 0;
							switch (get_codecpar(stream)->codec_id)
							{
								//TODO: What code for lossless ?
								case AV_CODEC_ID_WMALOSSLESS:
									codec_id = 0x163; // WMA_LOSSLESS
									break;
								case AV_CODEC_ID_WMAPRO:
									codec_id = 0x162; // WMA_VERSION_9_PRO
									break;
								case AV_CODEC_ID_WMAV2:
									codec_id = 0x161; // WMA_VERSION_2_9
									break;
								case AV_CODEC_ID_WMAV1:
								default:
									codec_id = 0x160; // WMA_VERSION_1
									break;
							}

							track.aacbuflen = 104 + get_codecpar(stream)->extradata_size;
							track.aacbuf = malloc(track.aacbuflen);
							memset(track.aacbuf, 0, track.aacbuflen);

							uint8_t ASF_Stream_Properties_Object[16] =
							{0x91, 0x07, 0xDC, 0xB7, 0xB7, 0xA9, 0xCF, 0x11, 0x8E, 0xE6, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65};

							memcpy(track.aacbuf + 0, ASF_Stream_Properties_Object, 16); // ASF_Stream_Properties_Object
							memcpy(track.aacbuf + 16, &track.aacbuflen, 4); //FrameDateLength

							uint32_t sizehi = 0;
							memcpy(track.aacbuf + 20, &sizehi, 4); // sizehi (not used)

							uint8_t ASF_Audio_Media[16] =
							{0x40, 0x9E, 0x69, 0xF8, 0x4D, 0x5B, 0xCF, 0x11, 0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B};

							memcpy(track.aacbuf + 24, ASF_Audio_Media, 16); //ASF_Audio_Media

							uint8_t ASF_Audio_Spread[16] =
							{0x50, 0xCD, 0xC3, 0xBF, 0x8F, 0x61, 0xCF, 0x11, 0x8B, 0xB2, 0x00, 0xAA, 0x00, 0xB4, 0xE2, 0x20};

							memcpy(track.aacbuf + 40, ASF_Audio_Spread, 16); //ASF_Audio_Spread

							memset(track.aacbuf + 56, 0, 4); // time_offset (not used)
							memset(track.aacbuf + 60, 0, 4); // time_offset_hi (not used)

							uint8_t type_specific_data_length = 18 + get_codecpar(stream)->extradata_size;
							memcpy(track.aacbuf + 64, &type_specific_data_length, 4); //type_specific_data_length

							uint8_t error_correction_data_length = 8;
							memcpy(track.aacbuf + 68, &error_correction_data_length, 4); //error_correction_data_length

							uint16_t flags = 1; // stream_number
							memcpy(track.aacbuf + 72, &flags, 2); //flags

							uint32_t reserved = 0;
							memcpy(track.aacbuf + 74, &reserved, 4); // reserved

							memcpy(track.aacbuf + 78, &codec_id, 2); //codec_id

							uint16_t number_of_channels = get_codecpar(stream)->channels;
							memcpy(track.aacbuf + 80, &number_of_channels, 2); //number_of_channels

							uint32_t samples_per_second = get_codecpar(stream)->sample_rate;
							ffmpeg_printf(1, "samples_per_second = %d\n", samples_per_second);
							memcpy(track.aacbuf + 82, &samples_per_second, 4); //samples_per_second

							uint32_t average_number_of_bytes_per_second = get_codecpar(stream)->bit_rate / 8;
							ffmpeg_printf(1, "average_number_of_bytes_per_second = %d\n", average_number_of_bytes_per_second);
							memcpy(track.aacbuf + 86, &average_number_of_bytes_per_second, 4); //average_number_of_bytes_per_second

							uint16_t block_alignment = get_codecpar(stream)->block_align;
							ffmpeg_printf(1, "block_alignment = %d\n", block_alignment);
							memcpy(track.aacbuf + 90, &block_alignment, 2); //block_alignment

#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
							enum AVSampleFormat sample_fmt = get_codecpar(stream)->format;
#else
							enum AVSampleFormat sample_fmt = get_codecpar(stream)->sample_fmt;
#endif
							uint16_t bits_per_sample = sample_fmt >= 0 ? (sample_fmt + 1) * 8 : 8;
							ffmpeg_printf(1, "bits_per_sample = %d (%d)\n", bits_per_sample, sample_fmt);
							memcpy(track.aacbuf + 92, &bits_per_sample, 2); //bits_per_sample

							memcpy(track.aacbuf + 94, &get_codecpar(stream)->extradata_size, 2); //bits_per_sample

							memcpy(track.aacbuf + 96, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);
							ffmpeg_printf(1, "aacbuf:\n");

							track.have_aacheader = 1;
						}
#endif
						if (context->manager->audio)
						{
							ffmpeg_printf(1, "cAVIdx[%d]: MANAGER_ADD track AUDIO\n", cAVIdx);
							if (context->manager->audio->Command(context, MANAGER_ADD, &track) < 0)
							{
								if (track.aacbuf)
								{
									free(track.aacbuf);
									track.aacbuf = NULL;
								}
								/* konfetti: fixme: is this a reason to return with error? */
								ffmpeg_err("failed to add track %d\n", n);
							}
						}
					}
					else //encoding != NULL
					{
						ffmpeg_err("codec type audio but codec unknown %d\n", get_codecpar(stream)->codec_id);
					}
					break;
				case AVMEDIA_TYPE_SUBTITLE:
				{
					if (get_codecpar(stream)->codec_id != AV_CODEC_ID_SSA &&
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(55, 3, 100)
						get_codecpar(stream)->codec_id != AV_CODEC_ID_ASS &&
#endif
						get_codecpar(stream)->codec_id != AV_CODEC_ID_SUBRIP &&
						get_codecpar(stream)->codec_id != AV_CODEC_ID_TEXT &&
						get_codecpar(stream)->codec_id != AV_CODEC_ID_SRT &&
						get_codecpar(stream)->codec_id != AV_CODEC_ID_WEBVTT &&
						((get_codecpar(stream)->codec_id != AV_CODEC_ID_HDMV_PGS_SUBTITLE &&
								get_codecpar(stream)->codec_id != AV_CODEC_ID_DVB_SUBTITLE &&
								get_codecpar(stream)->codec_id != AV_CODEC_ID_XSUB) ||
							!GetGraphicSubPath() || !GetGraphicSubPath()[0]))
					{
						ffmpeg_printf(10, "subtitle with not supported codec codec_id[%u]\n", (uint32_t)get_codecpar(stream)->codec_id);
						/* not shown anyway: do not download it (e.g. DASH/HLS TTML tracks) */
						stream->discard = AVDISCARD_ALL;
					}
					else if (initial && context->manager->subtitle)
					{
						AVDictionaryEntry *lang = NULL;
						memset(&track, 0, sizeof(track));

						ffmpeg_printf(10, "CODEC_TYPE_SUBTITLE %d\n", get_codecpar(stream)->codec_type);

						lang = av_dict_get(stream->metadata, "language", NULL, 0);

						track.Name = lang ? lang->value : "und";

						ffmpeg_printf(10, "Language %s\n", track.Name);

						track.Encoding       = encoding;
						track.stream         = stream;
						track.Id             = stream_track_id(cAVIdx, avContext, stream);
						track.duration       = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);

						if (stream->duration == AV_NOPTS_VALUE)
						{
							ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
							track.duration = (int64_t) avContext->duration / 1000;
						}
						ffmpeg_printf(1, "subtitle codec %d\n", get_codecpar(stream)->codec_id);
						ffmpeg_printf(1, "subtitle width %d\n", get_codecpar(stream)->width);
						ffmpeg_printf(1, "subtitle height %d\n", get_codecpar(stream)->height);
						ffmpeg_printf(1, "subtitle stream %p\n", stream);

						ffmpeg_printf(10, "FOUND SUBTITLE %s\n", track.Name);

						if (context->manager->subtitle->Command(context, MANAGER_ADD, &track) < 0)
						{
							ffmpeg_err("failed to add subtitle track %d\n", n);
						}
					}
					break;
				}
				case AVMEDIA_TYPE_UNKNOWN:
				case AVMEDIA_TYPE_DATA:
				case AVMEDIA_TYPE_ATTACHMENT:
				case AVMEDIA_TYPE_NB:
				default:
					/* not discarded while FFmpeg may still find its codec,
					 * see unprobed_stream_ended() */
					if (get_codecpar(stream)->codec_id == AV_CODEC_ID_NONE)
					{
						ffmpeg_printf(10, "stream %d: codec not known yet, left open for probing\n", stream->index);
						break;
					}
					stream->discard = AVDISCARD_ALL;
					ffmpeg_err("not handled or unknown codec_type %d\n", get_codecpar(stream)->codec_type);
					break;
			}
		} /* for */
	}

	if (context->manager->audio)
	{
		Track_t *Tracks = NULL;
		int32_t TrackCount = 0;
		int32_t selTrackIdx = -1;

		context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
		context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
		if (Tracks && TrackCount)
		{
			int32_t i;
			int32_t foundCurrent = 0;
			for (i = 0; i < TrackCount; ++i)
			{
				if (Tracks[i].pending || Tracks[i].Id < 0)
					continue;

				if (selTrackIdx == -1)
					selTrackIdx = i;

				if (currAudioTrack && currAudioTrack->Id == Tracks[i].Id)
				{
					selTrackIdx = i;
					foundCurrent = 1;
					break;
				}
			}

			if (!foundCurrent && selTrackIdx > -1 && Tracks[selTrackIdx].stream &&
				Tracks[selTrackIdx].AVIdx >= 0 && Tracks[selTrackIdx].AVIdx < IPTV_AV_CONTEXT_MAX_NUM &&
				isAdaptiveInput(avContextTab[Tracks[selTrackIdx].AVIdx]))
			{
				/* like ffmpeg: take the best rendition (default disposition,
				 * channels, bandwidth) of the first track's language */
				AVDictionaryEntry *lang = av_dict_get(((AVStream *)Tracks[selTrackIdx].stream)->metadata, "language", NULL, 0);
				const char *first_lang = lang ? lang->value : NULL;
				int32_t first = selTrackIdx;

				for (i = first + 1; i < TrackCount; ++i)
				{
					if (Tracks[i].pending || Tracks[i].Id < 0 || !Tracks[i].stream ||
						Tracks[i].AVIdx != Tracks[first].AVIdx)
						continue;

					if (audio_stream_better(avContextTab[Tracks[i].AVIdx], (AVStream *)Tracks[i].stream,
						(AVStream *)Tracks[selTrackIdx].stream, first_lang))
						selTrackIdx = i;
				}

				if (selTrackIdx != first)
				{
					ffmpeg_printf(1, "best audio track Id %d instead of first Id %d\n", Tracks[selTrackIdx].Id, Tracks[first].Id);
				}
			}

			if (selTrackIdx > -1)
			{
				((AVStream *)Tracks[selTrackIdx].stream)->discard = AVDISCARD_DEFAULT;
				if (!currAudioTrack || currAudioTrack->Id != Tracks[selTrackIdx].Id)
				{
					context->manager->audio->Command(context, MANAGER_SET, &Tracks[selTrackIdx].Id);
				}
			}
		}
	}

	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_play(Context_t *context)
{
	int32_t error = 0;
	int32_t ret = 0;
	pthread_attr_t attr;

	ffmpeg_printf(10, "\n");

	if (context && context->playback && context->playback->isPlaying)
	{
		ffmpeg_printf(10, "is Playing\n");
	}
	else
	{
		ffmpeg_printf(10, "is NOT Playing\n");
	}

	if (hasPlayThreadStarted == 0)
	{
		pthread_attr_init(&attr);
		pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

		/* set before the thread runs, it clears the flag as its last step */
		hasPlayThreadStarted = 1;
		/* none pending from an earlier playback */
		__atomic_store_n(&switchAudioPending, 0, __ATOMIC_SEQ_CST);
		if ((error = pthread_create(&PlayThread, &attr, (void *)&FFMPEGThread, context)) != 0)
		{
			ffmpeg_printf(10, "Error creating thread, error:%d:%s\n", error, strerror(error));
			hasPlayThreadStarted = 0;
			ret = cERR_CONTAINER_FFMPEG_ERR;
		}
		else
		{
			ffmpeg_printf(10, "Created thread\n");
		}
	}
	else
	{
		ffmpeg_printf(10, "A thread already exists!\n");
		ret = cERR_CONTAINER_FFMPEG_ERR;
	}

	ffmpeg_printf(10, "exiting with value %d\n", ret);

	return ret;
}

static int32_t container_ffmpeg_stop(Context_t *context)
{
	int32_t ret = cERR_CONTAINER_FFMPEG_NO_ERROR;
	int32_t wait_time = 50;
	/* we give 5s max. to close otherwise we will force close
	 * in this case, ffmpeg thread will not be terminated
	 * and causes in most cases a segfault
	 */

	ffmpeg_printf(10, "\n");

	if (context->playback)
	{
		context->playback->isPlaying = 0;
	}

	while ((hasPlayThreadStarted != 0) && (--wait_time) > 0)
	{
		ffmpeg_printf(10, "Waiting for ffmpeg thread to terminate itself, will try another %d times\n", wait_time);
		usleep(100000);
	}

	if (wait_time == 0)
	{
		/* force close */
		ffmpeg_err("Timeout waiting for thread!\n");

		ret = cERR_CONTAINER_FFMPEG_ERR;
		/* to speed up close - we are in separate process for the moment this process will
		 * be closed and whole resources will be free by the system
		 */
		return ret;
	}

	hasPlayThreadStarted = 0;
	container_ffmpeg_release();

	ffmpeg_printf(10, "ret %d\n", ret);
	return ret;
}

/* Frees what the player thread worked on. The thread calls this on its way
 * out, container_ffmpeg_stop() once the thread has ended. */
static void container_ffmpeg_release(void)
{
	terminating = 1;

	getMutex(__FILE__, __FUNCTION__, __LINE__);

	free_all_stored_avcodec_context();

	uint32_t i = 0;
	for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i += 1)
	{
		track_ids_reset(i);
		if (cdmTab[i] != NULL)
		{
			container_drm_cdm_close(cdmTab[i]);
			cdmTab[i] = NULL;
		}
		if (avContextTab[i] != NULL)
		{
#ifdef USE_CUSTOM_IO
			if (use_custom_io[i] != 0)
			{
				/*
				 * Free custom IO independently to avoid segfault/bus error
				 * avformat_close_input do not expect custom io, so it try
				 * to release incorrectly
				 */
				CustomIOCtx_t *io = (CustomIOCtx_t *)avContextTab[i]->pb->opaque;
				if (io->pFile)
					fclose(io->pFile);
				if (io->pMoovFile)
					fclose(io->pMoovFile);
				if (custom_io_tab[i] != NULL)
				{
					free(custom_io_tab[i]);
					custom_io_tab[i] = NULL;
				}
				av_freep(&(avContextTab[i]->pb->buffer));
				av_freep(&(avContextTab[i]->pb));
				use_custom_io[i] = 0;
			}
#else
			av_freep(&(avContextTab[i]->pb->buffer));
			av_freep(&(avContextTab[i]->pb));
#endif
			avformat_close_input(&avContextTab[i]);
			avContextTab[i] = NULL;
		}
		else
		{
			break;
		}
	}

	if (g_avio_opts != NULL)
	{
		av_dict_free(&g_avio_opts);
	}

	avformat_network_deinit();
	ffmpeg_buf_free();

	releaseMutex(__FILE__, __FUNCTION__, __LINE__);
}

static int32_t container_ffmpeg_seek_bytes(off_t pos)
{
	int32_t flag = AVSEEK_FLAG_BYTE;
	off_t current_pos = avio_tell(avContextTab[0]->pb);

	ffmpeg_printf(20, "seeking to position %" PRId64 " (bytes)\n", pos);

	if (current_pos > pos)
	{
		flag |= AVSEEK_FLAG_BACKWARD;
	}

	if (avformat_seek_file(avContextTab[0], -1, INT64_MIN, pos, INT64_MAX, flag) < 0)
	{
		ffmpeg_err("Error seeking\n");
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	ffmpeg_printf(30, "current_pos after seek %" PRId64 "\n", avio_tell(avContextTab[0]->pb));

	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_seek(Context_t *context, int64_t sec, uint8_t absolute)
{
	Track_t *videoTrack = NULL;
	Track_t *audioTrack = NULL;
//	Track_t *current = NULL;
	seek_target_flag = 0;

	sec *= AV_TIME_BASE;

	if (!absolute)
	{
		ffmpeg_printf(10, "seeking %" PRId64 " sec\n", sec / AV_TIME_BASE);
		if (sec == 0)
		{
			ffmpeg_err("sec = 0 ignoring\n");
			return cERR_CONTAINER_FFMPEG_ERR;
		}
		else
		{
			int64_t currPts = -1;
			int32_t ret = context->playback->Command(context, PLAYBACK_PTS, &currPts);
			if (ret != 0)
			{
				ffmpeg_err("fail to get current PTS\n");
				return cERR_CONTAINER_FFMPEG_ERR;
			}
			sec += (currPts / 90000 * AV_TIME_BASE);
		}

		if (sec < 0)
		{
			sec = 0;
		}
	}

	ffmpeg_printf(10, "goto %" PRId64 " sec\n", sec / AV_TIME_BASE);

	context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
	context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

	if (!videoTrack && !audioTrack)
	{
		ffmpeg_err("no track available to seek\n");
		return cERR_CONTAINER_FFMPEG_ERR;
	}

#if 0
	if (videoTrack != NULL)
	{
		current = videoTrack;
	}
	else if (audioTrack != NULL)
	{
		current = audioTrack;
	}
	else
	{
		ffmpeg_err("no track available to seek\n");
		return cERR_CONTAINER_FFMPEG_ERR;
	}
#endif

	if (sec < 0)
	{
		seek_target_flag |= AVSEEK_FLAG_BACKWARD;
	}

	if (!context->playback || !context->playback->isPlaying)
	{
		return cERR_CONTAINER_FFMPEG_NO_ERROR;
	}

	request_seek_seconds(sec);

	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_get_length(Context_t *context, int64_t *length)
{
	ffmpeg_printf(50, "\n");
	Track_t *videoTrack = NULL;
	Track_t *audioTrack = NULL;
	Track_t *current = NULL;

	if (length == NULL)
	{
		ffmpeg_err("null pointer passed\n");
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
	context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

	if (videoTrack != NULL)
	{
		current = videoTrack;
	}
	else if (audioTrack != NULL)
	{
		current = audioTrack;
	}

	*length = 0;

	if (current != NULL)
	{
		if (current->duration == 0)
		{
			return cERR_CONTAINER_FFMPEG_ERR;
		}
		else
		{
			*length = current->duration / 1000;
		}
	}
	else
	{
		if (avContextTab[0] != NULL)
		{
			*length = avContextTab[0]->duration / 1000;
		}
		else
		{
			ffmpeg_err("no Track not context ->no problem :D\n");
			return cERR_CONTAINER_FFMPEG_ERR;
		}
	}

	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_switch_audio(Context_t *context, int32_t *arg __attribute__((unused)))
{
	ffmpeg_printf(10, "track %d\n", *arg);
	getMutex(__FILE__, __FUNCTION__, __LINE__);

	/* The end of playback closes the context with the mutex held, and the
	 * tracks keep pointing to its streams until the playback is closed. */
	if (avContextTab[0] == NULL)
	{
		releaseMutex(__FILE__, __FUNCTION__, __LINE__);
		ffmpeg_printf(1, "switch audio to track %d: playback has ended\n", *arg);
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	if (context->manager->audio)
	{
		Track_t *Tracks = NULL;
		int32_t TrackCount = 0;

		context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
		context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
		if (Tracks && TrackCount)
		{
			int32_t i;
			for (i = 0; i < TrackCount; ++i)
			{
				// do not discard any stream from second context
				if (Tracks[i].AVIdx == 0)
				{
					((AVStream *)Tracks[i].stream)->discard = Tracks[i].Id == *arg ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
				}
			}
		}
	}

	/* HLS/DASH pick up the changed discard flags on the next read (the hls
	 * demuxer of FFmpeg checks them on every read) and fetch the new rendition
	 * themselves. It starts at the download position, which is ahead of the
	 * playback position by everything still buffered in the decoders.
	 * Live (or otherwise unseekable) input: a seek only stalls reading until the
	 * frontend restarts the stream, so drop the buffer instead: playback jumps
	 * forward (closer to live) and the new audio is heard at once.
	 * Seekable input, VOD HLS/DASH included: seek back to the playback position.
	 * The reader of a short or fast stream can be far ahead of playback or
	 * already at its end, where a jump to the download position would skip the
	 * film or end it.
	 * HLS input past a discontinuity drops the buffer as well: the sections
	 * are mapped onto one output timeline, which a seek in FFmpeg does not
	 * know; it finds no packet at the target and playback stalls.
	 * Decided before the mutex is released, as the end of playback closes the
	 * context under it. */
	int32_t noSeek = 0;
	int32_t adaptive = isAdaptiveInput(avContextTab[0]);
	if (adaptive)
		noSeek = hlsActive || avContextTab[0]->duration <= 0 || (avContextTab[0]->ctx_flags & AVFMTCTX_UNSEEKABLE);
	else
		noSeek = !avContextTab[0]->pb || !(avContextTab[0]->pb->seekable & AVIO_SEEKABLE_NORMAL);
	releaseMutex(__FILE__, __FUNCTION__, __LINE__);

	if (noSeek)
	{
		ffmpeg_printf(1, "switch audio to track %d without seek (live, unseekable or past a discontinuity), clearing output buffers\n", *arg);
		if (context->output)
			context->output->Command(context, OUTPUT_CLEAR, NULL);
		return cERR_CONTAINER_FFMPEG_NO_ERROR;
	}

	/* Hellmaster1024: nothing to do here! */
	/* Step back 1 s on HLS/DASH, 3 s elsewhere. The hls demuxer of FFmpeg
	 * resumes an audio rendition right at the target, and the video, with
	 * any audio muxed into it, at the first keyframe at or after the target:
	 * with keyframes far apart up to that far after it, in the last segment
	 * possibly not at all. The dash demuxer resumes at the start of the
	 * segment that holds the target. The short step keeps the audio heard
	 * twice short. Other demuxers resume at the keyframe at or before the
	 * target. */
	int64_t sec = adaptive ? -1 : -3;
	if (context->playback->Command(context, PLAYBACK_SEEK, (void *)&sec) != 0 && adaptive &&
		context->playback->isHttp && context->playback->isPlaying && context->playback->isPaused)
	{
		/* In pause the playback refuses to seek. Without the seek the new
		 * audio is heard only after everything buffered before it, and not
		 * at all if that is the rest of the stream: seek once playback goes
		 * on. Not for files, local playlists included, which can be started
		 * in pause and jump to their start position as playback begins;
		 * not in the trick modes, whose end clears the output anyway. */
		ffmpeg_printf(1, "switch audio to track %d: seek once playback goes on\n", *arg);
		__atomic_store_n(&switchAudioPending, 1, __ATOMIC_SEQ_CST);
	}
	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

/* The seek of an audio switch made in pause (see above). The playback calls
 * this when it goes on, with *apply set if it goes on from a pause, and when
 * a rewind starts, with *apply clear. It does so in the thread that asked
 * for it: a seek asked for after that, such as a jump right after the
 * continue, comes later and wins. On return *apply is set if a clear of
 * the output was sent, by the seek or in its place, so that the caller
 * sends no second one. */
static int32_t container_ffmpeg_pending_audio_switch(Context_t *context, int32_t *apply)
{
	int32_t goOn = apply && *apply;

	if (apply)
		*apply = 0;
	if (!__atomic_exchange_n(&switchAudioPending, 0, __ATOMIC_SEQ_CST))
		return cERR_CONTAINER_FFMPEG_NO_ERROR;

	/* dropped by a rewind, whose end clears the output and whose position
	 * the seek would undo, and when playback goes on from a trick mode; and
	 * by a seek queued before the pause, which takes the new track to its
	 * target */
	if (!goOn || do_seek_target_seconds || do_seek_target_bytes)
	{
		ffmpeg_printf(10, "audio switch made in pause: dropped\n");
		return cERR_CONTAINER_FFMPEG_NO_ERROR;
	}

	int32_t ret = 0;
	if (hlsActive)
	{
		/* past a discontinuity a seek stalls playback: clear the output,
		 * as the switch does there */
		context->output->Command(context, OUTPUT_CLEAR, NULL);
		*apply = 1;
	}
	else
	{
		/* the step back of the switch on HLS/DASH, from the position where
		 * playback goes on; a seek the playback takes clears the output */
		int64_t sec = -1;
		ret = context->playback->Command(context, PLAYBACK_SEEK, (void *)&sec);
		*apply = ret == 0;
	}
	ffmpeg_printf(10, "audio switch made in pause: %s, ret %d\n", hlsActive ? "output cleared" : "seek -1 sec", ret);
	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_switch_subtitle(Context_t *context, int32_t *arg __attribute__((unused)))
{
	ffmpeg_printf(10, "track %d\n", *arg);

	/* This is made to flush inside the buffer because
	 * subtitles frame was already read and ignored
	 * we seek to force ffmpeg to read once again the same data
	 * but now we will not ignore subtitle frame
	 */
	int64_t sec = -1;
	context->playback->Command(context, PLAYBACK_SEEK, (void *)&sec);
	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

/* konfetti comment: I dont like the mechanism of overwriting
 * the pointer in infostring. This lead in most cases to
 * user errors, like it is in the current version (libeplayer2 <-->e2->servicemp3.cpp)
 * From e2 there is passed a tag=strdup here and we overwrite this
 * strdupped tag. This lead to dangling pointers which are never freed!
 * I do not free the string here because this is the wrong way. The mechanism
 * should be changed, or e2 should pass it in a different way...
 */
static int32_t getInfoLocked(Context_t *context, char **infoString)
{
	Track_t *videoTrack = NULL;
	Track_t *audioTrack = NULL;
	char     *meta = NULL;

	ffmpeg_printf(20, ">\n");

	if (avContextTab[0] != NULL)
	{
		if ((infoString == NULL) || (*infoString == NULL))
		{
			ffmpeg_err("infostring NULL\n");
			return cERR_CONTAINER_FFMPEG_ERR;
		}

		ffmpeg_printf(20, "%s\n", *infoString);

		context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
		context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

		if ((meta = searchMeta(avContextTab[0]->metadata, *infoString)) == NULL)
		{
			if (audioTrack != NULL)
			{
				AVStream *stream = audioTrack->stream;
				meta = searchMeta(stream->metadata, *infoString);
			}

			if ((meta == NULL) && (videoTrack != NULL))
			{
				AVStream *stream = videoTrack->stream;
				meta = searchMeta(stream->metadata, *infoString);
			}
		}

		if (meta != NULL)
		{
			*infoString = strdup(meta);
		}
		else
		{
			ffmpeg_printf(1, "no metadata found for \"%s\"\n", *infoString);
			*infoString = strdup("not found");
		}
	}
	else
	{
		ffmpeg_err("avContext NULL\n");
		return cERR_CONTAINER_FFMPEG_ERR;
	}
	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

/* Asked for by threads other than the play thread. The stream a track is
 * fed from may be another one after a hand-over, which happens with the
 * container mutex held, so the metadata is read with it held as well. */
static int32_t container_ffmpeg_get_info(Context_t *context, char **infoString)
{
	int32_t ret;

	getMutex(__FILE__, __FUNCTION__, __LINE__);
	ret = getInfoLocked(context, infoString);
	releaseMutex(__FILE__, __FUNCTION__, __LINE__);

	return ret;
}

static int getMetadataLocked(Context_t *context, char ***p)
{
	Track_t *videoTrack = NULL;
	Track_t *audioTrack = NULL;
	AVDictionaryEntry *tag = NULL;
	size_t psize = 1;
	char **pp;

	if (!context)
	{
		fprintf(stderr, "BUG %s:%d\n", __func__, __LINE__);
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	if (!p || *p)
	{
		fprintf(stderr, "BUG %s:%d\n", __func__, __LINE__);
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	if (!avContextTab[0])
	{
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
	context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

	if (avContextTab[0]->metadata)
		psize += av_dict_count(avContextTab[0]->metadata);
	if (videoTrack)
		psize += av_dict_count(((AVStream *)(videoTrack->stream))->metadata);
	if (audioTrack)
		psize += av_dict_count(((AVStream *)(audioTrack->stream))->metadata);

	*p = malloc(sizeof(char *) * psize * 2);
	if (!*p)
	{
		fprintf(stderr, "MALLOC %s:%d\n", __func__, __LINE__);
		return cERR_CONTAINER_FFMPEG_ERR;
	}
	pp = *p;
	/* The demuxer may add to the dictionaries while they are read here:
	 * never more pairs than were counted, the last one stays free for
	 * the end of the list. */
	psize -= 1;

	if (avContextTab[0]->metadata)
		while (psize > 0 && (tag = av_dict_get(avContextTab[0]->metadata, "", tag, AV_DICT_IGNORE_SUFFIX)))
		{
			*pp++ = strdup(tag->key);
			*pp++ = strdup(tag->value);
			psize -= 1;
		}

	if (videoTrack)
	{
		tag = NULL;
		while (psize > 0 && (tag = av_dict_get(((AVStream *)(videoTrack->stream))->metadata, "", tag, AV_DICT_IGNORE_SUFFIX)))
		{
			*pp++ = strdup(tag->key);
			*pp++ = strdup(tag->value);
			psize -= 1;
		}
	}
	if (audioTrack)
	{
		tag = NULL;
		while (psize > 0 && (tag = av_dict_get(((AVStream *)(audioTrack->stream))->metadata, "", tag, AV_DICT_IGNORE_SUFFIX)))
		{
			*pp++ = strdup(tag->key);
			*pp++ = strdup(tag->value);
			psize -= 1;
		}
	}
	*pp++ = NULL;
	*pp = NULL;

	// find the first attached picture, if available
	unlink("/tmp/.id3coverart");
	for (unsigned int i = 0; i < avContextTab[0]->nb_streams; i++)
	{
		if (avContextTab[0]->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC)
		{
			AVPacket *pkt = NULL;
			pkt = av_packet_clone(&avContextTab[0]->streams[i]->attached_pic);
			FILE *cover_art = fopen("/tmp/.id3coverart", "wb");
			if (cover_art)
			{
				fwrite(pkt->data, pkt->size, 1, cover_art);
				fclose(cover_art);
			}
			av_packet_free(&pkt);
			break;
		}
	}

	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int container_ffmpeg_get_metadata(Context_t *context, char ***p)
{
	int ret;

	getMutex(__FILE__, __FUNCTION__, __LINE__);
	ret = getMetadataLocked(context, p);
	releaseMutex(__FILE__, __FUNCTION__, __LINE__);

	return ret;
}

static int container_ffmpeg_av_context(Context_t *context, AVFormatContext *ext_avContext)
{
	if (!context)
	{
		fprintf(stderr, "BUG %s:%d\n", __func__, __LINE__);
		return cERR_CONTAINER_FFMPEG_ERR;
	}
	if (avContextTab[0] != NULL)
	{
		getMutex(__FILE__, __FUNCTION__, __LINE__);
		ext_avContext->streams = avContextTab[0]->streams;
		ext_avContext->nb_streams = avContextTab[0]->nb_streams;
		releaseMutex(__FILE__, __FUNCTION__, __LINE__);
	}
	else if ((avContextTab[0] == NULL) && (avContextTab[1] != NULL))
	{
		getMutex(__FILE__, __FUNCTION__, __LINE__);
		ext_avContext->streams = avContextTab[1]->streams;
		ext_avContext->nb_streams = avContextTab[1]->nb_streams;
		releaseMutex(__FILE__, __FUNCTION__, __LINE__);
	}
	else
	{
		ext_avContext->streams = NULL;
		ext_avContext->nb_streams = 0;
	}

	return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t Command(Context_t *context, ContainerCmd_t command, void *argument)
{
	int ret = cERR_CONTAINER_FFMPEG_NO_ERROR;

	ffmpeg_printf(50, "Command %d\n", command);

	if (command != CONTAINER_SET_BUFFER_SEEK_TIME &&
		command != CONTAINER_SET_BUFFER_SIZE &&
		command != CONTAINER_GET_BUFFER_SIZE &&
		command != CONTAINER_GET_BUFFER_STATUS &&
		command != CONTAINER_STOP_BUFFER &&
		command != CONTAINER_INIT && !avContextTab[0])
	{
		return cERR_CONTAINER_FFMPEG_ERR;
	}

	switch (command)
	{
		case CONTAINER_INIT:
		{
			PlayFiles_t *playFilesNames = (PlayFiles_t *)argument;
			ret = container_ffmpeg_init(context, playFilesNames);
			break;
		}
		case CONTAINER_PLAY:
		{
			ret = container_ffmpeg_play(context);
			break;
		}
		case CONTAINER_STOP:
		{
			ret = container_ffmpeg_stop(context);
			break;
		}
		case CONTAINER_SEEK:
		{
			ret = container_ffmpeg_seek(context, (int64_t) * ((int64_t *)argument), 0);
			break;
		}
		case CONTAINER_SEEK_ABS:
		{
			ret = container_ffmpeg_seek(context, (int64_t) * ((int64_t *)argument), -1);
			break;
		}
		case CONTAINER_LENGTH:
		{
			int64_t length = 0;
			ret = container_ffmpeg_get_length(context, &length);
			*((int64_t *)argument) = (int64_t)length;
			break;
		}
		case CONTAINER_SWITCH_AUDIO:
		{
			ret = container_ffmpeg_switch_audio(context, (int32_t *)argument);
			break;
		}
		case CONTAINER_SWITCH_SUBTITLE:
		{
			ret = container_ffmpeg_switch_subtitle(context, (int32_t *)argument);
			break;
		}
		case CONTAINER_INFO:
		{
			ret = container_ffmpeg_get_info(context, (char **)argument);
			break;
		}
		case CONTAINER_STATUS:
		{
			*((int32_t *)argument) = hasPlayThreadStarted;
			break;
		}
		case CONTAINER_LAST_PTS:
		{
			*((int64_t *)argument) = latestPts;
			break;
		}
		case CONTAINER_SET_BUFFER_SIZE:
		{
			ret = container_set_ffmpeg_buf_size((int32_t *) argument);
			break;
		}
		case CONTAINER_GET_BUFFER_SIZE:
		{
			int32_t size = 0;
			ret = container_get_ffmpeg_buf_size(&size);
			*((int32_t *)argument) = size;
			break;
		}
		case CONTAINER_GET_METADATA:
		{
			ret = container_ffmpeg_get_metadata(context, (char ***)argument);
			break;
		}
		case CONTAINER_GET_AVFCONTEXT:
		{
			ret = container_ffmpeg_av_context(context, (AVFormatContext *)argument);
			break;
		}
		case CONTAINER_PENDING_AUDIO_SWITCH:
		{
			ret = container_ffmpeg_pending_audio_switch(context, (int32_t *)argument);
			break;
		}
		default:
			ffmpeg_err("ContainerCmd %d not supported!\n", command);
			ret = cERR_CONTAINER_FFMPEG_ERR;
			break;
	}

	ffmpeg_printf(50, "exiting with value %d\n", ret);

	return ret;
}

static char *FFMPEG_Capabilities[] = {"aac", "avi", "mkv", "mp4", "ts", "mov", "flv", "flac", "mp3", "mpg", "m2ts", "vob", "evo", "wmv", "wma", "asf", "mp2", "m4v", "m4a", "fla", "divx", "dat", "mpeg", "trp", "mts", "vdr", "ogg", "wav", "wtv", "asx", "mvi", "png", "jpg", "jpeg", "ra", "ram", "rm", "3gp", "amr", "rmvb", "rm", "webm", "opus", "m3u8", "mpd", "mka", "oga", "ac3", "eac3", "dts", NULL };

Container_t FFMPEGContainer =
{
	"FFMPEG",
	&Command,
	FFMPEG_Capabilities
};
