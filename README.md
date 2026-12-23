# MicMix APO

**Play music (or any app's sound) into your real microphone on Windows. No virtual audio cable, no extra driver.**

MicMix APO is a small VST plugin for [Equalizer APO](https://sourceforge.net/projects/equalizerapo/). Load it on your microphone and it mixes the sound of the apps you choose into your mic. Discord, games and every other app keep using your real mic, so your voice keeps all your Equalizer APO effects.

## Features

- **Whitelist mode**: only the apps you pick (for example `brave.exe`, `spotify.exe`) are sent to the mic.
- **Blacklist mode**: every app playing sound is sent, except the ones you exclude. Discord is always excluded, so there is no echo.
- **One click ON/OFF** from a tray icon, without opening anything.
- Automatic loudness normalisation (ITU-R BS.1770 / EBU R128 K-weighting): every track sits at the same background level (-26 LUFS), loud masters or quiet ones.
- Automatic ducking: the music dips 8 dB while you talk and comes back smoothly.
- Level slider (100 % = calibrated level) and level meter.
- Clean audio path: 32-bit float capture, 16-tap Kaiser-windowed sinc resampling with slow clock-drift correction (measured THD+N below -110 dB) (no clicks or dropouts), short fades on start/stop, and a soft limiter instead of hard clipping.
- No echo of voice chat: only the chosen apps are captured, never the whole output.
- Starts with Windows, runs hidden.
- Built-in diagnostics log (`C:\ProgramData\MicMix\diag.log`).
- Single DLL, no installer, no driver.

## Requirements

- Windows 10 version 2004 or later, or Windows 11 (uses per-process audio loopback).
- [Equalizer APO](https://sourceforge.net/projects/equalizerapo/) installed on your microphone (tick it in the Configurator, then reboot).

## Install

1. Download `bin/MicMixAPO.dll`.
2. Copy it to `C:\Program Files\EqualizerAPO\config\`.
3. Open the Equalizer APO **Editor**, choose your microphone in the device list, add a **VST plugin** filter (Plugins > VST plugin) and select `MicMixAPO.dll`. Put it after your other effects.
4. Click **Open panel** and set it up.
5. In Discord, turn **Noise suppression** off (Krisp removes music), and set voice activity sensitivity low or the music is cut when you are not talking.

## Usage

- **Big switch**: music to mic ON or OFF.
- **Volume**: how loud the music is for the people who hear you.
- **Whitelist / Blacklist**: pick the mode, then select an app in *Apps playing sound* and click *Add to whitelist* or *Add to blacklist*. An app shows up in that list once it has played sound.
- **Tray icon ♫**: left click toggles ON/OFF, right click opens a menu. Green means ON, grey means OFF.
- Status line: what is being captured, and whether an app is currently using the mic.

## How it works

```
 chosen apps ──(per-process loopback)──> hidden helper ──> shared memory ──> plugin in the audio engine ──> your mic
```

- The **panel** runs inside the Equalizer APO Editor. It saves settings to `C:\ProgramData\MicMix\settings2.ini` and starts the helper.
- The **helper** is the same DLL run through `rundll32` in your session. It captures the chosen apps with the Windows process loopback API (no virtual device), mixes them at 48 kHz and writes them to `C:\ProgramData\MicMix\micmix3.buf`. It also shows the tray icon and is added to `HKCU\...\Run` as `MicMixHelper`.
- The **plugin** instance that runs inside the Windows audio engine (`audiodg.exe`) reads that buffer and adds it to the mic signal, with about 40 ms of latency.

## Build

From Linux with MinGW-w64:

```sh
./build.sh
```

The code is a single file (`src/MicMixAPO.cpp`) with a minimal VST2 interface written from scratch, so no SDK is needed.

`sh tests/run.sh` compiles the audio code natively on Linux with AddressSanitizer and UndefinedBehaviorSanitizer, and runs it on synthetic signals (silence, full scale, NaN, odd block sizes, several sample rates).

## Uninstall

1. Remove the MicMix line in the Equalizer APO Editor.
2. Right click the tray icon > *Exit MicMix capture*.
3. Delete the `MicMixHelper` value in `HKEY_CURRENT_USER\Software\Microsoft\Windows\CurrentVersion\Run`.
4. Delete `C:\ProgramData\MicMix` and the DLL.

## Discord auto open-mic

Discord's voice detection cuts instrumental music (it only lets speech through). MicMix can open your mic only while music plays, and give you back your normal settings when it stops:

1. Create an application at https://discord.com/developers/applications (you are automatically its tester).
2. In **OAuth2**, copy the **Client ID** and **Client Secret**, and add `http://localhost` to **Redirects**.
3. Paste both into the MicMix panel and keep *Discord: open the mic automatically while music plays* on.
4. The first time music plays, Discord asks you to authorize MicMix. Click **Authorize** once.

While music plays, MicMix switches voice activity to a manual threshold of -100 dB through Discord's local RPC. Before opening the mic it saves your own voice-activity settings, and when the music stops for 4 s (or MicMix is OFF) it writes them back. If a session ends abruptly (crash, shutdown), the restore runs automatically next time. Credentials and tokens are stored in clear text in `HKCU\Software\MicMix`: any program running under your Windows account can read them.

## Best quality in Discord

Discord is tuned for speech, so set it up for music:

- Voice & Video > **Noise suppression: None**, **Echo cancellation: off**, **Automatic gain control: off**.
- Input sensitivity: turn off automatic sensitivity and drag the slider fully left. MicMix never cuts or alters your voice: your mic is then open all the time, background noise included, unless you use the automatic open-mic above (open only while music plays).
- Turn off **Advanced voice activity** if your Discord has it (it only lets speech through).
- Server owners: raise the voice channel **bitrate** (96 kbps, or more with boosts).

## Troubleshooting

- **Status says the helper is starting forever**: make sure `C:\ProgramData\MicMix` is writable, then reopen the panel.
- **"Mic not in use"**: no app is recording from the mic right now. Start a Discord call or the mic test.
- **Music captured but not heard by others**: check that the plugin is on the microphone device in Equalizer APO and that Discord noise suppression is off.

## License

MIT
