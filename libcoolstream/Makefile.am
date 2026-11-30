noinst_LTLIBRARIES = libcoolstream-hal.la

# The rest of the hardware is libcoolstream itself, which the frontend links
# beside this library. Its headers are in hd1/ and hd2/, see README.md for
# their licence.

# The series by its conditional, not by $(BOXMODEL): the buildsystem's
# nightly runs make with BOXMODEL=nevis or apollo on its command line,
# which would override hd1 or hd2 here. A BOXSERIES given there is hd1 or
# hd2 as here.
if BOXMODEL_CST_HD1
BOXSERIES = hd1
else
BOXSERIES = hd2
endif

AM_CPPFLAGS = \
	-I$(srcdir)/$(BOXSERIES) \
	-I$(top_srcdir)/include

AM_CXXFLAGS = -fno-rtti -fno-exceptions -fno-strict-aliasing

libcoolstream_hal_la_SOURCES = \
	hardware_caps.cpp
