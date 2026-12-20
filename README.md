# SolarOS StreamRec

StreamRec is a text-only streaming radio recorder for SolarOS, tailored to the Waveshare ESP32-S3-RLCD-4.2B (`solar_term` target).

It copies network audio streams directly to a FAT32 SD card. It does not decode audio, open an audio output device, or play recordings.

The native application, SolarOS integration patch, and host-side tests are in [`solaros-streamrec/`](solaros-streamrec/). See the [installation and usage guide](solaros-streamrec/README.solaros.md) for details.
