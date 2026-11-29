#include <config.h>
#if HAVE_CST_HARDWARE
#if BOXMODEL_CST_HD1
#include "../libcoolstream/hd1/record_cs.h"
#else
#include "../libcoolstream/hd2/record_cs.h"
#endif
#elif HAVE_ARM_HARDWARE
#include "../libarmbox/record_lib.h"
#elif HAVE_MIPS_HARDWARE
#include "../libmipsbox/record_lib.h"
#elif HAVE_GENERIC_HARDWARE
#if BOXMODEL_RASPI
#include "../libraspi/record_lib.h"
#else
#include "../libgeneric-pc/record_lib.h"
#endif
#else
#error no valid hardware defined
#endif
