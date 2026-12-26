#ifndef __DESCR_H_
#define __DESCR_H_

int descrambler_init(void);
void descrambler_deinit(void);
bool descrambler_open(void);
void descrambler_close(void);
int descrambler_set_key(int index, int parity, unsigned char *data);
/* we don't use this for sh4 ci cam ! */
int descrambler_set_pid(int index, int enable, int pid);

/* boxes with a CI+ device per slot (hd61), see descrambler.cpp */
bool descrambler_slot_open(int slot);
int descrambler_slot_set_key(int slot, int program, int parity, const unsigned char *data);
int descrambler_slot_clear_key(int slot, int program);

#endif
