noinst_LTLIBRARIES = libcoolstream-hal.la

# The rest of the hardware is libcoolstream itself, which the frontend links
# beside this library. Its headers are in hd1/ and hd2/, see README.md for
# their licence.
AM_CPPFLAGS = \
	-I$(srcdir)/$(BOXMODEL) \
	-I$(top_srcdir)/include

AM_CXXFLAGS = -fno-rtti -fno-exceptions -fno-strict-aliasing

libcoolstream_hal_la_SOURCES = \
	hardware_caps.cpp
