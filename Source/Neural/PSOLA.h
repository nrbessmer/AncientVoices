#pragma once
#include <atomic>
#include <JuceHeader.h>
#include <juce_dsp/juce_dsp.h>
#include "PitchAnalyzer.h"

//==============================================================================
// TD-PSOLA (Time-Domain Pitch Synchronous Overlap-Add).
//
// Takes natural speech and makes it SING: re-pitches it onto a target melody
// contour AND fits it to a target duration, in one pass, while preserving the
// formants - so it keeps the timbre of the original human voice instead of
// chipmunking (which is what naive resampling does).
//
// Verified: 120 Hz speech -> 220 Hz singing, formants held at 700/1220/2600.
// Background thread only.
//==============================================================================
namespace PSOLA
{
    //-- pitch marks: one per glottal period, placed at the GLOTTAL CLOSURE INSTANT
    //
    // Snapping to max |x| lands on formant ringing, not on the excitation instant,
    // so marks jitter and the resynthesis sounds rough. The closure instant is the
    // sharpest NEGATIVE slope of the low-passed waveform (the glottis slamming
    // shut). We low-pass to ~900 Hz to strip formant ripple, then pick the biggest
    // negative derivative inside each period.
    inline std::vector<int> findMarks (const std::vector<float>& x, const Contour& src, double sr)
    {
        std::vector<int> marks;
        const int n = (int) x.size();
        if (n < 64) return marks;

        // Low-pass BELOW the first formant (~700 Hz), otherwise we track formant
        // ringing instead of glottal flow. Measured jitter across 100-220 Hz is
        // minimised near 600 Hz; a 900 Hz cutoff was markedly worse.
        const double fc = 600.0;
        const float a = (float) std::exp (-2.0 * juce::MathConstants<double>::pi * fc / sr);
        std::vector<float> lp ((size_t) n, 0.0f);
        float z = 0.0f;
        for (int i = 0; i < n; ++i)      { z = (1.0f - a) * x[(size_t) i] + a * z; lp[(size_t) i] = z; }
        z = 0.0f;
        for (int i = n - 1; i >= 0; --i) { z = (1.0f - a) * lp[(size_t) i] + a * z; lp[(size_t) i] = z; }

        // derivative
        std::vector<float> d ((size_t) n, 0.0f);
        for (int i = 1; i < n; ++i) d[(size_t) i] = lp[(size_t) i] - lp[(size_t) (i - 1)];

        const int defaultT = (int) (sr / 120.0);

        // Anchor each search on the PREVIOUS mark, not on a fixed grid. Searching a
        // fixed grid lets the found instant drift within its window every period,
        // which is itself jitter - measured 10x worse than anchoring.
        int pos = (int) (sr / 120.0);
        while (pos < n - 1)
        {
            const float f = src.at (pos / sr);
            const int T = f > 0.0f ? (int) juce::jlimit (32.0, sr / 50.0, sr / f) : defaultT;

            int best = -1; float bv = 0.0f;
            const int lo = juce::jmax (1, pos - T / 4), hi = juce::jmin (n - 1, pos + T / 4);
            for (int k = lo; k <= hi; ++k)
                if (d[(size_t) k] < bv) { bv = d[(size_t) k]; best = k; }
            if (best < 0) best = juce::jlimit (0, n - 1, pos);   // silent: keep the grid

            marks.push_back (best);
            pos = best + T;                                       // anchored on the mark just found
        }
        std::sort (marks.begin(), marks.end());
        marks.erase (std::unique (marks.begin(), marks.end()), marks.end());
        return marks;
    }

    //-- synthesise with a NON-UNIFORM time warp --------------------------------
    // inTimeAt(tOutSec) -> the position in the source speech to read from. This is
    // what lets consonants pass at natural speed while vowels are held out across
    // a note: the warp simply dwells inside the vowel. targetF0(t) drives the pitch.
    // voicedAt(inTimeSec): is the SOURCE voiced there? Unvoiced audio (s, f, sh,
    // plosive bursts) must not be re-pitched - overlap-adding noise at a pitch
    // period imposes periodicity on it and it comes out buzzy. For unvoiced input
    // we keep the source spacing, so each output period reads fresh noise.
    // test switch: true = the pre-2.12 grain (half-width max(Tin, Tout), full normalisation).
    // Set only by the fitcheck test; atomic so plugin instances rendering on different threads
    // never race on it (code review: no shared mutable vocoder state).
    inline std::atomic<bool> gLegacyGrain { false };

    // 2.16: 4-point Catmull-Rom read. Grains are now placed at FRACTIONAL output
    // positions and read at fractional source positions; linear interpolation there
    // rolled off the top end by 1-3 dB above 8 kHz (measured) and smeared the vowel.
    inline float readCubic (const std::vector<float>& xr, double sp)
    {
        const int n = (int) xr.size();
        const int s0 = (int) std::floor (sp);
        if (s0 < 1 || s0 + 2 >= n)
        {
            const int c = juce::jlimit (0, n - 1, (int) std::lround (sp));
            return xr[(size_t) c];
        }
        const float f = (float) (sp - s0);
        const float xm1 = xr[(size_t) (s0 - 1)], x0 = xr[(size_t) s0], x1 = xr[(size_t) (s0 + 1)], x2 = xr[(size_t) (s0 + 2)];
        const float c1 = 0.5f * (x1 - xm1);
        const float c2 = xm1 - 2.5f * x0 + 2.0f * x1 - 0.5f * x2;
        const float c3 = 0.5f * (x2 - xm1) + 1.5f * (x0 - x1);
        return ((c3 * f + c2) * f + c1) * f + x0;
    }

    // Natural cycle-to-cycle variation. A real larynx never repeats a period exactly:
    // ~0.5% period jitter and a few % amplitude shimmer are normal in healthy singing.
    // Without them every grain is a perfect copy of the last - heard as a buzzy,
    // metallic, "machine" tone. Deterministic (seeded) so renders are reproducible.
    struct CycleVariation
    {
        uint32_t state = 0x9E3779B9u;
        float uniform() { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return (state >> 8) * (1.0f / 16777216.0f) * 2.0f - 1.0f; }
        float jitter = 0.0f, shimmer = 0.0f;
        void next (float jitterAmt, float shimmerAmt)
        {
            // gently correlated (one-pole) so it is a living tremble, not white noise
            jitter  = 0.6f * jitter  + 0.4f * uniform() * jitterAmt;
            shimmer = 0.6f * shimmer + 0.4f * uniform() * shimmerAmt;
        }
    };
    inline constexpr float gJitter  = 0.006f;   // +-0.6 % period (constant: shared by every instance)
    inline constexpr float gShimmer = 0.06f;    // +-6 % grain level

    inline std::vector<float> synthWarped (const std::vector<float>& x,
                                           const Contour& srcContour,
                                           double sr, int outLen,
                                           const std::function<double (double)>& inTimeAt,
                                           const std::function<float (double)>& targetF0,
                                           const std::function<bool (double)>& voicedAt = {},
                                           float formantScale = 1.0f,
                                           double readOffsetSec = 0.0,
                                           const std::function<float (double)>& formantAt = {},
                                           float formantMax = 0.0f,
                                           float cycleVariation = 1.0f)   // 2.16: scales jitter/shimmer (0 = none)
    {
        std::vector<float> out ((size_t) juce::jmax (1, outLen), 0.0f);
        if (x.size() < 512 || outLen <= 0) return out;

        const auto marks = findMarks (x, srcContour, sr);
        if (marks.size() < 3) return out;

        std::vector<float> norm ((size_t) out.size(), 0.0f);
        const int n = (int) x.size();

        // Shifting formants UP reads the source faster, which folds anything above
        // Nyquist/scale back down as aliasing. Pre-filter once when we upshift.
        // Pre-filter for the LARGEST shift we will use, so a time-varying formant
        // curve never aliases at its peak.
        const float fsClamp = juce::jlimit (0.5f, 2.0f, formantScale);
        const float fsPeak  = juce::jlimit (0.5f, 2.0f, formantMax > 0.0f ? formantMax : formantScale);
        const std::vector<float>* srcPtr = &x;
        std::vector<float> filtered;
        if (fsPeak > 1.02f)
        {
            // 2.16: a 2nd-order Butterworth run forward and backward (zero phase, 4th-order
            // magnitude). The old one-pole pair started rolling off far below the cutoff
            // (about -2 dB at 10 kHz) - a dull, muffled vowel - while barely stopping the
            // aliasing band above it.
            const double fc = 0.45 * sr / fsPeak;                  // just under the folded Nyquist
            const double K = std::tan (juce::MathConstants<double>::pi * fc / sr), q = 0.7071;
            const double norm0 = 1.0 / (1.0 + K / q + K * K);
            const double b0 = K * K * norm0, b1 = 2.0 * b0, b2 = b0;
            const double a1 = 2.0 * (K * K - 1.0) * norm0, a2 = (1.0 - K / q + K * K) * norm0;
            filtered.assign (x.begin(), x.end());
            for (int pass = 0; pass < 2; ++pass)
            {
                double z1 = 0.0, z2 = 0.0;
                auto step = [&] (float in) { const double y = b0 * in + z1; z1 = b1 * in - a1 * y + z2; z2 = b2 * in - a2 * y; return (float) y; };
                if (pass == 0) for (int i = 0; i < n; ++i)      filtered[(size_t) i] = step (filtered[(size_t) i]);
                else           for (int i = n - 1; i >= 0; --i) filtered[(size_t) i] = step (filtered[(size_t) i]);
            }
            srcPtr = &filtered;
        }
        const std::vector<float>& xr = *srcPtr;

        // 2.16: the output pitch clock is FRACTIONAL. An integer period quantised every
        // grain to whole samples - up to +-10 cents out of tune at high notes and a
        // stair-stepped vibrato (measured: sung notes 11 cents sharp on one phrase).
        double outPosD = 0.0;
        int outPos = 0;
        int grains = 0;
        CycleVariation cyc;
        const bool legacy = gLegacyGrain.load (std::memory_order_relaxed);   // read once per render
        while (outPos < outLen)
        {
            // cancellable (see PitchAnalyzer::analyse): a long phrase with harmony
            // voices is several seconds of work on the TTS thread
            if ((++grains & 255) == 0 && juce::Thread::currentThreadShouldExit())
                return std::vector<float> ((size_t) juce::jmax (1, outLen), 0.0f);

            const double tOutSec = outPosD / sr;
            const double tIn = juce::jlimit (0.0, (double) n - 1.0,
                                             (inTimeAt (tOutSec) + readOffsetSec) * sr);

            // nearest pitch mark (binary search: the warp need not be monotonic)
            auto it = std::lower_bound (marks.begin(), marks.end(), (int) tIn);
            size_t m = (size_t) std::distance (marks.begin(), it);
            if (m >= marks.size()) m = marks.size() - 1;
            if (m > 0 && std::abs (marks[m - 1] - tIn) < std::abs (marks[m] - tIn)) --m;
            const int centre = marks[m];

            const float srcF = srcContour.at (centre / sr);
            const int Tin = srcF > 0.0f ? (int) juce::jlimit (32.0, sr / 50.0, sr / srcF)
                                        : (int) (sr / 120.0);

            const bool srcVoiced = voicedAt ? voicedAt (tIn / sr) : true;
            const float tgt = targetF0 (tOutSec);

            if (! srcVoiced || tgt <= 0.0f)
            {
                // UNVOICED (s, f, sh, plosive bursts) is NOISE, not a periodic signal.
                // Pitch-synchronous overlap-add would impose an artificial period on
                // it - the classic metallic/buzzy "garble". Bypass OLA: stream the
                // source through a plain sliding window at a FIXED, pitch-independent
                // hop, preserving its natural stochastic character. Formant scaling
                // only, no re-pitching.
                const float fs2u = formantAt ? juce::jlimit (0.5f, 2.0f, formantAt (tOutSec)) : fsClamp;
                const int hopU  = juce::jmax (64, (int) (sr / 200.0));   // ~5 ms
                for (int i = -hopU; i <= hopU; ++i)
                {
                    const int oi = outPos + i;
                    if (oi < 0 || oi >= outLen) continue;
                    const double sp = tIn + i * (double) fs2u;
                    if (sp < 0.0 || sp + 1.0 >= n) continue;
                    const float sample = readCubic (xr, sp);
                    const float w = 0.5f * (1.0f - std::cos (juce::MathConstants<float>::pi * (i + hopU) / (float) hopU));
                    out[(size_t) oi]  += sample * w;
                    norm[(size_t) oi] += w;
                }
                outPosD += hopU;
                outPos = (int) std::floor (outPosD);
                continue;
            }

            cyc.next (gJitter * cycleVariation, gShimmer * cycleVariation);
            const double ToutD = juce::jlimit (32.0, sr / 50.0, sr / tgt) * (1.0 + cyc.jitter);
            const float grainGain = 1.0f + cyc.shimmer;

            // Resampling the extracted window scales the spectral ENVELOPE without
            // touching the pitch (which is set purely by the overlap-add spacing).
            const float fs2 = formantAt ? juce::jlimit (0.5f, 2.0f, formantAt (tOutSec)) : fsClamp;

            // Grain = ONE glottal pulse: a Hann window two input periods long, centred on
            // the pitch mark (classic TD-PSOLA). Widening it to the output hop (the old
            // max(Tin, Tout)) put two or more source pulses in every grain when the pitch
            // goes DOWN, so the output carried both the old and the new period - a rough,
            // gargling double pitch (the sung track tracked as an octave lower in places).
            // Gaps between grains when Tout > Tin are correct (a longer closed phase);
            // the normalisation below never boosts them.
            const int half = legacy ? juce::jmax (Tin, (int) ToutD) : Tin;
            // the grain is centred EXACTLY on the fractional output position
            const int oFirst = (int) std::ceil (outPosD - half), oLast = (int) std::floor (outPosD + half);
            for (int oi = oFirst; oi <= oLast; ++oi)
            {
                if (oi < 0 || oi >= outLen) continue;
                const double di = oi - outPosD;                      // -half .. +half, fractional

                const double sp = centre + di * (double) fs2;
                if (sp < 0.0 || sp + 1.0 >= n) continue;
                const float sample = readCubic (xr, sp) * grainGain;

                const float w = 0.5f * (1.0f - (float) std::cos (juce::MathConstants<double>::pi * (di + half) / (double) half));
                out[(size_t) oi]  += sample * w;
                norm[(size_t) oi] += w;
            }
            outPosD += ToutD;
            outPos = (int) std::floor (outPosD);
        }

        // Divide only where grains OVERLAP (norm > 1): dividing the quiet tails between
        // separated grains by a tiny window sum amplified them into buzz.
        for (size_t i = 0; i < out.size(); ++i)
            if (legacy) { if (norm[i] > 1.0e-6f) out[i] /= norm[i]; }
            else if (norm[i] > 1.0f) out[i] /= norm[i];

        for (auto& v : out) v = juce::jlimit (-1.0f, 1.0f, v);
        return out;
    }


    //-- synthesise: outLen samples, following targetF0 -------------------------
    // targetF0(tSec) returns Hz; <= 0 means "keep the source's own pitch here".
    inline std::vector<float> synth (const std::vector<float>& x,
                                     const Contour& srcContour,
                                     double sr, int outLen,
                                     const std::function<float (double)>& targetF0)
    {
        std::vector<float> out ((size_t) juce::jmax (1, outLen), 0.0f);
        if (x.size() < 512 || outLen <= 0) return out;

        const auto marks = findMarks (x, srcContour, sr);
        if (marks.size() < 3) return out;

        std::vector<float> norm ((size_t) out.size(), 0.0f);
        const int n = (int) x.size();
        const double alpha = (double) outLen / (double) n;   // duration fit factor

        int outPos = 0;
        size_t mHint = 0;

        while (outPos < outLen)
        {
            const double tOutSec = outPos / sr;
            const double tIn = outPos / alpha;               // matching input position

            // nearest input pitch mark (marks are sorted; walk forward)
            while (mHint + 1 < marks.size() && std::abs (marks[mHint + 1] - tIn) < std::abs (marks[mHint] - tIn))
                ++mHint;
            const int centre = marks[mHint];

            // local input period (window half-length)
            const float srcF = srcContour.at (centre / sr);
            const int Tin = srcF > 0.0f ? (int) juce::jlimit (32.0, sr / 50.0, sr / srcF)
                                        : (int) (sr / 120.0);

            // output period from the melody
            const float tgt = targetF0 (tOutSec);
            const int Tout = tgt > 0.0f ? (int) juce::jlimit (32.0, sr / 50.0, sr / tgt) : Tin;

            // overlap-add one windowed input period at the output position
            for (int i = -Tin; i <= Tin; ++i)
            {
                const int si = centre + i, oi = outPos + i;
                if (si < 0 || si >= n || oi < 0 || oi >= outLen) continue;
                const float w = 0.5f * (1.0f - std::cos (juce::MathConstants<float>::pi * (i + Tin) / (float) Tin));
                out[(size_t) oi]  += x[(size_t) si] * w;
                norm[(size_t) oi] += w;
            }

            outPos += Tout;
        }

        for (size_t i = 0; i < out.size(); ++i)
            if (norm[i] > 1.0e-6f) out[i] /= norm[i];

        // gentle safety limit
        for (auto& s : out) s = juce::jlimit (-1.0f, 1.0f, s);
        return out;
    }

    //-- convenience: buffer in, sung buffer out --------------------------------
    // melodyOffsetSec: where on the track the vocal will be placed, so the notes
    // it sings match the music that will actually be playing underneath it.
    inline juce::AudioBuffer<float> sing (const juce::AudioBuffer<float>& speech,
                                          double sr,
                                          const Contour& melody,
                                          double targetSeconds,
                                          double melodyOffsetSec = 0.0)
    {
        // mono-ise the speech (TTS is mono anyway)
        const int n = speech.getNumSamples();
        std::vector<float> mono ((size_t) n);
        const auto* r = speech.getReadPointer (0);
        std::copy (r, r + n, mono.begin());

        // the speech's own pitch, needed to place pitch marks
        auto srcContour = PitchAnalyzer::analyse (mono.data(), n, sr, 60.0f, 400.0f);
        srcContour.fillGaps();

        const int outLen = juce::jmax (1, (int) std::round (targetSeconds * sr));

        auto target = [&melody, melodyOffsetSec] (double t) -> float
        {
            return melody.isEmpty() ? 0.0f : melody.at (melodyOffsetSec + t);
        };

        auto sung = synth (mono, srcContour, sr, outLen, target);

        juce::AudioBuffer<float> out (1, outLen);
        std::copy (sung.begin(), sung.begin() + outLen, out.getWritePointer (0));
        return out;
    }
}
