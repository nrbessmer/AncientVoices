#pragma once
// VocalScribe 3.0 word singer: sings from WORD-BY-WORD speech, where every word boundary is known.
// (c)(p) 2026 Tully EDM Vibe - info@tullyedmvibe.com
//
// The phrase engine (SingingEngine) had to GUESS where each syllable sits inside one spoken sentence and
// then looped a 40 ms sliver of each vowel to fill the note: wrong guesses put words on the wrong notes,
// the looping buzzed. Here each word is spoken on its own, so:
//   1. syllables are found inside a single word, where the count from the spelling is certain
//   2. the melody's notes are grouped to the syllables; spare notes become melismas (shortest pairs joined
//      first: "a-ma-zi-ing")
//   3. each syllable: onset consonant placed before the beat at its natural length, the WHOLE vowel
//      stretched across its note(s) (voiced frames only, envelope smoothed along the vowel), coda at the end
//   4. pitch: the note, 40 ms glides, delayed vibrato, slow drift and per-frame micro-jitter
//   5. level held even across each vowel (as a singer does); consonants 14 dB under the vowels; de-essed
//      consonants and smoothed, capped vowel treble (the "harsh pops")
//   6. WORLD resynthesis
// Measured against four human sung references during design (prototype vsproto/proto.py): flicker, vibrato,
// breath and treble bursts inside the singers' range.
#include "SingingEngine.h"
#include "WorldSinger.h"

namespace WordSing
{
    using Singing::Note;
    static constexpr double kHop = WorldSinger::kHop;   // 5 ms

    struct Word { juce::AudioBuffer<float> audio; juce::String text; };

    namespace detail
    {
        inline std::vector<double> hann (int n)
        {
            std::vector<double> k ((size_t) n); double s = 0;
            for (int i = 0; i < n; ++i) { k[(size_t) i] = 0.5 - 0.5 * std::cos (2.0 * juce::MathConstants<double>::pi * (i + 1) / (n + 1)); s += k[(size_t) i]; }
            for (auto& v : k) v /= s;
            return k;
        }
        inline std::vector<double> smooth (const std::vector<double>& x, const std::vector<double>& k)
        {
            const int n = (int) x.size(), h = (int) k.size() / 2; std::vector<double> y ((size_t) n);
            for (int i = 0; i < n; ++i) { double a = 0; for (int j = 0; j < (int) k.size(); ++j) a += k[(size_t) j] * x[(size_t) juce::jlimit (0, n - 1, i + j - h)]; y[(size_t) i] = a; }
            return y;
        }
        // frame RMS of x (whole signal and 300-3000 Hz band), one value per 5 ms frame
        inline void frameLevels (const std::vector<float>& x, double sr, int nf, std::vector<double>& lvl, std::vector<double>& band)
        {
            const int hop = (int) std::round (kHop * sr);
            std::vector<float> b (x);
            juce::IIRFilter hp, lp; hp.setCoefficients (juce::IIRCoefficients::makeHighPass (sr, 300.0)); lp.setCoefficients (juce::IIRCoefficients::makeLowPass (sr, 3000.0));
            hp.processSamples (b.data(), (int) b.size()); lp.processSamples (b.data(), (int) b.size());
            lvl.assign ((size_t) nf, 0.0); band.assign ((size_t) nf, 0.0);
            for (int f = 0; f < nf; ++f)
            {
                double a = 0, c = 0; int cnt = 0;
                for (int i = f * hop; i < juce::jmin ((int) x.size(), (f + 1) * hop); ++i) { a += (double) x[(size_t) i] * x[(size_t) i]; c += (double) b[(size_t) i] * b[(size_t) i]; ++cnt; }
                lvl[(size_t) f] = std::sqrt (a / juce::jmax (1, cnt) + 1e-24); band[(size_t) f] = std::sqrt (c / juce::jmax (1, cnt) + 1e-24);
            }
        }
        // k syllables in one word: cut at the k-1 deepest smoothed vowel-band valleys (relative to their neighbours)
        inline std::vector<std::pair<int, int>> splitWord (const std::vector<double>& band, int k)
        {
            const int n = (int) band.size();
            auto sm = smooth (band, hann (9));
            double mx = 0; for (auto v : sm) mx = std::max (mx, v);
            int a = 0, b = n;
            for (int i = 0; i < n; ++i) if (sm[(size_t) i] > mx * 0.12) { a = i; break; }
            for (int i = n - 1; i >= 0; --i) if (sm[(size_t) i] > mx * 0.12) { b = i + 1; break; }
            std::vector<int> cuts;
            if (k > 1)
            {
                std::vector<std::pair<double, int>> cand;
                for (int i = a + 8; i < b - 8; ++i)
                    if (sm[(size_t) i] <= sm[(size_t) i - 1] && sm[(size_t) i] <= sm[(size_t) i + 1])
                    {
                        double l = 0, r = 0;
                        for (int j = std::max (a, i - 20); j < i; ++j) l = std::max (l, sm[(size_t) j]);
                        for (int j = i + 1; j < std::min (b, i + 21); ++j) r = std::max (r, sm[(size_t) j]);
                        cand.push_back ({ sm[(size_t) i] / std::max (1e-12, std::max (l, r)), i });
                    }
                std::sort (cand.begin(), cand.end());
                for (auto& c : cand)
                {
                    bool ok = true; for (int d : cuts) if (std::abs (c.second - d) <= 12) ok = false;
                    if (ok) cuts.push_back (c.second);
                    if ((int) cuts.size() == k - 1) break;
                }
                while ((int) cuts.size() < k - 1)   // no dip left: cut the longest piece in the middle
                {
                    std::vector<int> e { 0 }; auto sc = cuts; std::sort (sc.begin(), sc.end()); e.insert (e.end(), sc.begin(), sc.end()); e.push_back (n);
                    int bi = 0; for (int i = 1; i + 1 < (int) e.size(); ++i) if (e[(size_t) i + 1] - e[(size_t) i] > e[(size_t) bi + 1] - e[(size_t) bi]) bi = i;
                    cuts.push_back ((e[(size_t) bi] + e[(size_t) bi + 1]) / 2);
                }
            }
            std::sort (cuts.begin(), cuts.end());
            std::vector<std::pair<int, int>> out; int prev = 0;
            for (int c : cuts) { out.push_back ({ prev, c }); prev = c; }
            out.push_back ({ prev, n });
            return out;
        }
    }

    struct Syl { int word = 0; std::shared_ptr<WorldSinger::Analysis> A; std::vector<double> lvl; int o0, o1, n0, n1, c0, c1; };

    // words: each word's own speech (mono in channel 0). Returns the sung vocal; *outStartSec = host time of its
    // first sample; *outScore = sung notes (seconds from the clip start, final pitch).
    inline juce::AudioBuffer<float> sing (const std::vector<Word>& words, double sr, const Contour& melody, double startSec,
                                          const Singing::Params& p, juce::String& info, const std::vector<double>& melodyOnsets = {},
                                          double* outStartSec = nullptr, std::vector<Note>* outScore = nullptr)
    {
        using namespace detail;
        auto notes = Singing::segmentNotes (melody, startSec, melodyOnsets);
        if (notes.empty()) { info = "No notes found in the melody - speaking instead."; return {}; }
        if (words.empty()) { info = "No words to sing."; return {}; }

        // ---- 1. analyse every word; split it into its syllables
        std::vector<Syl> syl; std::vector<double> voicedF0; int nb = 0, fft = 0;
        for (int w = 0; w < (int) words.size(); ++w)
        {
            const auto& wa = words[(size_t) w].audio;
            std::vector<float> x ((size_t) wa.getNumSamples());
            if (wa.getNumSamples() > 0) std::copy (wa.getReadPointer (0), wa.getReadPointer (0) + wa.getNumSamples(), x.begin());
            if (! std::getenv ("VS_NOTRIM"))
            {   // 3.0.1: cut the speech engine's silence around the word (to 45 dB under its peak, 20 ms kept),
                // as the word was tested - analysed with its silences the held vowels came out rougher
                const int h = juce::jmax (1, (int) (0.01 * sr)), nfr = (int) x.size() / h;
                std::vector<double> db ((size_t) nfr); double mx = -300;
                for (int i = 0; i < nfr; ++i) { double e = 0; for (int k = 0; k < h; ++k) e += (double) x[(size_t) (i * h + k)] * x[(size_t) (i * h + k)];
                                                db[(size_t) i] = 10 * std::log10 (e / h + 1e-20); mx = std::max (mx, db[(size_t) i]); }
                int f0i = 0, f1i = nfr - 1;
                while (f0i < nfr && db[(size_t) f0i] < mx - 45) ++f0i;
                while (f1i > f0i && db[(size_t) f1i] < mx - 45) --f1i;
                if (f0i < f1i)
                {
                    const size_t a = (size_t) juce::jmax (0, (f0i - 2) * h), b = (size_t) juce::jmin ((int) x.size(), (f1i + 3) * h);
                    x = std::vector<float> (x.begin() + (long) a, x.begin() + (long) b);
                }
            }
            if ((int) x.size() < (int) (0.12 * sr)) x.resize ((size_t) (0.12 * sr), 0.0f);
            auto A = WorldSinger::analyse (x, sr);
            if (juce::Thread::currentThreadShouldExit()) return {};
            if (A->nf <= 4) continue;
            nb = A->nb; fft = A->fftSize;
            std::vector<double> lvl, band; frameLevels (x, sr, A->nf, lvl, band);
            std::vector<double> wf;
            for (int i = 0; i < A->nf; ++i) if (A->f0[(size_t) i] > 0) { voicedF0.push_back (A->f0[(size_t) i]); wf.push_back (A->f0[(size_t) i]); }
            std::sort (wf.begin(), wf.end());
            // 3.0.1: a word spoken on its own falls into creak (vocal fry) at its end - irregular, low pulses.
            // Held across a note those frames are the gravel; the vowel is sung from the clean part only.
            const double creakBelow = wf.empty() ? 0.0 : 0.72 * wf[wf.size() / 2];
            const int k = juce::jmax (1, Singing::countSyllables (words[(size_t) w].text));
            for (auto [s0, s1] : splitWord (band, k))
            {
                double pk = 0; for (int i = s0; i < s1; ++i) pk = std::max (pk, lvl[(size_t) i]);
                int a = -1, b = -1;
                for (int i = s0; i < s1; ++i) if (A->f0[(size_t) i] > 0 && lvl[(size_t) i] > pk * 0.25) { if (a < 0) a = i; b = i + 1; }
                if (a >= 0 && ! std::getenv ("VS_NOCREAK"))
                {
                    int a2 = a, b2 = b;   // trim creak off both ends, keeping at least 40 ms of vowel
                    while (b2 - a2 > 8 && A->f0[(size_t) (b2 - 1)] < creakBelow) --b2;
                    while (b2 - a2 > 8 && A->f0[(size_t) a2] < creakBelow) ++a2;
                    a = a2; b = b2;
                }
                if (a < 0) { a = s0 + (s1 - s0) / 3; b = juce::jmax (a + 1, s0 + 2 * (s1 - s0) / 3 + 1); }
                syl.push_back ({ w, A, lvl, s0, a, a, b, b, s1 });
            }
        }
        if (syl.empty() || nb == 0) { info = "No syllables found in the speech."; return {}; }
        const int S = (int) syl.size();

        // ---- 2. pitch range and key, exactly as the phrase engine
        std::sort (voicedF0.begin(), voicedF0.end());
        // 3.0.1: the voice's pitch is read from its upper quartile, not the median - isolated words end in
        // low creak, which read Samantha as ~140 Hz and sang her an octave down, in her fry (the gravel)
        const double speechMedian = voicedF0.empty() ? 120.0 : voicedF0[voicedF0.size() * 3 / 4];
        int octApplied = 0;
        if (p.autoOctave) octApplied = Singing::fitToVoiceRange (notes, speechMedian);
        else              { Singing::transpose (notes, p.octave); octApplied = p.octave; }
        int snapped = 0;
        if (p.snapToKey) snapped = Singing::snapNotesToKey (notes, Singing::detectKey (notes));

        // ---- 3. group the notes to the syllables (more syllables than notes: split the longest note in two,
        //      repeatedly, so every syllable is sung)
        int splits = 0;
        while ((int) notes.size() < S && splits < 64)
        {
            int k = 0; for (int i = 1; i < (int) notes.size(); ++i) if (notes[(size_t) i].end - notes[(size_t) i].start > notes[(size_t) k].end - notes[(size_t) k].start) k = i;
            const auto nt = notes[(size_t) k]; const double mid = 0.5 * (nt.start + nt.end);
            notes[(size_t) k].end = mid; notes.insert (notes.begin() + k + 1, Note { mid, nt.end, nt.f0 }); ++splits;
        }
        std::vector<std::vector<int>> groups; for (int i = 0; i < (int) notes.size(); ++i) groups.push_back ({ i });
        auto dur = [&] (const std::vector<int>& g) { double d = 0; for (int i : g) d += notes[(size_t) i].end - notes[(size_t) i].start; return d; };
        while ((int) groups.size() > S)
        {
            int k = 0; double best = 1e9;
            for (int i = 0; i + 1 < (int) groups.size(); ++i) { const double d = dur (groups[(size_t) i]) + dur (groups[(size_t) i + 1]); if (d < best) { best = d; k = i; } }
            groups[(size_t) k].insert (groups[(size_t) k].end(), groups[(size_t) k + 1].begin(), groups[(size_t) k + 1].end());
            groups.erase (groups.begin() + k + 1);
        }
        if ((int) groups.size() < S) syl.resize (groups.size());   // only if the note cap was hit
        const int G = (int) groups.size();
        // the lyric on each group's first note (word index + syllable within the word), for DRAG MIDI
        for (int k = 0, part = 0; k < G; ++k)
        {
            part = (k > 0 && syl[(size_t) k].word == syl[(size_t) k - 1].word) ? part + 1 : 0;
            auto& first = notes[(size_t) groups[(size_t) k].front()];
            first.word = syl[(size_t) k].word; first.part = part;
        }

        // ---- 4. lay out the frames (output time 0 = first onset consonant before the first note)
        const double fr = 1.0 / kHop;
        const double firstNote = notes.front().start;
        const double lead = juce::jmin (0.15, (syl[0].o1 - syl[0].o0) * kHop) + 0.02;
        const double t0 = firstNote - lead;                                              // host time of output sample 0
        const double endT = notes.back().end + 0.6;
        const int N = (int) std::ceil ((endT - t0) * fr) + 1;
        std::vector<double> F0 ((size_t) N, 0.0), Gn ((size_t) N, 0.0); std::vector<int> KIND ((size_t) N, 0);
        std::vector<float> SP ((size_t) N * nb, -46.0f), AP ((size_t) N * nb, 1.0f);   // SP in log domain
        auto at = [&] (double hostT) { return (int) std::round ((hostT - t0) * fr); };

        for (int k = 0; k < G; ++k)
        {
            const auto& s = syl[(size_t) k]; const auto& A = *s.A;
            const double ns = notes[(size_t) groups[(size_t) k].front()].start, ne = notes[(size_t) groups[(size_t) k].back()].end;
            const int a = at (ns), b = at (ne);
            const int onLen = juce::jmin (s.o1 - s.o0, (int) (0.15 * fr)), coLen = juce::jmin (s.c1 - s.c0, (int) (0.12 * fr));
            int nxtOn = 0; if (k + 1 < G) nxtOn = juce::jmin (syl[(size_t) k + 1].o1 - syl[(size_t) k + 1].o0, (int) (0.15 * fr));
            const int vb = juce::jmax (a + 4, b - coLen - nxtOn);
            auto put = [&] (int dst, int src)
            {
                if (dst < 0 || dst >= N || src < 0 || src >= A.nf) return;
                for (int q = 0; q < nb; ++q) { SP[(size_t) dst * nb + q] = A.lsp[(size_t) src * nb + q]; AP[(size_t) dst * nb + q] = A.ap[(size_t) src * nb + q]; }
                F0[(size_t) dst] = A.f0[(size_t) src] > 0 ? 1.0 : 0.0; Gn[(size_t) dst] = 1.0; KIND[(size_t) dst] = 2;
            };
            for (int j = 0; j < onLen; ++j) put (a - onLen + j, s.o1 - onLen + j);       // onset just before the beat
            // vowel: its voiced frames only, smoothed along the vowel (log envelope, ~25 ms)
            std::vector<int> vf; for (int i = s.n0; i < s.n1; ++i) if (A.f0[(size_t) i] > 0) vf.push_back (i);
            if (vf.empty()) for (int i = s.n0; i < juce::jmax (s.n0 + 1, s.n1); ++i) vf.push_back (juce::jlimit (0, A.nf - 1, i));
            const int L = (int) vf.size();
            std::vector<float> Lv ((size_t) L * nb), Av ((size_t) L * nb);
            for (int i = 0; i < L; ++i) for (int q = 0; q < nb; ++q) { Lv[(size_t) i * nb + q] = A.lsp[(size_t) vf[(size_t) i] * nb + q]; Av[(size_t) i * nb + q] = A.ap[(size_t) vf[(size_t) i] * nb + q]; }
            if (L >= 5)
            {
                const double kk[5] = { 0.1, 0.2, 0.4, 0.2, 0.1 };
                std::vector<float> L2 (Lv), A2 (Av);
                for (int i = 0; i < L; ++i) for (int q = 0; q < nb; ++q)
                {
                    double l = 0, ap = 0; for (int j = -2; j <= 2; ++j) { const int ii = juce::jlimit (0, L - 1, i + j); l += kk[j + 2] * Lv[(size_t) ii * nb + q]; ap += kk[j + 2] * Av[(size_t) ii * nb + q]; }
                    L2[(size_t) i * nb + q] = (float) l; A2[(size_t) i * nb + q] = (float) ap;
                }
                Lv.swap (L2); Av.swap (A2);
            }
            const int span = juce::jmax (1, vb - a);
            for (int j = 0; j < span; ++j)
            {
                const int d = a + j; if (d < 0 || d >= N) continue;
                const double x = (double) j / juce::jmax (1, span - 1) * (L - 1);
                const int i0 = (int) x, i1 = juce::jmin (L - 1, i0 + 1); const float w = (float) (x - i0);
                for (int q = 0; q < nb; ++q)
                {
                    SP[(size_t) d * nb + q] = (1 - w) * Lv[(size_t) i0 * nb + q] + w * Lv[(size_t) i1 * nb + q];
                    AP[(size_t) d * nb + q] = (1 - w) * Av[(size_t) i0 * nb + q] + w * Av[(size_t) i1 * nb + q];
                }
                F0[(size_t) d] = 1.0; Gn[(size_t) d] = 1.0; KIND[(size_t) d] = 1;
            }
            for (int j = 0; j < coLen; ++j) put (vb + j, s.c0 + j);                      // coda at the end
        }

        // ---- 5. level, de-ess, vowel treble
        const double binHz = sr / fft;
        auto bandE = [&] (int i, double lo, double hi)
        {
            double e = 0; for (int q = (int) (lo / binHz); q <= juce::jmin (nb - 1, (int) (hi / binHz)); ++q) e += std::exp ((double) SP[(size_t) i * nb + q]);
            return e + 1e-30;
        };
        auto addDb = [&] (int i, double db, double fromHz, double rampHz)   // dB change, eased in from fromHz over rampHz (fromHz<0: all bins)
        {
            for (int q = 0; q < nb; ++q)
            {
                const double f = q * binHz; double sh = 1.0;
                if (fromHz >= 0) sh = juce::jlimit (0.0, 1.0, (f - fromHz) / rampHz);
                SP[(size_t) i * nb + q] += (float) (db * sh * std::log (10.0) / 10.0);
            }
        };
        {
            // a singer holds the vowel at an even level: body energy (100 Hz-4 kHz) to a common target, 40 ms smoothed;
            // consonants at most 14 dB under it
            std::vector<double> E ((size_t) N), vE;
            for (int i = 0; i < N; ++i) { E[(size_t) i] = bandE (i, 100, 4000); if (KIND[(size_t) i] == 1) vE.push_back (E[(size_t) i]); }
            std::sort (vE.begin(), vE.end()); const double vt = vE.empty() ? 1.0 : vE[vE.size() / 2];
            std::vector<double> g ((size_t) N, 0.0);
            for (int i = 0; i < N; ++i)
            {
                if (KIND[(size_t) i] == 1) g[(size_t) i] = 10 * std::log10 (vt / E[(size_t) i]);
                else if (KIND[(size_t) i] == 2) g[(size_t) i] = std::min (0.0, 10 * std::log10 (vt / E[(size_t) i]) - 14.0);
                g[(size_t) i] = juce::jlimit (-30.0, 12.0, g[(size_t) i]);
            }
            auto gs = smooth (g, hann ((int) (0.04 * fr) | 1));
            for (int i = 0; i < N; ++i) addDb (i, KIND[(size_t) i] == 2 ? g[(size_t) i] : gs[(size_t) i], -1, 0);

            // de-ess: a consonant's 2.5-10 kHz may sit at most 4 dB above the vowels' treble
            std::vector<double> H ((size_t) N), vH;
            for (int i = 0; i < N; ++i) { H[(size_t) i] = bandE (i, 2500, 10000); if (KIND[(size_t) i] == 1) vH.push_back (H[(size_t) i]); }
            std::sort (vH.begin(), vH.end()); const double vh = vH.empty() ? 1.0 : vH[vH.size() / 2];
            std::vector<double> cut ((size_t) N, 0.0);
            for (int i = 0; i < N; ++i) if (KIND[(size_t) i] == 2) cut[(size_t) i] = juce::jlimit (0.0, 40.0, 10 * std::log10 (H[(size_t) i] / vh) - 4.0);
            std::vector<double> cutS ((size_t) N, 0.0); const int k3 = (int) (0.015 * fr) | 1;
            for (int i = 0; i < N; ++i) { double a = 0; for (int j = -k3 / 2; j <= k3 / 2; ++j) a += cut[(size_t) juce::jlimit (0, N - 1, i + j)]; cutS[(size_t) i] = std::max (cut[(size_t) i], a / k3); }
            for (int i = 0; i < N; ++i) if (cutS[(size_t) i] > 0) addDb (i, -cutS[(size_t) i], 2500, 1500);

            // vowel treble (2.5 kHz up): smooth along each vowel (~60 ms), then cap at +6 dB over the vowel median
            const int q0 = (int) (2500 / binHz), k6 = (int) (0.06 * fr) | 1; const auto kw = hann (k6);
            for (int i = 0; i < N;)
            {
                if (KIND[(size_t) i] != 1) { ++i; continue; }
                int j = i; while (j < N && KIND[(size_t) j] == 1) ++j;
                if (j - i >= 3)
                    for (int q = q0; q < nb; ++q)
                    {
                        std::vector<double> col ((size_t) (j - i)); for (int t = i; t < j; ++t) col[(size_t) (t - i)] = SP[(size_t) t * nb + q];
                        auto cs = smooth (col, kw); for (int t = i; t < j; ++t) SP[(size_t) t * nb + q] = (float) cs[(size_t) (t - i)];
                    }
                i = j;
            }
            std::vector<double> Hv ((size_t) N), vv;
            for (int i = 0; i < N; ++i) { Hv[(size_t) i] = 10 * std::log10 (bandE (i, 2500, sr / 2)); if (KIND[(size_t) i] == 1) vv.push_back (Hv[(size_t) i]); }
            std::sort (vv.begin(), vv.end()); const double hm = vv.empty() ? 0 : vv[vv.size() / 2];
            std::vector<double> over ((size_t) N, 0.0);
            for (int i = 0; i < N; ++i) if (KIND[(size_t) i] == 1) over[(size_t) i] = juce::jlimit (0.0, 30.0, Hv[(size_t) i] - hm - 6.0);
            std::vector<double> ov2 ((size_t) N);
            for (int i = 0; i < N; ++i) { double a = 0; for (int j = -k6 / 2; j <= k6 / 2; ++j) a += over[(size_t) juce::jlimit (0, N - 1, i + j)]; ov2[(size_t) i] = a / k6; }
            for (int i = 0; i < N; ++i) if (ov2[(size_t) i] > 0) addDb (i, -ov2[(size_t) i], 2500, 1500);
        }

        // ---- formant (vocal-tract size): stretch the envelope along frequency, pitch untouched
        if (std::abs (p.formantShift - 1.0f) > 0.01f)
        {
            std::vector<float> row ((size_t) nb);
            for (int i = 0; i < N; ++i)
            {
                for (int q = 0; q < nb; ++q)
                {
                    const double src = q / (double) p.formantShift; const int s0 = juce::jlimit (0, nb - 1, (int) src), s1 = juce::jmin (nb - 1, s0 + 1);
                    const float w = (float) juce::jlimit (0.0, 1.0, src - s0);
                    row[(size_t) q] = (1 - w) * SP[(size_t) i * nb + s0] + w * SP[(size_t) i * nb + s1];
                }
                std::copy (row.begin(), row.end(), SP.begin() + (long) i * nb);
            }
        }

        // ---- 6. pitch: notes, 40 ms glides, delayed vibrato, drift, micro-jitter
        std::vector<double> tgt ((size_t) N, 0.0), since ((size_t) N, 0.0), noteLen ((size_t) N, 1.0);
        for (const auto& nt : notes)
            for (int i = juce::jmax (0, at (nt.start)); i < juce::jmin (N, at (nt.end) + 1); ++i) tgt[(size_t) i] = std::log2 (std::max (20.0f, nt.f0));
        {   // hold through gaps, then glide
            double last = -1; for (int i = 0; i < N; ++i) { if (tgt[(size_t) i] > 0) last = tgt[(size_t) i]; else if (last > 0) tgt[(size_t) i] = last; }
            double first = 0; for (int i = 0; i < N; ++i) if (tgt[(size_t) i] > 0) { first = tgt[(size_t) i]; break; }
            for (int i = 0; i < N && tgt[(size_t) i] <= 0; ++i) tgt[(size_t) i] = first;
            const int kg = (int) (0.04 * fr) | 1;
            std::vector<double> box ((size_t) kg, 1.0 / kg); tgt = smooth (tgt, box);
        }
        for (const auto& nt : notes)
            for (int i = juce::jmax (0, at (nt.start)); i < N; ++i) { since[(size_t) i] = (i - at (nt.start)) * kHop; noteLen[(size_t) i] = nt.end - nt.start; }
        juce::Random rng (0x5eedL); double z = 0;
        const double depth = p.vibratoDepth * 100.0 * 0.93;   // semitones -> cents (amplitude)
        for (int i = 0; i < N; ++i)
        {
            const double t = i * kHop;
            const double adapt = 1.0 - p.adaptiveVib * juce::jlimit (0.0, 1.0, (0.6 - noteLen[(size_t) i]) / 0.4);   // short notes: less vibrato
            const double ramp = juce::jlimit (0.0, 1.0, (since[(size_t) i] - p.vibratoDelay) / 0.3);
            const double vib = depth * adapt * ramp * std::sin (2 * juce::MathConstants<double>::pi * p.vibratoRate * t + 0.6 * std::sin (2 * juce::MathConstants<double>::pi * 0.7 * t));
            const double drift = 15.0 * p.humanize * std::sin (2 * juce::MathConstants<double>::pi * 0.23 * t + 1.0);
            const double g = (rng.nextDouble() + rng.nextDouble() + rng.nextDouble() - 1.5) * 2.0;
            z = 0.35 * z + g;
            const double cents = vib + drift + z * 2.0 / 1.065;
            F0[(size_t) i] = F0[(size_t) i] > 0 ? std::pow (2.0, tgt[(size_t) i] + cents / 1200.0) : 0.0;
        }

        // ---- 7. synthesis
        const double apK = std::getenv ("VS_APK") ? atof (std::getenv ("VS_APK")) : 1.0;   // test hook until the voice tuning is chosen
        std::vector<double> spD ((size_t) N * nb), apD ((size_t) N * nb);
        std::vector<double*> spP ((size_t) N), apP ((size_t) N);
        for (int i = 0; i < N; ++i)
        {
            for (int q = 0; q < nb; ++q)
            {
                spD[(size_t) i * nb + q] = std::exp ((double) SP[(size_t) i * nb + q]);
                double ap = juce::jlimit (0.001, 0.999, (double) AP[(size_t) i * nb + q]);
                // breath in the voice's body (<4 kHz, voiced frames): ap^k, k > 1 = clearer, k < 1 = breathier
                if (apK != 1.0 && F0[(size_t) i] > 0 && q * binHz < 4000.0) ap = std::pow (ap, apK);
                apD[(size_t) i * nb + q] = ap;
            }
            spP[(size_t) i] = spD.data() + (size_t) i * nb; apP[(size_t) i] = apD.data() + (size_t) i * nb;
        }
        const int yLen = (int) ((N - 1) * kHop * sr) + 1;
        std::vector<double> y ((size_t) yLen, 0.0);
        if (juce::Thread::currentThreadShouldExit()) return {};
        Synthesis (F0.data(), N, spP.data(), apP.data(), fft, kHop * 1000.0, (int) sr, yLen, y.data());

        auto gS = smooth (Gn, hann (9));
        juce::AudioBuffer<float> out (1, yLen);
        double pk = 0;
        for (int i = 0; i < yLen; ++i)
        {
            const double fpos = i / sr * fr; const int f0i = juce::jlimit (0, N - 1, (int) fpos), f1i = juce::jmin (N - 1, f0i + 1);
            const double w = fpos - f0i, g = (1 - w) * gS[(size_t) f0i] + w * gS[(size_t) f1i];
            const double v = y[(size_t) i] * g; out.setSample (0, i, (float) v); pk = std::max (pk, std::abs (v));
        }
        if (! std::getenv ("VS_NOBURST"))
        {   // 3.0.2: burst limiter - a 10-20 ms jump of 10+ dB over the sound around it (a voiced consonant run in
            // hot, a frame the vocoder over-drives) is heard as a pop. Hold every 5 ms frame to +4 dB over the
            // upper level of the 300 ms around it; whole words and accents (longer than that) are untouched.
            const int h = juce::jmax (1, (int) (0.005 * sr)), nfr = yLen / h;
            if (nfr > 8)
            {
                auto* d = out.getWritePointer (0);
                std::vector<double> r ((size_t) nfr), g ((size_t) nfr, 1.0), win;
                for (int i = 0; i < nfr; ++i) { double e = 0; for (int k = 0; k < h; ++k) e += (double) d[i * h + k] * d[i * h + k]; r[(size_t) i] = std::sqrt (e / h); }
                const int W = std::getenv ("VS_BW") ? atoi (std::getenv ("VS_BW")) : 20;
                for (int i = 0; i < nfr; ++i)
                {
                    win.clear();
                    for (int k = juce::jmax (0, i - W); k <= juce::jmin (nfr - 1, i + W); ++k) if (k < i - 3 || k > i + 3) win.push_back (r[(size_t) k]);
                    if (win.empty()) continue;
                    const size_t q = (size_t) (win.size() * (std::getenv ("VS_BP") ? atoi (std::getenv ("VS_BP")) : 60) / 100); std::nth_element (win.begin(), win.begin() + (long) q, win.end());
                    const double lim = win[q] * (std::getenv ("VS_BL") ? atof (std::getenv ("VS_BL")) : 1.413);   // +3 dB
                    if (r[(size_t) i] > lim && lim > 1e-6) g[(size_t) i] = lim / r[(size_t) i];
                }
                std::vector<double> gm ((size_t) nfr);   // widen each cut by a frame either side, then smooth
                for (int i = 0; i < nfr; ++i) { double m = 1.0; for (int k = juce::jmax (0, i - 1); k <= juce::jmin (nfr - 1, i + 1); ++k) m = std::min (m, g[(size_t) k]); gm[(size_t) i] = m; }
                auto gs = smooth (gm, hann (5));
                pk = 0;
                for (int i = 0; i < yLen; ++i)
                {
                    const double fp = (double) i / h - 0.5; const int a = juce::jlimit (0, nfr - 1, (int) std::floor (fp)), b = juce::jmin (nfr - 1, a + 1);
                    const double w = juce::jlimit (0.0, 1.0, fp - a), gg = (1 - w) * gs[(size_t) a] + w * gs[(size_t) b];
                    d[i] = (float) (d[i] * gg); pk = std::max (pk, (double) std::abs (d[i]));
                }
            }
        }
        if (pk > 1e-6) out.applyGain ((float) (0.89 / pk));

        if (outStartSec != nullptr) *outStartSec = t0;
        if (outScore != nullptr)
        {
            outScore->clear();
            for (const auto& nt : notes) outScore->push_back ({ nt.start - t0, nt.end - t0, nt.f0, nt.word, nt.part });
        }
        info = juce::String (G) + " syllables over " + juce::String ((int) notes.size()) + " notes ("
             + juce::String (endT - t0, 1) + "s), word by word";
        if (snapped > 0) info += ", " + juce::String (snapped) + " note(s) snapped to key";
        if (octApplied != 0) info += ", octave " + juce::String (octApplied > 0 ? "+" : "") + juce::String (octApplied);
        if (splits > 0) info += " - " + juce::String (splits) + " note(s) split to fit every syllable";
        return out;
    }
}
