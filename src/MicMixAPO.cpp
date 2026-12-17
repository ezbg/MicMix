// MicMix APO 2 : VST2 plugin (64-bit) for Equalizer APO.
// Load it on your microphone. It adds the sound of chosen apps (whitelist) or of every app
// except some (blacklist) to the mic. Everything is set in the plugin panel.
//
// How it works:
//  - Inside the Windows audio engine (audiodg.exe), the plugin mixes music into the mic.
//  - A hidden helper (rundll32 + this same DLL) captures the apps with per-process loopback
//    and hands the audio over through C:\ProgramData\MicMix\micmix2.buf (shared memory).
//  - The panel (in the Equalizer APO Editor) writes settings and starts the helper.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <commctrl.h>
#include <tlhelp32.h>
#include <sddl.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#if __has_include(<audioclientactivationparams.h>)
#include <audioclientactivationparams.h>
#else
typedef enum AUDIOCLIENT_ACTIVATION_TYPE {
    AUDIOCLIENT_ACTIVATION_TYPE_DEFAULT = 0,
    AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
} AUDIOCLIENT_ACTIVATION_TYPE;
typedef enum PROCESS_LOOPBACK_MODE {
    PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE = 0,
    PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1
} PROCESS_LOOPBACK_MODE;
typedef struct AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS {
    DWORD TargetProcessId;
    PROCESS_LOOPBACK_MODE ProcessLoopbackMode;
} AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS;
typedef struct AUDIOCLIENT_ACTIVATION_PARAMS {
    AUDIOCLIENT_ACTIVATION_TYPE ActivationType;
    union { AUDIOCLIENT_PROCESS_LOOPBACK_PARAMS ProcessLoopbackParams; };
} AUDIOCLIENT_ACTIVATION_PARAMS;
#define VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK L"VAD\\Process_Loopback"
#endif
#include <cstdint>
#include <cstring>
#define _USE_MATH_DEFINES
#include <cmath>
#include <cstddef>
#include <string>
#include <vector>
#include <set>
#include <memory>
#include <mutex>
#include <thread>
#include <atomic>
#include <algorithm>
#include <cwctype>
#include <shellapi.h>
#include <uxtheme.h>
namespace Gdiplus { using std::min; using std::max; }
#include <gdiplus.h>
#include <winhttp.h>

static HINSTANCE g_inst = nullptr;
static bool g_inAudioEngine = false; // true when loaded by audiodg.exe

template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }
static std::wstring lower(std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }

// =============================================================== shared memory
static const uint32_t MM_MAGIC2 = 0x334D434D; // 'MCM3' (layout with diagnostics)
static const uint32_t SR = 48000;
static const uint32_t CAP_FRAMES = SR * 2;
static const wchar_t* kDir = L"C:\\ProgramData\\MicMix";
static const wchar_t* kBuf = L"C:\\ProgramData\\MicMix\\micmix3.buf";
static const wchar_t* kLog = L"C:\\ProgramData\\MicMix\\diag.log";
static const wchar_t* kIni = L"C:\\ProgramData\\MicMix\\settings2.ini";

#pragma pack(push, 8)
struct MMShared {
    uint32_t magic, version, sampleRate, capFrames;  // 0
    volatile LONG enabled;                           // 16
    volatile float volume;                           // 20
    volatile LONG64 writePos;                        // 24
    volatile LONG64 helperTick;                      // 32
    volatile LONG64 readerTick;                      // 40
    volatile float peak;                             // 48
    volatile LONG voiceAgc;                          // 52  voice auto-gain on/off
    char capturing[196];                             // 56
    uint32_t pad1;                                   // 252
    // ---- diagnostics (256..511)
    volatile LONG hLoops, hMaxGapUs, hSrcCount, hUnderruns, hCatchups, hPackets;   // helper
    volatile float hFillMs, hFillMinMs;
    volatile LONG pCalls, pBlock, pUnderruns, pResyncs, pEnabledCalls;            // plugin (audio engine)
    volatile float pAvailMs, pAvailMinMs, pRatio, pSr;
    volatile LONG dState;                                                          // Discord auto open-mic state
    volatile float pAgcDb, pSpeechDb, pNoiseDb;                                   // voice auto-gain
    uint8_t diagPad[256 - 21 * 4];
    float data[1];                                   // 512
};
#pragma pack(pop)
static_assert(offsetof(MMShared, data) == 512, "format");
static const DWORD SHARED_SIZE = 512 + CAP_FRAMES * 2 * sizeof(float);

class SharedFile {
public:
    MMShared* sh = nullptr;
    bool writable = false;
    // create=true : helper (creates the file with open permissions)
    bool open(bool create, bool wantWrite) {
        close();
        PSECURITY_DESCRIPTOR sd = nullptr;
        SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, FALSE};
        if (create) {
            ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:(A;OICI;GA;;;WD)(A;OICI;GA;;;LS)(A;OICI;GA;;;SY)(A;OICI;GA;;;AC)(A;OICI;GA;;;S-1-15-2-2)S:(ML;OICI;NW;;;LW)",
                SDDL_REVISION_1, &sd, nullptr);
            sa.lpSecurityDescriptor = sd;
            CreateDirectoryW(kDir, sd ? &sa : nullptr);
        }
        writable = wantWrite;
        f_ = CreateFileW(kBuf, wantWrite ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         sd ? &sa : nullptr, create ? OPEN_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f_ == INVALID_HANDLE_VALUE && wantWrite && !create) {
            writable = false;
            f_ = CreateFileW(kBuf, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        }
        if (f_ != INVALID_HANDLE_VALUE && create && sd) SetFileSecurityW(kBuf, DACL_SECURITY_INFORMATION, sd);
        if (sd) LocalFree(sd);
        if (f_ == INVALID_HANDLE_VALUE) return false;

        LARGE_INTEGER sz;
        GetFileSizeEx(f_, &sz);
        if (sz.QuadPart < SHARED_SIZE) {
            if (!create) { close(); return false; }
            LARGE_INTEGER li; li.QuadPart = SHARED_SIZE;
            SetFilePointerEx(f_, li, nullptr, FILE_BEGIN);
            SetEndOfFile(f_);
        }
        m_ = CreateFileMappingW(f_, nullptr, writable ? PAGE_READWRITE : PAGE_READONLY, 0, SHARED_SIZE, nullptr);
        if (!m_) { close(); return false; }
        sh = (MMShared*)MapViewOfFile(m_, writable ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, SHARED_SIZE);
        if (!sh) { close(); return false; }
        if (create && (sh->magic != MM_MAGIC2 || sh->capFrames != CAP_FRAMES)) {
            memset(sh, 0, 512);
            sh->version = 2;
            sh->sampleRate = SR;
            sh->capFrames = CAP_FRAMES;
            sh->volume = 1.0f;
            sh->magic = MM_MAGIC2;
        }
        if (sh->magic != MM_MAGIC2) { close(); return false; }
        return true;
    }
    void close() {
        if (sh) UnmapViewOfFile(sh);
        if (m_) CloseHandle(m_);
        if (f_ != INVALID_HANDLE_VALUE) CloseHandle(f_);
        sh = nullptr; m_ = nullptr; f_ = INVALID_HANDLE_VALUE;
    }
    ~SharedFile() { close(); }
private:
    HANDLE f_ = INVALID_HANDLE_VALUE, m_ = nullptr;
};

static bool alive(volatile LONG64* tick) {
    LONG64 t = InterlockedCompareExchange64(tick, 0, 0);
    return t && GetTickCount64() - (uint64_t)t < 1500;
}

// =============================================================== settings (ini in ProgramData)
struct Settings {
    bool enabled = false;
    int volume = 100;
    bool whitelistMode = true;
    bool voiceAgc = true;
    std::vector<std::wstring> white{L"brave.exe"};
    std::vector<std::wstring> black{L"discord.exe"};
};
static std::vector<std::wstring> splitList(const std::wstring& s) {
    std::vector<std::wstring> v;
    size_t a = 0;
    while (a <= s.size()) {
        size_t b = s.find(L';', a);
        if (b == std::wstring::npos) b = s.size();
        std::wstring t = lower(s.substr(a, b - a));
        while (!t.empty() && iswspace(t.back())) t.pop_back();
        while (!t.empty() && iswspace(t.front())) t.erase(t.begin());
        if (!t.empty() && std::find(v.begin(), v.end(), t) == v.end()) v.push_back(t);
        a = b + 1;
    }
    return v;
}
static std::wstring joinList(const std::vector<std::wstring>& v) {
    std::wstring s;
    for (auto& x : v) { if (!s.empty()) s += L";"; s += x; }
    return s;
}
static std::wstring iniGet(const wchar_t* k, const wchar_t* def) {
    wchar_t b[4096];
    GetPrivateProfileStringW(L"MicMix", k, def, b, 4096, kIni);
    return b;
}
static Settings loadSettings() {
    Settings s;
    s.enabled = iniGet(L"enabled", L"0") == L"1";
    s.volume = _wtoi(iniGet(L"level", L"100").c_str());
    s.whitelistMode = iniGet(L"mode", L"whitelist") != L"blacklist";
    s.voiceAgc = iniGet(L"voiceagc", L"1") == L"1";
    s.white = splitList(iniGet(L"whitelist", L"brave.exe"));
    s.black = splitList(iniGet(L"blacklist", L"discord.exe"));
    return s;
}
static void saveSettings(const Settings& s) {
    WritePrivateProfileStringW(L"MicMix", L"enabled", s.enabled ? L"1" : L"0", kIni);
    WritePrivateProfileStringW(L"MicMix", L"level", std::to_wstring(s.volume).c_str(), kIni);
    WritePrivateProfileStringW(L"MicMix", L"voiceagc", s.voiceAgc ? L"1" : L"0", kIni);
    WritePrivateProfileStringW(L"MicMix", L"mode", s.whitelistMode ? L"whitelist" : L"blacklist", kIni);
    WritePrivateProfileStringW(L"MicMix", L"whitelist", joinList(s.white).c_str(), kIni);
    WritePrivateProfileStringW(L"MicMix", L"blacklist", joinList(s.black).c_str(), kIni);
}

// =============================================================== processes and audio sessions
struct ProcInfo { DWORD pid, parent; std::wstring exe; };
static std::vector<ProcInfo> snapshot() {
    std::vector<ProcInfo> v;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return v;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    if (Process32FirstW(s, &e)) {
        do { v.push_back({e.th32ProcessID, e.th32ParentProcessID, lower(e.szExeFile)}); } while (Process32NextW(s, &e));
    }
    CloseHandle(s);
    return v;
}
static DWORD findRootPid(const std::vector<ProcInfo>& ps, const std::wstring& exe) {
    for (auto& p : ps) {
        if (p.exe != exe) continue;
        bool parentSame = false;
        for (auto& q : ps) if (q.pid == p.parent && q.exe == exe) { parentSame = true; break; }
        if (!parentSame) return p.pid;
    }
    return 0;
}
static bool processAlive(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    bool a = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return a;
}
// exe names of apps that have an audio session on any output device
static std::vector<std::wstring> audioApps() {
    std::set<DWORD> pids;
    IMMDeviceEnumerator* en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&en))) {
        IMMDeviceCollection* col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
            UINT n = 0;
            col->GetCount(&n);
            for (UINT i = 0; i < n; i++) {
                IMMDevice* d = nullptr;
                if (FAILED(col->Item(i, &d))) continue;
                IAudioSessionManager2* m = nullptr;
                if (SUCCEEDED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&m))) {
                    IAudioSessionEnumerator* se = nullptr;
                    if (SUCCEEDED(m->GetSessionEnumerator(&se))) {
                        int c = 0;
                        se->GetCount(&c);
                        for (int k = 0; k < c; k++) {
                            IAudioSessionControl* sc = nullptr;
                            if (FAILED(se->GetSession(k, &sc))) continue;
                            IAudioSessionControl2* s2 = nullptr;
                            if (SUCCEEDED(sc->QueryInterface(__uuidof(IAudioSessionControl2), (void**)&s2))) {
                                AudioSessionState st = AudioSessionStateExpired;
                                s2->GetState(&st);
                                DWORD pid = 0;
                                s2->GetProcessId(&pid);
                                if (s2->IsSystemSoundsSession() != S_OK && st != AudioSessionStateExpired && pid)
                                    pids.insert(pid);
                                s2->Release();
                            }
                            sc->Release();
                        }
                        se->Release();
                    }
                    m->Release();
                }
                d->Release();
            }
            col->Release();
        }
        en->Release();
    }
    std::set<std::wstring> names;
    for (auto& p : snapshot())
        if (pids.count(p.pid) && p.exe != L"audiodg.exe" && p.exe != L"rundll32.exe") names.insert(p.exe);
    return std::vector<std::wstring>(names.begin(), names.end());
}

// =============================================================== per-process loopback capture
class ActivateHandler : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    HANDLE done;
    HRESULT hr = E_FAIL;
    IAudioClient* client = nullptr;
    ActivateHandler() { done = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    virtual ~ActivateHandler() { SafeRelease(client); CloseHandle(done); }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        else if (riid == __uuidof(IAgileObject))
            *ppv = static_cast<IAgileObject*>(this);
        else { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&ref_); if (!r) delete this; return r; }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        HRESULT hrAct = E_FAIL;
        IUnknown* unk = nullptr;
        HRESULT h = op->GetActivateResult(&hrAct, &unk);
        if (SUCCEEDED(h) && SUCCEEDED(hrAct) && unk) hr = unk->QueryInterface(__uuidof(IAudioClient), (void**)&client);
        else hr = FAILED(h) ? h : (FAILED(hrAct) ? hrAct : E_FAIL);
        if (unk) unk->Release();
        SetEvent(done);
        return S_OK;
    }
private:
    LONG ref_ = 1;
};

static HRESULT activateLoopback(DWORD pid, IAudioClient** out);
static HRESULT openLoopbackPcm16(DWORD pid, HANDLE evt, IAudioClient** outClient, IAudioCaptureClient** outCap) {
    IAudioClient* ac = nullptr;
    HRESULT hr = activateLoopback(pid, &ac);
    if (FAILED(hr)) return hr;
    WAVEFORMATEX wf = {};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = SR;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = SR * 4;
    hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED,
                        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM,
                        2000000, 0, &wf, nullptr);
    if (SUCCEEDED(hr)) hr = ac->SetEventHandle(evt);
    IAudioCaptureClient* cap = nullptr;
    if (SUCCEEDED(hr)) hr = ac->GetService(__uuidof(IAudioCaptureClient), (void**)&cap);
    if (SUCCEEDED(hr)) hr = ac->Start();
    if (FAILED(hr)) { SafeRelease(cap); SafeRelease(ac); return hr; }
    *outClient = ac;
    *outCap = cap;
    return S_OK;
}
static HRESULT activateLoopback(DWORD pid, IAudioClient** out) {
    AUDIOCLIENT_ACTIVATION_PARAMS ap = {};
    ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    ap.ProcessLoopbackParams.TargetProcessId = pid;
    ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    PROPVARIANT pv;
    PropVariantInit(&pv);
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(ap);
    pv.blob.pBlobData = (BYTE*)&ap;

    ActivateHandler* h = new ActivateHandler();
    IActivateAudioInterfaceAsyncOperation* op = nullptr;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, h, &op);
    if (SUCCEEDED(hr)) hr = WaitForSingleObject(h->done, 5000) == WAIT_OBJECT_0 ? h->hr : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    IAudioClient* ac = nullptr;
    if (SUCCEEDED(hr) && h->client) { ac = h->client; ac->AddRef(); }
    SafeRelease(op);
    h->Release();
    if (FAILED(hr) || !ac) { SafeRelease(ac); return FAILED(hr) ? hr : E_FAIL; }
    *out = ac;
    return S_OK;
}
static HRESULT openLoopback(DWORD pid, HANDLE evt, IAudioClient** outClient, IAudioCaptureClient** outCap, bool* isFloat) {
    IAudioClient* ac = nullptr;
    HRESULT hr = activateLoopback(pid, &ac);
    *isFloat = false;
    if (FAILED(hr)) return hr;
    WAVEFORMATEX wf = {};
    wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wf.nChannels = 2;
    wf.nSamplesPerSec = SR;
    wf.wBitsPerSample = 32;
    wf.nBlockAlign = 8;
    wf.nAvgBytesPerSec = SR * 8;
    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM;
    hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, &wf, nullptr);
    *isFloat = SUCCEEDED(hr);
    if (FAILED(hr)) {
        // some builds only accept integer PCM for process loopback: reactivate and use 16-bit
        SafeRelease(ac);
        return openLoopbackPcm16(pid, evt, outClient, outCap);
    }
    if (SUCCEEDED(hr)) hr = ac->SetEventHandle(evt);
    IAudioCaptureClient* cap = nullptr;
    if (SUCCEEDED(hr)) hr = ac->GetService(__uuidof(IAudioCaptureClient), (void**)&cap);
    if (SUCCEEDED(hr)) hr = ac->Start();
    if (FAILED(hr)) { SafeRelease(cap); SafeRelease(ac); return hr; }
    *outClient = ac;
    *outCap = cap;
    return S_OK;
}

// Band-limited fractional-delay interpolation: 16-tap Kaiser-windowed sinc, 512 phases
// with linear blending between phases (studio-grade, far below audibility).
struct SincTable {
    static const int TAPS = 16, HALF = 8, PHASES = 512;
    float h[PHASES + 1][TAPS];
    SincTable() {
        const double beta = 9.0, cutoff = 0.98;
        auto bessel0 = [](double x) { double s = 1, t = 1; for (int k = 1; k < 30; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; } return s; };
        double i0b = bessel0(beta);
        for (int p = 0; p <= PHASES; p++) {
            double frac = (double)p / PHASES, sum = 0;
            for (int j = 0; j < TAPS; j++) {
                double x = (j - (HALF - 1)) - frac;              // distance from the output point
                double sx = x == 0 ? 1.0 : std::sin(M_PI * cutoff * x) / (M_PI * x) / cutoff;
                double r = x / HALF;
                double win = std::fabs(r) >= 1 ? 0 : bessel0(beta * std::sqrt(1 - r * r)) / i0b;
                h[p][j] = (float)(sx * win);
                sum += h[p][j];
            }
            for (int j = 0; j < TAPS; j++) h[p][j] = (float)(h[p][j] / sum);
        }
    }
    static const SincTable& get() { static SincTable t; return t; }
};
// s(i) returns sample at relative index i (i = -7 .. +8 around position k), t in [0,1)
template <class F> static inline float sincAt(F s, float t) {
    const SincTable& T = SincTable::get();
    float fp = t * SincTable::PHASES;
    int p = (int)fp;
    float a = fp - p;
    const float* h0 = T.h[p];
    const float* h1 = T.h[p + 1];
    float acc = 0.f;
    for (int j = 0; j < SincTable::TAPS; j++) acc += s(j - (SincTable::HALF - 1)) * (h0[j] + (h1[j] - h0[j]) * a);
    return acc;
}

// 4-point Catmull-Rom interpolation (clean for ratios near 1.0)
static inline float cubic(float p0, float p1, float p2, float p3, float t) {
    return p1 + 0.5f * t * (p2 - p0 + t * (2.f * p0 - 5.f * p1 + 4.f * p2 - p3 + t * (3.f * (p1 - p2) + p3 - p0)));
}
// Smooth limiter: transparent below -1.4 dBFS, rounds peaks instead of hard clipping
static inline float softClip(float x) {
    const float t = 0.85f;
    float a = std::fabs(x);
    if (a <= t) return x;
    float y = t + (1.f - t) * std::tanh((a - t) / (1.f - t));
    return x < 0 ? -y : y;
}


// Automatic loudness normalisation (ITU-R BS.1770 K-weighting, ~400 ms momentary loudness).
// Keeps the music bed at a constant perceived level whatever the track's mastering.
class LoudnessNormalizer {
public:
    static constexpr double kTargetLufs = -26.0;   // background music level under a voice (~ -18 LUFS)
    float gainDb = 0.f;
    float loudness = -70.f;
    void process(float* st, size_t frames) {
        const double a = 1.0 - std::exp(-1.0 / (0.4 * SR));            // 400 ms integration
        const double up = 1.0 - std::exp(-1.0 / (2.5 * SR));           // gain rises slowly (2.5 s)
        const double down = 1.0 - std::exp(-1.0 / (0.25 * SR));        // and falls fast (250 ms) on loud parts
        for (size_t i = 0; i < frames; i++) {
            double ms = 0;
            for (int c = 0; c < 2; c++) {
                double x = st[i * 2 + c];
                double y1 = 1.53512485958697 * x + z1_[c][0];
                z1_[c][0] = -2.69169618940638 * x - (-1.69065929318241) * y1 + z1_[c][1];
                z1_[c][1] = 1.19839281085285 * x - 0.73248077421585 * y1;
                double y2 = y1 + z2_[c][0];
                z2_[c][0] = -2.0 * y1 - (-1.99004745483398) * y2 + z2_[c][1];
                z2_[c][1] = y1 - 0.99007225036621 * y2;
                ms += y2 * y2;
            }
            ms_ += (ms - ms_) * a;
            double lufs = -0.691 + 10.0 * std::log10(ms_ + 1e-12);
            loudness = (float)lufs;
            if (lufs > -55.0) { // only adapt while music actually plays
                double want = std::max(-30.0, std::min(12.0, kTargetLufs - lufs));
                gainDb += (float)((want - gainDb) * (want < gainDb ? down : up));
            }
            float g = (float)std::pow(10.0, gainDb / 20.0);
            st[i * 2] *= g;
            st[i * 2 + 1] *= g;
        }
    }
private:
    double z1_[2][2] = {{0, 0}, {0, 0}}, z2_[2][2] = {{0, 0}, {0, 0}}, ms_ = 0;
};

// Elastic buffer between an app's audio clock and ours.
// Cubic resampling + slow drift correction (max 0.2 %, about 3 cents: inaudible),
// fade in/out on start and on dropouts so there are no clicks.
class Elastic {
public:
    void push(const float* st, size_t frames) {
        buf_.insert(buf_.end(), st, st + frames * 2);
        if (fill() > SR * 0.4) { dropFront((size_t)(fill() - kTarget)); catchups++; } // way too far behind: catch up once
    }
    double fill() const { return (double)(buf_.size() / 2) - pos_; }
    long underruns = 0, catchups = 0;
    double minFill = 1e9;
    void pullAdd(float* out, size_t n) {
        minFill = std::min(minFill, fill());
        // slow, smoothed control loop: follows clock drift, ignores packet jitter
        fillAvg_ += (fill() - fillAvg_) * 0.004;
        double err = (fillAvg_ - kTarget) / kTarget;
        double want = 1.0 + std::max(-0.002, std::min(0.002, err * 0.0015));
        ratio_ += (want - ratio_) * 0.004;
        if (!primed_ && fill() >= kTarget) primed_ = true;
        size_t frames = buf_.size() / 2;
        for (size_t i = 0; i < n; i++) {
            size_t k = (size_t)pos_;
            bool ok = primed_ && k + SincTable::HALF < frames;
            if (ok) {
                float t = (float)(pos_ - (double)k);
                for (int c = 0; c < 2; c++)
                    last_[c] = sincAt([&](int j) { long q = (long)k + j; return q < 0 ? 0.f : buf_[(size_t)q * 2 + c]; }, t);
                pos_ += ratio_;
                gain_ += (1.f - gain_) * 0.004f;   // ~5 ms fade in
            } else {
                if (primed_) underruns++;
                primed_ = false;                    // wait for a full cushion before resuming
                gain_ *= 0.99f;                     // ~2 ms fade out on the last sample
            }
            out[i * 2] += last_[0] * gain_;
            out[i * 2 + 1] += last_[1] * gain_;
        }
        size_t used = (size_t)pos_;
        if (used > SincTable::HALF + 2) dropFront(used - SincTable::HALF - 1);
    }
private:
    static constexpr double kTarget = SR * 0.02; // 20 ms cushion
    std::vector<float> buf_;
    double pos_ = 0.0, ratio_ = 1.0, fillAvg_ = kTarget;
    float gain_ = 0.f, last_[2] = {0.f, 0.f};
    bool primed_ = false;
    void dropFront(size_t frames) {
        frames = std::min(frames, buf_.size() / 2);
        buf_.erase(buf_.begin(), buf_.begin() + frames * 2);
        pos_ = std::max(0.0, pos_ - (double)frames);
    }
};

// =============================================================== drawing helpers (GDI+, dark theme)
static ULONG_PTR g_gdip = 0;
static void gdipInit() {
    if (g_gdip) return;
    Gdiplus::GdiplusStartupInput in;
    Gdiplus::GdiplusStartup(&g_gdip, &in, nullptr);
}
namespace ui {
const COLORREF BG = RGB(32, 32, 32), CARD = RGB(44, 44, 44), CARD2 = RGB(60, 60, 60), TEXT = RGB(236, 236, 236),
               SUB = RGB(150, 150, 150), ACC = RGB(76, 141, 255), ON = RGB(46, 204, 113), WARN = RGB(240, 180, 60),
               DARK = RGB(18, 18, 18);
static Gdiplus::Color col(COLORREF x, BYTE a = 255) { return Gdiplus::Color(a, GetRValue(x), GetGValue(x), GetBValue(x)); }
static Gdiplus::RectF rf(const RECT& r) { return Gdiplus::RectF((float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top)); }
static void fillRound(Gdiplus::Graphics& g, const RECT& r, float rad, COLORREF c) {
    Gdiplus::RectF f = rf(r);
    float d = std::min(rad * 2, std::min(f.Width, f.Height));
    Gdiplus::GraphicsPath p;
    p.AddArc(f.X, f.Y, d, d, 180, 90);
    p.AddArc(f.X + f.Width - d, f.Y, d, d, 270, 90);
    p.AddArc(f.X + f.Width - d, f.Y + f.Height - d, d, d, 0, 90);
    p.AddArc(f.X, f.Y + f.Height - d, d, d, 90, 90);
    p.CloseFigure();
    Gdiplus::SolidBrush b(col(c));
    g.FillPath(&b, &p);
}
static void fillCircle(Gdiplus::Graphics& g, float cx, float cy, float r, COLORREF c) {
    Gdiplus::SolidBrush b(col(c));
    g.FillEllipse(&b, cx - r, cy - r, r * 2, r * 2);
}
static void text(Gdiplus::Graphics& g, const std::wstring& s, const RECT& r, Gdiplus::Font* f, COLORREF c,
                 Gdiplus::StringAlignment h = Gdiplus::StringAlignmentNear) {
    Gdiplus::StringFormat sf;
    sf.SetAlignment(h);
    sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sf.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    sf.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    Gdiplus::SolidBrush b(col(c));
    g.DrawString(s.c_str(), -1, f, rf(r), &sf, &b);
}
static void setup(Gdiplus::Graphics& g) {
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
}
} // namespace ui

// Tray icon: round badge with a note, green when ON, grey when OFF
static HICON makeTrayIcon(bool on) {
    int s = GetSystemMetrics(SM_CXSMICON) * 2;
    Gdiplus::Bitmap bmp(s, s, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&bmp);
        ui::setup(g);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));
        ui::fillCircle(g, s / 2.f, s / 2.f, s / 2.f - 1, on ? ui::ON : RGB(110, 110, 110));
        Gdiplus::Font f(L"Segoe UI Symbol", s * 0.55f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        RECT r = {0, 0, s, s - s / 16};
        ui::text(g, L"\u266B", r, &f, on ? ui::DARK : RGB(235, 235, 235), Gdiplus::StringAlignmentCenter);
    }
    HICON h = nullptr;
    bmp.GetHICON(&h);
    return h;
}

// =============================================================== hidden helper (rundll32 "<dll>",MicMixHelper)
struct Source {
    std::wstring exe;
    DWORD pid = 0;
    IAudioClient* client = nullptr;
    IAudioCaptureClient* cap = nullptr;
    HANDLE evt = nullptr;
    bool isFloat = false;
    std::atomic<bool> dead{false};
    Elastic el;
    ~Source() {
        if (client) client->Stop();
        SafeRelease(cap);
        SafeRelease(client);
        if (evt) CloseHandle(evt);
    }
};

// one mutex per DLL file, so a newer DLL never waits on an older helper (it replaces it instead)
static std::wstring helperMutexName() {
    wchar_t dll[MAX_PATH] = L"";
    GetModuleFileNameW(g_inst, dll, MAX_PATH);
    std::wstring n = lower(dll);
    size_t sl = n.find_last_of(L"\\/");
    if (sl != std::wstring::npos) n = n.substr(sl + 1);
    return L"Local\\MicMixHelper_" + n;
}
#define WM_MMTRAY (WM_APP + 1)
enum { IDM_TOGGLE = 3001, IDM_PANEL, IDM_EXIT };

static NOTIFYICONDATAW g_nid = {};
static bool g_helperQuit = false;
static int g_trayState = -1;
static UINT g_taskbarCreated = 0;

static void trayShow(bool on, DWORD what) {
    if (g_nid.hIcon) DestroyIcon(g_nid.hIcon);
    g_nid.cbSize = sizeof(g_nid);
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_MMTRAY;
    g_nid.hIcon = makeTrayIcon(on);
    wcscpy_s(g_nid.szTip, on ? L"MicMix: music to mic ON (click to turn off)" : L"MicMix: music to mic OFF (click to turn on)");
    Shell_NotifyIconW(what, &g_nid);
    g_trayState = on ? 1 : 0;
}
static void toggleEnabled() {
    Settings s = loadSettings();
    s.enabled = !s.enabled;
    saveSettings(s);
}
static LRESULT CALLBACK HelperWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbarCreated && msg == g_taskbarCreated) { trayShow(g_trayState == 1, NIM_ADD); return 0; }
    if (msg == WM_MMTRAY) {
        if (lp == WM_LBUTTONUP) {
            toggleEnabled();
        } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            HMENU m = CreatePopupMenu();
            AppendMenuW(m, MF_STRING, IDM_TOGGLE, g_trayState == 1 ? L"Turn music to mic OFF" : L"Turn music to mic ON");
            AppendMenuW(m, MF_STRING, IDM_PANEL, L"Open Equalizer APO");
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit MicMix capture");
            POINT pt;
            GetCursorPos(&pt);
            SetForegroundWindow(hwnd);
            TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
            PostMessageW(hwnd, WM_NULL, 0, 0);
            DestroyMenu(m);
        }
        return 0;
    }
    if (msg == WM_COMMAND) {
        switch (LOWORD(wp)) {
        case IDM_TOGGLE: toggleEnabled(); break;
        case IDM_PANEL: ShellExecuteW(nullptr, L"open", L"C:\\Program Files\\EqualizerAPO\\Editor.exe", nullptr, nullptr, SW_SHOWNORMAL); break;
        case IDM_EXIT: g_helperQuit = true; break;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Stops helpers started from older versions of this DLL
static void killOtherHelpers() {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(g_inst, self, MAX_PATH);
    std::wstring me = lower(self);
    DWORD myPid = GetCurrentProcessId();
    for (auto& p : snapshot()) {
        if (p.exe != L"rundll32.exe" || p.pid == myPid) continue;
        HANDLE ms = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, p.pid);
        if (ms == INVALID_HANDLE_VALUE) continue;
        MODULEENTRY32W m{};
        m.dwSize = sizeof(m);
        bool kill = false;
        if (Module32FirstW(ms, &m)) {
            do {
                if (lower(m.szModule).rfind(L"micmixapo", 0) == 0 && lower(m.szExePath) != me) kill = true;
            } while (Module32NextW(ms, &m));
        }
        CloseHandle(ms);
        if (kill) {
            HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, p.pid);
            if (h) { TerminateProcess(h, 0); CloseHandle(h); }
        }
    }
}


// ---------------------------------------------------------------- Discord auto open-mic (local RPC)
// While music plays, MicMix connects to the Discord client over local RPC and switches voice
// activity to a manual threshold of -100 dB (mic fully open). When the music stops, it simply
// disconnects: Discord itself restores the exact settings that were there before.
// Credentials (your own Discord application) are stored per user in HKCU\Software\MicMix.

static const wchar_t* kRegKey = L"Software\\MicMix";
static std::wstring regGet(const wchar_t* name) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return L"";
    wchar_t buf[2048];
    DWORD sz = sizeof(buf), type = 0;
    std::wstring out;
    if (RegQueryValueExW(k, name, nullptr, &type, (BYTE*)buf, &sz) == ERROR_SUCCESS && type == REG_SZ)
        out.assign(buf, wcsnlen(buf, sz / sizeof(wchar_t)));
    RegCloseKey(k);
    return out;
}
static void regSet(const wchar_t* name, const std::wstring& v) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(), (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(k);
}
static std::string narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) if (c < 128) s += (char)c;
    return s;
}
static std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }
static std::string trimS(std::string s) {
    while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
    while (!s.empty() && isspace((unsigned char)s.front())) s.erase(s.begin());
    return s;
}
// tiny JSON helpers (enough for the few fields we read)
static std::string jsonStr(const std::string& j, const std::string& key) {
    std::string pat = "\"" + key + "\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) return "";
    p = j.find(':', p + pat.size());
    if (p == std::string::npos) return "";
    p = j.find('"', p);
    if (p == std::string::npos) return "";
    size_t e = j.find('"', p + 1);
    if (e == std::string::npos) return "";
    return j.substr(p + 1, e - p - 1);
}
static std::string urlEnc(const std::string& s) {
    std::string o;
    char b[4];
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
        else { snprintf(b, sizeof(b), "%%%02X", c); o += b; }
    }
    return o;
}

// HTTPS POST to discord.com/api/oauth2/token
static std::string discordTokenRequest(const std::string& body) {
    std::string out;
    HINTERNET s = WinHttpOpen(L"MicMix/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) s = WinHttpOpen(L"MicMix/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) return out;
    HINTERNET c = WinHttpConnect(s, L"discord.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", L"/api/oauth2/token", nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (r) {
        const wchar_t* hdr = L"Content-Type: application/x-www-form-urlencoded\r\n";
        if (WinHttpSendRequest(r, hdr, (DWORD)-1L, (LPVOID)body.data(), (DWORD)body.size(), (DWORD)body.size(), 0) &&
            WinHttpReceiveResponse(r, nullptr)) {
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(r, &avail) && avail) {
                std::string chunk(avail, '\0');
                DWORD rd = 0;
                if (!WinHttpReadData(r, &chunk[0], avail, &rd) || !rd) break;
                out.append(chunk.data(), rd);
            }
        }
        WinHttpCloseHandle(r);
    }
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return out;
}

enum DiscordState : LONG {
    DS_OFF = 0,          // feature disabled or no music
    DS_NO_CREDS = 1,     // client id / secret missing
    DS_NO_DISCORD = 2,   // Discord not running
    DS_AUTHORIZE = 3,    // waiting for "Authorize" in Discord
    DS_OPEN = 4,         // mic forced open while music plays
    DS_ERROR = 5,        // RPC refused (see log)
    DS_LOCKED = 6,       // Voice Isolation profile: Discord ignores outside changes
    DS_STUDIO = 7        // Studio profile: music already goes through
};

// detailed Discord exchange log: C:\ProgramData\MicMix\discord.log
static void dlog(const std::string& msg) {
    SYSTEMTIME tm; GetLocalTime(&tm);
    char head[32];
    snprintf(head, sizeof(head), "%02d:%02d:%02d ", tm.wHour, tm.wMinute, tm.wSecond);
    std::string line = head + msg + "\r\n";
    HANDLE f = CreateFileW(L"C:\\ProgramData\\MicMix\\discord.log", FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 512 * 1024) {
        CloseHandle(f);
        f = CreateFileW(L"C:\\ProgramData\\MicMix\\discord.log", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return;
    }
    DWORD w;
    WriteFile(f, line.data(), (DWORD)line.size(), &w, nullptr);
    CloseHandle(f);
}
static std::string clip(const std::string& s, size_t n = 400) { return s.size() > n ? s.substr(0, n) + "..." : s; }
static bool looksLikeOurs(const std::string& mode) {
    if (mode.find("\"auto_threshold\":false") == std::string::npos) return false;
    size_t p = mode.find("\"threshold\":");
    if (p == std::string::npos) return false;
    double t = atof(mode.c_str() + p + 12);
    return t <= -99.0;
}

// keeps only type / auto_threshold / threshold / delay (the shortcut key name can't round-trip)
static std::string jsonScalar(const std::string& j, const char* key) {
    std::string k = std::string("\"") + key + "\":";
    size_t p = j.find(k); if (p == std::string::npos) return "";
    p += k.size(); size_t e = p;
    while (e < j.size() && j[e] != ',' && j[e] != '}') e++;
    return j.substr(p, e - p);
}
// voice settings without the device lists
static std::string stripDevices(std::string d) {
    for (const char* k : {"\"input\":", "\"output\":"}) {
        size_t p = d.find(k);
        if (p == std::string::npos) continue;
        size_t b = d.find('{', p); if (b == std::string::npos) continue;
        int depth = 0; size_t e = b;
        for (; e < d.size(); e++) { if (d[e] == '{') depth++; else if (d[e] == '}' && --depth == 0) break; }
        size_t end = e + 1; if (end < d.size() && d[end] == ',') end++;
        d.erase(p, end - p);
    }
    return d;
}
static std::string minimalMode(const std::string& saved);
static std::string jsonObj(const std::string& j, const std::string& key);
static std::string snapshotOf(const std::string& data) {
    std::string a = jsonScalar(data, "automatic_gain_control"), e = jsonScalar(data, "echo_cancellation"),
                n = jsonScalar(data, "noise_suppression");
    std::string m = "{";
    if (!a.empty()) m += "\"automatic_gain_control\":" + a + ",";
    if (!e.empty()) m += "\"echo_cancellation\":" + e + ",";
    if (!n.empty()) m += "\"noise_suppression\":" + n + ",";
    return m + "\"mode\":" + minimalMode(jsonObj(data, "mode")) + "}";
}
static std::string minimalMode(const std::string& saved) {
    if (saved.empty() || looksLikeOurs(saved)) return "{\"type\":\"VOICE_ACTIVITY\",\"auto_threshold\":true}";
    std::string type = jsonScalar(saved, "type"), at = jsonScalar(saved, "auto_threshold"),
                th = jsonScalar(saved, "threshold"), dl = jsonScalar(saved, "delay");
    if (type.empty()) type = "\"VOICE_ACTIVITY\"";
    std::string m = "{\"type\":" + type;
    if (!at.empty()) m += ",\"auto_threshold\":" + at;
    if (!th.empty()) m += ",\"threshold\":" + th;
    if (!dl.empty()) m += ",\"delay\":" + dl;
    return m + "}";
}

// returns the JSON object that follows "key": (balanced braces), or ""
static std::string jsonObj(const std::string& j, const std::string& key) {
    size_t p = j.find("\"" + key + "\"");
    if (p == std::string::npos) return "";
    p = j.find('{', p);
    if (p == std::string::npos) return "";
    int depth = 0;
    bool str = false;
    for (size_t i = p; i < j.size(); i++) {
        char c = j[i];
        if (str) { if (c == '\\') i++; else if (c == '"') str = false; continue; }
        if (c == '"') str = true;
        else if (c == '{') depth++;
        else if (c == '}') { if (--depth == 0) return j.substr(p, i - p + 1); }
    }
    return "";
}

class DiscordLink {
public:
    std::atomic<LONG> state{DS_OFF};
    std::string lastError;

    // called ~10x per second from its own thread
    void update(bool want) {
        if (!want) {
            if (pipe_ != INVALID_HANDLE_VALUE) { restore(); disconnect(); }
            else if (regGet(L"DiscordRestorePending") == L"1" && GetTickCount() - lastTry_ > 5000) {
                // a previous session ended without restoring (crash, shutdown): fix it now
                lastTry_ = GetTickCount();
                if (connectAuth(false)) { restore(); disconnect(); }
            }
            state = DS_OFF;
            return;
        }
        if (pipe_ != INVALID_HANDLE_VALUE) {
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) { closePipe(); }
            else if (avail >= 8) { int op; std::string j; if (!readFrame(op, j, 100) || op == 2) closePipe(); }
            if (pipe_ != INVALID_HANDLE_VALUE) return;
        }
        DWORD now = GetTickCount();
        if (now - lastTry_ < 4000) return;
        lastTry_ = now;
        if (!connectAuth(true)) return;
        openMic();
    }
    void shutdown() { if (pipe_ != INVALID_HANDLE_VALUE) { restore(); disconnect(); } }
    ~DiscordLink() { shutdown(); }

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    DWORD lastTry_ = 0;
    int nonce_ = 0;

    void closePipe() { if (pipe_ != INVALID_HANDLE_VALUE) { CloseHandle(pipe_); pipe_ = INVALID_HANDLE_VALUE; } }
    void disconnect() { if (pipe_ != INVALID_HANDLE_VALUE) { writeFrame(2, "{}"); closePipe(); } }
    bool writeFrame(int op, const std::string& json) {
        std::string f(8 + json.size(), '\0');
        int32_t o = op, l = (int32_t)json.size();
        memcpy(&f[0], &o, 4);
        memcpy(&f[4], &l, 4);
        memcpy(&f[8], json.data(), json.size());
        DWORD w = 0;
        return WriteFile(pipe_, f.data(), (DWORD)f.size(), &w, nullptr) && w == f.size();
    }
    bool readExact(char* p, DWORD n, DWORD timeoutMs) {
        DWORD t0 = GetTickCount();
        while (n) {
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) return false;
            if (!avail) { if (GetTickCount() - t0 > timeoutMs) return false; Sleep(10); continue; }
            DWORD rd = 0;
            if (!ReadFile(pipe_, p, std::min(n, avail), &rd, nullptr) || !rd) return false;
            p += rd; n -= rd;
        }
        return true;
    }
    bool readFrame(int& op, std::string& json, DWORD timeoutMs) {
        char h[8];
        if (!readExact(h, 8, timeoutMs)) return false;
        int32_t o, l;
        memcpy(&o, h, 4); memcpy(&l, h + 4, 4);
        if (l < 0 || l > (1 << 20)) return false;
        json.assign(l, '\0');
        if (l && !readExact(&json[0], l, 2000)) return false;
        op = o;
        return true;
    }
    bool command(const std::string& cmd, const std::string& args, std::string& reply, DWORD timeoutMs) {
        std::string n = std::to_string(++nonce_);
        if (!writeFrame(1, "{\"cmd\":\"" + cmd + "\",\"args\":" + args + ",\"nonce\":\"" + n + "\"}")) return false;
        DWORD t0 = GetTickCount();
        while (GetTickCount() - t0 < timeoutMs) {
            int op; std::string j;
            if (!readFrame(op, j, timeoutMs)) return false;
            if (op == 2) { lastError = j; return false; }
            if (jsonStr(j, "nonce") == n) { reply = j; return j.find("\"evt\":\"ERROR\"") == std::string::npos; }
        }
        return false;
    }
    bool exchangeToken(const std::string& body) {
        std::string r = discordTokenRequest(body);
        std::string at = jsonStr(r, "access_token");
        if (at.empty()) { lastError = "token: " + r.substr(0, 200); return false; }
        regSet(L"DiscordAccessToken", widen(at));
        std::string rt = jsonStr(r, "refresh_token");
        if (!rt.empty()) regSet(L"DiscordRefreshToken", widen(rt));
        return true;
    }
    // connects and authenticates; allowPrompt=false never shows the Authorize window
    bool connectAuth(bool allowPrompt) {
        std::string id = trimS(narrow(regGet(L"DiscordClientId")));
        std::string secret = trimS(narrow(regGet(L"DiscordClientSecret")));
        if (id.empty() || secret.empty()) { state = DS_NO_CREDS; return false; }
        for (int i = 0; i < 10 && pipe_ == INVALID_HANDLE_VALUE; i++) {
            std::wstring name = L"\\\\.\\pipe\\discord-ipc-" + std::to_wstring(i);
            pipe_ = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        }
        if (pipe_ == INVALID_HANDLE_VALUE) { state = DS_NO_DISCORD; return false; }
        int op; std::string j;
        if (!writeFrame(0, "{\"v\":1,\"client_id\":\"" + id + "\"}") || !readFrame(op, j, 3000) || op != 1) {
            lastError = "handshake: " + j.substr(0, 200);
            disconnect(); state = DS_ERROR; return false;
        }
        std::string reply;
        std::string at = narrow(regGet(L"DiscordAccessToken"));
        if (!at.empty() && command("AUTHENTICATE", "{\"access_token\":\"" + at + "\"}", reply, 5000)) return true;
        std::string rt = narrow(regGet(L"DiscordRefreshToken"));
        if (!rt.empty() && exchangeToken("client_id=" + urlEnc(id) + "&client_secret=" + urlEnc(secret) +
                                         "&grant_type=refresh_token&refresh_token=" + urlEnc(rt))) {
            at = narrow(regGet(L"DiscordAccessToken"));
            if (command("AUTHENTICATE", "{\"access_token\":\"" + at + "\"}", reply, 5000)) return true;
        }
        if (!allowPrompt) { disconnect(); return false; }
        state = DS_AUTHORIZE;
        if (!command("AUTHORIZE", "{\"client_id\":\"" + id + "\",\"scopes\":[\"rpc\",\"rpc.voice.write\",\"rpc.voice.read\"]}", reply, 120000)) {
            lastError = "authorize: " + reply.substr(0, 200);
            disconnect(); state = DS_ERROR; return false;
        }
        std::string code = jsonStr(reply, "code");
        if (code.empty() || !exchangeToken("client_id=" + urlEnc(id) + "&client_secret=" + urlEnc(secret) +
                                            "&grant_type=authorization_code&code=" + urlEnc(code) +
                                            "&redirect_uri=" + urlEnc("http://localhost"))) {
            disconnect(); state = DS_ERROR; return false;
        }
        at = narrow(regGet(L"DiscordAccessToken"));
        if (!command("AUTHENTICATE", "{\"access_token\":\"" + at + "\"}", reply, 5000)) {
            lastError = "authenticate: " + reply.substr(0, 200);
            disconnect(); state = DS_ERROR; return false;
        }
        return true;
    }
    // Studio = no voice processing at all: music already goes through, so nothing to change
    static bool isStudio(const std::string& data) {
        return jsonScalar(data, "automatic_gain_control") == "false" && jsonScalar(data, "echo_cancellation") == "false" &&
               jsonScalar(data, "noise_suppression") == "false";
    }
    void openMic() {
        std::string reply;
        bool ok = command("GET_VOICE_SETTINGS", "{}", reply, 5000);
        std::string data = jsonObj(reply, "data");
        dlog(std::string("GET before open: ") + (ok ? "" : "FAILED ") + clip(stripDevices(ok ? data : reply), 900));
        if (regGet(L"DiscordRestorePending") != L"1") {
            std::string snap = (ok && !looksLikeOurs(jsonObj(data, "mode"))) ? snapshotOf(data) : "";
            regSet(L"DiscordSavedFull", widen(snap));
            dlog("saved: " + (snap.empty() ? std::string("(nothing valid, will restore automatic sensitivity)") : snap));
        }
        studio_ = false;
        // open: manual threshold -100 dB. Voice isolation / noise suppression would still eat the
        // instrumentals, so they are switched off too (this makes Discord show "Custom").
        std::string args = "{\"echo_cancellation\":false,\"noise_suppression\":false,"
                           "\"mode\":{\"type\":\"VOICE_ACTIVITY\",\"auto_threshold\":false,\"threshold\":-100}}";
        regSet(L"DiscordRestorePending", L"1");
        if (!command("SET_VOICE_SETTINGS", args, reply, 5000)) {
            lastError = "set_voice_settings: " + reply.substr(0, 200);
            dlog("OPEN FAILED: " + clip(reply));
            restore(); disconnect(); state = DS_ERROR; return;
        }
        std::string check;
        lastError.clear();
        state = DS_OPEN;
        if (command("GET_VOICE_SETTINGS", "{}", check, 5000)) {
            std::string d = jsonObj(check, "data");
            dlog("mic opened, Discord now: " + clip(stripDevices(d), 900));
            if (jsonScalar(jsonObj(d, "mode"), "auto_threshold") == "true") {
                // a locked preset profile ignored us
                bool studio = jsonScalar(d, "automatic_gain_control") == "false" && jsonScalar(d, "echo_cancellation") == "false" &&
                              jsonScalar(d, "noise_suppression") == "false";
                state = studio ? DS_STUDIO : DS_LOCKED;
                dlog(studio ? "Studio profile: nothing to change" : "Voice Isolation profile: Discord ignored the change");
            }
        }
    }
    // writes back exactly what was saved before opening the mic
    void restore() {
        if (regGet(L"DiscordRestorePending") != L"1") return;
        std::string snap = narrow(regGet(L"DiscordSavedFull"));
        if (snap.empty()) snap = "{\"mode\":" + minimalMode("") + "}";
        std::string reply;
        bool ok = command("SET_VOICE_SETTINGS", snap, reply, 5000);
        dlog(std::string("restore SET ") + (ok ? "ok: " : "FAILED: ") + clip(snap) + (ok ? "" : " -> " + clip(reply)));
        std::string check;
        if (command("GET_VOICE_SETTINGS", "{}", check, 5000)) dlog("after restore Discord has: " + clip(stripDevices(jsonObj(check, "data")), 900));
        if (ok || reply.find("\"code\":4000") != std::string::npos) regSet(L"DiscordRestorePending", L"0");
        if (!ok) lastError = "restore: " + reply.substr(0, 200);
    }
public:
    // debug: log what Discord currently reports
    void dump() {
        bool was = pipe_ != INVALID_HANDLE_VALUE;
        if (!was && !connectAuth(false)) { dlog("dump: cannot connect"); return; }
        std::string r;
        if (command("GET_VOICE_SETTINGS", "{}", r, 5000)) dlog("dump: " + clip(stripDevices(jsonObj(r, "data")), 1500));
        if (!was) disconnect();
    }
    bool studio_ = false;
};

// Windows 11 ignores timeBeginPeriod for processes without a visible window and may
// put them in "EcoQoS". Opt out of both, and use a high-resolution waitable timer.
static void optOutOfThrottling() {
    struct PPTS { ULONG Version, ControlMask, StateMask; } st = {1, 0x1 | 0x4, 0}; // EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION, both off
    typedef BOOL(WINAPI * SetPI)(HANDLE, int, LPVOID, DWORD);
    auto fn = (SetPI)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");
    if (fn) fn(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &st, sizeof(st));
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
}
static HANDLE makePreciseTimer() {
    HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    if (!t) t = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    return t;
}
static void preciseSleep(HANDLE timer, double ms) {
    LARGE_INTEGER due;
    due.QuadPart = -(LONGLONG)(ms * 10000.0);
    if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 50);
    else Sleep((DWORD)std::max(1.0, ms));
}


// ---------------------------------------------------------------- test recorder
// Touch C:\ProgramData\MicMix\record.request: the helper records 20 s of
//  - rec_mic.wav   : the microphone exactly as apps (Discord) receive it, after Equalizer APO
//  - rec_music.wav : the music reference captured at the source (after loudness normalisation, before volume/ducking)
static const wchar_t* kRecReq = L"C:\\ProgramData\\MicMix\\record.request";
static std::atomic<bool> g_recMusic{false};
static std::atomic<bool> g_recBusy{false};
static std::mutex g_recLock;
static std::vector<float> g_recMusicBuf;

static void writeWavFloat(const wchar_t* path, const std::vector<float>& d, int ch) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    uint32_t dataBytes = (uint32_t)(d.size() * sizeof(float));
    struct { char riff[4]; uint32_t size; char wave[4]; char fmt[4]; uint32_t fmtSize; uint16_t tag, channels; uint32_t rate, bytesPerSec; uint16_t align, bits, cb; char fact[4]; uint32_t factSize, frames; char data[4]; uint32_t dataSize; } h;
    memcpy(h.riff, "RIFF", 4); memcpy(h.wave, "WAVE", 4); memcpy(h.fmt, "fmt ", 4); memcpy(h.fact, "fact", 4); memcpy(h.data, "data", 4);
    h.fmtSize = 18; h.tag = 3; h.channels = (uint16_t)ch; h.rate = SR; h.bytesPerSec = SR * 4 * ch; h.align = (uint16_t)(4 * ch); h.bits = 32; h.cb = 0;
    h.factSize = 4; h.frames = (uint32_t)(d.size() / ch); h.dataSize = dataBytes;
    h.size = 4 + (8 + 18) + (8 + 4) + (8 + dataBytes);
    DWORD w;
    WriteFile(f, &h, sizeof(h), &w, nullptr);
    WriteFile(f, d.data(), dataBytes, &w, nullptr);
    CloseHandle(f);
}

static void recordSession() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<float> mic;
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* dev = nullptr;
    IAudioClient* ac = nullptr;
    IAudioCaptureClient* cap = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en);
    if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(eCapture, eConsole, &dev);
    if (SUCCEEDED(hr)) hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&ac);
    if (SUCCEEDED(hr)) {
        WAVEFORMATEX wf = {};
        wf.wFormatTag = WAVE_FORMAT_IEEE_FLOAT; wf.nChannels = 1; wf.nSamplesPerSec = SR;
        wf.wBitsPerSample = 32; wf.nBlockAlign = 4; wf.nAvgBytesPerSec = SR * 4;
        hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                            10000000, 0, &wf, nullptr);
    }
    if (SUCCEEDED(hr)) hr = ac->GetService(__uuidof(IAudioCaptureClient), (void**)&cap);
    if (SUCCEEDED(hr)) {
        { std::lock_guard<std::mutex> g(g_recLock); g_recMusicBuf.clear(); g_recMusicBuf.reserve(SR * 2 * 21); }
        hr = ac->Start();
        g_recMusic = true;
        const size_t want = SR * 20;
        while (SUCCEEDED(hr) && mic.size() < want) {
            UINT32 pk = 0;
            while (SUCCEEDED(hr = cap->GetNextPacketSize(&pk)) && pk > 0) {
                BYTE* d = nullptr; UINT32 fr = 0; DWORD fl = 0;
                hr = cap->GetBuffer(&d, &fr, &fl, nullptr, nullptr);
                if (FAILED(hr)) break;
                const float* x = (const float*)d;
                for (UINT32 i = 0; i < fr; i++) mic.push_back((fl & AUDCLNT_BUFFERFLAGS_SILENT) ? 0.f : x[i]);
                cap->ReleaseBuffer(fr);
            }
            Sleep(5);
        }
        g_recMusic = false;
        ac->Stop();
    }
    std::vector<float> music;
    { std::lock_guard<std::mutex> g(g_recLock); music.swap(g_recMusicBuf); }
    writeWavFloat(L"C:\\ProgramData\\MicMix\\rec_mic.wav", mic, 1);
    writeWavFloat(L"C:\\ProgramData\\MicMix\\rec_music.wav", music, 2);
    char msg[160];
    snprintf(msg, sizeof(msg), "hr=0x%08lX mic_frames=%zu music_frames=%zu\r\n", (unsigned long)hr, mic.size(), music.size() / 2);
    HANDLE f = CreateFileW(L"C:\\ProgramData\\MicMix\\rec_done.txt", GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, msg, (DWORD)strlen(msg), &w, nullptr); CloseHandle(f); }
    SafeRelease(cap); SafeRelease(ac); SafeRelease(dev); SafeRelease(en);
    CoUninitialize();
    g_recBusy = false;
}

// Audio thread: pulls app audio, mixes it on a steady clock and hands it to the plugin.
// Runs with MMCSS "Pro Audio" priority and never does anything slow (no scans, no COM activation).
struct HelperShared {
    std::mutex lock;
    std::vector<std::shared_ptr<Source>> srcs;
    std::atomic<bool> quit{false};
    MMShared* sh = nullptr;
};

static void audioThread(HelperShared* hs) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    HANDLE avrt = nullptr;
    typedef HANDLE(WINAPI * AvSetFn)(LPCWSTR, LPDWORD);
    HMODULE av = LoadLibraryW(L"avrt.dll");
    if (av) {
        auto fn = (AvSetFn)GetProcAddress(av, "AvSetMmThreadCharacteristicsW");
        DWORD idx = 0;
        if (fn) avrt = fn(L"Pro Audio", &idx);
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HANDLE timer = makePreciseTimer();

    MMShared* sh = hs->sh;
    std::vector<float> conv, mix;
    std::vector<std::shared_ptr<Source>> local;
    LARGE_INTEGER freq, t0;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    double produced = 0.0;
    float peakHold = 0.f;
    LARGE_INTEGER lastLoop = t0;
    LoudnessNormalizer norm;

    while (!hs->quit) {
        { std::lock_guard<std::mutex> g(hs->lock); local = hs->srcs; }
        {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            LONG gap = (LONG)((now.QuadPart - lastLoop.QuadPart) * 1000000 / freq.QuadPart);
            lastLoop = now;
            if (gap > sh->hMaxGapUs) sh->hMaxGapUs = gap;
            InterlockedIncrement(&sh->hLoops);
        }

        for (auto& sp : local) {
            Source& s = *sp;
            if (s.dead) continue;
            UINT32 pk = 0;
            HRESULT hr = S_OK;
            while (SUCCEEDED(hr = s.cap->GetNextPacketSize(&pk)) && pk > 0) {
                BYTE* d = nullptr; UINT32 fr = 0; DWORD fl = 0;
                hr = s.cap->GetBuffer(&d, &fr, &fl, nullptr, nullptr);
                if (FAILED(hr)) break;
                conv.assign((size_t)fr * 2, 0.f);
                if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    if (s.isFloat) memcpy(conv.data(), d, conv.size() * sizeof(float));
                    else { const int16_t* p = (const int16_t*)d; for (size_t k = 0; k < conv.size(); k++) conv[k] = p[k] / 32768.f; }
                }
                s.el.push(conv.data(), fr);
                s.cap->ReleaseBuffer(fr);
                InterlockedIncrement(&sh->hPackets);
            }
            if (FAILED(hr)) s.dead = true;
        }

        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        double due = (double)(t.QuadPart - t0.QuadPart) * SR / (double)freq.QuadPart - produced;
        if (due > SR / 5) { produced += due - SR / 100; due = SR / 100; } // after a long stall (sleep/hibernate)
        size_t n = (size_t)due;
        if (n > 0) {
            mix.assign(n * 2, 0.f);
            for (auto& sp : local) if (!sp->dead) sp->el.pullAdd(mix.data(), n);
            norm.process(mix.data(), n);
            if (g_recMusic) {
                std::lock_guard<std::mutex> g(g_recLock);
                if (g_recMusicBuf.size() < (size_t)SR * 2 * 21) g_recMusicBuf.insert(g_recMusicBuf.end(), mix.begin(), mix.end());
            }
            float vol = sh->volume, pk = 0.f;
            LONG64 w = sh->writePos;
            for (size_t k = 0; k < n; k++) {
                size_t idx = (size_t)((w + (LONG64)k) % CAP_FRAMES) * 2;
                sh->data[idx] = mix[k * 2];
                sh->data[idx + 1] = mix[k * 2 + 1];
                pk = std::max(pk, std::fabs(0.5f * (mix[k * 2] + mix[k * 2 + 1])) * vol);
            }
            InterlockedExchange64(&sh->writePos, w + (LONG64)n);
            produced += (double)n;
            peakHold = std::max(pk, peakHold * 0.9f);
            sh->peak = peakHold;
        }
        {
            long u = 0, c = 0; double fmin = 1e9, fsum = 0; int cnt = 0;
            for (auto& sp : local) if (!sp->dead) {
                u += sp->el.underruns; c += sp->el.catchups;
                fmin = std::min(fmin, sp->el.minFill); fsum += sp->el.fill(); cnt++;
            }
            sh->hUnderruns = u; sh->hCatchups = c; sh->hSrcCount = cnt;
            sh->hFillMs = cnt ? (float)(fsum / cnt * 1000.0 / SR) : 0.f;
            sh->hFillMinMs = cnt && fmin < 1e8 ? (float)(fmin * 1000.0 / SR) : 0.f;
            static ULONGLONG lastReset = 0;
            ULONGLONG nowMs = GetTickCount64();
            if (nowMs - lastReset >= 1000) { lastReset = nowMs; for (auto& sp : local) sp->el.minFill = 1e9; }
        }
        InterlockedExchange64(&sh->helperTick, (LONG64)GetTickCount64());
        local.clear();
        preciseSleep(timer, 2.0);
    }
    if (timer) CloseHandle(timer);
    if (avrt && av) {
        typedef BOOL(WINAPI * AvRevertFn)(HANDLE);
        auto rv = (AvRevertFn)GetProcAddress(av, "AvRevertMmThreadCharacteristics");
        if (rv) rv(avrt);
    }
    CoUninitialize();
}

extern "C" __declspec(dllexport) void CALLBACK MicMixHelper(HWND, HINSTANCE, LPSTR, int) {
    killOtherHelpers();
    optOutOfThrottling();
    HANDLE mx = CreateMutexW(nullptr, TRUE, helperMutexName().c_str());
    if (GetLastError() == ERROR_ALREADY_EXISTS) { if (mx) CloseHandle(mx); return; }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    gdipInit();
    timeBeginPeriod(1);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = HelperWndProc;
    wc.hInstance = g_inst;
    wc.lpszClassName = L"MicMixHelperWnd";
    RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"MicMixHelperWnd", L"MicMix", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, g_inst, nullptr);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_nid.hWnd = hwnd;

    SharedFile buf;
    while (!buf.open(true, true)) Sleep(2000);

    Settings st = loadSettings();
    InterlockedExchange(&buf.sh->enabled, st.enabled ? 1 : 0);
    buf.sh->volume = st.volume / 100.f;
    buf.sh->voiceAgc = st.voiceAgc ? 1 : 0;
    trayShow(st.enabled, NIM_ADD);

    HelperShared hs;
    hs.sh = buf.sh;
    std::thread audio(audioThread, &hs);

    // Discord auto open-mic: follows "music is playing" with a 4 s release
    std::atomic<bool> discWant{false}, discQuit{false};
    MMShared* shp = buf.sh;
    std::thread discord([&] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DiscordLink link;
        DWORD lastCmd = 0; bool forceOn = false;
        while (!discQuit) {
            if (GetTickCount() - lastCmd > 1000) {
                lastCmd = GetTickCount();
                HANDLE f = CreateFileW(L"C:\\ProgramData\\MicMix\\discord.cmd", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
                if (f != INVALID_HANDLE_VALUE) {
                    char b[16] = {}; DWORD n = 0; ReadFile(f, b, 15, &n, nullptr);
                    std::string c(b, n);
                    forceOn = c.rfind("on", 0) == 0;
                    if (c.rfind("dump", 0) == 0) { SetFilePointer(f, 0, nullptr, FILE_BEGIN); SetEndOfFile(f); CloseHandle(f); f = INVALID_HANDLE_VALUE; link.dump(); }
                    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
                } else forceOn = false;
            }
            link.update(discWant || forceOn);
            shp->dState = link.state;
            Sleep(100);
        }
        link.shutdown();
        shp->dState = DS_OFF;
        CoUninitialize();
    });
    ULONGLONG lastMusic = 0;

    FILETIME iniTime = {};
    DWORD lastIni = 0, lastScan = 0, lastLog = GetTickCount();
    LONG prevLoops = 0, prevPk = 0, prevCalls = 0, prevEn = 0;
    buf.sh->pAvailMinMs = 1e9f;
    while (!g_helperQuit) {
        DWORD now = GetTickCount();

        if (now - lastLog >= 1000) {
            lastLog = now;
            MMShared* d = buf.sh;
            SYSTEMTIME tm; GetLocalTime(&tm);
            char line[640];
            LONG loops = d->hLoops, pk = d->hPackets, calls = d->pCalls, en = d->pEnabledCalls;
            snprintf(line, sizeof(line),
                "%02d:%02d:%02d on=%ld vol=%.0f%% | helper loops/s=%ld maxgap=%.1fms src=%ld pkts/s=%ld fill=%.1fms min=%.1fms underruns=%ld catchups=%ld | "
                "mic calls/s=%ld active/s=%ld block=%ld sr=%.0f avail=%.1fms min=%.1fms ratio=%.6f underruns=%ld resyncs=%ld | discord=%ld | agc=%ld gain=%+.1fdB speech=%.1f noise=%.1f | %s\r\n",
                tm.wHour, tm.wMinute, tm.wSecond, (long)d->enabled, d->volume * 100.f,
                (long)(loops - prevLoops), d->hMaxGapUs / 1000.0, (long)d->hSrcCount, (long)(pk - prevPk), d->hFillMs, d->hFillMinMs,
                (long)d->hUnderruns, (long)d->hCatchups,
                (long)(calls - prevCalls), (long)(en - prevEn), (long)d->pBlock, d->pSr, d->pAvailMs,
                d->pAvailMinMs > 1e8f ? -1.f : d->pAvailMinMs, d->pRatio, (long)d->pUnderruns, (long)d->pResyncs, (long)d->dState,
                (long)d->voiceAgc, d->pAgcDb, d->pSpeechDb, d->pNoiseDb,
                (const char*)d->capturing);
            prevLoops = loops; prevPk = pk; prevCalls = calls; prevEn = en;
            d->hMaxGapUs = 0;
            d->pAvailMinMs = 1e9f;
            HANDLE f = CreateFileW(kLog, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, 0, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz;
                if (GetFileSizeEx(f, &sz) && sz.QuadPart > 2 * 1024 * 1024) {
                    CloseHandle(f);
                    f = CreateFileW(kLog, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, 0, nullptr);
                }
                DWORD wr;
                if (f != INVALID_HANDLE_VALUE) { WriteFile(f, line, (DWORD)strlen(line), &wr, nullptr); CloseHandle(f); }
            }
        }

        {
            ULONGLONG t = GetTickCount64();
            bool feature = regGet(L"DiscordAuto") != L"0";
            if (st.enabled && buf.sh->peak > 0.003f) lastMusic = t;          // music above -50 dBFS
            discWant = feature && st.enabled && lastMusic && t - lastMusic < 4000;
        }
        if (now - lastIni >= 200) {
            lastIni = now;
            if (!g_recBusy && GetFileAttributesW(kRecReq) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(kRecReq);
                DeleteFileW(L"C:\\ProgramData\\MicMix\\rec_done.txt");
                g_recBusy = true;
                std::thread(recordSession).detach();
            }
            WIN32_FILE_ATTRIBUTE_DATA fa;
            if (GetFileAttributesExW(kIni, GetFileExInfoStandard, &fa) &&
                CompareFileTime(&fa.ftLastWriteTime, &iniTime) != 0) {
                iniTime = fa.ftLastWriteTime;
                st = loadSettings();
                lastScan = 0; // apply list changes right away
            }
            InterlockedExchange(&buf.sh->enabled, st.enabled ? 1 : 0);
            buf.sh->volume = st.volume / 100.f;
            buf.sh->voiceAgc = st.voiceAgc ? 1 : 0;
            if (g_trayState != (st.enabled ? 1 : 0)) trayShow(st.enabled, NIM_MODIFY);
        }

        if (lastScan == 0 || now - lastScan >= 2000) {
            lastScan = now ? now : 1;
            // slow work happens here, away from the audio thread
            auto ps = snapshot();
            std::set<std::wstring> targets;
            if (st.whitelistMode) {
                for (auto& e : st.white) targets.insert(e);
            } else {
                for (auto& e : audioApps())
                    if (std::find(st.black.begin(), st.black.end(), e) == st.black.end() && e.rfind(L"discord", 0) != 0)
                        targets.insert(e);
            }
            std::vector<std::shared_ptr<Source>> cur;
            { std::lock_guard<std::mutex> g(hs.lock); cur = hs.srcs; }
            std::vector<std::shared_ptr<Source>> keep;
            for (auto& s : cur)
                if (!s->dead && targets.count(s->exe) && processAlive(s->pid)) keep.push_back(s);
            for (auto& e : targets) {
                bool have = false;
                for (auto& s : keep) if (s->exe == e) { have = true; break; }
                if (have) continue;
                DWORD pid = findRootPid(ps, e);
                if (!pid) continue;
                auto s = std::make_shared<Source>();
                s->exe = e;
                s->pid = pid;
                s->evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (SUCCEEDED(openLoopback(pid, s->evt, &s->client, &s->cap, &s->isFloat))) keep.push_back(s);
            }
            { std::lock_guard<std::mutex> g(hs.lock); hs.srcs = keep; }
            cur.clear(); // dropped sources are released here, outside the audio thread

            std::string names;
            for (auto& s : keep) {
                char b[MAX_PATH];
                WideCharToMultiByte(CP_UTF8, 0, s->exe.c_str(), -1, b, MAX_PATH, nullptr, nullptr);
                if (!names.empty()) names += ", ";
                names += b;
            }
            if (names.size() > sizeof(buf.sh->capturing) - 1) names.resize(sizeof(buf.sh->capturing) - 1);
            memcpy((void*)buf.sh->capturing, names.c_str(), names.size() + 1);
        }

        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }

    discQuit = true;
    discord.join();
    hs.quit = true;
    audio.join();
    { std::lock_guard<std::mutex> g(hs.lock); hs.srcs.clear(); }
    InterlockedExchange64(&buf.sh->helperTick, 0);
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    if (g_nid.hIcon) DestroyIcon(g_nid.hIcon);
    DestroyWindow(hwnd);
    timeEndPeriod(1);
    CoUninitialize();
    if (mx) CloseHandle(mx);
}

static bool helperRunning() {
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, helperMutexName().c_str());
    if (h) { CloseHandle(h); return true; }
    return false;
}
static std::wstring helperCommand() {
    wchar_t dll[MAX_PATH], sys[MAX_PATH];
    GetModuleFileNameW(g_inst, dll, MAX_PATH);
    GetSystemDirectoryW(sys, MAX_PATH);
    return L"\"" + std::wstring(sys) + L"\\rundll32.exe\" \"" + dll + L"\",MicMixHelper";
}
static void ensureHelper() {
    std::wstring cmd = helperCommand();
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
        RegSetValueExW(k, L"MicMixHelper", 0, REG_SZ, (const BYTE*)cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
    if (helperRunning()) return;
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> line(cmd.begin(), cmd.end());
    line.push_back(0);
    if (CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// =============================================================== panel (inside the Equalizer APO Editor)
enum { IDC_APPS = 1001, IDC_WHITE, IDC_BLACK, IDC_REFRESH, IDC_ADDW, IDC_ADDB, IDC_REMW, IDC_REMB, IDC_DID, IDC_DSECRET };
static const int PANEL_W = 480, PANEL_H = 620;

struct Panel {
    HWND wnd = nullptr;
    HFONT hfont = nullptr, hicon = nullptr;
    HBRUSH cardBrush = nullptr;
    Gdiplus::Font *fTitle = nullptr, *fBig = nullptr, *fNorm = nullptr, *fSmall = nullptr, *fIcon = nullptr;
    Settings st;
    SharedFile buf;
    DWORD lastHelperTry = 0;
    FILETIME iniTime = {};
    bool dragging = false;
    float peak = 0.f;
    bool capOk = false, micOk = false;
    std::wstring capText;
    LONG discState = -1;
    bool discAuto = true;

    // layout
    const RECT rTitle = {16, 10, 464, 36};
    const RECT rToggle = {16, 42, 464, 96};
    const RECT rVolLbl = {16, 108, 92, 128};
    const RECT rSlider = {100, 108, 404, 128};
    const RECT rVolVal = {410, 108, 464, 128};
    const RECT rLvlLbl = {16, 132, 92, 150};
    const RECT rMeter = {100, 137, 464, 145};
    const RECT rSeg = {16, 162, 464, 194};
    const RECT rHint = {16, 196, 464, 214};
    const RECT rAgcRow = {16, 448, 464, 474};
    const RECT rAgcSwitch = {420, 451, 464, 471};
    const RECT rDiscRow = {16, 478, 464, 504};
    const RECT rDiscSwitch = {420, 481, 464, 501};
    const RECT rDidLbl = {16, 508, 236, 524}, rDsecLbl = {244, 508, 464, 524};
    const RECT rDidBox = {16, 526, 236, 552}, rDsecBox = {244, 526, 464, 552};
    const RECT rStatus = {16, 564, 464, 586};
    const RECT rDiscStatus = {16, 588, 464, 610};
    static const int colW = 144, x1 = 16, x2 = 168, x3 = 320, yLbl = 222, yList = 244, hList = 128;

    HWND item(int id) { return GetDlgItem(wnd, id); }
    RECT segHalf(bool white) {
        RECT r = rSeg;
        int mid = (r.left + r.right) / 2;
        if (white) r.right = mid; else r.left = mid;
        InflateRect(&r, -3, -3);
        return r;
    }
    void mkButton(const wchar_t* txt, int x, int y, int w, int h, int id) {
        HWND c = CreateWindowExW(0, L"BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW | WS_TABSTOP, x, y, w, h, wnd,
                                 (HMENU)(INT_PTR)id, g_inst, nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)(id == IDC_REFRESH ? hicon : hfont), TRUE);
    }
    void mkList(int x, int id) {
        HWND c = CreateWindowExW(0, L"LISTBOX", L"",
                                 WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT |
                                     LBS_OWNERDRAWFIXED | LBS_HASSTRINGS,
                                 x + 4, yList + 4, colW - 8, hList - 8, wnd, (HMENU)(INT_PTR)id, g_inst, nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)hfont, TRUE);
        SetWindowTheme(c, L"DarkMode_Explorer", nullptr);
    }
    void build() {
        gdipInit();
        NONCLIENTMETRICSW ncm = {};
        ncm.cbSize = sizeof(ncm);
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        hfont = CreateFontIndirectW(&ncm.lfMessageFont);
        LOGFONTW lf = ncm.lfMessageFont;
        wcscpy_s(lf.lfFaceName, L"Segoe MDL2 Assets");
        hicon = CreateFontIndirectW(&lf);
        cardBrush = CreateSolidBrush(ui::CARD);
        fTitle = new Gdiplus::Font(L"Segoe UI Semibold", 13.f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);
        fBig = new Gdiplus::Font(L"Segoe UI Semibold", 13.f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);
        fNorm = new Gdiplus::Font(L"Segoe UI", 9.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);
        fSmall = new Gdiplus::Font(L"Segoe UI", 8.5f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);

        mkList(x1, IDC_APPS);
        mkList(x2, IDC_WHITE);
        mkList(x3, IDC_BLACK);
        int yb = yList + hList + 8;
        mkButton(L"Add to whitelist", x1, yb, colW, 28, IDC_ADDW);
        mkButton(L"Add to blacklist", x1, yb + 34, colW, 28, IDC_ADDB);
        mkButton(L"Remove", x2, yb, colW, 28, IDC_REMW);
        mkButton(L"Remove", x3, yb, colW, 28, IDC_REMB);
        mkButton(L"\uE72C", x1 + colW - 24, yLbl - 2, 24, 22, IDC_REFRESH);
        auto mkEdit = [&](const RECT& r, int id, bool pw, const std::wstring& v) {
            HWND e = CreateWindowExW(0, L"EDIT", v.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | (pw ? ES_PASSWORD : 0),
                                     r.left + 8, r.top + 5, r.right - r.left - 16, r.bottom - r.top - 10, wnd,
                                     (HMENU)(INT_PTR)id, g_inst, nullptr);
            SendMessageW(e, WM_SETFONT, (WPARAM)hfont, TRUE);
        };
        mkEdit(rDidBox, IDC_DID, false, regGet(L"DiscordClientId"));
        mkEdit(rDsecBox, IDC_DSECRET, true, regGet(L"DiscordClientSecret"));
        discAuto = regGet(L"DiscordAuto") != L"0";
    }
    void destroyRes() {
        delete fTitle; delete fBig; delete fNorm; delete fSmall;
        if (hfont) DeleteObject(hfont);
        if (hicon) DeleteObject(hicon);
        if (cardBrush) DeleteObject(cardBrush);
    }

    void fillList(int id, const std::vector<std::wstring>& v) {
        HWND c = item(id);
        SendMessageW(c, LB_RESETCONTENT, 0, 0);
        for (auto& s : v) SendMessageW(c, LB_ADDSTRING, 0, (LPARAM)s.c_str());
    }
    std::wstring selected(int id) {
        HWND c = item(id);
        int i = (int)SendMessageW(c, LB_GETCURSEL, 0, 0);
        if (i < 0) return L"";
        wchar_t b[MAX_PATH] = L"";
        if (SendMessageW(c, LB_GETTEXTLEN, i, 0) < MAX_PATH) SendMessageW(c, LB_GETTEXT, i, (LPARAM)b);
        return b;
    }
    void refreshApps() { fillList(IDC_APPS, audioApps()); }
    void showLists() {
        fillList(IDC_WHITE, st.white);
        fillList(IDC_BLACK, st.black);
    }
    void apply() {
        saveSettings(st);
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExW(kIni, GetFileExInfoStandard, &fa)) iniTime = fa.ftLastWriteTime;
        if (buf.sh && buf.writable) {
            InterlockedExchange(&buf.sh->enabled, st.enabled ? 1 : 0);
            buf.sh->volume = st.volume / 100.f;
            buf.sh->voiceAgc = st.voiceAgc ? 1 : 0;
        }
        InvalidateRect(wnd, nullptr, FALSE);
    }
    void addTo(std::vector<std::wstring>& v, std::vector<std::wstring>& other) {
        std::wstring e = lower(selected(IDC_APPS));
        if (e.empty()) return;
        if (std::find(v.begin(), v.end(), e) == v.end()) v.push_back(e);
        other.erase(std::remove(other.begin(), other.end(), e), other.end());
        apply();
        showLists();
    }
    void removeFrom(std::vector<std::wstring>& v, int listId) {
        std::wstring e = selected(listId);
        if (e.empty()) return;
        v.erase(std::remove(v.begin(), v.end(), e), v.end());
        apply();
        showLists();
    }
    void setVolFromX(int x) {
        float f = (float)(x - rSlider.left - 8) / (float)(rSlider.right - rSlider.left - 16);
        f = std::max(0.f, std::min(1.f, f));
        st.volume = (int)std::lround(f * 200.f);
        if (buf.sh && buf.writable) buf.sh->volume = st.volume / 100.f;
        if (buf.sh && buf.writable) buf.sh->voiceAgc = st.voiceAgc ? 1 : 0;
        RECT r = {rSlider.left - 4, rSlider.top, rVolVal.right, rSlider.bottom};
        InvalidateRect(wnd, &r, FALSE);
    }

    void tick() {
        // settings changed elsewhere (tray icon)?
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (!dragging && GetFileAttributesExW(kIni, GetFileExInfoStandard, &fa) &&
            CompareFileTime(&fa.ftLastWriteTime, &iniTime) != 0) {
            iniTime = fa.ftLastWriteTime;
            st = loadSettings();
            showLists();
            InvalidateRect(wnd, nullptr, FALSE);
        }
        if (!buf.sh) buf.open(false, true);
        bool helper = buf.sh && alive(&buf.sh->helperTick);
        float pk = helper ? (float)buf.sh->peak : 0.f;
        std::wstring cap;
        if (helper) {
            wchar_t c[200] = L"";
            MultiByteToWideChar(CP_UTF8, 0, (const char*)buf.sh->capturing, -1, c, 200);
            cap = c[0] ? std::wstring(L"Capturing ") + c : L"Waiting for an app to capture";
        } else {
            cap = L"Starting capture helper...";
            DWORD now = GetTickCount();
            if (now - lastHelperTry > 5000) { lastHelperTry = now; ensureHelper(); }
        }
        bool mic = buf.sh && alive(&buf.sh->readerTick);
        bool capNow = helper && cap.rfind(L"Capturing", 0) == 0;
        if (std::fabs(pk - peak) > 0.002f) {
            peak = pk;
            RECT r = rMeter;
            InflateRect(&r, 2, 4);
            InvalidateRect(wnd, &r, FALSE);
        }
        LONG dsNow = buf.sh ? buf.sh->dState : 0;
        if (dsNow != discState) { discState = dsNow; InvalidateRect(wnd, &rDiscStatus, FALSE); }
        if (cap != capText || mic != micOk || capNow != capOk) {
            capText = cap; micOk = mic; capOk = capNow;
            InvalidateRect(wnd, &rStatus, FALSE);
        }
    }

    void paint(HDC hdc) {
        RECT cr;
        GetClientRect(wnd, &cr);
        HDC mem = CreateCompatibleDC(hdc);
        HBITMAP bmp = CreateCompatibleBitmap(hdc, cr.right, cr.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        {
            Gdiplus::Graphics g(mem);
            ui::setup(g);
            Gdiplus::SolidBrush bg(ui::col(ui::BG));
            g.FillRectangle(&bg, 0, 0, cr.right, cr.bottom);

            // title
            ui::text(g, L"MicMix", rTitle, fTitle, ui::TEXT);
            ui::text(g, L"Auto-levelled, ducks when you talk", rTitle, fSmall, ui::SUB, Gdiplus::StringAlignmentFar);

            // big ON/OFF switch
            ui::fillRound(g, rToggle, 14, st.enabled ? ui::ON : ui::CARD);
            RECT knobTrack = {rToggle.right - 82, rToggle.top + 15, rToggle.right - 22, rToggle.bottom - 15};
            ui::fillRound(g, knobTrack, 12, st.enabled ? RGB(24, 140, 76) : ui::CARD2);
            float ky = (knobTrack.top + knobTrack.bottom) / 2.f;
            float kx = st.enabled ? knobTrack.right - 12.f : knobTrack.left + 12.f;
            ui::fillCircle(g, kx, ky, 9.f, st.enabled ? RGB(255, 255, 255) : RGB(170, 170, 170));
            RECT tr = {rToggle.left + 22, rToggle.top, knobTrack.left - 10, rToggle.bottom};
            ui::text(g, st.enabled ? L"Music to mic is ON" : L"Music to mic is OFF", tr, fBig,
                     st.enabled ? ui::DARK : ui::TEXT);

            // volume slider
            ui::text(g, L"Volume", rVolLbl, fNorm, ui::SUB);
            float sx0 = rSlider.left + 8.f, sx1 = rSlider.right - 8.f, sy = (rSlider.top + rSlider.bottom) / 2.f;
            float sf = st.volume / 200.f;
            float sx = sx0 + (sx1 - sx0) * sf;
            RECT track = {(LONG)sx0, (LONG)(sy - 2), (LONG)sx1, (LONG)(sy + 2)};
            ui::fillRound(g, track, 2, ui::CARD2);
            RECT fillr = {(LONG)sx0, (LONG)(sy - 2), (LONG)sx, (LONG)(sy + 2)};
            if (sx > sx0 + 1) ui::fillRound(g, fillr, 2, ui::ACC);
            ui::fillCircle(g, sx, sy, 8.f, RGB(255, 255, 255));
            ui::fillCircle(g, sx, sy, 4.f, ui::ACC);
            wchar_t vb[16];
            swprintf(vb, 16, L"%d %%", st.volume);
            ui::text(g, vb, rVolVal, fNorm, ui::TEXT, Gdiplus::StringAlignmentFar);

            // level meter
            ui::text(g, L"Level", rLvlLbl, fNorm, ui::SUB);
            ui::fillRound(g, rMeter, 4, ui::CARD2);
            float lv = std::sqrt(std::min(peak, 1.f));
            if (lv > 0.01f) {
                RECT lr = rMeter;
                lr.right = lr.left + (LONG)((rMeter.right - rMeter.left) * lv);
                ui::fillRound(g, lr, 4, lv > 0.9f ? ui::WARN : (st.enabled ? ui::ON : ui::SUB));
            }

            // mode selector
            ui::fillRound(g, rSeg, 10, ui::CARD);
            RECT a = segHalf(st.whitelistMode);
            ui::fillRound(g, a, 8, ui::ACC);
            ui::text(g, L"Whitelist", segHalf(true), fNorm, st.whitelistMode ? RGB(255, 255, 255) : ui::SUB, Gdiplus::StringAlignmentCenter);
            ui::text(g, L"Blacklist", segHalf(false), fNorm, !st.whitelistMode ? RGB(255, 255, 255) : ui::SUB, Gdiplus::StringAlignmentCenter);
            ui::text(g, st.whitelistMode ? L"Only the apps in the whitelist are sent to your mic."
                                          : L"Every app playing sound is sent to your mic, except the blacklist.",
                     rHint, fSmall, ui::SUB, Gdiplus::StringAlignmentCenter);

            // columns
            RECT l1 = {x1, yLbl, x1 + colW - 28, yLbl + 18}, l2 = {x2, yLbl, x2 + colW, yLbl + 18}, l3 = {x3, yLbl, x3 + colW, yLbl + 18};
            ui::text(g, L"Apps playing sound", l1, fSmall, ui::SUB);
            ui::text(g, L"Whitelist", l2, fSmall, st.whitelistMode ? ui::TEXT : ui::SUB);
            ui::text(g, L"Blacklist", l3, fSmall, !st.whitelistMode ? ui::TEXT : ui::SUB);
            for (int x : {x1, x2, x3}) {
                RECT c = {x, yList, x + colW, yList + hList};
                ui::fillRound(g, c, 8, ui::CARD);
            }

            // voice auto-gain
            ui::text(g, L"Voice auto-gain (like Discord's, music untouched)", rAgcRow, fNorm, ui::TEXT);
            ui::fillRound(g, rAgcSwitch, 10, st.voiceAgc ? ui::ON : ui::CARD2);
            ui::fillCircle(g, st.voiceAgc ? rAgcSwitch.right - 10.f : rAgcSwitch.left + 10.f,
                           (rAgcSwitch.top + rAgcSwitch.bottom) / 2.f, 7.f, RGB(255, 255, 255));

            // Discord auto open-mic
            ui::text(g, L"Discord: open the mic automatically while music plays", rDiscRow, fNorm, ui::TEXT);
            ui::fillRound(g, rDiscSwitch, 10, discAuto ? ui::ON : ui::CARD2);
            ui::fillCircle(g, discAuto ? rDiscSwitch.right - 10.f : rDiscSwitch.left + 10.f,
                           (rDiscSwitch.top + rDiscSwitch.bottom) / 2.f, 7.f, RGB(255, 255, 255));
            ui::text(g, L"Discord app Client ID", rDidLbl, fSmall, ui::SUB);
            ui::text(g, L"Client Secret", rDsecLbl, fSmall, ui::SUB);
            ui::fillRound(g, rDidBox, 6, ui::CARD);
            ui::fillRound(g, rDsecBox, 6, ui::CARD);

            // status line
            float cy = (rStatus.top + rStatus.bottom) / 2.f;
            ui::fillCircle(g, rStatus.left + 5.f, cy, 4.f, capOk ? ui::ON : ui::WARN);
            RECT s1 = {rStatus.left + 14, rStatus.top, rStatus.left + 290, rStatus.bottom};
            ui::text(g, capText, s1, fSmall, ui::TEXT);
            ui::fillCircle(g, rStatus.left + 300.f, cy, 4.f, micOk ? ui::ON : ui::CARD2);
            RECT s2 = {rStatus.left + 309, rStatus.top, rStatus.right, rStatus.bottom};
            ui::text(g, micOk ? L"Mic in use" : L"Mic not in use", s2, fSmall, micOk ? ui::TEXT : ui::SUB);
            const wchar_t* ds = L"Discord: ready \u00B7 use the Custom or Studio profile, not Voice Isolation";
            COLORREF dc = ui::CARD2;
            switch (discState) {
            case 1: ds = L"Discord: enter your app Client ID and Secret"; dc = ui::WARN; break;
            case 2: ds = L"Discord: not running"; dc = ui::WARN; break;
            case 3: ds = L"Discord: click \"Authorize\" in the Discord window"; dc = ui::WARN; break;
            case 4: ds = L"Discord: mic open (music playing)"; dc = ui::ON; break;
            case 5: ds = L"Discord: connection refused (see diag.log)"; dc = ui::WARN; break;
            case 6: ds = L"Discord: Voice Isolation blocks it \u00B7 switch to Custom"; dc = ui::WARN; break;
            case 7: ds = L"Discord: Studio profile, music already goes through"; dc = ui::ON; break;
            }
            if (!discAuto) { ds = L"Discord: automatic open-mic is off"; dc = ui::CARD2; }
            float dy = (rDiscStatus.top + rDiscStatus.bottom) / 2.f;
            ui::fillCircle(g, rDiscStatus.left + 5.f, dy, 4.f, dc);
            RECT s3 = {rDiscStatus.left + 14, rDiscStatus.top, rDiscStatus.right, rDiscStatus.bottom};
            ui::text(g, ds, s3, fSmall, ui::TEXT);
        }
        BitBlt(hdc, 0, 0, cr.right, cr.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
    }

    void drawItem(DRAWITEMSTRUCT* d) {
        RECT r = d->rcItem;
        int w = r.right - r.left, h = r.bottom - r.top;
        if (w <= 0 || h <= 0) return;
        HDC mem = CreateCompatibleDC(d->hDC);
        HBITMAP bmp = CreateCompatibleBitmap(d->hDC, w, h);
        HGDIOBJ old = SelectObject(mem, bmp);
        {
            Gdiplus::Graphics g(mem);
            ui::setup(g);
            RECT b = {0, 0, w, h};
            if (d->CtlType == ODT_LISTBOX) {
                Gdiplus::SolidBrush bg(ui::col(ui::CARD));
                g.FillRectangle(&bg, 0, 0, w, h);
                if (d->itemID != (UINT)-1) {
                    bool sel = (d->itemState & ODS_SELECTED) != 0;
                    if (sel) { RECT s = {1, 1, w - 1, h - 1}; ui::fillRound(g, s, 5, ui::ACC); }
                    wchar_t t[MAX_PATH] = L"";
                    if (SendMessageW(d->hwndItem, LB_GETTEXTLEN, d->itemID, 0) < MAX_PATH)
                        SendMessageW(d->hwndItem, LB_GETTEXT, d->itemID, (LPARAM)t);
                    RECT tr = {8, 0, w - 4, h};
                    ui::text(g, t, tr, fNorm, sel ? RGB(255, 255, 255) : ui::TEXT);
                }
            } else if (d->CtlType == ODT_BUTTON) {
                Gdiplus::SolidBrush bg(ui::col(ui::BG));
                g.FillRectangle(&bg, 0, 0, w, h);
                bool pressed = (d->itemState & ODS_SELECTED) != 0;
                bool icon = d->CtlID == IDC_REFRESH;
                if (!icon || pressed) ui::fillRound(g, b, 7, pressed ? ui::ACC : ui::CARD2);
                wchar_t t[64] = L"";
                GetWindowTextW(d->hwndItem, t, 64);
                if (icon) {
                    Gdiplus::Font f(L"Segoe MDL2 Assets", 9.f, Gdiplus::FontStyleRegular, Gdiplus::UnitPoint);
                    ui::text(g, t, b, &f, ui::SUB, Gdiplus::StringAlignmentCenter);
                } else {
                    ui::text(g, t, b, fNorm, ui::TEXT, Gdiplus::StringAlignmentCenter);
                }
            }
        }
        BitBlt(d->hDC, r.left, r.top, w, h, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
    }

    bool hit(const RECT& r, POINT p) { return PtInRect(&r, p) != 0; }
    void mouseDown(POINT p) {
        RECT sl = rSlider;
        InflateRect(&sl, 6, 6);
        if (hit(rToggle, p)) { st.enabled = !st.enabled; apply(); }
        else if (hit(sl, p)) { dragging = true; SetCapture(wnd); setVolFromX(p.x); }
        else if (hit(segHalf(true), p)) { if (!st.whitelistMode) { st.whitelistMode = true; apply(); } }
        else if (hit(segHalf(false), p)) { if (st.whitelistMode) { st.whitelistMode = false; apply(); } }
        else if (hit(rAgcRow, p)) { st.voiceAgc = !st.voiceAgc; apply(); }
        else if (hit(rDiscRow, p)) {
            discAuto = !discAuto;
            regSet(L"DiscordAuto", discAuto ? L"1" : L"0");
            InvalidateRect(wnd, nullptr, FALSE);
        }
    }
    bool clickable(POINT p) {
        RECT sl = rSlider;
        InflateRect(&sl, 6, 6);
        return hit(rToggle, p) || hit(sl, p) || hit(rSeg, p) || hit(rDiscRow, p) || hit(rAgcRow, p);
    }
    void command(int id) {
        switch (id) {
        case IDC_REFRESH: refreshApps(); break;
        case IDC_ADDW: addTo(st.white, st.black); break;
        case IDC_ADDB: addTo(st.black, st.white); break;
        case IDC_REMW: removeFrom(st.white, IDC_WHITE); break;
        case IDC_REMB: removeFrom(st.black, IDC_BLACK); break;
        }
    }
};

static LRESULT CALLBACK PanelProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Panel* p = (Panel*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)lp)->lpCreateParams);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (p) p->paint(hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MEASUREITEM:
        ((MEASUREITEMSTRUCT*)lp)->itemHeight = 24;
        return TRUE;
    case WM_DRAWITEM:
        if (p) p->drawItem((DRAWITEMSTRUCT*)lp);
        return TRUE;
    case WM_CTLCOLORLISTBOX:
        if (p) { SetBkColor((HDC)wp, ui::CARD); SetTextColor((HDC)wp, ui::TEXT); return (LRESULT)p->cardBrush; }
        break;
    case WM_COMMAND:
        if (p && HIWORD(wp) == BN_CLICKED) p->command(LOWORD(wp));
        if (p && HIWORD(wp) == EN_CHANGE && (LOWORD(wp) == IDC_DID || LOWORD(wp) == IDC_DSECRET)) {
            wchar_t b[512] = L"";
            GetWindowTextW((HWND)lp, b, 512);
            std::wstring v = b;
            while (!v.empty() && iswspace(v.back())) v.pop_back();
            while (!v.empty() && iswspace(v.front())) v.erase(v.begin());
            if (LOWORD(wp) == IDC_DID) {
                if (v != regGet(L"DiscordClientId")) { regSet(L"DiscordAccessToken", L""); regSet(L"DiscordRefreshToken", L""); }
                regSet(L"DiscordClientId", v);
            } else {
                regSet(L"DiscordClientSecret", v);
            }
        }
        return 0;
    case WM_CTLCOLOREDIT:
        if (p) { SetBkColor((HDC)wp, ui::CARD); SetTextColor((HDC)wp, ui::TEXT); return (LRESULT)p->cardBrush; }
        break;
    case WM_LBUTTONDOWN:
        if (p) p->mouseDown({(short)LOWORD(lp), (short)HIWORD(lp)});
        return 0;
    case WM_MOUSEMOVE:
        if (p && p->dragging) p->setVolFromX((short)LOWORD(lp));
        return 0;
    case WM_LBUTTONUP:
        if (p && p->dragging) { p->dragging = false; ReleaseCapture(); p->apply(); }
        return 0;
    case WM_SETCURSOR:
        if (p && LOWORD(lp) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            SetCursor(LoadCursorW(nullptr, p->clickable(pt) ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    case WM_TIMER:
        if (p) p->tick();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static Panel* openPanel(HWND parent) {
    static bool registered = false;
    if (!registered) {
        INITCOMMONCONTROLSEX ic = {sizeof(ic), ICC_STANDARD_CLASSES};
        InitCommonControlsEx(&ic);
        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = PanelProc;
        wc.hInstance = g_inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"MicMixApoPanel2";
        RegisterClassExW(&wc);
        registered = true;
    }
    Panel* p = new Panel();
    p->st = loadSettings();
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(kIni, GetFileExInfoStandard, &fa)) p->iniTime = fa.ftLastWriteTime;
    p->wnd = CreateWindowExW(WS_EX_CONTROLPARENT, L"MicMixApoPanel2", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                             0, 0, PANEL_W, PANEL_H, parent, nullptr, g_inst, p);
    if (!p->wnd) { delete p; return nullptr; }
    p->build();
    p->showLists();
    p->refreshApps();
    ensureHelper();
    p->tick();
    SetTimer(p->wnd, 1, 50, nullptr);
    return p;
}
static void closePanel(Panel*& p) {
    if (!p) return;
    KillTimer(p->wnd, 1);
    DestroyWindow(p->wnd);
    p->destroyRes();
    delete p;
    p = nullptr;
}

// =============================================================== VST2 plugin (minimal ABI)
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
static ERect g_rect = {0, 0, (int16_t)PANEL_H, (int16_t)PANEL_W};
static const int32_t kVstMagic = ('V' << 24) | ('s' << 16) | ('t' << 8) | 'P';

struct Plugin {
    AEffect fx;
    double sr = 48000.0;
    SharedFile buf;
    double readPos = 0.0, ratio = 1.0, availAvg = 0.0;
    float gain = 0.f, last = 0.f;
    bool synced = false, primed = false;
    int64_t retry = 0;
    Panel* panel = nullptr;
    // smart gate: open on voice or on music, closed = true digital silence
    float voiceEnv = 0.f, musicEnv = 0.f, gate = 0.f, duck = 1.f;
    int64_t hold = 0, duckHold = 0;

    // ---- voice auto-gain (modelled on WebRTC AGC2 "adaptive digital"):
    // 10 ms frames, speech-only level estimate, target -18 dBFS, gain -10..+30 dB moving at most
    // 3 dB/s up (only while you speak) and 6 dB/s down, background noise never pushed above -50 dBFS,
    // then a -1 dBFS peak limiter. Applied to the voice before the music is added.
    struct Agc {
        double acc = 0.0; int cnt = 0, frame = 480, ramp = 0;
        float gDb = 0.f, gLin = 1.f, gStep = 0.f, noiseDb = -70.f, speechDb = -30.f, lim = 1.f, limRel = 0.f;
        bool init = false;
        void setup(double sr, float startDb) {
            frame = (int)(sr * 0.01); limRel = (float)(1.0 - std::exp(-1.0 / (0.08 * sr)));
            if (startDb > -10.f && startDb < 30.f) { gDb = startDb; gLin = std::pow(10.f, gDb / 20.f); }
            init = true;
        }
        inline float run(float x) {
            acc += (double)x * x;
            if (++cnt >= frame) {
                float lv = (float)(10.0 * std::log10(acc / cnt + 1e-12));
                acc = 0.0; cnt = 0;
                if (lv < noiseDb) noiseDb += (lv - noiseDb) * 0.5f; else noiseDb += 0.01f;   // floor: fast down, 1 dB/s up
                noiseDb = std::max(-100.f, noiseDb);
                bool speech = lv > noiseDb + 10.f && lv > -60.f;
                if (speech) speechDb += (lv - speechDb) * (lv > speechDb ? 0.05f : 0.02f);
                float want = std::max(-10.f, std::min(30.f, -18.f - speechDb));
                if (want > 0.f) want = std::min(want, std::max(0.f, -50.f - noiseDb));
                if (want > gDb) { if (speech) gDb = std::min(want, gDb + 0.03f); }
                else gDb = std::max(want, gDb - 0.06f);
                gStep = (std::pow(10.f, gDb / 20.f) - gLin) / frame; ramp = frame;
            }
            if (ramp > 0) { gLin += gStep; ramp--; }
            float y = x * gLin, a = std::fabs(y);
            float need = a > 0.891f ? 0.891f / a : 1.f;                // -1 dBFS ceiling
            if (need < lim) lim = need; else lim += (1.f - lim) * limRel;
            return y * lim;
        }
    } agc;

    void process(float** in, float** out, int32_t n) {
        if (in[0] != out[0]) memcpy(out[0], in[0], sizeof(float) * n);
        if (!g_inAudioEngine) return; // the Editor's preview never mixes music

        if (!buf.sh) {
            retry -= n;
            if (retry <= 0) {
                retry = (int64_t)sr;
                if (buf.open(false, true)) synced = false;
            }
        }
        MMShared* sh = buf.sh;
        if (sh && sh->magic != MM_MAGIC2) { buf.close(); sh = nullptr; }
        if (!sh) return; // helper never started: leave the mic untouched

        if (buf.writable) InterlockedExchange64(&sh->readerTick, (LONG64)GetTickCount64());
        InterlockedIncrement(&sh->pCalls);

        const bool on = alive(&sh->helperTick) && sh->enabled;
        const uint32_t cap = sh->capFrames;
        const double src = sh->sampleRate ? (double)sh->sampleRate : 48000.0;
        const double target = src * 0.025;                     // 25 ms cushion
        const LONG64 w = InterlockedCompareExchange64(&sh->writePos, 0, 0);

        if (on) {
            double avail = (double)w - readPos;
            InterlockedIncrement(&sh->pEnabledCalls);
            sh->pBlock = n;
            sh->pSr = (float)sr;
            if (!synced || avail < 0 || avail > src * 0.4 || avail > cap / 2) {
                if (synced) InterlockedIncrement(&sh->pResyncs);
                readPos = std::max(0.0, (double)w - target);
                avail = (double)w - readPos;
                availAvg = avail;
                synced = true;
                primed = true;
                ratio = src / sr;
            }
            double blk = (double)n / sr;
            availAvg += (avail - availAvg) * std::min(1.0, blk / 0.5);
            double err = (availAvg - target) / target;
            double want = (src / sr) * (1.0 + std::max(-0.002, std::min(0.002, err * 0.0015)));
            ratio += (want - ratio) * std::min(1.0, blk / 1.0);
            if (!primed && avail >= target * 0.75) primed = true;
            sh->pAvailMs = (float)(availAvg * 1000.0 / src);
            float am = (float)(avail * 1000.0 / src);
            if (am < sh->pAvailMinMs) sh->pAvailMinMs = am;
            sh->pRatio = (float)ratio;
        } else {
            synced = false;
        }

        const float vol = sh->volume;
        const float* d = sh->data;
        const float gIn = (float)(1.0 - std::exp(-1.0 / (0.005 * sr)));   // music fade in 5 ms
        const float gOut = (float)std::exp(-1.0 / (0.002 * sr));          // music fade out 2 ms
        const float envRel = (float)std::exp(-1.0 / (0.03 * sr));         // level follower 30 ms
        const float gAtk = (float)(1.0 - std::exp(-1.0 / (0.002 * sr)));  // gate opens in 2 ms
        const float gRel = (float)(1.0 - std::exp(-1.0 / (0.06 * sr)));   // gate closes in 60 ms
        const int64_t holdLen = (int64_t)(0.4 * sr);                      // stays open 400 ms after the last sound
        const float voiceThr = 0.0018f;                                   // -55 dBFS
        const float musicThr = 0.0003f;                                   // -70 dBFS
        const float duckThr = 0.008f;                                     // voice above -42 dBFS ducks the music
        const float duckDepth = 0.4f;                                     // -8 dB
        const int64_t duckHoldLen = (int64_t)(0.3 * sr);
        const float dAtk = (float)(1.0 - std::exp(-1.0 / (0.04 * sr)));  // duck in 40 ms
        const float dRel = (float)(1.0 - std::exp(-1.0 / (0.6 * sr)));   // recover in 600 ms

        const bool agcOn = sh->voiceAgc != 0;
        if (agcOn && !agc.init) agc.setup(sr, sh->pAgcDb);
        float* o = out[0];
        for (int32_t i = 0; i < n; i++) {
            if (agcOn) o[i] = agc.run(o[i]);
            float music = 0.f;
            if (on) {
                int64_t k = (int64_t)readPos;
                bool ok = primed && k >= SincTable::HALF && k + SincTable::HALF < w &&
                          k - SincTable::HALF > w - (int64_t)cap + 64;
                if (ok) {
                    float t = (float)(readPos - (double)k);
                    float m = sincAt([&](int j) { size_t q = (size_t)((k + j) % cap) * 2; return 0.5f * (d[q] + d[q + 1]); }, t);
                    last = m * vol;
                    readPos += ratio;
                    gain += (1.f - gain) * gIn;
                } else {
                    if (primed) InterlockedIncrement(&sh->pUnderruns);
                    primed = false;
                    gain *= gOut;
                }
            } else {
                gain *= gOut;
            }
            float voice = o[i];
            voiceEnv = std::max(std::fabs(voice), voiceEnv * envRel);
            // ducking: music dips 8 dB while you talk, comes back smoothly (only the music is affected)
            if (voiceEnv > duckThr) duckHold = duckHoldLen;
            else if (duckHold > 0) duckHold--;
            float dt = duckHold > 0 ? duckDepth : 1.f;
            duck += (dt - duck) * (dt < duck ? dAtk : dRel);
            if (gain < 1e-6f) gain = 0.f; // fully faded: exact zero, no denormals
            music = last * gain * duck;

            // the voice is never altered: without music the mic is bit-exact,
            // with music it is a plain sum, limited only if the sum itself would clip
            if (music != 0.f) {
                float y = voice + music;
                o[i] = std::fabs(y) > 0.85f ? softClip(y) : y;
            }
        }
        if (buf.writable) {
            sh->pAgcDb = agcOn ? agc.gDb : 0.f;
            sh->pSpeechDb = agc.speechDb;
            sh->pNoiseDb = agc.noiseDb;
        }
    }
};

static intptr_t dispatcher(AEffect* e, int32_t op, int32_t, intptr_t, void* ptr, float opt) {
    Plugin* p = (Plugin*)e->object;
    switch (op) {
    case effClose:
        closePanel(p->panel);
        delete p;
        return 1;
    case effSetSampleRate:
        if (opt > 0) p->sr = opt;
        p->agc.init = false;
        p->synced = false;
        return 0;
    case effMainsChanged:
        p->synced = false;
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
        if (ptr) strcpy((char*)ptr, "MicMix APO");
        return 1;
    case effGetVendorString:
        if (ptr) strcpy((char*)ptr, "MicMix");
        return 1;
    case effGetVendorVersion:
        return 2000;
    case effGetVstVersion:
        return 2400;
    case effGetPlugCategory:
        return 1;
    default:
        return 0;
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
    fx.flags = (1 << 4) | (1 << 0); // can replacing, has editor
    fx.ioRatio = 1.f;
    fx.object = p;
    fx.uniqueID = ('M' << 24) | ('M' << 16) | ('x' << 8) | '2';
    fx.version = 2000;
    fx.processReplacing = processReplacing;
    return &fx;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_inst = h;
        wchar_t exe[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        g_inAudioEngine = lower(exe).find(L"audiodg.exe") != std::wstring::npos;
    }
    return TRUE;
}
