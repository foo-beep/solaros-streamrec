# StreamRec for SolarOS

StreamRec is a text-only streaming radio recorder for SolarOS. It is intended for the Waveshare ESP32-S3-RLCD-4.2B, which SolarOS calls the `solar_term` target.

It copies a network audio stream directly to the SD card. It does not decode audio, open an audio output device, monitor a microphone, or play recorded files.

## Install

Apply the patch from a SolarOS checkout, then build the `solar_term` firmware:

```sh
cd /path/to/solar_os
git apply /path/to/dopewarsCYD/solaros-streamrec/solaros-integration.patch
pio run -e solar_term
```

The patch adds the optional `app.streamrec` package and enables it in the `full` flavor. A custom flavor can enable the `streamrec` group instead. The app requires Wi-Fi and a mounted FAT32 SD card; it never falls back to internal flash for recordings.

The source files are also kept under `src/apps/` for reference. The patch is the authoritative installation route because it also registers the app and its package dependencies.

## Use

Start with a direct stream URL:

```text
streamrec --tui https://example.org/radio.mp3
```

Or start without a URL and enter one in the text editor:

```text
streamrec --tui
```

A URL supplied on the command line starts recording immediately. Without one, the URL editor opens first.

| Key | Action |
| --- | --- |
| R or Enter | Start recording, or stop the active recording |
| S or Space | Stop and finalize the current file |
| U | Edit the stream URL while stopped |
| Q, Escape, or app-exit | Stop and close StreamRec |

Files are written under `/sdcard/streamrec/`. Names begin with `radio-` and include a local timestamp when the RTC is available. The active file has a `.part` suffix and is renamed after the stream ends or recording is stopped. If the network fails after audio has been received, the partial recording is kept and reported. If no audio arrives, the partial file is removed.

The Content-Type header selects `.mp3`, `.aac`, `.ogg`, `.m4a`, or a generic `.audio` suffix. MP3, AAC, Ogg, and other audio payloads are copied without transcoding. Icecast `icy-metaint` metadata is removed, including metadata split across network reads.

## Resource budget

The design deliberately avoids the buffers used by a playback-oriented web radio:

- 12 KiB internal worker stack
- 1 KiB HTTP receive buffer
- 256-byte HTTP transmit buffer
- Small fixed-size path and UI state, allocated in PSRAM on this board
- No MP3 decoder, PCM conversion buffer, jitter buffer, spectrum analyzer, or audio stream

SolarOS HTTP/TLS services have their own allocations. The SD card must be FAT32, as required by the board's SolarOS storage profile.

## Checks

Run the host-side Icecast metadata tests:

```sh
cd solaros-streamrec
cc -std=c11 -Wall -Wextra -Werror -Isrc/apps \
  tests/test_icy.c src/apps/solar_os_streamrec_icy.c \
  -o /tmp/streamrec-test-icy
/tmp/streamrec-test-icy
```

Validate the installation patch against a clean SolarOS checkout:

```sh
git -C /path/to/solar_os apply --check \
  /path/to/dopewarsCYD/solaros-streamrec/solaros-integration.patch
```

Hardware recording and firmware compilation require the SolarOS ESP-IDF toolchain and the Waveshare board; they are not performed by the host-side test.
