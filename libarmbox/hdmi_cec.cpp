/*
    Copyright (C) 2018-2021 TangoCash

    License: GPLv2

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation;

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program; if not, write to the Free Software
    Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
*/

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#include <errno.h>
#include <ctype.h>
#include <time.h>

#include <array>
#include <cstring>
#include <cstdio>
#include <cstdlib>

#include <linux/input.h>

#include <OpenThreads/ScopedLock>

#include "linux-uapi-cec.h"
#include "hdmi_cec.h"
#include "hdmi_cec_types.h"
#include "hal_debug.h"

#include <hardware_caps.h>

#define RED "\x1B[31m"
#define GREEN "\x1B[32m"
#define NORMAL "\x1B[0m"

#define EPOLL_MAX_EVENTS (1)

/* How long after the box sent the television to standby a report of its power
   state counts as the answer to the query sent with it. The time leaves room
   for a television busy going to standby; a report after it tells of a change. */
#define TV_ANSWER_MS 5000

/* How long after the device volume and mute go to last answered a message it
   did not acknowledge leaves it answering: a device busy with the messages of
   a key before may miss one. The box asks it once this time has passed. */
#define AUDIO_GRACE_MS 1000
/* How often the box asks that device again until it answers, so it gets
   volume and mute back without a message of its own once it answers. */
#define AUDIO_PROBE_MS 10000

#define hal_debug(args...) _hal_debug(HAL_DEBUG_INIT, this, args)
#define hal_info(args...) _hal_info(HAL_DEBUG_INIT, this, args)
#define hal_debug_c(args...) _hal_debug(HAL_DEBUG_INIT, NULL, args)
#define hal_info_c(args...) _hal_info(HAL_DEBUG_INIT, NULL, args)

#define fop(cmd, args...) ({					\
		int _r;						\
		if (fd >= 0) {					\
			if ((_r = ::cmd(fd, args)) < 0)		\
				hal_info(#cmd"(fd, "#args")\n");\
			else					\
				hal_debug(#cmd"(fd, "#args")\n");\
		}						\
		else { _r = fd; }				\
		_r;						\
	})

#define CEC_FALLBACK_DEVICE "/dev/cec0"
#define CEC_HDMIDEV "/dev/hdmi_cec"
#if BOXMODEL_H7
#define RC_DEVICE "/dev/input/event2"
#elif BOXMODEL_OSMINI4K || BOXMODEL_OSMIO4K || BOXMODEL_OSMIO4KPLUS
#define RC_DEVICE "/dev/input/event0"
#else
#define RC_DEVICE "/dev/input/event1"
#endif

// milliseconds of the monotonic clock, which setting the time does not move
static int64_t monotonic_ms()
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

hdmi_cec *hdmi_cec::hdmi_cec_instance = NULL;

//hack to get an instance before first call
hdmi_cec *CEC = hdmi_cec::getInstance();

hdmi_cec::hdmi_cec()
{
	standby_cec_activ = autoview_cec_activ = standby = muted = false;
	running = false;
	hdmiFd = -1;
	wakeFd = -1;
	reconfigure = false;
	requested_type = CEC_LOG_ADDR_TYPE_UNREGISTERED;
	announce = false;
	volume = 0;
	fallback = false;
	tv_off = true;
	active_source = false;
	other_source = false;
	tv_slept = false;
	tv_answer_until = 0;
	event_callback = NULL;
	deviceType = CEC_LOG_ADDR_TYPE_UNREGISTERED;
	audio_destination = CEC_OP_PRIM_DEVTYPE_AUDIOSYSTEM;
	audio_state = VIDEO_HDMI_CEC_AUDIO_UNKNOWN;
	audio_seen = 0;
	audio_probes = false;
	audio_probing = false;
	audio_probe_seq = 0;
	audio_probe_due = 0;
	audio_changed = false;
	audio_probe_gen = 0;
}

hdmi_cec::~hdmi_cec()
{
	if (hdmiFd >= 0)
	{
		close(hdmiFd);
		hdmiFd = -1;
	}
	if (wakeFd >= 0)
	{
		close(wakeFd);
		wakeFd = -1;
	}
}

hdmi_cec *hdmi_cec::getInstance()
{
	if (hdmi_cec_instance == NULL)
	{
		hdmi_cec_instance = new hdmi_cec();
		hal_info_c(GREEN "[CEC] new instance created \n" NORMAL);
	}
	return hdmi_cec_instance;
}

bool hdmi_cec::SetCECMode(VIDEO_HDMI_CEC_MODE _deviceType)
{
	if (_deviceType == VIDEO_HDMI_CEC_MODE_OFF)
	{
		Stop();
		hal_info(GREEN "[CEC] switch off %s\n" NORMAL, __func__);
		return false;
	}

	hal_info(GREEN "[CEC] switch on %s\n" NORMAL, __func__);

	/* A running thread takes the new mode itself (HandleRequests): while it
	   runs it alone claims and reads the address, and the caller does not wait
	   for the bus. */
	if (running)
	{
		{
			OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
			requested_type = _deviceType;
			reconfigure = true;
		}
		Wake();
		return true;
	}

	physicalAddress[0] = 0x10;
	physicalAddress[1] = 0x00;
	logicalAddress = 1;
	deviceType = _deviceType;

#if BOXMODEL_VUPLUS_ALL || BOXMODEL_HISILICON
	if (hdmiFd == -1)
	{
		hdmiFd = ::open(CEC_HDMIDEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (hdmiFd >= 0)
		{
			::ioctl(hdmiFd, 0); /* flush old messages */
		}
	}
#endif

	if (hdmiFd == -1)
	{
		hdmiFd = open(CEC_FALLBACK_DEVICE, O_RDWR | O_CLOEXEC);

		if (hdmiFd >= 0)
		{
			fallback = true;
#if BOXMODEL_VUPLUS_ALL || BOXMODEL_HISILICON
			hal_info(RED "[CEC] fallback on %s\n" NORMAL, __func__);
#endif

			__u32 monitor = CEC_MODE_INITIATOR | CEC_MODE_FOLLOWER;

			ClaimLogicalAddress();

			if (ioctl(hdmiFd, CEC_S_MODE, &monitor) < 0)
				hal_info(RED "[CEC] %s: monitor failed (%m)\n" NORMAL, __func__);

			/* Opened blocking so the logical address above is claimed before
			   anything is sent; from here on a transmit only queues the message
			   and its result comes back through CEC_RECEIVE, so no caller waits
			   for the bus (as in openATV enigma2). */
			int flags = fcntl(hdmiFd, F_GETFL);
			if (flags < 0 || fcntl(hdmiFd, F_SETFL, flags | O_NONBLOCK) < 0)
				hal_info(RED "[CEC] %s: non-blocking mode failed (%m)\n" NORMAL, __func__);
		}
	}

	if (hdmiFd >= 0)
	{
		/* The address and the announcement (view on, active source, ...)
		   follow on the CEC thread, so the caller does not wait for the bus
		   (from neutrino-tangos evo). */
		Start();
		return true;

	}
	return false;
}

/* Claims the logical address for deviceType on /dev/cec0, in blocking mode,
   so the call returns once the kernel has polled the bus for a free address:
   on a descriptor in non-blocking mode the claim would only begin, and a
   message sent before it ends would go out without an address. The mode
   belongs to the open device, which other threads send on as well: a message
   one of them sends during the claim waits until it has gone out. */
void hdmi_cec::ClaimLogicalAddress()
{
	struct cec_caps caps = {};

	if (ioctl(hdmiFd, CEC_ADAP_G_CAPS, &caps) < 0)
		hal_info(RED "[CEC] %s: get caps failed (%m)\n" NORMAL, __func__);

	if (!(caps.capabilities & CEC_CAP_LOG_ADDRS))
		return;

	int flags = fcntl(hdmiFd, F_GETFL);
	if (flags >= 0 && (flags & O_NONBLOCK))
		fcntl(hdmiFd, F_SETFL, flags & ~O_NONBLOCK);

	struct cec_log_addrs laddrs = {};

	if (ioctl(hdmiFd, CEC_ADAP_S_LOG_ADDRS, &laddrs) < 0)
		hal_info(RED "[CEC] %s: reset log addr failed (%m)\n" NORMAL, __func__);

	memset(&laddrs, 0, sizeof(laddrs));

	/*
	 * NOTE: cec_version, osd_name and deviceType should be made configurable,
	 * CEC_ADAP_S_LOG_ADDRS delayed till the desired values are available
	 * (saves us some startup speed as well, polling for a free logical address
	 * takes some time)
	 */
	laddrs.cec_version = CEC_OP_CEC_VERSION_2_0;
	hw_caps_t *_caps = get_hwcaps();
	strcpy(laddrs.osd_name, _caps->boxname);
	laddrs.vendor_id = CEC_VENDOR_ID_NONE;

	switch (deviceType)
	{
		case CEC_LOG_ADDR_TV:
			laddrs.log_addr_type[laddrs.num_log_addrs] = CEC_LOG_ADDR_TYPE_TV;
			laddrs.all_device_types[laddrs.num_log_addrs] = CEC_OP_ALL_DEVTYPE_TV;
			laddrs.primary_device_type[laddrs.num_log_addrs] = CEC_OP_PRIM_DEVTYPE_TV;
			break;
		case CEC_LOG_ADDR_RECORD_1:
			laddrs.log_addr_type[laddrs.num_log_addrs] = CEC_LOG_ADDR_TYPE_RECORD;
			laddrs.all_device_types[laddrs.num_log_addrs] = CEC_OP_ALL_DEVTYPE_RECORD;
			laddrs.primary_device_type[laddrs.num_log_addrs] = CEC_OP_PRIM_DEVTYPE_RECORD;
			break;
		case CEC_LOG_ADDR_TUNER_1:
			laddrs.log_addr_type[laddrs.num_log_addrs] = CEC_LOG_ADDR_TYPE_TUNER;
			laddrs.all_device_types[laddrs.num_log_addrs] = CEC_OP_ALL_DEVTYPE_TUNER;
			laddrs.primary_device_type[laddrs.num_log_addrs] = CEC_OP_PRIM_DEVTYPE_TUNER;
			break;
		case CEC_LOG_ADDR_PLAYBACK_1:
			laddrs.log_addr_type[laddrs.num_log_addrs] = CEC_LOG_ADDR_TYPE_PLAYBACK;
			laddrs.all_device_types[laddrs.num_log_addrs] = CEC_OP_ALL_DEVTYPE_PLAYBACK;
			laddrs.primary_device_type[laddrs.num_log_addrs] = CEC_OP_PRIM_DEVTYPE_PLAYBACK;
			break;
		case CEC_LOG_ADDR_AUDIOSYSTEM:
			laddrs.log_addr_type[laddrs.num_log_addrs] = CEC_LOG_ADDR_TYPE_AUDIOSYSTEM;
			laddrs.all_device_types[laddrs.num_log_addrs] = CEC_OP_ALL_DEVTYPE_AUDIOSYSTEM;
			laddrs.primary_device_type[laddrs.num_log_addrs] = CEC_OP_PRIM_DEVTYPE_AUDIOSYSTEM;
			break;
		default:
			laddrs.log_addr_type[laddrs.num_log_addrs] = CEC_LOG_ADDR_TYPE_UNREGISTERED;
			laddrs.all_device_types[laddrs.num_log_addrs] = CEC_OP_ALL_DEVTYPE_SWITCH;
			laddrs.primary_device_type[laddrs.num_log_addrs] = CEC_OP_PRIM_DEVTYPE_SWITCH;
			break;
	}
	laddrs.num_log_addrs++;

	if (ioctl(hdmiFd, CEC_ADAP_S_LOG_ADDRS, &laddrs) < 0)
		hal_info(RED "[CEC] %s: set log addr failed (%m)\n" NORMAL, __func__);

	if (flags >= 0 && (flags & O_NONBLOCK))
		fcntl(hdmiFd, F_SETFL, flags);
}

/* What other threads handed to the CEC thread. A new mode, from SetCECMode()
   while the thread runs: on /dev/cec0 the logical address is claimed anew for
   it, since the kernel keeps the type claimed when the device was opened, and
   the address is read again either way. And the box waking, from
   SetCECState(). With view on, an awake box then announces itself, once for
   both, unless the thread is to end meanwhile. Before that, a change of the
   device volume and mute go to, which began or stopped answering, goes to the
   receiver. */
void hdmi_cec::HandleRequests()
{
	unsigned char type, destination;
	bool mode, view, audio;
	int answers;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		mode = reconfigure;
		view = reconfigure || announce;
		audio = audio_changed;
		reconfigure = false;
		announce = false;
		audio_changed = false;
		type = requested_type;
		destination = audio_destination;
		answers = audio_state == VIDEO_HDMI_CEC_AUDIO_ANSWERS;
	}

	if (audio)
	{
		hal_info(GREEN "[CEC] %s %s\n" NORMAL, ToString((cec_logical_address)destination), answers ? "answers" : "does not answer");
		Notify(VIDEO_HDMI_CEC_EVENT_AUDIO);
	}
	if (mode)
	{
		if (fallback && type != deviceType)
		{
			deviceType = type;
			ClaimLogicalAddress();
		}
		GetCECAddressInfo();
	}
	if (view && autoview_cec_activ && Announcing())
		ViewOn();
}

void hdmi_cec::GetCECAddressInfo()
{
	if (hdmiFd >= 0)
	{
		bool hasdata = false;
		struct addressinfo addressinfo;

		if (fallback)
		{
			__u16 phys_addr;
			struct cec_log_addrs laddrs = {};

			::ioctl(hdmiFd, CEC_ADAP_G_PHYS_ADDR, &phys_addr);
			addressinfo.physical[0] = (phys_addr >> 8) & 0xff;
			addressinfo.physical[1] = phys_addr & 0xff;

			::ioctl(hdmiFd, CEC_ADAP_G_LOG_ADDRS, &laddrs);
			addressinfo.logical = laddrs.log_addr[0];

			switch (laddrs.log_addr_type[0])
			{
				case CEC_LOG_ADDR_TYPE_TV:
					addressinfo.type = CEC_LOG_ADDR_TV;
					break;
				case CEC_LOG_ADDR_TYPE_RECORD:
					addressinfo.type = CEC_LOG_ADDR_RECORD_1;
					break;
				case CEC_LOG_ADDR_TYPE_TUNER:
					addressinfo.type = CEC_LOG_ADDR_TUNER_1;
					break;
				case CEC_LOG_ADDR_TYPE_PLAYBACK:
					addressinfo.type = CEC_LOG_ADDR_PLAYBACK_1;
					break;
				case CEC_LOG_ADDR_TYPE_AUDIOSYSTEM:
					addressinfo.type = CEC_LOG_ADDR_AUDIOSYSTEM;
					break;
				case CEC_LOG_ADDR_TYPE_UNREGISTERED:
				default:
					addressinfo.type = CEC_LOG_ADDR_UNREGISTERED;
					break;
			}
			hasdata = true;
		}
		else
		{
			if (::ioctl(hdmiFd, 1, &addressinfo) >= 0)
			{
				hasdata = true;
			}
		}
		if (hasdata)
		{
			deviceType = addressinfo.type;
			{
				OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
				logicalAddress = addressinfo.logical;
			}
			// 0.0.0.0 is the television itself, never the box
			if (addressinfo.physical[0] == 0x00 && addressinfo.physical[1] == 0x00)
			{
				hal_info(RED "[CEC] %s: physical address 0000 is wrong, skipping\n" NORMAL, __func__);
				return;
			}
			if (memcmp(physicalAddress, addressinfo.physical, sizeof(physicalAddress)))
			{
				hal_info(GREEN "[CEC] %s: detected physical address change: %02X%02X --> %02X%02X\n" NORMAL, __func__, physicalAddress[0], physicalAddress[1], addressinfo.physical[0], addressinfo.physical[1]);
				memcpy(physicalAddress, addressinfo.physical, sizeof(physicalAddress));
				ReportPhysicalAddress();
			}
		}
	}
}

void hdmi_cec::ReportPhysicalAddress()
{
	struct cec_message txmessage;
	txmessage.initiator = logicalAddress;
	txmessage.destination = CEC_LOG_ADDR_BROADCAST;
	txmessage.data[0] = CEC_MSG_REPORT_PHYSICAL_ADDR;
	txmessage.data[1] = physicalAddress[0];
	txmessage.data[2] = physicalAddress[1];
	txmessage.data[3] = deviceType;
	txmessage.length = 4;
	SendCECMessage(txmessage);
}

void hdmi_cec::SendActiveSource()
{
	struct cec_message txmessage;
	txmessage.initiator = logicalAddress;
	txmessage.destination = CEC_LOG_ADDR_BROADCAST;
	txmessage.data[0] = CEC_MSG_ACTIVE_SOURCE;
	txmessage.data[1] = physicalAddress[0];
	txmessage.data[2] = physicalAddress[1];
	txmessage.length = 3;
	SendCECMessage(txmessage);
}

void hdmi_cec::Notify(VIDEO_HDMI_CEC_EVENT event)
{
	bool asleep, source;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		asleep = standby;
		source = active_source;
	}
	hal_info(GREEN "[CEC] event %d (standby %d, active source %d)\n" NORMAL, (int)event, asleep, source);
	if (event_callback)
		event_callback((int)event);
}

/* Whether the device at physical address a lies on the way from the
   television to the device at b, as a receiver between them: b's address
   goes on where a's ends. The television itself, 0.0.0.0, does not count: a
   route to it is its own source. */
static bool OnPathTo(unsigned int a, unsigned int b)
{
	unsigned int mask = 0xf000;

	if (a == 0 || a == b)
		return false;
	while (a & ~mask & 0xffff)
		mask = mask >> 4 | 0xf000;
	return (b & mask) == a;
}

/* The television switched its input (active source, stream path or routing
   change): to the box wakes it, away from it, while
   it was the source, may put it to sleep. A stream path or routing change
   (route) to a device on the way to the box, a receiver the box is connected
   through, decides neither: that device shows its own input, which may be the
   box, so the box keeps its state until a switch names the box or another
   device. An active source there is that device's own source. The receiver
   of the event decides by its settings. */
void hdmi_cec::SourceChange(const unsigned char *path, const char *what, bool route)
{
	if (physicalAddress[0] == 0xff && physicalAddress[1] == 0xff)
		return; // the box has no address on the bus, so nothing is about it

	if (route && OnPathTo(path[0] << 8 | path[1], physicalAddress[0] << 8 | physicalAddress[1]))
	{
		hal_info(GREEN "[CEC] %s %02X%02X: switched to a device on the way to the box (%02X%02X)\n" NORMAL, what, path[0], path[1], physicalAddress[0], physicalAddress[1]);
		return;
	}

	const bool to_box = (path[0] == physicalAddress[0] && path[1] == physicalAddress[1]);
	bool wake, sleep;
	/* noted before the receiver hears of it: the standby it may start reads
	   other_source to leave the television on, and it asks EventCurrent()
	   whether the request still holds */
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		wake = to_box && standby;
		sleep = !to_box && active_source && !standby;
		active_source = to_box;
		other_source = !to_box;
		tv_slept = false; // switching inputs, the television is on
	}

	if (to_box)
	{
		hal_info(GREEN "[CEC] %s %02X%02X: switched to the box\n" NORMAL, what, path[0], path[1]);
		if (wake)
			Notify(VIDEO_HDMI_CEC_EVENT_WAKEUP);
		SendActiveSource();
	}
	else
	{
		hal_info(GREEN "[CEC] %s %02X%02X: switched away from the box (%02X%02X)\n" NORMAL, what, path[0], path[1], physicalAddress[0], physicalAddress[1]);
		if (sleep)
			Notify(VIDEO_HDMI_CEC_EVENT_SLEEP);
	}
}

/* Whether a request reported to the receiver still holds when the receiver
   gets to it, which may be much later: the television may have switched
   back to the box, gone to standby or come on since. A change of the device
   volume and mute go to always holds: the receiver asks for its state. */
bool hdmi_cec::EventCurrent(int event)
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	switch (event)
	{
		case VIDEO_HDMI_CEC_EVENT_WAKEUP:
			return active_source && !tv_slept;
		case VIDEO_HDMI_CEC_EVENT_SLEEP:
			return other_source || tv_slept;
		default:
			return true; // the power key on the television's remote, the audio device
	}
}

bool hdmi_cec::Asleep()
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	return standby;
}

bool hdmi_cec::TvOff()
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	return tv_off;
}

// an announcement goes on while the thread is not to end and the box is awake
bool hdmi_cec::Announcing()
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	return running && !standby;
}

// the box's logical address, for a message sent from a thread other than the CEC thread
unsigned char hdmi_cec::Initiator()
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	return logicalAddress;
}

/* The kernel tells of a new state of the adapter, mostly a new physical address
   when the television appears on HDMI or goes away (from openATV/OpenPLi enigma2).
   Without this a box started while the television was off stays without an
   address until it is restarted. The device volume and mute go to is asked
   again: it may be back from a standby that took the hot plug down, or gone.
   Lost messages may hold the result of the question out to it, which is then
   given up, or of another message to it, so it is asked again after them as
   well. The CEC thread asks it after this round. */
void hdmi_cec::HandleStateChange()
{
	bool changed = false, lost = false;
	for (int i = 0; i < 16; i++)
	{
		struct cec_event ev;
		memset(&ev, 0, sizeof(ev));
		if (::ioctl(hdmiFd, CEC_DQEVENT, &ev) < 0)
			break;
		if (ev.event == CEC_EVENT_STATE_CHANGE)
		{
			hal_info(GREEN "[CEC] state change: physical address %04X, logical addresses 0x%X\n" NORMAL, ev.state_change.phys_addr, ev.state_change.log_addr_mask);
			changed = true;
		}
		else if (ev.event == CEC_EVENT_LOST_MSGS)
		{
			hal_info(RED "[CEC] lost %u messages\n" NORMAL, ev.lost_msgs.lost_msgs);
			lost = true;
		}
	}
	if (changed)
		GetCECAddressInfo();
	if (changed || lost)
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		if (lost && audio_probe_seq)
		{
			audio_probe_seq = 0;
			audio_probing = false;
		}
		if (!audio_probing)
			AskAudio();
	}
}

void hdmi_cec::ReplyDeckStatus(unsigned char destination)
{
	struct cec_message txmessage;
	txmessage.initiator = logicalAddress;
	txmessage.destination = destination;
	txmessage.data[0] = CEC_MSG_DECK_STATUS;
	txmessage.data[1] = CEC_OP_DECK_INFO_STOP;
	txmessage.length = 2;
	SendCECMessage(txmessage);
}

void hdmi_cec::SendCECMessage(struct cec_message &txmessage, int sleeptime)
{
	if (hdmiFd >= 0)
	{

		char str[txmessage.length * 6];
		for (int i = 0; i < txmessage.length; i++)
		{
			sprintf(str + (i * 6), "[0x%02X]", txmessage.data[i]);
		}
		hal_info(GREEN "[CEC] send message %s to %s (0x%02X>>0x%02X) '%s' (%s)\n" NORMAL, ToString((cec_logical_address)txmessage.initiator), txmessage.destination == 0xf ? "all" : ToString((cec_logical_address)txmessage.destination), txmessage.initiator, txmessage.destination, ToString((cec_opcode)txmessage.data[0]), str);

		if (fallback)
		{
			struct cec_msg msg;
			cec_msg_init(&msg, txmessage.initiator, txmessage.destination);
			memcpy(&msg.msg[1], txmessage.data, txmessage.length);
			msg.len = txmessage.length + 1;
			/* queued, the result comes back through CEC_RECEIVE */
			if (ioctl(hdmiFd, CEC_TRANSMIT, &msg) < 0)
			{
				const int error = errno;
				// a failure for the audio device shows in its state, which is logged
				const bool audio = AudioUnsent(txmessage.destination, error);
				errno = error;
				if (audio)
					hal_debug(RED "[CEC] transmit '%s' failed (%m)\n" NORMAL, ToString((cec_opcode)txmessage.data[0]));
				else
					hal_info(RED "[CEC] transmit '%s' failed (%m)\n" NORMAL, ToString((cec_opcode)txmessage.data[0]));
			}
		}
		else
		{
			struct cec_message_fb message;
			message.address = txmessage.destination;
			message.length = txmessage.length;
			memcpy(&message.data, txmessage.data, txmessage.length);
			::write(hdmiFd, &message, 2 + message.length);
			usleep(sleeptime * 1000);
		}
	}
}

void hdmi_cec::SetCECAutoStandby(bool state)
{
	standby_cec_activ = state;
}

void hdmi_cec::SetCECAutoView(bool state)
{
	autoview_cec_activ = state;
}

void hdmi_cec::SetCECState(bool state)
{
	struct cec_message message;
	bool shows_other, probe = false;
	unsigned char initiator;

	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		standby = state;
		shows_other = other_source;
		/* Asleep, the box does not ask the device volume and mute go to; a
		   question already out ends with its result. Waking, it asks the
		   device again, which may have come or gone while the box slept. */
		if (state)
		{
			audio_probe_due = 0;
			if (!audio_probe_seq)
				audio_probing = false;
		}
		else
			probe = AskAudio();
		// the television's answer to the query below tells whether it went
		if (standby_cec_activ && state && !other_source)
		{
			tv_slept = true;
			tv_answer_until = monotonic_ms() + TV_ANSWER_MS;
		}
		else if (!state)
			tv_answer_until = 0;
		/* The CEC thread announces the waking box (HandleRequests), as it
		   alone claims and reads the address while it runs; going to
		   standby withdraws an announcement not made yet. */
		announce = !state && autoview_cec_activ;
		initiator = logicalAddress;
	}

	if ((standby_cec_activ) && state && shows_other)
		hal_info(GREEN "[CEC] the television shows another source, leaving it on\n" NORMAL);
	else if ((standby_cec_activ) && state)
	{
		message.initiator = initiator;
		message.destination = CEC_OP_PRIM_DEVTYPE_TV;
		message.data[0] = CEC_MSG_STANDBY;
		message.length = 1;
		SendCECMessage(message);

		message.initiator = initiator;
		message.destination = CEC_OP_PRIM_DEVTYPE_TV;
		message.data[0] = CEC_MSG_GIVE_DEVICE_POWER_STATUS;
		message.length = 1;
		SendCECMessage(message);
	}

	if (((autoview_cec_activ) && !state) || probe)
		Wake();
}

/* Turns the television on to the box and announces the box as its source, on
   the CEC thread. Before each try to turn the television on, before naming
   the box the source and before the rest, it stops once the thread is to end
   or the box has gone to standby: the television would come on for a box that
   sleeps, and a stop would wait for the messages left, a quarter of a second
   each on /dev/hdmi_cec. It leaves the box's own state alone: only
   SetCECState() changes that, on behalf of cVideo::Standby(). */
void hdmi_cec::ViewOn()
{
	struct cec_message message;

	message.initiator = logicalAddress;
	message.destination = CEC_OP_PRIM_DEVTYPE_TV;
	message.data[0] = CEC_MSG_GET_CEC_VERSION;
	message.length = 1;
	SendCECMessage(message);

	message.initiator = logicalAddress;
	message.destination = CEC_OP_PRIM_DEVTYPE_TV;
	message.data[0] = CEC_MSG_GIVE_DEVICE_POWER_STATUS;
	message.length = 1;
	SendCECMessage(message);

#if BOXMODEL_VUPLUS_ALL || BOXMODEL_HISILICON
	int cnt = 0;

	while (TvOff() && (cnt < 5))
	{
#endif
		if (!Announcing())
			return;

		message.initiator = logicalAddress;
		message.destination = CEC_OP_PRIM_DEVTYPE_TV;
		message.data[0] = CEC_MSG_IMAGE_VIEW_ON;
		message.length = 1;
		SendCECMessage(message);

		message.initiator = logicalAddress;
		message.destination = CEC_OP_PRIM_DEVTYPE_TV;
		message.data[0] = CEC_MSG_GIVE_DEVICE_POWER_STATUS;
		message.length = 1;
		SendCECMessage(message);

#if BOXMODEL_VUPLUS_ALL || BOXMODEL_HISILICON
		cnt++;
	}
#endif

	GetCECAddressInfo();

	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		if (!running || standby)
			return;
		active_source = true;
		other_source = false;
		tv_slept = false;
	}
	SendActiveSource();

	if (!Announcing())
		return;

	message.initiator = logicalAddress;
	message.destination = CEC_LOG_ADDR_BROADCAST;
	message.data[0] = CEC_OPCODE_SET_OSD_NAME;
	message.data[1] = 0x6e; //n
	message.data[2] = 0x65; //e
	message.data[3] = 0x75; //u
	message.data[4] = 0x74; //t
	message.data[5] = 0x72; //r
	message.data[6] = 0x69; //i
	message.data[7] = 0x6e; //n
	message.data[8] = 0x6f; //o
	message.length = 9;
	SendCECMessage(message);

	request_audio_status();
}

long hdmi_cec::translateKey(unsigned char code)
{
	long key = 0;
	switch (code)
	{
		case CEC_USER_CONTROL_CODE_PREVIOUS_CHANNEL:
			key = KEY_MENU;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER0:
			key = KEY_0;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER1:
			key = KEY_1;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER2:
			key = KEY_2;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER3:
			key = KEY_3;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER4:
			key = KEY_4;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER5:
			key = KEY_5;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER6:
			key = KEY_6;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER7:
			key = KEY_7;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER8:
			key = KEY_8;
			break;
		case CEC_USER_CONTROL_CODE_NUMBER9:
			key = KEY_9;
			break;
		case CEC_USER_CONTROL_CODE_CHANNEL_UP:
			key = KEY_CHANNELUP;
			break;
		case CEC_USER_CONTROL_CODE_CHANNEL_DOWN:
			key = KEY_CHANNELDOWN;
			break;
#if BOXMODEL_VUPLUS_ALL
		case CEC_USER_CONTROL_CODE_PLAY:
			key = KEY_PLAY;
			break;
		case CEC_USER_CONTROL_CODE_PAUSE:
			key = KEY_PLAYPAUSE;
			break;
#elif BOXMODEL_HD51 || BOXMODEL_BRE2ZE4K || BOXMODEL_H7 || BOXMODEL_PROTEK4K || BOXMODEL_HD60 || BOXMODEL_HD61 || BOXMODEL_MULTIBOX || BOXMODEL_MULTIBOXSE || BOXMODEL_OSMINI4K || BOXMODEL_OSMIO4K || BOXMODEL_OSMIO4KPLUS
		// one key for both on the remotes of these boxes, and neutrino binds it to both
		case CEC_USER_CONTROL_CODE_PLAY:
		case CEC_USER_CONTROL_CODE_PAUSE:
			key = KEY_PLAYPAUSE;
			break;
#else
		case CEC_USER_CONTROL_CODE_PLAY:
			key = KEY_PLAY;
			break;
		case CEC_USER_CONTROL_CODE_PAUSE:
			key = KEY_PAUSE;
			break;
#endif
		case CEC_USER_CONTROL_CODE_STOP:
			key = KEY_STOP;
			break;
		case CEC_USER_CONTROL_CODE_POWER:
		case CEC_USER_CONTROL_CODE_POWER_TOGGLE_FUNCTION:
		case CEC_USER_CONTROL_CODE_POWER_ON_FUNCTION:
			key = KEY_POWER;
			break;
		case CEC_USER_CONTROL_CODE_RECORD:
			key = KEY_RECORD;
			break;
		case CEC_USER_CONTROL_CODE_REWIND:
			key = KEY_REWIND;
			break;
		case CEC_USER_CONTROL_CODE_FAST_FORWARD:
			key = KEY_FASTFORWARD;
			break;
		case CEC_USER_CONTROL_CODE_ELECTRONIC_PROGRAM_GUIDE:
			key = KEY_INFO;
			break;
		case CEC_USER_CONTROL_CODE_TIMER_PROGRAMMING:
			key = KEY_PROGRAM;
			break;
		case CEC_USER_CONTROL_CODE_PLAY_FUNCTION:
			key = KEY_PLAY;
			break;
		case CEC_USER_CONTROL_CODE_PAUSE_PLAY_FUNCTION:
			key = KEY_PLAYPAUSE;
			break;
		case CEC_USER_CONTROL_CODE_RECORD_FUNCTION:
			key = KEY_RECORD;
			break;
		case CEC_USER_CONTROL_CODE_STOP_FUNCTION:
			key = KEY_STOP;
			break;
		case CEC_USER_CONTROL_CODE_SELECT:
			key = KEY_OK;
			break;
		case CEC_USER_CONTROL_CODE_LEFT:
			key = KEY_LEFT;
			break;
		case CEC_USER_CONTROL_CODE_RIGHT:
			key = KEY_RIGHT;
			break;
		case CEC_USER_CONTROL_CODE_UP:
			key = KEY_UP;
			break;
		case CEC_USER_CONTROL_CODE_DOWN:
			key = KEY_DOWN;
			break;
		case CEC_USER_CONTROL_CODE_EXIT:
			key = KEY_EXIT;
			break;
		case CEC_USER_CONTROL_CODE_F2_RED:
			key = KEY_RED;
			break;
		case CEC_USER_CONTROL_CODE_F3_GREEN:
			key = KEY_GREEN;
			break;
		case CEC_USER_CONTROL_CODE_F4_YELLOW:
			key = KEY_YELLOW;
			break;
		case CEC_USER_CONTROL_CODE_F1_BLUE:
			key = KEY_BLUE;
			break;
		default:
			key = KEY_MENU;
			break;
	}
	return key;
}

bool hdmi_cec::Start()
{
	if (running)
		return false;

	if (hdmiFd == -1)
		return false;

	if (wakeFd < 0)
		wakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (wakeFd < 0)
	{
		hal_info(RED "[CEC] %s: eventfd failed (%m)\n" NORMAL, __func__);
		return false;
	}

	/* Nothing an earlier thread left behind: a mode handed to it, or a
	   wake-up it did not read before it ended, would claim that mode again
	   after the one this start opened the device for. The new thread
	   announces the box itself as it starts, and a power report the
	   television owed before is not waited for. Nothing is known of the
	   device volume and mute go to: an awake box asks it as the thread
	   starts. */
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		reconfigure = false;
		announce = false;
		tv_answer_until = 0;
		ResetAudio();
		if (fallback && audio_probes && !standby)
		{
			audio_probing = true;
			audio_probe_due = monotonic_ms();
		}
	}
	uint64_t count;
	if (::read(wakeFd, &count, sizeof(count)) < 0 && errno != EAGAIN)
		hal_info(RED "[CEC] %s: clearing the wake-up failed (%m)\n" NORMAL, __func__);

	running = true;
	OpenThreads::Thread::setSchedulePriority(THREAD_PRIORITY_MIN);
	if (OpenThreads::Thread::start() != 0)
	{
		running = false;
		return false;
	}
	return true;
}

/* The thread ends on its own and is not cancelled: cancelled, it could stop
   inside the event callback or a log line while holding their locks, which
   would then stay taken. The device is closed once the thread has ended; a
   thread that could not be waited for may still read it, so it stays open. */
bool hdmi_cec::Stop()
{
	if (!running)
		return false;

	running = false;
	Wake();
	if (OpenThreads::Thread::join() != 0)
	{
		hal_info(RED "[CEC] %s: waiting for the CEC thread failed\n" NORMAL, __func__);
		return false;
	}

	{
		// without the thread nothing is heard, on either device
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		ResetAudio();
		audio_state = VIDEO_HDMI_CEC_AUDIO_UNKNOWN;
	}

	if (hdmiFd >= 0)
	{
		close(hdmiFd);
		hdmiFd = -1;
	}

	return true;
}

void hdmi_cec::Wake()
{
	uint64_t one = 1;
	if (wakeFd >= 0 && ::write(wakeFd, &one, sizeof(one)) < 0)
		hal_info(RED "[CEC] %s: waking the CEC thread failed (%m)\n" NORMAL, __func__);
}

void hdmi_cec::run()
{
	int n;
	int epollfd = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event event;
	event.data.fd = hdmiFd;
	// EPOLLPRI: the kernel's state changes (address) on /dev/cec0
	event.events = fallback ? (EPOLLIN | EPOLLPRI) : EPOLLIN;

	epoll_ctl(epollfd, EPOLL_CTL_ADD, hdmiFd, &event);

	/* Stop(), a new mode (SetCECMode), the box waking (SetCECState), a change
	   of the audio device to report and a question for it wake it here */
	event.data.fd = wakeFd;
	event.events = EPOLLIN;
	epoll_ctl(epollfd, EPOLL_CTL_ADD, wakeFd, &event);

	std::array<struct epoll_event, EPOLL_MAX_EVENTS> events;

	GetCECAddressInfo();
	ProbeIfDue();
	if (autoview_cec_activ && Announcing())
		ViewOn();

	while (running)
	{
		// until the next question for the audio device is due, if one is
		n = epoll_wait(epollfd, events.data(), EPOLL_MAX_EVENTS, AudioWait());
		for (int i = 0; i < n; ++i)
		{
			if (events[i].data.fd == wakeFd)
			{
				uint64_t count;
				if (::read(wakeFd, &count, sizeof(count)) < 0 && errno != EAGAIN)
					hal_info(RED "[CEC] %s: reading the wake-up failed (%m)\n" NORMAL, __func__);
				if (running)
					HandleRequests();
				continue;
			}
			if (events[i].events & EPOLLPRI)
				HandleStateChange();
			if (events[i].events & EPOLLIN)
				Receive(events[i].events);
		}
		ProbeIfDue();
	}
	close(epollfd);
}

void hdmi_cec::Receive(int what)
{
	if (what & EPOLLIN)
	{

		bool hasdata = false;
		struct cec_message rxmessage;
		struct cec_message txmessage;

		if (fallback)
		{
			struct cec_msg msg;
			memset(&msg, 0, sizeof(msg));
			if (::ioctl(hdmiFd, CEC_RECEIVE, &msg) < 0)
				return;
			/* the result of one of our own non-blocking transmits */
			if (msg.sequence && msg.tx_status)
			{
				// a failure for the audio device shows in its state, which is logged
				const bool audio = AudioResult(cec_msg_destination(&msg), msg.sequence, msg.tx_status);
				if (!(msg.tx_status & CEC_TX_STATUS_OK))
				{
					const char *opcode = msg.len > 1 ? ToString((cec_opcode)msg.msg[1]) : "poll";
					if (audio)
						hal_debug(RED "[CEC] transmit '%s' to %X failed (status 0x%02X, nack %u)\n" NORMAL,
							opcode, cec_msg_destination(&msg), msg.tx_status, msg.tx_nack_cnt);
					else
						hal_info(RED "[CEC] transmit '%s' to %X failed (status 0x%02X, nack %u)\n" NORMAL,
							opcode, cec_msg_destination(&msg), msg.tx_status, msg.tx_nack_cnt);
				}
				return;
			}
			if ((msg.rx_status & CEC_RX_STATUS_OK) && msg.len >= 2 && msg.len <= CEC_MAX_MSG_SIZE)
			{
				rxmessage.length = msg.len - 1;
				rxmessage.initiator = cec_msg_initiator(&msg);
				rxmessage.destination = cec_msg_destination(&msg);
				rxmessage.opcode = cec_msg_opcode(&msg);
				memcpy(&rxmessage.data, &msg.msg[1], rxmessage.length);
				hasdata = true;
				AudioHeard(rxmessage.initiator);
			}
		}
		else
		{
			struct cec_message_fb rx_message;
			if (::read(hdmiFd, &rx_message, 2) == 2)
			{
				if (::read(hdmiFd, &rx_message.data, rx_message.length) == rx_message.length)
				{
					rxmessage.length = rx_message.length;
					rxmessage.initiator = rx_message.address;
					rxmessage.destination = logicalAddress;
					rxmessage.opcode = rx_message.data[0];
					memcpy(&rxmessage.data, rx_message.data, rx_message.length);
					hasdata = true;
				}
			}
		}

		if (hasdata)
		{
			bool keypressed = false;
			static unsigned char pressedkey = 0;

			char str[rxmessage.length * 6];
			for (int i = 0; i < rxmessage.length; i++)
			{
				sprintf(str + (i * 6), "[0x%02X]", rxmessage.data[i]);
			}
			hal_info(GREEN "[CEC] received message %s to %s (0x%02X>>0x%02X) '%s' (%s)\n" NORMAL, ToString((cec_logical_address)rxmessage.initiator), rxmessage.destination == 0xf ? "all" : ToString((cec_logical_address)rxmessage.destination), rxmessage.initiator, rxmessage.destination, ToString((cec_opcode)rxmessage.opcode), str);

			switch (rxmessage.opcode)
			{
				case CEC_OPCODE_REQUEST_ACTIVE_SOURCE:
				{
					/* Asleep, the box claims no source; whether it wakes is
					   the receiver's to decide. It is told when the
					   television asks after it went to standby, as it does
					   when it comes on, and the box is the source it showed
					   last: any device may ask to learn the source, and a
					   television that stayed on asks as well. Awake, it
					   answers only as the source shown, after it announced
					   itself or the television switched to it, as only the
					   active source answers such a request: the answer
					   makes the television switch to the box. */
					const bool from_tv = (rxmessage.initiator == CEC_LOG_ADDR_TV);
					bool answer, wake;
					{
						OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
						wake = standby && from_tv && tv_slept && active_source;
						if (from_tv)
							tv_slept = false;
						answer = !standby && active_source;
					}
					if (answer)
						SendActiveSource();
					else if (wake)
						Notify(VIDEO_HDMI_CEC_EVENT_WAKEUP);
					break;
				}
				case CEC_OPCODE_GIVE_DECK_STATUS:
				{
					// asked by Samsung televisions; the box plays no tape
					ReplyDeckStatus(rxmessage.initiator);
					break;
				}
				case CEC_OPCODE_ACTIVE_SOURCE:
				case CEC_OPCODE_SET_STREAM_PATH:
				{
					if (rxmessage.length >= 3)
						SourceChange(&rxmessage.data[1], ToString((cec_opcode)rxmessage.opcode),
							rxmessage.opcode == CEC_OPCODE_SET_STREAM_PATH);
					break;
				}
				case CEC_OPCODE_ROUTING_CHANGE:
				{
					if (rxmessage.length >= 5)
						SourceChange(&rxmessage.data[3], ToString((cec_opcode)rxmessage.opcode), true);
					break;
				}
				case CEC_OPCODE_REPORT_AUDIO_STATUS:
				{
					muted = ((rxmessage.data[1] & 0x80) == 0x80);
					volume = ((rxmessage.data[1] & 0x7F) / 127.0) * 100.0;
					if (muted)
						hal_info(GREEN "[CEC] %s volume muted\n" NORMAL, ToString((cec_logical_address)rxmessage.initiator));
					else
						hal_info(GREEN "[CEC] %s volume %d \n" NORMAL, ToString((cec_logical_address)rxmessage.initiator), volume);
					break;
				}
				case CEC_OPCODE_DEVICE_VENDOR_ID:
				case CEC_OPCODE_VENDOR_COMMAND_WITH_ID:
				{
					uint64_t iVendorId = ((uint64_t)rxmessage.data[1] << 16) + ((uint64_t)rxmessage.data[2] << 8) + (uint64_t)rxmessage.data[3];
					hal_info(GREEN "[CEC] decoded message '%s' (%s)\n" NORMAL, ToString((cec_opcode)rxmessage.opcode), ToString((cec_vendor_id)iVendorId));
					break;
				}
				case CEC_OPCODE_GIVE_DEVICE_POWER_STATUS:
				{
					txmessage.destination = rxmessage.initiator;
					txmessage.initiator = rxmessage.destination;
					txmessage.data[0] = GetResponseOpcode((cec_opcode)rxmessage.opcode);
					txmessage.data[1] = Asleep() ? CEC_POWER_STATUS_STANDBY : CEC_POWER_STATUS_ON;
					txmessage.length = 2;
					SendCECMessage(txmessage);
					break;
				}
				case CEC_OPCODE_REPORT_POWER_STATUS:
				{
					const bool on = (rxmessage.data[1] == CEC_POWER_STATUS_ON) || (rxmessage.data[1] == CEC_POWER_STATUS_IN_TRANSITION_STANDBY_TO_ON);
					hal_info(GREEN "[CEC] %s reporting state %s (%d)\n" NORMAL, ToString((cec_logical_address)rxmessage.initiator), on ? "on" : "off", rxmessage.data[1]);
					if (rxmessage.initiator == CEC_OP_PRIM_DEVTYPE_TV)
					{
						OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
						tv_off = !on;
						/* Reports in the time after the box sent the
						   television to standby answer the query sent
						   with it: the latest tells whether it went. A
						   later report tells of a change: one that it is
						   on, while the box is awake, says that it came on
						   again; while the box sleeps the note is kept, as
						   a television that comes on may say so before it
						   asks for the source, which wakes the box. */
						if (tv_answer_until && monotonic_ms() < tv_answer_until)
							tv_slept = !on;
						else
						{
							tv_answer_until = 0;
							if (on && !standby)
								tv_slept = false;
						}
					}
					break;
				}
				case CEC_OPCODE_STANDBY:
				{
					if (rxmessage.initiator == CEC_OP_PRIM_DEVTYPE_TV)
					{
						bool asleep;
						{
							OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
							tv_off = true;
							tv_slept = true;
							asleep = standby;
						}
						if (!asleep)
							Notify(VIDEO_HDMI_CEC_EVENT_SLEEP);
					}
					break;
				}
				case CEC_OPCODE_USER_CONTROL_PRESSED: /* key pressed */
				{
					keypressed = true;
					pressedkey = rxmessage.data[1];
				} // fall through
				case CEC_OPCODE_USER_CONTROL_RELEASE: /* key released */
				{
					long code = translateKey(pressedkey);
					hal_info(GREEN "[CEC] decoded key %s (%ld)\n" NORMAL, ToString((cec_user_control_code)pressedkey), code);
					/* Power from the television's remote wakes the box. A
					   television coming on sends Power On to the source it
					   shows, also when the box woke it: the box announced
					   itself then while the television and a receiver in front
					   of the box were still starting, and a receiver that
					   missed it stays on its own input. Awake, the box takes
					   it as word that the television is on, so a request to
					   sleep that its standby caused no longer holds, and as
					   the source shown it announces itself again. */
					if (code == KEY_POWER)
					{
						if (keypressed)
						{
							bool asleep, show_again;
							{
								OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
								asleep = standby;
								const bool tv_on = !standby && rxmessage.initiator == CEC_LOG_ADDR_TV
									&& pressedkey == CEC_USER_CONTROL_CODE_POWER_ON_FUNCTION;
								if (tv_on)
								{
									tv_off = false;
									tv_slept = false;
								}
								show_again = tv_on && active_source;
							}
							if (asleep)
								Notify(VIDEO_HDMI_CEC_EVENT_POWER);
							else if (show_again)
								SendActiveSource();
						}
					}
					else
						handleCode(code, keypressed);
					break;
				}
			}
		}
	}
}

void hdmi_cec::handleCode(long code, bool keypressed)
{
	int evd = open(RC_DEVICE, O_RDWR);
	if (evd < 0)
	{
		hal_info(RED "[CEC] opening " RC_DEVICE " failed" NORMAL);
		return;
	}
	if (keypressed)
	{
		if (rc_send(evd, code, CEC_KEY_PRESSED) < 0)
		{
			hal_info(RED "[CEC] writing 'KEY_PRESSED' event failed" NORMAL);
			close(evd);
			return;
		}
		rc_sync(evd);
	}
	else
	{
		if (rc_send(evd, code, CEC_KEY_RELEASED) < 0)
		{
			hal_info(RED "[CEC] writing 'KEY_RELEASED' event failed" NORMAL);
			close(evd);
			return;
		}
		rc_sync(evd);
	}
	close(evd);
}

int hdmi_cec::rc_send(int fd, unsigned int code, unsigned int value)
{
	struct input_event ev;

	ev.type = EV_KEY;
	ev.code = code;
	ev.value = value;
	return write(fd, &ev, sizeof(ev));
}

void hdmi_cec::rc_sync(int fd)
{
	struct input_event ev;

	// Check if the input_event_sec macro is defined and use appropriate fields for setting time values.
	// This ensures compatibility with both older and newer versions of the input_event structure.
	// Newer versions use input_event_sec and input_event_usec macros for 64-bit time values,
	// while older versions use the time field directly, which is a timeval structure.
#ifdef input_event_sec
	struct timeval tv;
	gettimeofday(&tv, NULL);
	ev.input_event_sec = tv.tv_sec;
	ev.input_event_usec = tv.tv_usec;
#else
	gettimeofday(&ev.time, NULL);
#endif

	ev.type = EV_SYN;
	ev.code = SYN_REPORT;
	ev.value = 0;
	write(fd, &ev, sizeof(ev));
}

void hdmi_cec::send_key(unsigned char key, unsigned char destination)
{
	struct cec_message txmessage;
	const unsigned char initiator = Initiator();
	txmessage.destination = destination;
	txmessage.initiator = initiator;
	txmessage.data[0] = CEC_OPCODE_USER_CONTROL_PRESSED;
	txmessage.data[1] = key;
	txmessage.length = 2;
	SendCECMessage(txmessage, 1);

	txmessage.destination = destination;
	txmessage.initiator = initiator;
	txmessage.data[0] = CEC_OPCODE_USER_CONTROL_RELEASE;
	txmessage.length = 1;
	SendCECMessage(txmessage, 0);
}

void hdmi_cec::request_audio_status()
{
	struct cec_message txmessage;
	txmessage.destination = AudioDestination();
	txmessage.initiator = Initiator();
	txmessage.data[0] = CEC_OPCODE_GIVE_AUDIO_STATUS;
	txmessage.length = 1;
	SendCECMessage(txmessage, 0);
}

void hdmi_cec::vol_up()
{
	send_key(CEC_USER_CONTROL_CODE_VOLUME_UP, AudioDestination());
	request_audio_status();
}
void hdmi_cec::vol_down()
{
	send_key(CEC_USER_CONTROL_CODE_VOLUME_DOWN, AudioDestination());
	request_audio_status();
}
void hdmi_cec::toggle_mute()
{
	send_key(CEC_USER_CONTROL_CODE_MUTE, AudioDestination());
	request_audio_status();
}

// the device volume and mute go to, for a message sent from any thread
unsigned char hdmi_cec::AudioDestination()
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	return audio_destination;
}

/* The audio system unless the television is chosen, as before. Volume over
   CEC switched off keeps the audio system as the destination, but the box
   does not ask it. A new destination, or asking switched on or off, starts
   from nothing heard; while the CEC thread runs it asks the device at once. */
void hdmi_cec::SetAudioDestination(int audio_dest)
{
	const unsigned char destination = audio_dest == VIDEO_HDMI_CEC_VOL_TV ? CEC_OP_PRIM_DEVTYPE_TV : CEC_OP_PRIM_DEVTYPE_AUDIOSYSTEM;
	const bool probes = audio_dest != VIDEO_HDMI_CEC_VOL_OFF;
	bool wake;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		if (destination == audio_destination && probes == audio_probes)
			return;
		audio_destination = destination;
		audio_probes = probes;
		ResetAudio();
		wake = AskAudio();
	}
	if (wake)
		Wake();
}

// what the box last heard from the device volume and mute go to
int hdmi_cec::GetAudioState()
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	return audio_state;
}

/* Waits on the monotonic clock, so setting the time does not shorten or
   stretch the wait, and in steps of 10 ms, as the answer comes on the CEC
   thread. A transmit that cannot go out ends the question at once. */
int hdmi_cec::AwaitAudioState(int ms)
{
	const int64_t until = monotonic_ms() + ms;
	bool wake;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		wake = audio_state == VIDEO_HDMI_CEC_AUDIO_UNKNOWN && !audio_probing && AskAudio();
	}
	if (wake)
		Wake();
	for (;;)
	{
		{
			OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
			if (audio_state != VIDEO_HDMI_CEC_AUDIO_UNKNOWN || !audio_probing || !running)
				return audio_state;
		}
		if (monotonic_ms() >= until)
			return GetAudioState();
		usleep(10000);
	}
}

/* Nothing heard from the device volume and mute go to, nothing asked; under
   state_lock. Only /dev/cec0 reports whether a message was acknowledged:
   over /dev/hdmi_cec the device counts as answering, as before. */
void hdmi_cec::ResetAudio()
{
	audio_state = fallback ? VIDEO_HDMI_CEC_AUDIO_UNKNOWN : VIDEO_HDMI_CEC_AUDIO_ANSWERS;
	audio_seen = 0;
	audio_probing = false;
	audio_probe_seq = 0;
	audio_probe_due = 0;
	audio_changed = false;
	audio_probe_gen++;
}

/* Has the CEC thread ask the device volume and mute go to at once, on
   /dev/cec0 while the thread runs, the box is awake and volume goes over
   CEC; under state_lock. Returns whether the thread is to be woken for it. */
bool hdmi_cec::AskAudio()
{
	if (!fallback || !running || standby || !audio_probes)
		return false;
	audio_probing = true;
	audio_probe_seq = 0;
	audio_probe_due = monotonic_ms();
	audio_probe_gen++;
	return true;
}

/* What a message to or from the device volume and mute go to tells: sign > 0
   that it answers, sign < 0 that it does not, 0 nothing. Silence counts once
   AUDIO_GRACE_MS have passed since it last answered, or when it has not
   answered since the last reset; from then on the CEC thread asks it every
   AUDIO_PROBE_MS while the box is awake and volume goes over CEC. Silence
   before then has the CEC thread ask it once they have passed, unless a
   question is due already. An answer makes a question not sent yet moot.
   Under state_lock; returns whether the CEC thread is to be woken, to report
   a change of the state or for a question newly due. */
bool hdmi_cec::AudioSign(int sign)
{
	const int64_t now = monotonic_ms();
	int state = audio_state;

	if (sign > 0)
	{
		state = VIDEO_HDMI_CEC_AUDIO_ANSWERS;
		audio_seen = now;
		audio_probe_due = 0;
		if (!audio_probe_seq)
			audio_probing = false;
	}
	else if (sign < 0 && (!audio_seen || now - audio_seen >= AUDIO_GRACE_MS))
	{
		if (audio_state != VIDEO_HDMI_CEC_AUDIO_SILENT)
			audio_probe_due = (!standby && audio_probes) ? now + AUDIO_PROBE_MS : 0;
		state = VIDEO_HDMI_CEC_AUDIO_SILENT;
	}
	else if (sign < 0 && !audio_probe_due && !standby && audio_probes)
	{
		audio_probe_due = audio_seen + AUDIO_GRACE_MS;
		return true;
	}
	if (state == audio_state)
		return false;
	audio_state = state;
	audio_changed = true;
	return true;
}

/* The result of a transmit, on the CEC thread. The question the CEC thread
   asked ends with its own result. For the device volume and mute go to an
   acknowledgement tells that it answers, which the kernel reports as OK also
   after a retry that a NACK went before, and a NACK alone that it does not.
   Returns whether the message went to that device. */
bool hdmi_cec::AudioResult(unsigned char destination, uint32_t sequence, unsigned char status)
{
	bool wake;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		if (audio_probe_seq && sequence == audio_probe_seq)
		{
			audio_probing = false;
			audio_probe_seq = 0;
		}
		if (!fallback || destination != audio_destination)
			return false;
		wake = AudioSign((status & CEC_TX_STATUS_OK) ? 1 : (status & CEC_TX_STATUS_NACK) ? -1 : 0);
	}
	if (wake)
		Wake();
	return true;
}

// a message received on the CEC thread: one from the device volume and mute go to tells that it answers
void hdmi_cec::AudioHeard(unsigned char initiator)
{
	bool wake;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		wake = fallback && initiator == audio_destination && AudioSign(1);
	}
	if (wake)
		Wake();
}

/* A transmit the kernel refused. Without a logical address, as while the hot
   plug is down, no message reaches the device volume and mute go to; other
   errors tell nothing of it. Returns whether the message was for it. */
bool hdmi_cec::AudioUnsent(unsigned char destination, int error)
{
	bool wake;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		if (!fallback || destination != audio_destination)
			return false;
		wake = AudioSign(error == ENONET ? -1 : 0);
	}
	if (wake)
		Wake();
	return true;
}

/* On the CEC thread: asks the device volume and mute go to for its audio
   status once the question is due, as long as the box is awake and volume
   goes over CEC. Its own transmit and log line, at debug level: asked every
   AUDIO_PROBE_MS while the device does not answer, it would fill the log. */
void hdmi_cec::ProbeIfDue()
{
	struct cec_msg msg;
	unsigned char destination;
	uint32_t gen;
	{
		OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
		const int64_t now = monotonic_ms();
		if (!audio_probe_due || now < audio_probe_due)
			return;
		audio_probe_due = 0;
		if (!fallback || !running || standby || !audio_probes || hdmiFd < 0)
		{
			audio_probing = false;
			return;
		}
		// asked again until it answers: a question may end without a sign
		if (audio_state != VIDEO_HDMI_CEC_AUDIO_ANSWERS)
			audio_probe_due = now + AUDIO_PROBE_MS;
		audio_probing = true;
		destination = audio_destination;
		gen = audio_probe_gen;
		cec_msg_init(&msg, logicalAddress, destination);
	}
	msg.msg[1] = CEC_MSG_GIVE_AUDIO_STATUS;
	msg.len = 2;
	hal_debug(GREEN "[CEC] asking %s for its audio status\n" NORMAL, ToString((cec_logical_address)destination));
	/* A reset or a question asked meanwhile (SetAudioDestination,
	   SetCECState) has counted audio_probe_gen up: this question then
	   neither ends the newer one nor hands its sequence number on to it,
	   and its failure is no sign for it: the newer one is asked itself. */
	if (::ioctl(hdmiFd, CEC_TRANSMIT, &msg) < 0)
	{
		const int error = errno;
		bool wake = false;
		hal_debug(RED "[CEC] asking %s failed (%s)\n" NORMAL, ToString((cec_logical_address)destination), strerror(error));
		{
			OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
			if (gen == audio_probe_gen)
			{
				audio_probing = false;
				// a refused transmit, counted as AudioUnsent() counts it
				wake = fallback && destination == audio_destination && AudioSign(error == ENONET ? -1 : 0);
			}
		}
		if (wake)
			Wake();
		return;
	}
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	if (gen == audio_probe_gen)
		audio_probe_seq = msg.sequence;
}

// on the CEC thread: how long it may wait for the device before a question is due, in ms; -1: no question due
int hdmi_cec::AudioWait()
{
	OpenThreads::ScopedLock<OpenThreads::Mutex> lock(state_lock);
	if (!audio_probe_due)
		return -1;
	const int64_t left = audio_probe_due - monotonic_ms();
	return left > 0 ? (int)left : 0;
}

