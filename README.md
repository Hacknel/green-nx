# green-nx

**Hacknel Fork** of the original project by [@rmrf404](https://github.com/rmrf404/green-nx).
Maintained by [@Hacknel](https://github.com/Hacknel/green-nx).
Fork version: `v1.0.31pre4`. Upstream base: `v1.0.31pre2`. The fork build id is the short commit SHA.

A standalone, open-source **Xbox Cloud Gaming (xCloud) client for the Nintendo
Switch** (homebrew). Sign in with your Microsoft account and stream your Game
Pass library natively — WebRTC connection, hardware H.264 decoding and
GPU rendering are all done on the console, with no companion apps or PCs
involved.

**Fully working:** sign-in, game library with box art and search, remote play
from a linked Xbox on the same network, and 720p / 1080p / 1080p HQ streaming
with audio and full controller input.

## Features

- Microsoft **device-code sign-in** (no password typed on console), with a QR
  code for the same link. Each account keeps its own tokens and library cache
  under `sdmc:/switch/green-nx/users/<id>/`
- **Several accounts** on one console: add, switch, or remove them from
  Settings
- **Game library** of titles this account can launch, with box-art covers,
  favorites, history, sort order, and an optional **Play now** action on A
- **Search covers the whole xCloud catalog**, including titles that are not in
  the library grid. Press **Y**. Titles you cannot stream yet are flagged with
  what they need (Game Pass, ad-supported). Free-to-play titles such as
  Fortnite come from the ad-supported offering and are found the same way. A
  game that is not on xCloud at all says so instead of "nothing found"
- **Ad-supported streaming** for free-to-play titles: no subscription needed.
  Sessions are capped by the server, and the console tells you before you start
- **Remote play** from an Xbox linked to the account, when the Switch and the
  console are on the same network. A failed live connection says so
- **Region bypass** in Settings: sends a supported-region address so an account
  outside the officially supported countries can reach xCloud. Use at your own
  risk
- **Native WebRTC streaming**: ICE (Teredo), DTLS-SRTP, SCTP data channels,
  RTP video/audio, NACK/PLI recovery — implemented on-console
- **Hardware H.264 decoding** (NVDEC via FFmpeg's NVTEGRA hwaccel) with
  **zero-copy GPU rendering** (deko3d) — the decoded surface goes straight
  from the decoder to the screen
- Opus audio, 60 fps video, three quality tiers. The client identifies itself
  as Android for 720p, Windows for 1080p, and Samsung TV for 1080p HQ.
  Video stays H.264. The default picture path presents the newest frame.
  A button press is sent as soon as it changes. A lost audio packet is
  concealed instead of holding playback for most of a second
- Optional **stream budget**: Full keeps the tier bitrate and 60 fps.
  Balanced lowers the requested bitrate. Battery also asks for 30 fps
- Optional **streaming region**. Automatic keeps the region Xbox marks as
  default. Another region is used on the next stream only when that login
  still offers it
- Optional **debug HUD** with resolution, codec, frame rate, bitrate, packet
  loss, audio buffer, and audio underruns

## Requirements

- A Nintendo Switch running the [Atmosphère](https://github.com/Atmosphere-NX/Atmosphere) custom firmware
- An **Xbox Game Pass** subscription for the subscription catalog — every tier
  (Essential, Premium, Ultimate) includes Cloud Gaming; Ultimate streams the
  largest catalog at the highest quality. Games you already own stream without
  one, and so do free-to-play titles offered with ads
- A 5 GHz Wi-Fi connection is recommended
- The console **date and time must be correct**. A clock that is behind or
  ahead makes Microsoft's certificates look invalid and sign-in fails

## Install

1. Copy `green-nx.nro` to `sdmc:/switch/` on your SD card.
2. Launch **in title mode** — hold **R** while starting an installed game.
   (Applet mode does not have enough memory for hardware video decoding.)
3. Sign in once with the device code shown on screen, or scan the QR code.
   Tokens and each account's game list are cached in
   `sdmc:/switch/green-nx/users/<id>/`. Console-wide settings stay in
   `sdmc:/switch/green-nx/`.
   The refresh token is stored in `tokens.json` as plain text. The SD card
   is not a system secret store: anyone who can read the card can reuse that
   login. Sign out deletes that account's token file. Access tokens are not
   written to the card.

### Controls

| Context | Buttons |
| --- | --- |
| Library | Left stick / d-pad move · **A** opens details (or launches, if Settings → Library A button is Play now) · **B** opens details when Play now is on · **X** favorite · **Y** search the whole catalog · **ZR** refresh · **ZL** settings · **L** / **R** tabs · **+** exit |
| Settings | **A** change or confirm · **B** back. Sign out asks for a second **A** |
| In stream | Xbox controls mapped from the Switch pad · hold **-** + **+** to quit · **ZL** + **ZR** + **-** toggles the debug HUD · **ZL** + **ZR** + **Up** recovers the controller |

### Settings

Stream quality (720p / 1080p / 1080p high bitrate), button layout, vibration,
region bypass, game language, volume, video pacing, sharpness, stick deadzone,
Xbox button, stream budget, streaming region, preferred source when a console
is linked, debug HUD, library order, library A button, accounts, and sign out.
Silent library failures are appended to `library-log.txt` on the SD card.

Every launch writes `sdmc:/switch/green-nx/debug-report.txt`. Copy that file
from the SD card for diagnosis. See [DEBUG_REPORT.md](DEBUG_REPORT.md).

## Build

No local toolchain needed — everything builds inside the
`devkitpro/devkita64` Docker image:

```sh
# 1. Build the WebRTC dependencies once (libpeer, libsrtp, usrsctp, mbedTLS)
bash deps/build-switch.sh

# 2. Build the app
docker run --rm -v "$PWD":/src -w /src devkitpro/devkita64 make
```

The result is `green-nx.nro`. A small desktop harness
(`make -f Makefile.pc`) builds the core (auth/catalog/signaling) for
development on a PC:

```sh
./build/pc/greennx login            # device-code sign-in
./build/pc/greennx games            # the playable library, with names
./build/pc/greennx search cyberpunk # the whole catalog, with availability
./build/pc/greennx stream-test FORTNITE --ads   # ad-supported offering
```

Host tests for the catalog, SDP helpers, Teredo decode, and input packets:

```sh
make -f Makefile.pc test
./build/pc/host-tests
```

### Layout

```
src/core/            auth, catalog, HTTP, xCloud session + protocol
src/cli/             desktop harness
src/switch/          UI (SDL2), covers, input
src/switch/stream/   streaming engine: WebRTC glue, RTP jitter buffer,
                     NVDEC decoder, deko3d zero-copy renderer, Opus audio
tests/               host tests for the core
shaders/             deko3d video shaders (compiled by uam during make)
deps/                build script + patches for the WebRTC stack
```

## Third-party software

green-nx builds on these open-source projects:

| Project | License | Use |
| --- | --- | --- |
| [libpeer](https://github.com/sepfy/libpeer) (patched) | MIT | WebRTC: ICE / DTLS-SRTP / SCTP |
| [libsrtp](https://github.com/cisco/libsrtp) | BSD-3 | SRTP encryption |
| [usrsctp](https://github.com/sctplab/usrsctp) | BSD-3 | SCTP data channels |
| [mbedTLS](https://github.com/Mbed-TLS/mbedtls) | Apache-2.0 | TLS / DTLS crypto |
| [FFmpeg](https://ffmpeg.org) (devkitPro build with [averne's](https://github.com/averne/FFmpeg) NVTEGRA hwaccel) | LGPL-2.1+ | H.264 hardware decoding |
| [deko3d](https://github.com/devkitPro/deko3d) | zlib | GPU rendering |
| [SDL2](https://libsdl.org), SDL2_ttf, SDL2_image | zlib | UI rendering, input |
| [Opus](https://opus-codec.org) | BSD-3 | Audio decoding |
| [libcurl](https://curl.se) | curl | HTTPS |
| [nlohmann/json](https://github.com/nlohmann/json) | MIT | JSON |
| [devkitPro / libnx](https://devkitpro.org) | various | Switch toolchain and OS interface |

The patches applied to libpeer (keyframe requests, NACK, receiver reports,
REMB, data-channel fixes, Switch port) are in `deps/patches/`.

## Disclaimer

green-nx is a **fun, experimental, non-commercial** hobby project, provided
as-is for personal use. It is **not affiliated with, endorsed by, or supported
by Microsoft or Nintendo** in any way. Xbox, Xbox Cloud Gaming and Game Pass
are trademarks of Microsoft. Nintendo Switch is a trademark of Nintendo. You
need your own valid Game Pass subscription; this project only
implements a client for a service you already pay for.

## License

[GPL-3.0](LICENSE)

Fork maintained by @Hacknel. Original project by @rmrf404.
