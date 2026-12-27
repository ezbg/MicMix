// Measures the delay MicMix adds, with the real audio code on simulated Windows timing (extracted by latency.sh).
// app packets (10 ms) -> Elastic (helper) -> shared ring -> Plugin (mic callbacks, 10 ms)
#include "host.h"

struct Scene { const char* name; double jitterMs, loopMs, gapEvery, gapMs, stallAt, stallMs, ppm; double maxDelay; int maxDry; };
struct Result { double delay, p99, worstAfterStall; long dry; double lost; };

// Smooth noise: every instant is unique, so the delay is found without ambiguity by matching the output with the source.
static double src(double t) {
    static std::vector<double> z; if (z.empty()) { z.resize(800 * 70); for (auto& v : z) v = 0.06 * rnd(); }
    double u = std::max(0.0, t) * 800; size_t k = (size_t)u; double f = u - (double)k; f = f * f * (3 - 2 * f);
    return k + 1 < z.size() ? z[k] + (z[k + 1] - z[k]) * f : 0;
}

// the published 2.x engine and this one name it differently: SRC=old.cpp must still compile
template <class E> static auto holesOf(const E& e, int) -> decltype(e.underruns) { return e.underruns; }
template <class E> static auto holesOf(const E& e, long) -> decltype(e.r.holes) { return e.r.holes; }

static Result run(const Scene& sc, double secs) {
    unsigned s = 7; auto rnd01 = [&] { s = s * 1664525u + 1013904223u; return (s >> 8) / 16777216.0; };
    MMShared* sh = (MMShared*)calloc(1, SHARED_SIZE);
    sh->magic = MM_MAGIC2; sh->capFrames = CAP_FRAMES; sh->sampleRate = SR; sh->volume = 1.f; sh->enabled = 1;
    sh->writePos = SR; // the ring already holds a second of silence
    Plugin* p = new Plugin(); p->sr = SR; p->buf.sh = sh; p->ready = sh;
    Elastic el; std::vector<float> pk(960), mix, x(480);
    std::vector<double> out; std::vector<double> outT;
    double tPacket = 0.010, tDue = 0.010 + 0.0, tLoop = 0.001, tMic = 0.0047, produced = 0; long n = 0;
    double nextGap = sc.gapEvery ? sc.gapEvery : 1e9; bool stalled = false;
    while (tMic < secs) {
        if (tDue <= tLoop && tDue <= tMic) {            // an app packet arrives (queued by Windows until the helper reads it)
            for (int i = 0; i < 480; i++) pk[i * 2] = pk[i * 2 + 1] = (float)src(tPacket - 0.010 + i / (double)SR);
            el.push(pk.data(), 480); n += 480;
            tPacket += 0.010; tDue = std::max(tDue, tPacket * (1 + sc.ppm * 1e-6) + rnd01() * sc.jitterMs / 1000);
        } else if (tLoop <= tMic) {                      // helper loop
            double due = tLoop * SR - produced;
            if (due > SR / 5) { produced += due - SR / 100; due = SR / 100; }
            size_t k = (size_t)due;
            mix.assign(k * 2, 0.f); if (k) el.pullAdd(mix.data(), k);
            LONG64 w = sh->writePos;
            for (size_t i = 0; i < k; i++) { size_t q = (size_t)((w + (LONG64)i) % CAP_FRAMES) * 2; sh->data[q] = mix[i * 2]; sh->data[q + 1] = mix[i * 2 + 1]; }
            sh->writePos = w + (LONG64)k; produced += (double)k;
            sh->helperTick = (LONG64)(g_now = 100000 + (uint64_t)(tLoop * 1000));
            double step = (sc.loopMs + rnd01() * 0.3) / 1000;
            if (tLoop > nextGap) { step = sc.gapMs * (0.5 + 0.5 * rnd01()) / 1000; nextGap = tLoop + sc.gapEvery * (0.5 + rnd01()); }
            if (sc.stallAt && !stalled && tLoop > sc.stallAt) { stalled = true; step = sc.stallMs / 1000; }
            tLoop += step;
        } else {                                         // mic callback of the audio engine
            std::fill(x.begin(), x.end(), 0.f); float* io = x.data(); p->process(&io, &io, 480);
            for (int i = 0; i < 480; i++) { out.push_back(x[i]); outT.push_back(tMic + i / (double)SR); }
            tMic += 0.010;
        }
    }
    // delay of each 20 ms slice: best match within 0..500 ms
    std::vector<double> d; Result r{0, 0, 0, 0, 0}; double tailWorst = 0; int slices = 0, bad = 0; const int m = 960;
    for (size_t a = (size_t)(SR * 1.0); a + m < out.size(); a += 480 * 10) {
        double best = 1e9, bd = 0; // coarse then fine search
        auto cost = [&](double dl) { double e = 0; for (int i = 0; i < m; i += 4) { double z = out[a + i] - src(outT[a + i] - dl); e += z * z; } return e; };
        for (double dl = 0; dl < 0.5; dl += 0.0005) { double e = cost(dl); if (e < best) best = e, bd = dl; }
        for (double dl = std::max(0.0, bd - 0.0005), e; dl < bd + 0.0005; dl += 0.00005) if ((e = cost(dl)) < best) best = e, bd = dl;
        double energy = 0; for (int i = 0; i < m; i += 4) energy += out[a + i] * out[a + i];
        slices++; if (best > 0.05 * energy) { bad++; continue; } // a fade or a hole
        bd -= outT[a] * sc.ppm * 1e-6; // the app's clock itself drifts away from ours: not a delay
        d.push_back(bd * 1000);
        if (sc.stallAt && outT[a] > sc.stallAt + 5 && outT[a] < sc.stallAt + 8) tailWorst = std::max(tailWorst, bd * 1000);
    }
    std::vector<double> tail(d.begin() + (long)(d.size() / 3), d.end()); std::sort(tail.begin(), tail.end());
    r.delay = tail.empty() ? 999 : tail[tail.size() / 2]; r.p99 = tail.empty() ? 999 : tail[(size_t)(tail.size() * 0.99)];
    r.worstAfterStall = tailWorst; r.dry = holesOf(el, 0) + sh->pUnderruns;
    r.lost = slices ? 100.0 * bad / slices : 100;
    delete p; free(sh); return r;
}

int main(int argc, char**) {
    bool report = argc > 1; int fails = 0;
    const Scene scenes[] = {
        // name                              jit  loop  gapEvery gap stallAt stall ppm  max delay, max holes
        {"your PC (timing of diag.log)",     0.5, 2.4,  20, 3.7,  0, 0,    0,   33, 0},
        {"clock drift +120 ppm",             0.5, 2.4,  20, 3.7,  0, 0,  120,   33, 0},
        {"clock drift -120 ppm",             0.5, 2.4,  20, 3.7,  0, 0, -120,   33, 0},
        {"busy PC (gaps up to 9 ms)",        3.0, 2.4,   3, 9.0,  0, 0,   20,   42, 6},
        {"this helper (1 ms loop)",          0.5, 1.4,  20, 3.7,  0, 0,    0,   32, 0},
        {"PC freezes 150 ms once",           0.5, 2.4,   0, 0.0, 10, 150,  0,   36, 2},
        {"PC freezes 60 ms once",            0.5, 2.4,   0, 0.0, 10, 60,   0,   36, 2},
    };
    for (auto& sc : scenes) {
        Result r = run(sc, 60);
        bool ok = r.delay <= sc.maxDelay && r.dry <= sc.maxDry && r.lost < 2 && (!sc.stallAt || r.worstAfterStall <= sc.maxDelay);
        printf("  %s  %-32s delay %5.1f ms  p99 %5.1f ms  holes %ld  unreadable %.1f%%", report ? "    " : ok ? "ok  " : "FAIL", sc.name, r.delay, r.p99, r.dry, r.lost);
        if (sc.stallAt) printf("  5 s after the freeze: %.1f ms", r.worstAfterStall);
        printf("\n"); fails += !ok;
    }
    return report ? 0 : fails != 0;
}
