/*
  ==============================================================================
    VocalScribe - VoiceFX.h          (4.0 voice characters)
    (c)(p) 2026 Tully EDM Vibe  -  info@tullyedmvibe.com

    Turns the neural singer's vocal into a character. The singer's exact pitch curve
    is known, so the vocal is analysed with WORLD (M. Morise, BSD licence) using that
    pitch - no pitch tracking - and rebuilt changed:

      formant   the spectral envelope is scaled: >1 a smaller throat (diva, kid,
                chipmunk), <1 a bigger one (baritone, giant, monster)
      breath    air added to the voice above ~400 Hz;  whisper: no voicing at all
      robot     pitch locked dead-flat onto the notes, a pure buzz
      hard tune pitch snapped onto the notes with an instant glide
      layers    extra voices, detuned, delayed, each its own throat (double, choir)
      octaves   an octave below / above, mixed under the lead
      warble    fast pitch wobble
    and, without WORLD:
      vocoder   a synth (saw, or square for the talk box) shaped by the vocal's bands
      radio     band-limited and driven
  ==============================================================================
*/
#pragma once
#include <JuceHeader.h>
#include <vector>
#include <cmath>
#include <algorithm>
#include "world/world/cheaptrick.h"
#include "world/world/d4c.h"
#include "world/world/synthesis.h"

namespace VoiceFX
{
    struct Fx
    {
        float formant = 1.0f;
        float pitchSemis = 0.0f;       // the lead moved by this much after singing (chipmunk: +12)
        float breath = 0.0f;           // 0..1
        bool  whisper = false;
        bool  robot = false, hardTune = false;
        int   vocoder = 0;             // 0 off, 1 synth vocoder, 2 talk box
        int   layers = 0;              // 1 = double, 3 = choir
        bool  whisperLayers = false;   // the layers whisper (ghost choir)
        float octaveDown = 0.0f, octaveUp = 0.0f;
        float warbleHz = 0.0f, warbleSemis = 0.0f;
        bool  radio = false;
        float drive = 0.0f;
        bool needsWorld() const { return std::abs (formant - 1.0f) > 0.001f || pitchSemis != 0 || breath > 0 || whisper || robot || hardTune || layers > 0
                                         || octaveDown > 0 || octaveUp > 0 || warbleSemis > 0; }
        bool active() const { return needsWorld() || vocoder > 0 || radio || drive > 0; }
    };

    struct NoteSpan { double start, end; float hz; };

    namespace detail
    {
        struct Biquad
        {
            double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
            void set (double sr, double f, double q, int type)   // 0 band-pass, 1 low-pass, 2 high-pass (RBJ)
            {
                const double w = 2.0 * juce::MathConstants<double>::pi * juce::jlimit (10.0, sr * 0.45, f) / sr;
                const double al = std::sin (w) / (2.0 * q), c = std::cos (w), a0 = 1.0 + al;
                if (type == 0)      { b0 = al; b1 = 0; b2 = -al; }
                else if (type == 1) { b0 = (1 - c) * 0.5; b1 = 1 - c; b2 = (1 - c) * 0.5; }
                else                { b0 = (1 + c) * 0.5; b1 = -(1 + c); b2 = (1 + c) * 0.5; }
                a1 = -2.0 * c; a2 = 1.0 - al;
                b0 /= a0; b1 /= a0; b2 /= a0; a1 /= a0; a2 /= a0;
            }
            inline double run (double x) { const double y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; }
        };

        inline double polyBlep (double t, double dt)
        {
            if (t < dt)       { t /= dt; return t + t - t * t - 1.0; }
            if (t > 1.0 - dt) { t = (t - 1.0) / dt; return t * t + t + t + 1.0; }
            return 0.0;
        }

        // the melody note sounding at time t (the last one before it in a rest; 0 before the first)
        inline float noteAt (const std::vector<NoteSpan>& notes, double t)
        {
            float hz = notes.empty() ? 0.0f : notes.front().hz;
            for (auto& n : notes) { if (n.start > t) break; hz = n.hz; }
            return hz;
        }
    }

    //==========================================================================
    // the synth vocoder / talk box: the vocal's band levels shape a synth playing the notes
    //==========================================================================
    inline void vocode (std::vector<double>& y, double sr, const std::vector<NoteSpan>& notes, int kind)
    {
        using namespace detail;
        const int n = (int) y.size();
        const int B = kind == 2 ? 14 : 24;
        const double lo = kind == 2 ? 200.0 : 120.0, hi = kind == 2 ? 7000.0 : 8000.0, q = kind == 2 ? 3.0 : 7.0;
        // carrier: the notes, with a 12 ms glide between them
        std::vector<double> car ((size_t) n);
        double ph1 = 0, ph2 = 0, hz = detail::noteAt (notes, 0.0);
        const double glide = 1.0 - std::exp (-1.0 / (0.012 * sr));
        for (int i = 0; i < n; ++i)
        {
            const double target = detail::noteAt (notes, i / sr);
            if (target > 0) hz += (target - hz) * glide;
            const double dt1 = hz / sr, dt2 = hz * 1.0045 / sr;
            ph1 += dt1; ph1 -= std::floor (ph1); ph2 += dt2; ph2 -= std::floor (ph2);
            double s;
            if (kind == 2)   // talk box: a square with a soft edge
            {
                auto sq = [&] (double ph, double dt) { double v = ph < 0.5 ? 1.0 : -1.0; v += polyBlep (ph, dt); double p2 = ph + 0.5; p2 -= std::floor (p2); v -= polyBlep (p2, dt); return v; };
                s = sq (ph1, dt1);
            }
            else              // vocoder: two detuned saws
                s = 0.5 * ((2 * ph1 - 1) - polyBlep (ph1, dt1)) + 0.5 * ((2 * ph2 - 1) - polyBlep (ph2, dt2));
            car[(size_t) i] = s;
        }
        std::vector<double> out ((size_t) n, 0.0);
        const double att = 1.0 - std::exp (-1.0 / (0.003 * sr)), rel = 1.0 - std::exp (-1.0 / (0.030 * sr));
        for (int b = 0; b < B; ++b)
        {
            const double f = lo * std::pow (hi / lo, (b + 0.5) / B);
            Biquad m1, m2, c1, c2;
            m1.set (sr, f, q, 0); m2.set (sr, f, q, 0); c1.set (sr, f, q, 0); c2.set (sr, f, q, 0);
            double env = 0, cenv = 0;
            const double cs = 1.0 - std::exp (-1.0 / (0.020 * sr));
            for (int i = 0; i < n; ++i)
            {
                const double a = std::abs (m2.run (m1.run (y[(size_t) i])));
                env += (a - env) * (a > env ? att : rel);
                const double c = c2.run (c1.run (car[(size_t) i]));
                cenv += (std::abs (c) - cenv) * cs;   // the synth's own level in this band: flattened, so the voice sets the tone
                out[(size_t) i] += c / (cenv + 1e-3) * env * 0.25;
            }
        }
        // the s, t and f sounds pass straight through so the words stay clear
        Biquad h1, h2; h1.set (sr, 4500.0, 0.707, 2); h2.set (sr, 4500.0, 0.707, 2);
        for (int i = 0; i < n; ++i) out[(size_t) i] = out[(size_t) i] * (kind == 2 ? 9.0 : 6.0) + 0.6 * h2.run (h1.run (y[(size_t) i]));
        y.swap (out);
    }

    //==========================================================================
    // apply: audio is the mono vocal at sr; f0 is the singer's pitch curve (Hz, one value per `hop` samples)
    //==========================================================================
    inline void apply (juce::AudioBuffer<float>& audio, double sr, const std::vector<float>& f0In, int hop,
                       const std::vector<NoteSpan>& notes, const Fx& fx)
    {
        if (! fx.active()) return;
        const int n = audio.getNumSamples();
        if (n < (int) (0.1 * sr) || f0In.empty()) return;
        std::vector<double> x ((size_t) n);
        for (int i = 0; i < n; ++i) x[(size_t) i] = audio.getSample (0, i);
        std::vector<double> y = x;

        if (fx.needsWorld())
        {
            const double fp = 5.0;   // ms
            const int nf = (int) (n / (sr * fp / 1000.0)) + 1;
            std::vector<double> tpos ((size_t) nf), f0w ((size_t) nf);
            for (int i = 0; i < nf; ++i)
            {
                const double t = i * fp / 1000.0, k = t * sr / hop;
                const int k0 = juce::jlimit (0, (int) f0In.size() - 1, (int) k), k1 = juce::jmin ((int) f0In.size() - 1, k0 + 1);
                const double w = juce::jlimit (0.0, 1.0, k - k0);
                tpos[(size_t) i] = t;
                f0w[(size_t) i] = juce::jmax (40.0, (double) f0In[(size_t) k0] * (1 - w) + (double) f0In[(size_t) k1] * w);
            }
            CheapTrickOption co; InitializeCheapTrickOption ((int) sr, &co);
            co.f0_floor = 71.0; co.fft_size = GetFFTSizeForCheapTrick ((int) sr, &co);
            const int fft = co.fft_size, nb = fft / 2 + 1;
            std::vector<double> spB ((size_t) nf * nb), apB ((size_t) nf * nb);
            std::vector<double*> spP ((size_t) nf), apP ((size_t) nf);
            for (int i = 0; i < nf; ++i) { spP[(size_t) i] = spB.data() + (size_t) i * nb; apP[(size_t) i] = apB.data() + (size_t) i * nb; }
            CheapTrick (x.data(), n, (int) sr, tpos.data(), f0w.data(), nf, &co, spP.data());
            D4COption dop; InitializeD4COption (&dop);
            D4C (x.data(), n, (int) sr, tpos.data(), f0w.data(), nf, fft, &dop, apP.data());
            if (juce::Thread::currentThreadShouldExit()) return;

            // voiced frames: periodic below 3 kHz and not silence
            const double binHz = sr / fft;
            std::vector<char> voiced ((size_t) nf, 0);
            {
                std::vector<double> e ((size_t) nf); double emax = 1e-30;
                for (int i = 0; i < nf; ++i) { double s = 0; for (int b = 0; b < nb; ++b) s += spB[(size_t) i * nb + b]; e[(size_t) i] = s; emax = std::max (emax, s); }
                const int b3 = juce::jmin (nb - 1, (int) (3000.0 / binHz));
                for (int i = 0; i < nf; ++i)
                {
                    double a = 0; for (int b = 1; b <= b3; ++b) a += apB[(size_t) i * nb + b];
                    voiced[(size_t) i] = (a / b3 < 0.6 && e[(size_t) i] > emax * 1e-6) ? 1 : 0;
                }
                // no single-frame flicker
                for (int i = 1; i + 1 < nf; ++i)
                    if (voiced[(size_t) i - 1] == voiced[(size_t) i + 1] && voiced[(size_t) i] != voiced[(size_t) i - 1]) voiced[(size_t) i] = voiced[(size_t) i - 1];
            }

            // the pitch each layer starts from: as sung, or locked onto the notes
            std::vector<double> base = f0w;
            if (fx.robot || fx.hardTune)
            {
                const double a = fx.robot ? 1.0 : 1.0 - std::exp (-1.0 / 2.0);   // hard tune: ~10 ms glide
                double cur = f0w[0];
                for (int i = 0; i < nf; ++i)
                {
                    const double target = detail::noteAt (notes, tpos[(size_t) i]);
                    if (target > 0) cur += (target - cur) * a;
                    base[(size_t) i] = cur > 0 ? cur : f0w[(size_t) i];
                }
            }

            struct Layer { double semis, cents, formant, delayMs, gain; bool whisper; };
            std::vector<Layer> L { { fx.pitchSemis, 0, fx.formant, 0, 1.0, fx.whisper } };
            static const Layer extra[] = { { 0, -11, 1.04, 21, 0.85, false }, { 0, 13, 0.95, 36, 0.8, false }, { 0, -6, 1.10, 52, 0.65, false } };
            for (int k = 0; k < juce::jmin (3, fx.layers); ++k)
            {
                auto l = extra[k]; l.formant *= fx.formant; l.semis += fx.pitchSemis; l.whisper = fx.whisper || fx.whisperLayers; L.push_back (l);
            }
            if (fx.octaveDown > 0) L.push_back ({ -12, 0, fx.formant * 0.93, 0, fx.octaveDown, false });
            if (fx.octaveUp > 0)   L.push_back ({ 12, 0, fx.formant * 1.08, 0, fx.octaveUp, false });

            std::vector<double> mix ((size_t) n, 0.0);
            std::vector<double> spL ((size_t) nf * nb), apL ((size_t) nf * nb), f0L ((size_t) nf), out ((size_t) n);
            std::vector<double*> sP ((size_t) nf), aP ((size_t) nf);
            for (int i = 0; i < nf; ++i) { sP[(size_t) i] = spL.data() + (size_t) i * nb; aP[(size_t) i] = apL.data() + (size_t) i * nb; }
            const int bBreath0 = (int) (300.0 / binHz), bBreath1 = (int) (1500.0 / binHz);
            for (auto& l : L)
            {
                const double ratio = std::pow (2.0, (l.semis + l.cents / 100.0) / 12.0);
                for (int i = 0; i < nf; ++i)
                {
                    double hz = base[(size_t) i] * ratio;
                    if (fx.warbleSemis > 0) hz *= std::pow (2.0, fx.warbleSemis * std::sin (2.0 * juce::MathConstants<double>::pi * fx.warbleHz * tpos[(size_t) i]) / 12.0);
                    f0L[(size_t) i] = (voiced[(size_t) i] && ! l.whisper) ? hz : 0.0;
                    const double* s = spB.data() + (size_t) i * nb;
                    const double* a = apB.data() + (size_t) i * nb;
                    double* so = spL.data() + (size_t) i * nb;
                    double* ao = apL.data() + (size_t) i * nb;
                    for (int b = 0; b < nb; ++b)
                    {
                        const double src = b / l.formant;   // scale the envelope along frequency
                        const int b0 = juce::jmin (nb - 1, (int) src), b1 = juce::jmin (nb - 1, b0 + 1);
                        const double w = juce::jlimit (0.0, 1.0, src - b0);
                        so[b] = std::exp (std::log (std::max (s[b0], 1e-20)) * (1 - w) + std::log (std::max (s[b1], 1e-20)) * w);
                        double ap = a[b0] * (1 - w) + a[b1] * w;
                        if (fx.breath > 0 && b > bBreath0)
                            ap += (1.0 - ap) * fx.breath * juce::jlimit (0.0, 1.0, (double) (b - bBreath0) / juce::jmax (1, bBreath1 - bBreath0));
                        if (fx.robot && voiced[(size_t) i]) ap = 0.001;
                        ao[b] = juce::jlimit (0.001, 0.999, ap);
                    }
                }
                Synthesis (f0L.data(), nf, sP.data(), aP.data(), fft, fp, (int) sr, n, out.data());
                if (juce::Thread::currentThreadShouldExit()) return;
                // a whispered layer is quieter than a voiced one: bring it up to the lead's level
                double g = l.gain;
                if (l.whisper && ! fx.whisper) g *= 1.6;
                const int d = (int) (l.delayMs * sr / 1000.0);
                for (int i = d; i < n; ++i) mix[(size_t) i] += out[(size_t) (i - d)] * g;
            }
            y.swap (mix);
        }

        if (fx.vocoder > 0) vocode (y, sr, notes, fx.vocoder);

        if (fx.radio)
        {
            detail::Biquad h1, h2, l1, l2;
            h1.set (sr, 450, 0.707, 2); h2.set (sr, 450, 0.707, 2); l1.set (sr, 3200, 0.707, 1); l2.set (sr, 3200, 0.707, 1);
            for (auto& v : y) v = l2.run (l1.run (h2.run (h1.run (v))));
        }
        const double drive = fx.drive + (fx.radio ? 2.5 : 0.0);
        if (drive > 0)
        {
            double pk = 1e-9; for (auto v : y) pk = std::max (pk, std::abs (v));
            const double k = 1.0 + drive, norm = std::tanh (k);
            for (auto& v : y) v = std::tanh (k * v / pk) / norm * pk;
        }

        // level: the loud part of the singing to 0.89, stray peaks softly limited
        std::vector<float> mag ((size_t) n);
        for (int i = 0; i < n; ++i) mag[(size_t) i] = (float) std::abs (y[(size_t) i]);
        auto nth = mag.begin() + (long) (n * 0.998);
        std::nth_element (mag.begin(), nth, mag.end());
        const double loud = std::max ((double) *nth, 1e-9);
        const double g = 0.75 / loud;
        for (int i = 0; i < n; ++i)
        {
            double v = y[(size_t) i] * g;
            const double a = std::abs (v);
            if (a > 0.75) v = std::copysign (0.75 + 0.16 * std::tanh ((a - 0.75) / 0.16), v);
            audio.setSample (0, i, (float) v);
        }
    }
}
