#ifndef OUTPUT_H_
#define OUTPUT_H_

#include <stdio.h>
#include <stdint.h>

typedef enum
{
	OUTPUT_INIT,
	OUTPUT_ADD,
	OUTPUT_DEL,
	OUTPUT_CAPABILITIES,
	OUTPUT_PLAY,
	OUTPUT_STOP,
	OUTPUT_PAUSE,
	OUTPUT_OPEN,
	OUTPUT_CLOSE,
	OUTPUT_FLUSH,
	OUTPUT_CONTINUE,
	OUTPUT_FASTFORWARD,
	OUTPUT_AVSYNC,
	OUTPUT_CLEAR,
	OUTPUT_PTS,
	OUTPUT_SWITCH,
	OUTPUT_SLOWMOTION,
	OUTPUT_AUDIOMUTE,
	OUTPUT_REVERSE,
	OUTPUT_DISCONTINUITY_REVERSE,
	OUTPUT_GET_FRAME_COUNT,
	OUTPUT_GET_PROGRESSIVE,
	OUTPUT_SET_BUFFER_SIZE,
	OUTPUT_GET_BUFFER_SIZE
} OutputCmd_t;

typedef struct
{
	uint8_t         *data;
	uint32_t         len;

	uint8_t         *extradata;
	uint32_t         extralen;

	int64_t          pts;
	int64_t          dts;

	uint32_t         frameRate;
	uint32_t         timeScale;

	uint32_t         width;
	uint32_t         height;

	uint32_t         infoFlags;

	char            *type;
} AudioVideoOut_t;

typedef struct
{
	uint32_t         trackId;
	uint8_t         *data;
	uint32_t         len;

	uint8_t         *extradata;
	uint32_t         extralen;

	int64_t          pts;
	int64_t          dts;
	int64_t          durationMS; // duration in miliseconds

	uint32_t         width;
	uint32_t         height;

	char            *type;
} SubtitleOut_t;

struct Context_s;
typedef struct Context_s Context_t;

typedef struct Output_s
{
	char *Name;
	int32_t (* Command)(Context_t *, OutputCmd_t, void *);
	int32_t (* Write)(Context_t *, void *);
	char **Capabilities;

} Output_t;

extern Output_t LinuxDvbOutput;
extern Output_t SubtitleOutput;

typedef struct OutputHandler_s
{
	char *Name;
	Output_t *audio;
	Output_t *video;
	Output_t *subtitle;
	int32_t (* Command)(Context_t *, OutputCmd_t, void *);
} OutputHandler_t;

/* Decoded PCM (A_IPCM: interleaved native S16) to an outside sink instead of
 * the audio decoder, for boxes whose decoder takes no PCM (HiSilicon hd6x).
 * Set by the program before playing; NULL: the audio decoder, as always.
 * write blocks while the sink is full; the position of such a playback is
 * the end of what was written less the sink's delay. */
typedef struct PcmSink_s
{
	int  (*open)(int rate, int channels);               /* 0: ok */
	int  (*write)(const uint8_t *data, uint32_t len);   /* bytes; < 0 error */
	void (*pause)(int on);
	void (*clear)(void);                                /* a jump: drop what waits */
	void (*close)(void);
	int  (*delay)(void);                                /* ms written but not heard yet */
} PcmSink_t;

extern PcmSink_t *eplayer3_pcm_sink;

/* A look at decoded PCM (A_IPCM: interleaved native S16) as it is written,
 * to the sink or the audio decoder alike (a spectrum, levels). pts: 90 kHz
 * of the first sample. Called on the writing thread: copy and return. */
typedef void (*PcmTap_t)(const uint8_t *data, uint32_t len, int64_t pts, int rate, int channels);
extern PcmTap_t eplayer3_pcm_tap;

#endif
