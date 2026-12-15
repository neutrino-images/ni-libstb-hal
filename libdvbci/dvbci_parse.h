/*
 * Parsing of what a CI module sends on the session layer: the header of
 * a session message, the application messages behind it and the screens
 * of the MMI resource. Every read is checked against the end of the
 * data. Nothing in here depends on a slot or a session.
 *
 * Copyright (C) 2026 Thilo Graf
 *
 * License: GPL-2.0-or-later
 */
#ifndef __dvbci_dvbci_parse_h
#define __dvbci_dvbci_parse_h

#include <stddef.h>

#include <mmi.h>

/* Reads a length field of at most avail bytes. Returns the number of
   bytes the field takes, 0 when it is not complete. A value an int
   cannot hold comes back as INT_MAX. */
int ciParseLengthField(const unsigned char *pkt, size_t avail, int &len);

struct ciSessionHeader
{
	unsigned char tag;
	/* behind tag and length field */
	const unsigned char *data;
	int data_len;
	/* tag, length field and data */
	size_t size;
};

/* Header of a session message. False when it is cut off or shorter than
   its tag needs: four bytes of resource id for an open request (0x91),
   a status byte and the session number for a create response (0x94),
   the session number for everything else. */
bool ciParseSessionHeader(const unsigned char *pkt, size_t len, ciSessionHeader &header);

struct ciApdu
{
	/* three bytes */
	const unsigned char *tag;
	const unsigned char *data;
	/* bytes of data, never more than the message holds */
	int len;
	/* what the length field said */
	int announced;
};

/* Takes the next application message off pkt/len. False when the rest
   does not hold a tag and a length field. One or two bytes left over
   behind a message are added to it. */
bool ciNextApdu(const unsigned char *&pkt, size_t &len, ciApdu &apdu);

/* Body of an enquiry. False when its two leading bytes are missing.
   The slot is left to the caller. */
bool ciParseEnquiry(const unsigned char *data, int len, MMI_ENQUIRY_INFO &enquiry);

/* Body of a menu or a list. False when the choice counter is missing.
   A text that does not fit into the data ends the screen; the texts in
   front of it stay. Choices beyond MAX_MMI_ITEMS are read and dropped.
   The slot is left to the caller.

   Texts are copied as bytes and cut to the size of their field, whose
   last byte stays zero. A cut UTF-16 text (table byte 0x11) keeps whole
   characters only. */
bool ciParseMenuList(const unsigned char *data, int len, MMI_MENU_LIST_INFO &list);

#endif
