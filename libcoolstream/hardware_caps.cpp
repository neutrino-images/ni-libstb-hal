/*
 * determine the capabilities of the hardware.
 * part of libstb-hal
 *
 * (C) 2010-2012,2016 Stefan Seyfried
 *
 * License: GPL v2 or later
 */
#include "cs_api.h"
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/dvb/frontend.h>
#include "hardware_caps.h"

static int initialized = 0;

/* The frontends are asked here, before neutrino opens them: as neutrino does,
   on adapters 0 to 3, frontends 0 to 3, and every one that opens counts. They
   are opened for reading only, because a writer's open starts the frontend
   up; a tuner another program holds for writing counts all the same. */
static int frontend_count(void)
{
	int count = 0;
	char name[32];
	for (int a = 0; a < 4; a++)
		for (int f = 0; f < 4; f++) {
			snprintf(name, sizeof(name), "/dev/dvb/adapter%d/frontend%d", a, f);
			int fd = open(name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
			if (fd < 0)
				continue;
			count++;
			close(fd);
		}
	return count;
}

/* -1 when it cannot be told */
static int frontend0_is_sat(void)
{
	struct dvb_frontend_info info;
	int fd = open("/dev/dvb/adapter0/frontend0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -1;
	int ret = ioctl(fd, FE_GET_INFO, &info);
	close(fd);
	if (ret < 0)
		return -1;
	return info.type == FE_QPSK;
}

static hw_caps_t caps;

hw_caps_t *get_hwcaps(void)
{
	if (initialized)
		return &caps;

	int rev = cs_get_revision();
	int chip = cs_get_chip_type();

	caps.has_fan = (rev < 8);
	caps.has_HDMI = 1;
	caps.has_HDMI_input = 0;
	caps.has_SCART = (rev != 10);
	caps.has_SCART_input = 0;
	caps.has_YUV_cinch = 1;
	caps.can_pip = 1;
	caps.pip_devs = 1;
	caps.can_cpufreq = (rev < 9);
	caps.can_shutdown = (rev > 7);
	caps.can_cec = 1;
	caps.display_type = HW_DISPLAY_LINE_TEXT;
	caps.display_xres = 12;
	caps.display_yres = 0;
	caps.display_can_deepstandby = (rev > 7);
	caps.display_can_set_brightness = 1;
	caps.display_can_umlauts = 1;
	caps.display_has_statusline = 1;
	caps.display_has_colon = 0;
	caps.has_button_timer = 0;
	caps.has_button_vformat = 1;
	caps.can_ar_14_9 = 1;
	caps.can_ps_14_9 = 1;
	caps.force_tuner_2G = 0;
	strcpy(caps.startup_file, "");
	strcpy(caps.boxvendor, "Coolstream");
	/* an update is an img for the system partition;
	   mtd3 on the HD1 series, mtd0 on the HD2 series */
	strcpy(caps.update_filemask, "img");
	strcpy(caps.update_mtd, "/dev/mtd0");
	switch (rev) {
	case 6:
	case 7: // Black Stallion Edition
		strcpy(caps.boxmodel, "nevis");
		strcpy(caps.boxname, "HD1");
		strcpy(caps.boxarch, "Nevis");
		strcpy(caps.update_mtd, "/dev/mtd3");
		caps.force_tuner_2G = 1;
		// only the SAT-HD1 has a fan
		if (frontend0_is_sat() == 0)
			caps.has_fan = 0;
		break;
	case 8:
		strcpy(caps.boxmodel, "nevis");
		// the Neo Twin is a Neo with two frontends
		strcpy(caps.boxname, frontend_count() > 1 ? "Neo Twin" : "Neo");
		strcpy(caps.boxarch, "Nevis");
		strcpy(caps.update_mtd, "/dev/mtd3");
		caps.force_tuner_2G = 1;
		break;
	case 9:
		strcpy(caps.boxmodel, "apollo");
		strcpy(caps.boxname, "Tank");
		strcpy(caps.boxarch, "Apollo");
		break;
	case 10:
		strcpy(caps.boxmodel, "nevis");
		strcpy(caps.boxname, "Zee");
		strcpy(caps.boxarch, "Nevis");
		strcpy(caps.update_mtd, "/dev/mtd3");
		caps.force_tuner_2G = 1;
		break;
	case 11:
		if (chip == CS_CHIP_SHINER)
		{
			strcpy(caps.boxmodel, "shiner");
			strcpy(caps.boxname, "Trinity");
			strcpy(caps.boxarch, "Shiner");
		}
		else
		{
			strcpy(caps.boxmodel, "kronos");
			strcpy(caps.boxname, "Trinity V2");
			strcpy(caps.boxarch, "Kronos");
		}
		caps.display_can_set_brightness = 0;
		caps.display_has_statusline = 0;
		break;
	case 12:
		strcpy(caps.boxmodel, "kronos");
		strcpy(caps.boxname, "Zee2");
		strcpy(caps.boxarch, "Kronos");
		break;
	case 13:
		strcpy(caps.boxmodel, "kronos_v2");
		strcpy(caps.boxname, "Link");
		strcpy(caps.boxarch, "Kronos");
		caps.display_has_statusline = 0;
		break;
	case 14:
		strcpy(caps.boxmodel, "kronos_v2");
		strcpy(caps.boxname, "Trinity Duo");
		strcpy(caps.boxarch, "Kronos");
		caps.display_can_set_brightness = 0;
		caps.display_has_statusline = 0;
		break;
	default:
		strcpy(caps.boxname, "UNKNOWN_BOX");
		strcpy(caps.boxarch, "Unknown");
		fprintf(stderr, "[%s] unhandled box revision %d\n", __func__, rev);
	}

	initialized = 1;
	return &caps;
}
