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
    effEditGetRect = 13, effEditOpen = 14, effEditClose = 15,
    effGetPlugCategory = 35, effGetEffectName = 45, effGetVendorString = 47, effGetProductString = 48,
    effGetVendorVersion = 49, effCanDo = 51, effGetVstVersion = 58
};
struct ERect { int16_t top, left, bottom, right; };
static const int PW = 420, PH = 150;
static ERect g_rect = {0, 0, PH, PW};
static HINSTANCE g_inst = nullptr;
static const int32_t kVstMagic = ('V' << 24) | ('s' << 16) | ('t' << 8) | 'P';

// ---------------------------------------------------------------- status thread (never in the audio thread)
struct Slot { std::atomic<int> used{0}; std::atomic<float> gainDb{0.f}, speechDb{-100.f}, noiseDb{-100.f}, outDb{-100.f}, inDb{-100.f};
              std::atomic<long> blocks{0}, speechFrames{0}; long prevBlocks = 0, prevSpeech = 0; };
static Slot g_slot[8];
static std::atomic<float> g_lastGain{0.f};
static int g_users = 0; // protected by g_threadLock
static HANDLE g_thread = nullptr, g_quit = nullptr;
static SRWLOCK g_threadLock = SRWLOCK_INIT; // start / stop of the status thread (never taken in the audio thread)
static const wchar_t* kDir = L"C:\\ProgramData\\MicMix"; // already writable by the audio engine
static const wchar_t* kState = L"C:\\ProgramData\\MicMix\\voiceagc_state.txt";
static const wchar_t* kLog = L"C:\\ProgramData\\MicMix\\voiceagc.log";

static float readSavedGain() {
    FILE* f = _wfopen(kState, L"rb");
    if (!f) return 0.f;
    float g = 0.f;
    if (fscanf(f, "%f", &g) != 1) g = 0.f;
    fclose(f);
    return (g >= -10.f && g <= 30.f) ? g : 0.f; // the limits are valid gains (a quiet mic sits at +30)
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
    float roomDb = -100.f; int still = 0, misses = 0; bool zero = false, heard = false; // see trackNoise
    HWND panel = nullptr;

    void setup() {
        frame = std::max(1, (int)(sr * 0.01));
        limRel = (float)(1.0 - std::exp(-1.0 / (0.08 * sr)));
        acc = 0.0; cnt = 0; ramp = 0;
    }
    // Noise floor: fast down, 1 dB/s up. Digital silence is either a gate between words (no noise is heard, the
    // floor goes to -100 dB and nothing limits the gain) or a mute, after which the room noise comes back: the floor
    // then starts again from roomDb, else that noise passed for speech and was boosted by up to +30 dB.
    void trackNoise(float lv) {
        if (lv > -100.f) {
            if (zero) { zero = false; noiseDb = std::max(noiseDb, roomDb); }
            if (lv < noiseDb) noiseDb += (lv - noiseDb) * 0.5f; else noiseDb += 0.01f;
            still = std::fabs(lv - noiseDb) < 6.f ? still + 1 : 0;
            if (still >= 40) { roomDb = noiseDb; heard = true; } // 400 ms at the floor: this really is room noise
        } else {
            if (!zero) {
                zero = true; still = 0;
                misses = heard ? 0 : misses + 1; heard = false;
                if (misses >= 2) roomDb = -100.f; // room noise no longer heard between silences: it is a gate
            }
            noiseDb = std::max(-100.f, noiseDb + (lv - noiseDb) * 0.5f);
        }
    }
    inline float run(float x) {
        // NaN, Inf or an absurd value from a faulty driver: one Inf made speechDb infinite (gain stuck at -10 dB
        // until the stream restarts) and gave NaN at the output.
        if (!(std::fabs(x) < 1e6f)) x = 0.f;
        acc += (double)x * x;
        if (++cnt >= frame) {
            float lv = (float)(10.0 * std::log10(acc / cnt + 1e-12));
            acc = 0.0; cnt = 0;
            trackNoise(lv);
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

// ---------------------------------------------------------------- status panel (Editor only, read-only)
static std::wstring lastLogLine() {
    HANDLE f = CreateFileW(kLog, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return L"";
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz);
    LONGLONG start = std::max<LONGLONG>(0, sz.QuadPart - 2048);
    LARGE_INTEGER li; li.QuadPart = start; SetFilePointerEx(f, li, nullptr, FILE_BEGIN);
    char b[2049]; DWORD n = 0; ReadFile(f, b, 2048, &n, nullptr); CloseHandle(f);
    b[n] = 0;
    std::string t(b);
    // newest line of the stream that carries the most talking
    size_t e = t.find_last_not_of("\r\n");
    if (e == std::string::npos) return L"";
    size_t a = t.rfind('\n', e);
    std::string line = t.substr(a == std::string::npos ? 0 : a + 1, e - (a == std::string::npos ? 0 : a + 1) + 1);
    std::wstring w(line.begin(), line.end());
    return w;
}
static LRESULT CALLBACK panelProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_CREATE: SetTimer(h, 1, 1000, nullptr); return 0;
    case WM_TIMER: InvalidateRect(h, nullptr, TRUE); return 0;
    case WM_ERASEBKGND: {
        RECT r; GetClientRect(h, &r);
        HBRUSH br = CreateSolidBrush(RGB(32, 34, 38)); FillRect((HDC)wp, &r, br); DeleteObject(br);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        SetBkMode(dc, TRANSPARENT);
        HFONT big = CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HFONT sm = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        HGDIOBJ old = SelectObject(dc, big);
        SetTextColor(dc, RGB(235, 235, 240));
        RECT r = {16, 12, PW - 16, 40};
        DrawTextW(dc, L"VoiceAGC", -1, &r, DT_LEFT | DT_SINGLELINE);
        SelectObject(dc, sm);
        SetTextColor(dc, RGB(150, 155, 165));
        RECT r2 = {16, 44, PW - 16, 80};
        DrawTextW(dc, L"Automatic voice gain, nothing to set. Target -18 dBFS, noise kept under -50 dBFS. Turn it off with the power button of this line.", -1, &r2, DT_LEFT | DT_WORDBREAK);
        std::wstring l = lastLogLine();
        std::wstring shown = L"Waiting for the mic to be used...";
        size_t g = l.find(L"gain=");
        if (g != std::wstring::npos) {
            size_t sp = l.find(L"  out(speech)");
            shown = L"Now: " + l.substr(g, (sp == std::wstring::npos ? l.size() : sp) - g);
            size_t o = l.find(L"out(speech)=");
            if (o != std::wstring::npos) { size_t e2 = l.find(L"  ", o); shown += L"   \u2192   voice " + l.substr(o + 12, e2 == std::wstring::npos ? std::wstring::npos : e2 - o - 12); }
        }
        SetTextColor(dc, RGB(90, 200, 120));
        RECT r3 = {16, 96, PW - 16, 130};
        DrawTextW(dc, shown.c_str(), -1, &r3, DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS);
        SelectObject(dc, old); DeleteObject(big); DeleteObject(sm);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DESTROY: KillTimer(h, 1); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}
static HWND openPanel(HWND parent) {
    WNDCLASSW wc = {}; wc.lpfnWndProc = panelProc; wc.hInstance = g_inst; wc.lpszClassName = L"VoiceAGCPanel";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc); // fails harmlessly while another panel is open
    return CreateWindowExW(0, L"VoiceAGCPanel", L"", WS_CHILD | WS_VISIBLE, 0, 0, PW, PH, parent, nullptr, g_inst, nullptr);
}
static void closePanel(HWND& h) {
    if (!h) return;
    DestroyWindow(h); h = nullptr;
    // Windows keeps the class after the DLL is unloaded, with a panelProc that no longer exists
    UnregisterClassW(L"VoiceAGCPanel", g_inst);
}
static void startStatusThread() {
    AcquireSRWLockExclusive(&g_threadLock);
    if (g_users++ == 0) {
        g_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (g_quit) g_thread = CreateThread(nullptr, 0, statusThread, nullptr, 0, nullptr);
    }
    ReleaseSRWLockExclusive(&g_threadLock);
}
static void stopStatusThread() {
    AcquireSRWLockExclusive(&g_threadLock);
    if (--g_users == 0) {
        // no timeout: the host unloads the DLL right after, the thread must be gone by then
        if (g_thread) { SetEvent(g_quit); WaitForSingleObject(g_thread, INFINITE); CloseHandle(g_thread); g_thread = nullptr; }
        if (g_quit) { CloseHandle(g_quit); g_quit = nullptr; } // was leaked at each load of the DLL
    }
    ReleaseSRWLockExclusive(&g_threadLock);
}

static intptr_t dispatcher(AEffect* e, int32_t op, int32_t, intptr_t, void* ptr, float opt) {
    Plugin* p = (Plugin*)e->object;
    switch (op) {
    case effClose:
        closePanel(p->panel);
        if (p->slot >= 0) g_slot[p->slot].used = 0;
        delete p;
        if (g_inAudioEngine) stopStatusThread();
        return 1;
    case effSetSampleRate:
        if (opt > 0) { p->sr = opt; p->setup(); }
        return 0;
    case effEditGetRect:
        if (ptr) *(ERect**)ptr = &g_rect;
        return 1;
    case effEditOpen:
        if (ptr && !p->panel) p->panel = openPanel((HWND)ptr);
        return p->panel ? 1 : 0;
    case effEditClose:
        closePanel(p->panel);
        return 1;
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
    fx.flags = (1 << 4) | (1 << 0); // can replacing, has a (read-only) status panel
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
        startStatusThread();
    }
    return &fx;
}

BOOL WINAPI DllMain(HINSTANCE hi, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_inst = hi;
        wchar_t exe[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        _wcslwr(exe);
        g_inAudioEngine = wcsstr(exe, L"audiodg.exe") != nullptr;
    }
    return TRUE;
}
