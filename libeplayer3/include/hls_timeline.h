/*
 * One output timeline across the discontinuities of an HLS stream
 *
 * Copyright (C) 2026 Tuxbox-Project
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

#ifndef HLS_TIMELINE_H_
#define HLS_TIMELINE_H_

#include <stdint.h>

/*
 * At a discontinuity of an HLS stream (server-side inserted advertising,
 * programme boundaries) the transport stream may start over completely:
 * other PIDs, so the demuxer hands out the elementary streams under new
 * stream indexes, and timestamps that begin anew.
 *
 * This module decides per packet which stream feeds the video and the
 * audio decoder, and maps the timestamps of all sections onto one
 * continuous output timeline. It knows nothing about the demuxer; streams
 * are named by input context and stream index, times are 90 kHz ticks.
 *
 * It goes by the timestamps and the stream indexes alone, with the
 * limits that has: sections that begin at the same time cannot always be
 * told apart.
 */

#define HLS_TL_VIDEO     0
#define HLS_TL_AUDIO     1
#define HLS_TL_KINDS     2
#define HLS_TL_CONTEXTS  2

/* a packet without timestamp */
#define HLS_TL_NO_TS     INT64_MIN

/* what to do with a packet */
#define HLS_TL_IGNORE    0 /* not meant for this decoder */
#define HLS_TL_DROP      1 /* leave it out: see the events */
#define HLS_TL_WRITE     2 /* write it, timestamps plus offset */

/* what the packet brought about */
#define HLS_TL_EV_HANDOVER  0x01 /* its stream feeds the decoder from here on */
#define HLS_TL_EV_OPENED    0x02 /* it opened a timeline */
#define HLS_TL_EV_FOLLOWED  0x04 /* it entered a timeline another stream opened */
#define HLS_TL_EV_GAP       0x08 /* forward gap, kept inside the timeline */
#define HLS_TL_EV_SKIP      0x10 /* FOLLOWED, but the stream has to catch up first */

/* a forward step on one stream up to this still counts as continuous */
#define HLS_TL_STEP_MAX   (1 * 90000LL)
/* and so does a step back up to this */
#define HLS_TL_BACK_MAX   (9000LL)
/* a forward gap on one stream up to this stays a gap (lost segment);
 * streams from the start begin at most this far apart */
#define HLS_TL_GAP_MAX    (12 * 90000LL)
/* one stream of a programme runs at most this much behind another */
#define HLS_TL_LAG_MAX    (2 * 90000LL)
/* a stream enters a timeline at most this much behind what its decoder got */
#define HLS_TL_ENTER_BACK (45000LL)
/* a demuxer hands out less than this of a stream after it has been replaced */
#define HLS_TL_TAIL_SPAN  (2 * 90000LL)

typedef struct HlsTimeline_s HlsTimeline_t;

typedef struct HlsTimelineResult_s
{
	int      events;       /* HLS_TL_EV_* */
	int      prev_stream;  /* HANDOVER: stream that fed the decoder before */
	unsigned timeline;     /* number of the timeline the packet is on */
	int64_t  offset;       /* add to the timestamps, cut to wrap_bits, to get output time */
	int64_t  in;           /* input time: the timestamp plus whole turns of its wrap */
	int64_t  out;          /* output time of the packet */
	int64_t  gap;          /* GAP: size of the gap */
} HlsTimelineResult_t;

HlsTimeline_t *hls_timeline_new(void);
void hls_timeline_free(HlsTimeline_t *t);

/* Forget all timing (seek). The decoder bindings stay. */
void hls_timeline_reset(HlsTimeline_t *t);

/* Streams below this index existed when the input was opened. */
void hls_timeline_set_initial(HlsTimeline_t *t, int ctx, int nb_streams);

/*
 * Name the stream a decoder takes its packets from: at start, after the
 * user switched the track, or when a decoder is started later on.
 * Returns 0, or -1 on bad arguments or lack of memory.
 */
int hls_timeline_bind(HlsTimeline_t *t, int kind, int ctx, int stream);

/* Returns 1 and the stream feeding the decoder, 0 if there is none. */
int hls_timeline_bound(const HlsTimeline_t *t, int kind, int *ctx, int *stream);

/*
 * Judge one packet of the given kind.
 *
 * ts         decoding time, or presentation time if there is none,
 *            HLS_TL_NO_TS if the packet has neither
 * duration   0 if unknown
 * wrap_bits  width of the timestamps if they wrap at 2^wrap_bits and the
 *            demuxer may have added that as an offset, else 0
 * key        the decoder can start with this packet
 *
 * Returns HLS_TL_IGNORE, HLS_TL_DROP or HLS_TL_WRITE and fills res.
 *
 * HLS_TL_DROP without event is the late remainder of a replaced stream,
 * or a further track that comes up where a stream has just taken over.
 * With HLS_TL_EV_SKIP the stream entered a timeline another stream opened
 * and has content from before the place that one began at; this packet
 * and the following ones up to that place are left out, so the offset of
 * a timeline never changes once a packet was written with it. The stream
 * goes on with a packet the decoder can start with.
 * HLS_TL_EV_HANDOVER may come with either result.
 */
int hls_timeline_packet(HlsTimeline_t *t, int kind, int ctx, int stream, int64_t ts, int64_t duration, int wrap_bits, int key, HlsTimelineResult_t *res);

/*
 * Where on the output timeline a time of a stream lies that no decoder
 * takes, such as a data stream or the sound of a context the audio track
 * does not live in. It is assumed to be on the newest timeline. Returns 1
 * and the output time, 0 if that would be more than HLS_TL_GAP_MAX away
 * from the end of the output, which means the stream is in another section.
 */
int hls_timeline_locate(const HlsTimeline_t *t, int64_t ts, int wrap_bits, int64_t *out);

#endif /* HLS_TIMELINE_H_ */
