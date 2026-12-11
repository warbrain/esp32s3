<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# ESP32 Device SDK

Flash this open source firmware onto any ESP32-compatible board to connect
Muse to your home Wi-Fi. On boards with the home-network tunnel, Muse can reach
the devices you already own and anything you build with a local HTTP API.

Then hack on it: add a display, a button, or support for a board we haven't
tried yet, and build your own Muse gadget.

> **Note:** Built by hackers, for hackers, just for fun. Flashing custom
> firmware can brick boards and void warranties. Proceed at your own risk!

## What you need

- **An ESP32 board.** The quickest start is the **ESP32-C5 DevKitC-1**, which
  works as-is with its built-in status light and BOOT button. The other boards
  that already work are listed [below](#boards).
- **A USB cable that carries data**, not just power.
- **A computer** running macOS or Linux.
- **An SDK token** from [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens)
  (Account > SDK tokens). Every gadget needs one to pair, including ones you
  build for yourself. Read the [Gadget SDK Terms](https://gadgets.muse.ai/sdk-terms)
  before you use it.
- **The Muse app** on your phone, to set up the device once it's flashed.

## Get going with Muse Code

The fastest way to build is to let [Muse Code](https://developer.meta.com/ai/lp/muse-code/)
do it. Install it:

```sh
curl -fsSL https://dev.meta.ai/install.sh | sh
```

Then plug in your board, and start Muse Code from this directory:

```sh
git clone https://github.com/facebookincubator/muse-gadget-sdk
cd muse-gadget-sdk/esp32
muse --disable-sandbox
```

The first time, Muse Code asks you to trust the workspace and sign in.
`--disable-sandbox` lets it reach your board's USB serial port and download
the ESP-IDF toolchain. You still approve each command before it runs. Then ask:

> Build this firmware for my ESP32-C5 DevKitC-1 and flash it.

Muse Code reads [`AGENTS.md`](AGENTS.md), which has everything needed to set up
the toolchain, build for your board, flash it, and read its logs. From there,
keep going:

> Watch the serial log and tell me when it's ready to pair.

> I have a Waveshare ESP32-S3 AMOLED board. Build the UI for it.

> Add support for my board. It's an ESP32-S3 with 16 MB flash, a button on
> GPIO 0 and no PSRAM.

> Make the status light half as bright.

Other coding agents work too. Any agent that reads `AGENTS.md` can build and
flash from this repository. Flashing needs access to your board's USB serial
port, so if your agent runs in a sandbox, let it run the flash and monitor
commands outside the sandbox.

## Or do it yourself

### 1. Install ESP-IDF v6.0.3

This firmware is built with Espressif's ESP-IDF, **version 6.0.3**. Other
versions aren't supported. If you already have it installed, skip ahead.

On macOS, install the prerequisites first with `brew install cmake ninja
dfu-util python3`. On Linux, follow
[Espressif's prerequisites](https://docs.espressif.com/projects/esp-idf/en/v6.0.3/esp32c5/get-started/linux-macos-setup.html).
Then:

```sh
git clone -b v6.0.3 --recursive https://github.com/espressif/esp-idf.git ~/esp/esp-idf-v6
~/esp/esp-idf-v6/install.sh esp32c5,esp32s3,esp32c6,esp32
. ~/esp/esp-idf-v6/export.sh
```

Run the last line in every new terminal you build from.

To move an existing clone from an earlier v6.0 release, run
`git fetch --tags && git checkout v6.0.3 && git submodule update --init --recursive`
in it, then its `install.sh` again. Delete each build directory's generated
`sdkconfig` afterwards (see Configuration gotchas in `AGENTS.md`).

### 2. Build

From this directory, set your SDK token, then build:

```sh
idf.py menuconfig   # ESP32 Device SDK > Muse Gadgets SDK token
idf.py build
```

This builds for the ESP32-C5 DevKitC-1. The firmware lands in
`build/voice-watch.bin`.

A build without a token can get one later over serial: send the line
`>sdk_token=mgst_…` on the board's console, and it stores the token in NVS,
answers `@sdk_token ok` and restarts with it. A stored token takes precedence
over the build's. The [web flasher](../web-flasher/README.md) does this for
you after installing.

Muse records a gadget's SDK token when the gadget pairs, and nowhere else. If
you change the token on a paired gadget, or revoke the one it paired with,
pair it again: hold the button for 5 seconds, then pair it in the Muse app.
Until then it keeps the token it paired with, and once that token is revoked it
can't reach Muse. The boot log warns when the gadget is paired with a token
other than its current one.

### 3. Flash

Plug in the board and flash it:

```sh
idf.py -p /dev/cu.usbmodem1101 flash monitor
```

Replace the port with your board's. On macOS, `ls /dev/cu.usb*` lists the
connected ports; on Linux, look for `/dev/ttyACM*` or `/dev/ttyUSB*`. The
monitor shows the device's log; press `Ctrl-]` to quit. If flashing can't
connect, hold **BOOT**, tap **RESET**, release **BOOT**, and try again.

Reflashing keeps your pairing and Wi-Fi settings. To start completely fresh,
run `idf.py -p PORT erase-flash` first.

### 4. Set it up with Muse

In the Muse app, turn on **Settings > Devices > Developer mode**, then add the
device (**Settings > Devices > Add Device**, the **+** icon in the top right).
It shows up as `MuseGadget-XXXXXX`. On boards with a status light, orange means
ready for setup and blue means the app is waiting for button confirmation.
When the device asks you to confirm, briefly press its pairing button. On
display boards, follow the on-screen prompt instead: it may show a pairing code
to enter in the app, or ask you to press the button.

The CrowPanel Advance has no RGB status light, so the color guide below does
not apply to it. Use the display and its BOOT button for setup.

| Status light | What it means |
|---|---|
| Orange, breathing | Ready for setup |
| Blue, breathing | Press the button to confirm pairing |
| Blue | Joining Wi-Fi and connecting to Muse |
| Green | Connected |
| Yellow, blinking | Reconnecting |
| Purple | Not paired |
| Red, blinking | Something went wrong: check the log |

To reset the device and set it up again, hold the button for 5 seconds.

On the experimental EchoEar-2ST, press the screen to confirm pairing; after
pairing, hold the screen microphone to record and release it to send. See
[EchoEar setup](devices/ostb-echoear-2st.md) for its controls and validation limits.

Pairing requires an explicit press on the device, and every setup creates
a fresh encrypted session. Because these are community devices, pairing has no
manufacturer verification and can't prevent an active man-in-the-middle
attack. Set it up on a network you trust.

If nothing comes back from Muse, the device reconnects on its own: after about
65 seconds when its tunnel pings go unanswered, or after 150 seconds of
silence. Boards with PSRAM keep a short history of Wi-Fi, session and tunnel
outages, which Muse reads with `device.health`. After a silent drop, the device
checks the internet by opening a TCP connection to 1.1.1.1 (then 8.8.8.8) on
port 443; it sends no data.

## Per-network proxy

For Wi-Fi networks that require a proxy, open **Settings → Wi-Fi → Configure
Proxy** beneath the saved network. Select **Off**, **Manual: HTTP CONNECT** or
**Manual: SOCKS5**, enter the server and port, optionally enter a username and
password, then tap **Save**. The device confirms the NVS write and reconnects
when editing the active network. Other remembered networks keep their own
settings. Proxy servers are host names or unbracketed IP literals (127 bytes
maximum), with a port from 1 to 65535. Authentication fields accept up to 63
bytes each; HTTP Basic user names cannot contain a colon.

The serial equivalent works on headless boards too; send each command as one
line followed by a newline, using the exact saved SSID:

```text
>wifi_proxy={"ssid":"Office","proxy":{"type":"http","host":"proxy.example","port":8080,"username":"user","password":"example"}}
>wifi_proxy={"ssid":"Office"}
>wifi_proxy={"ssid":"Office","proxy":{"type":"off"}}
```

Use `"type":"socks5"` for SOCKS5. The status command shows the protocol,
server, port, authentication presence and whether a write is pending; credentials
are omitted. Full UI boards answer `saving` and then `saved` (or a storage
error) after the keeper writes and reads back the value. Headless boards answer
`saved` after readback; the change applies to subsequent cloud connections.

The encrypted BLE `provision_v2` object optionally accepts the same `proxy`
object. An absent field preserves the saved setting for that SSID; an explicit
`{"type":"off"}` clears it. Invalid fields produce `error_invalid_proxy` before
Wi-Fi or credentials change. The Muse phone app needs its own change to send
this field. An `api_url`, `api_url_v2` or `noise_host` other than the Muse
app's produces `error_invalid_host`, also before anything changes, unless the
build sets `CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS` (development only).

Link's WSS channel, the full UI's Noise channel and cloud API token/VM requests
use the proxy. HTTP CONNECT and SOCKS5 negotiate a TCP tunnel before TLS;
cloud hostname and certificate verification remain enabled. SOCKS5 resolves
cloud hostnames at the proxy. A refused or unreachable proxy fails the
connection. LAN tunnel/discovery traffic keeps its existing direct sockets;
with `CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS`, cloud endpoint overrides using
loopback/private IP literals, single-label names, `localhost` or `.local` names
also connect directly.

Proxy credentials share the remembered network's NVS storage and reset/forget
lifecycle. Firmware predating proxy support ignores the added fields; rewriting
a network on that firmware may discard its proxy settings, and once proxies
make the saved-network list longer than it reads, it drops the other saved
networks. Proxy authentication travels in plaintext to the selected proxy,
while the cloud session remains protected by TLS. PAC/Automatic mode,
TLS-to-proxy and app configuration UI are follow-ups. OTA, image downloads and
diagnostic uploads keep their existing direct paths.

## USB settings in a browser

The [web flasher](../web-flasher/README.md#device-settings)'s Device settings
card reads a connected board's settings over USB and changes its screen
brightness, screen sleep, speaker volume, speaker on/off and microphone gain.
It works on boards with the full UI, using their existing console commands.

## Boards

The experimental [My Muse avatar source](docs/avatar-sources.md) can sync the
paired Muse's current still image on supported LVGL/PSRAM builds. It is off by
default and adds a runtime choice between Built-in and My Muse in Settings.

On the local Voice profile, start a vertical drag on the speaker icon to
adjust volume. Hold the icon to toggle spoken replies. Settings → Sound has
a slider for the full volume range.

On other LVGL touch-screen profiles with speaker audio, drag up or down on the
main avatar or its background to raise or lower volume. A temporary percentage
appears above a vertical filled bar while dragging; lifting your finger saves
the setting, then the indicator briefly holds and fades away. Dragging through
three quarters of the screen height covers the full 0–100 range. Horizontal
swipes still open Settings. Buttons, reply paging, Settings, wake touches and
image/video views retain their existing controls. Reaching 0% mutes the speaker
immediately; increasing volume unmutes it and restores the speaker icon.
The gesture is unavailable on boards without touch or speaker audio and on
the separate FreeInk UI.

Boards marked UI run the full on-screen UI: an animated avatar, push-to-talk and
settings. Audio and image support vary by board, so check the feature table in
[`devices/`](devices). The others show status on a light, a ring or a simple
status screen. The experimental reSpeaker XVF3800 profile uses app prompts and
serial logs because its vendor LED ring is not a Muse status indicator.

| Board | What you get | Build it |
|---|---|---|
| ESP32-C5 DevKitC-1 | Status light and button | `idf.py build` |
| ESP32-C6 devkit without PSRAM | Status light and button | `tools/board.sh c6-nopsram build` |
| Espressif ESP32-S3-DevKitC-1 | Status light and button | `tools/board.sh espressif-s3-devkitc-1 build` |
| ideaspark ESP32 with 1.9" display | Status on screen, images | `tools/board.sh ideaspark build` |
| Waveshare ESP32-C6-LCD-1.47 | Status on screen, images | `tools/board.sh waveshare-c6-lcd-147 build` |
| ESP32-2432S028 Cheap Yellow Display (experimental) | Status on screen, images | `tools/board.sh esp32-2432s028 build` |
| ESP32-C3 with 0.42" OLED | Status and agent name as text | `tools/board.sh c3-oled-042 build` |
| M5Stack CoreMatrix | Status and 1-bit images on a 16×16 white LED matrix, and a button | `tools/board.sh m5stack-corematrix build` |
| Seeed SenseCAP Indicator | Status on a 4" screen, images | `tools/board.sh sensecap-indicator build` |
| Waveshare ESP32-S3-1.54inch-ePaper V2 | Status on a 1.54" e-paper, black and white | `tools/board.sh waveshare-s3-epaper-154 build` |
| Waveshare ESP32-S3-ePaper-1.54G | Status on a 1.54" e-paper, four colours, push-to-talk | `tools/board.sh waveshare-s3-epaper-154g build` |
| Seeed reTerminal E1001 | Status on a 7.5" e-paper, black and white images | `tools/board.sh reterminal-e1001 build` |
| Seeed reTerminal E1002 | Status on a 7.3" e-paper, six-colour images | `tools/board.sh reterminal-e1002 build` |
| Seeed reTerminal E1003 | Status on a 10.3" e-paper, black and white images | `tools/board.sh reterminal-e1003 build` |
| Seeed reTerminal Sticky (experimental) | 3.97" portrait e-paper UI on FreeInk, touch, PDM voice notes, battery, SD and SHT40 | `tools/board.sh reterminal-sticky build` |
| Seeed reTerminal Sticky Link status (experimental) | 3.97" e-paper status screen and SHT40 only; no Muse UI | `tools/board.sh reterminal-sticky-link build` |
| Home Assistant Voice Preview Edition | Status on the LED ring, push-to-talk, volume dial | `tools/board.sh home-assistant-voice build` |
| Seeed reSpeaker Lite with XIAO ESP32-S3 (experimental) | Single RGB LED, BOOT push-to-talk; 16 kHz XMOS I2S required | [Setup](devices/seeed-respeaker-lite.md) |
| Seeed reSpeaker XVF3800 with XIAO ESP32-S3 (experimental) | No Muse status LED, BOOT push-to-talk; 16 kHz I2S-slave XMOS 1.0.9 baseline | [Setup](devices/seeed-respeaker-xvf3800.md) |
| Waveshare ESP32-S3-Touch-AMOLED-1.75C | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-1.75 | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-LCD-1.85B | UI, touch, settings; push-to-talk and images (unverified) | `tools/voice/board.sh build 185b` |
| Waveshare ESP32-S3-Touch-LCD-1.85C | UI, touch, push-to-talk, settings, images | `tools/voice/board.sh build 185c` |
| Waveshare ESP32-S3-Touch-LCD-1.9 | UI, touch, push-to-talk, settings, images (unverified) | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-2.16 | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-2.06 | UI, touch, push-to-talk, settings, images (unverified) | [S3 2.06 setup](devices/waveshare-s3-206.md) |
| Waveshare ESP32-S3-Touch-AMOLED-1.43C | UI, push-to-talk, settings, images (touch, mics and battery unverified) | [1.43C notes](devices/README.md#waveshare-esp32-s3-touch-amoled-143c) |
| Espressif ESP-Mosaico (experimental) | UI, touch, AI-button push-to-talk, settings, battery; builds with ESP-IDF master and installs through Vibe Mode | [Setup](devices/README.md#espressif-esp-mosaico-experimental) |
| OSTB EchoEar-2ST (experimental) | UI, touch microphone and pairing confirmation, local audio | [EchoEar setup](devices/ostb-echoear-2st.md) |
| Espressif ESP32-S3-BOX-3 | UI, touch, push-to-talk, settings, images | [BOX-3 setup](devices/esp32-s3-box-3.md) |
| ALIENTEK ATK-DNESP32S3-BOX V1.1 | UI, push-to-talk, two-key menu, images | `tools/voice/board.sh build atk-box`, see [setup](devices/atk-dnesp32s3-box.md) |
| ALIENTEK ATK-DNESP32S3-BOX2 (experimental) | UI, push-to-talk, menu, speaker and power keys, turns over with the box (battery unverified) | `tools/voice/board.sh build atk-box2`, see [setup](devices/atk-dnesp32s3-box2.md) |
| AIPI Lite | UI, push-to-talk, two-button menu, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-C6-Touch-AMOLED-1.8 | UI, push-to-talk with text replies | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Waveshare ESP32-S3-Touch-AMOLED-1.8 | UI, touch, push-to-talk, settings, images (unverified) | `tools/voice/board.sh build s3-18` |
| Waveshare ESP32-C6-Touch-AMOLED-2.06 | UI, touch, push-to-talk with text replies | `tools/voice/board.sh build c6-206` |
| Seeed SenseCAP Watcher | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack Cardputer ADV (experimental) | UI, GO/Space push-to-talk with text replies, Esc/Enter/arrow menu controls | `tools/voice/board.sh build cardputer-adv` |
| M5Stack AtomS3 + Atomic Voice Base (experimental) | UI, front-button push-to-talk, voice notes with text replies | `tools/voice/board.sh build atoms3` |
| M5Stack StickS3 | UI, push-to-talk, two-button menu, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack StopWatch | UI, push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack TriviaPOD (experimental) | UI, touch, push-to-talk, settings; sleep, wake and battery unverified | `tools/voice/board.sh build triviapod` |
| [Seeed XIAO ESP32-S3 1.47 Touch Display](devices/seeed-xiao-s3-147.md) | UI, USR1 push-to-talk, touch, settings, images; PDM mic, no speaker | `tools/voice/board.sh build xiao147` |
| M5Stack CoreS3 | UI, touch, PWR push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| M5Stack CoreS3 Lite | UI, touch, PWR push-to-talk, settings, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Guition JC3248W535 | UI, touch, settings, images, speaker; push-to-talk with an added PDM or I2S mic | `tools/voice/board.sh build jc3248w535` |
| Waveshare ESP32-S3-Touch-LCD-7 | UI, touch, settings, images; no built-in audio | `tools/voice/board.sh build lcd7` |
| Waveshare ESP32-S3-Touch-LCD-1.28 | UI, touch, settings, images; no built-in audio | `tools/voice/board.sh build lcd128` |
| Waveshare ESP32-S3-Touch-LCD-3.49 V2 | UI, touch, push-to-talk, settings, images | `tools/voice/board.sh build lcd349` |
| Waveshare ESP32-S3-Touch-LCD-1.46 (also 1.46B, 1.46C) | UI, touch, hold-the-face or BOOT push-to-talk, settings, images | `tools/voice/board.sh build 146` |
| Waveshare ESP32-S3-Touch-AMOLED-1.43 | UI, touch, settings, images; no built-in audio | `tools/voice/board.sh build 143` |
| LilyGO T-Display-S3 AMOLED 1.75 | UI, touch, settings; text replies, no audio | `tools/voice/board.sh build lilygo175` |
| Waveshare ESP32-P4-WIFI6-Touch-LCD-3.5 | 3.5 inch touch UI, push-to-talk, settings, images; Wi-Fi and BLE on its C6 | [Setup](devices/waveshare-p4-lcd35.md) |
| SpotPear ESP32-AI-1.28 v1.0 (experimental) | Round UI, BOOT push-to-talk, MAX98357A speaker and NP0557 mic | `tools/voice/board.sh build spotpear` |
| VIEWE SmartRing-Plus | UI, round touch, on-screen mic, settings, images | `tools/voice/board.sh build smartring-plus` |
| M5Stack StickC Plus2 | UI, push-to-talk, two-button menu, images | see [`AGENTS.md`](AGENTS.md#boards-with-the-full-ui-by-hand) |
| Elecrow CrowPanel Advance 4.3 V1.3 | UI, touch, BOOT push-to-talk, settings, speaker and mic, images | `tools/voice/board.sh build crowpanel-43` |
| M5Stack Core2 (v1.0) | UI, push-to-talk on the touch strip, touch menu, images | `tools/voice/board.sh build core2` |
| Freenove FNK0104B | UI, touch, BOOT push-to-talk, settings, images | `tools/voice/board.sh build fnk0104b` |
| VN ESP32-S3 1.83-inch NV3023 | UI, BOOT push-to-talk, Vol+/Vol- menu, images | `tools/voice/board.sh build vn183` |
| FoloToy AI Passport (experimental) | UI, push-to-talk with text replies, three-button menu | `tools/voice/board.sh build ai-passport` |
| Deotaland RoRoLee | UI, BOOT push-to-talk, VOL-/VOL+ menu, images | `tools/voice/board.sh build rorolee` |
| Waveshare ESP32-S3-Touch-LCD-3.5 | Status on screen, images | `tools/board.sh waveshare-s3-lcd-35 build` |
| Waveshare ESP32-S3-Touch-LCD-3.5 (UI) | UI, touch, BOOT push-to-talk, settings, images | `tools/voice/board.sh build s3lcd35` |
| DFRobot UNIHIKER K10 | UI, A push-to-talk, B menu, RGB status LEDs | [K10 setup](devices/dfrobot-unihiker-k10.md), `tools/voice/board.sh build k10` |

See [`devices/`](devices) for each board's hardware, features, and where to
buy one.

`tools/board.sh BOARD [build|flash|monitor|flash-monitor] [PORT]` builds each
board in its own `build-<board>` directory with the right chip and settings.
Boards that support images can show pictures Muse sends them:
`tools/image_for_display.py` prepares a picture for the screen size.

Boards without PSRAM, like the classic ESP32 and the ESP32-C6, run without the
home-network tunnel, which needs more memory than they have. Muse can still
reach the device and control it.

## Cable screen mirror

Full Muse LVGL builds can mirror their screen and controls over the console
cable with `VOICE_MIRROR=1`. See [the mirror guide](docs/mirror.md) for building
the opt-in firmware, starting the desktop viewer, and saving captures.

## Power characterization

Start at [Power profiling](docs/power/README.md). Read the
[PPK2 rules](docs/power/ppk2.md) before any PPK2 use; the SenseCAP Watcher has
its own [USB-free procedure](docs/power/sensecap-watcher.md). The opt-in
power-test image runs an autonomous, timestamped peripheral sweep after USB
is removed; one PPK2 process keeps source power continuous through reconnect.
Battery isolation and USB-charger backfeed protection are required before
output is enabled. Diagnostic figures are not production application profiles.

To profile another board or device, follow the
[porting recipe](docs/power/README.md): labelled PPK2 capture for anything the
PPK2 can power, or the board-neutral `CONFIG_VOICE_POWER_TEST` autonomous sweep.
Implement the [board hook header](components/voice/boards/voice_power_test_board.h)
and board-owned matrices; no core rename is needed. The shared host CLI is
[`tools/power/power_sweep.py`](tools/power/power_sweep.py). Its analyzer uses the
firmware-reported board name, with `--device` as an override and Watcher as the
legacy-only fallback.

## Local Voice audio

The Waveshare 1.75C local Voice profile uses Wi-Fi QUIC or BLE for audio and
control. In Windows Voice's `config/app.yaml`, `audio.transport` selects
`quic` or `ble`. QUIC is the default. Run `voice.exe BLE` to use or start
the Windows Bluetooth relay for that session.

The watch captures two microphones at 48 kHz in packed PCM24. Uplink Opus
uses 20 ms stereo frames. Voice decodes both channels, resamples to 16 kHz
and produces the mono recognition input. Playback uses 16 kHz mono Opus.

### Watch-side Wiener filter

The local Voice build runs Wiener on every packed PCM24 uplink block after
the automatic VAD branch. Both microphone channels keep their original rate
and timing. The filter applies attenuation after it sees sustained low-level,
weakly correlated background. Its speech protection preserves coherent and
transient signals. The PC applies calibration and single-channel fallback to
the board-processed stereo stream.

`audio.quic.uplink_format` selects the optional PCM16 trial in the PC
configuration. The 48 kHz stereo PCM path sends four 5 ms parts for each
20 ms frame. The parts retain the same capture ID and frame sequence.
With `opus`, the PC requests the regular Opus payload. BLE uses Opus.

The `capture wiener` line reports how many frames received attenuation and
the peak filter time. Diagnostic builds sample the same block before and
after filtering and report `measured_frames`, both PCM24 RMS levels and
`attenuation_db` for the sampled filtered blocks. Compare those measurements
with `wiener_us`, queue time, and delivered frames for the same workload.

## Local Voice frame timing

From the repository root, build the optional GCC diagnostic image with
`.\tools\build-agent.ps1 -Target VoiceFirmware -FirmwareFrameProfile`.
The signed image and its ELF are in `firmware/voice/esp32/build-frame-profile`.
The build uses the paired regular build's SDK configuration when available.
Build both variants sequentially because they share managed components.
Keep the matching build telemetry and UART log for each run.

Capture one boot per UART log. Repeat the same input with BLE and Wi-Fi QUIC
separately. Include quiet speech and a longer capture. Every ninth microphone
read is reported as a periodic sample. The diagnostic build also retains a
record when the uplink worker span `work_us` exceeds one 20 ms frame period.
The capture ID, sequence and sample ID identify its stages. Reports show these
late frames individually and calculate percentiles from periodic samples.
Keep diagnostic queue drops in view when counting late frame records.

Prequeue starts at I2S read completion and includes decimation, VAD and any
hold in the preroll buffer. The PCM path identifies direct, buffered and manual
frames. Buffered staging timings cover the explicit copies into the preroll
buffer and from it into the reserved ring item. Direct ring admission is
included in the direct frame's queue span. Treat these stages as elapsed time
and check the task switch trace when investigating preemption.

On ESP32-S3 this image also runs a one-shot `fir_ab` check before the Voice
audio workers start. Each pair runs the scalar and SIMD stereo decimators on
identical synthetic PCM24 with equivalent initial history and input/output
buffer placement. Timings cover the complete conversion for each batch. The
report shows the median and range of batch averages per frame and checks that
every pair has the same PCM16 output. Use those timings for the net
startup difference between decimators, including their memory traffic
and arithmetic. Measure live recording separately with the frame profile.
Use `auto_direct_frames` to count frames that bypassed preroll during a capture.
Use the regular capture counters for I2S errors and trimming outside the
sampled uplink records. The diagnostics queue reports overflow separately from
audio drops. Keep the UART capture running until the final timing records and
their `frame_profile_stats` line appear. The transmit timing ends at the local
send or queue operation. Compare the PC capture report by capture ID to check
delivery.

```powershell
python firmware/voice/esp32/tools/summarize_frame_profile.py path/to/uart.log --transport quic
```

Use the same workload on the release image to check dropped frames and
recognition. The diagnostic timings are elapsed time and can include
scheduler delays.

### Gain and quiet speech

Frame and task profile images emit `vad_profile` windows during idle listening,
automatic capture and manual capture. The windows identify the transport,
microphone gain setting and VAD mode, with a monotonic start time. They include VAD
votes, detected onsets, the longest pre-onset speech run, frames held while
the host was unready, frames behind the speaker guard and sampled VAD processing time.
Every ninth read supplies the 48 kHz PCM24 left and right
RMS, peaks and rail counts, plus the 16 kHz mono RMS used by the detector.
The rows contain signal levels and counts.

Compare idle windows even when no recording starts. Use separate UART logs for
silence, normal speech and whispers, and repeat at the same distance for each
gain setting. The UART collector retains `VAD onset expired` events. Verify
that the board reached onset and the PC received frames before attributing
missed words to the PC detector. Use `classified` and `level_frames` as denominators
for vote and level coverage. Manual capture can produce level samples with
zero VAD classifications. Check `dropped` for lost diagnostic windows.

## Local Voice link and FreeRTOS telemetry

Voice uses the same Opus audio framing over BLE and Wi-Fi QUIC. QUIC delivers
control messages over a reliable stream and sends audio as datagrams with a
playout deadline. BLE uses GATT and the Windows relay. Track sequence gaps
and packet recovery on either path. FEC recovers audio from redundancy, while
PLC generates replacement audio for a gap.

On the PC, `audio.quic.opus_jitter` in `config/app.yaml` defaults to
`adaptive`. The WebRTC NetEq delay estimators adjust the wait for missing
frames on automatic QUIC Opus captures. Set it to `fixed` for a comparison
with the original reorder and repair deadlines. In-order frames are decoded
as they arrive, preserving the 20 ms timeline and both microphone channels.
Capture statistics include `opus_jitter_samples`, `opus_jitter_peak_ms` and
`opus_jitter_wait_max_ms`.

Run the following from the repository root with the ESP-IDF Python environment
active. The collector preserves the current boot and writes selected metrics
under `firmware/voice/esp32/build/telemetry`.

```powershell
python -B firmware/voice/esp32/tools/collect_voice_telemetry.py --port COM9 --seconds 45
python -B firmware/voice/esp32/tools/summarize_frame_profile.py path/to/uart.log --host-log voice/build/bin/logs/hmi.log
```

Compare the firmware `capture source` and `capture uplink` rows to separate
I2S errors, ring drops, encoded frames and transport submissions. On the PC,
`board_capture_statistics` records the offered frame count when the end report
arrives, indexed sequence gaps, retransmitted frames, FEC, PLC and gaps left
unfilled. Use `board_asr_timing` and `editor_input_timing` to inspect the next
stages. `board_link_telemetry` contains cumulative link counters. QUIC ACKs
confirm receipt by the peer transport. UART playback counters show what the
watch decoded and sent to the speaker driver.

When diagnosing reconnects, time mDNS discovery and QUIC authentication
separately. The watch logs the discovery path and its elapsed time. The
Windows DNS-SD instance provides an IPv4 address even when its host alias
has no A record. The watch verifies the configured host and port in the
service record, then authenticates the server during TLS.
`quic_connect` records the outcome and elapsed time of each reached phase.
Endpoint time includes discovery. A cancelled phase can occur when switching
transport or stopping the session.

The watch `quic_telemetry` rows cover one session and one sampling window. Use
the RTT estimate, variation, probe timeout, congestion window and bytes in
flight alongside local queue rejects, expired audio, socket drops and peer
ACKs. A loss event can be followed by a late ACK. Local socket submission,
peer receipt and decoded audio are separate observations.

`-FirmwareTaskProfile` builds `firmware/voice/esp32/build-task-profile` with the
frame profiler, sampled speaker Opus decode and codec write timings, and
FreeRTOS task runtime and stack high-water marks. Build it from the repository
root after building the regular image.

```powershell
.\tools\build-agent.ps1 -Target VoiceFirmware -FirmwareTaskProfile
```

Keep the signed image, matching ELF and a UART log from one boot together.
The task window reports
scheduler-accounted time for the audio, network and display tasks, along with
per-core idle time. An unavailable task has no sample. Each diagnostic task
window includes the ELF digest and ESP-IDF version for mid-boot captures.
Use the sampled stage times and counts to locate delays. Codec write and I2S
read include waiting for the device. QUIC reports sampled socket readiness
wait, packet parsing and packet construction. Stage elapsed times can include
preemption. FreeRTOS runtime reports time accounted to each task. UART fault
counts cover watchdog triggers, panics, brownouts and assertions, with
multiple records possible for one failure. Capture the boot banner for
release measurements as well.
Repeat the same speech and distance for separate QUIC and BLE runs before
comparing them. Record the Wi-Fi conditions for the QUIC run.

The task profile measures task switches and covered interrupts during the
uplink stereo FIR and Opus encode calls. The probes accumulate counters in
memory and the existing frame profile queue carries the results. The report
shows the diagnostic clock span, time when the worker was switched off its
core, and covered interrupt time while it was scheduled. The residual can
include untraced interrupts and probe overhead. Use periodic rows to compare
distributions and late rows to investigate individual spikes. Compare capture
continuity with a release build to account for the overhead of the probes.

### Symbolized CPU profiling

For a function-level ranking on the watch, start the installed OpenOCD with
`openocd -f board/esp32s3-builtin.cfg` and confirm the target supports
program-counter profiling. Use the ELF from the image actually running on
the board. If profiling is available, collect a short fixed workload with
`profile 10 watch.gmon` in the OpenOCD command console. Run the Xtensa tools
from the same toolchain to resolve the samples.

```powershell
xtensa-esp32s3-elf-gprof -b -p path/to/matching/voice-watch.elf watch.gmon
```

Record the sampled core and compare frame timings with the profiler detached
to measure its effect. For task switches and waits, use a trace-enabled
diagnostic image with App Trace and SystemView.

On Windows, retain the PDBs matching Voice and the inference DLLs. Start a
CPU trace with WPR, repeat the fixed workload and save the trace locally.

```powershell
wpr -status
wpr -start CPU -filemode
# Run the fixed workload.
wpr -stop voice-cpu.etl
```

In WPA, use CPU Usage (Sampled) for function weights and CPU Usage (Precise)
for waits. GPU kernel timings come from a separate backend profiler.

## Hack and extend it

Every board's settings live in a small `devices/sdkconfig.<board>` file loaded
on top of `sdkconfig.defaults`. To add a board, copy the closest one and change
the chip, button pin, status light, and flash size.
[`devices/README.md`](devices/README.md#add-a-board) covers the details, or ask
Muse Code to do it for you.

To put your own avatar on a board's screen, plug in the board and run
`python3 tools/voice/avatar.py`. It asks your Muse to redraw its avatar as the
board's pixel avatar, checks the result, then builds and flashes it. Your avatar
stays out of git. See [`tools/voice/AVATAR_RECIPE.md`](tools/voice/AVATAR_RECIPE.md)
for how it works and for boards that need the manual steps.

To give Muse a command of its own, such as reading a sensor or switching a
relay, advertise it in `link.register` and handle it in `main/app.c`.
[`AGENTS.md`](AGENTS.md#adding-a-command) walks through it. Going the other
way, your code can ask the VM for the chat history, or read and write files
in the user's home on the VM, over Link's session, on every board:
[`AGENTS.md`](AGENTS.md#requests-to-muses-vm-from-your-code) has the routes
and limits.

To show your phone's camera on a board's screen, build it with
`VOICE_VIDEO=1 tools/voice/board.sh build <board>` and run Muse Gadgets Test
([Android](../android/musegadgetstest), [iPhone](../ios/musegadgetstest)) on a phone on the
same Wi-Fi, then open Phone camera on the board: the phone encodes H.264 or
VP8, the board decodes and draws it, 30 fps on the round 466 px boards. [`../protocols/VIDEO.md`](../protocols/VIDEO.md) explains how, and
[`AGENTS.md`](AGENTS.md#video-from-a-phone) which boards can.

[`../protocols/DEVICE.md`](../protocols/DEVICE.md) says how a gadget describes
itself to Muse: its family, its model and its usage guide.
[`../protocols/ERROR_REPORT.md`](../protocols/ERROR_REPORT.md) says what a
board tells Muse after it crashed, and how to turn that off.

To let Muse run a small app of its own on a board's screen,
build it with `VOICE_APPS=1 tools/voice/board.sh build <board>`: Muse writes a
WebAssembly app on its VM, and the board's `app.run` command loads it and runs
it in place of the face, with LVGL widgets, the buttons and touch, the chat
and the board's sensors (apps API 1.2, [`components/voice_apps/sdk/api/`](components/voice_apps/sdk/api/README.md)).
`app.install` keeps an app on the board, for its launcher (Apps, in Settings).
[`components/voice_apps/sdk/README.md`](components/voice_apps/sdk/README.md) shows how to write one and how to ask Muse
for one, and [`AGENTS.md`](AGENTS.md#webassembly-apps) how it works.

For local Voice, build with `idf.py -B build-device-apps -DVOICE_DEVICE_APPS=ON build` and use [the USB app loader](tools/voice/app.py).

To work on the UI without a board, use the
[`simulator/`](simulator/README.md) desktop preview. It runs the production UI
and avatar renderer in a 412 x 412 SenseCAP Watcher window, supports mouse and
keyboard input, and can render scripted screenshots without a display server.

On full-size LVGL displays at least 400 pixels wide, turning the speaker off
shows replies in the original pixel caption font at twice its normal size
(always on such boards without a speaker; not on boards with rim controls,
such as the StopWatch). The text is centred beneath the smaller avatar;
turning the speaker back on restores the compact captions. Live-call captions keep the latest whole words
visible when the larger text fills the reading area.

On PSRAM boards with the LVGL touchscreen UI, Muse's text-option questions
open a scrollable picker. Tap one answer to send it as a follow-up message;
the subsequent reply uses the normal caption path. The picker stays inside
round displays, and repeated taps cannot submit the same question twice.
See [reply option selection](docs/reply-option-selection.md) for supported
prompts, USB diagnostics, validation, and the current server limitation on
synchronizing selected-button state with the phone.

To enable hands-free activation with "Hey, Jarvis!" on the Waveshare 1.75C,
build with `tools/build-agent.ps1 -Target VoiceFirmware -FirmwareWakeWord`.
On the watch, enable **Settings > Sound > Wake word** and keep voice
detection on. Return to the watch face to use the phrase while the display
is awake or asleep. While listening, the microphone stays powered when the
display sleeps, which reduces battery life.
[`components/voice_wakeword/README.md`](components/voice_wakeword/README.md)
has the details and costs.

Wake-word listening is opt-in. The model runs on the watch with TensorFlow
Lite Micro and ESP-NN. The [model card](components/voice_wakeword/models/README.md)
records the embedded weights and detector settings.

Replies from Muse are text: push-to-talk sends your voice note, Muse
transcribes it and answers in writing, and boards with a screen show the
answer as captions (Voice PE and reSpeaker Lite replies show up in the Muse app).
On boards with the full UI other than the Watcher, voice notes require a
600 ms button hold and at
least 500 ms of audio captured during that hold before uploading starts.
Pre-roll and the release tail are preserved in accepted notes but do not count
toward either minimum. These checks measure duration, not whether speech is
present; a shorter press shows "Hold longer to talk". A press that wakes the
screen only wakes it unless it is held long enough for a note. With live calls,
a tap released within 300 ms still starts a call on boards other than the
StopWatch. The Watcher keeps its existing wheel click/hold gesture. Buffering
the hold costs about 5 KB more internal RAM on boards without PSRAM, and about
19 KB more PSRAM on the others.

Two things you can change:

- **Shorter answers.** Ask for them in the message itself, such as "Answer in
  one sentence."
- **Spoken answers.** Send each reply's text to a text-to-speech API of your
  choice and play the audio it returns. On boards with PSRAM, `start_tts` in
  [`components/voice/voice_chat_session.cpp`](components/voice/voice_chat_session.cpp)
  is the spot: it has the reply text, and the MP3 decoder, speaker and volume
  are already wired up there.

To talk with Muse live instead (experimental), turn on "Live voice calls with
Muse" under Muse in `idf.py menuconfig` (`CONFIG_VOICE_REALTIME_VOICE`). It's
offered on boards with the full UI and PSRAM and on the Voice PE and reSpeaker
Lite. The DevKitC-1 and other boards without a mic and speaker don't have it,
and builds without it don't change. With it on:

- **StopWatch:** hold yellow to talk or interrupt playback; release to let Muse
  answer without ending the call. A capture tail of up to 120 ms preserves the
  last syllable. Tap blue to hang up. With calls built in, yellow is the talk
  button and blue the speaker button (mute outside a call), the other way round
  from builds without them; red stays power. Use **Settings > Sound > Voice notes** for
  the old note-and-text mode. Interrupting playback does not cancel detached
  background work, whose results may arrive later.
- **Other boards:** tap the talk button to start a call, press again to hang up;
  holding still sends a voice note. The mic is off while Muse talks, except on
  the Voice PE when its audio chip reports echo cancellation. ESP32-S3 boards
  with enough PSRAM can opt into [software echo cancellation](docs/software-aec.md)
  to allow hands-free interruption during playback.
- A call also ends when Muse ends it, after 45 seconds of quiet (not counting
  time Muse is still working on something), or after 15 minutes. Muse may not
  hang up by itself when it says goodbye: press to end the call. If the
  connection drops mid-call, the gadget ends that call on Muse when it
  reconnects (not after a power loss or restart: Muse ends it a minute or so
  later).
- On the Voice PE, the mute switch hangs up, and nothing the mic picked up
  after it went on is sent.
- Muse doesn't say hello unless you turn that on
  (`CONFIG_VOICE_REALTIME_VOICE_GREETING`).
- The Muse VM has to accept voice calls from the gadget.

A few things worth knowing:

- Your SDK token ships inside the firmware, or sits in NVS if you set it over
  serial, so treat it as an identifier rather than a password. If it leaks,
  revoke it on gadgets.muse.ai, generate a new one, and rebuild or send the
  new one over serial.
- **We strongly recommend enabling NVS encryption** if your board supports it.
  NVS stores Wi-Fi/proxy credentials and device tokens in flash; without encryption,
  anyone with physical access to the board can read them. Enable it with
  `CONFIG_HOMEHUB_NVS_ENCRYPTION` in `idf.py menuconfig` (under "ESP32 Device
  SDK"). The encryption key is derived from an HMAC key in eFuse, which is
  generated automatically on first boot if the eFuse block is available.
- The local Voice profile sets its firmware version in
  `devices/sdkconfig.local-voice-175c` and disables over-the-air updates.
  Other profiles default to `999.0.0` and can set a version with
  `idf.py -DPROJECT_VER=1.0.0 build`. Set `CONFIG_HOMEHUB_OTA_ENABLED` in
  `idf.py menuconfig` to control over-the-air updates.
- Each build keeps its generated settings in its build directory
  (`build/sdkconfig`). If you change `sdkconfig.defaults` or a board file,
  delete the build directory so the change takes effect.
- Builds are signed with the included development key and never turn on
  Secure Boot, so you can reflash your board as often as you like.

### Toggle voice-note recording

Boards with a talk button normally record while it is held. For hands-free
recording, set `CONFIG_VOICE_REALTIME_VOICE=n` and
`CONFIG_VOICE_VOICE_NOTE_TOGGLE=y` in the build's `sdkconfig` or enable the
option in `idf.py menuconfig`. The optional
[`sdkconfig.voice-voice-note-toggle`](devices/sdkconfig.voice-voice-note-toggle)
overlay can be loaded after the Muse and board overlays.

Press the talk button once to record, release it and speak, then press again
to send. Releasing the first press does not send the note. A press that wakes
the display only wakes it. A note shorter than 500 ms isn't sent ("Record a
longer note"), and the normal 15-second limit still applies. While a note
records, the other buttons don't open the menu or sleep the screen. Replies
use the existing text-caption path. This option does not add TTS or
enable live voice calls, and is off by default for every board. It isn't
available on the SenseCAP Watcher (a short wheel click sleeps) or on
e-paper boards with the FreeInk UI.

### Latest reply on the Waveshare 1.75C

With `CONFIG_VOICE_LATEST_REPLY` (on by default for the 1.75C), swipe right
from Main to reread the latest answer received by the gadget. Scroll vertically;
swipe left to return. The same three bottom dots indicate Latest reply, Main,
and Settings on all three screens. The reader uses the main screen's pixel
caption font. While reading, a floating
**New reply ↓** button scrolls smoothly to the top of a newer answer. Returning
from Main preserves the displayed answer and its scroll position. Completed
messages from one gadget turn are joined together.

The answer survives screen sleep and clears on reboot. Empty or failed requests
keep the preceding answer. This is local reply retention, not server chat history.
The combined answer is capped at 32 KiB, ending in `...` if cut.
It uses PSRAM: eight 32 KiB receiver slots, a 32 KiB saved answer, a 32 KiB display
snapshot, plus LVGL layout memory. The new-reply animation temporarily needs
one extra 32 KiB snapshot while both answers are on screen. It does not write
conversation text to flash.
Screenshot builds also accept `>ui=reply`, `>ui.reply=down`, and `>ui.reply=new`
on the USB console for repeatable on-device checks. `>ui.reply=test-long` replaces
the saved answer with an oversized synthetic reply; `>ui.reply=end` scrolls to
the end to check truncation. These commands are disabled in normal builds.

## Tests

The tests run on your computer, with no board attached:

```sh
python3 -m unittest discover -s tests -p 'test_*.py'
```

Run `idf.py build` once first so the downloaded components are in place.
The loopback proxy/TLS tests also use the OpenSSL CLI and development library
(`openssl` with `pkg-config` on macOS; `openssl libssl-dev pkg-config` on Debian
or Ubuntu). They compile the production transport with a host ESP-TLS substitute
using real TLS, verify SNI/certificates, and exercise HTTP/SOCKS5 handshakes,
authentication, refusals, timeouts and direct local connections.

Two crypto tests are skipped unless the host has what they need. Install the
host Mbed TLS library (`brew install mbedtls pkgconf` on macOS,
`apt-get install libmbedtls-dev pkg-config` on Debian or Ubuntu), and run the
tests from a terminal where you ran ESP-IDF's `export.sh`, which sets
`IDF_PATH`. The last line of the output shows `skipped=` if any were left out.

## Community

Meet other hackers who are building and customizing Muse gadgets in our
community [Discord](https://discord.gg/3bhjCkZdd6). Get inspired, support each
other, and share what you make.

## License

The ESP32 Device SDK is licensed under the Apache License, Version 2.0, found
in [`LICENSE`](../LICENSE), except for these third-party files, which keep
their upstream licenses:

- [`components/minimp3/include/minimp3.h`](components/minimp3), the MP3
  decoder, is CC0-1.0. See [`components/minimp3/LICENSE`](components/minimp3/LICENSE).
- [`main/pixel_font.c`](main/pixel_font.c), the Adafruit GFX font, is
  BSD-2-Clause, as its header says.
- [`components/voice/boards/ostb_echoear_display_init.h`](components/voice/boards/ostb_echoear_display_init.h),
  the ST77916 panel initialization table from 78/xiaozhi-esp32, is MIT, as its
  retained upstream notice says.
- [`main/epd_ssd1677.c`](main/epd_ssd1677.c), the reTerminal Sticky SSD1677
  driver based on the Seeed-reTerminal-E10xx-Firmware refresh sequence (the
  Sticky's Link status profile), is MIT and retains the source's copyright and
  license notice.
- [`main/uc8179_gray4_lut.h`](main/uc8179_gray4_lut.h) adapts the Seeed_GFX2
  UC8179 four-gray waveforms and retains the MIT license and copyright notice.
- [`main/epd_it8951.c`](main/epd_it8951.c), the reTerminal E1003 IT8951
  driver with command framing and one-bit and four-bit modes adapted from Seeed_GFX2, is
  MIT and retains the source's copyright and license notice.
- The SSD1681 initialization sequence and waveform LUT in
  [`main/epd_ssd1681.c`](main/epd_ssd1681.c), the Waveshare 1.54" V2
  e-paper driver, are from Waveshare's XiaoZhi V2 source for the board
  (78/xiaozhi-esp32 with Waveshare's board), which is MIT. See
  [`devices/licenses/xiaozhi-esp32.txt`](devices/licenses/xiaozhi-esp32.txt).
- The ST7789 tuning table in
  [`components/voice/boards/board_atk_dnesp32s3_box2.c`](components/voice/boards/board_atk_dnesp32s3_box2.c),
  from 78/xiaozhi-esp32's ATK-DNESP32S3-BOX2 board, is MIT. See
  [`devices/licenses/xiaozhi-esp32.txt`](devices/licenses/xiaozhi-esp32.txt).
- The ST77916 initialization sequence in
  [`components/voice/boards/waveshare_s3_185c/st77916_init_185c.h`](components/voice/boards/waveshare_s3_185c/st77916_init_185c.h),
  from 78/xiaozhi-esp32's Waveshare ESP32-S3-Touch-LCD-1.85C board, is MIT.
  See [`devices/licenses/xiaozhi-esp32.txt`](devices/licenses/xiaozhi-esp32.txt).
- The JD9853A initialization sequence in
  [`components/voice/boards/board_seeed_xiao_s3_147.c`](components/voice/boards/board_seeed_xiao_s3_147.c),
  adapted from Seeed-Studio/Seeed_GFX2, is MIT. See
  [`devices/licenses/Seeed_GFX2.txt`](devices/licenses/Seeed_GFX2.txt).
- The GC9107 initialization sequence in
  [`components/voice/boards/board_m5stack_atoms3.c`](components/voice/boards/board_m5stack_atoms3.c),
  from M5GFX's `Panel_GC9107` (LovyanGFX), is FreeBSD. See
  [`devices/licenses/LovyanGFX.txt`](devices/licenses/LovyanGFX.txt).
- The AXS15231B initialization sequence in
  [`components/voice/boards/board_guition_jc3248w535.c`](components/voice/boards/board_guition_jc3248w535.c),
  Arduino_GFX 1.4.9's `axs15231b_init_operations`, is BSD-2-Clause. See
  [`devices/licenses/Arduino_GFX.txt`](devices/licenses/Arduino_GFX.txt).
- [`components/esp_lcd_gc9107`](components/esp_lcd_gc9107), Espressif's GC9107
  panel driver 2.0.0 from the ESP Component Registry with one change to build
  on ESP-IDF 6, is Apache-2.0 under Espressif's copyright. See
  [`components/esp_lcd_gc9107/license.txt`](components/esp_lcd_gc9107/license.txt).
- [`components/voice/boards/viewe_smartring_display_init.h`](components/voice/boards/viewe_smartring_display_init.h),
  the SmartRing-Plus panel initialization table from VIEWE's BSP, is
  Apache-2.0 under VIEWE's copyright, as its header says.
- [`components/voice/boards/waveshare_s3_185b_init.h`](components/voice/boards/waveshare_s3_185b_init.h),
  the Waveshare 1.85B panel initialization tables from Waveshare's BSP, is
  Apache-2.0, as its header says.
- The CO5300 initialization sequence in
  [`components/voice/boards/board_esp_mosaico.c`](components/voice/boards/board_esp_mosaico.c),
  the vendor init from Espressif's ESP-Mosaico BSP, is Apache-2.0 under
  Espressif's copyright, as the file's header says.
- [`components/voice/fonts/`](components/voice/fonts/), the caption and
  button-menu fonts, are subsets of GNU Unifont (SIL OFL 1.1, or GPL-2.0+ with
  the font embedding exception), Noto Sans SC (SIL OFL 1.1) and Montserrat
  Medium (SIL OFL 1.1); see its README.
- [`components/voice/fonts/voice_font_emoji_16.c`](components/voice/fonts/voice_font_emoji_16.c),
  the captions' emoji (`CONFIG_VOICE_EMOJI`), are 190 Twemoji v16.0.1 graphics
  by Twitter, Inc, jdecked and other contributors, scaled to 16 px: CC-BY 4.0.
  See [`components/voice/fonts/LICENSE-twemoji.txt`](components/voice/fonts/LICENSE-twemoji.txt)
  and its README.
- [`main/fonts/epaper_154g_caption_font.h`](main/fonts/epaper_154g_caption_font.h),
  the Waveshare 1.54G's reply font, is a subset of GNU Unifont 16.0.04 (SIL OFL
  1.1, or GPL-2.0+ with the font embedding exception); see
  [`main/fonts/README.md`](main/fonts/README.md).
- [`components/voice/eink/fonts/`](components/voice/eink/fonts/), the e-ink UI's
  fonts, are subsets of Montserrat (SIL OFL 1.1), unscii (public domain) and
  Font Awesome 5 Free (SIL OFL 1.1); see its README.
- [`components/tinyh264/src`](components/tinyh264), the H.264 decoder, is the
  Android Open Source Project's (via udevbe/tinyh264), Apache-2.0 under its
  copyright. See [`components/tinyh264/LICENSE`](components/tinyh264/LICENSE).
- [`components/libvpx_vp8/src`](components/libvpx_vp8), the VP8 decoder, is
  libvpx v1.16.0's, trimmed: BSD-3-Clause under the WebM Project authors'
  copyright, with Google's patent grant. See
  [`components/libvpx_vp8/LICENSE`](components/libvpx_vp8/LICENSE) and
  [`PATENTS`](components/libvpx_vp8/PATENTS).
- libwebp v1.6.0's WebP decoder, built in with the opt-in avatar sync
  (`CONFIG_VOICE_AVATAR_SYNC`) from a pinned archive fetched at build time
  ([`cmake/avatar_webp.cmake`](cmake/avatar_webp.cmake)), is BSD-3-Clause
  under Google's copyright, with Google's patent grant. See
  [`licenses/libwebp.txt`](licenses/libwebp.txt).
- [`components/voice_wakeword/models/hey_jarvis.tflite`](components/voice_wakeword/models)
  is distributed under Apache-2.0 by ESPHome. See the
  [model card](components/voice_wakeword/models/README.md) for attribution.

ESP-IDF components fetched at build time (into `managed_components/`) are
under their own licenses. For the opt-in wake word these are
`espressif/esp-tflite-micro` and `espressif/esp-nn` (Apache-2.0) and
`esphome/esp-micro-speech-features`, TensorFlow Lite Micro's microfrontend
(Apache-2.0; its kissfft files BSD-3-Clause); builds without the wake word
don't fetch them.
