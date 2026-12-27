// Runs the real audio code of MicMixAPO.cpp (extracted by run.sh) on synthetic signals, without Windows.
#include "host.h"
#include <map>
#include <set>
#include <string>
#include <cwctype>
#include "tree.inc"

static int fails = 0;
static void check(const char* name, bool ok) { printf("  %s  %s\n", ok ? "ok  " : "FAIL", name); fails += !ok; }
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
    // ---- which processes are captured
    {   typedef std::set<DWORD> Set;
        std::vector<ProcInfo> ps = {
            {1, 0, L"explorer.exe", 10}, {10, 1, L"steam.exe", 20}, {11, 10, L"steamwebhelper.exe", 21}, {12, 10, L"game.exe", 30},
            {20, 1, L"brave.exe", 40}, {21, 20, L"brave.exe", 41}, {22, 20, L"brave.exe", 42}, {23, 20, L"brave_crashpad_handler.exe", 41},
            {30, 1, L"discord.exe", 50}, {31, 30, L"discord.exe", 51}, {40, 2, L"svchost.exe", 5}, {50, 21, L"late.exe", 15}};
        Settings b; b.whitelistMode = false; b.black = {L"discord.exe"};
        Settings w; w.white = {L"brave.exe"};
        check("Steam and its game: captured once", captureTargets(ps, b, {10, 12}, {}) == Set({10}));
        check("game alone playing: only the game", captureTargets(ps, b, {12}, {}) == Set({12}));
        check("Discord and 'Listen to this device' are never captured", captureTargets(ps, b, {31, 40, 22}, {}) == Set({20}));
        check("Explorer plays a sound while Discord talks: Explorer is skipped, Brave is kept", captureTargets(ps, b, {1, 31, 22}, {}) == Set({20}));
        check("paused app stays captured", captureTargets(ps, b, {}, {20}) == Set({20}));
        check("whitelist: Brave is ready before its first sound", captureTargets(ps, w, {}, {}) == Set({20}));
        check("recycled parent id is not a parent (late.exe is older than its 'parent')", captureTargets(ps, b, {21, 50}, {}) == Set({20, 50}));
        b.black.push_back(L"game.exe");
        check("blacklisted game launched by Steam: Steam's own sound only", captureTargets(ps, b, {11, 12}, {10}) == Set({11}));
        check("blacklisted game playing, sound from steam.exe itself: dropped, the blacklist wins", captureTargets(ps, b, {10, 12}, {10}).empty());
        ps.push_back({32, 22, L"discord.exe", 60}); // Discord opened from a link in Brave
        check("Discord launched by Brave: its voices are not captured", captureTargets(ps, w, {21, 32}, {20}) == Set({21}));
        ps = {{1, 2, L"brave.exe", 0}, {2, 1, L"brave.exe", 0}};
        check("processes that claim to be each other's parent: no endless loop", captureTargets(ps, w, {1}, {}).size() <= 1); }
    // ---- 20 minutes of an irregular helper: the reserve adapts, and shrinking it never causes a hole
    {   Reader<1> r; int64_t end = 48000; double t = 0; long early = 0; unsigned s = 3;
        for (int b = 0; b < 120000; b++) {
            t += 480; s = s * 1664525u + 1013904223u;
            const double lag = (s >> 16) % 100 / 100.0 * 150 + ((s >> 8) % 400 == 0 ? 120 : 0); // up to 3 ms late, 5.6 ms sometimes
            end = std::max(end, (int64_t)(48000 + t - lag));
            r.read(end > 90000 ? end - 90000 : 0, end, 480, 1.0, 144, [](int64_t, int) { return 0.1f; }, [](size_t, const float*, float) {});
            if (b == 12000) early = r.holes; }
        printf("        reserve settled at %.1f ms, holes %ld (first 2 minutes: %ld), skips %ld\n", r.cushion.margin / 48, r.holes, early, r.jumps);
        check("20 minutes: no hole once the reserve has settled", r.holes - early == 0 && r.jumps == 0); }
    printf("%d failure(s)\n", fails);
    return fails != 0;
}
