/*
  ==============================================================================
    VocalScribe - WorldSinger.h          (3.0 singing back end)
    (c)(p) 2026 Tully EDM Vibe  -  info@tullyedmvibe.com

    Replaces the PSOLA re-pitcher with a vocoder back end: the speech is analysed
    once with WORLD (M. Morise, BSD licence - see world/LICENSE.txt) into pitch,
    spectral envelope and aperiodicity; the sung line is then rebuilt frame by frame
    (5 ms) from the same time map / target pitch / voicing the engine already makes,
    and cleaned up the way a singer sounds, not the way TTS speaks:

      held vowels   the envelope is smoothed in time (no pumping or crackle)
      faint tails   voice trailing off is let go unvoiced instead of ticking
      ghost voice   frames the speech voiced but the song does not carry are faded,
                    not whispered (that was a phantom copy of the words underneath)
      rough onsets  pitched frames that are still all noise (the tail of an s or t)
                    go to the clean noise layer instead of a gravelly pitched hiss
      breathiness   less noise in the voice's body (<4 kHz), real air above 4.5 kHz
      dynamics      dips filled, spikes trimmed, level smoothed inside sung notes
      shrillness    the TTS voice's fixed high resonances flattened, a natural
                    treble roll-off above 4.5 kHz, bright voices brought down
      consonants    our own smooth noise layer (WORLD's unvoiced bursts make tonal
                    lines): envelope smoothed in log-frequency, whisper-like frames
                    turned down in the vowel band, onsets limited to +6 dB / 5 ms

    The same rules, measured on rendered phrases with the FFT inspector, are in
    the research engine (vs3/engine.py). Header-only; the WORLD sources are
    compiled in WorldSinger.cpp-style through WorldImpl.h (one translation unit).
  ==============================================================================
*/
#pragma once
#include <JuceHeader.h>
#include <functional>
#include <memory>
#include <vector>
#include <cmath>
#include <algorithm>
#include "world/world/harvest.h"
#include "world/world/cheaptrick.h"
#include "world/world/d4c.h"
#include "world/world/synthesis.h"

namespace WorldSinger
{
    static constexpr double kHop = 0.005;   // 5 ms frames everywhere

    struct Settings
    {
        double tailDb = 22.0, edgeDb = 14.0, ghostDb = 18.0, roughAp = 0.55;
        double apPow = 1.0, hfAir = 0.92, breath = 2.0, apCapFloor = 0.30;   // 2.17: was 1.8 / 0.08 - stripped the breath (1-4 kHz aperiodicity 0.07 vs 0.09-0.32 in sung references)
        double dipDb = 9.0, endFadeDb = 12.0, deresonate = 1.0, hfRolloff = 6.0, hfDropDb = 14.0;   // 2.17: was 18 / 22 - a ceiling below every sung reference
        double lvlSmoothMs = 30.0, hfTargetDb = -18.0;   // 2.17: was -23; sung references measure -15.8..-20.1 dB (3-8 kHz vs 200 Hz-2 kHz)
        double jitterCents = 3.0;   // 2.17: per-frame pitch micro-jitter (std, cents); a perfectly steady pitch reads as synthetic
        double dewhisper = 2.0, noiseRiseDb = 6.0, onsetRiseDb = 5.0;
        double timbreMatch = 1.0, timbreMaxDb = 4.0;   // 3.0: keep the speaker's broad tone (150 Hz - 4 kHz)
    };

    //==========================================================================
    // Analysis (once per render; shared by the lead and the harmony voices)
    //==========================================================================
    struct Analysis
    {
        double sr = 48000.0;
        int fftSize = 2048, nb = 1025, nf = 0;
        std::vector<double> f0;          // nf
        std::vector<float>  lsp;         // nf * nb, natural log of the spectral envelope
        std::vector<float>  ap;          // nf * nb
        std::vector<float>  avgVoicedDb, avgUnvoicedDb;   // nb, for de-resonance
        bool ok() const { return nf > 4; }
        inline float L (int f, int b) const { return lsp[(size_t) f * nb + b]; }
        inline float A (int f, int b) const { return ap[(size_t) f * nb + b]; }
    };

    namespace detail
    {
        inline std::vector<double> cleanF0 (std::vector<double> f0)
        {
            // octave jumps / creak at word ends: interpolate them away; fill holes < 60 ms
            const int n = (int) f0.size();
            std::vector<int> vi; for (int i = 0; i < n; ++i) if (f0[(size_t) i] > 0) vi.push_back (i);
            if ((int) vi.size() < 5) return f0;
            std::vector<double> lf ((size_t) n);
            auto interpAt = [&] (const std::vector<int>& idx, const std::vector<double>& val, int i)
            {
                if (i <= idx.front()) return val.front();
                if (i >= idx.back())  return val.back();
                auto it = std::upper_bound (idx.begin(), idx.end(), i); const int k = (int) (it - idx.begin());
                const double w = (double) (i - idx[(size_t) k - 1]) / (idx[(size_t) k] - idx[(size_t) k - 1]);
                return val[(size_t) k - 1] * (1 - w) + val[(size_t) k] * w;
            };
            std::vector<double> lv; for (int i : vi) lv.push_back (std::log2 (f0[(size_t) i]));
            for (int i = 0; i < n; ++i) lf[(size_t) i] = interpAt (vi, lv, i);
            std::vector<char> bad ((size_t) n, 0), good ((size_t) n, 0);
            for (int i = 0; i < n; ++i)
            {
                if (f0[(size_t) i] <= 0) continue;
                std::vector<double> w; for (int j = std::max (0, i - 4); j < std::min (n, i + 5); ++j) w.push_back (lf[(size_t) j]);
                std::nth_element (w.begin(), w.begin() + (long) w.size() / 2, w.end());
                if (std::abs (lf[(size_t) i] - w[w.size() / 2]) > 0.3) bad[(size_t) i] = 1; else good[(size_t) i] = 1;
            }
            std::vector<int> gi; std::vector<double> gv;
            for (int i = 0; i < n; ++i) if (good[(size_t) i]) { gi.push_back (i); gv.push_back (lf[(size_t) i]); }
            if ((int) gi.size() < 3) return f0;
            for (int i = 0; i < n; ++i) lf[(size_t) i] = interpAt (gi, gv, i);
            std::vector<char> vv (good);
            for (int i = 0; i < n;)
            {
                if (vv[(size_t) i]) { ++i; continue; }
                int j = i; while (j < n && ! vv[(size_t) j]) ++j;
                if (i > 0 && j < n && (j - i) * kHop < 0.06) for (int k = i; k < j; ++k) vv[(size_t) k] = 1;
                i = j;
            }
            for (int i = 0; i < n; ++i) if (bad[(size_t) i]) vv[(size_t) i] = 1;
            for (int i = 0; i < n; ++i) f0[(size_t) i] = vv[(size_t) i] ? std::pow (2.0, lf[(size_t) i]) : 0.0;
            return f0;
        }

        // Hann kernel (without the zero end points), normalised
        inline std::vector<double> hann (int n)
        {
            std::vector<double> k ((size_t) n);
            double s = 0; for (int i = 0; i < n; ++i) { k[(size_t) i] = 0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (i + 1) / (n + 1)); s += k[(size_t) i]; }
            for (auto& v : k) v /= s;
            return k;
        }

        template <typename T> inline std::vector<T> smoothRun (const T* x, int n, const std::vector<double>& k)
        {
            const int h = (int) k.size() / 2; std::vector<T> y ((size_t) n);
            for (int i = 0; i < n; ++i)
            {
                double a = 0; for (int j = 0; j < (int) k.size(); ++j) a += k[(size_t) j] * x[juce::jlimit (0, n - 1, i + j - h)];
                y[(size_t) i] = (T) a;
            }
            return y;
        }

        template <typename F> inline void forRuns (const std::vector<char>& m, F&& fn)
        {
            const int n = (int) m.size();
            for (int i = 0; i < n;) { if (! m[(size_t) i]) { ++i; continue; } int j = i; while (j < n && m[(size_t) j]) ++j; fn (i, j); i = j; }
        }
    }

    inline std::shared_ptr<Analysis> analyse (const std::vector<float>& x, double sr)
    {
        auto A = std::make_shared<Analysis>();
        A->sr = sr;
        const int n = (int) x.size();
        if (n < (int) (0.1 * sr)) return A;
        std::vector<double> xd ((size_t) n); for (int i = 0; i < n; ++i) xd[(size_t) i] = x[(size_t) i];

        HarvestOption ho; InitializeHarvestOption (&ho); ho.f0_floor = 60.0; ho.f0_ceil = 500.0; ho.frame_period = kHop * 1000.0;
        const int nf = GetSamplesForHarvest ((int) sr, n, ho.frame_period);
        std::vector<double> tpos ((size_t) nf), f0 ((size_t) nf);
        Harvest (xd.data(), n, (int) sr, &ho, tpos.data(), f0.data());
        if (juce::Thread::currentThreadShouldExit()) return A;
        f0 = detail::cleanF0 (f0);

        CheapTrickOption co; InitializeCheapTrickOption ((int) sr, &co);
        co.f0_floor = 71.0; co.fft_size = GetFFTSizeForCheapTrick ((int) sr, &co);
        const int fft = co.fft_size, nb = fft / 2 + 1;
        std::vector<double> spBuf ((size_t) nf * nb), apBuf ((size_t) nf * nb);
        std::vector<double*> spP ((size_t) nf), apP ((size_t) nf);
        for (int i = 0; i < nf; ++i) { spP[(size_t) i] = spBuf.data() + (size_t) i * nb; apP[(size_t) i] = apBuf.data() + (size_t) i * nb; }
        CheapTrick (xd.data(), n, (int) sr, tpos.data(), f0.data(), nf, &co, spP.data());
        if (juce::Thread::currentThreadShouldExit()) return A;
        D4COption dopt; InitializeD4COption (&dopt);
        D4C (xd.data(), n, (int) sr, tpos.data(), f0.data(), nf, fft, &dopt, apP.data());

        A->fftSize = fft; A->nb = nb; A->nf = nf; A->f0 = f0;
        A->lsp.resize ((size_t) nf * nb); A->ap.resize ((size_t) nf * nb);
        std::vector<double> le ((size_t) nf);
        for (int i = 0; i < nf; ++i)
        {
            double s = 0;
            for (int b = 0; b < nb; ++b)
            {
                const double v = std::max (spBuf[(size_t) i * nb + b], 1e-20);
                A->lsp[(size_t) i * nb + b] = (float) std::log (v); s += v;
                A->ap[(size_t) i * nb + b] = (float) juce::jlimit (0.0, 1.0, apBuf[(size_t) i * nb + b]);
            }
            le[(size_t) i] = 10.0 * std::log10 (s + 1e-20);
        }
        // despike: single-frame envelope bursts > 6 dB above the frames around
        for (int i = 0; i < nf; ++i)
        {
            std::vector<double> nbh;
            for (int j = std::max (0, i - 6); j < std::max (0, i - 1); ++j) nbh.push_back (le[(size_t) j]);
            for (int j = i + 2; j < std::min (nf, i + 7); ++j) nbh.push_back (le[(size_t) j]);
            if (nbh.size() < 4) continue;
            std::nth_element (nbh.begin(), nbh.begin() + (long) nbh.size() / 2, nbh.end());
            const double ref = nbh[nbh.size() / 2];
            if (le[(size_t) i] > ref + 6.0)
            {
                const float d = (float) ((ref + 3.0 - le[(size_t) i]) / 10.0 * std::log (10.0));
                for (int b = 0; b < nb; ++b) A->lsp[(size_t) i * nb + b] += d;
            }
        }
        // steady voiced: smooth the envelope (and aperiodicity) over ~25 ms inside voiced runs
        {
            std::vector<char> v ((size_t) nf); for (int i = 0; i < nf; ++i) v[(size_t) i] = f0[(size_t) i] > 0;
            const auto k = detail::hann (5);
            std::vector<float> col;
            detail::forRuns (v, [&] (int a, int b)
            {
                if (b - a < 5) return;
                col.resize ((size_t) (b - a));
                for (int bin = 0; bin < nb; ++bin)
                {
                    for (int i = a; i < b; ++i) col[(size_t) (i - a)] = A->lsp[(size_t) i * nb + bin];
                    auto s = detail::smoothRun (col.data(), b - a, k);
                    for (int i = a; i < b; ++i) A->lsp[(size_t) i * nb + bin] = s[(size_t) (i - a)];
                    for (int i = a; i < b; ++i) col[(size_t) (i - a)] = A->ap[(size_t) i * nb + bin];
                    s = detail::smoothRun (col.data(), b - a, k);
                    for (int i = a; i < b; ++i) A->ap[(size_t) i * nb + bin] = s[(size_t) (i - a)];
                }
            });
        }
        // average voiced / unvoiced envelopes (dB) for de-resonance
        A->avgVoicedDb.assign ((size_t) nb, 0.0f); A->avgUnvoicedDb.assign ((size_t) nb, 0.0f);
        {
            std::vector<double> sv ((size_t) nb, 0.0), su ((size_t) nb, 0.0); int cv = 0, cu = 0;
            double leMax = -300; for (auto v : le) leMax = std::max (leMax, v);
            for (int i = 0; i < nf; ++i)
            {
                const bool vo = f0[(size_t) i] > 0;
                if (! vo && le[(size_t) i] < leMax - 30.0) continue;
                auto& acc = vo ? sv : su; (vo ? cv : cu)++;
                for (int b = 0; b < nb; ++b) acc[(size_t) b] += std::exp ((double) A->lsp[(size_t) i * nb + b]);
            }
            for (int b = 0; b < nb; ++b)
            {
                A->avgVoicedDb[(size_t) b]   = (float) (10.0 * std::log10 (sv[(size_t) b] / std::max (1, cv) + 1e-30));
                A->avgUnvoicedDb[(size_t) b] = (float) (10.0 * std::log10 (su[(size_t) b] / std::max (1, cu) + 1e-30));
            }
        }
        return A;
    }

    //==========================================================================
    // Synthesis
    //==========================================================================
    namespace detail
    {
        // half-octave median flatten: how far each bin above 2.5 kHz sticks out of the voice's own smooth line
        inline std::vector<float> resonanceCut (const std::vector<float>& Ldb, double sr, double amount)
        {
            const int nb = (int) Ldb.size();
            std::vector<float> corr ((size_t) nb, 0.0f);
            float mx = -300; for (auto v : Ldb) mx = std::max (mx, v);
            int topI = nb - 1; while (topI > 0 && Ldb[(size_t) topI] < mx - 55.0f) --topI;
            const double top = topI * (sr / 2) / (nb - 1) * 0.97;
            std::vector<double> lf ((size_t) nb);
            for (int b = 0; b < nb; ++b) lf[(size_t) b] = std::log2 (std::max (20.0, b * (sr / 2) / (nb - 1)));
            std::vector<float> w;
            for (int b = 0; b < nb; ++b)
            {
                const double f = b * (sr / 2) / (nb - 1);
                if (f > top || f < 2400) continue;
                w.clear();
                for (int j = 0; j < nb; ++j)
                {
                    const double fj = j * (sr / 2) / (nb - 1);
                    if (fj <= top && std::abs (lf[(size_t) j] - lf[(size_t) b]) < 0.25) w.push_back (Ldb[(size_t) j]);
                }
                if (w.empty()) continue;
                std::nth_element (w.begin(), w.begin() + (long) w.size() / 2, w.end());
                const double d = std::min (0.0, (double) w[w.size() / 2] - Ldb[(size_t) b]) * juce::jlimit (0.0, 1.0, (f - 2500.0) / 1000.0) * amount;
                corr[(size_t) b] = (float) std::max (d, -15.0);
            }
            return corr;
        }

        // log-frequency Gaussian smoothing of one power spectrum (1/3 oct < 3 kHz .. 1/2 oct > 6 kHz)
        struct LogSmoother
        {
            int nb = 0; double sr = 0;
            std::vector<double> gridLf, binLf; std::vector<std::vector<std::pair<int,double>>> taps;
            void prepare (int nbins, double rate)
            {
                nb = nbins; sr = rate;
                const int G = 240; const double lo = std::log2 (40.0), hi = std::log2 (sr / 2);
                gridLf.resize (G); for (int g = 0; g < G; ++g) gridLf[(size_t) g] = lo + (hi - lo) * g / (G - 1);
                binLf.resize ((size_t) nb); for (int b = 0; b < nb; ++b) binLf[(size_t) b] = std::log2 (std::max (40.0, b * (sr / 2) / (nb - 1)));
                taps.assign (G, {});
                for (int g = 0; g < G; ++g)
                {
                    const double f = std::pow (2.0, gridLf[(size_t) g]);
                    const double ow = f < 3000 ? 1.0 / 3 : f > 6000 ? 0.5 : 1.0 / 3 + (f - 3000) / 3000 * (0.5 - 1.0 / 3);
                    const double sig = ow / 2.355; double s = 0;
                    for (int h = 0; h < G; ++h)
                    {
                        const double d = gridLf[(size_t) h] - gridLf[(size_t) g];
                        if (std::abs (d) > 3 * sig) continue;
                        const double w = std::exp (-0.5 * d * d / (sig * sig)); taps[(size_t) g].push_back ({ h, w }); s += w;
                    }
                    for (auto& t : taps[(size_t) g]) t.second /= s;
                }
            }
            // in/out: power spectrum (nb)
            void apply (float* P) const
            {
                const int G = (int) gridLf.size();
                std::vector<double> Lg ((size_t) G), Ls ((size_t) G);
                // log power on the grid (linear interpolation over bins in log-frequency)
                int b = 1;
                for (int g = 0; g < G; ++g)
                {
                    while (b < nb - 1 && binLf[(size_t) b] < gridLf[(size_t) g]) ++b;
                    const double x0 = binLf[(size_t) b - 1], x1 = binLf[(size_t) b];
                    const double w = x1 > x0 ? juce::jlimit (0.0, 1.0, (gridLf[(size_t) g] - x0) / (x1 - x0)) : 0.0;
                    Lg[(size_t) g] = std::log (std::max (1e-30, (double) P[b - 1])) * (1 - w) + std::log (std::max (1e-30, (double) P[b])) * w;
                }
                for (int g = 0; g < G; ++g) { double a = 0; for (auto& t : taps[(size_t) g]) a += Lg[(size_t) t.first] * t.second; Ls[(size_t) g] = a; }
                int g = 1;
                for (int k = 0; k < nb; ++k)
                {
                    const double x = binLf[(size_t) k];
                    if (x <= gridLf[0]) { P[k] = (float) std::exp (Ls[0]); continue; }
                    while (g < G - 1 && gridLf[(size_t) g] < x) ++g;
                    const double w = juce::jlimit (0.0, 1.0, (x - gridLf[(size_t) g - 1]) / (gridLf[(size_t) g] - gridLf[(size_t) g - 1]));
                    P[k] = (float) std::exp (Ls[(size_t) g - 1] * (1 - w) + Ls[(size_t) g] * w);
                }
            }
        };
    }

    inline std::vector<float> synthWarped (const Analysis& A, int outLen,
                                           const std::function<double (double)>& inTimeAt,
                                           const std::function<float (double)>& targetF0,
                                           const std::function<bool (double)>& voicedAt,
                                           const std::function<float (double)>& formantAt,
                                           const std::function<bool (double)>& holdAt,
                                           double readOffsetSec = 0.0,
                                           const std::function<float (double)>& gainAt = {},
                                           const Settings& S = {})
    {
        std::vector<float> out ((size_t) std::max (1, outLen), 0.0f);
        if (! A.ok() || outLen <= 0) return out;
        const double sr = A.sr; const int nb = A.nb, fft = A.fftSize;
        const int NF = (int) std::ceil (outLen / (sr * kHop)) + 2;
        const double binHz = (sr / 2) / (nb - 1);
        auto hz = [binHz] (int b) { return b * binHz; };

        // ---- map every output frame to the speech ----------------------------
        std::vector<float> L ((size_t) NF * nb), AP ((size_t) NF * nb);
        std::vector<double> f0 ((size_t) NF, 0.0);
        std::vector<char> srcV ((size_t) NF, 0), hold ((size_t) NF, 0);
        std::vector<double> tinF ((size_t) NF, 0.0);
        for (int i = 0; i < NF; ++i)
        {
            const double t = i * kHop;
            const double tin = inTimeAt (t) + readOffsetSec;
            tinF[(size_t) i] = tin;
            const double pos = juce::jlimit (0.0, (double) A.nf - 1.0, tin / kHop);
            const int i0 = (int) pos, i1 = std::min (A.nf - 1, i0 + 1); const float w = (float) (pos - i0);
            for (int b = 0; b < nb; ++b)
            {
                L[(size_t) i * nb + b]  = A.L (i0, b) * (1 - w) + A.L (i1, b) * w;
                AP[(size_t) i * nb + b] = A.A (i0, b) * (1 - w) + A.A (i1, b) * w;
            }
            srcV[(size_t) i] = A.f0[(size_t) juce::jlimit (0, A.nf - 1, (int) std::lround (pos))] > 0;
            bool v = voicedAt ? voicedAt (tin) : srcV[(size_t) i] != 0;
            const float tf = targetF0 (t);
            f0[(size_t) i] = (v && tf > 0) ? tf : 0.0;
            hold[(size_t) i] = holdAt ? (char) holdAt (t) : 0;
        }
        if (juce::Thread::currentThreadShouldExit()) return out;
        auto level = [&] (std::vector<double>& le)
        {
            le.assign ((size_t) NF, 0.0);
            for (int i = 0; i < NF; ++i) { double s = 0; for (int b = 0; b < nb; ++b) s += std::exp ((double) L[(size_t) i * nb + b]); le[(size_t) i] = 10 * std::log10 (s + 1e-30); }
        };
        auto addDb = [&] (int i, double db) { const float d = (float) (db / 10.0 * std::log (10.0)); for (int b = 0; b < nb; ++b) L[(size_t) i * nb + b] += d; };
        // test builds: band balance of the sung (voiced) envelope after each stage
        auto ltas = [&] (const char* tag)
        {
            auto* path = std::getenv ("VS_WORLD_LTAS"); if (path == nullptr) return;
            static const double bands[][2] = { {80,250},{250,500},{500,1000},{1000,2000},{2000,3000},{3000,4000},{4000,6000},{6000,8000},{8000,12000} };
            double acc[9] = {}, tot = 0;
            for (int i = 0; i < NF; ++i) if (f0[(size_t) i] > 0)
                for (int b = 0; b < nb; ++b)
                {
                    const double f = hz (b), pw_ = std::exp ((double) L[(size_t) i * nb + b]);
                    if (f > 80 && f < 12000) tot += pw_;
                    for (int k = 0; k < 9; ++k) if (f >= bands[k][0] && f < bands[k][1]) acc[k] += pw_;
                }
            if (FILE* fp = std::fopen (path, "a")) { std::fprintf (fp, "%-14s", tag); for (double a : acc) std::fprintf (fp, "%8.1f", 10 * std::log10 (a / (tot + 1e-30) + 1e-30)); std::fprintf (fp, "\n"); std::fclose (fp); }
        };

        ltas ("mapped");
        if (std::getenv ("VS_DBG_AP")) { double m = 0; long c = 0; for (int i = 0; i < NF; ++i) if (f0[(size_t) i] > 0) for (int b = 0; b < nb; ++b) { const double f = hz (b); if (f > 1000 && f < 4000) { m += AP[(size_t) i * nb + b]; ++c; } } fprintf (stderr, "ap1-4k mapped: %.3f\n", c ? m / c : 0.0); }
        // ---- held vowels: smooth the envelope in time (~80 ms) ----------------
        {
            const int K = 17; const auto k = detail::hann (K);
            std::vector<float> col, cola;
            detail::forRuns (hold, [&] (int h0, int h1)
            {
                if (h1 - h0 < 4) return;
                const int a0 = std::max (0, h0 - K), b0 = std::min (NF, h1 + K), n = b0 - a0;
                col.resize ((size_t) n); cola.resize ((size_t) n);
                for (int b = 0; b < nb; ++b)
                {
                    for (int i = 0; i < n; ++i) { col[(size_t) i] = L[(size_t) (a0 + i) * nb + b]; cola[(size_t) i] = AP[(size_t) (a0 + i) * nb + b]; }
                    auto s = detail::smoothRun (col.data(), n, k), sa = detail::smoothRun (cola.data(), n, k);
                    for (int i = 0; i < n; ++i)
                    {
                        const int fi = a0 + i;
                        const float w = (float) juce::jlimit (0.0, 1.0, std::min (fi - (h0 - 6), (h1 + 6) - fi) / 6.0);
                        L[(size_t) fi * nb + b]  = L[(size_t) fi * nb + b] * (1 - w) + s[(size_t) i] * w;
                        AP[(size_t) fi * nb + b] = AP[(size_t) fi * nb + b] * (1 - w) + sa[(size_t) i] * w;
                    }
                }
            });
        }

        ltas ("holds");
        // ---- faint tails and weak edges go unvoiced; no flicker ----------------
        std::vector<double> le; level (le);
        {
            const int W = (int) (0.15 / kHop);
            std::vector<double> lmax ((size_t) NF);
            for (int i = 0; i < NF; ++i) { double m = -300; for (int j = std::max (0, i - W); j <= std::min (NF - 1, i + W); ++j) m = std::max (m, le[(size_t) j]); lmax[(size_t) i] = m; }
            for (int i = 0; i < NF; ++i) if (f0[(size_t) i] > 0 && le[(size_t) i] < lmax[(size_t) i] - S.tailDb) f0[(size_t) i] = 0;
            const int E = (int) (0.06 / kHop);
            std::vector<char> nearU ((size_t) NF, 0);
            for (int i = 0; i < NF; ++i) if (f0[(size_t) i] <= 0) for (int j = std::max (0, i - E); j <= std::min (NF - 1, i + E); ++j) nearU[(size_t) j] = 1;
            for (int i = 0; i < NF; ++i) if (f0[(size_t) i] > 0 && nearU[(size_t) i] && le[(size_t) i] < lmax[(size_t) i] - S.edgeDb) f0[(size_t) i] = 0;
            std::vector<char> un ((size_t) NF); for (int i = 0; i < NF; ++i) un[(size_t) i] = f0[(size_t) i] <= 0;
            detail::forRuns (un, [&] (int a, int b) { if (a > 0 && b < NF && b - a < 3) for (int i = a; i < b; ++i) f0[(size_t) i] = f0[(size_t) a - 1]; });
            std::vector<char> vo ((size_t) NF); for (int i = 0; i < NF; ++i) vo[(size_t) i] = f0[(size_t) i] > 0;
            detail::forRuns (vo, [&] (int a, int b) { if (b - a < 12) for (int i = a; i < b; ++i) f0[(size_t) i] = 0; });
        }
        ltas ("tails");
        // ---- ghost voice: voiced speech the song does not carry fades, not whispers
        {
            std::vector<double> dv ((size_t) NF);
            for (int i = 0; i < NF; ++i) dv[(size_t) i] = (srcV[(size_t) i] && f0[(size_t) i] <= 0) ? 1.0 : 0.0;
            auto ds = detail::smoothRun (dv.data(), NF, detail::hann (5));
            for (int i = 0; i < NF; ++i) if (ds[(size_t) i] > 1e-4) addDb (i, -S.ghostDb * juce::jlimit (0.0, 1.0, ds[(size_t) i]));
        }
        ltas ("ghost");
        // ---- every join between pieces of the speech (the time map jumps): crossfade the
        //      log envelope and the aperiodicity over ~20 ms, so no splice is heard as a
        //      rough patch or a click between two sung syllables
        for (int i = 1; i < NF; ++i)
        {
            if (std::abs (tinF[(size_t) i] - tinF[(size_t) i - 1]) < 3.0 * kHop) continue;
            const int a0 = std::max (1, i - 4), b0 = std::min (NF - 1, i + 3);
            if (b0 - a0 < 3) continue;
            for (int k = a0; k < b0; ++k)
            {
                const float w = (float) (k - a0 + 1) / (float) (b0 - a0 + 1);
                for (int b = 0; b < nb; ++b)
                {
                    L[(size_t) k * nb + b]  = L[(size_t) (a0 - 1) * nb + b] * (1 - w) + L[(size_t) b0 * nb + b] * w;
                    AP[(size_t) k * nb + b] = AP[(size_t) (a0 - 1) * nb + b] * (1 - w) + AP[(size_t) b0 * nb + b] * w;
                }
            }
        }
        ltas ("joins");
        // ---- formant character (vowel opening on high notes) -------------------
        if (formantAt)
        {
            std::vector<float> row ((size_t) nb);
            for (int i = 0; i < NF; ++i)
            {
                const double a = formantAt (i * kHop);
                if (std::abs (a - 1.0) < 0.005 || a <= 0.1) continue;
                std::copy (L.begin() + (long) i * nb, L.begin() + (long) (i + 1) * nb, row.begin());
                for (int b = 0; b < nb; ++b)
                {
                    const double src = juce::jlimit (0.0, (double) nb - 1, b / a); const int s0 = (int) src, s1 = std::min (nb - 1, s0 + 1);
                    const float w = (float) (src - s0);
                    L[(size_t) i * nb + b] = row[(size_t) s0] * (1 - w) + row[(size_t) s1] * w;
                }
            }
        }
        ltas ("formant");
        // ---- breathiness: less noise in the voice's body, air above 4.5 kHz -----
        {
            std::vector<double> pw ((size_t) nb), air ((size_t) nb), cap ((size_t) nb);
            for (int b = 0; b < nb; ++b)
            {
                const double f = hz (b);
                pw[(size_t) b]  = f <= 4000 ? S.apPow : f >= 5500 ? 1.0 : S.apPow + (1.0 - S.apPow) * (f - 4000) / 1500;
                air[(size_t) b] = juce::jlimit (0.0, 1.0, (f - 4500.0) / 1500.0) * S.hfAir;
                cap[(size_t) b] = f > 4500 ? 1.0 : juce::jlimit (S.apCapFloor, 1.0, S.apCapFloor + 0.30 * (f - 500.0) / 4000.0);
            }
            for (int i = 0; i < NF; ++i)
            {
                if (f0[(size_t) i] <= 0) continue;
                float* a = &AP[(size_t) i * nb];
                for (int b = 0; b < nb; ++b) a[b] = (float) std::max (std::pow ((double) a[b], pw[(size_t) b]), air[(size_t) b]);
                double lo = 0, hi = 0;
                for (int b = 0; b < nb; ++b) { const double f = hz (b), p = std::exp ((double) L[(size_t) i * nb + b]); if (f > 80 && f < 1000) lo += p; else if (f > 2500 && f < 7000) hi += p; }
                const bool sonorant = 10 * std::log10 (lo + 1e-30) - 10 * std::log10 (hi + 1e-30) > 12;
                if (hold[(size_t) i] || sonorant) for (int b = 0; b < nb; ++b) a[b] = (float) std::min ((double) a[b], cap[(size_t) b]);
            }
            // rough onsets: pitched but still almost all noise -> the consonant's noise layer
            std::vector<char> unv ((size_t) NF), nearE ((size_t) NF, 0);
            for (int i = 0; i < NF; ++i) unv[(size_t) i] = f0[(size_t) i] <= 0;
            const int En = (int) (0.05 / kHop);
            for (int i = 0; i < NF; ++i) if (unv[(size_t) i]) for (int j = std::max (0, i - En); j <= std::min (NF - 1, i + En); ++j) nearE[(size_t) j] = 1;
            for (int i = 0; i < NF; ++i)
            {
                if (f0[(size_t) i] <= 0) continue;
                float* a = &AP[(size_t) i * nb]; double m = 0; int c = 0;
                for (int b = 0; b < nb; ++b) { const double f = hz (b); if (f > 300 && f < 3000) { m += a[b]; ++c; } }
                if (c == 0 || m / c <= S.roughAp) continue;
                if (nearE[(size_t) i]) { f0[(size_t) i] = 0; for (int b = 0; b < nb; ++b) a[b] = 1.0f; }
                else for (int b = 0; b < nb; ++b) a[b] = (float) std::min ((double) a[b], cap[(size_t) b]);
            }
            if (S.breath > 0) for (int i = 0; i < NF; ++i) if (f0[(size_t) i] > 0) for (int b = 0; b < nb; ++b) AP[(size_t) i * nb + b] = std::min (1.0f, AP[(size_t) i * nb + b] + (float) (0.03 * S.breath));
        }
        if (juce::Thread::currentThreadShouldExit()) return out;

        std::vector<char> V ((size_t) NF); for (int i = 0; i < NF; ++i) V[(size_t) i] = f0[(size_t) i] > 0;
        ltas ("breath");
        if (std::getenv ("VS_DBG_AP")) { double m = 0; long c = 0; for (int i = 0; i < NF; ++i) if (f0[(size_t) i] > 0) for (int b = 0; b < nb; ++b) { const double f = hz (b); if (f > 1000 && f < 4000) { m += AP[(size_t) i * nb + b]; ++c; } } fprintf (stderr, "ap1-4k after breath stage: %.3f\n", c ? m / c : 0.0); }
        // ---- even out the words (the engine's per-syllable gains), applied HERE, smoothed over
        //      ~40 ms and before the dynamics stage - applied afterwards on the audio they were
        //      heard as level steps inside a note (consonant gain -> vowel gain)
        if (gainAt)
        {
            std::vector<double> gdb ((size_t) NF);
            for (int i = 0; i < NF; ++i) gdb[(size_t) i] = 20.0 * std::log10 (std::max (0.05f, gainAt (i * kHop)));
            auto sm = detail::smoothRun (gdb.data(), NF, detail::hann (9));
            for (int i = 0; i < NF; ++i) if (std::abs (sm[(size_t) i]) > 0.01) addDb (i, sm[(size_t) i]);
        }
        ltas ("evenwords");
        // ---- singer's dynamics: fill dips, trim spikes, smooth the voiced level ---
        {
            level (le);
            const int W = (int) (0.08 / kHop);
            std::vector<double> up ((size_t) NF);
            for (int i = 0; i < NF; ++i)
            {
                double m = -300; bool any = false;
                for (int j = std::max (0, i - W); j <= std::min (NF - 1, i + W); ++j) if (V[(size_t) j]) { m = std::max (m, le[(size_t) j]); any = true; }
                up[(size_t) i] = any ? m : le[(size_t) i];
            }
            up = detail::smoothRun (up.data(), NF, detail::hann (2 * W + 1));
            // phrase ends (a sung stretch followed by >150 ms without voice, or the end): the
            // singer lets the note die away - no dip filling there, and a smooth decrescendo
            std::vector<char> pend ((size_t) NF, 0);
            std::vector<std::pair<int,int>> fades;
            detail::forRuns (V, [&] (int a, int b)
            {
                int j = b; while (j < NF && ! V[(size_t) j]) ++j;
                if (j < NF && (j - b) * kHop <= 0.15) return;
                const int len = b - a, fl = std::min ((int) (0.45 / kHop), (int) (0.4 * len));
                if (fl < 3) return;
                for (int k = b - fl; k < b; ++k) pend[(size_t) k] = 1;
                fades.push_back ({ b - fl, b });
            });
            std::vector<double> tgt (le);
            for (int i = 0; i < NF; ++i) if (V[(size_t) i])
                tgt[(size_t) i] = std::min (pend[(size_t) i] ? le[(size_t) i] : std::max (le[(size_t) i], up[(size_t) i] - S.dipDb), up[(size_t) i]);
            // inside a fade the level only goes down (it was "going back up 14 times while dying away")
            for (auto& fr : fades)
                for (int k = fr.first + 1; k < fr.second; ++k) tgt[(size_t) k] = std::min (tgt[(size_t) k], tgt[(size_t) k - 1]);
            const auto k2 = detail::hann (9);
            detail::forRuns (V, [&] (int a, int b) { if (b - a < 9) return; auto s = detail::smoothRun (tgt.data() + a, b - a, k2); for (int i = a; i < b; ++i) tgt[(size_t) i] = s[(size_t) (i - a)]; });
            for (int i = 0; i < NF; ++i) if (std::abs (tgt[(size_t) i] - le[(size_t) i]) > 1e-6) addDb (i, tgt[(size_t) i] - le[(size_t) i]);
            for (auto& fr : fades)   // decrescendo: -12 dB over the fade, raised cosine
                for (int k = fr.first; k < fr.second; ++k)
                {
                    const double u = (double) (k - fr.first) / std::max (1, fr.second - fr.first);
                    addDb (k, -S.endFadeDb * (0.5 - 0.5 * std::cos (juce::MathConstants<double>::pi * u)));
                }
        }
        ltas ("dynamics");
        // ---- de-resonate (fixed TTS resonances) + natural treble roll-off --------
        {
            std::vector<float> corrV, corrU ((size_t) nb, 0.0f);
            if (S.deresonate > 0)
            {
                corrV = detail::resonanceCut (A.avgVoicedDb, sr, S.deresonate);
                corrU = detail::resonanceCut (A.avgUnvoicedDb, sr, S.deresonate);
                for (int b = 0; b < nb; ++b) { const double f = hz (b); corrU[(size_t) b] += (float) (-3.0 * juce::jlimit (0.0, 1.0, (f - 5000) / 1000) - 5.0 * juce::jlimit (0.0, 1.0, (f - 8000) / 1500)); }
            }
            else corrV.assign ((size_t) nb, 0.0f);
            std::vector<double> vv ((size_t) NF); for (int i = 0; i < NF; ++i) vv[(size_t) i] = V[(size_t) i];
            auto wv = detail::smoothRun (vv.data(), NF, detail::hann (7));
            const float ln10 = (float) (std::log (10.0) / 10.0);
            for (int i = 0; i < NF; ++i)
            {
                float* l = &L[(size_t) i * nb];
                const float w = (float) wv[(size_t) i];
                for (int b = 0; b < nb; ++b) l[b] += (corrV[(size_t) b] * w + corrU[(size_t) b] * (1 - w)) * ln10;
                if (S.hfRolloff > 0 && w > 0)
                {
                    double ref = 0; int c = 0; for (int b = 0; b < nb; ++b) { const double f = hz (b); if (f > 1000 && f < 3000) { ref += std::exp ((double) l[b]); ++c; } }
                    const double Lref = 10 * std::log10 (ref / std::max (1, c) + 1e-30);
                    for (int b = 0; b < nb; ++b)
                    {
                        const double f = hz (b); if (f < 4500) continue;
                        const double ceil_ = Lref - S.hfDropDb - S.hfRolloff * std::log2 (f / 4500.0);
                        const double Ldb = l[b] / ln10;
                        if (Ldb > ceil_) l[b] += (float) ((ceil_ - Ldb) * w) * ln10;
                    }
                }
            }
        }
        ltas ("deres");
        // ---- final smoothing: level inside sung stretches, bright voices down ---
        {
            level (le);
            if (S.lvlSmoothMs > 0)
            {
                const int K = std::max (3, ((int) (S.lvlSmoothMs / 1000 / kHop)) | 1);
                const auto kh = detail::hann (K);
                const int keep = (int) (0.03 / kHop);
                detail::forRuns (V, [&] (int a, int b)
                {
                    if (b - a <= K + 6) return;
                    auto sm = detail::smoothRun (le.data() + a, b - a, kh);
                    for (int i = a; i < b; ++i)
                    {
                        const double d = juce::jlimit (-6.0, 6.0, sm[(size_t) (i - a)] - le[(size_t) i]);
                        const double ramp = juce::jlimit (0.0, 1.0, (double) ((i - a) - keep) / K);
                        if (ramp > 0) addDb (i, d * ramp);
                    }
                });
            }
            double hs = 0, bs = 0;
            for (int i = 0; i < NF; ++i) if (V[(size_t) i]) for (int b = 0; b < nb; ++b) { const double f = hz (b), p = std::exp ((double) L[(size_t) i * nb + b]); if (f >= 3000 && f <= 8000) hs += p; else if (f >= 200 && f <= 2000) bs += p; }
            if (bs > 0 && hs > 0)
            {
                const double cut = juce::jlimit (0.0, 6.0, 10 * std::log10 (hs / bs) - S.hfTargetDb);
                if (cut > 0)
                    for (int i = 0; i < NF; ++i) if (V[(size_t) i])
                        for (int b = 0; b < nb; ++b)
                        {
                            const double f = hz (b);
                            const double sh = (f < 2500 ? 0.0 : f < 4000 ? (f - 2500) / 1500 : f < 9000 ? 1.0 : std::max (0.6, 1.0 - 0.4 * (f - 9000) / (sr / 2 - 9000))) * cut;
                            L[(size_t) i * nb + b] -= (float) (sh / 10.0 * std::log (10.0));
                        }
            }
        }
        if (juce::Thread::currentThreadShouldExit()) return out;

        ltas ("finalsmooth");
        // ---- timbre match: the warping and level stages leave the sung voice darker and
        //      boomier than the speaker (measured: 1-3 kHz down 1-2.5 dB, below 250 Hz up
        //      ~1.6 dB, more after synthesis). Pull the broad voiced tone, 150 Hz - 4 kHz,
        //      back toward the speech's own average. Half-octave smoothing keeps the narrow
        //      TTS resonances that de-resonate removed out of it; the treble stays as shaped.
        if (S.timbreMatch > 0 && (int) A.avgVoicedDb.size() == nb)
        {
            std::vector<double> o ((size_t) nb, 0.0); int c = 0;
            for (int i = 0; i < NF; ++i) if (V[(size_t) i]) { ++c; for (int b = 0; b < nb; ++b) o[(size_t) b] += std::exp ((double) L[(size_t) i * nb + b]); }
            if (c > 10)
            {
                std::vector<double> d ((size_t) nb), ds ((size_t) nb, 0.0), lf ((size_t) nb);
                for (int b = 0; b < nb; ++b)
                {
                    d[(size_t) b]  = A.avgVoicedDb[(size_t) b] - 10.0 * std::log10 (o[(size_t) b] / c + 1e-30);
                    lf[(size_t) b] = std::log2 (std::max (20.0, hz (b)));
                }
                double mean = 0, wsum = 0;
                for (int b = 0; b < nb; ++b)
                {
                    const double f = hz (b); if (f < 100 || f > 4500) continue;
                    double a = 0; int n = 0;
                    for (int j = 0; j < nb; ++j) if (std::abs (lf[(size_t) j] - lf[(size_t) b]) < 0.25) { a += d[(size_t) j]; ++n; }
                    ds[(size_t) b] = a / std::max (1, n);
                    if (f >= 150 && f <= 4000) { mean += ds[(size_t) b]; wsum += 1; }
                }
                mean /= std::max (1.0, wsum);
                const float ln10 = (float) (std::log (10.0) / 10.0);
                std::vector<float> corr ((size_t) nb, 0.0f);
                for (int b = 0; b < nb; ++b)
                {
                    const double f = hz (b);
                    const double taper = f < 100 ? 0.0 : f < 150 ? (f - 100) / 50 : f <= 2500 ? 1.0 : f < 3000 ? (3000 - f) / 500 : 0.0;
                    corr[(size_t) b] = (float) (juce::jlimit (-S.timbreMaxDb, S.timbreMaxDb, ds[(size_t) b] - mean) * taper * S.timbreMatch) * ln10;
                }
                for (int i = 0; i < NF; ++i) if (V[(size_t) i]) for (int b = 0; b < nb; ++b) L[(size_t) i * nb + b] += corr[(size_t) b];
            }
        }
        ltas ("timbre");
        // ---- soft note onsets: the sung level may rise at most 5 dB per 5 ms frame (a note
        //      switching on in one frame was heard as a click / "level step inside a note")
        {
            level (le);
            double mx = -300; for (auto v : le) mx = std::max (mx, v);
            for (int i = 1; i < NF; ++i)
            {
                if (! V[(size_t) i]) continue;
                const double lim = std::max (le[(size_t) i - 1], mx - 40.0) + S.onsetRiseDb;
                if (le[(size_t) i] > lim) { addDb (i, lim - le[(size_t) i]); le[(size_t) i] = lim; }
            }
        }
        if (auto* dbg = std::getenv ("VS_WORLD_DEBUG"))   // test builds: per-frame dump for the FFT tools
        {
            if (FILE* fp = std::fopen (dbg, "w"))
            {
                for (int i = 0; i < NF; ++i)
                {
                    double m = 0; int c = 0; for (int b = 0; b < nb; ++b) { const double f = hz (b); if (f > 300 && f < 3000) { m += AP[(size_t) i * nb + b]; ++c; } }
                    double e = 0; for (int b = 0; b < nb; ++b) e += std::exp ((double) L[(size_t) i * nb + b]);
                    std::fprintf (fp, "%.3f %.2f %.3f %d %d %.1f %.4f\n", i * kHop, f0[(size_t) i], m / std::max (1, c), (int) srcV[(size_t) i], (int) hold[(size_t) i], 10 * std::log10 (e + 1e-30), inTimeAt (i * kHop));
                }
                std::fclose (fp);
            }
        }
        ltas ("onsets");
        // ---- 2.17: pitch micro-jitter. A sung pitch is never perfectly steady from one 5 ms frame to
        //      the next (measured on sung references: 0.5-1.5 cents median step after removing
        //      vibrato and drift; this engine measured 0.13-0.16). Lightly smoothed noise, seeded so
        //      every render of the same input is identical.
        if (S.jitterCents > 0)
        {
            juce::Random rj (0x5eedL); double z = 0.0;
            for (int i = 0; i < NF; ++i)
            {
                const double g = (rj.nextDouble() + rj.nextDouble() + rj.nextDouble() - 1.5) * 2.0;   // ~unit variance
                z = 0.35 * z + g;
                if (f0[(size_t) i] > 0) f0[(size_t) i] *= std::pow (2.0, z * S.jitterCents / 1.065 / 1200.0);
            }
        }
        // ---- resynthesise: WORLD for the voice, our own smooth noise for consonants
        std::vector<double> wu ((size_t) NF);
        {
            std::vector<double> u ((size_t) NF); for (int i = 0; i < NF; ++i) u[(size_t) i] = V[(size_t) i] ? 0.0 : 1.0;
            wu = detail::smoothRun (u.data(), NF, detail::hann (7));
            for (int i = 0; i < NF; ++i) if (! V[(size_t) i]) wu[(size_t) i] = 1.0;
        }
        std::vector<double> spV ((size_t) NF * nb), apD ((size_t) NF * nb), spW ((size_t) NF * nb);
        std::vector<double*> pV ((size_t) NF), pA ((size_t) NF), pW ((size_t) NF);
        for (int i = 0; i < NF; ++i)
        {
            pV[(size_t) i] = spV.data() + (size_t) i * nb; pA[(size_t) i] = apD.data() + (size_t) i * nb; pW[(size_t) i] = spW.data() + (size_t) i * nb;
            for (int b = 0; b < nb; ++b)
            {
                const double s = std::exp ((double) L[(size_t) i * nb + b]);
                pV[(size_t) i][b] = V[(size_t) i] ? std::max (1e-16, s * (1.0 - wu[(size_t) i])) : 1e-16;
                pW[(size_t) i][b] = V[(size_t) i] ? 1e-16 : std::max (1e-16, s);
                pA[(size_t) i][b] = V[(size_t) i] ? (double) AP[(size_t) i * nb + b] : 1.0 - 1e-6;
            }
        }
        if (std::getenv ("VS_DBG_AP")) { double m = 0; long c = 0; for (int i = 0; i < NF; ++i) if (V[(size_t) i]) for (int b = 0; b < nb; ++b) { const double f = hz (b); if (f > 1000 && f < 4000) { m += pA[(size_t) i][b]; ++c; } } fprintf (stderr, "ap1-4k into synthesis: %.3f\n", c ? m / c : 0.0); }
        if (auto* rng = std::getenv ("VS_DBG_F0")) { double t0 = 0, t1 = 0; std::sscanf (rng, "%lf,%lf", &t0, &t1); for (int i = (int) (t0 / kHop); i < std::min (NF, (int) (t1 / kHop)); i += 2) fprintf (stderr, "f0 %.3f %.1f\n", i * kHop, f0[(size_t) i]); }
        const int yLen = (int) ((NF - 1) * kHop * sr) + 1;
        std::vector<double> yv ((size_t) yLen, 0.0), yw ((size_t) yLen, 0.0);
        Synthesis (f0.data(), NF, pV.data(), pA.data(), fft, kHop * 1000.0, (int) sr, yLen, yv.data());
        if (juce::Thread::currentThreadShouldExit()) return out;
        Synthesis (f0.data(), NF, pW.data(), pA.data(), fft, kHop * 1000.0, (int) sr, yLen, yw.data());   // level reference only

        // noise layer: white noise, STFT (Hann 1024, hop 5 ms), shaped by the unvoiced share of the envelope
        const int hop = (int) std::lround (sr * kHop), nfft = 1024, nfb = nfft / 2 + 1;
        std::vector<float> yn ((size_t) yLen + nfft, 0.0f), wsum ((size_t) yLen + nfft, 0.0f);
        {
            juce::dsp::FFT F (10);
            std::vector<float> win ((size_t) nfft); for (int i = 0; i < nfft; ++i) win[(size_t) i] = 0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * i / nfft);
            juce::Random rng (11);
            detail::LogSmoother lsm; if (S.dewhisper > 0) lsm.prepare (nb, sr);
            std::vector<float> spf ((size_t) nb), env ((size_t) nfb), buf ((size_t) 2 * nfft);
            double prevE = 0, Emax = 0;
            for (int i = 0; i < NF; ++i) { double s = 0; for (int b = 0; b < nb; ++b) s += std::exp ((double) L[(size_t) i * nb + b]) * wu[(size_t) i]; Emax = std::max (Emax, s); }
            const double rise = std::pow (10.0, S.noiseRiseDb / 10.0);
            for (int i = 0; i < NF; ++i)
            {
                const double w_ = wu[(size_t) i];
                if (w_ <= 1e-4) { prevE = 0; continue; }
                for (int b = 0; b < nb; ++b) spf[(size_t) b] = (float) (std::exp ((double) L[(size_t) i * nb + b]) * w_);
                if (S.dewhisper > 0)
                {
                    lsm.apply (spf.data());
                    double ev = 0, eh = 0; int cv = 0, ch = 0;
                    for (int b = 0; b < nb; ++b) { const double f = hz (b); if (f >= 300 && f <= 2500) { ev += spf[(size_t) b]; ++cv; } else if (f > 2500 && f <= 10000) { eh += spf[(size_t) b]; ++ch; } }
                    const double ratioDb = 10 * std::log10 ((ev / std::max (1, cv)) / (eh / std::max (1, ch) + 1e-30) + 1e-30);
                    const double cutDb = juce::jlimit (0.0, 12.0, ratioDb) * S.dewhisper;
                    if (cutDb > 0)
                        for (int b = 0; b < nb; ++b)
                        {
                            const double f = hz (b);
                            const double band = f < 150 ? 0 : f < 300 ? (f - 150) / 150 : f <= 2500 ? 1 : f < 3500 ? (3500 - f) / 1000 : 0;
                            spf[(size_t) b] *= (float) std::pow (10.0, -cutDb * band / 10.0);
                        }
                }
                double E = 0; for (auto v : spf) E += v;
                if (S.noiseRiseDb > 0)
                {
                    const double lim = std::max (prevE, Emax * 1e-6) * rise;
                    if (E > lim && E > 0) { const float g = (float) (lim / E); for (auto& v : spf) v *= g; E = lim; }
                }
                prevE = E;
                // envelope on the noise FFT's bins
                for (int k = 0; k < nfb; ++k)
                {
                    const double src = (double) k * (nb - 1) / (nfb - 1); const int s0 = (int) src, s1 = std::min (nb - 1, s0 + 1);
                    const double w = src - s0; env[(size_t) k] = (float) std::sqrt (std::max (0.0, spf[(size_t) s0] * (1 - w) + spf[(size_t) s1] * w));
                }
                std::fill (buf.begin(), buf.end(), 0.0f);
                for (int n = 0; n < nfft; ++n) buf[(size_t) n] = (rng.nextFloat() * 2.0f - 1.0f) * 1.7320508f * win[(size_t) n];
                F.performRealOnlyForwardTransform (buf.data(), true);
                for (int k = 0; k < nfb; ++k) { buf[(size_t) 2 * k] *= env[(size_t) k]; buf[(size_t) 2 * k + 1] *= env[(size_t) k]; }
                F.performRealOnlyInverseTransform (buf.data());
                const int start = i * hop - nfft / 2;
                for (int n = 0; n < nfft; ++n)
                {
                    const int idx = start + n; if (idx < 0 || idx >= (int) yn.size()) continue;
                    yn[(size_t) idx] += buf[(size_t) n] * win[(size_t) n];
                }
            }
            for (int i = 0; i < NF; ++i) { const int start = i * hop - nfft / 2; for (int n = 0; n < nfft; ++n) { const int idx = start + n; if (idx >= 0 && idx < (int) wsum.size()) wsum[(size_t) idx] += win[(size_t) n] * win[(size_t) n]; } }
            for (size_t n = 0; n < yn.size(); ++n) if (wsum[n] > 1e-3f) yn[n] /= wsum[n];
        }
        // one calibration constant: WORLD's own unvoiced level vs ours, over the unvoiced frames
        double c = 1.0;
        {
            std::vector<double> r;
            double rwMax = 0; std::vector<double> rw ((size_t) NF, 0), rn ((size_t) NF, 0);
            for (int i = 0; i < NF; ++i)
            {
                double a = 0, b = 0; const int s0 = i * hop;
                for (int k = 0; k < hop && s0 + k < yLen; ++k) { a += yw[(size_t) (s0 + k)] * yw[(size_t) (s0 + k)]; b += (double) yn[(size_t) (s0 + k)] * yn[(size_t) (s0 + k)]; }
                rw[(size_t) i] = std::sqrt (a / hop + 1e-20); rn[(size_t) i] = std::sqrt (b / hop + 1e-20); rwMax = std::max (rwMax, rw[(size_t) i]);
            }
            for (int i = 0; i < NF; ++i) if (! V[(size_t) i] && rw[(size_t) i] > rwMax * 1e-3) r.push_back (rw[(size_t) i] / std::max (rn[(size_t) i], 1e-12));
            if (! r.empty()) { std::nth_element (r.begin(), r.begin() + (long) r.size() / 2, r.end()); c = r[r.size() / 2]; }
        }
        for (int i = 0; i < outLen; ++i)
            out[(size_t) i] = (float) ((i < yLen ? yv[(size_t) i] : 0.0) + c * (i < (int) yn.size() ? yn[(size_t) i] : 0.0f));
        return out;
    }
}
