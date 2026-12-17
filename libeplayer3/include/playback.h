#ifndef PLAYBACK_H_
#define PLAYBACK_H_
#include <sys/types.h>
#include <stdint.h>
#include <stdbool.h>

#define PLAYBACK_LAST_ERROR_MSG_SIZE 512
#define PLAYBACK_DECRYPTION_KEYS_SIZE 1024
/* JSON with license headers; a license token header (e.g. a JWT) alone can exceed 1 KiB */
#define PLAYBACK_DRMHANDLER_PARAMETERS_SIZE 8192

typedef void(* PlaybackDieNowCallback)();
bool PlaybackDieNowRegisterCallback(PlaybackDieNowCallback callback);

typedef enum
{
	PLAYBACK_OPEN,
	PLAYBACK_CLOSE,
	PLAYBACK_PLAY,
	PLAYBACK_STOP,
	PLAYBACK_PAUSE,
	PLAYBACK_CONTINUE,
	PLAYBACK_FLUSH,
	PLAYBACK_TERM,
	PLAYBACK_FASTFORWARD,
	PLAYBACK_SEEK,
	PLAYBACK_SEEK_ABS,
	PLAYBACK_PTS,
	PLAYBACK_LENGTH,
	PLAYBACK_SWITCH_AUDIO,
	PLAYBACK_SWITCH_SUBTITLE,
	PLAYBACK_INFO,
	PLAYBACK_SLOWMOTION,
	PLAYBACK_FASTBACKWARD,
	PLAYBACK_GET_FRAME_COUNT,
	PLAYBACK_METADATA
} PlaybackCmd_t;

struct Context_s;
typedef struct Context_s Context_t;

typedef struct PlaybackHandler_s
{
	char *Name;

	int32_t fd;

	uint8_t isFile;
	uint8_t isHttp;

	uint8_t isPlaying;
	uint8_t isPaused;
	uint8_t isForwarding;
	uint8_t isSeeking;
	uint8_t isCreationPhase;

	int32_t BackWard;
	int32_t SlowMotion;
	int32_t Speed;
	uint64_t readCount;
	int32_t AVSync;

	uint8_t isVideo;
	uint8_t isAudio;
	uint8_t isSubtitle;
	uint8_t abortRequested;

	int32_t (* Command)(Context_t *, PlaybackCmd_t, void *);
	char *uri;
	off_t size;
	uint8_t noprobe; /* hack: only minimal probing in av_find_stream_info */
	uint8_t isLoopMode;
	uint8_t isTSLiveMode;
	uint32_t httpTimeout; // in ms, for each single HTTP request (avio timeout)
	uint32_t openTimeout; // in ms, for each of open and probe as a whole, 0 = no limit
	int64_t openStartTimeUs; // av_gettime() at start of blocking open/probe, 0 = inactive
	int32_t lastOpenErrorCode;
	char lastOpenErrorMessage[PLAYBACK_LAST_ERROR_MSG_SIZE];

	void *stamp;

	/* CENC/ClearKey decryption keys for the next PLAYBACK_OPEN:
	 * "kid:key[,kid:key...]" and/or a single default "key",
	 * hex or base64url, "" = none */
	char decryptionKeys[PLAYBACK_DECRYPTION_KEYS_SIZE];

	/* limits for choosing the variant/representation of HLS and DASH
	 * streams, 0 = unlimited; above-limit streams are only used if
	 * nothing else is available */
	int32_t maxVideoWidth;
	int32_t maxVideoHeight;
	int64_t maxVideoBitrate; // bit/s

	/* drmhandler parameters (JSON string, see container_drmhandler.h),
	 * "" = disabled */
	char drmhandlerParameters[PLAYBACK_DRMHANDLER_PARAMETERS_SIZE];
} PlaybackHandler_t;

#endif
