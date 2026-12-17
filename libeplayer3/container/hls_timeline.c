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

#include <stdlib.h>
#include <string.h>

#include "hls_timeline.h"

/* timelines kept before the ones no decoder is on any more are dropped */
#define LINES_KEEP   64
/* upper limit if a decoder stays behind for good */
#define LINES_LIMIT  1024

typedef struct Stream_s
{
	int      seen;       /* last_in is valid */
	int      had_key;    /* has shown a packet a decoder can start with */
	int      fate;       /* what became of its last packet with a timestamp */
	int      tail;       /* counting what it hands out after it was replaced */
	unsigned tail_mark;  /* writes of the decoder when the counting began */
	int64_t  tail_span;  /* stream time handed out since then */
	unsigned owned;      /* bit per kind: has fed that decoder */
	unsigned alt;        /* bit per kind: ran next to the stream that feeds that decoder */
	unsigned par_mark;   /* packets the bound stream had delivered at its last packet */
	int64_t  par_pend;   /* stream time it went on since it was last counted */
	int64_t  par_span;   /* stream time it went on while the bound stream delivered */
	int64_t  last_in;    /* the furthest it got, with the turns of the wrap */
	int64_t  turn;       /* what its last packet had more than its timestamp */
} Stream_t;

/* output time = input time + offset; start is the output time it begins at.
 * Input time is the timestamp plus whole turns of its wrap: a stream that
 * passes the wrap counts on. */
typedef struct Line_s
{
	int64_t  offset;
	int64_t  start;
} Line_t;

typedef struct Decoder_s
{
	int      bound;
	int      ctx;
	int      stream;
	int      started;    /* got a packet with a timestamp */
	int      joins;      /* the bound stream continues on the decoder's timeline */
	int      skip;       /* leaving out packets until the stream has caught up */
	int      took;       /* the bound stream took over from another one */
	int      others;     /* the input has further tracks of this kind */
	unsigned line;       /* number of the timeline the decoder is on */
	unsigned took_line;  /* the timeline it took over on */
	unsigned writes;
	unsigned fed;        /* packets the bound stream delivered, written or not */
	int64_t  last_out;
	int64_t  skip_from;
	int64_t  took_out;   /* output time of the packet it took over with */
} Decoder_t;

struct HlsTimeline_s
{
	Stream_t *streams[HLS_TL_CONTEXTS];
	int       nstreams[HLS_TL_CONTEXTS];
	int       initial[HLS_TL_CONTEXTS];

	/* lines[0] has the number base; numbers only grow */
	Line_t   *lines;
	unsigned  nlines;
	unsigned  cap;
	unsigned  base;

	/* end of what was written so far, over both decoders */
	int       have_end;
	int64_t   out_end;

	Decoder_t dec[HLS_TL_KINDS];
};

static Stream_t *get_stream(HlsTimeline_t *t, int ctx, int stream)
{
	if (stream >= t->nstreams[ctx])
	{
		int n = t->nstreams[ctx] ? t->nstreams[ctx] : 8;
		Stream_t *s;

		while (n <= stream)
		{
			if (n > INT32_MAX / 2)
			{
				return NULL;
			}
			n *= 2;
		}
		s = realloc(t->streams[ctx], (size_t)n * sizeof(*s));
		if (!s)
		{
			return NULL;
		}
		memset(s + t->nstreams[ctx], 0, (size_t)(n - t->nstreams[ctx]) * sizeof(*s));
		t->streams[ctx] = s;
		t->nstreams[ctx] = n;
	}
	return &t->streams[ctx][stream];
}

static Line_t *get_line(HlsTimeline_t *t, unsigned number)
{
	return &t->lines[number - t->base];
}

static unsigned newest_line(const HlsTimeline_t *t)
{
	return t->base + t->nlines - 1;
}

/* Drop the timelines before `keep`. */
static void drop_lines(HlsTimeline_t *t, unsigned keep)
{
	unsigned n;

	if (keep <= t->base)
	{
		return;
	}
	n = keep - t->base;
	if (n >= t->nlines)
	{
		n = t->nlines - 1;
	}
	memmove(t->lines, t->lines + n, (size_t)(t->nlines - n) * sizeof(*t->lines));
	t->nlines -= n;
	t->base += n;
}

/* Append a timeline. Returns its number. */
static int add_line(HlsTimeline_t *t, int64_t offset, int64_t start, unsigned *number)
{
	Line_t *l;

	if (t->nlines >= LINES_KEEP)
	{
		unsigned keep = newest_line(t);
		int k;

		for (k = 0; k < HLS_TL_KINDS; k++)
		{
			if (t->dec[k].bound && t->dec[k].line < keep)
			{
				keep = t->dec[k].line;
			}
		}
		drop_lines(t, keep);
		if (t->nlines >= LINES_LIMIT)
		{
			drop_lines(t, newest_line(t) - LINES_KEEP + 1);
		}
	}
	if (t->nlines == t->cap)
	{
		unsigned cap = t->cap * 2;

		l = realloc(t->lines, (size_t)cap * sizeof(*l));
		if (!l)
		{
			return -1;
		}
		t->lines = l;
		t->cap = cap;
	}
	l = &t->lines[t->nlines++];
	l->offset = offset;
	l->start = start;
	*number = newest_line(t);
	return 0;
}

/* Returns `at`, moved by whole turns of the wrap to where it lies closest
 * to `ref`. Timestamps that wrap say where a packet is only up to such
 * turns; which one is meant shows by what it is compared with. */
static int64_t closest(int64_t at, int64_t ref, int64_t wrap)
{
	int64_t d;

	if (!wrap)
	{
		return at;
	}
	d = (at - ref) % wrap;
	if (d > wrap / 2)
	{
		d -= wrap;
	}
	else if (d < -(wrap / 2))
	{
		d += wrap;
	}
	return ref + d;
}

/* Returns 1 if the output time lies at most `max` away from `from`. */
static int near(int64_t at, int64_t from, int64_t max)
{
	return at >= from - max && at <= from + max;
}

HlsTimeline_t *hls_timeline_new(void)
{
	HlsTimeline_t *t = calloc(1, sizeof(*t));

	if (!t)
	{
		return NULL;
	}
	t->cap = 16;
	t->lines = calloc(t->cap, sizeof(*t->lines));
	if (!t->lines)
	{
		free(t);
		return NULL;
	}
	t->nlines = 1;
	return t;
}

void hls_timeline_free(HlsTimeline_t *t)
{
	int c;

	if (!t)
	{
		return;
	}
	for (c = 0; c < HLS_TL_CONTEXTS; c++)
	{
		free(t->streams[c]);
	}
	free(t->lines);
	free(t);
}

void hls_timeline_reset(HlsTimeline_t *t)
{
	int c, i, k;

	if (!t)
	{
		return;
	}
	t->nlines = 1;
	t->base = 0;
	memset(&t->lines[0], 0, sizeof(t->lines[0]));
	t->have_end = 0;
	t->out_end = 0;
	for (c = 0; c < HLS_TL_CONTEXTS; c++)
	{
		for (i = 0; i < t->nstreams[c]; i++)
		{
			t->streams[c][i].seen = 0;
			t->streams[c][i].fate = 0;
			t->streams[c][i].tail = 0;
			t->streams[c][i].par_pend = 0;
			t->streams[c][i].par_span = 0;
		}
	}
	for (k = 0; k < HLS_TL_KINDS; k++)
	{
		t->dec[k].started = 0;
		t->dec[k].joins = 0;
		t->dec[k].skip = 0;
		t->dec[k].took = 0;
		t->dec[k].line = 0;
		t->dec[k].writes = 0;
	}
}

void hls_timeline_set_initial(HlsTimeline_t *t, int ctx, int nb_streams)
{
	if (t && ctx >= 0 && ctx < HLS_TL_CONTEXTS && nb_streams >= 0)
	{
		t->initial[ctx] = nb_streams;
	}
}

int hls_timeline_bind(HlsTimeline_t *t, int kind, int ctx, int stream)
{
	Decoder_t *d;
	Stream_t *s;

	if (!t || kind < 0 || kind >= HLS_TL_KINDS || ctx < 0 || ctx >= HLS_TL_CONTEXTS || stream < 0)
	{
		return -1;
	}
	d = &t->dec[kind];
	if (d->bound && d->ctx == ctx && d->stream == stream)
	{
		return 0;
	}
	s = get_stream(t, ctx, stream);
	if (!s)
	{
		return -1;
	}
	if (!d->bound)
	{
		/* a decoder that starts later begins where the other one is */
		const Decoder_t *o = &t->dec[!kind];

		d->line = o->bound ? o->line : t->base;
		d->started = 0;
		d->writes = 0;
	}
	/* a stream chosen from outside carries the same programme on */
	d->joins = d->started;
	d->skip = 0;
	d->took = 0;
	d->bound = 1;
	d->ctx = ctx;
	d->stream = stream;
	s->owned |= 1u << kind;
	s->tail = 0;
	return 0;
}

int hls_timeline_bound(const HlsTimeline_t *t, int kind, int *ctx, int *stream)
{
	if (!t || kind < 0 || kind >= HLS_TL_KINDS || !t->dec[kind].bound)
	{
		return 0;
	}
	if (ctx)
	{
		*ctx = t->dec[kind].ctx;
	}
	if (stream)
	{
		*stream = t->dec[kind].stream;
	}
	return 1;
}

int hls_timeline_locate(const HlsTimeline_t *t, int64_t ts, int wrap_bits, int64_t *out)
{
	int64_t at, wrap = 0;

	if (!t || !out || ts == HLS_TL_NO_TS)
	{
		return 0;
	}
	if (wrap_bits > 0 && wrap_bits < 63)
	{
		wrap = 1LL << wrap_bits;
		ts &= wrap - 1;
	}
	at = ts + t->lines[t->nlines - 1].offset;
	if (t->have_end)
	{
		at = closest(at, t->out_end, wrap);
		if (!near(at, t->out_end, HLS_TL_GAP_MAX))
		{
			return 0;
		}
	}
	*out = at;
	return 1;
}

/* Enter the timeline `number` with a packet at input time `in`. If the
 * packet lies before what the decoder already got, the stream has to
 * catch up first; returns 1 then. */
static int enter_line(HlsTimeline_t *t, Decoder_t *d, unsigned number, int64_t in, int64_t lo, HlsTimelineResult_t *res)
{
	Line_t *l = get_line(t, number);

	if (d->started || number != d->line)
	{
		res->events |= HLS_TL_EV_FOLLOWED;
	}
	d->line = number;
	if (in + l->offset >= lo)
	{
		return 0;
	}
	d->skip = 1;
	d->skip_from = lo;
	res->events |= HLS_TL_EV_SKIP;
	res->timeline = number;
	res->offset = l->offset;
	res->in = in;
	res->out = in + l->offset;
	return 1;
}

int hls_timeline_packet(HlsTimeline_t *t, int kind, int ctx, int stream, int64_t ts, int64_t duration, int wrap_bits, int key, HlsTimelineResult_t *res)
{
	Decoder_t *d;
	Stream_t *s;
	Line_t *l;
	int64_t raw, in, out, wrap = 0, fwd = -1, reach = HLS_TL_STEP_MAX;
	int cont, back = 0, current, other, handover = 0, placed = 0;
	unsigned j, newest;

	if (!res)
	{
		return HLS_TL_IGNORE;
	}
	memset(res, 0, sizeof(*res));
	res->prev_stream = -1;
	res->in = HLS_TL_NO_TS;
	res->out = HLS_TL_NO_TS;
	if (!t || kind < 0 || kind >= HLS_TL_KINDS || ctx < 0 || ctx >= HLS_TL_CONTEXTS || stream < 0)
	{
		return HLS_TL_IGNORE;
	}
	d = &t->dec[kind];
	if (!d->bound || d->ctx != ctx)
	{
		/* a decoder is fed from the context its track lives in only */
		return HLS_TL_IGNORE;
	}
	s = get_stream(t, ctx, stream);
	if (!s)
	{
		return HLS_TL_IGNORE;
	}
	current = stream == d->stream;
	/* a stream from the start that the decoder was never bound to */
	other = !current && !(s->owned & (1u << kind)) && stream < t->initial[ctx];
	if (d->line < t->base)
	{
		d->line = t->base;
	}
	if (key)
	{
		s->had_key = 1;
	}
	if (current)
	{
		d->fed++;
	}

	if (ts == HLS_TL_NO_TS)
	{
		/* No time to judge by. Such a packet follows one with a timestamp
		 * on the same stream and shares its fate. */
		if (other)
		{
			return HLS_TL_IGNORE;
		}
		if (!current || s->fate == HLS_TL_DROP)
		{
			return HLS_TL_DROP;
		}
		res->timeline = d->line;
		res->offset = get_line(t, d->line)->offset + s->turn;
		return HLS_TL_WRITE;
	}

	raw = ts;
	if (wrap_bits > 0 && wrap_bits < 63)
	{
		/* The demuxer adds 2^wrap_bits to timestamps below its wrap
		 * reference, per stream. Two streams of one programme may then
		 * differ by that amount although they share a timeline. */
		wrap = 1LL << wrap_bits;
		raw &= wrap - 1;
	}
	in = raw;
	if (s->seen)
	{
		/* How far the stream went on since the furthest it got, the
		 * shorter way round: past the wrap it counts on, which is no
		 * discontinuity. */
		in = closest(raw, s->last_in, wrap);
		fwd = in - s->last_in;
		/* Where two segments meet, a stream may step back by a frame or
		 * two. That is no discontinuity either: its times go on with the
		 * offset they had. */
		back = fwd < 0 && fwd >= -HLS_TL_BACK_MAX;
	}
	cont = back || (fwd >= 0 && fwd <= HLS_TL_STEP_MAX);

	if (other)
	{
		/* Another track of the same kind, left to the track selection. It
		 * is something else only if its times are far from where the
		 * decoder is: then it belongs to a later section, of which the
		 * input found the streams when it was opened, and it takes over
		 * once the bound stream has delivered nothing for a while. A
		 * stream whose times lie near the decoder's may be either; the
		 * selection stays. A stream that kept going while the bound
		 * stream delivered, for longer than a demuxer hands out of a
		 * replaced stream, is a track of the same section: it never
		 * takes over, wherever its later packets lie. */
		d->others = 1;
		l = get_line(t, d->line);
		if (s->seen && !(s->alt & (1u << kind)))
		{
			if (!cont)
			{
				/* a discontinuity of its own: what it ran before belongs
				 * to another section */
				s->par_pend = 0;
				s->par_span = 0;
			}
			else if (!back)
			{
				s->par_pend += fwd;
			}
			if (d->started && s->par_mark != d->fed)
			{
				/* The bound stream delivered since the last packet of
				 * this one: what this one ran since it was last counted
				 * ran next to it, unless that took a silence of the
				 * bound stream as long as a demuxer hands out of a
				 * replaced stream. */
				if (s->par_pend < HLS_TL_TAIL_SPAN)
				{
					s->par_span += s->par_pend;
				}
				s->par_pend = 0;
				if (s->par_span >= HLS_TL_TAIL_SPAN)
				{
					s->alt |= 1u << kind;
				}
			}
		}
		s->par_mark = d->fed;
		if (!d->started || (s->alt & (1u << kind)) || near(closest(raw + l->offset, d->last_out, wrap), d->last_out, HLS_TL_GAP_MAX))
		{
			s->tail = 0;
			s->seen = 1;
			if (!back)
			{
				s->last_in = in;
			}
			return HLS_TL_IGNORE;
		}
		if (!s->tail || s->tail_mark != d->fed)
		{
			s->tail = 1;
			s->tail_mark = d->fed;
			s->tail_span = 0;
		}
		else if (cont && !back)
		{
			s->tail_span += fwd;
		}
		s->seen = 1;
		if (!back)
		{
			s->last_in = in;
		}
		if (s->tail_span < HLS_TL_TAIL_SPAN)
		{
			return HLS_TL_IGNORE;
		}
	}

	if (!current)
	{
		if (!s->seen && d->others && d->took && d->took_line == d->line && d->last_out - d->took_out <= HLS_TL_STEP_MAX &&
			near(closest(raw + get_line(t, d->line)->offset, d->last_out, wrap), d->last_out, HLS_TL_STEP_MAX))
		{
			/* The input has several tracks of this kind, and this is a
			 * second new stream at the place where the first one has only
			 * just taken over: another track of what begins there. It is
			 * left alone like a stream that was replaced. */
			s->seen = 1;
			s->last_in = closest(raw + get_line(t, d->line)->offset, d->last_out, wrap) - get_line(t, d->line)->offset;
			s->tail = 1;
			s->tail_mark = d->writes;
			s->tail_span = 0;
			s->fate = HLS_TL_DROP;
			return HLS_TL_DROP;
		}
		if (cont && !other)
		{
			/* The stream goes on as before although another one took
			 * over: the demuxer hands out the last buffered frames of a
			 * stream late. */
			if (!s->tail || s->tail_mark != d->writes)
			{
				s->tail = 1;
				s->tail_mark = d->writes;
				s->tail_span = 0;
			}
			if (!back)
			{
				s->tail_span += fwd;
				s->last_in = in;
			}
			s->fate = HLS_TL_DROP;
			/* A stream that keeps running for longer than a demuxer
			 * buffers while the decoder gets nothing else is taken as the
			 * programme, or the decoder would run dry for good. */
			if (s->tail_span < HLS_TL_TAIL_SPAN)
			{
				return HLS_TL_DROP;
			}
		}
		/* new, or with a discontinuity of its own: it takes over */
		if (s->tail)
		{
			/* it ran that long before it was taken */
			reach += s->tail_span;
		}
		res->events |= HLS_TL_EV_HANDOVER;
		res->prev_stream = d->stream;
		d->stream = stream;
		d->joins = 0;
		d->skip = 0;
		s->owned |= 1u << kind;
		handover = 1;
	}
	s->tail = 0;

	if (d->skip)
	{
		if (back || (fwd >= 0 && fwd <= HLS_TL_GAP_MAX))
		{
			/* Still before the place the decoder can take, or at it but
			 * nothing the decoder can start with. Waiting for such a
			 * packet has no limit: what depends on frames that were left
			 * out cannot be decoded. A stream that never marked one is
			 * taken as it comes. */
			out = in + get_line(t, d->line)->offset;
			if (out < d->skip_from || (d->started && out < d->last_out) || (!key && s->had_key))
			{
				if (!back)
				{
					s->last_in = in;
				}
				s->fate = HLS_TL_DROP;
				return HLS_TL_DROP;
			}
			placed = 1;
		}
		d->skip = 0;
	}

	newest = newest_line(t);
	if (placed)
	{
		/* caught up on the timeline it entered */
	}
	else if (!t->have_end)
	{
		/* the first packet of all sets the origin */
		in = raw;
		get_line(t, d->line)->start = in + get_line(t, d->line)->offset;
	}
	else if (d->joins)
	{
		/* the same programme goes on where the decoder is */
		d->joins = 0;
		l = get_line(t, d->line);
		in = closest(raw + l->offset, d->last_out, wrap) - l->offset;
	}
	else if (!d->started && newest == 0 && stream < t->initial[ctx])
	{
		/* Streams from the start begin on the first timeline with the
		 * times they have, however far apart their first packets are:
		 * that alone does not tell that they are in different sections.
		 * If the wrap lies between them, the later one is a turn on. */
		d->line = 0;
		l = get_line(t, 0);
		in = closest(raw + l->offset, t->out_end, wrap) - l->offset;
		if (!near(in + l->offset, t->out_end, HLS_TL_GAP_MAX))
		{
			in = raw;
		}
	}
	else if (!cont || handover)
	{
		const Decoder_t *o = &t->dec[!kind];
		int apart = d->started && o->bound && o->started && !near(d->last_out, o->last_out, HLS_TL_GAP_MAX);
		int found = 0;

		/* The timestamps start over. Find the timeline the packet is on
		 * by its time. Another stream may have met this discontinuity
		 * before: go through the timelines in the order they were opened,
		 * beginning with the one the decoder is on, and take the first
		 * one that puts the packet near the end of the output. All
		 * streams of a programme then share one offset and stay in sync
		 * as they were made. A timeline that puts it further back is
		 * over, however well the times match: sections often begin at
		 * the same time. */
		for (j = d->line; j <= newest; j++)
		{
			int64_t cand, lo, hi;
			int own = d->started && j == d->line;

			l = get_line(t, j);
			if (apart && o->line == j)
			{
				/* The decoders are far apart, as those of inputs are that
				 * were opened in different sections. This packet lies
				 * where the other decoder is: its stream has arrived in
				 * that section, and the output goes on from there. */
				cand = closest(raw + l->offset, o->last_out, wrap);
				if (near(cand, o->last_out, HLS_TL_LAG_MAX))
				{
					in = cand - l->offset;
					t->out_end = o->last_out;
					found = 1;
					break;
				}
			}
			if (own && handover)
			{
				/* the new stream goes on where the old one stopped */
				cand = closest(raw + l->offset, d->last_out, wrap);
				if (cand >= d->last_out && cand <= d->last_out + reach)
				{
					in = cand - l->offset;
					found = 1;
					break;
				}
				continue;
			}
			if (own && fwd <= 0)
			{
				/* a step back never goes on with the same timeline */
				continue;
			}
			cand = closest(raw + l->offset, t->out_end, wrap);
			hi = j < newest ? get_line(t, j + 1)->start + HLS_TL_LAG_MAX : t->out_end + HLS_TL_GAP_MAX;
			if (cand > hi)
			{
				continue;
			}
			/* the earliest place the decoder can still take */
			lo = t->out_end - HLS_TL_LAG_MAX;
			if (d->started && d->last_out - HLS_TL_ENTER_BACK > lo)
			{
				lo = d->last_out - HLS_TL_ENTER_BACK;
			}
			if (cand >= lo)
			{
				in = cand - l->offset;
				found = 1;
				break;
			}
			if (!own && j == newest && lo - cand <= HLS_TL_GAP_MAX && t->out_end - l->start <= HLS_TL_STEP_MAX)
			{
				/* The packet lies before the place a timeline began at
				 * that another stream has only just opened: that stream
				 * lacks the beginning of the section. What was written
				 * stays where it is, so this stream leaves out what it
				 * has of that beginning. */
				in = cand - l->offset;
				enter_line(t, d, j, in, lo, res);
				s->seen = 1;
				s->last_in = in;
				s->turn = in - raw;
				s->fate = HLS_TL_DROP;
				return HLS_TL_DROP;
			}
		}
		if (found && (j != d->line || !d->started))
		{
			d->line = j;
			res->events |= HLS_TL_EV_FOLLOWED;
		}
		else if (found && handover)
		{
			/* no step in time, the timeline stays */
		}
		else if (found || (!handover && fwd > 0 && fwd <= HLS_TL_GAP_MAX))
		{
			/* Data is missing, the timeline goes on: a gap of up to 12 s
			 * anyway, a longer one if the packet is where the other
			 * decoder has taken the output meanwhile. */
			res->events |= HLS_TL_EV_GAP;
			res->gap = fwd;
		}
		else
		{
			/* a new section: glue it to the end of the output */
			in = raw;
			if (add_line(t, t->out_end - in, t->out_end, &j) < 0)
			{
				return HLS_TL_IGNORE;
			}
			d->line = j;
			res->events |= HLS_TL_EV_OPENED;
		}
	}

	s->seen = 1;
	if (!back)
	{
		s->last_in = in;
	}
	s->turn = in - raw;
	s->fate = HLS_TL_WRITE;
	l = get_line(t, d->line);
	out = in + l->offset;
	if (!t->have_end || out + (duration > 0 ? duration : 0) > t->out_end)
	{
		t->out_end = out + (duration > 0 ? duration : 0);
		t->have_end = 1;
	}
	d->started = 1;
	d->last_out = out;
	d->writes++;
	if (handover)
	{
		d->took = 1;
		d->took_line = d->line;
		d->took_out = out;
	}

	res->timeline = d->line;
	res->offset = out - raw;
	res->in = in;
	res->out = out;
	return HLS_TL_WRITE;
}
