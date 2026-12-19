dec406 - Windows 10/11, 64-bit

  dec406_scan.exe  live FGB/SGB scanner for an RTL-SDR dongle, optional --json output
  dec406_iq.exe    offline SGB decoder for IQ files
  dec406_hex.exe   decodes a 1G or 2G frame given in hexadecimal
  json_events.schema.json  schema of the --json events

Once per dongle: install the WinUSB driver with Zadig (https://zadig.akeo.ie),
choosing "Bulk-In, Interface (Interface 0)", as for other SDR programs.

Live scan of the whole 406 MHz band, automatic gain, in a terminal opened in
this folder (Ctrl-C stops it):
  dec406_scan 406.0M 406.1M

Differences with Linux: no alert mails from dec406_scan itself. A program that
reads its JSON events sends them (--alert-delivery json), as graywolf does.

librtlsdr.dll (Osmocom rtl-sdr, GPL-2.0-or-later, https://gitea.osmocom.org/sdr/rtl-sdr)
and libusb-1.0.dll (LGPL-2.1, https://libusb.info) come from the MSYS2 packages
rtl-sdr 2.0.2 and libusb 1.0.30; their sources are at https://packages.msys2.org.
