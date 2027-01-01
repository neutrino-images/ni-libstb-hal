#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <errno.h>
#include <pthread.h>
#include <sys/fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/dvb/audio.h>

#include <hardware_caps.h>
#include <proc_tools.h>

#include "audio_lib.h"
#include "hal_debug.h"

#define hal_debug(args...) _hal_debug(HAL_DEBUG_AUDIO, this, args)
#define hal_info(args...) _hal_info(HAL_DEBUG_AUDIO, this, args)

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

#include <linux/soundcard.h>

#if HAVE_ALSA
#include <alsa/asoundlib.h>

/* Where the kernel has no OSS, clips go out through ALSA. The state is not part
 * of cAudio, because the frontend allocates that with the size it was built with.
 * The lock keeps closeDevice() from closing the device under a decoder thread
 * that is writing to it. That thread would take the lock again for its next block
 * before anybody else gets it, so closing takes the owner away first, and
 * alsa_write() gives up without one. */
static snd_pcm_t *alsa_pcm = NULL;
static snd_pcm_uframes_t alsa_frames = 0; /* written since the device was last prepared */
static std::atomic<const cAudio *> alsa_owner(NULL);
static pthread_mutex_t alsa_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool alsa_active(const cAudio *owner)
{
	return alsa_owner == owner;
}

/* The device fetches whole periods and stops late, so it also plays what lies
 * behind the last sample, at the end of a clip as well as in a pause, when the
 * decoder just stops writing. That would be sound from half a second ago, so
 * the kernel shall keep the part of the buffer that is free silent. */
static int alsa_silence_free_buffer(snd_pcm_t *pcm)
{
	snd_pcm_sw_params_t *params;
	snd_pcm_uframes_t boundary;
	int err = snd_pcm_sw_params_malloc(&params);
	if (err < 0)
		return err;
	if ((err = snd_pcm_sw_params_current(pcm, params)) == 0
		&& (err = snd_pcm_sw_params_get_boundary(params, &boundary)) == 0
		&& (err = snd_pcm_sw_params_set_silence_threshold(pcm, params, 0)) == 0
		&& (err = snd_pcm_sw_params_set_silence_size(pcm, params, boundary)) == 0)
		err = snd_pcm_sw_params(pcm, params);
	snd_pcm_sw_params_free(params);
	return err;
}

/* Half a second of buffer, or what the device has, in four periods, and the
 * device starts when the buffer is full. snd_pcm_set_params() sets up the same,
 * but it chooses the period by its time. Where the rate is converted, that does
 * not always narrow the period down to one number of frames, and then it gives
 * up. */
static int alsa_set_sizes(snd_pcm_t *pcm, unsigned int ch, unsigned int srate)
{
	snd_pcm_hw_params_t *hw;
	snd_pcm_sw_params_t *sw;
	snd_pcm_uframes_t buffer = srate / 2, period;
	int err;

	snd_pcm_hw_params_alloca(&hw);
	snd_pcm_sw_params_alloca(&sw);
	/* the samples are in the byte order of the CPU, whatever the decoder says of them */
	if ((err = snd_pcm_hw_params_any(pcm, hw)) < 0
		|| (err = snd_pcm_hw_params_set_rate_resample(pcm, hw, 1)) < 0
		|| (err = snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED)) < 0
		|| (err = snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16)) < 0
		|| (err = snd_pcm_hw_params_set_channels(pcm, hw, ch)) < 0
		|| (err = snd_pcm_hw_params_set_rate(pcm, hw, srate, 0)) < 0
		|| (err = snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer)) < 0)
		return err;
	period = buffer / 4;
	if ((err = snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL)) < 0
		|| (err = snd_pcm_hw_params(pcm, hw)) < 0
		|| (err = snd_pcm_get_params(pcm, &buffer, &period)) < 0
		|| (err = snd_pcm_sw_params_current(pcm, sw)) < 0
		|| (err = snd_pcm_sw_params_set_start_threshold(pcm, sw, buffer / period * period)) < 0
		|| (err = snd_pcm_sw_params_set_avail_min(pcm, sw, period)) < 0)
		return err;
	return snd_pcm_sw_params(pcm, sw);
}

static int alsa_set_params(snd_pcm_t *pcm, unsigned int ch, unsigned int srate)
{
	if (alsa_set_sizes(pcm, ch, srate) == 0)
		return 0;
	/* A device that has only some sizes of periods may not have one that fits the
	 * buffer. This one then starts again with the period. */
	return snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16, SND_PCM_ACCESS_RW_INTERLEAVED,
		ch, srate, 1, 500000);
}

static int alsa_open(const cAudio *owner, int ch, int srate)
{
	/* the card of the HiSilicon boxes, a USB one may have been found first */
	int card = snd_card_get_index("HISIAIAO");
	char dev[32];
	snprintf(dev, sizeof(dev), "plughw:%d", card < 0 ? 0 : card);

	int err = -EBUSY;
	pthread_mutex_lock(&alsa_mutex);
	if (!alsa_pcm)
	{
		snd_pcm_t *pcm;
		/* waiting for a device that is in use would hang the decoder */
		err = snd_pcm_open(&pcm, dev, SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);
		if (err == 0)
		{
			snd_pcm_nonblock(pcm, 0);
			err = alsa_set_params(pcm, ch, srate);
			if (err == 0)
			{
				int noisy = alsa_silence_free_buffer(pcm);
				if (noisy < 0)
					_hal_info(HAL_DEBUG_AUDIO, owner, "%s: no silence: %s\n", __func__, snd_strerror(noisy));
				alsa_pcm = pcm;
				alsa_frames = 0;
				alsa_owner = owner;
			}
			else
				snd_pcm_close(pcm);
		}
	}
	pthread_mutex_unlock(&alsa_mutex);

	_hal_info(HAL_DEBUG_AUDIO, owner, "%s: %s: %s\n", __func__, dev, err ? snd_strerror(err) : "ok");
	return err ? -1 : 0;
}

static int alsa_write(const cAudio *owner, const unsigned char *buffer, int size)
{
	int tries = 3;
	pthread_mutex_lock(&alsa_mutex);
	snd_pcm_sframes_t left = alsa_pcm ? snd_pcm_bytes_to_frames(alsa_pcm, size) : -1;
	while (left > 0 && alsa_active(owner))
	{
		snd_pcm_sframes_t n = snd_pcm_writei(alsa_pcm, buffer, left);
		if (n > 0)
		{
			buffer += snd_pcm_frames_to_bytes(alsa_pcm, n);
			left -= n;
			alsa_frames += n;
		}
		/* a pause lets the device run dry, it has to be started again */
		else if (--tries == 0 || snd_pcm_recover(alsa_pcm, n, 1) < 0)
		{
			_hal_info(HAL_DEBUG_AUDIO, owner, "%s: %s\n", __func__, snd_strerror(n));
			break;
		}
		else
			alsa_frames = 0;
	}
	pthread_mutex_unlock(&alsa_mutex);
	return left == 0 ? size : -1;
}

static void alsa_close(bool drain)
{
	alsa_owner = NULL;
	pthread_mutex_lock(&alsa_mutex);
	if (alsa_pcm)
	{
		if (drain)
		{
			/* The device stops with the last sample it fetches, and what is still
			 * on its way out then is lost. Let that be silence, and let it end with
			 * a period: a rate the device does not have is converted by whole periods,
			 * and behind the end of a begun one that adds what was there before. */
			snd_pcm_uframes_t buffer, period;
			if (snd_pcm_get_params(alsa_pcm, &buffer, &period) == 0)
			{
				snd_pcm_uframes_t frames = period + (period - alsa_frames % period) % period;
				void *silence = calloc(frames, snd_pcm_frames_to_bytes(alsa_pcm, 1));
				if (silence)
					snd_pcm_writei(alsa_pcm, silence, frames);
				free(silence);
			}
			snd_pcm_drain(alsa_pcm);
		}
		snd_pcm_close(alsa_pcm);
		alsa_pcm = NULL;
	}
	pthread_mutex_unlock(&alsa_mutex);
}
#else
static bool alsa_active(const cAudio *) { return false; }
static int alsa_open(const cAudio *, int, int) { return -1; }
static int alsa_write(const cAudio *, const unsigned char *, int) { return -1; }
static void alsa_close(bool) { }
#endif

enum
{
	ENCODER,
	AUX
};

cAudio *audioDecoder = NULL;
cAudio *pipAudioDecoder[3] = { NULL, NULL, NULL };

static const char *ADEV[] =
{
	"/dev/dvb/adapter0/audio0",
	"/dev/dvb/adapter0/audio1",
	"/dev/dvb/adapter0/audio2",
	"/dev/dvb/adapter0/audio3"
};

cAudio::cAudio(void *, void *, void *, unsigned int unit)
{
	hw_caps_t *hwcaps = get_hwcaps();
	if (unit > (unsigned int) hwcaps->pip_devs)
	{
		hal_info("%s: unit %d out of range, setting to 0\n", __func__, unit);
		devnum = 0;
	}
	else
		devnum = unit;
	fd = -1;
	fdd = false;
	clipfd = -1;
	mixer_fd = -1;
	openDevice();
	Muted = false;
}

cAudio::~cAudio(void)
{
	closeDevice();
}

void cAudio::openDevice(void)
{
	if (fd < 0)
	{
		if ((fd = open(ADEV[devnum], O_RDWR)) < 0)
			hal_info("openDevice: open failed (%m)\n");
		fcntl(fd, F_SETFD, FD_CLOEXEC);
		//do_mute(true, false);
	}
	else
		hal_info("openDevice: already open (fd = %d)\n", fd);
}

void cAudio::closeDevice(void)
{
	if (fd > -1)
	{
		close(fd);
		fd = -1;
	}
	if (clipfd > -1)
	{
		close(clipfd);
		clipfd = -1;
	}
	if (mixer_fd > -1)
	{
		close(mixer_fd);
		mixer_fd = -1;
	}
	if (alsa_active(this))
		alsa_close(false);
}

#ifndef AUDIO_SOURCE_HDMI
#define AUDIO_SOURCE_HDMI 2
#endif

void cAudio::open_AVInput_Device(void)
{
	hal_debug("%s\n", __func__);

	if (fdd) /* already open */
		return;

	fop(ioctl, AUDIO_SELECT_SOURCE, AUDIO_SOURCE_HDMI);
	fop(ioctl, AUDIO_PLAY);
	fdd = true;
}

void cAudio::close_AVInput_Device(void)
{
	hal_debug("%s\n", __func__);

	if (fdd)
	{
		fop(ioctl, AUDIO_STOP);
	}
	fdd = false;
}

void cAudio::setAVInput(int val)
{
	hal_info("%s - switching to: %s\n", __func__, val == AUX ? "AUX" : "ENCODER");

	if (val == AUX)
	{
		Stop();
		open_AVInput_Device();
	}
	else
	{
		if (fdd)
		{
			close_AVInput_Device();
			fop(ioctl, AUDIO_SELECT_SOURCE, AUDIO_SOURCE_DEMUX);
			Start();
		}
	}
}

int cAudio::do_mute(bool enable, bool remember)
{
	hal_debug("%s(%d, %d)\n", __FUNCTION__, enable, remember);

	char str[4];

	if (remember)
		Muted = enable;

	sprintf(str, "%d", Muted);
	proc_put("/proc/stb/audio/j1_mute", str, strlen(str));

	if (fd < 1)
		openDevice();

	if (fd > 0)
	{
		if (ioctl(fd, AUDIO_SET_MUTE, enable) < 0)
			perror("AUDIO_SET_MUTE");
	}

	return 0;
}

int map_volume(const int volume)
{
	unsigned char vol = volume;
	if (vol > 100)
		vol = 100;

	// convert to -1dB steps
	vol = 63 - vol * 63 / 100;
	// now range is 63..0, where 0 is loudest

#if BOXMODEL_VUPLUS_ALL
	if (vol == 63)
		vol = 255;
#endif

	return vol;
}

int cAudio::setVolume(unsigned int left, unsigned int right)
{
	hal_info("cAudio::%s(%d, %d)\n", __func__, left, right);

	volume = (left + right) / 2;
	int v = map_volume(volume);

	left = map_volume(volume);
	right = map_volume(volume);

	audio_mixer_t mixer;

	mixer.volume_left = left;
	mixer.volume_right = right;

	if (fd < 1)
		openDevice();

	if (fd > 0)
	{
		if (ioctl(fd, AUDIO_SET_MIXER, &mixer) < 0)
			perror("AUDIO_SET_MIXER");
	}

	char str[4];
	sprintf(str, "%d", v);

	proc_put("/proc/stb/avs/0/volume", str, strlen(str));

	return 0;
}

int cAudio::Start(void)
{
	int ret;
	ret = ioctl(fd, AUDIO_PLAY);
#if BOXMODEL_HISILICON
	ioctl(fd, AUDIO_CONTINUE);
#endif
	return ret;
}

int cAudio::Stop(void)
{
	return ioctl(fd, AUDIO_STOP);
}

bool cAudio::Pause(bool Pcm)
{
	ioctl(fd, Pcm ? AUDIO_PAUSE : AUDIO_CONTINUE, 1);
	return true;
}

void cAudio::SetSyncMode(AVSYNC_TYPE Mode)
{
	hal_debug("%s %d\n", __func__, Mode);
	ioctl(fd, AUDIO_SET_AV_SYNC, Mode);
}

void cAudio::SetStreamType(int bypass)
{
	StreamType = bypass;

	hal_info("%s %d (0x%x)\n", __FUNCTION__, bypass, bypass);

	if (ioctl(fd, AUDIO_SET_BYPASS_MODE, bypass) < 0)
		hal_info("%s: AUDIO_SET_BYPASS_MODE failed (%m)\n", __func__);
}

int cAudio::setChannel(int channel)
{
	hal_debug("%s %d\n", __FUNCTION__, channel);
	return 0;
}

int cAudio::PrepareClipPlay(int ch, int srate, int bits, int little_endian)
{
	int fmt;
	unsigned int devmask, stereo, usable;
	const char *dsp_dev = getenv("DSP_DEVICE");
	const char *mix_dev = getenv("MIX_DEVICE");
	hal_info("cAudio::%s ch %d srate %d bits %d le %d\n", __FUNCTION__, ch, srate, bits, little_endian);
	if (clipfd > -1)
	{
		hal_info("%s: clipfd already opened (%d)\n", __func__, clipfd);
		return -1;
	}
	mixer_num = -1;
	mixer_fd = -1;
	/* a different DSP device can be given with DSP_DEVICE and MIX_DEVICE
	 * if this device cannot be opened, we fall back to the internal OSS device
	 * Example:
	 *   modprobe snd-usb-audio
	 *   export DSP_DEVICE=/dev/sound/dsp2
	 *   export MIX_DEVICE=/dev/sound/mixer2
	 *   neutrino
	 */
	if ((!dsp_dev) || (access(dsp_dev, W_OK)))
	{
		if (dsp_dev)
			hal_info("%s: DSP_DEVICE is set (%s) but cannot be opened,"
				" fall back to /dev/dsp\n", __func__, dsp_dev);
		dsp_dev = "/dev/dsp";
	}
	if ((!mix_dev) || (access(mix_dev, W_OK)))
	{
		if (mix_dev)
			hal_info("%s: MIX_DEVICE is set (%s) but cannot be opened,"
				" fall back to /dev/mixer\n", __func__, dsp_dev);
		mix_dev = "/dev/mixer";
	}
	hal_info("cAudio::%s: dsp_dev %s mix_dev %s\n", __func__, dsp_dev, mix_dev); /* NULL mix_dev is ok */
	/* the tdoss dsp driver seems to work only on the second open(). really. */
	clipfd = open(dsp_dev, O_WRONLY);
	if (clipfd < 0)
	{
		/* only a missing device leads to ALSA, one that is in use does not */
		bool missing = errno == ENOENT || errno == ENODEV || errno == ENXIO;
		hal_info("%s open %s: %m\n", dsp_dev, __FUNCTION__);
		return missing ? alsa_open(this, ch, srate) : -1;
	}
	fcntl(clipfd, F_SETFD, FD_CLOEXEC);
	/* no idea if we ever get little_endian == 0 */
	if (little_endian)
		fmt = AFMT_S16_BE;
	else
		fmt = AFMT_S16_LE;
	if (ioctl(clipfd, SNDCTL_DSP_SETFMT, &fmt))
		perror("SNDCTL_DSP_SETFMT");
	if (ioctl(clipfd, SNDCTL_DSP_CHANNELS, &ch))
		perror("SNDCTL_DSP_CHANNELS");
	if (ioctl(clipfd, SNDCTL_DSP_SPEED, &srate))
		perror("SNDCTL_DSP_SPEED");
#if !BOXMODEL_HD51 && !BOXMODEL_BRE2ZE4K && !BOXMODEL_H7 && !BOXMODEL_E4HDULTRA && !BOXMODEL_PROTEK4K
	if (ioctl(clipfd, SNDCTL_DSP_RESET))
		perror("SNDCTL_DSP_RESET");
#endif

	if (!mix_dev)
		return 0;

	mixer_fd = open(mix_dev, O_RDWR);
	if (mixer_fd < 0)
	{
		hal_info("%s: open mixer %s failed (%m)\n", __func__, mix_dev);
		/* not a real error */
		return 0;
	}
	if (ioctl(mixer_fd, SOUND_MIXER_READ_DEVMASK, &devmask) == -1)
	{
		hal_info("%s: SOUND_MIXER_READ_DEVMASK %m\n", __func__);
		devmask = 0;
	}
	if (ioctl(mixer_fd, SOUND_MIXER_READ_STEREODEVS, &stereo) == -1)
	{
		hal_info("%s: SOUND_MIXER_READ_STEREODEVS %m\n", __func__);
		stereo = 0;
	}
	usable = devmask & stereo;
	if (usable == 0)
	{
		hal_info("%s: devmask: %08x stereo: %08x, no usable dev :-(\n",
			__func__, devmask, stereo);
		close(mixer_fd);
		mixer_fd = -1;
		return 0; /* TODO: should we treat this as error? */
	}
	/* __builtin_popcount needs GCC, it counts the set bits... */
	if (__builtin_popcount(usable) != 1)
	{
		/* TODO: this code is not yet tested as I have only single-mixer devices... */
		hal_info("%s: more than one mixer control: devmask %08x stereo %08x\n"
			"%s: querying MIX_NUMBER environment variable...\n",
			__func__, devmask, stereo, __func__);
		const char *tmp = getenv("MIX_NUMBER");
		if (tmp)
			mixer_num = atoi(tmp);
		hal_info("%s: mixer_num is %d -> device %08x\n",
			__func__, mixer_num, (mixer_num >= 0) ? (1 << mixer_num) : 0);
		/* no error checking, you'd better know what you are doing... */
	}
	else
	{
		mixer_num = 0;
		while (!(usable & 0x01))
		{
			mixer_num++;
			usable >>= 1;
		}
	}
	setVolume(volume, volume);

	return 0;
}

int cAudio::WriteClip(unsigned char *buffer, int size)
{
	int ret, __attribute__((unused)) count = 1;
	// hal_debug("cAudio::%s\n", __FUNCTION__);
	if (alsa_active(this))
		return alsa_write(this, buffer, size);
	if (clipfd < 0)
	{
		hal_info("%s: clipfd not yet opened\n", __FUNCTION__);
		return -1;
	}
#if BOXMODEL_HD51 || BOXMODEL_BRE2ZE4K || BOXMODEL_H7 || BOXMODEL_E4HDULTRA || BOXMODEL_PROTEK4K
again:
#endif
	ret = write(clipfd, buffer, size);
	if (ret < 0)
	{
		hal_info("%s: write error (%m)\n", __FUNCTION__);
		return ret;
	}
#if BOXMODEL_HD51 || BOXMODEL_BRE2ZE4K || BOXMODEL_H7 || BOXMODEL_E4HDULTRA || BOXMODEL_PROTEK4K
	if (ret != size)
	{
		hal_info("cAudio::%s: difference > to write (%d) != written (%d) try (%d) > reset dsp and restart write\n", __FUNCTION__, size, ret, count);
		if (ioctl(clipfd, SNDCTL_DSP_RESET))
			perror("SNDCTL_DSP_RESET");
		count++;
		if (count < 3)
			goto again;
	}
#endif
	return ret;
};

int cAudio::StopClip()
{
	hal_info("cAudio::%s\n", __FUNCTION__);

	if (alsa_active(this))
	{
		alsa_close(true);
		return 0;
	}
	if (clipfd < 0)
	{
		hal_info("%s: clipfd not yet opened\n", __FUNCTION__);
		return -1;
	}
#if BOXMODEL_VUPLUS_ARM
	ioctl(clipfd, SNDCTL_DSP_RESET);
#endif
	close(clipfd);
	clipfd = -1;
	if (mixer_fd > -1)
	{
		close(mixer_fd);
		mixer_fd = -1;
	}
	setVolume(volume, volume);
	return 0;
};

void cAudio::getAudioInfo(int &type, int &layer, int &freq, int &bitrate, int &mode)
{
	hal_debug("%s\n", __FUNCTION__);
	type = 0;
	layer = 0;
	freq = 0;
	bitrate = 0;
	mode = 0;
#if 0
	unsigned int atype;
	static const int freq_mpg[] = {44100, 48000, 32000, 0};
	static const int freq_ac3[] = {48000, 44100, 32000, 0};
	scratchl2 i;
	if (ioctl(fd, MPEG_AUD_GET_DECTYP, &atype) < 0)
		perror("cAudio::getAudioInfo MPEG_AUD_GET_DECTYP");
	if (ioctl(fd, MPEG_AUD_GET_STATUS, &i) < 0)
		perror("cAudio::getAudioInfo MPEG_AUD_GET_STATUS");

	type = atype;
#if 0
	/* this does not work, some of the values are negative?? */
	AMPEGStatus A;
	memcpy(&A, &i.word00, sizeof(i.word00));
	layer = A.audio_mpeg_layer;
	mode = A.audio_mpeg_mode;
	bitrate = A.audio_mpeg_bitrate;
	switch (A.audio_mpeg_frequency)
#endif
		/* layer and bitrate are not used anyway... */
		layer = 0; //(i.word00 >> 17) & 3;
	bitrate = 0; //(i.word00 >> 12) & 3;
	switch (type)
	{
		case 0: /* MPEG */
			mode = (i.word00 >> 6) & 3;
			freq = freq_mpg[(i.word00 >> 10) & 3];
			break;
		case 1: /* AC3 */
			mode = (i.word00 >> 28) & 7;
			freq = freq_ac3[(i.word00 >> 16) & 3];
			break;
		default:
			mode = 0;
			freq = 0;
	}
	//fprintf(stderr, "type: %d layer: %d freq: %d bitrate: %d mode: %d\n", type, layer, freq, bitrate, mode);
#endif
};

void cAudio::SetSRS(int /*iq_enable*/, int /*nmgr_enable*/, int /*iq_mode*/, int /*iq_level*/)
{
	hal_debug("%s\n", __FUNCTION__);
};

void cAudio::SetHdmiDD(bool enable)
{
	const char *opt[] = { "downmix", "passthrough" };
	hal_debug("%s %d\n", __func__, enable);
	proc_put("/proc/stb/audio/ac3", opt[enable], strlen(opt[enable]));
}

void cAudio::SetSpdifDD(bool enable)
{
	//using this function for dts passthrough
	const char *opt[] = { "downmix", "passthrough" };
	hal_debug("%s %d\n", __func__, enable);
	proc_put("/proc/stb/audio/dts", opt[enable], strlen(opt[enable]));
}

void cAudio::ScheduleMute(bool On)
{
	hal_debug("%s %d\n", __FUNCTION__, On);
}

void cAudio::EnableAnalogOut(bool enable)
{
	hal_debug("%s %d\n", __FUNCTION__, enable);
}

#define AUDIO_BYPASS_ON 0
#define AUDIO_BYPASS_OFF 1
void cAudio::setBypassMode(bool disable)
{
	int mode = disable ? AUDIO_BYPASS_OFF : AUDIO_BYPASS_ON;
	if (ioctl(fd, AUDIO_SET_BYPASS_MODE, mode) < 0)
		hal_info("%s AUDIO_SET_BYPASS_MODE %d: %m\n", __func__, mode);
}
