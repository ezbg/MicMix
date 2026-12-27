// MicMix APO 2 : VST2 plugin (64-bit) for Equalizer APO.
// Load it on your microphone. It adds the sound of chosen apps (whitelist) or of every app
// except some (blacklist) to the mic. Everything is set in the plugin panel.
//
// How it works:
//  - Inside the Windows audio engine (audiodg.exe), the plugin mixes music into the mic.
//  - A hidden helper (rundll32 + this same DLL) captures the apps with per-process loopback
//    and hands the audio over through C:\ProgramData\MicMix\micmix3.buf (shared memory).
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
#include <map>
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
#include <xmmintrin.h>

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
    uint32_t pad0;                                   // 52
    char capturing[196];                             // 56
    uint32_t pad1;                                   // 252
    // ---- diagnostics (256..511)
    volatile LONG hLoops, hMaxGapUs, hSrcCount, hUnderruns, hCatchups, hPackets;   // helper
    volatile float hFillMs, hFillMinMs;
    volatile LONG pCalls, pBlock, pUnderruns, pResyncs, pEnabledCalls;            // plugin (audio engine)
    volatile float pAvailMs, pAvailMinMs, pRatio, pSr;
    volatile LONG dState;                                                          // Discord auto open-mic state
    volatile float hAgeMs, hMarginMs, pMarginMs;                                   // capture age, adaptive reserves
    volatile LONG hJumps, pJumps;                                                  // times a late buffer was skipped forward
    uint8_t diagPad[256 - 23 * 4];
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

// Plain atomic load. InterlockedCompareExchange64(p, 0, 0) always writes, which crashed the host
// (audio engine or Editor) when the buffer could only be opened read-only.
static LONG64 load64(const volatile LONG64* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static bool alive(const volatile LONG64* tick) {
    LONG64 t = load64(tick);
    return t && GetTickCount64() - (uint64_t)t < 1500;
}

// =============================================================== settings (ini in ProgramData)
struct Settings {
    bool enabled = false;
    int volume = 100;
    bool whitelistMode = true;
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
    s.volume = std::max(0, std::min(200, _wtoi(iniGet(L"level", L"100").c_str()))); // same range as the slider
    s.whitelistMode = iniGet(L"mode", L"whitelist") != L"blacklist";
    s.white = splitList(iniGet(L"whitelist", L"brave.exe"));
    s.black = splitList(iniGet(L"blacklist", L"discord.exe"));
    return s;
}
static void saveSettings(const Settings& s) {
    WritePrivateProfileStringW(L"MicMix", L"enabled", s.enabled ? L"1" : L"0", kIni);
    WritePrivateProfileStringW(L"MicMix", L"level", std::to_wstring(s.volume).c_str(), kIni);
    WritePrivateProfileStringW(L"MicMix", L"mode", s.whitelistMode ? L"whitelist" : L"blacklist", kIni);
    WritePrivateProfileStringW(L"MicMix", L"whitelist", joinList(s.white).c_str(), kIni);
    WritePrivateProfileStringW(L"MicMix", L"blacklist", joinList(s.black).c_str(), kIni);
}

// =============================================================== processes and audio sessions
struct ProcInfo { DWORD pid, parent; std::wstring exe; uint64_t start = 0; };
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
    for (auto& p : v) { // start times tell a real parent from a recycled process id
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
        FILETIME c, x, k, u;
        if (h && GetProcessTimes(h, &c, &x, &k, &u)) p.start = ((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime;
        if (h) CloseHandle(h);
    }
    return v;
}
// ---- which processes to capture (pure logic, tested in tests/test_dsp.cpp)
// Windows captures a process with everything it launched. Capturing steam.exe as a whole also takes the game it started:
// heard twice if the game is captured too, and heard at all if it is blacklisted. So an app is captured from its top
// process only when nothing unwanted runs below it, else from the very process that plays sound.
static bool isHelperExe(const std::wstring& e) { // never play sound, never a reason to split an app
    return e == L"conhost.exe" || e == L"werfault.exe" || e.find(L"crashpad") != std::wstring::npos;
}
static bool isSystemExe(const std::wstring& e) { // svchost.exe plays "Listen to this device": your own mic, late
    return e == L"audiodg.exe" || e == L"rundll32.exe" || e == L"svchost.exe";
}
static bool isDiscord(const std::wstring& e) { return e.rfind(L"discord", 0) == 0; }
static bool wanted(const Settings& s, const std::wstring& e) {
    if (isDiscord(e) || isSystemExe(e)) return false;
    const auto& l = s.whitelistMode ? s.white : s.black;
    return (std::find(l.begin(), l.end(), e) != l.end()) == s.whitelistMode;
}
class ProcTree {
public:
    ProcTree(const std::vector<ProcInfo>& ps, const Settings& s) : s_(s) {
        for (auto& p : ps) by_[p.pid] = &p;
        for (auto& p : ps)
            if (!wanted(s, p.exe) && !isHelperExe(p.exe)) // marks every ancestor of an unwanted process
                for (const ProcInfo* q = parent(&p); q && dirty_.insert(q->pid).second; q = parent(q)) {}
    }
    const ProcInfo* find(DWORD pid) const { auto i = by_.find(pid); return i == by_.end() ? nullptr : i->second; }
    const ProcInfo* parent(const ProcInfo* p) const {
        const ProcInfo* q = p->parent && p->parent != p->pid ? find(p->parent) : nullptr;
        return q && q->start && p->start && q->start > p->start ? nullptr : q;
    }
    bool clean(DWORD pid) const { return !dirty_.count(pid); }
    DWORD top(DWORD pid) const { // highest process of the same app that is safe to capture as a whole
        const ProcInfo* p = find(pid);
        size_t guard = by_.size();
        for (const ProcInfo* q; guard-- && (q = parent(p)) && q->exe == p->exe && clean(q->pid); ) p = q;
        return p->pid;
    }
    bool insideAny(DWORD pid, const std::set<DWORD>& set) const {
        size_t guard = by_.size();
        for (const ProcInfo* q = parent(find(pid)); q && guard--; q = parent(q)) if (set.count(q->pid)) return true;
        return false;
    }
private:
    const Settings& s_;
    std::map<DWORD, const ProcInfo*> by_;
    std::set<DWORD> dirty_;
};
// playing = processes with an audio session, current = what is being captured now
static std::set<DWORD> captureTargets(const std::vector<ProcInfo>& ps, const Settings& s,
                                      const std::set<DWORD>& playing, const std::set<DWORD>& current) {
    ProcTree tree(ps, s);
    std::set<DWORD> pick, out;
    auto ok = [&](DWORD pid) { const ProcInfo* p = tree.find(pid); return p && wanted(s, p->exe); };
    std::set<DWORD> forbidden; // a capture there would bring in the sound of a blacklisted app, or the voices of Discord
    for (DWORD pid : playing)
        if (tree.find(pid) && !ok(pid))
            for (const ProcInfo* q = tree.parent(tree.find(pid)); q && forbidden.insert(q->pid).second; q = tree.parent(q)) {}
    for (DWORD pid : playing) if (ok(pid) && !forbidden.count(pid)) pick.insert(tree.top(pid));
    // an app that paused keeps its capture: when it plays again nothing is lost
    for (DWORD pid : current) if (ok(pid) && tree.clean(pid)) pick.insert(tree.top(pid));
    // whitelisted apps are captured before their first sound
    if (s.whitelistMode)
        for (auto& p : ps)
            if (ok(p.pid) && tree.clean(p.pid) && !isHelperExe(p.exe)) {
                const ProcInfo* q = tree.parent(&p);
                if (!q || q->exe != p.exe) pick.insert(p.pid);
            }
    for (DWORD pid : pick) if (!tree.insideAny(pid, pick)) out.insert(pid);
    return out;
}
static bool processAlive(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED; // runs as administrator: alive, just not ours to open
    bool a = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return a;
}
// processes that have an audio session on any output device
static std::set<DWORD> audioPids() {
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
    return pids;
}
static std::vector<std::wstring> audioApps() {
    const std::set<DWORD> pids = audioPids();
    std::set<std::wstring> names;
    for (auto& p : snapshot())
        if (pids.count(p.pid) && !isSystemExe(p.exe)) names.insert(p.exe);
    return std::vector<std::wstring>(names.begin(), names.end());
}

// Wakes the helper the moment an app opens an audio session, instead of finding out at the next scan.
static HANDLE g_wake = nullptr;
class SessionWatch : public IAudioSessionNotification {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid != __uuidof(IUnknown) && riid != __uuidof(IAudioSessionNotification)) { *ppv = nullptr; return E_NOINTERFACE; }
        *ppv = static_cast<IAudioSessionNotification*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override { ULONG r = InterlockedDecrement(&ref_); if (!r) delete this; return r; }
    STDMETHODIMP OnSessionCreated(IAudioSessionControl*) override { SetEvent(g_wake); return S_OK; }
    // called at each scan: registers on the outputs that appeared, forgets the ones that left
    void refresh() {
        IMMDeviceEnumerator* en = nullptr;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en))) return;
        IMMDeviceCollection* col = nullptr;
        std::set<std::wstring> seen;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
            UINT n = 0;
            col->GetCount(&n);
            for (UINT i = 0; i < n; i++) {
                IMMDevice* d = nullptr;
                if (FAILED(col->Item(i, &d))) continue;
                LPWSTR id = nullptr;
                if (SUCCEEDED(d->GetId(&id)) && id) {
                    seen.insert(id);
                    if (!on_.count(id)) {
                        IAudioSessionManager2* m = nullptr;
                        if (SUCCEEDED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&m))) {
                            IAudioSessionEnumerator* se = nullptr; // Windows sends nothing until the list was read once
                            if (SUCCEEDED(m->GetSessionEnumerator(&se))) { int c = 0; se->GetCount(&c); se->Release(); }
                            if (SUCCEEDED(m->RegisterSessionNotification(this))) on_[id] = m; else m->Release();
                        }
                    }
                    CoTaskMemFree(id);
                }
                d->Release();
            }
            col->Release();
            for (auto i = on_.begin(); i != on_.end();)
                if (seen.count(i->first)) ++i;
                else { drop(i->second); i = on_.erase(i); }
        }
        en->Release();
    }
    void stop() { for (auto& x : on_) drop(x.second); on_.clear(); }
private:
    LONG ref_ = 1;
    std::map<std::wstring, IAudioSessionManager2*> on_;
    void drop(IAudioSessionManager2* m) { m->UnregisterSessionNotification(this); m->Release(); }
};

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
    // a position just below the next sample rounds to t = 1.0f: p + 1 was then read past the end of the table
    int p = std::min((int)fp, SincTable::PHASES - 1);
    float a = fp - p;
    const float* h0 = T.h[p];
    const float* h1 = T.h[p + 1];
    float acc = 0.f;
    for (int j = 0; j < SincTable::TAPS; j++) acc += s(j - (SincTable::HALF - 1)) * (h0[j] + (h1[j] - h0[j]) * a);
    return acc;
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

// Keeps the smallest reserve that never runs dry. `spare` is what is left in the buffer after each read: its lowest
// value over half a second is held at `margin`, whatever the size and the timing of the blocks on both sides.
// The margin grows as soon as the PC gets less regular and shrinks again once a full minute proves it can.
class Cushion {
public:
    // 4 ms covers the worst helper pause seen in 23 minutes of real log (6 ms, of which 2.5 are its normal rhythm)
    static constexpr double kMin = SR * 0.004, kMax = SR * 0.020, kStep = SR * 0.001;
    double margin = kMin, trim = 0.0;
    double skip = 0.0;                                      // > 0: this many frames too late, jump instead of drifting
    void after(double spare, double seconds) {
        low_ = std::min(low_, spare);
        minuteLow_ = std::min(minuteLow_, spare);
        if (spare - margin > SR * 0.05) skip = spare - margin - SR * 0.01; // the PC froze: catch up now, not in minutes
        if ((window_ += seconds) >= 0.5) {
            if (low_ < kStep) margin = std::min(kMax, margin + kStep); // close call: more reserve before it is heard
            const double late = low_ - margin;
            if (late > SR * 0.010) { skip = late; trim = 0; }
            else trim = std::max(-0.002, std::min(0.002, late / (SR * 1.5))); // 0.2 % is about 3 cents: inaudible
            low_ = 1e9; window_ = 0;
        }
        if ((minute_ += seconds) >= 60) {
            if (minuteLow_ > 2 * kStep) margin = std::max(kMin, margin - kStep);
            minuteLow_ = 1e9; minute_ = 0;
        }
    }
    void restart() { low_ = minuteLow_ = 1e9; window_ = minute_ = 0; trim = skip = 0; }
    void ranDry() { margin = std::min(kMax, margin + 3 * kStep); }
private:
    double low_ = 1e9, minuteLow_ = 1e9, window_ = 0, minute_ = 0;
};

// Reads a stream that another clock is filling: sinc resampling, drift correction, no clicks on start, stop or
// holes, and the delay never piles up (after a hole it restarts from the newest sound; if late, it crossfades forward).
template <int CH>
class Reader {
public:
    Cushion cushion;
    double pos = 0.0;
    float gain = 0.f, last[CH] = {};
    long holes = 0, jumps = 0;
    void reset() { primed_ = false; fade_ = 0; dryFor_ = 1; holeAt_ = 0; }
    double oldest() const { return fade_ > 0 ? std::min(old_, pos) : pos; } // still needed from here (minus the filter)
    void shift(double frames) { pos = std::max(0.0, pos - frames); old_ = std::max(0.0, old_ - frames); holeAt_ = std::max<int64_t>(0, holeAt_ - (int64_t)frames); } // buffer moved
    // Frames [begin, end) are readable through at(frame, channel). Writes n frames through put(i, last, gain).
    // base = input frames per output frame, burst = the most the writer adds at once.
    template <class At, class Put>
    void read(int64_t begin, int64_t end, size_t n, double base, double burst, At at, Put put) {
        const double seconds = (double)n * base / SR;
        if (cushion.skip > 0 && primed_) {
            old_ = pos; fade_ = kFade; pos += cushion.skip; jumps++;
            cushion.restart();
        }
        if (!primed_) {
            dryFor_ += seconds;
            // after a hole, never play again what was already heard: wait for new sound
            const int64_t fresh = std::max(begin, holeAt_);
            const double need = (double)n * base + SincTable::HALF + 1 + cushion.margin + burst;
            if ((double)(end - fresh) >= need) {
                // a short hole is jitter: keep more reserve. A long one (frozen PC, stopped app) could not be covered anyway
                if (dryFor_ < 0.06) cushion.ranDry();
                pos = (double)end - need;
                primed_ = true;
                holeAt_ = 0;
                ratio_ = 1.0; fade_ = 0;
                cushion.restart();
            }
        }
        ratio_ += (1.0 + cushion.trim - ratio_) * std::min(1.0, seconds / 0.2);
        const double step = base * ratio_;
        const float in = (float)(1.0 - std::exp(-base / (0.005 * SR))), out = (float)std::exp(-base / (0.002 * SR));
        for (size_t i = 0; i < n; i++) {
            const int64_t k = (int64_t)pos;
            if (primed_ && k >= begin && k + SincTable::HALF < end) {
                sample(pos, begin, at, last);
                if (fade_ > 0) {
                    float prev[CH];
                    sample(old_, begin, at, prev);
                    const float a = (float)fade_-- / kFade;
                    for (int c = 0; c < CH; c++) last[c] += (prev[c] - last[c]) * a;
                    old_ += step;
                }
                pos += step;
                gain += (1.f - gain) * in;
            } else {
                if (primed_) { holes++; dryFor_ = 0; holeAt_ = k; }
                primed_ = false;
                gain *= out;
                if (gain < 1e-6f) gain = 0.f; // fully faded: exact zero, no denormals
            }
            put(i, last, gain);
        }
        if (primed_) cushion.after((double)end - pos - SincTable::HALF, seconds);
    }
private:
    static const int kFade = SR / 200; // 5 ms
    bool primed_ = false;
    int64_t holeAt_ = 0;
    double ratio_ = 1.0, old_ = 0.0, dryFor_ = 1.0;
    int fade_ = 0;
    template <class At>
    static void sample(double p, int64_t begin, At& at, float* o) {
        const int64_t k = (int64_t)p;
        for (int c = 0; c < CH; c++) {
            const float v = sincAt([&](int j) { return k + j < begin ? 0.f : at(k + j, c); }, (float)(p - (double)k));
            o[c] = std::isfinite(v) ? v : 0.f;
        }
    }
};

// Buffer between an app's packets (10 ms each) and our steady clock.
class Elastic {
public:
    Reader<2> r;
    double minFill = 1e9;
    void push(const float* st, size_t frames) {
        size_t at = buf_.size();
        buf_.insert(buf_.end(), st, st + frames * 2);
        // a single NaN / Inf from an app stayed in the loudness filter for good: no levelling until a restart
        for (; at < buf_.size(); at++) if (!std::isfinite(buf_[at])) buf_[at] = 0.f;
        burst_ = std::max<double>(burst_, std::min<double>((double)frames, SR * 0.02));
        const size_t have = buf_.size() / 2;
        if (have > SR) dropFront(have - SR / 2); // nobody is reading
    }
    double fill() const { return std::max(0.0, (double)(buf_.size() / 2) - r.pos); }
    void pullAdd(float* out, size_t n) {
        minFill = std::min(minFill, fill());
        r.read(0, (int64_t)(buf_.size() / 2), n, 1.0, burst_, [&](int64_t k, int c) { return buf_[(size_t)k * 2 + c]; },
               [&](size_t i, const float* s, float g) { out[i * 2] += s[0] * g; out[i * 2 + 1] += s[1] * g; });
        const size_t used = (size_t)r.oldest();
        if (used > SR / 20) dropFront(used - SincTable::HALF - 1);
    }
private:
    std::vector<float> buf_;
    double burst_ = SR * 0.01;
    void dropFront(size_t frames) {
        frames = std::min(frames, buf_.size() / 2);
        buf_.erase(buf_.begin(), buf_.begin() + frames * 2);
        r.shift((double)frames);
    }
};

// =============================================================== drawing helpers (GDI+, dark theme)
static ULONG_PTR g_gdip = 0;
static int g_panels = 0; // open panels, GDI+ is shut down with the last one (the host may then unload the DLL)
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
static bool g_reload = false; // settings changed from the tray: apply now, not at the next check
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
    g_reload = true;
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
        case IDM_PANEL: ShellExecuteW(nullptr, L"open", L"C:\\Program Files\\EqualizerAPO\\Editor.exe", nullptr,
                                      L"C:\\Program Files\\EqualizerAPO", SW_SHOWNORMAL); break;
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

    // called ~50x per second from its own thread. want = music is playing, ready = it may play any moment:
    // the connection is then made in advance, so that opening the mic takes one message instead of a login
    void update(bool want, bool ready) {
        pump();
        const ULONGLONG now = GetTickCount64();
        if (!want) {
            if (opened_) {
                opened_ = false;
                if (regGet(L"DiscordRestorePending") == L"1") {
                    restore();
                    disconnect(); // Discord keeps its voice settings locked while the app that changed them is connected
                    nextWarm_ = GetTickCount64() + 200;
                }
            }
            state = DS_OFF;
            if (now < nextWarm_) return;
            nextWarm_ = now + 1000;
            const bool pending = regGet(L"DiscordRestorePending") == L"1"; // a crash or a shutdown: put the settings back
            if (pipe_ == INVALID_HANDLE_VALUE) {
                if ((!ready && !pending) || regGet(L"DiscordAccessToken").empty()) return;
                if (!connectAuth(false)) nextWarm_ = GetTickCount64() + (state == DS_NO_DISCORD ? 5000 : 60000);
                state = DS_OFF;
            }
            if (pipe_ != INVALID_HANDLE_VALUE && (pending || !ready)) {
                if (pending) restore();
                disconnect();
                if (regGet(L"DiscordRestorePending") == L"1") nextWarm_ = GetTickCount64() + 5000; // refused: not in a loop
            }
            return;
        }
        if (opened_ && pipe_ != INVALID_HANDLE_VALUE) return;
        opened_ = false;
        if (pipe_ == INVALID_HANDLE_VALUE) {
            if (now < nextTry_) return;
            if (!connectAuth(true)) { nextTry_ = GetTickCount64() + 4000; return; }
        }
        openMic();
        opened_ = pipe_ != INVALID_HANDLE_VALUE;
        if (!opened_) nextTry_ = GetTickCount64() + 4000;
    }
    void shutdown() { if (pipe_ != INVALID_HANDLE_VALUE) { restore(); disconnect(); } opened_ = false; }
    ~DiscordLink() { shutdown(); }

private:
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    ULONGLONG nextTry_ = 0, nextWarm_ = 0;
    bool opened_ = false;
    int nonce_ = 0;

    // reads what Discord sends by itself, answers its pings, notices when it closes
    void pump() {
        for (int i = 0; i < 20 && pipe_ != INVALID_HANDLE_VALUE; i++) {
            DWORD avail = 0;
            if (!PeekNamedPipe(pipe_, nullptr, 0, nullptr, &avail, nullptr)) { closePipe(); return; }
            if (avail < 8) return;
            int op; std::string j;
            if (!readFrame(op, j, 100) || op == 2) { closePipe(); return; }
            if (op == 3) writeFrame(4, j);
        }
    }
    // manual sensitivity already lower than any music MicMix sends, and no processing that would remove it
    static bool alreadyOpen(const std::string& data) {
        const std::string mode = jsonObj(data, "mode"), thr = jsonScalar(mode, "threshold");
        return jsonStr(mode, "type") == "VOICE_ACTIVITY" && jsonScalar(mode, "auto_threshold") == "false" && !thr.empty() &&
               atof(thr.c_str()) <= -75 && jsonScalar(data, "echo_cancellation") == "false" && jsonScalar(data, "noise_suppression") == "false";
    }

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
            if (op == 3) { writeFrame(4, j); continue; }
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
    void openMic() {
        std::string reply;
        bool ok = command("GET_VOICE_SETTINGS", "{}", reply, 5000);
        std::string data = jsonObj(reply, "data");
        dlog(std::string("GET before open: ") + (ok ? "" : "FAILED ") + clip(stripDevices(ok ? data : reply), 900));
        if (ok && regGet(L"DiscordRestorePending") != L"1" && alreadyOpen(data)) {
            dlog("already open: nothing to change");
            lastError.clear();
            state = DS_OPEN;
            return;
        }
        if (regGet(L"DiscordRestorePending") != L"1") {
            std::string snap = (ok && !looksLikeOurs(jsonObj(data, "mode"))) ? snapshotOf(data) : "";
            regSet(L"DiscordSavedFull", widen(snap));
            dlog("saved: " + (snap.empty() ? std::string("(nothing valid, will restore automatic sensitivity)") : snap));
        }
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
#pragma pack(push, 1) // without it the compiler adds 2 bytes before factSize and players reject the file
    struct { char riff[4]; uint32_t size; char wave[4]; char fmt[4]; uint32_t fmtSize; uint16_t tag, channels; uint32_t rate, bytesPerSec; uint16_t align, bits, cb; char fact[4]; uint32_t factSize, frames; char data[4]; uint32_t dataSize; } h;
#pragma pack(pop)
    static_assert(sizeof(h) == 58, "WAV header");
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
        const ULONGLONG t0 = GetTickCount64();
        while (SUCCEEDED(hr) && mic.size() < want && GetTickCount64() - t0 < 30000) { // a silent driver may send nothing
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
    _mm_setcsr(_mm_getcsr() | 0x8040); // flush denormals: fades and filters decay into them during silence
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
                UINT64 qpc = 0;
                hr = s.cap->GetBuffer(&d, &fr, &fl, nullptr, &qpc);
                if (FAILED(hr)) break;
                conv.assign((size_t)fr * 2, 0.f);
                if (!(fl & AUDCLNT_BUFFERFLAGS_SILENT)) {
                    if (s.isFloat) memcpy(conv.data(), d, conv.size() * sizeof(float));
                    else { const int16_t* p = (const int16_t*)d; for (size_t k = 0; k < conv.size(); k++) conv[k] = p[k] / 32768.f; }
                }
                s.el.push(conv.data(), fr);
                s.cap->ReleaseBuffer(fr);
                InterlockedIncrement(&sh->hPackets);
                if (qpc && !(fl & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR)) {
                    LARGE_INTEGER c;
                    QueryPerformanceCounter(&c);
                    double age = ((double)c.QuadPart * 1e7 / (double)freq.QuadPart - (double)qpc) / 1e4; // since the first sample
                    if (age > 0 && age < 500) sh->hAgeMs = sh->hAgeMs + ((float)age - sh->hAgeMs) * 0.05f;
                }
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
            long u = 0, c = 0; double fmin = 1e9, fsum = 0, marg = 0; int cnt = 0;
            for (auto& sp : local) if (!sp->dead) {
                u += sp->el.r.holes; c += sp->el.r.jumps; marg = std::max(marg, sp->el.r.cushion.margin);
                fmin = std::min(fmin, sp->el.minFill); fsum += sp->el.fill(); cnt++;
            }
            sh->hUnderruns = u; sh->hCatchups = sh->hJumps = c; sh->hMarginMs = (float)(marg * 1000.0 / SR); sh->hSrcCount = cnt;
            sh->hFillMs = cnt ? sh->hFillMs + ((float)(fsum / cnt * 1000.0 / SR) - sh->hFillMs) * 0.02f : 0.f;
            sh->hFillMinMs = cnt && fmin < 1e8 ? (float)(fmin * 1000.0 / SR) : 0.f;
            static ULONGLONG lastReset = 0;
            ULONGLONG nowMs = GetTickCount64();
            if (nowMs - lastReset >= 1000) { lastReset = nowMs; for (auto& sp : local) sp->el.minFill = 1e9; }
        }
        InterlockedExchange64(&sh->helperTick, (LONG64)GetTickCount64());
        local.clear();
        preciseSleep(timer, 1.0);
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
    trayShow(st.enabled, NIM_ADD);

    SincTable::get(); // built before the audio thread needs it
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    SessionWatch* watch = new SessionWatch();
    HelperShared hs;
    hs.sh = buf.sh;
    std::thread audio(audioThread, &hs);

    // Discord auto open-mic: follows "music is playing" with a 4 s release
    std::atomic<bool> discWant{false}, discReady{false}, discQuit{false};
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
            link.update(discWant || forceOn, discReady);
            shp->dState = link.state;
            Sleep(20);
        }
        link.shutdown();
        shp->dState = DS_OFF;
        CoUninitialize();
    });
    ULONGLONG lastMusic = 0, lastReg = 0;
    bool feature = false;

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
            char line[768];
            LONG loops = d->hLoops, pk = d->hPackets, calls = d->pCalls, en = d->pEnabledCalls;
            snprintf(line, sizeof(line),
                "%02d:%02d:%02d on=%ld vol=%.0f%% | helper loops/s=%ld maxgap=%.1fms src=%ld pkts/s=%ld fill=%.1fms min=%.1fms underruns=%ld jumps=%ld reserve=%.1fms capture=%.1fms | "
                "mic calls/s=%ld active/s=%ld block=%ld sr=%.0f avail=%.1fms min=%.1fms ratio=%.6f underruns=%ld jumps=%ld reserve=%.1fms | discord=%ld | %s\r\n",
                tm.wHour, tm.wMinute, tm.wSecond, (long)d->enabled, d->volume * 100.f,
                (long)(loops - prevLoops), d->hMaxGapUs / 1000.0, (long)d->hSrcCount, (long)(pk - prevPk), d->hFillMs, d->hFillMinMs,
                (long)d->hUnderruns, (long)d->hJumps, d->hMarginMs, d->hAgeMs,
                (long)(calls - prevCalls), (long)(en - prevEn), (long)d->pBlock, d->pSr, d->pAvailMs,
                d->pAvailMinMs > 1e8f ? -1.f : d->pAvailMinMs, d->pRatio, (long)d->pUnderruns, (long)d->pJumps, d->pMarginMs, (long)d->dState,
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
            if (t - lastReg >= 200) { lastReg = t; feature = regGet(L"DiscordAuto") != L"0"; }
            if (st.enabled && buf.sh->peak > 0.003f) lastMusic = t;          // music above -50 dBFS
            discReady = feature && st.enabled;
            discWant = discReady && lastMusic && t - lastMusic < 4000;
        }
        if (g_reload || now - lastIni >= 100) {
            g_reload = false;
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
            if (g_trayState != (st.enabled ? 1 : 0)) trayShow(st.enabled, NIM_MODIFY);
        }

        if (lastScan == 0 || now - lastScan >= 1000) {
            lastScan = now ? now : 1;
            // slow work happens here, away from the audio thread
            watch->refresh();
            const auto ps = snapshot();
            std::vector<std::shared_ptr<Source>> cur, keep;
            { std::lock_guard<std::mutex> g(hs.lock); cur = hs.srcs; }
            std::set<DWORD> now_;
            for (auto& s : cur) if (!s->dead && processAlive(s->pid)) now_.insert(s->pid);
            const std::set<DWORD> targets = captureTargets(ps, st, audioPids(), now_);
            for (auto& s : cur) if (now_.count(s->pid) && targets.count(s->pid)) keep.push_back(s);
            for (DWORD pid : targets) {
                if (std::any_of(keep.begin(), keep.end(), [&](auto& s) { return s->pid == pid; })) continue;
                auto s = std::make_shared<Source>();
                for (auto& p : ps) if (p.pid == pid) s->exe = p.exe;
                s->pid = pid;
                s->evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (SUCCEEDED(openLoopback(pid, s->evt, &s->client, &s->cap, &s->isFloat))) keep.push_back(s);
            }
            { std::lock_guard<std::mutex> g(hs.lock); hs.srcs = keep; }
            cur.clear(); // dropped sources are released here, outside the audio thread

            std::string names;
            std::set<std::wstring> shown;
            for (auto& s : keep) {
                if (!shown.insert(s->exe).second) continue;
                char b[MAX_PATH * 3] = "";
                WideCharToMultiByte(CP_UTF8, 0, s->exe.c_str(), -1, b, sizeof(b), nullptr, nullptr);
                if (!names.empty()) names += ", ";
                names += b;
            }
            if (names.size() > sizeof(buf.sh->capturing) - 1) names.resize(sizeof(buf.sh->capturing) - 1);
            memcpy((void*)buf.sh->capturing, names.c_str(), names.size() + 1);
        }

        if (MsgWaitForMultipleObjects(1, &g_wake, FALSE, 20, QS_ALLINPUT) == WAIT_OBJECT_0) lastScan = 0; // an app starts to play
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }

    watch->stop();
    watch->Release(); // g_wake stays: a last notification may still be on its way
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
static const int PANEL_W = 480, PANEL_H = 590;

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
    int delayMs = 0;     // what MicMix adds to the music, 0 = not measured (OFF or mic not in use)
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
    const RECT rDiscRow = {16, 448, 464, 474};
    const RECT rDiscSwitch = {420, 451, 464, 471};
    const RECT rDidLbl = {16, 478, 236, 494}, rDsecLbl = {244, 478, 464, 494};
    const RECT rDidBox = {16, 496, 236, 522}, rDsecBox = {244, 496, 464, 522};
    const RECT rStatus = {16, 534, 464, 556};
    const RECT rDiscStatus = {16, 558, 464, 580};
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
        const float dl = helper && mic && capNow && st.enabled ? buf.sh->hFillMs + buf.sh->pAvailMs : 0.f;
        const int ms = dl > 0.f && dl < 1000.f ? (std::fabs(dl - delayMs) < 1.f ? delayMs : (int)std::lround(dl)) : 0;
        if (cap != capText || mic != micOk || capNow != capOk || ms != delayMs) {
            capText = cap; micOk = mic; capOk = capNow; delayMs = ms;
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
            ui::text(g, !micOk ? L"Mic not in use" : delayMs ? L"Mic in use \u00B7 delay " + std::to_wstring(delayMs) + L" ms" : L"Mic in use", s2, fSmall, micOk ? ui::TEXT : ui::SUB);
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
        else if (hit(rDiscRow, p)) {
            discAuto = !discAuto;
            regSet(L"DiscordAuto", discAuto ? L"1" : L"0");
            InvalidateRect(wnd, nullptr, FALSE);
        }
    }
    bool clickable(POINT p) {
        RECT sl = rSlider;
        InflateRect(&sl, 6, 6);
        return hit(rToggle, p) || hit(sl, p) || hit(rSeg, p) || hit(rDiscRow, p);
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
    INITCOMMONCONTROLSEX ic = {sizeof(ic), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&ic);
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PanelProc;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"MicMixApoPanel2";
    RegisterClassExW(&wc); // fails harmlessly while another panel is open
    Panel* p = new Panel();
    p->st = loadSettings();
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(kIni, GetFileExInfoStandard, &fa)) p->iniTime = fa.ftLastWriteTime;
    p->wnd = CreateWindowExW(WS_EX_CONTROLPARENT, L"MicMixApoPanel2", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN,
                             0, 0, PANEL_W, PANEL_H, parent, nullptr, g_inst, p);
    if (!p->wnd) { delete p; return nullptr; }
    g_panels++;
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
    if (--g_panels == 0) {
        // Windows keeps the class after the DLL is unloaded, with a PanelProc that no longer exists
        UnregisterClassW(L"MicMixApoPanel2", g_inst);
        if (g_gdip) { Gdiplus::GdiplusShutdown(g_gdip); g_gdip = 0; }
    }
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
    Reader<1> music;
    double availAvg = 0.0;
    Panel* panel = nullptr;
    float voiceEnv = 0.f, duck = 1.f;
    int64_t duckHold = 0;

    // The buffer is opened by this thread, never by the audio thread (file access can block for milliseconds).
    // It retries every second until the helper has created the file, then ends.
    std::atomic<MMShared*> ready{nullptr};
    HANDLE openQuit = nullptr, opener = nullptr;
    static DWORD WINAPI openerThread(LPVOID arg) {
        Plugin* p = (Plugin*)arg;
        do {
            if (p->buf.open(false, true)) { p->ready.store(p->buf.sh, std::memory_order_release); return 0; }
        } while (WaitForSingleObject(p->openQuit, 1000) == WAIT_TIMEOUT);
        return 0;
    }
    void startOpener() {
        openQuit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (openQuit) opener = CreateThread(nullptr, 0, openerThread, this, 0, nullptr);
    }
    ~Plugin() {
        if (opener) { SetEvent(openQuit); WaitForSingleObject(opener, INFINITE); CloseHandle(opener); }
        if (openQuit) CloseHandle(openQuit);
    }

    void process(float** in, float** out, int32_t n) {
        for (int32_t i = 0; i < n; i++) out[0][i] = std::isfinite(in[0][i]) ? in[0][i] : 0.f;
        if (n <= 0 || !g_inAudioEngine) return; // the Editor's preview never mixes music

        MMShared* sh = ready.load(std::memory_order_acquire);
        // no helper yet, or a buffer being (re)initialised: leave the mic untouched. The capacity is checked
        // because the file is writable by everyone: 0 or a larger value crashed the audio engine.
        if (!sh || sh->magic != MM_MAGIC2 || sh->capFrames != CAP_FRAMES) return;

        const bool stats = buf.writable; // opened read-only: writing would crash the audio engine
        if (stats) {
            InterlockedExchange64(&sh->readerTick, (LONG64)GetTickCount64());
            InterlockedIncrement(&sh->pCalls);
        }

        const bool on = alive(&sh->helperTick) && sh->enabled;
        const LONG64 w = load64(&sh->writePos);
        float vol = sh->volume;
        if (!(vol >= 0.f && vol <= 2.f)) vol = 1.f; // also catches NaN
        const float* d = sh->data;
        const double base = SR / sr;
        // OFF, or a helper that restarted: next time, start again from the newest sound
        if (!on || music.pos > (double)w || (double)w - music.pos > SR * 0.4) music.reset();
        if (on && stats) {
            const double avail = (double)w - music.pos;
            InterlockedIncrement(&sh->pEnabledCalls);
            sh->pBlock = n;
            sh->pSr = (float)sr;
            if (avail >= 0 && avail < SR * 0.4) {
                availAvg += (avail - availAvg) * std::min(1.0, (double)n / sr / 0.5);
                sh->pAvailMs = (float)(availAvg * 1000.0 / SR);
                sh->pAvailMinMs = std::min((float)sh->pAvailMinMs, (float)(avail * 1000.0 / SR));
            }
        }
        const float envRel = (float)std::exp(-1.0 / (0.03 * sr));         // level follower 30 ms
        const float duckThr = 0.008f;                                     // voice above -42 dBFS ducks the music
        const float duckDepth = 0.4f;                                     // -8 dB
        const int64_t duckHoldLen = (int64_t)(0.25 * sr);
        const float dAtk = (float)(1.0 - std::exp(-1.0 / (0.04 * sr)));  // duck in 40 ms
        const float dRel = (float)(1.0 - std::exp(-1.0 / (0.3 * sr)));   // recover in 300 ms

        float* o = out[0];
        const LONG64 ring = CAP_FRAMES;
        // the oldest 10 ms are left alone: the helper may be writing there
        const LONG64 end = on ? w : 0, begin = std::max<LONG64>(0, end - ring + SR / 100);
        music.read(begin, end, (size_t)n, base, SR * 0.003,
            [&](int64_t k, int) { const float* q = d + (size_t)(k % ring) * 2; return 0.5f * (q[0] + q[1]); },
            [&](size_t i, const float* s, float g) {
                const float voice = o[i];
                voiceEnv = std::max(std::fabs(voice), voiceEnv * envRel);
                if (voiceEnv < 1e-9f) voiceEnv = 0.f; // a muted mic left it in denormals forever
                // ducking: music dips 8 dB while you talk, comes back smoothly (only the music is affected)
                if (voiceEnv > duckThr) duckHold = duckHoldLen;
                else if (duckHold > 0) duckHold--;
                const float dt = duckHold > 0 ? duckDepth : 1.f;
                duck += (dt - duck) * (dt < duck ? dAtk : dRel);
                // the voice is never altered or delayed: without music the mic is bit-exact,
                // with music it is a plain sum, limited only if the sum itself would clip
                const float m = s[0] * g * duck * vol;
                if (m != 0.f) {
                    const float y = voice + m;
                    o[i] = std::fabs(y) > 0.85f ? softClip(y) : y;
                }
            });
        if (stats) { sh->pMarginMs = (float)(music.cushion.margin * 1000.0 / SR); sh->pRatio = (float)(1.0 + music.cushion.trim);
                     sh->pUnderruns = music.holes; sh->pJumps = music.jumps; }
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
        p->music.reset();
        return 0;
    case effMainsChanged:
        p->music.reset();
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
        return 2100;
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
    fx.version = 2100;
    fx.processReplacing = processReplacing;
    if (g_inAudioEngine) {
        SincTable::get(); // built here, not in the first audio block that carries music
        p->startOpener();
    }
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
