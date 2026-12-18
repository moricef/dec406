dec406 - Linux binaries

  dec406_scan    live FGB/SGB scanner (receivers listed at the end of the
                 build line below), optional --json output
  dec406_iq      offline SGB decoder for IQ files
  dec406_fgb_iq  offline FGB decoder for IQ files
  dec406_hex     decodes a 1G or 2G frame given in hexadecimal
  json_events.schema.json  schema of the --json events

Built without CPU-specific instructions: they run on any CPU of this
architecture with a glibc at least as recent as the build system's.
Run-time libraries (Debian, Ubuntu, Raspberry Pi OS package names):
  dec406_scan    librtlsdr0, and libairspy0 / libiio0 / libhackrf0 for the
                 receivers it was built with (see "receivers" below)
  dec406_fgb_iq  libfftw3-single3
  dec406_iq and dec406_hex need only the C library.

Live scan of the whole 406 MHz band, automatic gain:
  ./dec406_scan 406.0M 406.1M
