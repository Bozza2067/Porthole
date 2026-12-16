Do you have a game console but no TV to play it on? Does switching between display sources on your monitor make your irrationally angry? Do you want to stream GTA 6 to your friends in Discord without having to fuck with OBS?

Introducing:
# Porthole

A small, low-latency viewer for a cheap USB HDMI capture dongle. (Such as [this one](https://www.amazon.com.au/dp/B0BGMYPBF4?ref=ppx_yo2ov_dt_b_fed_asin_title)) It shows the
dongle's video in a window or fullscreen and plays the dongle's audio. You can
play a console (an Xbox Series S here) on the PC and share the "Porthole"
window, with its sound, to Discord or record it in OBS.

It is one native C program, about 1,100 lines, built on SDL3. It does not use
ffmpeg, GStreamer or OBS.

Status: works on Linux (tested on CachyOS/Arch, KDE Plasma on Wayland,
PipeWire 1.6, SDL 3.4).

---

## The hardware: what the dongle actually does

All of these were measured on the dongle used here, not taken from the box.

| Fact | Detail |
|---|---|
| Chip | **MacroSilicon MS2109**, USB ID `534d:2109`, USB 2.0. It was sold as an "MS2130", but it isn't one. |
| Video | Motion-JPEG (MJPEG) only, at usable frame rates. YUYV exists but runs at 5 to 10 fps. |
| **720p60** | A genuine 60 fps, about 100 KB per frame. |
| **1080p30** | A genuine 30 fps, about 200 KB per frame. Sharper picture. |
| Audio | 16-bit, 48 kHz, stereo, as a USB Audio interface on the same device. |
| Audio quirk | The chip's descriptors claim **96 kHz mono**, but it really sends **48 kHz stereo**. The Linux kernel has had a workaround since 2020 (see [Sources](#sources)), so Linux sees correct 48 kHz stereo. Other operating systems may not. |
| Channel order | Left and right arrive swapped. `audio_session()` swaps each sample pair back before playback. |
| Audio fault | Sometimes the dongle keeps streaming but every audio sample is exactly zero. Video is unaffected. Unplugging the dongle and plugging it back in fixes it. The cause is unknown. |
| Exclusive use | Only one program at a time can open the video. Only one program at a time can open the audio hardware directly. |

---

## Using it

```
porthole [options]
  --mode 720p60|1080p30   starting mode (default: last used, or 1080p30)
  --windowed              start in a window
  --fullscreen            start fullscreen
  --device PATH           video device (default: auto-detect)
  --audio DEVICE          ALSA device, e.g. hw:3,0 (default: auto-detect)
  --stats                 print statistics every second
  --seconds N             quit after N seconds (for testing)
```

### Menu bar and keys

The menu bar is drawn inside the window, not by the desktop.

- **In a window:** it is shown above the picture by default, so it never covers it.
- **In fullscreen:** it is hidden by default.
- **Alt:** a quick tap shows or hides it. The choice is remembered separately for
  windowed and fullscreen.

| Menu | Item | Key |
|---|---|---|
| View | Fullscreen | F / F11 / double-click |
| View | Start in fullscreen | |
| View | Show menu bar | Alt (tap) |
| View | Show statistics | I |
| View | Quit | Ctrl+Q |
| Video | 720p, 60 fps (smoother) / 1080p, 30 fps (sharper) | Tab switches |
| Audio | Mute | M |
| Audio | Volume slider, 0 to 150% (drag, or mouse wheel over it) | Up / Down (5% steps) |
| | Close an open menu, otherwise leave fullscreen | Esc |

Other behaviour:

- **Short messages:** volume, mute and mode changes show a message for 1.5 s.
- **Cursor:** it hides after 2 s without mouse movement, unless a menu is open.
- **Screensaver:** it is disabled while the app runs, because controller input
  doesn't reach the PC.

### Settings

Settings are saved in `~/.local/share/porthole/settings.ini`, the path SDL's
`SDL_GetPrefPath` gives for the app. The file is plain `key=value`:
`mode`, `volume` (a percentage), `start_fullscreen`, `statistics`,
`bar_windowed`, `bar_fullscreen`.

- **When it's saved:** each time a setting changes. Volume is saved when you let
  go of the slider.
- **Not saved:** mute, so the app never starts silent by accident.
- **Old names:** the app used to be called "HDMI View" and before that "Xbox
  View". If the new file doesn't exist, it reads
  `~/.local/share/hdmi-view/settings.ini`, then
  `~/.local/share/xbox-view/settings.ini`.

### On-screen messages

| Message | Meaning |
|---|---|
| `Capture dongle not found - plug it in` | No `/dev/v4l/by-id/usb-MACROSILICON*-video-index0` device. Retried every 0.5 s. |
| `Capture device is in use by another program` | Another program, such as OBS or a browser, has the video open. Retried. |
| `No video signal - is the HDMI source on?` | No good frame for 1.5 s. After 5 s the device is closed and reopened. |
| `No game audio: another program is using the dongle's audio` | The ALSA device is busy. Retried. |
| `No game audio: dongle not found` | No audio card with USB vendor ID `534d:` or `345f:`. |
| `No game audio: the dongle stopped sending sound, retrying...` | No samples for 2 s, so the device is reopened. |

Note: the "all samples are zero" fault does **not** trigger a message. The
dongle is still sending data, and that data is silence.

### Statistics overlay (I or `--stats`)

```
1280x720 in 60.0 shown 60.0 fps | latency 18.3 ms (max 22.0, to decoded 18.1) |
bad 1 drop 0 | audio 30.0 ms +21 ppm under 1 over 0
```

- **in / shown:** frames decoded and frames presented per second.
- **latency:** the kernel's timestamp for the start of the frame, then the moment
  `SDL_RenderPresent` returns. "To decoded" stops when decoding finishes. This
  doesn't include delay inside the dongle or the monitor.
- **bad:** stub, errored or undecodable buffers. **drop:** good frames skipped
  because a newer one had already arrived.
- **audio:** the smoothed amount of audio queued for playback, the current speed
  correction in parts per million (ppm), and how many times the queue ran
  empty (`under`) or too full (`over`).

Typical results on this machine:

| Mode | Latency | Audio queue |
|---|---|---|
| 720p60 | about 18 ms | settles at 30 ms with no dropouts |
| 1080p30 | about 37 ms | settles at 30 ms with no dropouts |

CPU use is about 13% of one core.

---

## How it works

```
                   capture thread                     main thread
/dev/v4l/...  ──► V4L2 mmap (4 buffers) ──► libturbojpeg ──► 3-buffer swap ──► SDL texture ──► vsync present
                   newest frame wins         MJPEG→BGRX      (mutex)            (XRGB8888)

                   audio thread                                SDL audio stream
hw:N,0 (ALSA) ──► snd_pcm_readi, 5 ms ──► feed_audio() ──► drift-corrected queue ──► PipeWire ──► speakers
                   periods                 underrun/overrun      (target 30 ms)       stream "Porthole"
```

### Video (`capture_thread`, `capture_session` in main.c)

1. **Finding the device.** It looks for
   `/dev/v4l/by-id/usb-MACROSILICON*-video-index0`. `--device` overrides this.
2. **Setting it up.** It requests MJPEG at the mode's size, sets the frame rate
   with `VIDIOC_S_PARM`, and maps 4 buffers into memory with `VIDIOC_REQBUFS`.
3. **Waiting for frames.** It waits with `poll()` (200 ms timeout), then takes
   every finished buffer from the driver with `VIDIOC_DQBUF`.
4. **Choosing a frame.**
   - It keeps only the **newest** usable frame and gives the others straight
     back to the driver. Frames therefore never queue up, which keeps latency
     low.
   - A buffer is unusable if the driver marks it as an error, or if it's under
     1,000 bytes. That catches the tiny stub buffers the dongle sometimes sends.
5. **Decoding.** libturbojpeg decodes it straight to BGRX, with its fast
   options (`TJPARAM_FASTDCT`, `TJPARAM_FASTUPSAMPLE`). That takes about 2 ms at
   1080p.
6. **Handing it over.** The decoded frame goes into one of three buffers: the
   decoder writes one, one holds the newest frame, and the screen shows the
   third. A mutex guards the swap. A custom SDL event (`EV_FRAME`) wakes the
   main thread, sent only if that thread hasn't yet taken the previous frame.
7. **Switching modes.** The main thread changes an atomic `mode_idx`. The
   capture loop sees the change, closes the device and reopens it in the new
   mode.
8. **Recovering.** No good frame for 5 s closes and reopens the device. If the
   device disappears, the app keeps looking for it every 0.5 s.

### Audio (`audio_thread`, `audio_session`, `feed_audio` in main.c)

1. **Why it bypasses PipeWire for input.** It opens the dongle's ALSA hardware
   device directly instead of using PipeWire's input. You can then set the
   dongle's PipeWire profile to **Off**, which it is here. It no longer shows
   up as a microphone in Discord or anything else, and the app still gets the
   sound.
2. **Finding the card.** It goes through the sound cards with
   `snd_card_next()`, reads `/proc/asound/cardN/usbid`, and picks the first
   whose USB vendor ID is MacroSilicon (`534d:` or `345f:`). It then opens
   `hw:N,0`. `--audio` overrides this.
3. **Reading.** It reads 16-bit, 48 kHz, stereo audio in 5 ms blocks (240
   frames), with a 100 ms buffer. It waits with `snd_pcm_wait()` (200 ms timeout)
   so it can quit cleanly. An overrun is recovered with `snd_pcm_recover()`. An
   unplugged device makes it give up, then look for the card again.
4. **Playing it back.** `feed_audio()` pushes each block into an SDL3
   `SDL_AudioStream` connected to the default output. With the PipeWire
   backend, that appears as a stream named **"Porthole"** with the "Game"
   role, using a 256-sample buffer. Playing the sound from the same program as
   the window is what lets Discord's window sharing pick it up.
5. **Correcting clock drift.** The dongle and the sound card run on slightly
   different clocks, so a plain queue would slowly fill up or run empty. On
   each block:
   - **Smoothing:** it updates a smoothed queue length:
     `smooth += (queued - smooth) * 0.02`.
   - **Speed change:** the playback speed is set to
     `1 + clamp((smooth - 30 ms) * 0.0002, ±0.004)` with
     `SDL_SetAudioStreamFrequencyRatio`. That's at most ±0.4%, which you can't
     hear.
   - **Queue empty:** it puts back a 30 ms cushion of silence.
   - **Queue over 120 ms:** it empties the queue and puts back 30 ms of silence.
     This happens, for example, after the app was frozen.
6. **Volume and mute.** These use `SDL_SetAudioStreamGain`, so they also change
   what OBS or Discord pick up from the app.

### Main loop and drawing (`main` in main.c)

- **Waiting.** `SDL_WaitEventTimeout(100 ms)`, then handling every event that's
  waiting. A frame is drawn when a new video frame has arrived, or when the
  interface needs a redraw.
- **Vsync.** Drawing is synced to the display (`SDL_SetRenderVSync(ren, 1)`).
  Mouse movement doesn't cause extra draws while live video is showing; the
  next video frame redraws it. Extra draws would only add latency.
- **Video size.** The picture is scaled to fit while keeping its shape, with
  smooth (linear) scaling. In a window, it starts below the menu bar if the bar
  is shown.
- **Text.** Status messages, short messages and statistics use SDL's built-in
  8×8 debug font, on a semi-transparent black box.
- **Alt detection.** The bar toggles when Alt is released within 600 ms of
  being pressed, with no other key, click or focus change in between. It also
  checks that the window still has keyboard focus. That last check matters
  because SDL sends a fake Alt release when Alt+Tab moves focus away.

### Menu (`menu.c`, `menu.h`)

- **What it is.** A self-contained menu bar drawn with the SDL renderer: a
  30 px bar, with dropdowns 300 px wide.
- **How main.c connects to it.** `menu.c` holds a fixed table of menus and
  items (check, radio, action, slider, separator), each with a `MenuId`.
  `main.c` supplies `menu_checked`, `menu_activate`, `menu_slider_get` and
  `menu_slider_set`.
- **Text.** It uses SDL3_ttf, with the system "sans" font found through
  fontconfig, at 15 pt. If there's no font, it uses SDL's debug font.
- **Input.** `menu_event()` returns `true` when the menu used the event, and the
  main loop then ignores it.

---

## Files

| File | Contents |
|---|---|
| `main.c` | Capture (V4L2 + libturbojpeg), audio (ALSA → SDL), drift correction, settings, main loop, drawing, keys |
| `menu.c`, `menu.h` | The in-window menu bar |
| `Makefile` | Build, `install` (to `~/.local/bin` plus a `.desktop` menu entry), `uninstall`, `clean` |

## Building on Linux

These are the Arch package names; other distros use their own:
`sdl3 sdl3_ttf libjpeg-turbo alsa-lib fontconfig pkgconf`.

```
make            # builds ./porthole
make install    # ~/.local/bin/porthole + ~/.local/share/applications/porthole.desktop
make uninstall
```

`make install` also removes the old `hdmi-view` and `xbox-view` binaries and menu entries.

## Living with it (Linux, as set up here)

- **Dongle audio profile set to Off.** In KDE's audio settings, or
  `pactl set-card-profile alsa_card.usb-MACROSILICON_USB_Video-02 off`, so the
  dongle doesn't appear as a microphone. The app doesn't need it.
- **Discord.** Share the "Porthole" window with audio. Make sure your real mic
  is selected, not "Default".
- **OBS.** Close any OBS source that opens the dongle directly. Use a PipeWire
  window capture of "Porthole" for the picture. For sound, use
  "Application Audio Capture (PipeWire)" on "Porthole" if your OBS has it;
  otherwise use desktop audio, which also records everything else playing.
- **Silent audio but working video.** Unplug the dongle for a few seconds and
  plug it back in. The app reconnects by itself. To check the dongle directly
  (with the app closed):
  `arecord -D hw:MS2109 -f S16_LE -c2 -r48000 -d 3 -vv /dev/null`. A level
  above 0% means it's working.

---

## Sources

- Linux kernel workaround for the MS2109's audio (claims 96 kHz mono, sends
  48 kHz stereo):
  [snd-usb-audio: add quirk for MacroSilicon MS2109](https://lore.kernel.org/stable/20200620135107.213344-1-marcan@marcan.st/T/)
- Fix for that workaround matching the dongle's video and HID parts too:
  [ALSA: usb-audio: fix overeager device match for MacroSilicon MS2109](https://lore.kernel.org/alsa-devel/20200810044117.127713-1-marcan@marcan.st/T/)
- The 2-byte stream offset for swapped channels:
  [work around streaming quirk for MacroSilicon MS2109](https://lore.kernel.org/r/20200810082400.225858-1-marcan@marcan.st)

---

## License

Copyright (C) 2026 Bozza2067.

Porthole is free software: you can redistribute it and/or modify it under the
terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. See [LICENSE](LICENSE).
