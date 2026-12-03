<p align="center">
  <img src="https://github.com/shodowlo/firefox-ounce/blob/main/assets/firefox-ounce-banner.png?raw=true" alt="Firefox Ounce" width="640">
</p>

# Firefox Ounce

**The Firefox web browser as a homebrew app for the Nintendo Switch 2.**

The Linux kernel runs as a library (LKL), and on it runs Debian's arm64
Firefox ESR, drawing with the console's GPU. This is experimental software.

| Console | Program | Runs under |
|---|---|---|
| Switch 2 | `firefox-ounce.nro` | kaiHEN (stock), from hbmenu |

## Install

1. Download `firefox-ounce.nro` from the
   [latest release](https://github.com/shodowlo/firefox-ounce/releases/latest)
   and copy it to `/switch/firefox-ounce/` on the SD card.
2. Start hbmenu from **Mario Kart World**, then start Firefox Ounce. The
   first time, the launcher downloads Firefox's image (`firefox-full.ext4`,
   535 MB). You can also download it from the release yourself and put it
   next to the program.

The homebrew runs in the process of the game hbmenu was started from, and
borrows its memory. Mario Kart World lends the most. Some other games work
with less memory, and many lend none at all. The launcher tells you which
case you are in. The games tested so far are listed in
[this discussion](https://github.com/shodowlo/firefox-ounce/discussions/1).

Once installed, the launcher finds new versions itself.

## Features

- Firefox ESR 153: tabs, address bar, a profile that lasts, JavaScript with
  its JIT, WebAssembly (WIP), WebGL, HTTPS, sound, video, the microphone
  (getUserMedia), and add-ons from addons.mozilla.org (uBlock Origin works).
- A launcher with:
  - a search bar, Firefox, a private window, **Web apps** (YouTube for TVs,
    Twitch, Discord, WhatsApp...) and **My sites** (your own pages, each with
    full screen, controls and portrait);
  - Add-ons, Downloads, Help and GitHub;
  - Firefox's settings, and its own Settings: keyboard and mouse keys,
    updates, 4K in the dock, the profile's size, export / import of the profile,
    reset.
- The + menu:
  - full screen and portrait;
  - three control modes: Browser, Keyboard & mouse, and Controller (pages
    see an Xbox controller);
  - a Settings page (pointer and scroll speeds, keyboard layout, microphone,
    sound, zoom);
  - the on-screen keyboard and the clipboard.
- 1080p handheld, 1080p or 4K in the dock (4K is off at first: Settings).
- Touch with pinch to zoom, and a file picker for uploads (the SD card).
  Downloads go to `/switch/firefox-ounce/Downloads`.
- A USB keyboard types into the page, in your layout.
- A mouse: a USB mouse, or a Joy-Con 2 used as a mouse.
- Updates itself from the GitHub releases.

## Status

Tested on a Switch 2 with stock kaiHEN. Drawn with Zink (OpenGL ES 3.2 over
Vulkan) on OunceVK.

Known limits:

- **No DRM (Widevine):** Netflix, Spotify, Disney+ and other protected
  streams do not play.
- **JIT code is capped at 112 MB:** some very large WebAssembly games do
  not fit.
- **Faults:** the game's process lets no fault reach the homebrew, so a crash
  closes the whole app.

Files in `/switch/firefox-ounce/`:

- `profile.ext4` (cookies, history, logins), whose size can be raised in
  Settings;
- `settings.ini` and `sites.ini`;
- `Downloads/` and `Backup/` (export);
- `firefox-ounce.log`, the last run's log.

## How it works

```
firefox-ounce.nro
├─ host_nx.c     Horizon side: memory, threads, screen, pad, sound, microphone,
│                SD card, network (libounce and OunceVK)
├─ LKL           Linux as a library: files (ext4 image), sockets, pipes, epoll
├─ gx            runs Linux programs on it, natively (arm64 on arm64)
│  ├─ gelf.c     loads ELF programs        gmem.c  the guest's memory
│  ├─ gsys.c     system calls              tramp.S every svc patched into a jump
│  ├─ wl.c       a Wayland compositor      glwin.c lays windows on the GPU screen
│  ├─ overlay.c  the + menu                nat.c   NAT from LKL's network to Horizon's sockets
├─ launcher/     the home screen and updates (the same NRO, before the browser)
└─ guest         Debian's firefox-esr and its libraries; libEGL / libGLESv2 /
                 libasound replaced by small ones that call the host's drivers
```

## Build

Docker containers share the project:

- one with Debian 12 and `firefox-esr:arm64`, for Firefox's image and the PC
  test bench;
- one made from [ounce-devkit](https://github.com/ouncebrew/ounce-devkit)
  (libounce and OunceVK), for the Switch 2.

Each script says at its top how its container is made.

```bash
bash gx/build-lkl.sh                   # LKL for the PC bench
bash gx/build-pc.sh                    # gx for PC, guest libraries, tests (NO_TESTS=1 to skip)
bash gx/build-chromium.sh              # the profile's empty image (profile.ext4.gz)
bash firefox/build-firefox.sh          # Firefox's image (firefox-full.ext4)
SWITCH2=1 bash gx/build-nx.sh          # the NRO -> gx/dist-nx2
```

The version is in `gx/version.h` (major.minor.patch). `scripts/release.py`
publishes a release with the program and the image (`--local <folder>` to
try updates without publishing). The browser's options are listed in
`main()` of `gx/host_nx.c`, where they are read.

## Credits

- **mnnobre** ([mnnobre/lkl-switch](https://github.com/mnnobre/lkl-switch)),
  the original project: Linux as a library inside an NRO.
- [LKL](https://github.com/lkl/linux), [libnx](https://github.com/switchbrew/libnx)
  and devkitPro, [nx-hbloader](https://github.com/switchbrew/nx-hbloader),
  Mesa, [Debian](https://www.debian.org/) and
  [Mozilla Firefox](https://www.mozilla.org/firefox/).
- [ouncebrew](https://github.com/ouncebrew)'s kaiHEN, ounce-devkit, libounce
  and OunceVK.

## Licenses

- The Linux kernel (LKL) is GPL-2.0. The original lkl-switch code is MIT,
  according to its author.
- Firefox is MPL-2.0. The image's other packages are Debian's, whose sources
  are at [sources.debian.org](https://sources.debian.org/).
- Firefox and its logo are trademarks of the Mozilla Foundation.

Firefox Ounce is not affiliated with Mozilla, Debian or Nintendo.
