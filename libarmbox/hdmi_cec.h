#ifndef __HDMI_CEC_H__
#define __HDMI_CEC_H__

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

#include <OpenThreads/Thread>
#include <OpenThreads/Condition>
#include <OpenThreads/Mutex>

#include <atomic>
#include <cstdint>

#include "video_lib.h"

struct cec_message
{
	unsigned char initiator;
	unsigned char destination;
	unsigned char opcode;
	unsigned char data[256];
	unsigned char length;
} __attribute__((packed));

struct cec_message_fb
{
	unsigned char address;
	unsigned char length;
	unsigned char data[256];
} __attribute__((packed));

struct addressinfo
{
	unsigned char logical;
	unsigned char physical[2];
	unsigned char type;
};

enum
{
	CEC_KEY_RELEASED = 0,
	CEC_KEY_PRESSED,
	CEC_KEY_AUTOREPEAT
};

class hdmi_cec : public OpenThreads::Thread
{
	private:
		hdmi_cec();
		static hdmi_cec *hdmi_cec_instance;
		void run();
		bool Start();
		bool Stop();
		void Receive(int what);
		unsigned char physicalAddress[2];
		bool autoview_cec_activ;
		unsigned char deviceType, logicalAddress;
		int hdmiFd;
		long translateKey(unsigned char code);
		void handleCode(long code, bool keypressed);
		int rc_send(int fd, unsigned int code, unsigned int value);
		void rc_sync(int fd);
		bool standby;
		void send_key(unsigned char key, unsigned char destination);
		void request_audio_status();
		bool muted;
		int volume;
		bool fallback;
		bool tv_off;
		bool active_source;
		bool other_source;	// another device is known to be the active source
		bool tv_slept;	// the television went to standby and was not seen on since
		/* until when a power report of the television answers the query sent
		   with the standby, in milliseconds of the monotonic clock; 0: none */
		int64_t tv_answer_until;
		void HandleStateChange();
		void ReplyDeckStatus(unsigned char destination);
		int wakeFd;	// eventfd the CEC thread waits on beside the device
		void Wake();
		/* guards standby, tv_off, active_source, other_source, tv_slept and
		   tv_answer_until, which the CEC thread shares with the caller's
		   thread, what other threads hand to the CEC thread,
		   logicalAddress, which only the CEC thread writes while it runs
		   and other threads read to send, and audio_destination with what
		   the box heard from that device (the audio_ members) */
		OpenThreads::Mutex state_lock;
		bool reconfigure;	// a new mode waits for the CEC thread
		unsigned char requested_type;	// that mode
		bool announce;	// the box woke and waits for the CEC thread to announce it
		void ClaimLogicalAddress();
		void HandleRequests();
		void ViewOn();
		bool Announcing();
		unsigned char Initiator();
		bool Asleep();
		bool TvOff();
		unsigned char audio_destination;
		void (*event_callback)(int);
		void SendActiveSource();
		void Notify(VIDEO_HDMI_CEC_EVENT event);
		void SourceChange(const unsigned char *path, const char *what, bool route);
	protected:
		/* set and cleared on the caller's thread, read by the CEC thread
		   while it runs */
		std::atomic<bool> running;
	public:
		~hdmi_cec();
		static hdmi_cec *getInstance();
		bool SetCECMode(VIDEO_HDMI_CEC_MODE);
		void SetCECAutoView(bool);
		void SetCECAutoStandby(bool);
		void GetCECAddressInfo();
		void SendCECMessage(struct cec_message &message, int sleeptime = 250);
		void SetCECState(bool state);
		void ReportPhysicalAddress();
		bool standby_cec_activ;
		void vol_up();
		void vol_down();
		void toggle_mute();
		int GetVolume() { return volume; };
		bool isMuted() { return muted; };
		int GetAudioDestination() { return (int)audio_destination; }
		void SetAudioDestination(int audio_dest);
		/* The callback runs on the CEC thread. It hands the event on and
		   does not change the CEC mode: Stop() cannot wait for the thread
		   it runs on. */
		void SetEventCallback(void (*callback)(int)) { event_callback = callback; }
		bool EventCurrent(int event);
		// what the box last heard from the device volume and mute go to, a VIDEO_HDMI_CEC_AUDIO
		int GetAudioState();
		/* The same once it has heard from the device or ms milliseconds have
		   passed, while a question to the device is out; with nothing heard
		   and no question out it asks the device first. */
		int AwaitAudioState(int ms);
	private:
		/* The device volume and mute go to, as the box heard it, under
		   state_lock. Behind the members above, whose places the inline
		   getters of a program built against an earlier header read. */
		int audio_state;	// a VIDEO_HDMI_CEC_AUDIO
		int64_t audio_seen;	// its last answer, in ms of the monotonic clock; 0: none since the reset
		bool audio_probes;	// volume and mute go to it, so the box asks it
		bool audio_probing;	// a question to it is due or out
		uint32_t audio_probe_seq;	// the kernel's sequence number of the question out; 0: not sent yet
		int64_t audio_probe_due;	// when the CEC thread asks it, in ms of the monotonic clock; 0: not
		bool audio_changed;	// its state changed, and the CEC thread has yet to report it
		uint32_t audio_probe_gen;	// counts the resets and the questions asked, so that a question out before leaves a newer one alone
		void ResetAudio();
		bool AskAudio();
		bool AudioSign(int sign);
		bool AudioResult(unsigned char destination, uint32_t sequence, unsigned char status);
		void AudioHeard(unsigned char initiator);
		bool AudioUnsent(unsigned char destination, int error);
		void ProbeIfDue();
		int AudioWait();
		unsigned char AudioDestination();
};

#endif // __HDMI_CEC_H__
