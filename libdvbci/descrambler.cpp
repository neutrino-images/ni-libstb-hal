#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>

#include <linux/dvb/ca.h>

#include "misc.h"
#include "descrambler.h"

#include <config.h>

static const char *FILENAME = "[descrambler]";

static int desc_fd = -1;
static int desc_user_count = 0;

/* The drivers of the HiSilicon boxes with a CI slot (hd61, Zgemma H9 combo)
   have no /dev/ciplus_ca0 but one CI+ device per slot, /dev/ciplus0 and
   /dev/ciplus1. It takes a single request, number 0, with the key and the IV
   in one block, and finds the pids by itself. Taken from the way Zgemma's
   ciplushelper talks to it; the ca devices refuse the CI+ keys there. */
#define CIPLUS_SLOTS 2
static int slot_fd[CIPLUS_SLOTS] = { -1, -1 };
/* the program number currently keyed on each slot device, -1 = none. The
   driver keeps one descrambling context per program and only drops it when the
   device is closed; on a channel switch the old program must be released, or
   its contexts pile up and after a few zaps nothing descrambles (black). Zgemma's
   ciplushelper closes the slot device per program for the same reason. */
static int slot_program[CIPLUS_SLOTS] = { -1, -1 };

#define CIPLUS_SET_KEY 0

enum ciplus_cipher
{
	CIPLUS_CIPHER_DES = 1,
	CIPLUS_CIPHER_AES = 2,
};

struct ciplus_key
{
	uint32_t program;       /* program number of the service */
	uint32_t clear;         /* 0 = set the key, 1 = stop descrambling */
	uint32_t parity;        /* 0 = even, 1 = odd */
	uint32_t cipher;        /* ciplus_cipher */
	uint8_t key[16];
	uint8_t iv[16];
};

#ifndef CA_SET_PID
typedef struct ca_pid
{
	unsigned int pid;
	int index;      /* -1 == disable*/
} ca_pid_t;

#define CA_SET_PID _IOW('o', 135, ca_pid_t)
#endif

#ifndef CA_SET_DESCR_DATA
enum ca_descr_data_type
{
	CA_DATA_IV,
	CA_DATA_KEY,
};

enum ca_descr_parity
{
	CA_PARITY_EVEN,
	CA_PARITY_ODD,
};

struct ca_descr_data
{
	unsigned int index;
	enum ca_descr_parity parity;
	enum ca_descr_data_type data_type;
	unsigned int length;
	unsigned char *data;
};

#define CA_SET_DESCR_DATA _IOW('o', 137, struct ca_descr_data)
#endif

#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE

static const char *descrambler_filename = "/dev/ciplus_ca0";

int descrambler_set_key(int index, int parity, unsigned char *data)
{
	struct ca_descr_data d;
	int ret;

	printf("%s -> %s\n", FILENAME, __FUNCTION__);

	if (descrambler_open())
	{
		//printf("Complete Data-> Index: (%d) Parity: (%d) -> ", index, parity);
		//hexdump(data, 32);

		d.index = index;
		d.parity = (ca_descr_parity)parity;
		d.data_type = CA_DATA_KEY;
		d.length = 16;
		d.data = data;

		printf("AES Index: (%d) Parity: (%d) -> ", d.index, d.parity);
		hexdump(d.data, 16);

		ret = ioctl(desc_fd, CA_SET_DESCR_DATA, &d);
		if (ret)
		{
			printf("CA_SET_DESCR_DATA (AES) index=%d parity=%d (errno=%d %s)\n", index, parity, errno, strerror(errno));
		}

		d.index = index;
		d.parity = (ca_descr_parity)parity;
		d.data_type = CA_DATA_IV;
		d.length = 16;
		d.data = data + 16;

		printf("IV Index:  (%d) Parity: (%d) -> ", d.index, d.parity);
		hexdump(d.data, 16);

		ret = ioctl(desc_fd, CA_SET_DESCR_DATA, &d);
		if (ret)
		{
			printf("CA_SET_DESCR_DATA (IV) index=%d parity=%d (errno=%d %s)\n", index, parity, errno, strerror(errno));
		}

	}
	return 0;
}

#else

static const char *descrambler_filename = "/dev/dvb/adapter0/ca3";

/* Byte 0 to 15 are AES Key, Byte 16 to 31 are IV */

int descrambler_set_key(int index, int parity, unsigned char *data)
{
	struct ca_descr_data d;

	printf("%s -> %s\n", FILENAME, __FUNCTION__);

	index |= 0x100;

	if (descrambler_open())
	{
		d.index = index;
		d.parity = (ca_descr_parity)parity;
		d.data_type = CA_DATA_KEY;
		d.length = 32;
		d.data = data;
#if 0
		printf("Index: %d Parity: (%d) -> ", d.index, d.parity);
		hexdump(d.data, 32);
#endif
		if (ioctl(desc_fd, CA_SET_DESCR_DATA, &d))
		{
			printf("CA_SET_DESCR_DATA index=%d parity=%d (errno=%d %s)\n", index, parity, errno, strerror(errno));
		}

		printf("Index: %d Parity: (%d) -> ", d.index, d.parity);
		hexdump(d.data, 32);
	}
	return 0;
}
#endif

/* we don't use this for sh4 ci cam ! */

int descrambler_set_pid(int index, int enable, int pid)
{
	struct ca_pid p;
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
	unsigned int flags = 0x80;

	if (index)
		flags |= 0x40;

	if (enable)
		flags |= 0x20;

	p.index = flags;
	p.pid = pid;
#else
	p.index = index;
	if (enable)
		p.pid = pid;
	else
		p.pid = -1;
#endif

	printf("CA_SET_PID pid=0x%04x index=0x%04x\n", p.pid, p.index);
	if (ioctl(desc_fd, CA_SET_PID, &p) == -1)
		printf("CA_SET_PID pid=0x%04x index=0x%04x (errno=%d %s)\n", p.pid, p.index, errno, strerror(errno));

	return 0;
}

bool descrambler_open(void)
{
	if (desc_fd >= 0)
		return true;
	desc_fd = open(descrambler_filename, O_RDWR | O_NONBLOCK);
	if (desc_fd < 0)
	{
		printf("cannot open %s\n", descrambler_filename);
		return false;
	}
	return true;
}

int descrambler_init(void)
{
	desc_user_count++;
	if (access(descrambler_filename, F_OK) == 0)
		descrambler_open();
	printf("%s -> %s %d\n", FILENAME, __FUNCTION__, desc_user_count);
	return 0;
}

void descrambler_close(void)
{
	if (desc_fd >= 0)
		close(desc_fd);
	desc_fd = -1;

	for (int i = 0; i < CIPLUS_SLOTS; i++)
	{
		if (slot_fd[i] < 0)
			continue;
		descrambler_slot_clear_key(i, 0);
		close(slot_fd[i]);
		slot_fd[i] = -1;
		slot_program[i] = -1;
	}
}

void descrambler_deinit(void)
{
	desc_user_count--;
	if (desc_user_count <= 0)
		descrambler_close();
}

/* true if the keys of this slot go to a CI+ device of its own */
bool descrambler_slot_open(int slot)
{
	char name[32];

	if (slot < 0 || slot >= CIPLUS_SLOTS)
		return false;
	if (slot_fd[slot] >= 0)
		return true;
	/* hd51 and its relatives have both, there the common one is right */
	if (access(descrambler_filename, F_OK) == 0)
		return false;

	snprintf(name, sizeof(name), "/dev/ciplus%d", slot);
	slot_fd[slot] = open(name, O_RDWR | O_CLOEXEC);
	if (slot_fd[slot] < 0)
	{
		if (errno != ENOENT)
			printf("%s cannot open %s: %s\n", FILENAME, name, strerror(errno));
		return false;
	}
	printf("%s slot %d uses %s\n", FILENAME, slot, name);
	return true;
}

static int descrambler_slot_send(int slot, struct ciplus_key *k)
{
	int ret = ioctl(slot_fd[slot], CIPLUS_SET_KEY, k);

	/* the key itself stays out of the log */
	printf("%s slot %d program=0x%04x %s parity=%d: ", FILENAME, slot, k->program, k->clear ? "clear" : "key", k->parity);
	if (ret < 0)
		printf("errno=%d %s\n", errno, strerror(errno));
	else
		printf("ok (%d)\n", ret);
	return ret < 0 ? -1 : 0;
}

/* Byte 0 to 15 are AES Key, Byte 16 to 31 are IV */
int descrambler_slot_set_key(int slot, int program, int parity, const unsigned char *data)
{
	struct ciplus_key k;

	if (slot < 0 || slot >= CIPLUS_SLOTS)
		return -1;

	/* a different program than last time: release the old one's context in the
	   driver (clear, then close so it is really dropped) and reopen fresh, the
	   way ciplushelper does per program. Without this the driver's per-program
	   contexts accumulate over channel switches until it stops descrambling. */
	if (slot_program[slot] >= 0 && slot_program[slot] != program)
	{
		descrambler_slot_clear_key(slot, slot_program[slot]);
		if (slot_fd[slot] >= 0)
		{
			close(slot_fd[slot]);
			slot_fd[slot] = -1;
		}
		slot_program[slot] = -1;
	}

	if (!descrambler_slot_open(slot))
		return -1;

	memset(&k, 0, sizeof(k));
	k.program = program;
	k.parity = parity;
	k.cipher = CIPLUS_CIPHER_AES;
	memcpy(k.key, data, sizeof(k.key));
	memcpy(k.iv, data + 16, sizeof(k.iv));
	if (descrambler_slot_send(slot, &k) < 0)
		return -1;
	slot_program[slot] = program;
	return 0;
}

int descrambler_slot_clear_key(int slot, int program)
{
	struct ciplus_key k;

	if (!descrambler_slot_open(slot))
		return -1;

	memset(&k, 0, sizeof(k));
	k.program = program;
	k.clear = 1;
	int ret = descrambler_slot_send(slot, &k);
	slot_program[slot] = -1;
	return ret;
}
