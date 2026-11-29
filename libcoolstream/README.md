# libcoolstream headers

The headers in `hd1/` and `hd2/` are the public headers of libcoolstream,
the closed source hardware library of the CoolStream boxes.

## Licence

**These headers are not covered by the GPL of libstb-hal.** They are
copyright CoolStream International Ltd., as most of them say in their
heading:

- `audio_cs.h`, `cs_api.h`, `cs_types.h`, `dmx_cs.h`, `mmi.h`,
  `playback_cs.h`, `pwrmngr.h`, `record_cs.h`, `video_cs.h`:
  (C) 2008/2010 CoolStream International
- `ca_cs.h`: (C) 2010 CoolStream International Ltd.
- `control.h`: Copyright (c) 2009 CoolStream International Ltd. All rights reserved.
- `cs_frontpanel.h`, `cs_ir_generic.h`, `cs_vfd.h`, `nevis_ir.h`:
  (C) 2008-2012 Coolstream International Limited
- `tsrouter.h`: (C) 2010 CoolStream International (heading in `hd1/` only)
- `cnxtfb.h`, `helpers_cs.h`: no heading; they come with libcoolstream as
  the others do and are treated the same.

They are here so that a frontend can be built against libcoolstream, as
they were before in neutrino's `lib/hardware/coolstream`. Nothing in `hd1/`
and `hd2/` may be taken to be under the GPL, and the COPYING of
libstb-hal does not apply to it.

## libstb-hal's names

A frontend includes libstb-hal's headers by libstb-hal's names on every
box: `audio_hal.h`, `ca_hal.h`, `dmx_hal.h`, `playback_hal.h`,
`record_hal.h`, `video_hal.h`. On a coolstream libstb-hal's own headers of
these names include libcoolstream's header for the series, as they include
libarmbox's or libmipsbox's on the other boxes.

A coolstream build puts the directories into the include path in this
order:

    -I libcoolstream/<hd1|hd2> -I include

so libcoolstream's headers come first, where they include each other and
where the frontend includes them by their own names (`cs_api.h`, ...);
libstb-hal has headers of some of these names for the other boxes.

## What is GPL

Everything else of the coolstream support in libstb-hal is GPL as the rest
of it: `hardware_caps.cpp` and the build files in this directory, beside
`hd1/` and `hd2/`.
