// ============================================================
//  VoiceEngine.h — Ancient Voices voice engine 1.1
//  Tully EDM Vibe
// ------------------------------------------------------------
//  Clean, click-free replacements for the block-based effects
//  in engine 1.0:
//
//    StreamingShifter  in-house pitch + formant shifter (2.0) with a fixed,
//                      reported latency (no raw/shifted splicing)
//    HardTune          YIN pitch tracker -> semitone correction
//    Doubler           two modulated taps, panned L/R
//    StereoEcho        feedback delay with cross-block state
//    Drift             slow random pitch wander (humanises)
//    StutterGate       tempo-synced slice repeat with fades
//    WarmDrive         gain-compensated parallel saturation
//    DelayLine         plain integer delay (dry/latency alignment)
//
//  Everything allocates in prepare() only.
// ============================================================
#pragma once

#include <JuceHeader.h>
#include <array>
#include <vector>
#include <memory>
#include <cmath>
#include <random>

namespace AV2
{

// ------------------------------------------------------------ helpers
class DelayLine
{
public:
    void prepare (int numChannels, int maxDelay)
    {
        size = juce::nextPowerOfTwo (maxDelay + 2);
        buf.setSize (numChannels, size);
        buf.clear();
        pos = 0;
    }
    void reset() { buf.clear(); pos = 0; }

    // y = x delayed by d samples (0 <= d < size), in place
    void process (juce::AudioBuffer<float>& b, int d)
    {
        const int n = b.getNumSamples(), nc = juce::jmin (b.getNumChannels(), buf.getNumChannels());
        const int mask = size - 1;
        for (int ch = 0; ch < nc; ++ch)
        {
            float* x = b.getWritePointer (ch);
            float* r = buf.getWritePointer (ch);
            int p = pos;
            for (int i = 0; i < n; ++i)
            {
                r[p] = x[i];
                x[i] = r[(p - d) & mask];
                p = (p + 1) & mask;
            }
        }
        pos = (pos + n) & mask;
    }

private:
    juce::AudioBuffer<float> buf;
    int size = 0, pos = 0;
};

// ------------------------------------------------------------ StreamingShifter
// In-house pitch + formant shifter (2.0; replaces Rubber Band). A phase vocoder
// (FFT N = 2048 at 44.1/48 kHz, 8x overlap) with the spectral envelope kept apart
// from the fine structure (cepstral smoothing):
//   Pitch   : the fine structure (the harmonics) moves by the pitch ratio, the
//             envelope (the formants) stays: the voice keeps its own timbre.
//   Formant : the pitch stays, the envelope is stretched by the formant ratio.
// Output = input, shifted, delayed by exactly getLatency() samples (one frame,
// plus any extra the caller asks for so several shifters line up). With no shift
// the frames pass unchanged, so it is transparent at 0.
class StreamingShifter
{
public:
    enum class Quality { Pitch, Formant };

    static int fftOrderFor (double sr) { return sr <= 50000.0 ? 11 : (sr <= 100000.0 ? 12 : 13); }
    // latency this engine needs at this rate: one FFT frame
    static int measureLatency (double sr, Quality) { return 1 << fftOrderFor (sr); }

    void prepare (double sr, int numChannels, int /*maxBlock*/, int latencySamples, Quality q)
    {
        sampleRate = sr;
        channels = juce::jlimit (1, kMaxCh, numChannels);
        quality = q;
        order = fftOrderFor (sr); N = 1 << order; hop = N / kOverlap; bins = N / 2 + 1;
        latency = juce::jmax (latencySamples, N);
        extra = latency - N;
        fft = std::make_unique<juce::dsp::FFT> (order);
        win.assign ((size_t) N, 0.0f);
        for (int i = 0; i < N; ++i) win[(size_t) i] = 0.5f - 0.5f * std::cos (juce::MathConstants<float>::twoPi * (float) i / (float) N);
        olaScale = 1.0f / (0.375f * (float) kOverlap);          // sum of hann^2 over the overlaps
        lifter = juce::jmax (8, (int) std::round (sr * 0.0011)); // envelope: quefrencies under 1.1 ms (formants, not harmonics)
        for (int c = 0; c < kMaxCh; ++c)
        {
            inFifo[c].assign ((size_t) N, 0.0f); outAcc[c].assign ((size_t) (2 * N), 0.0f);
            lastPhase[c].assign ((size_t) bins, 0.0f); sumPhase[c].assign ((size_t) bins, 0.0f);
            delay[c].assign ((size_t) (extra + 1), 0.0f);
        }
        frame.assign ((size_t) (2 * N), 0.0f); cep.assign ((size_t) (2 * N), 0.0f);
        mag.assign ((size_t) bins, 0.0f); freq.assign ((size_t) bins, 0.0f); env.assign ((size_t) bins, 1.0f);
        flatOut.assign ((size_t) bins, 0.0f); freqOut.assign ((size_t) bins, 0.0f); logEnv.assign ((size_t) bins, 0.0f); logMag.assign ((size_t) bins, 0.0f);
        reset();
    }

    void reset()
    {
        for (int c = 0; c < kMaxCh; ++c)
        {
            std::fill (inFifo[c].begin(), inFifo[c].end(), 0.0f); std::fill (outAcc[c].begin(), outAcc[c].end(), 0.0f);
            std::fill (lastPhase[c].begin(), lastPhase[c].end(), 0.0f); std::fill (sumPhase[c].begin(), sumPhase[c].end(), 0.0f);
            std::fill (delay[c].begin(), delay[c].end(), 0.0f);
        }
        fifoPos = 0; hopCount = 0; outRead = 0; delayPos = 0;
    }

    int getLatency() const noexcept { return latency; }
    int getUnderruns() const noexcept { return 0; }

    // in/out may alias. semis interpolated from start to end across the block.
    void process (const float* const* in, float* const* out, int numCh, int n,
                  float semisStart, float semisEnd, float formantSemis)
    {
        if (fft == nullptr) return;
        const int nc = juce::jmin (numCh, channels);
        const float warp = quality == Quality::Formant ? std::pow (2.0f, formantSemis / 12.0f) : 1.0f;
        for (int i = 0; i < n; ++i)
        {
            for (int c = 0; c < nc; ++c) inFifo[c][(size_t) fifoPos] = in[c][i];
            fifoPos = (fifoPos + 1) % N;
            if (++hopCount >= hop)
            {
                hopCount = 0;
                const float t = ((float) i + 0.5f) / (float) juce::jmax (1, n);
                const float semis = quality == Quality::Pitch ? semisStart + (semisEnd - semisStart) * t : 0.0f;
                processFrame (nc, std::pow (2.0f, semis / 12.0f), warp);
            }
            const int sz = 2 * N;
            for (int c = 0; c < nc; ++c)
            {
                float y = outAcc[c][(size_t) outRead];
                outAcc[c][(size_t) outRead] = 0.0f;
                if (extra > 0) { auto& d = delay[c]; d[(size_t) delayPos] = y; y = d[(size_t) ((delayPos + 1) % (extra + 1))]; }
                out[c][i] = y;
            }
            if (extra > 0) delayPos = (delayPos + 1) % (extra + 1);
            outRead = (outRead + 1) % sz;
        }
    }

private:
    static constexpr int kMaxCh = 8, kOverlap = 8, kEnvIters = 6;

    static float wrap (float p) { return p - juce::MathConstants<float>::twoPi * std::floor ((p + juce::MathConstants<float>::pi) / juce::MathConstants<float>::twoPi); }

    void processFrame (int nc, float ratio, float warp)
    {
        const bool identity = std::abs (ratio - 1.0f) < 1.0e-4f && std::abs (warp - 1.0f) < 1.0e-4f;
        const float twoPi = juce::MathConstants<float>::twoPi;
        const float expect = twoPi * (float) hop / (float) N;   // phase advance per hop of bin 1
        for (int c = 0; c < nc; ++c)
        {
            for (int i = 0; i < N; ++i) frame[(size_t) i] = inFifo[c][(size_t) ((fifoPos + i) % N)] * win[(size_t) i];
            std::fill (frame.begin() + N, frame.end(), 0.0f);
            fft->performRealOnlyForwardTransform (frame.data(), true);
            auto& lp = lastPhase[c]; auto& sp = sumPhase[c];
            if (identity)
            {
                for (int k = 0; k < bins; ++k)
                {
                    const float ph = std::atan2 (frame[(size_t) (2 * k + 1)], frame[(size_t) (2 * k)]);
                    lp[(size_t) k] = ph; sp[(size_t) k] = ph;   // a later shift continues from here
                }
            }
            else
            {
                // analysis: magnitude + true frequency (in bins) of every bin
                for (int k = 0; k < bins; ++k)
                {
                    const float re = frame[(size_t) (2 * k)], im = frame[(size_t) (2 * k + 1)];
                    const float ph = std::atan2 (im, re);
                    mag[(size_t) k] = std::sqrt (re * re + im * im);
                    const float dev = wrap (ph - lp[(size_t) k] - expect * (float) k);
                    lp[(size_t) k] = ph;
                    freq[(size_t) k] = (float) k + dev / expect;
                }
                // spectral envelope, "true envelope" style: smooth the log spectrum through its cepstrum, then
                // lift it to every harmonic peak and smooth again, a few times - the curve rides the harmonic
                // tops (a plain cepstral average sits under them and leaves the formants in the fine structure)
                for (int k = 0; k < bins; ++k) { logMag[(size_t) k] = std::log (mag[(size_t) k] + 1.0e-9f); logEnv[(size_t) k] = logMag[(size_t) k]; }
                for (int it = 0; it < kEnvIters; ++it)
                {
                    for (int k = 0; k < bins; ++k) { cep[(size_t) (2 * k)] = it == 0 ? logMag[(size_t) k] : juce::jmax (logMag[(size_t) k], logEnv[(size_t) k]); cep[(size_t) (2 * k + 1)] = 0.0f; }
                    fft->performRealOnlyInverseTransform (cep.data());
                    for (int q = lifter + 1; q < N - lifter; ++q) cep[(size_t) q] = 0.0f;
                    std::fill (cep.begin() + N, cep.end(), 0.0f);
                    fft->performRealOnlyForwardTransform (cep.data(), true);
                    for (int k = 0; k < bins; ++k) logEnv[(size_t) k] = cep[(size_t) (2 * k)];
                }
                for (int k = 0; k < bins; ++k) env[(size_t) k] = std::exp (logEnv[(size_t) k]);
                // move the fine structure by the pitch ratio
                std::fill (flatOut.begin(), flatOut.end(), 0.0f); std::fill (freqOut.begin(), freqOut.end(), 0.0f);
                for (int k = 0; k < bins; ++k)
                {
                    const int j = (int) std::lround ((float) k * ratio);
                    if (j < 0 || j >= bins) continue;
                    const float flat = mag[(size_t) k] / juce::jmax (1.0e-9f, env[(size_t) k]);
                    if (flat > flatOut[(size_t) j]) freqOut[(size_t) j] = freq[(size_t) k] * ratio;   // the strongest source sets the frequency
                    flatOut[(size_t) j] += flat;
                }
                // synthesis: fine structure x envelope (stretched by the formant ratio), accumulated phase
                for (int k = 0; k < bins; ++k)
                {
                    const float src = (float) k / warp;   // envelope read here: formants move up when warp > 1
                    float le;
                    if (src >= (float) (bins - 1)) le = logEnv[(size_t) (bins - 1)];
                    else { const int k0 = (int) src; const float u = src - (float) k0; le = logEnv[(size_t) k0] * (1.0f - u) + logEnv[(size_t) k0 + 1] * u; }
                    const float m = flatOut[(size_t) k] * std::exp (le);
                    const float f = flatOut[(size_t) k] > 0.0f ? freqOut[(size_t) k] : (float) k;
                    float& acc = sp[(size_t) k];
                    acc = wrap (acc + expect * f);
                    frame[(size_t) (2 * k)] = m * std::cos (acc); frame[(size_t) (2 * k + 1)] = m * std::sin (acc);
                }
            }
            fft->performRealOnlyInverseTransform (frame.data());
            auto& acc = outAcc[c];
            const int sz = (int) acc.size(), base = outRead + 1;   // heard N samples after it entered (see Mister Smooth)
            for (int i = 0; i < N; ++i) acc[(size_t) ((base + i) % sz)] += frame[(size_t) i] * win[(size_t) i] * olaScale;
        }
    }

    double sampleRate = 48000.0;
    int channels = 2, order = 11, N = 2048, hop = 256, bins = 1025, latency = 2048, extra = 0, lifter = 53;
    Quality quality = Quality::Pitch;
    std::unique_ptr<juce::dsp::FFT> fft;
    std::vector<float> win, frame, cep, mag, freq, env, flatOut, freqOut, logEnv, logMag;
    std::array<std::vector<float>, kMaxCh> inFifo, outAcc, lastPhase, sumPhase, delay;
    float olaScale = 1.0f / 3.0f;
    int fifoPos = 0, hopCount = 0, outRead = 0, delayPos = 0;
};

// ------------------------------------------------------------ HardTune
// YIN on a decimated mono copy of the input. Gives the semitone
// correction that snaps the sung pitch to the nearest note
// (chromatic), with a retune time for the glide.
class HardTune
{
public:
    void prepare (double sr)
    {
        sampleRate = sr;
        decim = juce::jmax (1, (int) std::round (sr / 16000.0));
        rate = sr / decim;
        win = 240;                       // 15 ms @ 16 kHz
        hist.assign ((size_t) (win * 3), 0.0f);
        diff.assign ((size_t) win, 0.0f);
        reset();
    }
    void reset()
    {
        std::fill (hist.begin(), hist.end(), 0.0f);
        hp = 0; acc = 0.0f; accN = 0; sinceHop = 0; correction = 0.0f; target = 0.0f; lp1 = lp2 = 0.0f;
    }
    void setRetuneMs (float ms) noexcept { retuneMs = juce::jmax (1.0f, ms); }

    // Push input (mono mix). Returns correction (semitones) to apply at the end of this block.
    float process (const float* mono, int n)
    {
        const float a = 0.25f;  // simple 2-pole LP before decimation
        for (int i = 0; i < n; ++i)
        {
            lp1 += a * (mono[i] - lp1);
            lp2 += a * (lp1 - lp2);
            acc += lp2; ++accN;
            if (accN == decim)
            {
                hist[(size_t) hp] = acc / (float) decim;
                hp = (hp + 1) % (int) hist.size();
                acc = 0.0f; accN = 0;
                if (++sinceHop >= 80) { sinceHop = 0; analyse(); }   // 5 ms hop
            }
        }
        const float k = 1.0f - std::exp (-(float) n / (float) (retuneMs * 0.001 * sampleRate));
        correction += k * (target - correction);
        return correction;
    }

private:
    void analyse()
    {
        const int W = win, N = (int) hist.size();
        const int tauMaxAll = juce::jmin (W - 1, (int) (rate / 75.0));
        const int base = hp + N - (W + tauMaxAll + 1);   // newest W + tauMax samples
        // energy gate
        double e = 0;
        for (int i = 0; i < W; ++i) { const float v = hist[(size_t) ((base + tauMaxAll + i) % N)]; e += v * v; }
        if (e / W < 1e-6) { target *= 0.9f; return; }

        const int tauMin = (int) (rate / 1000.0), tauMax = tauMaxAll;
        float running = 0.0f;
        diff[0] = 1.0f;
        int best = -1;
        for (int tau = 1; tau <= tauMax; ++tau)
        {
            double d = 0;
            for (int i = 0; i < W; ++i)
            {
                const float x = hist[(size_t) ((base + i) % N)] - hist[(size_t) ((base + i + tau) % N)];
                d += x * x;
            }
            running += (float) d;
            diff[(size_t) tau] = running > 0.0f ? (float) d * tau / running : 1.0f;
            if (tau >= tauMin && best < 0 && diff[(size_t) tau] < 0.15f)
            {
                // walk to the local minimum
                int t = tau;
                while (t + 1 <= tauMax)
                {
                    double d2 = 0;
                    for (int i = 0; i < W; ++i)
                    {
                        const float x = hist[(size_t) ((base + i) % N)] - hist[(size_t) ((base + i + t + 1) % N)];
                        d2 += x * x;
                    }
                    const float nd = (float) d2 * (t + 1) / (running + (float) d2);
                    if (nd >= diff[(size_t) t]) break;
                    running += (float) d2;
                    diff[(size_t) (t + 1)] = nd;
                    ++t;
                }
                best = t;
                break;
            }
        }
        if (best <= 0) return;   // unvoiced: hold
        // parabolic interpolation: one decimated sample is ~25 cents at 220 Hz
        auto dAt = [&] (int t)
        {
            double d = 0;
            for (int i = 0; i < W; ++i)
            {
                const float x = hist[(size_t) ((base + i) % N)] - hist[(size_t) ((base + i + t) % N)];
                d += x * x;
            }
            return d;
        };
        double tauF = best;
        if (best > 1 && best < tauMax)
        {
            const double a = dAt (best - 1), b = dAt (best), c = dAt (best + 1);
            const double den = a - 2.0 * b + c;
            if (den > 1e-12) tauF = best + 0.5 * (a - c) / den;
        }
        const double f0 = rate / tauF;
        const double midi = 69.0 + 12.0 * std::log2 (f0 / 440.0);
        target = (float) (std::round (midi) - midi);
    }

    std::vector<float> hist, diff;
    double sampleRate = 48000.0, rate = 16000.0;
    int decim = 3, win = 640, hp = 0, accN = 0, sinceHop = 0;
    float acc = 0.0f, correction = 0.0f, target = 0.0f, retuneMs = 8.0f, lp1 = 0.0f, lp2 = 0.0f;
};

// ------------------------------------------------------------ Doubler
class Doubler
{
public:
    void prepare (double sr, int maxBlock)
    {
        sampleRate = sr;
        size = juce::nextPowerOfTwo ((int) (0.08 * sr) + maxBlock);
        buf.setSize (2, size);
        reset();
    }
    void reset() { buf.clear(); pos = 0; ph[0] = 0.0; ph[1] = 0.37; }

    void process (juce::AudioBuffer<float>& b, float detune, float delayMs, float mix)
    {
        if (mix <= 0.0f) return;
        const int n = b.getNumSamples(), nc = b.getNumChannels(), mask = size - 1;
        // modulation depth for ~ (detune*120) cents of pitch wander at 0.3 / 0.23 Hz
        const double rates[2] = { 0.31, 0.23 };
        const double baseMs[2] = { juce::jmax (6.0, (double) delayMs), juce::jmax (9.0, delayMs * 1.6) };
        for (int i = 0; i < n; ++i)
        {
            const float inL = b.getSample (0, i), inR = b.getSample (nc > 1 ? 1 : 0, i);
            const float mono = 0.5f * (inL + inR);
            buf.setSample (0, pos, mono);
            float tap[2];
            for (int v = 0; v < 2; ++v)
            {
                const double cents = detune * 120.0;
                const double depth = (std::pow (2.0, cents / 1200.0) - 1.0) * sampleRate / (2.0 * juce::MathConstants<double>::pi * rates[v]);
                const double d = baseMs[v] * 0.001 * sampleRate + depth * (1.0 + std::sin (ph[v]));
                ph[v] += 2.0 * juce::MathConstants<double>::pi * rates[v] / sampleRate;
                const double rp = pos - d;
                const int i0 = (int) std::floor (rp);
                const float fr = (float) (rp - i0);
                const float a = buf.getSample (0, i0 & mask), c = buf.getSample (0, (i0 + 1) & mask);
                tap[v] = a + fr * (c - a);
            }
            b.setSample (0, i, inL + mix * tap[0]);
            if (nc > 1) b.setSample (1, i, inR + mix * tap[1]);
            pos = (pos + 1) & mask;
        }
        for (auto& p : ph) if (p > 1e6) p = std::fmod (p, 2.0 * juce::MathConstants<double>::pi);
        b.applyGain (1.0f / (1.0f + 0.5f * mix));
    }

private:
    juce::AudioBuffer<float> buf;
    double sampleRate = 48000.0, ph[2] = { 0.0, 0.37 };
    int size = 0, pos = 0;
};

// ------------------------------------------------------------ StereoEcho
class StereoEcho
{
public:
    void prepare (double sr)
    {
        sampleRate = sr;
        size = juce::nextPowerOfTwo ((int) (2.1 * sr));
        buf.setSize (2, size);
        reset();
    }
    void reset() { buf.clear(); pos = 0; lp[0] = lp[1] = 0.0f; }

    // timeMs: left time; right = time * spread. mix: wet level. fb: feedback.
    void process (juce::AudioBuffer<float>& b, float timeMs, float spread, float fb, float mix)
    {
        if (mix <= 0.0f) return;
        const int n = b.getNumSamples(), nc = b.getNumChannels(), mask = size - 1;
        const int dL = juce::jlimit (1, size - 1, (int) (timeMs * 0.001 * sampleRate));
        const int dR = juce::jlimit (1, size - 1, (int) (timeMs * spread * 0.001 * sampleRate));
        const float damp = 0.35f;
        for (int i = 0; i < n; ++i)
        {
            const float inL = b.getSample (0, i), inR = b.getSample (nc > 1 ? 1 : 0, i);
            float yL = buf.getSample (0, (pos - dL) & mask);
            float yR = buf.getSample (1, (pos - dR) & mask);
            lp[0] += damp * (yL - lp[0]); lp[1] += damp * (yR - lp[1]);
            buf.setSample (0, pos, inL + fb * lp[1]);    // cross-feed: ping-pong
            buf.setSample (1, pos, inR + fb * lp[0]);
            b.setSample (0, i, inL + mix * lp[0]);
            if (nc > 1) b.setSample (1, i, inR + mix * lp[1]);
            pos = (pos + 1) & mask;
        }
    }

private:
    juce::AudioBuffer<float> buf;
    double sampleRate = 48000.0;
    int size = 0, pos = 0;
    float lp[2] = {};
};

// ------------------------------------------------------------ Drift
// Smoothed random walk in semitones; feed into the shifter.
class Drift
{
public:
    void prepare (double sr) { sampleRate = sr; reset(); }
    void reset() { value = 0.0f; target = 0.0f; countdown = 0; }
    float next (int n, float depthSemis)
    {
        if (depthSemis <= 0.0f) { value *= 0.9f; return value; }
        countdown -= n;
        if (countdown <= 0)
        {
            countdown = (int) (sampleRate * (0.18 + 0.25 * rng.nextFloat()));
            target = (rng.nextFloat() * 2.0f - 1.0f) * depthSemis;
        }
        const float k = 1.0f - std::exp (-(float) n / (float) (0.12 * sampleRate));
        value += k * (target - value);
        return value;
    }
private:
    juce::Random rng { 12345 };
    double sampleRate = 48000.0;
    float value = 0.0f, target = 0.0f;
    int countdown = 0;
};

// ------------------------------------------------------------ StutterGate
// 1/16-note slices; every 2nd slice of each beat repeats the slice before it.
class StutterGate
{
public:
    void prepare (double sr)
    {
        sampleRate = sr;
        hist.setSize (2, juce::nextPowerOfTwo ((int) (sr * 1.2)));
        reset();
    }
    void reset() { hist.clear(); pos = 0; samplesDone = 0; }

    void process (juce::AudioBuffer<float>& b, double bpm, float amount)
    {
        if (amount <= 0.0f) return;
        const int n = b.getNumSamples(), nc = juce::jmin (2, b.getNumChannels()), mask = hist.getNumSamples() - 1;
        const int slice = juce::jmax (64, (int) (sampleRate * 60.0 / juce::jlimit (60.0, 200.0, bpm) / 4.0));
        const int fade = juce::jmin (slice / 4, (int) (0.003 * sampleRate));
        for (int i = 0; i < n; ++i)
        {
            const long s = samplesDone + i;
            const int k = (int) ((s / slice) % 4);
            const int inSlice = (int) (s % slice);
            const bool repeat = (k == 1 || k == 3);
            // envelope: fade at both edges of a repeated slice and at its neighbours' joins
            float env = 1.0f;
            if (inSlice < fade) env = (float) inSlice / (float) fade;
            else if (inSlice > slice - fade) env = (float) (slice - inSlice) / (float) fade;
            for (int ch = 0; ch < nc; ++ch)
            {
                const float x = b.getSample (ch, i);
                hist.setSample (ch, pos, x);
                if (repeat)
                {
                    const float r = hist.getSample (ch, (pos - slice) & mask);
                    const float y = r * env;
                    b.setSample (ch, i, x * (1.0f - amount) + y * amount);
                }
                else
                    b.setSample (ch, i, x * (1.0f - amount + amount * env));
            }
            pos = (pos + 1) & mask;
        }
        samplesDone += n;
    }
private:
    juce::AudioBuffer<float> hist;
    double sampleRate = 48000.0;
    int pos = 0;
    long samplesDone = 0;
};

// ------------------------------------------------------------ WarmDrive
// Parallel tanh saturation, level compensated, with a low-pass on the
// saturated path so the added harmonics stay warm instead of fizzy.
class WarmDrive
{
public:
    void prepare (double sr, int numChannels)
    {
        sampleRate = sr;
        filters.clear();
        for (int i = 0; i < numChannels * 2; ++i) filters.emplace_back();
        setTone (5000.0f);
        reset();
    }
    void reset() { for (auto& f : filters) f.reset(); }
    void setTone (float hz)
    {
        hz = juce::jlimit (1500.0f, 12000.0f, hz);
        if (std::abs (hz - toneHz) < 1.0f) return;
        toneHz = hz;
        auto c = juce::dsp::IIR::Coefficients<float>::makeLowPass (sampleRate, hz, 0.6f);
        for (auto& f : filters) f.coefficients = c;
    }
    // amount 0..1
    void process (juce::AudioBuffer<float>& b, float amount)
    {
        if (amount <= 0.001f) return;
        amount = juce::jlimit (0.0f, 1.0f, amount);
        const float drive = 1.0f + amount * 7.0f;
        const float norm = 1.0f / std::tanh (drive * 0.5f);   // keep ~-6 dBFS peaks at similar level
        const float wet = juce::jlimit (0.0f, 0.85f, 0.25f + amount * 0.9f);
        const int n = b.getNumSamples();
        for (int ch = 0; ch < b.getNumChannels(); ++ch)
        {
            float* x = b.getWritePointer (ch);
            auto& f1 = filters[(size_t) (ch * 2)];
            auto& f2 = filters[(size_t) (ch * 2 + 1)];
            for (int i = 0; i < n; ++i)
            {
                const float s = std::tanh (x[i] * drive) * norm * 0.5f;
                const float t = f2.processSample (f1.processSample (s));
                x[i] = x[i] * (1.0f - wet) + t * wet;
            }
        }
    }
private:
    std::vector<juce::dsp::IIR::Filter<float>> filters;
    double sampleRate = 48000.0;
    float toneHz = -1.0f;
};

} // namespace AV2
