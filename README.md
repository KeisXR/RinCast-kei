# RinCast

[日本語で読む](#このフォークの主な変更) · [English](#fork-highlights) · [Build this fork](#building-from-source) · [Official releases](https://github.com/TheReal-Flo/RinCast/releases)

> [!NOTE]
> **KeisXR による非公式フォークです。** [公式版](https://github.com/TheReal-Flo/RinCast)は
> TheReal-Flo と RinCast コントリビューターの皆さんが開発しています。このフォーク固有の不具合は公式リポジトリへの報告をお控えください。
>
> **This is KeisXR's unofficial fork.** [TheReal-Flo and the RinCast contributors](https://github.com/TheReal-Flo/RinCast)
> develop the original project. Please use upstream [Issues](https://github.com/TheReal-Flo/RinCast/issues)
> and [Pull Requests](https://github.com/TheReal-Flo/RinCast/pulls) only for the official version.

## このフォークの主な変更

Windows で SteamVR を起動したまま、別の PC や Mac の画面を VR 空間に並べて操作できます。
ゲームを背景に残して日本語で返信したり、作業を終えてすぐゲームに戻ったりできます。

以下は[公式版 `2f7f39b`](https://github.com/TheReal-Flo/RinCast/commit/2f7f39b92160d74d0f054b21eb0fb056803e3a3f)から
[本フォークの `main`（`1dce19e`）](https://github.com/KeisXR/RinCast-kei/commit/1dce19ef4818ac2cd7e17ac21338d9c34ac48d33)までの変更です。
試すには、このフォークから[ヘッドセットアプリと PC 用 Streamer をビルド](docs/BUILDING.md)してください。

| 機能 | できること |
|---|---|
| 複数の PC・Mac | メイン 1 台とサブ最大 3 台を同時接続。クリップボードのテキストを相互に同期し、音声をミックスできます。サブ端末の自動再接続や音量調整にも対応します。 |
| 画面配置 | 画面のどこでもグリップで掴み、スティックで距離や大きさを調整。水平に揃えたり、画面の端を吸着させてまとめて移動・拡大縮小したりできます。 |
| 配置の保存 | 位置・向き・大きさ・曲率・表示状態を PC ごとに記憶。再接続やリセンター後も配置を保ち、非表示のモニターは配信を停止します。 |
| VR とデスクトップ | 左メニューを 2 回押すと切り替わります。作業中はゲーム内の手を固定でき、任意で VR 映像を背景に表示できます。背景の帯域は 4〜30 Mbps で、ぼかしも調整できます。 |
| 日本語入力 | 仮想キーボードで「日本語 ローマ字」を選び、「PCのIMEで変換」をオンにします。PC の日本語 IME を使って、Space キーで漢字に変換し、Enter キーで確定できます。 |
| マウス・コントローラー | トリガーの誤ドラッグを抑え、モニターをまたいでドラッグできます。静止したレーザーの自動スリープと、触れていないスティックのドリフト抑制にも対応。 |
| ドックと操作 | 何もない場所をクリックしてドックを呼び出し、音量・マイク・画面・OS 別ショートカットを操作。X／A の短押しで戻る／進む、長押しでキーボードを表示・非表示にできます。 |
| デスクトップ画質 | Windows の HDR 映像を SDR に変換し、明るさ・コントラスト・シャープネスを調整できます。解像度・回転・HDR の変更やモニターの抜き差しにも追従します。 |
| マイク | RNNoise によるノイズ抑制を追加し、標準音量を 6 dB 下げました。音声のデコードとノイズ処理は通信処理から分離しています。 |
| macOS | [メニューバーアプリ](pc/mac/README.md)から接続を承認し、権限設定を開けます。Mac を操作するとショートカットが Command キーに切り替わります。Mac はデスクトップ配信専用です。 |
| Windows の管理者権限 | 任意の [RinCast Helper](docs/FEATURES.md#rincast-helper-administrator-windows) で管理者権限のアプリを操作できます。初期設定はオフです。LocalSystem で動作するため、信頼できる個人専用 PC でのみ有効にしてください。UAC 画面は表示できません。 |

### VR 配信と長時間プレイ

- **映像処理**　画面周辺の解像度調整と色変換を統合し、変換とエンコードを並列化。AMD AMF の低遅延設定と、ヘッドセット側でデコード待ちのフレームを管理する処理も見直しました。
- **トラッキング**　Dual-Pose では、通信の遅れに備えて予備の姿勢情報を先に送り、描画直前に最新の姿勢情報を送ります。
- **安定性**　SteamVR とのフレーム同期、パケットの順序入れ替わりへの対応、デコーダーが詰まった際の復帰処理を見直しました。Quest では発熱に応じて CPU・GPU の性能設定を個別に調整します。
- **画質と計測**　VR 中にビットレートを変更でき、左右スティックの同時長押しで性能表示を切り替えられます。AV1・10 ビット映像の色処理を修正し、機器が提示する高リフレッシュレートにも対応しました。

遅延や FPS への効果は機器や通信環境によって異なります。公式版との実機比較値は掲載していません。

**開発中（上記の `main` には未統合）**　日本語の句読点・修飾キーの入力、曲面 UI の OpenXR レイヤー描画、コントローラーのスリープ時の認識、通信状況に応じたビットレート調整を改良中です。

## Fork highlights

Keep SteamVR running on Windows while you work with other PCs and Macs in the same VR space.
You can keep the game visible behind your screens, reply in Japanese, then jump back into VR.

These changes cover [upstream `2f7f39b`](https://github.com/TheReal-Flo/RinCast/commit/2f7f39b92160d74d0f054b21eb0fb056803e3a3f)
through [this fork's `main` at `1dce19e`](https://github.com/KeisXR/RinCast-kei/commit/1dce19ef4818ac2cd7e17ac21338d9c34ac48d33).
To try them, [build the headset app and PC streamer](docs/BUILDING.md) from this fork.

| Feature | What you can do |
|---|---|
| Multiple PCs and Macs | Connect one primary computer and up to three others. Reconnect automatically, sync clipboard text both ways, mix audio and adjust the volume of the additional computers. |
| Screen placement | Grip a screen anywhere and use the stick to change its distance or size. Snap screens level or join their edges to move and resize them as a group. |
| Saved layouts | Keep position, orientation, size, curvature and visibility per PC across reconnects and recentering. Hidden monitors stop streaming. |
| VR and desktop | Double-press the left menu button to switch. Keep your hands still in the game while you work, and optionally show the live game behind your screens at 4–30 Mbps with adjustable blur. |
| Japanese input | Choose Japanese romaji on the virtual keyboard and enable **Convert with the PC's IME**. Press Space to convert text to kanji and Enter to confirm. |
| Mouse and controllers | Drag across monitors with fewer accidental drags when clicking. Resting lasers can sleep automatically, and you can suppress stick drift when your thumbs are off the sticks. |
| Dock and shortcuts | Click empty space to bring up audio, microphone, monitor and OS-specific controls. Tap X to go back or A to go forward. Hold either button to toggle the keyboard. |
| Desktop picture | Tone-map Windows HDR to SDR and adjust brightness, contrast and sharpening. Screens follow resolution, rotation and HDR changes as well as monitor connections and disconnections. |
| Microphone | Use RNNoise to reduce background noise. The default mic level is 6 dB lower, and decoding and noise suppression run separately from network reception. |
| macOS | Approve connections and open permission settings from the [menu bar app](pc/mac/README.md). Shortcuts switch to Command on a Mac. Macs stream desktops only. |
| Windows administrator access | The optional [RinCast Helper](docs/FEATURES.md#rincast-helper-administrator-windows) lets you control elevated apps. It runs as LocalSystem and is off by default. Enable it only on a trusted PC you use alone. UAC prompts remain invisible in the headset. |

### VR streaming and long sessions

- **Video processing** combines foveation and color conversion in one pass and overlaps conversion with encoding. Other changes tune AMD AMF for low latency and adjust how the headset queues frames for decoding.
- **Dual-Pose tracking** sends a backup pose early in case of network delays, then a fresh pose just before rendering.
- **Stability improvements** cover SteamVR frame timing, out-of-order packets and recovery from decoder stalls. Quest CPU and GPU performance settings respond separately to thermal limits.
- **Video controls** let you adjust bitrate during VR and toggle performance stats by pressing and holding both thumbsticks. The fork also fixes AV1 and 10-bit color handling and offers higher refresh rates when the headset reports them.

Latency and frame rates depend on your hardware and network. This summary includes no comparative device benchmarks.

**Work in progress** beyond the `main` revision above includes fixes for Japanese punctuation and modifier keys, OpenXR layers for curved UI, controller recognition during sleep and adaptive bitrate tuning.

## RinCast overview

RinCast is a free, open-source way to use your Windows PC from a Meta Quest 3 or a PICO 4.
See and control all of your monitors in an immersive space, and play PC VR games
through SteamVR. There's no subscription and no store purchase.

- **Desktop:** every monitor as its own floating, curved or flat screen, controlled with the controllers and a virtual keyboard.
- **PC VR:** SteamVR sees a headset and Touch controllers, and you can launch your Steam VR games from the headset. OpenXR games run through SteamVR; a separate OpenXR runtime is not in this release.
- **Video:** hardware-encoded H.264, HEVC or AV1 with NVENC, AMF or Media Foundation.
- **Private:** every packet is encrypted, and stream traffic always goes directly between your headset and your PC.
- **No account needed at home:** PCs on the same network appear automatically. An optional account lets you connect from other networks.

## Requirements

- Windows 10 or 11, 64-bit, with an NVIDIA, AMD or Intel GPU that can encode video.
- Or a Mac with macOS 12.3+ (13+ for system audio). The [macOS streamer](pc/mac/README.md)
  supports desktop streaming only.
- [Microsoft Edge WebView2 Runtime](https://developer.microsoft.com/microsoft-edge/webview2/) (already included with Windows 11 and most Windows 10 PCs).
- Meta Quest 3, Quest 3S, Quest Pro or Quest 2, with [developer mode](https://developers.meta.com/horizon/documentation/native/android/mobile-device-setup/) on to install the app.
  PICO 4 and PICO 4 Ultra work with the same app (not tested on a PICO yet): turn on USB debugging
  under **Settings > General > About** (tap **Software Version** seven times), then
  **Developer > USB Debug**.
  The Quest 1 needs its own build, `RinCast-<version>-quest1.apk` (not tested on a Quest 1 yet).
  The Samsung Galaxy XR runs the standard build (not tested on one yet): turn on developer options
  and USB debugging, and allow hand tracking when RinCast asks.
  The Steam Frame has an experimental native app, built from source for now: see
  [headset/linux](headset/linux/README.md).
- For VR games: Steam and SteamVR.
- A good network: the PC on Ethernet and the headset on 5 GHz or 6 GHz Wi-Fi works best.

## Quick start

These steps use the official releases. For the fork features above, use [builds from this repository](#building-from-source).

1. Download `RinCast-<version>-Setup.exe` and `RinCast-<version>.apk` from the official [releases page](https://github.com/TheReal-Flo/RinCast/releases).
2. Run `RinCast-<version>-Setup.exe`. Windows asks for administrator rights. (Without it: unpack
   `RinCast-<version>-windows-x64.zip`, right-click `install.ps1` and choose **Run with PowerShell**.)
3. Install the app on the headset: `adb install -r RinCast-<version>.apk`, or use a sideloading tool such as SideQuest.
4. On the headset, open **RinCast** from your apps (on the Quest under **Unknown Sources**).
5. Choose your PC from the list, and select **Allow** on the PC the first time.

The installer opens the firewall for Private and Domain networks. If Windows has your
network set as Public, RinCast Streamer's Home page says so: either set the network to
Private in Windows, or turn on **Allow headsets on Public networks** under General. On a
Public network anyone nearby can then see this PC in RinCast and ask to connect; a new
headset still has to be allowed on the PC. To remove RinCast, use **Settings > Apps >
Installed apps** in Windows.

The release isn't code-signed yet, so Windows SmartScreen may warn you about the
files.

**On a Mac**, use the macOS package and headset APK from the same release. For this fork's
menu bar app, see the [macOS setup and permissions guide](pc/mac/README.md).

## Audio

RinCast streams PC audio to the headset, and can send the headset's microphone to
the PC. It needs virtual audio devices for the full experience. The **Audio
devices** setting in the streamer has three modes:

| Mode | When | What you get |
|---|---|---|
| **Steam's streaming devices** | Default for releases | PC audio and the microphone, through "Steam Streaming Speakers" and "Steam Streaming Microphone". |
| **RinCast's own driver** | Only with a signed driver package | The same, through "RinCast Speaker" and "RinCast Microphone". |
| **Default devices** | No virtual devices needed | PC audio from your normal playback device, without a microphone. |

Releases don't include the RinCast driver because Windows won't load a kernel
driver without Microsoft's signature. Steam's devices come with Steam; see
[how to install them](docs/BUILDING.md#audio-modes).

## Connecting with a USB cable

On Horizon OS 2.5 or later, a USB-C cable can take the place of Wi-Fi: no wireless
interference, and a USB 3 cable carries more than any Wi-Fi.

1. On the Quest, turn on **General > USB cable**, and plug the headset into the PC.
2. The headset asks once whether RinCast may use the cable. Allow it.
3. The PC appears under **PCs** as "USB cable". Choose it.

Windows treats the cable as an unknown network, which it sets as Public. RinCast Streamer's
Home page then offers **Allow the USB cable**, which opens the firewall for that one cable and
nothing else. Windows 11 recognizes the headset by itself; Windows 10 may not.

## PICO Motion Trackers

On a PICO, **VR quality > Body tracking** sends PICO Motion Trackers to SteamVR as trackers, the
way Quest body tracking does. Pair the trackers in PICO's Motion Tracker app first. The trackers
don't tell where they're worn, so RinCast decides the first time it sees each one: on the floor a
foot, at knee height a knee, higher up the waist or the chest. Turn **Body tracking** on while
standing up straight; turn it off and on again after moving a tracker. Where the headset can
estimate the whole body from the trackers instead, the setting does that, and **Calibrate** opens
PICO's calibration.

## Connecting through a VPN, without an account

If both devices are on the same VPN, such as Tailscale, ZeroTier or WireGuard, you don't need
an account:

1. Turn the VPN on, on the PC and on the Quest.
2. RinCast Streamer's **Home** page lists the PC's VPN address.
3. On the Quest, choose **Enter PC address** and type it in. The PC then appears under **PCs**.

When the local network and the VPN both reach the PC, RinCast uses the local network. If
Windows has the VPN's network set as Public, turn on **Allow headsets on Public networks**
under **General**, or set it to Private.

## Connecting from other networks

Sign in to the same RinCast account in the streamer (**Account** tab) and on the
headset. The headset shows a short code that you confirm on your PC or phone.
The server only introduces your devices: the stream still goes directly between
them, over IPv6, a hole-punched connection or a router port mapping.

You can run your own server. See [server/README.md](server/README.md).

## Not in RinCast yet

Compared with [Virtual Desktop](https://www.vrdesktop.net/), these are still missing.
[docs/FEATURES.md](docs/FEATURES.md) lists what RinCast already does.

**Built, but not tested on a headset yet** (off by default where they're settings)

- Frame generation, like Synchronous Spacewarp (SSW)
- Upscaling on the headset, like Snapdragon Game Super Resolution
- Body tracking as SteamVR trackers, and PICO Motion Trackers
- Hand and finger tracking in PC games
- Face and eye tracking for VRCFaceTracking
- Foveated encoding that follows the eyes
- Matching SteamVR's resolution
- The USB cable connection
- Everything on PICO headsets, the Quest 1, the Galaxy XR and the Steam Frame

**Picture and smoothness**

- A sharpening slider for VR games (available for desktop screens)
- Fixed foveated encoding on AMD and Intel GPUs (it's NVENC only for now)
- A very high bitrate H.264 mode, like H.264+
- Gamma, vibrance and video range controls

**Tracking**

- A stage tracking option for mixed setups with real trackers

**Games**

- An OpenXR runtime that doesn't need SteamVR
- Oculus Rift games
- Launching non-Steam games from the headset
- Xbox gamepad emulation

**Passthrough**

- Passthrough over a running VR game, with adjustable opacity
- Hands-only passthrough, a desk portal and tracked keyboards

**Video and desktop**

- 3D side-by-side video on the desktop screen
- Playing local video files on the headset
- Streaming a single window or app instead of a whole monitor

**Platforms**

- Headsets other than Meta Quest, PICO, the Samsung Galaxy XR and the Steam Frame
- A ready-made Steam Frame download (it's built from source for now)
- Streaming from Linux. Desktop streaming is planned first; PC VR on Linux would go through
  a Monado-based runtime, the way WiVRn does it, because SteamVR on Linux can't hand frames to
  a driver.

## Building from source

See [docs/BUILDING.md](docs/BUILDING.md). In short:

```powershell
scripts\build-all.ps1           # builds everything into dist\
```

## Documentation

- [docs/FEATURES.md](docs/FEATURES.md): what's implemented and what isn't.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): how the pieces fit together.
- [docs/PROTOCOL.md](docs/PROTOCOL.md): wire protocol.
- [docs/BUILDING.md](docs/BUILDING.md): toolchains, building, testing, signing and releasing.
- [server/README.md](server/README.md): running the account server.
- [CONTRIBUTING.md](CONTRIBUTING.md) and [SECURITY.md](SECURITY.md).

| Component | Path | What it is |
|---|---|---|
| RinCast Streamer | `pc/streamer` | Windows tray app with a WebView2 UI: capture, encoding, input, audio, pairing and SteamVR control. |
| SteamVR driver | `pc/driver-openvr` | Registers a RinCast headset and controllers in SteamVR. |
| Audio driver | `pc/audio-driver` | Optional kernel driver for the RinCast virtual audio devices. |
| Headset app | `headset` | Native OpenXR app for Quest and PICO. What differs between them is in `headsets/`. |
| Account server | `server` | Go service for accounts, headset sign-in codes, PC presence and rendezvous. |
| rincast-core | `shared` | Protocol, crypto, transport, FEC, Opus and discovery code shared by PC and headset. |

## Licence

RinCast is under the [MIT licence](LICENSE), except `pc/audio-driver/src`, which
is derived from a Microsoft sample and stays under the Microsoft Public License.
Third-party components keep their own licences; see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The music the headset app plays before a PC is connected is by Scott Buckley
(www.scottbuckley.com.au): 'Electric Dreams', 'Twilight Echo', 'Machina' and
'Tears In Rain', released under [CC-BY 4.0](https://creativecommons.org/licenses/by/4.0/).

## Disclaimer

RinCast is an independent project. It isn't affiliated with, endorsed by or
sponsored by Meta, Oculus, PICO, ByteDance, Virtual Desktop Inc., Valve or Microsoft. Their names
and product names are trademarks of their owners and are used here only to
describe compatibility.
