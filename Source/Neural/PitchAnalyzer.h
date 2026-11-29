#pragma once
#include <JuceHeader.h>

//==============================================================================
// Offline (background-thread) pitch analysis. Produces an f0 contour: one
// estimate per hop, 0 where unvoiced. Used twice:
//   * on the captured track  -> the melody the vocal must sing
//   * on the TTS speech      -> its natural f0, needed to re-pitch it
//==============================================================================
struct Contour
{
    std::vector<float> f0;      // Hz, 0 = unvoiced
    double hopSec = 0.01;
    double t0     = 0.0;        // host-timeline time of frame 0 (capture may start late)

    bool isEmpty() const { return f0.empty(); }

    double endSec() const { return t0 + (double) f0.size() * hopSec; }

    float at (double tSec) const
    {
        if (f0.empty()) return 0.0f;
        const int i = juce::jlimit (0, (int) f0.size() - 1, (int) ((tSec - t0) / hopSec));
        return f0[(size_t) i];
    }

    // Hold the last voiced value across rests so the voice keeps singing.
    void fillGaps()
    {
        float last = 0.0f;
        for (auto& v : f0) { if (v > 0.0f) last = v; else if (last > 0.0f) v = last; }
        // backfill the head
        float first = 0.0f;
        for (auto v : f0) if (v > 0.0f) { first = v; break; }
        for (auto& v : f0) { if (v > 0.0f) break; v = first; }
    }

    // Bridge brief tracker dropouts (< maxMs) but leave real rests as rests, so
    // note boundaries survive.
    void fillShortGaps (double maxMs = 80.0)
    {
        const int maxRun = juce::jmax (1, (int) (maxMs / 1000.0 / hopSec));
        int i = 0;
        while (i < (int) f0.size())
        {
            if (f0[(size_t) i] > 0.0f) { ++i; continue; }
            int j = i;
            while (j < (int) f0.size() && f0[(size_t) j] <= 0.0f) ++j;
            const bool bounded = i > 0 && j < (int) f0.size();
            if (bounded && (j - i) <= maxRun)
            {
                const float a = f0[(size_t) (i - 1)], b = f0[(size_t) j];
                for (int k = i; k < j; ++k)
                {
                    const float t = (float) (k - i + 1) / (float) (j - i + 1);
                    f0[(size_t) k] = a + (b - a) * t;
                }
            }
            i = j;
        }
    }

    void medianSmooth (int radius = 2)
    {
        if (f0.size() < 3) return;
        auto src = f0;
        for (int i = 0; i < (int) f0.size(); ++i)
        {
            std::vector<float> w;
            for (int k = -radius; k <= radius; ++k)
            {
                const int j = i + k;
                if (j >= 0 && j < (int) src.size()) w.push_back (src[(size_t) j]);
            }
            std::sort (w.begin(), w.end());
            f0[(size_t) i] = w[w.size() / 2];
        }
    }

    // Snap to the nearest semitone - makes the singing land in tune.
    void quantiseToSemitones()
    {
        for (auto& v : f0)
            if (v > 0.0f)
            {
                const float midi = std::round (69.0f + 12.0f * std::log2 (v / 440.0f));
                v = 440.0f * std::pow (2.0f, (midi - 69.0f) / 12.0f);
            }
    }
};

namespace PitchAnalyzer
{
    // Scratch buffers owned by the caller: `analyse` allocates them once instead of
    // paying a thread-local storage lookup (and an assign) on every frame.
    struct Workspace { std::vector<double> diff, cmnd; };

    inline double yinFrame (const float* x, int W, double sr, int minTau, int maxTau,
                            double& aperiodicity, Workspace& ws)
    {
        auto& diff = ws.diff;
        auto& cmnd = ws.cmnd;
        diff.assign ((size_t) maxTau + 1, 0.0);
        cmnd.assign ((size_t) maxTau + 1, 1.0);

        for (int tau = 1; tau <= maxTau; ++tau)
        {
            double s = 0.0;
            for (int j = 0; j < W; ++j) { const double d = (double) x[j] - x[j + tau]; s += d * d; }
            diff[(size_t) tau] = s;
        }
        double run = 0.0;
        for (int tau = 1; tau <= maxTau; ++tau)
        {
            run += diff[(size_t) tau];
            cmnd[(size_t) tau] = run > 0.0 ? diff[(size_t) tau] * tau / run : 1.0;
        }

        int best = -1;
        for (int tau = juce::jmax (minTau, 2); tau <= maxTau; ++tau)
            if (cmnd[(size_t) tau] < 0.15)
            {
                while (tau + 1 <= maxTau && cmnd[(size_t) (tau + 1)] < cmnd[(size_t) tau]) ++tau;
                best = tau; break;
            }
        if (best < 0)
        {
            double b = 1e9;
            for (int tau = juce::jmax (minTau, 2); tau <= maxTau; ++tau)
                if (cmnd[(size_t) tau] < b) { b = cmnd[(size_t) tau]; best = tau; }
        }
        if (best <= 0) { aperiodicity = 1.0; return 0.0; }

        double bt = best;
        if (best > 1 && best < maxTau)
        {
            const double s0 = cmnd[(size_t) (best - 1)], s1 = cmnd[(size_t) best], s2 = cmnd[(size_t) (best + 1)];
            const double den = 2.0 * (2.0 * s1 - s2 - s0);
            if (std::abs (den) > 1e-12) bt = best + (s2 - s0) / den;
        }
        aperiodicity = cmnd[(size_t) best];
        return bt > 0.0 ? sr / bt : 0.0;
    }

    // mono in, contour out. Analyses at ~10 ms hop, decimating to ~16 kHz.
    inline Contour analyse (const float* input, int numSamples, double inputRate,
                            float minHz = 65.0f, float maxHz = 1000.0f, double workRate = 8000.0)
    {
        Contour c;
        if (numSamples < 2048 || inputRate <= 0.0) return c;

        // 8 kHz is ample for speech f0 (<1 kHz) and is ~8x cheaper than 16 kHz.
        // Melodies use 16 kHz (see analyseMelody) so leads up to C7 are resolved.
        const int factor = juce::jmax (1, (int) std::lround (inputRate / workRate));
        const double sr = inputRate / factor;

        std::vector<float> x;
        x.reserve ((size_t) (numSamples / factor + 1));
        {
            // 2.16: anti-alias before decimating. The old box-car average let harmonics
            // above the new Nyquist fold back (only ~6 dB down at 10 kHz). A centred,
            // zero-delay Blackman-windowed sinc keeps the timing exactly where it was
            // (note onsets are lined up with the beat) and halves the pitch error
            // (measured: median 1.2-1.9 -> 0.6-1.1 cents, worst 5% 6-10 -> 5-7 cents).
            const int half = 4 * factor;
            std::vector<float> h ((size_t) (2 * half + 1));
            const double fc = 0.45 / factor;
            double sum = 0.0;
            for (int k = -half; k <= half; ++k)
            {
                const double pi = juce::MathConstants<double>::pi;
                const double sinc = k == 0 ? 2.0 * fc : std::sin (2.0 * pi * fc * k) / (pi * k);
                const double w = 0.42 + 0.5 * std::cos (pi * k / half) + 0.08 * std::cos (2.0 * pi * k / half);
                h[(size_t) (k + half)] = (float) (sinc * w);
                sum += sinc * w;
            }
            for (auto& v : h) v = (float) (v / sum);
            for (int i = 0; i + factor <= numSamples; i += factor)
            {
                const int c = i + factor / 2;              // same centre as the old block average
                float acc = 0.0f;
                for (int k = -half; k <= half; ++k)
                {
                    const int j = c + k;
                    if (j >= 0 && j < numSamples) acc += h[(size_t) (k + half)] * input[j];
                }
                x.push_back (acc);
            }
        }
        const int n = (int) x.size();
        // 64 ms window at any working rate (a fixed 1024 cap silently raised the lowest
        // detectable pitch whenever the analysis ran faster than 16 kHz)
        const int W = juce::jmax (256, (int) (sr * 0.064));
        if (n < juce::jmax (1024, W)) return c;
        const int hop = juce::jmax (32, (int) (sr * 0.020));   // 20 ms hop
        const int minTau = juce::jmax (2, (int) (sr / maxHz));
        const int maxTau = juce::jmin (W - 1, (int) (sr / minHz));

        double tot = 0.0;
        for (int i = 0; i < n; ++i) tot += (double) x[i] * x[i];
        const double rmsAll = std::sqrt (tot / n);
        const double floorLvl = juce::jmax (1e-4, rmsAll * 0.12);

        c.hopSec = (double) hop / sr;
        // Each frame analyses W samples starting at s; its pitch belongs to the CENTRE
        // of that window. Stamping it at the window start put every note change
        // ~32 ms early - the learned melody (and so the vocal) ran ahead of the beat.
        c.t0 = 0.5 * W / sr;
        Workspace ws;
        ws.diff.reserve ((size_t) maxTau + 1);
        ws.cmnd.reserve ((size_t) maxTau + 1);
        for (int s = 0; s + W + maxTau < n; s += hop)
        {
            // Cancellable: a 2-minute capture takes a while, and the owner must be able
            // to stop this thread promptly (plugin removed, LISTEN pressed again).
            // Letting juce::Thread::stopThread() time out force-kills the thread, which
            // can die holding the allocator lock and freeze the host.
            if ((c.f0.size() & 31) == 0 && juce::Thread::currentThreadShouldExit())
                return {};

            double e = 0.0;
            for (int j = 0; j < W; ++j) e += (double) x[(size_t) (s + j)] * x[(size_t) (s + j)];
            const double rms = std::sqrt (e / W);

            float f = 0.0f;
            if (rms > floorLvl)
            {
                double ap = 1.0;
                const double hz = yinFrame (&x[(size_t) s], W, sr, minTau, maxTau, ap, ws);
                if (ap < 0.35 && hz >= minHz && hz <= maxHz) f = (float) hz;
            }
            c.f0.push_back (f);
        }
        c.medianSmooth (2);
        return c;
    }

    // The track's melody. Synth leads often climb above B5 (988 Hz); the speech
    // range limit of 1 kHz dropped those notes, so melodies are analysed at 16 kHz
    // up to 2.1 kHz (C7).
    inline Contour analyseMelody (const float* input, int numSamples, double inputRate)
    {
        return analyse (input, numSamples, inputRate, 65.0f, 2100.0f, 16000.0);
    }

    // Energy onsets: where a new note is articulated even if the pitch does not
    // change. Without this, a run of repeated same-pitch notes collapses into one
    // long note and the lyrics get swallowed into melisma.
    inline std::vector<double> detectOnsets (const float* x, int n, double rate,
                                             double minSepSec = 0.11)
    {
        std::vector<double> onsets;
        if (n < 4096 || rate <= 0.0) return onsets;

        const int hop = juce::jmax (64, (int) (rate * 0.010));   // 10 ms
        const int win = hop * 2;
        std::vector<double> env;
        env.reserve ((size_t) (n / hop + 1));
        for (int s2 = 0; s2 + win < n; s2 += hop)
        {
            if ((env.size() & 255) == 0 && juce::Thread::currentThreadShouldExit()) return {};
            double e = 0.0;
            for (int j = 0; j < win; ++j) e += (double) x[s2 + j] * x[s2 + j];
            env.push_back (std::sqrt (e / win));
        }
        if (env.size() < 8) return onsets;

        // half-wave rectified log-energy flux
        std::vector<double> flux ((size_t) env.size(), 0.0);
        for (size_t i = 1; i < env.size(); ++i)
        {
            const double a = std::log (env[i] + 1.0e-6), b = std::log (env[i - 1] + 1.0e-6);
            flux[i] = juce::jmax (0.0, a - b);
        }

        double mean = 0.0;
        for (auto v : flux) mean += v;
        mean /= (double) flux.size();
        double var = 0.0;
        for (auto v : flux) var += (v - mean) * (v - mean);
        const double sd = std::sqrt (var / (double) flux.size());
        const double thresh = mean + 1.2 * sd;

        const double hopSec = (double) hop / rate;
        double lastT = -1.0e9;
        for (size_t i = 1; i + 1 < flux.size(); ++i)
        {
            if (flux[i] > thresh && flux[i] >= flux[i - 1] && flux[i] >= flux[i + 1])
            {
                const double t = (double) i * hopSec + 0.5 * win / rate;   // window centre
                if (t - lastT >= minSepSec) { onsets.push_back (t); lastT = t; }
            }
        }
        return onsets;
    }

    // How long the input is actually audible (seconds), used to fit the lyrics.
    inline double audibleSeconds (const float* input, int numSamples, double rate)
    {
        if (numSamples <= 0 || rate <= 0.0) return 0.0;
        double tot = 0.0;
        for (int i = 0; i < numSamples; ++i) tot += (double) input[i] * input[i];
        const double thresh = juce::jmax (1e-4, std::sqrt (tot / numSamples) * 0.05);
        int last = 0;
        for (int i = numSamples - 1; i >= 0; --i)
            if (std::abs (input[i]) > thresh) { last = i; break; }
        return last / rate;
    }
}
