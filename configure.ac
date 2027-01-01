# explicit defines for calendar version
define(ver_major, 2027)
define(ver_minor, 01)
# ver_micro counts commits since last tag. Set tag with 'git tag NI-YYYY.MM <commit>'
define(ver_micro, m4_esyscmd([
	GITTAG=$(git tag -l "NI-*" --sort=version:refname | tail -n1);
	GITREV=$(git rev-list $GITTAG..HEAD --count);
	printf "$GITREV"
]))

# sync with current git
define(ver_git, m4_esyscmd([
	GITBRANCH=$(git rev-parse --abbrev-ref HEAD);
	GITDESCRIBE=$(git describe --always --tags --dirty);
	printf "$GITDESCRIBE $GITBRANCH"
]))

AC_PACKAGE_NAME, PACKAGE_NAME_LIBSTB_HAL
AC_INIT([NI-libstb-hal],[ver_major.ver_minor.ver_micro],[https://www.neutrino-images.de])
AM_INIT_AUTOMAKE([foreign])
AC_CONFIG_HEADERS([libstb-hal-config.h:config.h.in])
m4_ifdef([AM_SILENT_RULES], [AM_SILENT_RULES])
AC_GNU_SOURCE

AC_DEFINE(PACKAGE_VERSION_MAJOR, ver_major, [Major version number])
# handle PACKAGE_VERSION_MINOR as string because of possible leading zero
AC_DEFINE(PACKAGE_VERSION_MINOR, "ver_minor", [Minor version number])
AC_DEFINE(PACKAGE_VERSION_MICRO, ver_micro, [Micro version number])
AC_DEFINE(PACKAGE_VERSION_GIT, "ver_git", [internal vcs version info])

TUXBOX_APPS
TUXBOX_BOXTYPE

AC_PROG_CC
AC_PROG_CXX
PKG_PROG_PKG_CONFIG
## both disabled => libtool still defaults to static
##                  at least the libtool I tested with ;-)
## --enable-shared => build only shared
## --enable-shared --enable-static => build both
AC_DISABLE_SHARED
AC_DISABLE_STATIC
AC_SYS_LARGEFILE
LT_INIT

AC_ARG_ENABLE(clutter,
	AS_HELP_STRING(--enable-clutter, use clutter instead of OpenGL),
	,[enable_clutter=no])

AM_CONDITIONAL(USE_CLUTTER,test "$enable_clutter" = "yes")
AM_CONDITIONAL(USE_OPENGL,test "$enable_clutter" = "no")
if test "$enable_clutter" = "yes"; then
	AC_DEFINE(USE_CLUTTER,1,[use clutter instead of opengl])
else
	AC_DEFINE(USE_OPENGL,1,[use opengl instead of clutter])
fi

AC_ARG_ENABLE(gstreamer,
	AS_HELP_STRING(--enable-gstreamer, use gstreamer 1.0 playback),
	,[enable_gstreamer=no])

AM_CONDITIONAL(ENABLE_GSTREAMER, test "$enable_gstreamer" = "yes")
if test "$enable_gstreamer" = "yes"; then
	AC_DEFINE(ENABLE_GSTREAMER, 1, [use gstreamer 1.0 playback])
	PKG_CHECK_MODULES([GSTREAMER], [gstreamer-1.0])
	PKG_CHECK_MODULES([GSTREAMER_AUDIO], [gstreamer-audio-1.0])
	PKG_CHECK_MODULES([GSTREAMER_VIDEO], [gstreamer-video-1.0])
	PKG_CHECK_MODULES([GSTREAMER_TAG], [gstreamer-tag-1.0])
	PKG_CHECK_MODULES([GSTREAMER_PBUTILS], [gstreamer-pbutils-1.0])
	PKG_CHECK_MODULES([GSTREAMER_MPEGTS], [gstreamer-mpegts-1.0])
fi

if test x$BOXTYPE = xgeneric -a x$BOXMODEL != xraspi; then
	if test x"$enable_clutter" = xyes; then
		PKG_CHECK_MODULES([CLUTTER], [clutter-1.0])
	fi
	PKG_CHECK_MODULES([AVFORMAT], [libavformat >= 53.21.1])
	PKG_CHECK_MODULES([AVCODEC], [libavcodec >= 54.28.0])
	# don't know which version is exactly needed here...
	PKG_CHECK_MODULES([AVUTIL], [libavutil])
	PKG_CHECK_MODULES([SWSCALE], [libswscale])
	PKG_CHECK_MODULES([SWRESAMPLE], [libswresample])
fi

if test x$BOXTYPE = xarmbox; then
	PKG_CHECK_MODULES([ALSA], [alsa],
		[AC_DEFINE(HAVE_ALSA, 1, [play audio clips through ALSA where /dev/dsp is missing])],
		[AC_MSG_WARN([ALSA not found, audio clips need a kernel with /dev/dsp])])
fi

AC_ARG_ENABLE(flv2mpeg4,
	AS_HELP_STRING(--enable-flv2mpeg4, use flv2mpeg4 libeplayer3),
	,[enable_flv2mpeg4=no])

AM_CONDITIONAL(ENABLE_FLV2MPEG4, test "$enable_flv2mpeg4" = "yes")
if test "$enable_flv2mpeg4" = "yes"; then
	AC_DEFINE(ENABLE_FLV2MPEG4, 1, [use flv2mpeg4 libeplayer3])
fi

AC_CONFIG_FILES([
Makefile
common/Makefile
libmipsbox/Makefile
libarmbox/Makefile
libcoolstream/Makefile
libdvbci/Makefile
libeplayer3/Makefile
libgeneric-pc/Makefile
libraspi/Makefile
tools/Makefile
])

AC_OUTPUT
