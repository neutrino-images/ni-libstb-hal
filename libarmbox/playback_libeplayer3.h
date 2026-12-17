#ifndef __PLAYBACK_LIBEPLAYER3_H__
#define __PLAYBACK_LIBEPLAYER3_H__

#include <string>
#include <vector>
#include <OpenThreads/Mutex>

typedef enum
{
	PLAYMODE_TS = 0,
	PLAYMODE_FILE
} playmode_t;

struct AVFormatContext;

class cPlayback
{
		friend class CStreamInfo2;

	private:
		static OpenThreads::Mutex mutex;
		bool enabled;
		bool playing, first;
		bool got_vpts_ts;
		int nPlaybackSpeed;
		int mAudioStream;
		int mSubtitleStream;
		int mTeletextStream;
		int64_t vpts_ts;
		bool Stop(void);
		bool decoders_closed;
		playmode_t pm;
		std::string fn_ts;
		std::string fn_xml;
		off64_t last_size;
		int init_jump;
		AVFormatContext *avft;
		std::string extractParam(const std::string &hdrs, const std::string &paramName);
		std::string decryption_keys;
		std::string drmhandler_parameters;
		int max_video_width;
		int max_video_height;
	public:
		cPlayback(int num = 0);
		~cPlayback();

		bool Open(playmode_t PlayMode);
		void Close(void);
		bool Start(char *filename, int vpid, int vtype, int apid, int ac3, int duration, std::string headers = "", std::string filename2 = "");
		bool Start(std::string filename, std::string headers = "", std::string filename2 = "");
		/* CENC/ClearKey keys for the next Start(): "kid:key[,kid:key...]" and/or
		 * a single default "key", hex or base64url; "#decryption_keys=" in the
		 * url takes precedence */
		void SetDecryptionKeys(const std::string &keys) { decryption_keys = keys; }
		/* drmhandler parameters (JSON string, see container_drmhandler.h),
		 * valid for all following Start() */
		void SetDrmHandlerParameters(const std::string &parameters) { drmhandler_parameters = parameters; }
		/* max. video size when choosing the variant/representation of
		 * HLS/DASH streams, 0 = unlimited; kept for all following Start() */
		void SetMaxVideoResolution(int width, int height = 0) { max_video_width = width; max_video_height = height; }
		bool SetAPid(int pid, bool ac3 = false);
		bool SetVPid(int /*pid*/);
		bool SetSubtitlePid(int pid);
		bool SetTeletextPid(int pid);
		int GetAPid(void) { return mAudioStream; }
		int GetVPid(void) { return 0; }
		int GetSubtitlePid(void) { return mSubtitleStream; }
		int GetTeletextPid(void);
		bool SetSpeed(int speed);
		bool GetSpeed(int &speed) const;
		bool GetPosition(int &position, int &duration, bool isWebChannel = false);
		void GetPts(uint64_t &pts);
		bool SetPosition(int position, bool absolute = false);
		void FindAllPids(uint16_t *apids, unsigned short *ac3flags, uint16_t *numpida, std::string *language);
		void FindAllSubs(short unsigned int *pids, short unsigned int *supported, short unsigned int *numpida, std::string *language);
		bool SelectSubtitles(int pid, std::string charset = "");
		void FindAllSubtitlePids(int *pids, unsigned int *numpids, std::string *language);
		void FindAllTeletextsubtitlePids(int */*pids*/, unsigned int *numpidt, std::string */*tlanguage*/, int */*mags*/, int */*pages*/);
		void RequestAbort(void);
		bool IsPlaying(void);
		uint64_t GetReadCount(void);
		bool GetLastOpenError(int &code, std::string &message);
		void SetOpenTimeout(unsigned int ms);

		void GetChapters(std::vector<int> &positions, std::vector<std::string> &titles);
		void GetMetadata(std::vector<std::string> &keys, std::vector<std::string> &values);

		AVFormatContext *GetAVFormatContext();
		void ReleaseAVFormatContext();

		void GetTitles(std::vector<int> &playlists, std::vector<std::string> &titles, int &current);
		void SetTitle(int title);

#if 0
		// Functions that are not used by movieplayer.cpp:
		bool GetOffset(off64_t &offset);
		bool IsPlaying(void) const;
		bool IsEnabled(void) const;
		void *GetHandle(void);
		void *GetDmHandle(void);
		int GetCurrPlaybackSpeed(void) const;
		void PlaybackNotify(int Event, void *pData, void *pTag);
		void DMNotify(int Event, void *pTsBuf, void *Tag);
#endif
};

#endif // __PLAYBACK_LIBEPLAYER3_H__
