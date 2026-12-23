// Runs the real audio code of MicMixAPO.cpp (extracted by run.sh) on synthetic signals, without Windows.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>
typedef long long LONG64; typedef int LONG; typedef unsigned DWORD; typedef void* HANDLE; typedef void* LPVOID;
#define WINAPI
#define TRUE 1
#define FALSE 0
#define INFINITE 0xffffffffu
#define WAIT_TIMEOUT 258
static uint64_t g_now = 100000;
static uint64_t GetTickCount64() { return g_now; }
static void InterlockedIncrement(volatile LONG* p) { *p = *p + 1; }
static void InterlockedExchange64(volatile LONG64* p, LONG64 v) { *p = v; }
static HANDLE CreateEventW(void*, int, int, void*) { return nullptr; }
static HANDLE CreateThread(void*, int, DWORD (*)(LPVOID), void*, int, void*) { return nullptr; }
static void SetEvent(HANDLE) {} static void CloseHandle(HANDLE) {}
static DWORD WaitForSingleObject(HANDLE, DWORD) { return 0; }
static bool g_inAudioEngine = true;
struct AEffect { int unused; }; struct Panel;
#include "shared.inc"
struct SharedFile { MMShared* sh = nullptr; bool writable = true; bool open(bool, bool) { return false; } };
#include "alive.inc"
#include "dsp.inc"
#include "plugin.inc"

static int fails = 0;
static void check(const char* name, bool ok) { printf("  %s  %s\n", ok ? "ok  " : "FAIL", name); fails += !ok; }
static unsigned seed = 1;
static float rnd() { seed = seed * 1664525u + 1013904223u; return (float)(int32_t)seed / 2147483648.f; }
static const float nan_ = std::numeric_limits<float>::quiet_NaN(), inf_ = std::numeric_limits<float>::infinity();

int main() {
    // ---- plugin side: mic in, music from a buffer of exactly SHARED_SIZE bytes (ASan catches any overrun)
    for (double sr : {16000.0, 44100.0, 48000.0, 96000.0})
        for (int block : {1, 64, 480, 4096, 0})
            for (int badMusic : {0, 1}) {
                MMShared* sh = (MMShared*)calloc(1, SHARED_SIZE);
                sh->magic = MM_MAGIC2; sh->capFrames = CAP_FRAMES; sh->sampleRate = SR; sh->volume = 1.f; sh->enabled = 1;
                Plugin p; p.sr = sr; p.buf.sh = sh; p.ready = sh;
                bool finite = true; float peak = 0; double t = 0, rms = 0; size_t cnt = 0;
                LONG64 w = (LONG64)CAP_FRAMES * 3 - 5000; sh->writePos = w; // crosses the end of the ring
                std::vector<float> x, y;
                for (int b = 0; t < 1.5; b++) {
                    int n = block ? block : 1 + (int)((rnd() + 1) * 2000);
                    t += n / sr; g_now = 100000 + (uint64_t)(t * 1000); sh->helperTick = (LONG64)g_now;
                    for (LONG64 end = (LONG64)CAP_FRAMES * 3 - 5000 + (LONG64)(t * SR) + 480; w < end; w++) {
                        size_t q = (size_t)(w % CAP_FRAMES) * 2;
                        float m = 0.3f * (float)std::sin(w * 0.0575958653); // 440 Hz
                        if (badMusic && w % 1009 == 0) m = w % 2 ? nan_ : inf_;
                        sh->data[q] = sh->data[q + 1] = m;
                    }
                    sh->writePos = w;
                    x.resize(n); y.assign(n, 0);
                    for (auto& s : x) s = t < 0.8 ? 0.f : t < 1.1 ? rnd() : rnd() < -0.99f ? nan_ : inf_;
                    float *in = x.data(), *out = b % 2 ? y.data() : x.data();
                    p.process(&in, &out, n);
                    for (int k = 0; k < n; k++) {
                        if (!std::isfinite(out[k])) finite = false;
                        peak = std::max(peak, std::fabs(out[k]));
                        if (t > 0.4 && t < 0.8) { rms += (double)out[k] * out[k]; cnt++; }
                    }
                }
                rms = std::sqrt(rms / std::max<size_t>(cnt, 1));
                char name[120]; snprintf(name, sizeof name, "sr=%.0f block=%d bad music=%d: finite, peak %.3f, music rms %.3f", sr, block, badMusic, peak, rms);
                // 4096 frames at 16 kHz are 256 ms, more than the 25 ms cushion: music cannot be continuous there
                bool level = badMusic || block * SR / sr > SR * 0.02 || block == 0 || std::fabs(rms - 0.2121) < 0.01;
                check(name, finite && peak <= 1.f && level);
                free(sh);
            }
    {   MMShared* sh = (MMShared*)calloc(1, SHARED_SIZE);
        sh->magic = MM_MAGIC2; sh->sampleRate = SR; sh->volume = nan_; sh->enabled = 1; sh->helperTick = (LONG64)g_now; sh->writePos = 1 << 20;
        Plugin p; p.buf.sh = sh; p.ready = sh; std::vector<float> x(480, 0.1f); float* io = x.data();
        for (uint32_t cap : {0u, 1u << 30, CAP_FRAMES}) { sh->capFrames = cap; for (int i = 0; i < 20; i++) p.process(&io, &io, 480); }
        p.process(&io, &io, 0); p.process(&io, &io, -1);
        check("damaged header, NaN volume, empty blocks: no crash, finite", std::isfinite(x[479]));
        free(sh); }
    {   Plugin p; MMShared* sh = (MMShared*)calloc(1, SHARED_SIZE); sh->magic = MM_MAGIC2; sh->capFrames = CAP_FRAMES; p.buf.sh = sh; p.ready = sh;
        std::vector<float> x(480, 0.5f); float* io = x.data(); p.process(&io, &io, 480);
        std::fill(x.begin(), x.end(), 0.f); for (int i = 0; i < 1000; i++) p.process(&io, &io, 480);
        check("muted mic: envelope back to exact zero (no denormals)", p.voiceEnv == 0.f); free(sh); }
    // ---- helper side
    {   Elastic el; LoudnessNormalizer n; std::vector<float> in(960), out;
        bool finite = true; double ph = 0;
        for (int b = 0; b < 1500; b++) {
            for (int i = 0; i < 480; i++) { in[i * 2] = in[i * 2 + 1] = 0.9f * (float)std::sin(ph); ph += 0.1309; }
            if (b == 100) { in[5] = nan_; in[8] = inf_; }
            el.push(in.data(), 480);
            size_t k = b % 3 == 0 ? 100 : b % 3 == 1 ? 860 : 480;
            out.assign(k * 2, 0.f); el.pullAdd(out.data(), k); n.process(out.data(), k);
            for (float s : out) if (!std::isfinite(s)) finite = false;
        }
        printf("        loudness measured %.1f LUFS, gain %.1f dB\n", n.loudness, n.gainDb);
        check("one NaN and one Inf from an app: output finite, levelling still works", finite && std::fabs(n.loudness + n.gainDb + 26) < 1); }
    printf("%d failure(s)\n", fails);
    return fails != 0;
}
