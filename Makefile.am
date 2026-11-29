ACLOCAL_AMFLAGS = -I m4

lib_LTLIBRARIES = libstb-hal.la
libstb_hal_la_SOURCES =

# On a coolstream the hardware is libcoolstream, which the frontend links
# itself; libstb-hal brings only what libcoolstream lacks.
if BOXTYPE_COOLSTREAM
SUBDIRS = libcoolstream
libstb_hal_la_LIBADD = \
	libcoolstream/libcoolstream-hal.la
else
SUBDIRS = common tools

libstb_hal_la_LIBADD = \
	common/libcommon.la
endif

#bin_PROGRAMS = libstb-hal-test
#libstb_hal_test_SOURCES = libtest.cpp
#libstb_hal_test_LDADD = libstb-hal.la

# there has to be a better way to do this...
if BOXTYPE_GENERIC
if BOXMODEL_RASPI
SUBDIRS += libraspi
libstb_hal_la_LIBADD += \
	libraspi/libraspi.la
else
SUBDIRS += libgeneric-pc
libstb_hal_la_LIBADD += \
	libgeneric-pc/libgeneric.la
endif
endif

if BOXTYPE_ARMBOX
if BOXMODEL_HD60
SUBDIRS += libarmbox
libstb_hal_la_LIBADD += \
	libarmbox/libarmbox.la
else
if BOXMODEL_MULTIBOX
SUBDIRS += libarmbox
libstb_hal_la_LIBADD += \
	libarmbox/libarmbox.la
else
if BOXMODEL_MULTIBOXSE
SUBDIRS += libarmbox
libstb_hal_la_LIBADD += \
	libarmbox/libarmbox.la
else
if BOXMODEL_OSMINI4K
SUBDIRS += libarmbox
libstb_hal_la_LIBADD += \
	libarmbox/libarmbox.la
else
if BOXMODEL_OSMIO4K
SUBDIRS += libarmbox
libstb_hal_la_LIBADD += \
	libarmbox/libarmbox.la
else
if BOXMODEL_OSMIO4KPLUS
SUBDIRS += libarmbox
libstb_hal_la_LIBADD += \
	libarmbox/libarmbox.la
else
#libstb_hal_test_LDADD += -lasound
SUBDIRS += libarmbox libdvbci
libstb_hal_la_LIBADD += \
	libarmbox/libarmbox.la \
	libdvbci/libdvbci.la
endif
endif
endif
endif
endif
endif
SUBDIRS += libeplayer3
libstb_hal_la_LIBADD += \
	libeplayer3/libeplayer3.la
endif

if BOXTYPE_MIPSBOX
SUBDIRS += libmipsbox libdvbci
libstb_hal_la_LIBADD += \
	libmipsbox/libmipsbox.la \
	libdvbci/libdvbci.la

SUBDIRS += libeplayer3
libstb_hal_la_LIBADD += \
	libeplayer3/libeplayer3.la
endif
