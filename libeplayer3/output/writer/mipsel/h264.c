/*
 * linuxdvb output/writer handling.
 *
 * konfetti 2010 based on linuxdvb.c code from libeplayer2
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

/* ***************************** */
/* Includes                      */
/* ***************************** */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <linux/dvb/video.h>
#include <linux/dvb/audio.h>
#include <memory.h>
#include <asm/types.h>
#include <pthread.h>
#include <errno.h>
#include <assert.h>
#include <stdint.h>
#include <poll.h>

#include "stm_ioctls.h"
#include "bcm_ioctls.h"

#include "debug.h"
#include "common.h"
#include "output.h"
#include "debug.h"
#include "misc.h"
#include "pes.h"
#include "writer.h"

/* ***************************** */
/* Makros/Constants              */
/* ***************************** */

/* TV streams have more than 63 slices per frame, two entries each */
#define IOVEC_SIZE                              1024

/* ***************************** */
/* Types                         */
/* ***************************** */

/* ***************************** */
/* Variables                     */
/* ***************************** */

static unsigned char           Head[] = {0, 0, 0, 1};
static int                     initialHeader = 1;
static unsigned int            NalLengthBytes = 1;
static unsigned char           *CodecData     = NULL;
static unsigned int            CodecDataLen   = 0;
static int                     avc3 = 0;
static int                     sps_pps_in_stream = 0;

/* ***************************** */
/* Prototypes                    */
/* ***************************** */

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

// Please see: https://bugzilla.mozilla.org/show_bug.cgi?id=1105771
/* room for the SPS and for the PPS of a packet, with their 16 bit lengths */
#define UPDATE_SETS_SIZE 2048

static int32_t UpdateExtraData(uint8_t **ppExtraData, uint32_t *pExtraDataSize, uint8_t *pData, uint32_t dataSize)
{
	uint8_t *aExtraData = *ppExtraData;

	if (!aExtraData || *pExtraDataSize < 5 || aExtraData[0] != 1 || !pData)
	{
		// Not AVCC or nothing to update with.
		return -1;
	}

	/* the NAL length has 1 to 4 bytes, as told by the avcC */
	uint32_t nalsize = (aExtraData[4] & 3) + 1;

	uint8_t sps[UPDATE_SETS_SIZE];
	uint32_t spsIdx = 0;
	uint32_t numSps = 0;

	uint8_t pps[UPDATE_SETS_SIZE];
	uint32_t ppsIdx = 0;
	uint32_t numPps = 0;

	// Find SPS and PPS NALUs in AVCC data
	uint8_t *d = pData;
	while (d + nalsize < pData + dataSize)
	{
		uint32_t nalLen = 0;
		uint32_t k;
		for (k = 0; k < nalsize; k++)
			nalLen = (nalLen << 8) | d[k];
		if (nalLen > (uint32_t)(pData + dataSize - d - nalsize))
		{
			h264_err("NAL length %u beyond the packet\n", nalLen);
			return -1;
		}

		/* an empty NAL has no type, the byte belongs to the next length */
		uint8_t nalType = nalLen ? d[nalsize] & 0x1f : 0;
		if (nalType == 7)
		{
			/* SPS */
			if (nalLen > 0xffff || spsIdx + 2 + nalLen > sizeof(sps))
			{
				h264_err("SPS no free space to copy...\n");
				return -1;
			}
			// 16 bits size
			sps[spsIdx++] = (uint8_t)(0xFF & (nalLen >> 8));
			sps[spsIdx++] = (uint8_t)(0xFF & nalLen);
			memcpy(&(sps[spsIdx]), d + nalsize, nalLen);
			spsIdx += nalLen;

			numSps += 1;

			h264_printf(10, "SPS len[%u]...\n", nalLen);
		}
		else if (nalType == 8)
		{
			/* PPS; the avcC count of the PPS has 8 bits */
			if (numPps == 255 || nalLen > 0xffff || ppsIdx + 2 + nalLen > sizeof(pps))
			{
				h264_err("PPS not free space to copy...\n");
				return -1;
			}
			// 16 bits size
			pps[ppsIdx++] = (uint8_t)(0xFF & (nalLen >> 8));
			pps[ppsIdx++] = (uint8_t)(0xFF & nalLen);
			memcpy(&(pps[ppsIdx]), d + nalsize, nalLen);
			ppsIdx += nalLen;

			numPps += 1;

			h264_printf(10, "PPS len[%u]...\n", nalLen);
		}
		d += nalsize + nalLen;
	}

	/* profile and level are taken from the first SPS, the SPS count has 5 bits */
	if (numSps == 0 || numSps > 31 || spsIdx < 6)
	{
		return -1;
	}

	uint32_t idx = 0;
	aExtraData = malloc(7 + spsIdx + ppsIdx);
	if (!aExtraData)
	{
		h264_err("allocating codec data failed\n");
		return -1;
	}
	*ppExtraData = aExtraData;
	aExtraData[idx++] = 0x1;            // version
	aExtraData[idx++] = sps[3];         // profile
	aExtraData[idx++] = sps[4];         // profile compat
	aExtraData[idx++] = sps[5];         // level
	aExtraData[idx++] = 0xfc | (nalsize - 1); // nal size - 1

	aExtraData[idx++] = 0xe0 | numSps;
	memcpy(&(aExtraData[idx]), sps, spsIdx);
	idx += spsIdx;

	aExtraData[idx++] = numPps;
	if (numPps)
	{
		memcpy(&(aExtraData[idx]), pps, ppsIdx);
		idx += ppsIdx;
	}

	h264_printf(10, "aExtraData len[%u]...\n", idx);
	*pExtraDataSize = idx;
	return 0;
}

static int32_t PreparCodecData(unsigned char *data, unsigned int cd_len, unsigned int *NalLength)
{
	h264_printf(10, "H264 check codec data..!\n");
	int32_t ret = -100;
	if (data)
	{
		unsigned int tmp_len = 0;

		h264_printf(10, "H264 have codec data..!\n");
		if (cd_len > 7 && data[0] == 1)
		{
			/* avcC: the number of SPS is in data[5], each SPS and PPS has
			 * a 16 bit length. There may be several of each (ffmpeg
			 * writes one per SPS/PPS found in the stream, also repeated
			 * ones): put every one with a start code into CodecData */
			unsigned int num_sps = data[5] & 0x1f;
			unsigned int num_pps = 0;
			unsigned int cd_pos = 6;
			unsigned int n = 0;
			/* each entry grows by 2 bytes, its 16 bit length becoming a
			 * start code, and there are at most 31 SPS and 255 PPS */
			unsigned int tmp_size = cd_len + 2 * (0x1f + 0xff);
			unsigned char *tmp = malloc(tmp_size);

			ret = tmp ? 0 : -6;
			for (n = 0; n < num_sps && ret == 0; n++)
			{
				unsigned int len;
				if (cd_len < cd_pos + 2)
				{
					ret = -2;
					break;
				}
				len = (data[cd_pos] << 8) | data[cd_pos + 1];
				cd_pos += 2;
				if (cd_len < cd_pos + len || tmp_len + sizeof(Head) + len > tmp_size)
				{
					ret = -2;
					break;
				}
				memcpy(tmp + tmp_len, Head, sizeof(Head));
				tmp_len += sizeof(Head);
				memcpy(tmp + tmp_len, data + cd_pos, len);
				/* each SPS, not only the first: a later SPS with the
				 * same id replaces an earlier one in the decoder, so an
				 * unpatched repeat would undo the level patch */
				if (len > 3)
				{
					unsigned int i = 0;
					uint8_t profile_num[] = { 66, 77, 88, 100 };
					uint8_t profile_cmp[2] = { 0x67, 0x00 };
					const char *profile_str[] = { "baseline", "main", "extended", "high" };
					/* avoid compiler warning */
					if (*profile_str) {}
					for (i = 0; i < 4; ++i)
					{
						profile_cmp[1] = profile_num[i];
						if (!memcmp(tmp + tmp_len, profile_cmp, 2))
						{
							uint8_t level_org = tmp[tmp_len + 3];
							if (level_org > 0x29)
							{
								h264_printf(10, "H264 %s profile@%d.%d patched down to 4.1!", profile_str[i], level_org / 10, level_org % 10);
								tmp[tmp_len + 3] = 0x29; // level 4.1
							}
							else
							{
								h264_printf(10, "H264 %s profile@%d.%d", profile_str[i], level_org / 10, level_org % 10);
							}
							break;
						}
					}
				}
				tmp_len += len;
				cd_pos += len;
			}

			if (ret == 0)
			{
				if (cd_len < cd_pos + 1)
					ret = -3;
				else
					num_pps = data[cd_pos++];
			}

			for (n = 0; n < num_pps && ret == 0; n++)
			{
				unsigned int len;
				if (cd_len < cd_pos + 2)
				{
					ret = -4;
					break;
				}
				len = (data[cd_pos] << 8) | data[cd_pos + 1];
				cd_pos += 2;
				if (cd_len < cd_pos + len || tmp_len + sizeof(Head) + len > tmp_size)
				{
					ret = -4;
					break;
				}
				memcpy(tmp + tmp_len, Head, sizeof(Head));
				tmp_len += sizeof(Head);
				memcpy(tmp + tmp_len, data + cd_pos, len);
				tmp_len += len;
				cd_pos += len;
			}

			if (ret == 0 && (num_sps == 0 || num_pps == 0))
				ret = -5;

			if (ret == 0)
			{
				CodecData = tmp;
				CodecDataLen = tmp_len;

				*NalLength = (data[4] & 0x03) + 1;
				h264_printf(10, "H264 codec data: %u SPS, %u PPS, len %u\n", num_sps, num_pps, tmp_len);
			}
			else
			{
				h264_printf(10, "codec_data too short(%d): %u SPS, %u PPS, size %u\n", -ret, num_sps, num_pps, cd_len);
				free(tmp);
			}
		}
		else if (cd_len <= 7)
		{
			h264_printf(10, "codec_data too short(1)");
			ret = -1;
		}
		else
		{
			h264_printf(10, "wrong avcC version %d!", data[0]);
		}
	}
	else
	{
		*NalLength = 0;
	}

	return ret;
}

static int reset()
{
	initialHeader = 1;
	avc3 = 0;
	sps_pps_in_stream = 0;
	return 0;
}

static int writeData(WriterAVCallData_t *call)
{
	unsigned char           PesHeader[PES_MAX_HEADER_SIZE];
	unsigned long long int  VideoPts;
	unsigned int            TimeDelta;
	unsigned int            TimeScale;
	unsigned int            len = 0;
	int ic = 0;
	struct iovec iov[IOVEC_SIZE];
	h264_printf(20, "\n");

	if (call == NULL)
	{
		h264_err("call data is NULL...\n");
		return 0;
	}

	TimeDelta = call->FrameRate;
	TimeScale = call->FrameScale;
	/* avoid compiler warnings */
	if (TimeDelta) {}
	if (TimeScale) {}
	VideoPts  = call->Pts;

	h264_printf(20, "VideoPts %lld - %d %d\n", call->Pts, TimeDelta, TimeScale);

	if ((call->data == NULL) || (call->len <= 0))
	{
		h264_err("NULL Data. ignoring...\n");
		return 0;
	}

	if (call->fd < 0)
	{
		h264_err("file pointer < 0. ignoring ...\n");
		return 0;
	}

	/* AnnexA */
	if (!avc3 && ((1 < call->private_size && call->private_data[0] == 0) ||
			((call->len > 3) && ((call->data[0] == 0x00 && call->data[1] == 0x00 && call->data[2] == 0x00 && call->data[3] == 0x01) ||
					(call->data[0] == 0xff && call->data[1] == 0xff && call->data[2] == 0xff && call->data[3] == 0xff)))))
	{
		uint32_t i = 0;
		uint8_t InsertPrivData = !sps_pps_in_stream;
		uint32_t FakeStartCode = (call->Version << 8) | PES_VERSION_FAKE_START_CODE;
		iov[ic++].iov_base = PesHeader;

		while (InsertPrivData && i < 36 && (call->len - i) > 5)
		{
			if ((call->data[i] == 0x00 && call->data[i + 1] == 0x00 && call->data[i + 2] == 0x00 && call->data[i + 3] == 0x01 && (call->data[i + 4] == 0x67 || call->data[i + 4] == 0x68)))
			{
				InsertPrivData = 0;
				sps_pps_in_stream = 1;
			}
			i += 1;
		}

		if (InsertPrivData && call->private_size > 0 /*&& initialHeader*/) // some rtsp streams can update codec data at runtime
		{
			initialHeader = 0;
			iov[ic].iov_base  = call->private_data;
			iov[ic++].iov_len = call->private_size;
		}

		iov[ic].iov_base  = call->data;
		iov[ic++].iov_len = call->len;

		iov[0].iov_len = InsertPesHeader(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, FakeStartCode);

		return call->WriteV(call->fd, iov, ic);
	}
	else if (!call->private_data || call->private_size < 7 || 1 != call->private_data[0])
	{
		h264_err("No valid private data available! [%d]\n", (int)call->private_size);
		return 0;
	}

	uint32_t PacketLength = 0;

	ic = 0;
	iov[ic++].iov_base = PesHeader;

	if (!avc3)
	{
		if (CodecData)
		{
			free(CodecData);
			CodecData = NULL;
		}

		uint8_t  *private_data = call->private_data;
		uint32_t  private_size = call->private_size;

		if (PreparCodecData(private_data, private_size, &NalLengthBytes))
		{
			UpdateExtraData(&private_data, &private_size, call->data, call->len);
			PreparCodecData(private_data, private_size, &NalLengthBytes);
		}

		if (private_data != call->private_data)
		{
			/* a packet without parameter sets: look again in the next one */
			if (CodecData != NULL)
				avc3 = 1;
			free(private_data);
			private_data = NULL;
		}

		if (CodecData != NULL)
		{
			iov[ic].iov_base  = CodecData;
			iov[ic++].iov_len = CodecDataLen;
			PacketLength     += CodecDataLen;
			initialHeader = 0;
		}
	}

	if (CodecData != NULL)
	{
		uint32_t pos = 0;
		do
		{
			/* two entries per NAL; the whole access unit or nothing */
			if (ic + 2 > IOVEC_SIZE)
			{
				h264_err(">> Drop data due to ic overflow\n");
				return -1;
			}

			uint32_t pack_len = 0;
			uint32_t i = 0;
			if (call->len - pos < NalLengthBytes)
			{
				h264_err("packet too short for a NAL length [%u]\n", call->len);
				break;
			}
			for (i = 0; i < NalLengthBytes; i++, pos++)
			{
				pack_len <<= 8;
				pack_len += call->data[pos];
			}

			/* pos + pack_len could wrap in 32 bit */
			if (pack_len > call->len - pos)
			{
				pack_len = call->len - pos;
			}

			iov[ic].iov_base  = Head;
			iov[ic++].iov_len = sizeof(Head);
			PacketLength += sizeof(Head);

			iov[ic].iov_base  = call->data + pos;
			iov[ic++].iov_len = pack_len;
			PacketLength     += pack_len;

			pos += pack_len;

		}
		while ((pos + NalLengthBytes) < call->len);

		h264_printf(10, "<<<< PacketLength [%d]\n", PacketLength);
		iov[0].iov_len = InsertPesHeader(PesHeader, -1, MPEG_VIDEO_PES_START_CODE, VideoPts, 0);

		len = call->WriteV(call->fd, iov, ic);
		PacketLength += iov[0].iov_len;
		if (PacketLength != len)
		{
			h264_err("<<<< not all data have been written [%d/%d]\n", len, PacketLength);
		}
	}

	h264_printf(10, "< len %d\n", len);
	return len;
}

/* ***************************** */
/* Writer  Definition            */
/* ***************************** */

static WriterCaps_t caps =
{
	"h264",
	eVideo,
	"V_MPEG4/ISO/AVC",
	VIDEO_ENCODING_H264,
	STREAMTYPE_MPEG4_H264,
	CT_H264
};

struct Writer_s WriterVideoH264 =
{
	&reset,
	&writeData,
	&caps
};
