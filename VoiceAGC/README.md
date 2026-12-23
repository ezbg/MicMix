# VoiceAGC

Separate Equalizer APO plugin (VST2): automatic gain control for your microphone, so you can use
Discord's **Studio** profile (no processing, music never cut) and still get a steady voice level.

Modelled on WebRTC AGC2 "adaptive digital": speech-only level estimate, target -18 dBFS,
gain -10..+30 dB, +3 dB/s near the target (+8 dB/s when far, only while you speak), -6 dB/s down,
background noise never pushed above -50 dBFS, -1 dBFS peak limiter.

Put it in your mic chain **before** MicMix, so only your voice is levelled and the music is untouched:

```
VSTPlugin: Library ..\config\VoiceAGC.dll
VSTPlugin: Library ..\config\MicMixAPO.dll
```

Status every 2 s in `C:\ProgramData\MicMix\voiceagc.log`. Turn it off with the line's power button in the Editor.

Build: `x86_64-w64-mingw32-g++ -O2 -std=c++17 -shared -static VoiceAGC.cpp -o VoiceAGC.dll -luser32 -lgdi32 && x86_64-w64-mingw32-strip VoiceAGC.dll`
