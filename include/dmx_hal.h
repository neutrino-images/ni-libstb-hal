/*
 * (C) 2010-2013 Stefan Seyfried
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

#ifndef __DMX_HAL_H__
#define __DMX_HAL_H__

#include <config.h>

/* the coolstream's demux is libcoolstream's own */
#if HAVE_CST_HARDWARE
#if BOXMODEL_CST_HD1
#include "../libcoolstream/hd1/dmx_cs.h"
#else
#include "../libcoolstream/hd2/dmx_cs.h"
#endif
#else

#include <cstdlib>
#include <vector>
#include <inttypes.h>
#include <linux/dvb/dmx.h>
#include "cs_types.h"

/* this is the number of different cDemux() units, not the number of
 * /dev/dvb/.../demuxX devices! */
#if BOXMODEL_VUULTIMO4K
#define MAX_DMX_UNITS 24
#elif BOXMODEL_VUSOLO4K || BOXMODEL_VUDUO4K || BOXMODEL_VUDUO4KSE || BOXMODEL_VUUNO4KSE || BOXMODEL_VUUNO4K
#define MAX_DMX_UNITS 16
#elif BOXMODEL_HD51
#define MAX_DMX_UNITS 8
#elif BOXMODEL_BRE2ZE4K || BOXMODEL_H7 || BOXMODEL_E4HDULTRA || BOXMODEL_PROTEK4K || BOXMODEL_MULTIBOX || BOXMODEL_MULTIBOXSE  || BOXMODEL_HD60 || BOXMODEL_HD61
#define MAX_DMX_UNITS 5
#else
#define MAX_DMX_UNITS 4
#endif

#ifndef DMX_SET_SOURCE
/**
 * DMX_SET_SOURCE and dmx_source enum removed on 4.14 kernel
 * From Github.com/OpenPLI/enigma2 commit 7996dbb
**/
enum dmx_source
{
	DMX_SOURCE_FRONT0 = 0,
	DMX_SOURCE_FRONT1,
	DMX_SOURCE_FRONT2,
	DMX_SOURCE_FRONT3,
#if BOXMODEL_VUPLUS_ARM
	DMX_SOURCE_DVR0 = 32,
#else
	DMX_SOURCE_DVR0 = 16,
#endif
	DMX_SOURCE_DVR1,
	DMX_SOURCE_DVR2,
	DMX_SOURCE_DVR3
};
#define DMX_SET_SOURCE _IOW('o', 49, enum dmx_source)
#endif

typedef enum
{
	DMX_INVALID = 0,
	DMX_VIDEO_CHANNEL = 1,
	DMX_AUDIO_CHANNEL,
	DMX_PES_CHANNEL,
	DMX_PSI_CHANNEL,
	DMX_TP_CHANNEL,
	DMX_PCR_ONLY_CHANNEL
} DMX_CHANNEL_TYPE;

typedef struct
{
	int fd;
	unsigned short pid;
} pes_pids;

class cRecord;
class cPlayback;
class cDemux
{
		friend class cRecord;
		friend class cPlayback;
	public:
		bool Open(DMX_CHANNEL_TYPE pes_type, void *x = NULL, int y = 0);
		void Close(void);
		bool Start(bool record = false);
		bool Stop(void);
		int Read(unsigned char *buff, int len, int Timeout = 0);
		bool sectionFilter(unsigned short pid, const unsigned char *const filter, const unsigned char *const mask, int len, int Timeout = 0, const unsigned char *const negmask = NULL);
		bool pesFilter(const unsigned short pid);
		void SetSyncMode(AVSYNC_TYPE mode);
		void *getBuffer();
		void *getChannel();
		DMX_CHANNEL_TYPE getChannelType(void) { return dmx_type; };
		bool addPid(unsigned short pid);
		void getSTC(int64_t *STC);
		int getUnit(void);
		static bool SetSource(int unit, int source);
		static int GetSource(int unit);
		/* Mark a unit as already source-bound externally so the next
		 * _open() on it skips its automatic DMX_SET_SOURCE call. Use
		 * when DVR-loopback or another non-FRONT source has been
		 * configured directly via raw ioctl. */
		static void markSourceInitialized(int unit);
		int getFD(void) { return fd; }; /* needed by cPlayback class */
		cDemux(int num = 0);
		~cDemux();
	private:
		void removePid(unsigned short Pid); /* needed by cRecord class */
		int num;
		int fd;
		int buffersize;
		uint16_t pid;
		uint8_t flt;
		std::vector<pes_pids> pesfds;
		DMX_CHANNEL_TYPE dmx_type;
		void *pdata;
};

#endif // HAVE_CST_HARDWARE
#endif // __DMX_HAL_H__
