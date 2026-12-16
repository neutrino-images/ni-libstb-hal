#if HAVE_CST_HARDWARE
#if BOXMODEL_CST_HD1
#include "../libcoolstream/hd1/ca_cs.h"
#else
#include "../libcoolstream/hd2/ca_cs.h"
#endif
#elif HAVE_MIPS_HARDWARE \
 || (HAVE_ARM_HARDWARE \
     && !BOXMODEL_HD60 \
     && !BOXMODEL_MULTIBOX \
     && !BOXMODEL_MULTIBOXSE \
     && !BOXMODEL_OSMINI4K \
     && !BOXMODEL_OSMIO4K \
     && !BOXMODEL_OSMIO4KPLUS \
    )
#include "ca_ci.h"
#else
#include "ca.h"
#endif
