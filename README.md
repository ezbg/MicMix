<div align="center">
  <picture><source media="(max-width: 600px)" srcset="assets/readme/banner-mobile.svg"><img src="assets/readme/banner.svg" alt="MicMix: Play music, or any app’s sound, into your real microphone" width="100%"></picture>
</div>

<br>

<p align="center">
  <picture><img src="assets/readme/step-1.svg" alt="1. Copy the DLL, Into EqualizerAPO\config" width="260"></picture>
  <picture><img src="assets/readme/step-2.svg" alt="2. Add it to your mic, As a VST plugin" width="260"></picture>
  <picture><img src="assets/readme/step-3.svg" alt="3. Pick your apps, In the MicMix panel" width="260"></picture>
</p>

<p align="center">
  <picture><img src="assets/readme/preview.svg" alt="Animated preview: MicMix" width="440"></picture>
</p>

No virtual audio cable, no extra driver. MicMix is a small VST plugin for [Equalizer APO](https://sourceforge.net/projects/equalizerapo/): Discord, games and every other app keep using your real mic, with all your voice effects.

## Install

You need Windows 10 (version 2004 or later) or Windows 11, and Equalizer APO on your microphone: tick it in the **Configurator**, then reboot.

1. Download [`MicMixAPO.dll`](bin/MicMixAPO.dll) and copy it to `C:\Program Files\EqualizerAPO\config\`.
2. In the Equalizer APO **Editor**, choose your microphone, add **Plugins > VST plugin** after your other effects and pick the DLL.
3. Click **Open panel**, choose your apps and turn MicMix on.
4. In Discord, turn **Noise suppression** off, because it removes music, and lower the input sensitivity. Otherwise the music is cut when you are not talking.

## How to use

| Control | What it does |
| --- | --- |
| **Big switch** | Music to mic, on or off |
| **Volume** | How loud the music is for the people who hear you |
| **Whitelist** | Sends only the apps you pick, like `brave.exe` |
| **Blacklist** | Sends every app except the ones you exclude |
| **Tray icon ♫** | Left click turns it on or off, right click opens a menu |

## Good to know

- **No echo**: only the chosen apps are captured, and Discord is always excluded in blacklist mode.
- **Same volume for every track**: loud or quiet songs sit at the same background level.
- **Your voice first**: the music dips while you talk, then comes back.
- An app shows up in the list once it has played sound.
- **No delay on your voice**, and as little as your PC allows on the music: the panel shows it live, next to *Mic in use*.

## More

<details>
<summary><b>Best quality in Discord</b></summary>
<br>

Discord is tuned for speech, so set it up for music:

- Voice & Video > **Noise suppression: None**, **Echo cancellation: off**, **Automatic gain control: off**.
- Input sensitivity: turn off automatic sensitivity and drag the slider fully left. MicMix never cuts or alters your voice: your mic is then open all the time, background noise included, unless you use the automatic open-mic above (open only while music plays).
- Turn off **Advanced voice activity** if your Discord has it (it only lets speech through).
- Server owners: raise the voice channel **bitrate** (96 kbps, or more with boosts).

</details>

<details>
<summary><b>Open the Discord mic only while music plays</b></summary>
<br>

Discord's voice detection cuts instrumental music (it only lets speech through). MicMix can open your mic only while music plays, and give you back your normal settings when it stops:

1. Create an application at https://discord.com/developers/applications (you are automatically its tester).
2. In **OAuth2**, copy the **Client ID** and **Client Secret**, and add `http://localhost` to **Redirects**.
3. Paste both into the MicMix panel and keep *Discord: open the mic automatically while music plays* on.
4. The first time music plays, Discord asks you to authorize MicMix. Click **Authorize** once.

While music plays, MicMix switches voice activity to a manual threshold of -100 dB through Discord's local RPC. It stays connected in advance, so this is immediate, and it changes nothing if your own threshold is already -75 dB or lower with noise suppression and echo cancellation off. Before opening the mic it saves your own voice-activity settings, and when the music stops for 4 s (or MicMix is OFF) it writes them back. If a session ends abruptly (crash, shutdown), the restore runs automatically next time. Credentials and tokens are stored in clear text in `HKCU\Software\MicMix`: any program running under your Windows account can read them.

</details>

<details>
<summary><b>Troubleshooting</b></summary>
<br>

- **Status says the helper is starting forever**: make sure `C:\ProgramData\MicMix` is writable, then reopen the panel.
- **"Mic not in use"**: no app is recording from the mic right now. Start a Discord call or the mic test.
- **Music captured but not heard by others**: check that the plugin is on the microphone device in Equalizer APO and that Discord noise suppression is off.

</details>

<details>
<summary><b>All features and audio specs</b></summary>
<br>

- **Whitelist mode**: only the apps you pick (for example `brave.exe`, `spotify.exe`) are sent to the mic.
- **Blacklist mode**: every app playing sound is sent, except the ones you exclude. Discord is always excluded, so there is no echo.
- **One click ON/OFF** from a tray icon, without opening anything.
- Automatic loudness normalisation (ITU-R BS.1770 / EBU R128 K-weighting): every track sits at the same background level (-26 LUFS), loud masters or quiet ones.
- Automatic ducking: the music dips 8 dB while you talk and comes back in about half a second.
- Adaptive delay: the audio reserve starts at 4 ms, grows only if your PC is irregular, and a late buffer is skipped forward instead of staying late. In simulation with real timings: 30 ms from app to mic, 49 ms before (10 ms of it is the Windows packet itself).
- An app is captured the moment it opens a sound session. Games started by Steam are captured once, and a blacklisted game stays out even if Steam launched it.
- Level slider (100 % = calibrated level) and level meter.
- Clean audio path: 32-bit float capture, 16-tap Kaiser-windowed sinc resampling with slow clock-drift correction (measured THD+N below -110 dB), short fades on start/stop, and a soft limiter instead of hard clipping.
- No echo of voice chat: only the chosen apps are captured, never the whole output.
- Starts with Windows, runs hidden.
- Built-in diagnostics log (`C:\ProgramData\MicMix\diag.log`).
- Single DLL, no installer, no driver.

</details>

<details>
<summary><b>How it works</b></summary>
<br>

```
 chosen apps ──(per-process loopback)──> hidden helper ──> shared memory ──> plugin in the audio engine ──> your mic
```

- The **panel** runs inside the Equalizer APO Editor. It saves settings to `C:\ProgramData\MicMix\settings2.ini` and starts the helper.
- The **helper** is the same DLL run through `rundll32` in your session. It captures the chosen apps with the Windows process loopback API (no virtual device), mixes them at 48 kHz every millisecond and writes them to `C:\ProgramData\MicMix\micmix3.buf`. It also shows the tray icon and is added to `HKCU\...\Run` as `MicMixHelper`.
- The **plugin** instance that runs inside the Windows audio engine (`audiodg.exe`) reads that buffer and adds it to the mic signal, with about 20 ms of reserve in total. Your voice goes straight through.

</details>

<details>
<summary><b>Build from source</b></summary>
<br>

From Linux with MinGW-w64:

```sh
./build.sh
```

The code is a single file (`src/MicMixAPO.cpp`) with a minimal VST2 interface written from scratch, so no SDK is needed.

`sh tests/run.sh` compiles the audio code natively on Linux with AddressSanitizer and UndefinedBehaviorSanitizer, and runs it on synthetic signals (silence, full scale, NaN, odd block sizes, several sample rates). It also measures the delay on simulated Windows timings, frozen PC included.

</details>

<details>
<summary><b>Uninstall</b></summary>
<br>

1. Remove the MicMix line in the Equalizer APO Editor.
2. Right click the tray icon > *Exit MicMix capture*.
3. Delete the `MicMixHelper` value in `HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Run`.
4. Delete `C:\ProgramData\MicMix` and the DLL.

</details>

---

<div align="center">
  <sub>Found a bug or have an idea? <a href="https://github.com/ezbg/MicMix/issues">Open an issue</a> · Goes well with <a href="https://github.com/ezbg/DiscordAGC">DiscordAGC</a> · <a href="LICENSE">PolyForm Strict License</a></sub>
</div>
