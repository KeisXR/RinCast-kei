# RinCast Streamer for macOS

Streams your Mac's displays and sound to the RinCast headset app (Meta Quest, PICO), with the
headset's controllers as mouse and keyboard. Desktop only: there is no PC VR on macOS.

You can connect directly to your Mac on its own, or **add your Mac as a sub-screen inside
Desktop Mode while connected to your Windows PC** (including while SteamVR is running). When
connected to both, clipboard text syncs between Windows and Mac, shortcuts switch to Command
keys when interacting with your Mac, and Mac system audio mixes into the headset alongside your
Windows PC's audio.

It uses the same streamer core as Windows: pairing and approval of headsets, settings, account,
adaptive bitrate, loss recovery and frame pacing (`pc/streamer/src`). Only what touches macOS is
in `pc/streamer/src/platform/mac`:

- **Capture:** ScreenCaptureKit, with the cursor drawn in, at each display's real pixels (a
  Retina display's backing resolution, so text stays sharp), plus live display hotplug updates.
- **Encoding:** VideoToolbox in hardware, HEVC (10-bit where the Mac has it) or H.264, no
  B-frames, keyframes only when the headset needs one.
- **Sound:** ScreenCaptureKit's system audio (macOS 13 or later), as 48 kHz Opus like on
  Windows. The headset's microphone has no virtual device to go to on a Mac yet.
- **Mouse, keyboard and clipboard:** CGEvents with double/triple-click timing, modifier carry-over,
  and NSPasteboard text sync. The headset sends Windows virtual-key codes; they map to the Mac's
  key positions, and the menu bar / virtual keyboard / shortcuts adapt to macOS automatically.

`platform/posix` holds what macOS and Linux share (HTTP through libcurl, system helpers).

## Running it

Each release has `RinCast-<version>-macos-universal.zip`: one `RinCast Streamer.app` bundle for
Apple Silicon and Intel Macs, this README and the licence texts.

1. Unzip `RinCast-<version>-macos-universal.zip`.
2. Move `RinCast Streamer.app` to `/Applications` (or keep it anywhere).
3. The binary is **not code-signed or notarised** (that needs a paid Apple Developer ID), so macOS
   may quarantine downloads until you clear the quarantine attribute once:

   ```bash
   xattr -dr com.apple.quarantine "RinCast Streamer.app"
   ```

4. Open `RinCast Streamer.app`. A RinCast icon appears in the **menu bar** at the top of your screen
   with connection status, quick toggles, permissions links, trusted headsets, and native approval
   alerts when a new headset asks to connect.

You can also run the binary inside the bundle in Terminal CLI mode (`--cli`), for SSH or headless
setups:

```bash
"RinCast Streamer.app/Contents/MacOS/RinCast Streamer" --cli
```

Settings and keys are stored in `~/Library/Application Support/RinCast`.

### Permissions

On the first run macOS asks for two permissions for `RinCast Streamer.app`:

1. **Screen Recording** (System Settings > Privacy & Security > Screen Recording), to capture the
   displays and system audio. Restart RinCast Streamer after granting it.
2. **Accessibility** (System Settings > Privacy & Security > Accessibility), for the headset's
   mouse and keyboard.

You can check or open both pages directly from the RinCast menu bar icon.

## Building

Requirements: macOS 12.3 or later (13 for sound), the Xcode Command Line Tools
(`xcode-select --install`) and CMake 3.22 or later.

```bash
scripts/build-mac.sh              # universal .app + dist/RinCast-<version>-macos-universal.zip
scripts/build-mac.sh --test       # also runs the shared core tests
```

or with CMake directly:

```bash
cmake -S pc/mac -B build-mac -DCMAKE_BUILD_TYPE=Release
cmake --build build-mac --parallel
open "build-mac/RinCast Streamer.app"
```

## Using your Mac alongside Windows in RinCast

1. Connect the headset to your Windows PC as usual, and open **RinCast Streamer.app** on your Mac
   on the same local network.
2. In the headset, open **Dock → Screens** (or **Menu → PCs**) and choose **Add screen** next to
   your Mac.
3. Approve the headset on the Mac prompt (**Always Allow**).
4. Your Mac's displays appear alongside your Windows monitors in 3D space. With **Auto-reconnect
   sub-screens** on, the headset reconnects your Mac automatically next time you connect to your
   Windows PC.
