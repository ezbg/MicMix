// VoiceAGC: automatic gain control for a microphone, as a VST2 plugin for Equalizer APO.
// Modelled on WebRTC AGC2 "adaptive digital" (the AGC family used by WebRTC based voice apps):
//  - 10 ms frames, a noise floor tracker and a simple level based speech detector
//  - the speech level is estimated on speech frames only; gain = target - speech level
//  - gain moves at most +3 dB/s near the target (+8 dB/s when far, only while you speak) and -6 dB/s, range -10..+30 dB
//  - the gain is capped so background noise never ends up above -50 dBFS
//  - -1 dBFS peak limiter at the output
// State (last gain) is kept in C:\ProgramData\MicMix\voiceagc_state.txt so it starts at the right level,
// and a status line is written every 2 s to C:\ProgramData\MicMix\voiceagc.log.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <string>

static bool g_inAudioEngine = false;
static const float kTargetDb = -18.f;

struct AEffect;
typedef intptr_t (*audioMasterCallback)(AEffect*, int32_t, int32_t, intptr_t, void*, float);
typedef intptr_t (*DispatcherProc)(AEffect*, int32_t, int32_t, intptr_t, void*, float);
typedef void (*ProcessProc)(AEffect*, float**, float**, int32_t);
typedef void (*SetParamProc)(AEffect*, int32_t, float);
typedef float (*GetParamProc)(AEffect*, int32_t);
struct AEffect {
    int32_t magic;
    DispatcherProc dispatcher;
    ProcessProc process;
    SetParamProc setParameter;
    GetParamProc getParameter;
    int32_t numPrograms, numParams, numInputs, numOutputs;
    int32_t flags;
    intptr_t resvd1, resvd2;
    int32_t initialDelay;
    int32_t realQualities, offQualities;
    float ioRatio;
    void* object;
    void* user;
    int32_t uniqueID, version;
    ProcessProc processReplacing;
    void* processDoubleReplacing;
    char future[56];
};
enum {
    effOpen = 0, effClose = 1, effSetSampleRate = 10, effSetBlockSize = 11, effMainsChanged = 12,
    effGetPlugCategory = 35, effGetEffectName = 45, effGetVendorString = 47, effGetProductString = 48,
    effGetVendorVersion = 49, effCanDo = 51, effGetVstVersion = 58
};
static const int32_t kVstMagic = ('V' << 24) | ('s' << 16) | ('t' << 8) | 'P';

// ---------------------------------------------------------------- status thread (never in the audio thread)
struct Slot { std::atomic<int> used{0}; std::atomic<float> gainDb{0.f}, speechDb{-100.f}, noiseDb{-100.f}, outDb{-100.f}, inDb{-100.f};
              std::atomic<long> blocks{0}, speechFrames{0}; long prevBlocks = 0, prevSpeech = 0; };
static Slot g_slot[8];
static std::atomic<float> g_lastGain{0.f};
static std::atomic<int> g_users{0};
static HANDLE g_thread = nullptr, g_quit = nullptr;
static const wchar_t* kDir = L"C:\\ProgramData\\MicMix"; // already writable by the audio engine
static const wchar_t* kState = L"C:\\ProgramData\\MicMix\\voiceagc_state.txt";
static const wchar_t* kLog = L"C:\\ProgramData\\MicMix\\voiceagc.log";

static float readSavedGain() {
    FILE* f = _wfopen(kState, L"rb");
    if (!f) return 0.f;
    float g = 0.f;
    if (fscanf(f, "%f", &g) != 1) g = 0.f;
    fclose(f);
    return (g > -10.f && g < 30.f) ? g : 0.f;
}
static DWORD WINAPI statusThread(LPVOID) {
    CreateDirectoryW(kDir, nullptr);
    while (WaitForSingleObject(g_quit, 2000) == WAIT_TIMEOUT) {
        std::string out;
        SYSTEMTIME t; GetLocalTime(&t);
        for (int k = 0; k < 8; k++) {
            Slot& z = g_slot[k];
            if (!z.used) continue;
            long b = z.blocks, sp = z.speechFrames;
            if (b == z.prevBlocks) continue; // this stream is not running
            long dsp = sp - z.prevSpeech;
            z.prevBlocks = b; z.prevSpeech = sp;
            char line[260];
            snprintf(line, sizeof(line), "%02d:%02d:%02d #%d gain=%+.1f dB  in(speech)=%.1f  out(speech)=%.1f dBFS  noise=%.1f  talking=%ld%%\r\n",
                     t.wHour, t.wMinute, t.wSecond, k, z.gainDb.load(), z.speechDb.load(), z.outDb.load(), z.noiseDb.load(), dsp / 2);
            out += line;
        }
        if (out.empty()) continue;
        HANDLE f = CreateFileW(kLog, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            if (GetFileSizeEx(f, &sz) && sz.QuadPart > 256 * 1024) {
                CloseHandle(f);
                f = CreateFileW(kLog, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, 0, nullptr);
            }
            if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, out.data(), (DWORD)out.size(), &w, nullptr); CloseHandle(f); }
        }
        char st[32];
        snprintf(st, sizeof(st), "%.2f", g_lastGain.load());
        HANDLE s = CreateFileW(kState, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (s != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(s, st, (DWORD)strlen(st), &w, nullptr); CloseHandle(s); }
    }
    return 0;
}

// ---------------------------------------------------------------- the AGC
struct Plugin {
    AEffect fx;
    double sr = 48000.0;
    double acc = 0.0; int cnt = 0, frame = 480, ramp = 0;
    float gDb = 0.f, gLin = 1.f, gStep = 0.f, noiseDb = -70.f, speechDb = -30.f, lim = 1.f, limRel = 0.f;
    float outAcc = -100.f; long speechFrames = 0; int slot = -1;

    void setup() {
        frame = std::max(1, (int)(sr * 0.01));
        limRel = (float)(1.0 - std::exp(-1.0 / (0.08 * sr)));
        acc = 0.0; cnt = 0; ramp = 0;
    }
    inline float run(float x) {
        acc += (double)x * x;
        if (++cnt >= frame) {
            float lv = (float)(10.0 * std::log10(acc / cnt + 1e-12));
            acc = 0.0; cnt = 0;
            if (lv < noiseDb) noiseDb += (lv - noiseDb) * 0.5f; else noiseDb += 0.01f;  // floor: fast down, 1 dB/s up
            noiseDb = std::max(-100.f, noiseDb);
            bool speech = lv > noiseDb + 10.f && lv > -60.f;
            if (speech) {
                speechDb += (lv - speechDb) * (lv > speechDb ? 0.05f : 0.02f);
                float o = lv + gDb;
                outAcc = outAcc < -90.f ? o : outAcc + (o - outAcc) * 0.05f;
                speechFrames++;
            }
            float want = std::max(-10.f, std::min(30.f, kTargetDb - speechDb));
            if (want > 0.f) want = std::min(want, std::max(0.f, -50.f - noiseDb));
            if (want > gDb) { if (speech) gDb = std::min(want, gDb + (want - gDb > 6.f ? 0.08f : 0.03f)); }  // +8 dB/s far from target, +3 dB/s near it, only while speaking
            else gDb = std::max(want, gDb - 0.06f);                               // -6 dB/s
            gStep = (std::pow(10.f, gDb / 20.f) - gLin) / frame; ramp = frame;
        }
        if (ramp > 0) { gLin += gStep; ramp--; }
        float y = x * gLin, a = std::fabs(y);
        float need = a > 0.891f ? 0.891f / a : 1.f;  // -1 dBFS
        if (need < lim) lim = need; else lim += (1.f - lim) * limRel;
        return y * lim;
    }
    void process(float** in, float** out, int32_t n) {
        const float* i0 = in[0];
        float* o = out[0];
        for (int32_t i = 0; i < n; i++) o[i] = run(i0[i]);
        if (slot >= 0) {
            Slot& z = g_slot[slot];
            z.gainDb = gDb; z.speechDb = speechDb; z.noiseDb = noiseDb; z.outDb = outAcc; z.speechFrames = speechFrames;
            z.blocks++;
            if (speechFrames > 50) g_lastGain = gDb; // remember the gain of a stream that actually carries a voice
        }
    }
};

static intptr_t dispatcher(AEffect* e, int32_t op, int32_t, intptr_t, void* ptr, float opt) {
    Plugin* p = (Plugin*)e->object;
    switch (op) {
    case effClose:
        if (p->slot >= 0) g_slot[p->slot].used = 0;
        delete p;
        if (--g_users == 0 && g_thread) { SetEvent(g_quit); WaitForSingleObject(g_thread, 3000); CloseHandle(g_thread); g_thread = nullptr; }
        return 1;
    case effSetSampleRate:
        if (opt > 0) { p->sr = opt; p->setup(); }
        return 0;
    case effGetEffectName:
    case effGetProductString:
        if (ptr) strcpy((char*)ptr, "VoiceAGC");
        return 1;
    case effGetVendorString:
        if (ptr) strcpy((char*)ptr, "MicMix");
        return 1;
    case effGetVendorVersion: return 1000;
    case effGetVstVersion: return 2400;
    case effGetPlugCategory: return 1;
    default: return 0;
    }
}
static void processReplacing(AEffect* e, float** in, float** out, int32_t n) { ((Plugin*)e->object)->process(in, out, n); }
static void setParameter(AEffect*, int32_t, float) {}
static float getParameter(AEffect*, int32_t) { return 0.f; }

extern "C" __declspec(dllexport) AEffect* VSTPluginMain(audioMasterCallback) {
    Plugin* p = new Plugin();
    AEffect& fx = p->fx;
    memset(&fx, 0, sizeof(fx));
    fx.magic = kVstMagic;
    fx.dispatcher = dispatcher;
    fx.process = processReplacing;
    fx.setParameter = setParameter;
    fx.getParameter = getParameter;
    fx.numInputs = 1;
    fx.numOutputs = 1;
    fx.flags = (1 << 4); // can replacing, no editor
    fx.ioRatio = 1.f;
    fx.object = p;
    fx.uniqueID = ('V' << 24) | ('A' << 16) | ('G' << 8) | 'C';
    fx.version = 1000;
    fx.processReplacing = processReplacing;
    p->setup();
    if (g_inAudioEngine) {
        p->gDb = readSavedGain();
        p->gLin = std::pow(10.f, p->gDb / 20.f);
        for (int k = 0; k < 8; k++) { int z = 0; if (g_slot[k].used.compare_exchange_strong(z, 1)) { g_slot[k].blocks = 0; g_slot[k].prevBlocks = 0; g_slot[k].prevSpeech = 0; p->slot = k; break; } }
        if (g_users++ == 0) {
            if (!g_quit) g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            ResetEvent(g_quit);
            g_thread = CreateThread(nullptr, 0, statusThread, nullptr, 0, nullptr);
        }
    } else g_users++;
    return &fx;
}

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        wchar_t exe[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        _wcslwr(exe);
        g_inAudioEngine = wcsstr(exe, L"audiodg.exe") != nullptr;
    }
    return TRUE;
}
