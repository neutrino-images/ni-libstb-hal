#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/dvb/ca.h>
#include <linux/dvb/frontend.h>
#include <errno.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <asm/types.h>
#include <poll.h>
#include <algorithm>
#include <list>
#include <string>
#include <stdlib.h>
#include <malloc.h>
#include <unistd.h>

#include <queue>

#include <OpenThreads/ReentrantMutex>
#include <OpenThreads/ScopedLock>

#include "ca_ci.h"
#include "hal_debug.h"
#include <cs_api.h>
#include <hardware_caps.h>

#include <dvbci_session.h>
#include <dvbci_appmgr.h>
#include <dvbci_camgr.h>
#include <dvbci_mmi.h>
#include <dvbci_ccmgr.h>

/* for some debug > set to 1 */
#define x_debug 1
#define y_debug 0
#define z_debug 0
#define tsb_debug 0
#define wd_debug 0

#define hal_debug(args...) _hal_debug(HAL_DEBUG_CA, this, args)

static const char *FILENAME = "[ca_ci]";
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
const char ci_path[] = "/dev/ci%d";
static int last_source = -1;
#endif
/* The slots, the inputs in the tsmux and what waits to be sent to a module
   belong to several threads: the caller of SendCAPMT(), that of each slot and
   the GUI, which resets a module or answers its menu. For short work only:
   nobody waits for a module, asks a frontend whether its tuner is there or
   calls Neutrino while holding it. The inputs and the list of the tuners in
   /proc are read under it. */
static OpenThreads::ReentrantMutex slotMutex;
typedef OpenThreads::ScopedLock<OpenThreads::ReentrantMutex> SlotLock;

/* The frontends that have no tuner behind them, see cCA::askTuners(). Whoever
   sets an input asks first and then locks: this is what the thread was told
   that holds the lock. */
static std::set<int> goneTuners;
struct InputLock
{
	SlotLock lock;
	explicit InputLock(const std::set<int> &gone) : lock(slotMutex)
	{
		goneTuners = gone;
	}
};

static bool checkLiveSlot = false;
static bool CertChecked = false;
static bool Cert_OK = false;
static uint8_t NullPMT[50] = {0x9F, 0x80, 0x32, 0x2E, 0x03, 0x6E, 0xA7, 0x37, 0x00, 0x00, 0x1B, 0x15, 0x7D, 0x00, 0x00, 0x03, 0x15, 0x7E, 0x00, 0x00, 0x03, 0x15, 0x7F, 0x00,
		0x00, 0x06, 0x15, 0x80, 0x00, 0x00, 0x06, 0x15, 0x82, 0x00, 0x00, 0x0B, 0x08, 0x7B, 0x00, 0x00, 0x05, 0x09, 0x42, 0x00, 0x00, 0x06, 0x15, 0x81, 0x00, 0x00
	};
static cCA *pcCAInstance = NULL;

/* für callback */
/* nur diese Message wird vom CI aus neutrinoMessages.h benutzt */
/* für den CamMsgHandler, darum hier einfach mal definiert */
/* die Feinheiten werden ja in CA_MESSAGE verpackt */
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
uintptr_t EVT_CA_MESSAGE = 0x80000000 + 60;
#else
uint32_t EVT_CA_MESSAGE = 0x80000000 + 60;
#endif

static cs_messenger cam_messenger = NULL;

void cs_register_messenger(cs_messenger messenger)
{
	cam_messenger = messenger;
	return;
}

//let Neutrino start this function
//cCA *CA = cCA::GetInstance();

cCA::cCA(void)
{
	printf("%s -> %s\n", FILENAME, __func__);
	memset(op, 0, sizeof(op));
}

cCA::~cCA()
{
	printf("%s -> %s\n", FILENAME, __func__);
}

cCA *cCA::GetInstance()
{
	if (pcCAInstance == NULL)
	{
		printf("%s -> %s\n", FILENAME, __FUNCTION__);

		hw_caps_t *caps = get_hwcaps();
		pcCAInstance = new cCA(caps->has_CI);
	}
	return pcCAInstance;
}

bool cCA::checkQueueSize(eDVBCISlot *slot)
{
	return (slot->sendqueue.size() > 0);
}

/* write ci info file */
void cCA::write_ci_info(int slot, CaIdVector caids)
{
	char buf[255];
	char mname[256];	/* a module tells the length of its name in one byte */
	char fname[32];
	int count, cx, cy, i;
	snprintf(fname, sizeof(fname), "/tmp/ci-slot%d", slot);
	ModuleName(CA_SLOT_TYPE_CI, slot, mname);
	FILE *fd = fopen(fname, "w");
	if (fd == NULL)
		return;
	fprintf(fd, "%s\n", mname);
	if (caids.size() > 40)
		count = 40;
	else
		count = caids.size();
	cx = snprintf(buf, sizeof(buf), "Anzahl Caids: %d Slot: %d > ", count, slot);
	for (i = 0; i < count; i++)
	{
		cy = snprintf(buf + cx, sizeof(buf) - cx, "%04x ", caids[i]);
		cx += cy;
	}
	snprintf(buf + cx, sizeof(buf) - cx, "\n");
	fputs(buf, fd);
	fclose(fd);
}

void cCA::del_ci_info(int slot)
{
	char fname[32];
	snprintf(fname, sizeof(fname), "/tmp/ci-slot%d", slot);
	if (access(fname, F_OK) == 0)
		remove(fname);
}

/* helper function to call the cpp thread loop */
void *execute_thread(void *c)
{
	eDVBCISlot *slot = (eDVBCISlot *) c;
	cCA *obj = (cCA *)slot->pClass;
	obj->slot_pollthread(c);
	return NULL;
}

/* from dvb-apps */
int asn_1_decode(uint16_t *length, unsigned char *asn_1_array,
	uint32_t asn_1_array_len)
{
	uint8_t length_field;

	if (asn_1_array_len < 1)
		return -1;
	length_field = asn_1_array[0];

	if (length_field < 0x80)
	{
		// there is only one word
		*length = length_field & 0x7f;
		return 1;
	}
	else if (length_field == 0x81)
	{
		if (asn_1_array_len < 2)
			return -1;

		*length = asn_1_array[1];
		return 2;
	}
	else if (length_field == 0x82)
	{
		if (asn_1_array_len < 3)
			return -1;

		*length = (asn_1_array[1] << 8) | asn_1_array[2];
		return 3;
	}

	return -1;
}

//wait for a while for some data und read it if some
eData waitData(int fd, unsigned char *buffer, int *len)
{
	int retval;
	struct pollfd fds;
	fds.fd = fd;
	fds.events = POLLOUT | POLLPRI | POLLIN;
	retval = poll(&fds, 1, 200);
	if (retval < 0)
	{
		printf("%s data error\n", FILENAME);
		return eDataError;
	}
	else if (retval == 0)
	{
#if wd_debug
		printf("**** wd DataTimeout\n");
#endif
		return eDataTimeout;
	}
	else if (retval > 0)
	{
		if (fds.revents & POLLIN)
		{
			int n = read(fd, buffer, *len);
			if (n > 0)
			{
				*len = n;
#if wd_debug
				printf("**** wd DataReceived\n");
#endif
				return eDataReady;
			}
			*len = 0;
			printf("%s data error\n", FILENAME);
			return eDataError;
		}
		else if (fds.revents & POLLOUT)
		{
#if wd_debug
			printf("**** wd DataWrite\n");
#endif
			return eDataWrite;
		}
		else if (fds.revents & POLLPRI)
		{
#if wd_debug
			printf("**** wd StatusChanged\n");
#endif
			return eDataStatusChanged;
		}
	}
	return eDataError;
}

static bool transmitData(eDVBCISlot *slot, unsigned char *d, int len)
{
	printf("%s -> %s len(%d) -> ", FILENAME, __func__, len);

#if BOXMODEL_VUSOLO4K || BOXMODEL_VUDUO4K || BOXMODEL_VUDUO4KSE || BOXMODEL_VUULTIMO4K || BOXMODEL_VUZERO4K
#if y_debug
	for (int i = 0; i < len; i++)
		printf("%02x ", d[i]);
#endif
	printf("\n");
	int res = write(slot->fd, d, len);
	printf("send: %d len: %d\n", res, len);

	free(d);
	if (res < 0 || res != len)
	{
		printf("error writing data to fd %d, slot %d: %m\n", slot->fd, slot->slot);
		return false;
	}
#else
#if y_debug
	for (int i = 0; i < len; i++)
		printf("%02x ", d[i]);
#endif
	printf("\n");
	SlotLock lock(slotMutex);
	slot->sendqueue.push_back(queueData(d, len));
#endif
	return true;
}

//send some data on an fd, for a special slot and connection_id
eData sendData(eDVBCISlot *slot, unsigned char *data, int len)
{
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
	unsigned char *d = (unsigned char *) malloc(len);
	memcpy(d, data, len);
	transmitData(slot, d, len);
#else
	// only poll connection if we are not awaiting an answer
	slot->pollConnection = false;

	//send data_last and data
	if (len < 127)
	{
		unsigned char *d = (unsigned char *) malloc(len + 5);
		memcpy(d + 5, data, len);
		d[0] = slot->slot;
		d[1] = slot->connection_id;
		d[2] = T_DATA_LAST;
		d[3] = len + 1;
		d[4] = slot->connection_id;
		len += 5;
		transmitData(slot, d, len);
	}
	else if (len > 126 && len < 255)
	{
		unsigned char *d = (unsigned char *) malloc(len + 6);
		memcpy(d + 6, data, len);
		d[0] = slot->slot;
		d[1] = slot->connection_id;
		d[2] = T_DATA_LAST;
		d[3] = 0x81;
		d[4] = len + 1;
		d[5] = slot->connection_id;
		len += 6;
		transmitData(slot, d, len);
	}
	else if (len > 254)
	{
		unsigned char *d = (unsigned char *) malloc(len + 7);
		memcpy(d + 7, data, len);
		d[0] = slot->slot;
		d[1] = slot->connection_id;
		d[2] = T_DATA_LAST;
		d[3] = 0x82;
		d[4] = len >> 8;
		d[5] = len + 1;
		d[6] = slot->connection_id;
		len += 7;
		transmitData(slot, d, len);
	}
#endif

	return eDataReady;
}

bool cCA::SendMessage(const CA_MESSAGE *msg)
{
	hal_debug("%s\n", __func__);
	if (cam_messenger)
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
		cam_messenger(EVT_CA_MESSAGE, (uintptr_t) msg);
#else
		cam_messenger(EVT_CA_MESSAGE, (uint32_t) msg);
#endif

#if z_debug
	printf("*******Message\n");
	printf("msg: %p\n", msg);
	printf("MSGID: %x\n", msg->MsgId);
	printf("SlotType: %x\n", msg->SlotType);
	printf("Slot: %x\n", msg->Slot);
#endif
	return true;
}

void cCA::MenuEnter(enum CA_SLOT_TYPE, uint32_t bSlotIndex)
{
	printf("%s -> %s Slot(%d)\n", FILENAME, __func__, bSlotIndex);

	std::list<eDVBCISlot *>::iterator it;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
#if 0
		if ((strstr((*it)->name, "unknown module") != NULL) && ((*it)->slot == bSlotIndex))
		{
			//the module has no real name, this is the matter if something while initializing went wrong
			//so let this take as a reset action for the module so we do not need to add a reset
			//feature to the neutrino menu
			ModuleReset(SlotType, bSlotIndex);

			return;
		}
#endif
		if ((*it)->slot == bSlotIndex)
		{
			if ((*it)->hasAppManager)
				(*it)->appSession->startMMI();
			break;
		}
	}
}

void cCA::MenuAnswer(enum CA_SLOT_TYPE, uint32_t bSlotIndex, uint32_t choice)
{
	printf("%s -> %s Slot(%d) choice(%d)\n", FILENAME, __func__, bSlotIndex, choice);

	std::list<eDVBCISlot *>::iterator it;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->slot == bSlotIndex)
		{
			if ((*it)->hasMMIManager)
				(*it)->mmiSession->answerText((int) choice);
		}
	}
}

void cCA::InputAnswer(enum CA_SLOT_TYPE, uint32_t bSlotIndex, uint8_t *pBuffer, int nLength)
{
	printf("%s -> %s Slot(%d)\n", FILENAME, __func__, bSlotIndex);

	std::list<eDVBCISlot *>::iterator it;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->slot == bSlotIndex)
		{
			if ((*it)->hasMMIManager)
				(*it)->mmiSession->answerEnq((char *) pBuffer, nLength);
			break;
		}
	}
}

void cCA::MenuClose(enum CA_SLOT_TYPE, uint32_t bSlotIndex)
{
	printf("%s -> %s Slot(%d)\n", FILENAME, __func__, bSlotIndex);

	std::list<eDVBCISlot *>::iterator it;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->slot == bSlotIndex)
		{
			if ((*it)->hasMMIManager)
				(*it)->mmiSession->stopMMI();
			break;
		}
	}
}

uint32_t cCA::GetNumberCISlots(void)
{
	printf("%s -> %s\n", FILENAME, __func__);
	return num_slots;
}

uint32_t cCA::GetNumberSmartCardSlots(void)
{
	printf("%s -> %s\n", FILENAME, __func__);
	return 0;
}

void cCA::ModuleName(enum CA_SLOT_TYPE, uint32_t slot, char *Name)
{
	std::list<eDVBCISlot *>::iterator it;
	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->slot == slot)
		{
			strcpy(Name, (*it)->name);
			break;
		}
	}
}

bool cCA::ModulePresent(enum CA_SLOT_TYPE, uint32_t slot)
{
	std::list<eDVBCISlot *>::iterator it;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->slot == slot)
		{
			return (*it)->camIsReady;
			break;
		}
	}
	return false;
}

int cCA::GetCAIDS(CaIdVector &Caids)
{
	SlotLock lock(slotMutex);
	std::list<eDVBCISlot *>::iterator it;
	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->camIsReady)
		{
			for (unsigned int i = 0; i < (*it)->cam_caids.size(); i++)
				Caids.push_back((*it)->cam_caids[i]);
		}
	}
	return 0;
}

bool cCA::StopLiveCI(u64 TP, u16 SID, u8 source, u32 calen)
{
	printf("%s -> %s\n", FILENAME, __func__);
	std::list<eDVBCISlot *>::iterator it;
	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		for (int j = 0; j < CI_MAX_MULTI; j++)
		{
			if ((*it)->liveUse[j] && (*it)->TP == TP && (*it)->SID[j] == SID && (*it)->source == source && !calen)
			{
				(*it)->SID[j] = 0;
				(*it)->liveUse[j] = false;
				return true;
			}
		}
	}
	return false;
}

bool cCA::StopRecordCI(u64 TP, u16 SID, u8 source, u32 calen)
{
	printf("%s -> %s\n", FILENAME, __func__);
	std::list<eDVBCISlot *>::iterator it;
	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		for (int j = 0; j < CI_MAX_MULTI; j++)
		{
			if ((*it)->recordUse[j] && (*it)->TP == TP && (*it)->SID[j] == SID && (*it)->source == source && !calen)
			{
				(*it)->SID[j] = 0;
				(*it)->recordUse[j] = false;
				return true;
			}
		}
	}
	return false;
}

SlotIt cCA::FindFreeSlot(u64 TP, u8 source, u16 SID, ca_map_t camap, u8 scrambled)
{
	printf("%s -> %s\n", FILENAME, __func__);
	std::list<eDVBCISlot *>::iterator it;
	ca_map_iterator_t caIt;
	unsigned int i;
	int count = 0;
	int loop_count = 0;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if (!scrambled)
		{
			continue;
		}

		if ((*it)->init)
			count++;
	}

	if (!count || !scrambled)
		return it;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		for (int j = 0; j < CI_MAX_MULTI; j++)
		{
			if ((*it)->TP == TP && (*it)->SID[j] == SID && (*it)->source == source)
			{
				(*it)->scrambled = scrambled;
				return it;
			}
		}
	}

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->multi && (*it)->TP == TP && (*it)->source == source && (*it)->ci_use_count < CI_MAX_MULTI)
		{
			(*it)->scrambled = scrambled;
			return it;
		}
	}

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		bool tmpSidBlackListed = false;
		bool recordUse_found = false;
		bool liveUse_found = false;
		int found_count = 0;
		loop_count++;

		if ((*it)->bsids.size())
		{
			for (i = 0; i < (*it)->bsids.size(); i++)
			{
				if ((*it)->bsids[i] == SID)
				{
					tmpSidBlackListed = true;
					break;
				}
			}
			if (i == (*it)->bsids.size())
			{
				(*it)->SidBlackListed = false;
			}
		}

		for (int j = 0; j < CI_MAX_MULTI; j++)
		{
			if ((*it)->recordUse[j])
				recordUse_found = true;
			if ((*it)->liveUse[j])
			{
				liveUse_found = true;
				found_count = j;
			}
		}

		if ((*it)->camIsReady && (*it)->hasCAManager && (*it)->hasAppManager && !recordUse_found)
		{

			if (tmpSidBlackListed)
			{
				if ((*it)->source == source && (!checkLiveSlot || !liveUse_found))
				{
					SendNullPMT((eDVBCISlot *)(*it));
					(*it)->SidBlackListed = true;
					(*it)->capmts.clear();
					for (int j = 0; j < CI_MAX_MULTI; j++)
						(*it)->SID[j] = 0;
					(*it)->TP = 0;
					(*it)->scrambled = 0;
					continue;
				}
				else
					continue;
			}

			if (!checkLiveSlot || (!liveUse_found || ((*it)->liveUse[found_count] && (*it)->TP == TP && (*it)->SID[found_count] == SID)))
			{
#if x_debug
				printf("Slot Caids: %d > ", (*it)->cam_caids.size());
				for (i = 0; i < (*it)->cam_caids.size(); i++)
					printf("%04x ", (*it)->cam_caids[i]);
				printf("\n");
#endif
				for (i = 0; i < (*it)->cam_caids.size(); i++)
				{
					caIt = camap.find((*it)->cam_caids[i]);
					if (caIt != camap.end())
					{
						printf("Found: %04x\n", *caIt);
						(*it)->scrambled = scrambled;
						return it;
					}
					else
					{
						//printf("Not Found\n");
						if (loop_count == count)
							(*it)->scrambled = 0;
					}
				}
			}
		}
	}
	return it;
}

/* where ca_pmt_list_management is: behind the tag and the length field */
static int capmtListPos(const unsigned char *cabuf)
{
	if (!(cabuf[3] & 0x80))
		return 4;
	return 4 + (cabuf[3] & 0x7F);
}

/* ca_pmt_list_management: the only program, or one more */
enum { CAPMT_ONLY = 0x03, CAPMT_ADD = 0x04 };

/* the program_number of a CA PMT, behind ca_pmt_list_management */
static u16 capmtProgram(const unsigned char *cabuf)
{
	int pos = capmtListPos(cabuf);
	return (cabuf[pos + 1] << 8) | cabuf[pos + 2];
}

/* Take the CA PMT of a channel out of the queue. If it was to start the list
   of the module, the next one does. */
static bool dropCaPMT(eDVBCISlot *slot, u16 SID)
{
	for (u32 i = 0; i < slot->capmts.size(); i++)
	{
		if (capmtProgram(&slot->capmts[i][0]) != SID)
			continue;
		bool first = slot->capmts[i][capmtListPos(&slot->capmts[i][0])] == CAPMT_ONLY;
		slot->capmts.erase(slot->capmts.begin() + i);
		if (first && slot->capmts.empty())
			slot->firstCapmt = true;
		else if (first)
			slot->capmts[0][capmtListPos(&slot->capmts[0][0])] = CAPMT_ONLY;
		return true;
	}
	return false;
}

/* A channel that is over before the module of several channels was told of it
   takes no place there. */
static void takeBack(eDVBCISlot *slot, u16 SID)
{
	if (!slot->multi || !dropCaPMT(slot, SID))
		return;
	for (int j = 0; j < CI_MAX_MULTI; j++)
	{
		if (slot->SID[j] != SID)
			continue;
		slot->SID[j] = 0;
		slot->recordUse[j] = false;
		slot->liveUse[j] = false;
	}
}

/* A module that gets a list of its own forgets what it was told before, so
   what has not been sent yet is not needed any more. A module that may serve
   one channel only gets the last of those that wait: of several it could keep
   the first and drop a recording it has served until now. */
static void queueCaPMT(eDVBCISlot *slot, const unsigned char *cabuf, u32 calen, unsigned char list)
{
	u32 pos = capmtListPos(cabuf);
	if (pos + 2 >= calen)
		return;
	if (slot->multi)
		dropCaPMT(slot, capmtProgram(cabuf));
	if (slot->firstCapmt && (!slot->multi || slot->capmts.empty()))
		list = CAPMT_ONLY;
	if (!slot->multi || list == CAPMT_ONLY)
		slot->capmts.clear();
	slot->capmts.push_back(std::vector<unsigned char>(cabuf, cabuf + calen));
	slot->capmts.back()[pos] = list;
}

#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
static bool lostTuner(int number);
static bool readsModule(int number, int slot);
#endif

/* Whatever is asked for next is new to the slot. */
static void forgetServices(eDVBCISlot *slot)
{
	slot->routed = false;
	slot->capmts.clear();
	slot->firstCapmt = true;
	slot->ci_use_count = 0;
	for (int j = 0; j < CI_MAX_MULTI; j++)
	{
		slot->SID[j] = 0;
		slot->recordUse[j] = false;
		slot->liveUse[j] = false;
	}
}

/* put the CA PMT into the queue of a slot, its thread sends it */
bool cCA::SendCAPMT(u64 tpid, u8 source, u8 camask, const unsigned char *cabuf, u32 calen, const unsigned char * /*rawpmt*/, u32 /*rawlen*/, enum CA_SLOT_TYPE /*SlotType*/, unsigned char scrambled, ca_map_t cm, int mode, bool enabled)
{
	u16 SID = (u16)(tpid & 0xFFFF);
	u64 TP = tpid >> 16;
	bool sid_found = false;
	bool recordUse_found = false;
	printf("%s -> %s\n", FILENAME, __func__);
	if (!num_slots)
		return true; /* stb's without ci-slots */
#if x_debug
	printf("TP: %llX\n", TP);
	printf("SID: %04X\n", SID);
	printf("SOURCE: %X\n", source);
	printf("CA_MASK: %X\n", camask);
	printf("CALEN: %d\n", calen);
	printf("Scrambled: %d\n", scrambled);
	printf("Mode: %d\n", mode);
	printf("Enabled: %s\n", enabled ? "START" : "STOP");
#endif
	if (scrambled && !enabled)
	{
		SlotLock lock(slotMutex);
		if (mode)
		{
			if (StopRecordCI(TP, SID, source, calen))
				printf("Record CI set free\n");
		}
		else
		{
			if (StopLiveCI(TP, SID, source, calen))
				printf("Live CI set free\n");
		}
		/* with a mask a recording, a stream or the PiP goes on with it */
		if (!camask)
		{
			for (SlotIt it = slot_data.begin(); it != slot_data.end(); ++it)
			{
				if ((*it)->TP == TP && (*it)->source == source)
					takeBack(*it, SID);
			}
		}
	}

	if (calen == 0)
		return true;
	InputLock lock(askTuners(source));
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
	/* With every channel that starts the caller sends those it has again,
	   also one whose tuner is gone. That one would take the module away. */
	if (lostTuner(source))
	{
		printf("%s frontend %d has lost its tuner, no ci for it\n", FILENAME, source);
		return true;
	}
	/* What a slot holds is over when its tuner is at another transponder now
	   or gone, or when the input of that tuner does not read the module any
	   more. The program behind a vtuner sets it back when it ends. */
	for (SlotIt it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		bool over;
		if ((*it)->source == source)
			over = (*it)->TP != TP || ((*it)->routed && !readsModule(source, (*it)->slot));
		else
			over = (*it)->ci_use_count > 0 && lostTuner((*it)->source);
		if (over)
			forgetServices(*it);
	}
#endif
	SlotIt It = FindFreeSlot(TP, source, SID, cm, scrambled);

	if (It != slot_data.end())
	{
		printf("Slot: %d\n", (*It)->slot);

		SlotIt It2 = GetSlot(!(*It)->slot);
		/* only if 2nd CI is present */
		if (It2 != slot_data.end())
		{
			if (source == (*It2)->source && (*It2)->TP)
			{
				for (int j = 0; j < CI_MAX_MULTI; j++)
				{
					if ((*It2)->recordUse[j])
						recordUse_found = true;
				}

				if (recordUse_found)
				{
					if ((*It)->hasCCManager && (*It2)->hasCCManager)
						(*It)->SidBlackListed = true;
				}
				else
				{
					SendNullPMT((eDVBCISlot *)(*It2));
					forgetServices(*It2);
					(*It2)->scrambled = 0;
					(*It2)->TP = 0;
				}
			}
		}
		/* end 2nd CI present */
		for (int j = 0; j < CI_MAX_MULTI; j++)
		{
			if ((*It)->SID[j] == SID)
				sid_found = true;
		}

		if ((*It)->multi && (*It)->TP == TP && (*It)->source == source && !sid_found && (*It)->ci_use_count > 0 && (*It)->ci_use_count < CI_MAX_MULTI)
		{
			(*It)->SID[(*It)->ci_use_count] = SID;
			(*It)->ci_use_count++;
			queueCaPMT(*It, cabuf, calen, CAPMT_ADD);
		}

		else if ((*It)->TP != TP || !sid_found || (*It)->source != source)
		{
			bool same_tp = (*It)->TP == TP && (*It)->source == source;
			/* The slot still holds a service of this transponder, which a
			   recording, a stream or the PiP may need. That is no proof:
			   the id of a recording that has ended can still stand here. */
			bool in_use = false;
			for (int j = 0; j < CI_MAX_MULTI; j++)
			{
				if (same_tp && (*It)->SID[j])
					in_use = true;
				(*It)->SID[j] = 0;
			}
			if (!same_tp)
				(*It)->firstCapmt = true;
			(*It)->SID[0] = SID;
			(*It)->ci_use_count = 1;
			(*It)->TP = TP;
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
			if (!checkLiveSlot && mode && (*It)->source != source)
				setInputSource((eDVBCISlot *)(*It), false);
			(*It)->routed = false;
#endif
			(*It)->source = source;
			/* The caller counts the channels of all tuners and asks for
			   an add as soon as something records. The module then keeps
			   the service it had and leaves the new one scrambled: this
			   one replaces it, unless that one may still be needed. */
			queueCaPMT(*It, cabuf, calen, in_use ? cabuf[capmtListPos(cabuf)] : (unsigned char)CAPMT_ONLY);
		}

		if ((*It)->scrambled && !(*It)->SidBlackListed)
		{
			for (int j = 0; j < CI_MAX_MULTI; j++)
			{
				if (enabled && (*It)->SID[j] == SID)
				{
					if (mode)
					{
						if (!checkLiveSlot)
							(*It)->liveUse[j] = false;
						(*It)->recordUse[j] = true;
					}
					else if (!(*It)->recordUse[j])
						(*It)->liveUse[j] = true;
				}
			}
		}

		if ((*It)->capmts.empty() && (*It)->ccmgr_ready && (*It)->hasCCManager && (*It)->scrambled && !(*It)->SidBlackListed)
			(*It)->ccmgrSession->resendKey((eDVBCISlot *)(*It));

	}
	else
	{
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
		std::list<eDVBCISlot *>::iterator it;
		/* Another channel of this transponder may still need the module:
		   live TV, a recording or a stream. A free channel passes through
		   it unchanged, so the module keeps the input. */
		bool serving = false;
		for (it = slot_data.begin(); it != slot_data.end(); ++it)
		{
			bool recording = false;
			bool in_use = false;
			for (int j = 0; j < CI_MAX_MULTI; j++)
			{
				if ((*it)->recordUse[j])
					recording = true;
				if ((*it)->SID[j])
					in_use = true;
			}
			if ((*it)->source == source && (recording || (in_use && (*it)->TP == TP)))
				serving = true;
			if (!(*it)->init)
				last_source = (int)source;
		}
		for (it = slot_data.begin(); it != slot_data.end() && !serving; ++it)
		{
			if ((*it)->source == source && (*it)->init)
			{
				setInputSource((eDVBCISlot *)(*it), false);
				forgetServices(*it);
			}
		}
		releaseInputs();
#endif
		printf("No free ci-slot\n");
	}
#if x_debug
	if (!cm.empty())
	{
		printf("Service Caids: ");
		for (ca_map_iterator_t it = cm.begin(); it != cm.end(); ++it)
		{
			printf("%04x ", (*it));
		}
		printf("\n");
	}
	else
	{
		printf("CaMap Empty\n");
	}
#endif
	return true;
}

#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
/* Those of an earlier CA PMT stay until the descrambler has them, unless the
   module starts a list of its own with this one. */
void cCA::extractPids(eDVBCISlot *slot, const std::vector<unsigned char> &capmt)
{
	u32 prg_info_len;
	u32 es_info_len = 0;
	u16 pid;
	const u8 *data = &capmt[0];
	u32 len = capmt.size();
	int pos = 3;

	if (!slot->newPids || data[capmtListPos(data)] == CAPMT_ONLY)
		slot->pids.clear();

	if (!(data[pos] & 0x80))
		pos += 5;
	else
		pos += ((data[pos] & 0x7F) + 5);

	prg_info_len = ((data[pos] << 8) | data[pos + 1]) & 0xFFF;
	pos += prg_info_len + 2;

	for (u32 i = pos; i < len; i += es_info_len + 5)
	{
		pid = (data[i + 1] << 8 | data[i + 2]) & 0x1FFF;
		es_info_len = ((data[i + 3] << 8) | data[i + 4]) & 0xfff;
		if (std::find(slot->pids.begin(), slot->pids.end(), pid) == slot->pids.end())
			slot->pids.push_back(pid);
	}

	if (slot->pids.size())
	{
		slot->newPids = true;
		printf("pids: ");
		for (u32 i = 0; i < slot->pids.size(); i++)
			printf("%04x ", slot->pids[i]);
		printf("\n");
	}
}
#endif

/* what vtunerNumber() says about a frontend that is not a vtuner */
enum { NIM_UNKNOWN = -3, NIM_NONE = -2, NIM_OF_BOX = -1 };

/*
 * The number of the vtuner device that feeds a frontend: neutrino's tuner
 * sharing calls its socket "remote tuner <n>". NIM_OF_BOX if the frontend
 * belongs to a socket with another name, NIM_NONE if to none of them or to
 * one that is called a VTUNER without a number we know. Where the driver
 * does not tell the frontend of a socket, the socket has its own number;
 * only a vtuner is taken from that, everything else is NIM_UNKNOWN.
 */
static int vtunerNumber(int frontend)
{
	int ret = NIM_UNKNOWN;
	FILE *f = fopen("/proc/bus/nim_sockets", "r");
	if (!f)
		return ret;
	char line[256];
	int socket_no = -1, dev = -1, vtuner = -1;
	bool unnumbered = false;
	bool eof = false;
	while (!eof && ret < 0)
	{
		eof = !fgets(line, sizeof(line), f);
		int n = -1;
		if (eof || sscanf(line, "NIM Socket %d:", &n) == 1)
		{
			/* end of the previous socket's block */
			bool same = (dev >= 0 ? dev : socket_no) == frontend;
			if (same && vtuner >= 0)
				ret = vtuner;
			else if (same && unnumbered)
				ret = NIM_NONE;
			else if (dev == frontend)
				ret = NIM_OF_BOX;
			socket_no = n;
			dev = vtuner = -1;
			unnumbered = false;
			continue;
		}
		int v;
		if (sscanf(line, " Name: remote tuner %d", &v) == 1)
			vtuner = v;
		else if (strstr(line, "Name:") && strstr(line, "VTUNER"))
			unnumbered = true;
		if (sscanf(line, " Frontend_Device: %d", &dev) == 1 && ret == NIM_UNKNOWN)
			ret = NIM_NONE;
	}
	fclose(f);
	return ret;
}

/*
 * The stream of a vtuner has no letter in the tsmux like that of a tuner of
 * the box, it reaches the CI as VTUNER<n>. Returns that name if the frontend
 * is a vtuner and the CI slot offers it, else "".
 */
static std::string vtunerSource(int slot, int frontend)
{
	std::string ret;
	int vtuner = vtunerNumber(frontend);
	if (vtuner < 0)
		return ret;

	/* room for "VTUNER" and any int */
	char name[sizeof("VTUNER") + 11], buf[64], choices[256] = "";
	snprintf(name, sizeof(name), "VTUNER%d", vtuner);
	snprintf(buf, sizeof(buf), "/proc/stb/tsmux/ci%d_input_choices", slot);
	FILE *f = fopen(buf, "r");
	if (!f)
		return ret;
	if (!fgets(choices, sizeof(choices), f))
		choices[0] = 0;
	fclose(f);
	/* whole word only: VTUNER1 must not match VTUNER10 */
	size_t len = strlen(name);
	for (char *p = strstr(choices, name); p; p = strstr(p + 1, name))
	{
		if ((p == choices || p[-1] == ' ') && (p[len] == 0 || p[len] == ' ' || p[len] == '\n'))
		{
			ret = name;
			break;
		}
	}
	return ret;
}

void cCA::setSource(eDVBCISlot *slot)
{
	char buf[64];
	snprintf(buf, 64, "/proc/stb/tsmux/ci%d_input", slot->slot);
	std::string vtuner = vtunerSource(slot->slot, slot->source);
	FILE *ci = fopen(buf, "wb");

	if (ci > (void *)0 && !vtuner.empty())
	{
		printf("%s set ci%d_input to %s (frontend %d)\n", FILENAME, slot->slot, vtuner.c_str(), slot->source);
		fprintf(ci, "%s", vtuner.c_str());
		fclose(ci);
	}
	else if (ci > (void *)0)
	{
		switch (slot->source)
		{
			case TUNER_A:
				fprintf(ci, "A");
				break;
			case TUNER_B:
				fprintf(ci, "B");
				break;
			case TUNER_C:
				fprintf(ci, "C");
				break;
			case TUNER_D:
				fprintf(ci, "D");
				break;
#if BOXMODEL_VUSOLO4K || BOXMODEL_VUDUO4K || BOXMODEL_VUDUO4KSE || BOXMODEL_VUULTIMO4K
			case TUNER_E:
				fprintf(ci, "E");
				break;
			case TUNER_F:
				fprintf(ci, "F");
				break;
			case TUNER_G:
				fprintf(ci, "G");
				break;
			case TUNER_H:
				fprintf(ci, "H");
				break;
			case TUNER_I:
				fprintf(ci, "I");
				break;
			case TUNER_J:
				fprintf(ci, "J");
				break;
			case TUNER_K:
				fprintf(ci, "K");
				break;
			case TUNER_L:
				fprintf(ci, "L");
				break;
			case TUNER_M:
				fprintf(ci, "M");
				break;
			case TUNER_N:
				fprintf(ci, "N");
				break;
			case TUNER_O:
				fprintf(ci, "O");
				break;
			case TUNER_P:
				fprintf(ci, "P");
				break;
#if BOXMODEL_VUULTIMO4K
			case TUNER_Q:
				fprintf(ci, "Q");
				break;
			case TUNER_R:
				fprintf(ci, "R");
				break;
			case TUNER_S:
				fprintf(ci, "S");
				break;
			case TUNER_T:
				fprintf(ci, "T");
				break;
			case TUNER_U:
				fprintf(ci, "U");
				break;
			case TUNER_V:
				fprintf(ci, "V");
				break;
			case TUNER_W:
				fprintf(ci, "W");
				break;
			case TUNER_X:
				fprintf(ci, "X");
				break;
#endif
#endif
		}
		fclose(ci);
	}
}

#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
/* the inputs in /proc/stb/tsmux, one for each tuner: those of the box, which
   are set at the start, and as many as there can be with vtuners */
#define TSMUX_INPUTS_MAX 24	/* tuner A to X */
#if BOXMODEL_VUULTIMO4K
#define TSMUX_INPUTS 24		/* tuner A to X */
#elif BOXMODEL_VUSOLO4K || BOXMODEL_VUDUO4K || BOXMODEL_VUDUO4KSE || BOXMODEL_VUUNO4KSE || BOXMODEL_VUUNO4K
#define TSMUX_INPUTS 16		/* tuner A to P */
#else
#define TSMUX_INPUTS 4		/* tuner A to D */
#endif

static std::string getTunerLetter(int number)
{
	return std::string(1, char(65 + number));
}

static bool muxValueStarts(const char *name, int number, const char *tail, const char *with)
{
	char buf[64];
	char value[16] = "";

	snprintf(buf, sizeof(buf), "/proc/stb/tsmux/%s%d%s", name, number, tail);
	FILE *f = fopen(buf, "r");
	if (!f)
		return false;
	if (!fgets(value, sizeof(value), f))
		value[0] = 0;
	fclose(f);
	return strncmp(value, with, strlen(with)) == 0;
}

/* Only a vtuner can go, when the program that feeds it ends. The node of its
   frontend stays as long as another program has that open; the driver answers
   ENODEV then. It is not asked about a tuner of the box, nor when it does not
   tell which ones these are. */
static bool frontendGone(int number)
{
	char buf[64];
	struct dvb_frontend_info info;

	snprintf(buf, sizeof(buf), "/dev/dvb/adapter0/frontend%d", number);
	if (access(buf, F_OK) != 0)
		return true;
	int nim = vtunerNumber(number);
	if (nim == NIM_OF_BOX || nim == NIM_UNKNOWN)
		return false;
	int fd = open(buf, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return errno == ENOENT || errno == ENODEV || errno == ENXIO;
	bool gone = ioctl(fd, FE_GET_INFO, &info) < 0 && errno == ENODEV;
	close(fd);
	return gone;
}

/* The frontend was a vtuner and has no tuner behind it now. */
static bool lostTuner(int number)
{
	if (!goneTuners.count(number))
		return false;
	int vtuner = vtunerNumber(number);
	return vtuner != NIM_OF_BOX && vtuner != NIM_UNKNOWN;
}

/* the input points to a module, or a module to a vtuner that may be this one */
static bool tiedInput(int number)
{
	bool tied = muxValueStarts("input", number, "", "CI");
	for (int i = 0; i < 4 && !tied; i++)
		tied = muxValueStarts("ci", i, "_input", "VTUNER");
	return tied;
}

/* The input of a tuner that is gone while it or a module still points to the
   other: writing to it is an oops in the hd51 driver. Both are written anew
   when a module is next used on that frontend, once a tuner is there again. */
static bool orphanedInput(int number)
{
	return goneTuners.count(number) && tiedInput(number);
}

/* the input of the tuner comes out of the module in this slot */
static bool readsModule(int number, int slot)
{
	char ci[16];

	snprintf(ci, sizeof(ci), "CI%d", slot);
	return muxValueStarts("input", number, "", ci);
}

/* the input comes out of a module in another slot than this one */
static bool otherModule(int number, int slot)
{
	return muxValueStarts("input", number, "", "CI") && !readsModule(number, slot);
}

/* Asks about the tuner that is going to be used, those the modules have and
   those whose input is tied to one. The answer may take its time, and when the
   driver is just taking a frontend away it may not come at all: this is for a
   thread that does not hold the lock. */
std::set<int> cCA::askTuners(int number)
{
	std::set<int> ask, gone;
	ask.insert(number);
	slotMutex.lock();
	for (SlotIt it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->ci_use_count > 0)
			ask.insert((*it)->source);
	}
	slotMutex.unlock();
	for (int i = 0; i < TSMUX_INPUTS_MAX; i++)
	{
		if ((ask.count(i) || tiedInput(i)) && frontendGone(i))
			gone.insert(i);
	}
	return gone;
}

/* the stream of the tuner itself, past the modules */
static bool resetInput(int number)
{
	char buf[64];

	snprintf(buf, sizeof(buf), "/proc/stb/tsmux/input%d", number);
	FILE *input = fopen(buf, "wb");
	if (!input)
		return false;
	printf("set input%d to tuner %s\n", number, getTunerLetter(number).c_str());
	fprintf(input, "%s", getTunerLetter(number).c_str());
	fclose(input);
	return true;
}

/* A module has the stream of one tuner. The input of any other tuner that
   still points to it is set back: its channels would stay dark, and a scan or
   a stream from that tuner would get the transponder of the other one. */
void cCA::releaseInputs()
{
	for (int number = 0; number < TSMUX_INPUTS_MAX; number++)
	{
		if (!muxValueStarts("input", number, "", "CI"))
			continue;
		bool used = false;
		for (SlotIt it = slot_data.begin(); it != slot_data.end() && !used; ++it)
			used = (*it)->camIsReady && (*it)->source == number && !otherModule(number, (*it)->slot);
		if (!used && !orphanedInput(number))
			resetInput(number);
	}
}

void cCA::setInputs()
{
	char choices[64];

	for (int number = 0; number < TSMUX_INPUTS; number++)
	{
		snprintf(choices, 64, "/proc/stb/tsmux/input%d_choices", number);
		if (access(choices, R_OK) < 0)
		{
			printf("no choices for input%d\n", number);
			continue;
			//break;
		}
		if (orphanedInput(number))
		{
			printf("input%d: its tuner is gone, not touched\n", number);
			continue;
		}
		if (!resetInput(number))
			printf("no input%d\n", number);
	}
	releaseInputs();
}

void cCA::setInputSource(eDVBCISlot *slot, bool ci)
{
	char buf[64];
	printf("%s set input%d to %s%d\n", FILENAME, slot->source, ci ? "ci" : "tuner", ci ? slot->slot : slot->source);
	if (orphanedInput(slot->source) || (!ci && otherModule(slot->source, slot->slot)))
		return;
	if (!ci)
	{
		resetInput(slot->source);
		return;
	}
	snprintf(buf, 64, "/proc/stb/tsmux/input%d", slot->source);
	FILE *input = fopen(buf, "wb");

	if (input > (void *)0)
	{
		switch (slot->slot)
		{
			case 0:
				fprintf(input, "CI0");
				break;
			case 1:
				fprintf(input, "CI1");
				break;
		}
		fclose(input);
	}
}
#else
std::set<int> cCA::askTuners(int)
{
	return std::set<int>();
}
#endif

/* The stream of the slot's tuner goes to its module, and that tuner gets what
   comes out of it. */
void cCA::setRoute(eDVBCISlot *slot)
{
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
	releaseInputs();
	slot->routed = false;
	if (lostTuner(slot->source))
	{
		printf("%s frontend %d has lost its tuner, ci%d not set to it\n", FILENAME, slot->source, slot->slot);
		return;
	}
	setInputSource(slot, true);
	slot->routed = readsModule(slot->source, slot->slot);
#endif
	setSource(slot);
}

cCA::cCA(int Slots)
{
	printf("%s -> %s %d\n", FILENAME, __func__, Slots);

	memset(op, 0, sizeof(op));
	zapitReady = false;
	num_slots = Slots;
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
	{
		InputLock lock(askTuners());
		setInputs();
	}
#endif

	for (int i = 0; i < Slots; i++)
	{
		/* new with (): the slot holds C++ containers that need their
		 * constructors, and every other field starts zeroed */
		eDVBCISlot *slot = new eDVBCISlot();
		slot->slot = i;
		slot->fd = -1;
		slot->connection_id = 0;
		slot->status = eStatusNone;
		slot->receivedLen = 0;
		slot->receivedData = NULL;
		slot->pClass = this;
		slot->pollConnection = false;
		slot->camIsReady = false;
		slot->hasMMIManager = false;
		slot->hasCAManager = false;
		slot->hasCCManager = false;
		slot->ccmgr_ready = false;
		slot->hasDateTime = false;
		slot->hasAppManager = false;
		slot->mmiOpened = false;

		slot->newPids = false;
		slot->multi = false;
		for (int j = 0; j < CI_MAX_MULTI; j++)
		{
			slot->SID[j] = 0;
			slot->recordUse[j] = false;
			slot->liveUse[j] = false;
		}
		slot->TP = 0;
		slot->ci_use_count = 0;
		slot->source = TUNER_A;
		slot->camask = 0;

		slot->DataLast = false;
		slot->DataRCV = false;
		slot->SidBlackListed = false;

		slot->counter = 0;
		slot->init = false;
		sprintf(slot->name, "unknown module %d", i);

		slot->private_data = NULL;

		/* of a module that was there when the program ended */
		del_ci_info(i);
		slot_data.push_back(slot);

		sprintf(slot->ci_dev, ci_path, i);
		slot->fd = open(slot->ci_dev, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (slot->fd < 0)
		{
			printf("failed to open %s ->%m", slot->ci_dev);
		}
		ioctl(slot->fd, 0);
		usleep(200000);
		/* create a thread for each slot */
		if (slot->fd >= 0)
		{
			if (pthread_create(&slot->slot_thread, 0, execute_thread, (void *)slot))
			{
				printf("pthread_create");
			}
		}
	}
}

/* What the slot knows about its module and the channels in there is over. */
void cCA::clearSlot(eDVBCISlot *slot)
{
	InputLock lock(askTuners());
	slot->camIsReady = false;
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
	last_source = (int)slot->source;
	releaseInputs();
#endif
	if (slot->hasCCManager)
		slot->ccmgrSession->ci_ccmgr_doClose(slot);
	eDVBCISession::deleteSessions(slot);
	slot->mmiSession = NULL;
	slot->hasMMIManager = false;
	slot->hasCAManager = false;
	slot->hasCCManager = false;
	slot->ccmgr_ready = false;
	slot->hasDateTime = false;
	slot->hasAppManager = false;
	slot->mmiOpened = false;
	slot->init = false;

	slot->DataLast = false;
	slot->DataRCV = false;
	slot->SidBlackListed = false;
	slot->bsids.clear();

	slot->counter = 0;
	slot->pollConnection = false;
	sprintf(slot->name, "unknown module %d", slot->slot);
	slot->cam_caids.clear();

	slot->newPids = false;
	slot->capmts.clear();
	slot->routed = false;
	slot->multi = false;
	for (int j = 0; j < CI_MAX_MULTI; j++)
	{
		slot->SID[j] = 0;
		slot->recordUse[j] = false;
		slot->liveUse[j] = false;
	}
	slot->TP = 0;
	slot->ci_use_count = 0;
	slot->source = TUNER_A;
	slot->camask = 0;

	while (slot->sendqueue.size())
	{
		free(slot->sendqueue.front().data);
		slot->sendqueue.pop_front();
	}
	/* delete ci info file */
	del_ci_info(slot->slot);
}

void cCA::ModuleReset(enum CA_SLOT_TYPE, uint32_t slot)
{
	printf("%s -> %s\n", FILENAME, __func__);

	std::list<eDVBCISlot *>::iterator it;
	bool haveFound = false;

	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		if ((*it)->slot == slot)
		{
			haveFound = true;
			break;
		}
	}
	if (haveFound)
	{
		/* FIXME: the reset tears the slot down in the caller's thread.
		 * It sets eStatusReset and waits a fixed 200 ms for the slot
		 * thread to park in slot_pollthread(), but nothing confirms that
		 * the slot thread has left the message it was handling. A CI+
		 * authentication still running then works on the session data
		 * and element buffers that ci_ccmgr_doClose() frees in
		 * clearSlot(), and on sessions whose table entries
		 * deleteSessions() clears. The teardown belongs in the slot
		 * thread: request the reset, let slot_pollthread() close the
		 * sessions between two messages, and wait for that. A handshake
		 * on the status alone does not do, ci_inserted() and
		 * ci_removed() set it as well. Until then ci_ccmgr_doClose()
		 * leaves the device key and the certificate context allocated. */
		(*it)->status = eStatusReset;
		usleep(200000);
		clearSlot(*it);

		ioctl((*it)->fd, 0);
		usleep(200000);
		(*it)->status = eStatusNone;
	}
}

void cCA::ci_inserted(eDVBCISlot *slot)
{
	printf("1. cam (%d) status changed ->cam now present\n", slot->slot);

	slotMutex.lock();
	slot->mmiSession = NULL;
	slot->hasMMIManager = false;
	slot->hasCAManager = false;
	slot->hasDateTime = false;
	slot->hasAppManager = false;
	slot->mmiOpened = false;
	slot->init = false;
	sprintf(slot->name, "unknown module %d", slot->slot);
	slot->status = eStatusWait;
	slot->connection_id = slot->slot + 1;
	slotMutex.unlock();
	/* Send a message to Neutrino cam_menu handler */
	CA_MESSAGE *pMsg = (CA_MESSAGE *) malloc(sizeof(CA_MESSAGE));
	memset(pMsg, 0, sizeof(CA_MESSAGE));
	pMsg->MsgId = CA_MESSAGE_MSG_INSERTED;
	pMsg->SlotType = CA_SLOT_TYPE_CI;
	pMsg->Slot = slot->slot;
	SendMessage(pMsg);

	slotMutex.lock();
	slot->camIsReady = true;
	slotMutex.unlock();
}

void cCA::ci_removed(eDVBCISlot *slot)
{
	printf("cam (%d) status changed ->cam now _not_ present\n", slot->slot);
	clearSlot(slot);
	slot->status = eStatusNone;
	/* Send a message to Neutrino cam_menu handler */
	CA_MESSAGE *pMsg = (CA_MESSAGE *) malloc(sizeof(CA_MESSAGE));
	memset(pMsg, 0, sizeof(CA_MESSAGE));
	pMsg->MsgId = CA_MESSAGE_MSG_REMOVED;
	pMsg->SlotType = CA_SLOT_TYPE_CI;
	pMsg->Slot = slot->slot;
	SendMessage(pMsg);
	usleep(100000);
}

void cCA::slot_pollthread(void *c)
{
	unsigned char data[1024 * 4];
	eDVBCISlot *slot = (eDVBCISlot *) c;
	bool wait = false;

#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
	//prevert zapit fail on booting with CI
	if (!zapitReady)
	{
		printf("[CA] Slot%d: Waiting for zapit\n", slot->slot);
		const int waiting = 3 * 1000000; // wait for 3 seconds
		const int maxwait = waiting * 6;
		int timeout = 0;

		while (!zapitReady)
		{
			usleep(waiting);
			if (timeout >= maxwait)
				zapitReady = true;
			else
				timeout += waiting;
		}
		printf("[CA] Slot%d: %s\n", slot->slot, timeout >= maxwait ? "waiting timeout!" : "zapit is ready");
	}
	printf("[CA] Slot%d: start pollthread\n", slot->slot);
#endif
	while (1)
	{
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE /* Armbox/Mipsbox */

		int len = 1024 * 4;
		eData status;

		switch (slot->status)
		{
			case eStatusReset:
				while (slot->status == eStatusReset)
				{
					usleep(1000);
				}
				break;
			case eStatusNone:
			{
				status = waitData(slot->fd, data, &len);
				if (status == eDataReady)
				{
					if (!slot->camIsReady)
					{
#if y_debug
// test was kommt
						if (len)
						{
							printf("1. received : > ");
							for (int i = 0; i < len; i++)
								printf("%02x ", data[i]);
							printf("\n");
						}
#endif
						ci_inserted(slot);
						//setInputSource(slot, true);
						goto FROM_FIRST;
					}
				}
				/* slow down the loop, if no CI cam present */
//				printf("***sleep\n");
				sleep(1);
				} /* case statusnone */
			break;
			case eStatusWait:
			{
				status = waitData(slot->fd, data, &len);
FROM_FIRST:
				if (status == eDataReady)
				{
					wait = false;
					slot->pollConnection = false;
					if (len)
					{
						eDVBCISession::receiveData(slot, data, len);
						eDVBCISession::pollAll();
					}
				} /*if data ready */
				else if (status == eDataWrite)
				{
					wait = true;
					/* only writing any data here while status = eDataWrite */
					queueData qe(NULL, 0);
					slotMutex.lock();
					if (!slot->sendqueue.empty())
					{
						qe = slot->sendqueue.front();
						slot->sendqueue.pop_front();
					}
					slotMutex.unlock();
					if (qe.data)
					{
						int res = write(slot->fd, qe.data, qe.len);
						bool sent = res >= 0 && (unsigned int)res == qe.len;
						if (!sent)
							printf("r = %d, %m\n", res);
						SlotLock lock(slotMutex);
						/* next time then, unless the module is being reset */
						if (!sent && slot->status == eStatusWait)
							slot->sendqueue.push_front(qe);
						else
							free(qe.data);
					}
				}
				else if (status == eDataStatusChanged)
				{
					if (slot->camIsReady)
					{
						ci_removed(slot);
					}
				}
			}
			break;
			default:
				printf("unknown state %d\n", slot->status);
				break;
		} /* switch(slot->status) */

		slotMutex.lock();
		int last = !slot->init && slot->camIsReady ? last_source : -1;
		slotMutex.unlock();
		if (last > -1)
		{
			InputLock lock(askTuners(last));
			/* unless the thread of the other slot was faster */
			if (slot->camIsReady && last_source == last)
			{
				slot->source = (u8)last_source;
				if (!otherModule(slot->source, slot->slot))
					setRoute(slot);
				else
					releaseInputs();
				last_source = -1;
			}
		}
#endif
		slotMutex.lock();
		bool ready = slot->hasCAManager && slot->hasAppManager && !slot->init;
		if (ready)
		{
			slot->init = true;

			slot->cam_caids = slot->camgrSession->getCAIDs();

			printf("Anzahl Caids: %d Slot: %d > ", slot->cam_caids.size(), slot->slot);
			for (unsigned int i = 0; i < slot->cam_caids.size(); i++)
			{
				printf("%04x ", slot->cam_caids[i]);

			}
			printf("\n");

			/* write ci info file */
			write_ci_info(slot->slot, slot->cam_caids);
		}
		slotMutex.unlock();
		if (ready)
		{
			/* Send a message to Neutrino cam_menu handler */
			CA_MESSAGE *pMsg = (CA_MESSAGE *) malloc(sizeof(CA_MESSAGE));
			memset(pMsg, 0, sizeof(CA_MESSAGE));
			pMsg->MsgId = CA_MESSAGE_MSG_INIT_OK;
			pMsg->SlotType = CA_SLOT_TYPE_CI;
			pMsg->Slot = slot->slot;
			SendMessage(pMsg);
			/* resend a capmt if we have one. this is not very proper but I cant any mechanism in
			neutrino currently. so if a cam is inserted a pmt is not resend */
			/* not necessary: the arrived capmt will be automaticly send */
			//SendCaPMT(slot);
		}
		slotMutex.lock();
		bool pending = slot->hasCAManager && slot->hasAppManager && !slot->capmts.empty();
		slotMutex.unlock();
		if (pending)
		{
			InputLock lock(askTuners());
			if (!slot->capmts.empty())
			{
				SendCaPMT(slot);
				slot->firstCapmt = false;
				if (slot->ccmgr_ready && slot->hasCCManager && slot->scrambled && !slot->SidBlackListed)
					slot->ccmgrSession->resendKey(slot);
			}
		}
		/* slow down for hd51 to avoid high cpu load */
		if (wait && slot->init && !slot->mmiOpened)
			usleep(300000);
	}
}

bool cCA::SendCaPMT(eDVBCISlot *slot)
{
	printf("%s -> %s\n", FILENAME, __func__);
	if (slot->fd >= 0)
		setRoute(slot);
	for (; !slot->capmts.empty(); slot->capmts.pop_front())
	{
		if (slot->fd < 0 || !slot->camIsReady || !slot->hasCAManager)
			continue;
		const std::vector<unsigned char> &capmt = slot->capmts.front();
		printf("buffered capmt(%d): > \n", (int)capmt.size());
#if y_debug
		for (unsigned int i = 0; i < capmt.size(); i++)
			printf("%02X ", capmt[i]);
		printf("\n");
#endif
#if HAVE_ARM_HARDWARE || HAVE_MIPS_HARDWARE
		extractPids(slot, capmt);
#endif
		slot->camgrSession->sendSPDU(0x90, 0, 0, &capmt[0], capmt.size());
	}
	return true;
}

bool cCA::Init(void)
{
	printf("%s -> %s\n", FILENAME, __func__);
	return true;
}

bool cCA::SendDateTime(void)
{
	printf("%s -> %s\n", FILENAME, __func__);
	return false;
}

bool cCA::Start(void)
{
	printf("%s -> %s\n", FILENAME, __func__);
	return true;
}

void cCA::Stop(void)
{
	printf("%s -> %s\n", FILENAME, __func__);
}

void cCA::Ready(bool p)
{
	printf("%s -> %s param:%d\n", FILENAME, __func__, (int)p);
}

void cCA::SetInitMask(enum CA_INIT_MASK p)
{
	printf("%s -> %s param:%d\n", FILENAME, __func__, (int)p);
}

SlotIt cCA::GetSlot(unsigned int slot)
{
	std::list<eDVBCISlot *>::iterator it;
	for (it = slot_data.begin(); it != slot_data.end(); ++it)
		if ((*it)->slot == slot && (*it)->init)
			return it;
	return it;
}

bool cCA::SendNullPMT(eDVBCISlot *slot)
{
	printf("%s > %s >**\n", FILENAME, __func__);
	if ((slot->fd >= 0) && (slot->camIsReady) && (slot->hasCAManager))
	{
		slot->camgrSession->sendSPDU(0x90, 0, 0, NullPMT, 50);
	}
	return true;
}

bool cCA::CheckCerts(void)
{
	if (!CertChecked)
	{
		if (access(ROOT_CERT, F_OK) == 0 && access(DEVICE_CERT, F_OK) == 0 && access(CUSTOMER_CERT, F_OK) == 0)
			Cert_OK = true;
		CertChecked = true;
	}
	return Cert_OK;
}

bool cCA::checkChannelID(u64 chanID)
{
	std::list<eDVBCISlot *>::iterator it;
	u16 SID = (u16)(chanID & 0xFFFF);
	u64 TP = chanID >> 16;
	for (it = slot_data.begin(); it != slot_data.end(); ++it)
	{
		for (int j = 0; j < CI_MAX_MULTI; j++)
		{
			if ((*it)->TP == TP && (*it)->SID[j] == SID && !(*it)->SidBlackListed && (*it)->scrambled)
				return true;
		}
	}
	return false;
}

void cCA::setCheckLiveSlot(int check)
{
	if (check)
		checkLiveSlot = true;
	else
		checkLiveSlot = false;
}

void cCA::SetTSClock(u32 Speed, int slot)
{
	/* TODO:
	 * For now using the coolstream values from neutrino cam_menu
	 * where 6 ( == 6000000 Hz ) means : 'normal'
	 * and other values mean : 'high'
	 * also only ci0 will be changed
	 * for more than one ci slot code must be changed in neutrino cam_menu
	 * and in zapit where ci_clock is set during start.
	 * and here too.
	 * On the other hand: or ci_clock will be set here for all ci slots ????
	 */
	char buf[64];
	snprintf(buf, 64, "/proc/stb/tsmux/ci%d_tsclk", slot);
	FILE *ci = fopen(buf, "wb");
	printf("%s -> %s for Slot%d to: %s\n", FILENAME, __func__, slot, Speed > 9 * 1000000 ? "extra_high" : Speed > 6 * 1000000 ? "high" : "normal");
	if (ci)
	{
		if (Speed > 9 * 1000000)
			fprintf(ci, "extra_high");
		else if (Speed > 6 * 1000000)
			fprintf(ci, "high");
		else
			fprintf(ci, "normal");
		fclose(ci);
	}
}

#if BOXMODEL_VUPLUS_ALL
void cCA::SetCIDelay(int Delay)
{
	char buf[64];
	snprintf(buf, 64, "/proc/stb/tsmux/rmx_delay");
	FILE *ci = fopen(buf, "wb");
	printf("%s -> %s for all Slots to: %i\n", FILENAME, __func__, Delay);
	if (ci)
	{
		fprintf(ci, "%i", Delay);
		fclose(ci);
	}
}

void cCA::SetCIRelevantPidsRouting(int RPR, int slot)
{
	char buf[64];
	snprintf(buf, 64, "/proc/stb/tsmux/ci%d_relevant_pids_routing", slot);
	FILE *ci = fopen(buf, "wb");
	printf("%s -> %s for Slot%d to: %i\n", FILENAME, __func__, slot, RPR);
	if (ci)
	{
		fprintf(ci, "%s", RPR == 1 ? "yes" : "no");
		fclose(ci);
	}
}
#endif

void cCA::SetCIOperator(int ciop, int slot)
{
	op[slot] = ciop;
}
