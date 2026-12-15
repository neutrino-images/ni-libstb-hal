/*
 * Parsing of what a CI module sends on the session layer.
 *
 * Copyright (C) 2026 Thilo Graf
 *
 * License: GPL-2.0-or-later
 */
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "dvbci_parse.h"

int ciParseLengthField(const unsigned char *pkt, size_t avail, int &len)
{
	len = 0;
	if (avail < 1)
		return 0;

	if (!(pkt[0] & 0x80))
	{
		len = pkt[0];
		return 1;
	}

	size_t count = pkt[0] & 0x7F;
	if (count + 1 > avail)
		return 0;

	unsigned int value = 0;
	bool fits = true;
	for (size_t i = 0; i < count; ++i)
	{
		if (value > ((unsigned int) INT_MAX >> 8))
			fits = false;
		else
			value = (value << 8) | pkt[i + 1];
	}
	len = fits ? (int) value : INT_MAX;
	return count + 1;
}

bool ciParseSessionHeader(const unsigned char *pkt, size_t len, ciSessionHeader &header)
{
	if (len < 1)
		return false;

	header.tag = pkt[0];
	int llen = ciParseLengthField(pkt + 1, len - 1, header.data_len);
	if (!llen)
		return false;

	size_t need = 2;
	if (header.tag == 0x91)
		need = 4;
	else if (header.tag == 0x94)
		need = 3;

	size_t data_len = header.data_len;
	if (data_len < need || data_len > len - 1 - llen)
		return false;

	header.data = pkt + 1 + llen;
	header.size = 1 + llen + data_len;
	return true;
}

bool ciNextApdu(const unsigned char *&pkt, size_t &len, ciApdu &apdu)
{
	if (len < 3)
		return false;

	int alen;
	int llen = ciParseLengthField(pkt + 3, len - 3, alen);
	if (!llen)
		return false;

	apdu.tag = pkt;
	apdu.data = pkt + 3 + llen;
	apdu.announced = alen;
	pkt += 3 + llen;
	len -= 3 + llen;

	/* too long for the message, or one or two bytes short of its end */
	if ((size_t) alen > len || len - alen < 3)
		alen = len;

	apdu.len = alen;
	pkt += alen;
	len -= alen;
	return true;
}

/* false: the text was cut to its field */
static bool copyText(char *dst, size_t size, const unsigned char *src, size_t n)
{
	bool whole = true;
	if (n > size - 1)
	{
		whole = false;
		n = size - 1;
		/* the table byte and an even number of bytes behind it */
		if (src[0] == 0x11 && !(n & 1))
			n--;
	}
	memcpy(dst, src, n);
	return whole;
}

bool ciParseEnquiry(const unsigned char *data, int len, MMI_ENQUIRY_INFO &enquiry)
{
	memset(&enquiry, 0, sizeof(enquiry));
	if (len < 2)
		return false;

	enquiry.blind = data[0] & 1;
	enquiry.answerlen = data[1];
	if (!copyText(enquiry.enquiryText, sizeof(enquiry.enquiryText), data + 2, len - 2))
		printf("[CI MMI] PROTOCOL: enquiry text of %d bytes cut to its field\n", len - 2);
	return true;
}

bool ciParseMenuList(const unsigned char *data, int len, MMI_MENU_LIST_INFO &list)
{
	memset(&list, 0, sizeof(list));
	if (len < 1)
		return false;

	const unsigned char *d = data;
	size_t left = len;

	int n = *d++;
	left--;

	/* 0xFF: the number of choices is not known */
	if (n == 0xFF)
		n = 0;
	else
		n++;

	int dropped = 0;

	for (int i = 0; i < (n + 3); ++i)
	{
		int textlen;
		bool whole = true;
		if (left < 3)
			break;

		int llen = ciParseLengthField(d + 3, left - 3, textlen);
		if (!llen || (size_t) textlen > left - 3 - llen)
		{
			printf("[CI MMI] PROTOCOL: text %d does not fit into the data\n", i);
			break;
		}
		d += 3 + llen;
		left -= 3 + llen;

		printf("%d bytes text > ", textlen);

		if (i == 0) /* title */
			whole = copyText(list.title, sizeof(list.title), d, textlen);
		else if (i == 1) /* subtitle */
			whole = copyText(list.subtitle, sizeof(list.subtitle), d, textlen);
		else if (i == 2) /* bottom */
			whole = copyText(list.bottom, sizeof(list.bottom), d, textlen);
		else if (list.choice_nb < MAX_MMI_ITEMS) /* text */
		{
			whole = copyText(list.choice_item[list.choice_nb], sizeof(list.choice_item[0]), d, textlen);
			list.choice_nb++;
			printf("%d. ", list.choice_nb);
		}
		else
			dropped++;

		left -= textlen;
		for (int k = 0; k < textlen; k++)
			printf("%c", *d++);
		printf("\n");
		if (!whole)
			printf("[CI MMI] PROTOCOL: text %d of %d bytes cut to its field\n", i, textlen);
	}
	if (dropped)
		printf("[CI MMI] PROTOCOL: %d choices beyond the first %d dropped\n", dropped, MAX_MMI_ITEMS);
	return true;
}
