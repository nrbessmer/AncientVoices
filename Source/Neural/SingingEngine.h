#pragma once
#include <JuceHeader.h>
#include "PitchAnalyzer.h"
#include "PSOLA.h"
#include "WorldSinger.h"
#ifndef VS_WORLD_DECL_ONLY
 #include "WorldImpl.h"   // the WORLD vocoder compiled once per binary (PluginEditor.cpp opts out)
#endif
#include <map>

//==============================================================================
// Turns a spoken take into an actual SUNG line.
//
// Re-pitching speech onto a melody is not enough - it still sounds spoken,
// because speech and singing differ in ARTICULATION, not just pitch:
//
//   * singing holds vowels and keeps consonants short (speech does neither)
//   * syllables land on note onsets
//   * sustained notes carry vibrato
//   * notes are joined by a short legato glide
//
// So we segment the speech into syllables, segment the melody into notes, pair
// them up, and build a non-uniform time warp: consonants play at natural speed,
// then the vowel is stretched to fill the rest of the note. Spare notes reuse
// the previous vowel (melisma), which is exactly what a singer does.
//==============================================================================
namespace Singing
{
    struct Params
    {
        float vibratoDepth = 0.30f;   // semitones
        float vibratoRate  = 5.5f;    // Hz
        float vibratoDelay = 0.18f;   // s before vibrato fades in
        float legatoMs     = 45.0f;   // glide between notes
        float consonantMax = 0.35f;   // consonant may use at most this fraction of a note
        bool  spread       = false;   // spread lyrics across the whole melody

        // --- advanced ---
        bool  autoOctave   = true;    // fold the melody into the voice's natural range
        int   octave       = 0;       // manual transpose (-2..+2) when autoOctave is off
        float anticipate   = 1.0f;    // 0..1: how much of the consonant lands BEFORE the beat
        float humanize     = 0.25f;   // 0..1: pitch drift + onset scoop
        int   harmonySemis = 0;       // 0 = off; otherwise interval of a second voice
        int   harmony2Semis = 0;      // optional third voice (choir)
        float harmonyLevel = 0.5f;    // level of the harmony voice
        bool  diatonic     = true;    // harmonise in the melody's key, not a fixed interval
        float dynamics     = 0.35f;   // 0..1: attack accent + sustain ease
        float formantShift = 1.0f;    // 0.7..1.4: vocal-tract size, pitch untouched
        double driftPhase  = 0.0;     // humanise phase offset (harmony uses its own)
        float adaptiveVib  = 1.0f;    // 0..1: scale vibrato with note length
        bool  snapToKey    = true;    // pull stray notes onto the detected scale
        int   keyOverride  = -1;      // 4.0: -1 = detect the key; else the major-scale tonic 0..11 (a minor key passes its relative major)
        float pitchSemis   = 0.0f;    // 4.0: transpose the sung line, semitones
        float fineCents    = 0.0f;    // 4.0: fine tune, cents
        float vowelOpen    = 0.5f;    // 0..1: open the vowel as the pitch climbs
        float overshoot    = 0.5f;    // 0..1: overshoot large leaps, then settle
        double minSyllableSec = 0.16; // a syllable is never sung faster than this
        int   expectedSyllables = 0;  // 2.16: syllables in the typed lyric (0 = unknown)
        int   engine = 1;             // 3.0: 1 = vocoder voice (WorldSinger, smoother), 0 = classic PSOLA
    };

    // 2.16: syllables in the typed lyric (English rules of thumb: vowel groups per word,
    // silent final e, at least one per word). Within ~10% on ordinary lyrics - enough
    // to tell the speech segmenter how many words it should be finding.
    inline int countSyllables (const juce::String& text)
    {
        int total = 0;
        for (auto w : juce::StringArray::fromTokens (text.toLowerCase(), " \t\r\n,.;:!?\"()-", ""))
        {
            w = w.retainCharacters ("abcdefghijklmnopqrstuvwxyz'");
            if (w.isEmpty()) continue;
            if (w.containsOnly ("0123456789")) { total += 2; continue; }
            int groups = 0; bool prevV = false;
            for (int i = 0; i < w.length(); ++i)
            {
                const bool v = juce::String ("aeiouy").containsChar (w[i]);
                if (v && ! prevV) ++groups;
                prevV = v;
            }
            if (groups > 1 && w.endsWith ("e") && ! w.endsWith ("le") && ! w.endsWith ("ee")) --groups;
            if (groups > 1 && w.endsWith ("ed") && ! w.endsWith ("ted") && ! w.endsWith ("ded")) --groups;
            total += juce::jmax (1, groups);
        }
        return total;
    }

    // steadyStart/steadyEnd bracket the most stationary part of the vowel - the
    // part a singer actually holds. Outside it lies the on-glide and the off-glide
    // (the "ow" of "cow"), which must NOT be stretched or the diphthong smears.
    // Consonants are not interchangeable. A plosive ("t") is a burst of a few tens
    // of milliseconds; a fricative ("s") sustains far longer; a nasal ("m") is
    // voiced and pitched. Giving them all the same slice of the note is why diction
    // smears - so we classify and budget each type separately.
    enum class ConsType { None, Plosive, Fricative, Nasal };

    struct Syllable   { double onsetStart = 0, nucleusStart = 0, nucleusEnd = 0,
                               steadyStart = 0, steadyEnd = 0;
                        ConsType cons = ConsType::None;
                        float gain = 1.0f; };   // evens out word-to-word level (set in sing())

    // Longest sensible duration for each consonant type, in seconds.
    inline double consonantBudget (ConsType t)
    {
        switch (t)
        {
            case ConsType::Plosive:   return 0.055;   // a burst, nothing more
            case ConsType::Fricative: return 0.150;   // "sss" can hold
            case ConsType::Nasal:     return 0.100;   // voiced hum
            default:                  return 0.080;
        }
    }
    struct Note       { double start = 0, end = 0; float f0 = 0.0f; int word = -1, part = 0; };   // seconds, track time; word/part: the lyric sung on it (-1 = held on from the note before)

    // one output span reading from one input span (linear within the span)
    struct WarpSeg    { double outStart, outEnd, inStart, inEnd; float f0 = 0.0f; double noteStart = 0.0, noteEnd = 0.0; float gain = 1.0f;
                        bool loop = false; };   // hold: wander through the input span instead of crawling

    //--------------------------------------------------------------------------
    // Split the speech into syllables: voiced, energetic runs are the nuclei;
    // whatever precedes a nucleus is its consonant onset.
    //--------------------------------------------------------------------------
    // `c` is the RAW (voicing-preserving) contour of the speech. Passing it in lets
    // sing() analyse the speech once instead of twice - it is the expensive step.
    inline std::vector<Syllable> segmentSyllables (const std::vector<float>& x, double sr, const Contour& c,
                                                   int expectedSyllables = 0)
    {
        std::vector<Syllable> out;
        if (x.size() < 2048 || c.isEmpty()) return out;

        const int hopSamples = juce::jmax (1, (int) (c.hopSec * sr));
        const int frames = (int) c.f0.size();

        // energy per frame
        std::vector<double> energy ((size_t) frames, 0.0);
        double meanE = 0.0;
        for (int i = 0; i < frames; ++i)
        {
            const int s = i * hopSamples;
            double e = 0.0; int cnt = 0;
            for (int k = s; k < juce::jmin ((int) x.size(), s + hopSamples); ++k) { e += (double) x[(size_t) k] * x[(size_t) k]; ++cnt; }
            energy[(size_t) i] = cnt ? std::sqrt (e / cnt) : 0.0;
            meanE += energy[(size_t) i];
        }
        meanE /= juce::jmax (1, frames);
        const double eThresh = meanE * 0.20;

        // voiced + energetic runs
        std::vector<std::pair<int,int>> runs;
        int i = 0;
        while (i < frames)
        {
            if (c.f0[(size_t) i] > 0.0f && energy[(size_t) i] > eThresh)
            {
                int j = i;
                while (j < frames && c.f0[(size_t) j] > 0.0f && energy[(size_t) j] > eThresh) ++j;
                runs.emplace_back (i, j);
                i = j;
            }
            else ++i;
        }
        if (runs.empty()) return out;

        // merge nuclei separated by a very short gap (same syllable, brief dropout)
        const int mergeGap = juce::jmax (1, (int) (0.050 / c.hopSec));
        std::vector<std::pair<int,int>> merged;
        merged.push_back (runs[0]);
        for (size_t k = 1; k < runs.size(); ++k)
        {
            if (runs[k].first - merged.back().second <= mergeGap) merged.back().second = runs[k].second;
            else merged.push_back (runs[k]);
        }

        const int minLenFrames = juce::jmax (1, (int) (0.045 / c.hopSec));

        // Split a voiced run at an internal energy VALLEY. Two syllables joined by a
        // voiced consonant ("a-man", "la-la") never break voicing, so they arrive here
        // as one long run; held as one vowel, the dip between them plays as a dropout
        // in the middle of the note, and the line has fewer words than it should.
        {
            const int edge = juce::jmax (2, (int) (0.07 / c.hopSec));
            const int win  = juce::jmax (2, (int) (0.08 / c.hopSec));
            std::vector<std::pair<int,int>> split;
            for (auto r : merged)
            {
                bool cut = true;
                while (cut)
                {
                    cut = false;
                    if (r.second - r.first < 2 * edge + 2) break;
                    int best = -1; double bestRatio = 0.45;
                    for (int m = r.first + edge; m < r.second - edge; ++m)
                    {
                        double l = 0.0, rr = 0.0;
                        for (int k = juce::jmax (r.first, m - win); k < m; ++k) l = juce::jmax (l, energy[(size_t) k]);
                        for (int k = m + 1; k <= juce::jmin (r.second - 1, m + win); ++k) rr = juce::jmax (rr, energy[(size_t) k]);
                        const double ratio = energy[(size_t) m] / juce::jmax (1.0e-9, juce::jmin (l, rr));
                        if (ratio < bestRatio) { bestRatio = ratio; best = m; }
                    }
                    if (best > 0)
                    {
                        split.emplace_back (r.first, best);
                        r.first = best + 1;
                        cut = true;
                    }
                }
                split.push_back (r);
            }
            merged = std::move (split);
        }

        // 2.16: split until the count matches the TYPED lyric. Fluent text-to-speech
        // runs words together ("in the", "light to-night") with only a shallow dip, so
        // the energy-valley pass above found barely half the syllables of a fast line
        // (measured: 7 of 13, 16 of 27). Each missed boundary meant two or three words
        // held as ONE vowel on one note - heard as words crammed together and garbled.
        // Look for the dip in the VOWEL band (300-3000 Hz), where l/n/m/r/w and
        // unstressed vowels sit clearly below their neighbours, and split the deepest
        // dips first, never leaving a piece shorter than ~60 ms.
        if (expectedSyllables > 0)
        {
            // 2.17: fragments shorter than a syllable are dropped after this block, so they must not
            // count towards the lyric's syllables here (a 20 ms blip in "Amazing grace" made the
            // binding count reach 14 and the sung line come out with 13)
            {
                const int tooShort = juce::jmax (1, (int) (0.045 / c.hopSec));
                merged.erase (std::remove_if (merged.begin(), merged.end(), [tooShort] (const std::pair<int, int>& r) { return r.second - r.first < tooShort; }), merged.end());
            }
            // vowel-band energy per contour frame (2nd-order band-pass, forward only -
            // a valley's position matters, a few ms of filter delay do not)
            std::vector<double> band ((size_t) frames, 0.0);
            {
                const double pi = juce::MathConstants<double>::pi;
                const double f0c = std::sqrt (300.0 * 3000.0), bw = 3000.0 - 300.0;
                const double K = std::tan (pi * f0c / sr), Q = f0c / bw;
                const double nrm = 1.0 / (1.0 + K / Q + K * K);
                const double b0 = K / Q * nrm, b2 = -b0, a1 = 2.0 * (K * K - 1.0) * nrm, a2 = (1.0 - K / Q + K * K) * nrm;
                double z1 = 0.0, z2 = 0.0;
                std::vector<float> y (x.size());
                for (size_t k = 0; k < x.size(); ++k)
                {
                    const double in = x[k], o = b0 * in + z1;
                    z1 = -a1 * o + z2; z2 = b2 * in - a2 * o; y[k] = (float) o;
                }
                for (int f = 0; f < frames; ++f)
                {
                    double e = 0.0; int cnt = 0;
                    for (int k = f * hopSamples; k < juce::jmin ((int) y.size(), (f + 1) * hopSamples); ++k) { e += (double) y[(size_t) k] * y[(size_t) k]; ++cnt; }
                    band[(size_t) f] = cnt ? std::sqrt (e / cnt) : 0.0;
                }
            }
            const int side = juce::jmax (2, (int) std::ceil (0.060 / c.hopSec));
            const int win  = juce::jmax (2, (int) std::ceil (0.100 / c.hopSec));
            int count = 0;
            for (auto& r : merged) if (r.second - r.first >= minLenFrames) ++count;
            while (count < expectedSyllables)
            {
                int bestRun = -1, bestM = -1; double bestRatio = 0.90;   // a dip of at least ~1 dB
                for (int ri = 0; ri < (int) merged.size(); ++ri)
                {
                    const auto r = merged[(size_t) ri];
                    for (int m = r.first + side; m < r.second - side; ++m)
                    {
                        double l = 0.0, rr = 0.0;
                        for (int k = juce::jmax (r.first, m - win); k < m; ++k) l = juce::jmax (l, band[(size_t) k]);
                        for (int k = m + 1; k <= juce::jmin (r.second - 1, m + win); ++k) rr = juce::jmax (rr, band[(size_t) k]);
                        // must be a local minimum, not a point on a slope
                        if (band[(size_t) m] > band[(size_t) (m - 1)] || band[(size_t) m] > band[(size_t) (m + 1)]) continue;
                        const double ratio = band[(size_t) m] / juce::jmax (1.0e-9, juce::jmin (l, rr));
                        if (ratio < bestRatio) { bestRatio = ratio; bestRun = ri; bestM = m; }
                    }
                }
                if (bestRun < 0) break;
                const auto r = merged[(size_t) bestRun];
                merged[(size_t) bestRun] = { r.first, bestM };
                merged.insert (merged.begin() + bestRun + 1, { bestM + 1, r.second });
                ++count;
            }

            // 3.0: the typed lyric's count is BINDING. Measured on "Amazing grace...": 17
            // nuclei for 14 syllables (no merge step existed), on "We rise...": 12 for 14
            // (no dip deep enough to split). Either way every later word landed on the
            // wrong note and a held consonant filled a whole note ("s" of "sound" = 1 s
            // of hiss). The reference engine never had this: it knew every word boundary.
            //  too many -> join the neighbours with the SHALLOWEST valley between them
            //              (the weakest evidence of a boundary), closest pair first on ties
            //  too few  -> cut the LONGEST nucleus at its deepest vowel-band point, or its
            //              middle when it has no dip at all
            auto valleyDepth = [&band] (int a1, int b2)   // band minimum between a1..b2 over the smaller peak
            {
                double pkL = 0.0, pkR = 0.0, mn = 1.0e30; const int mid = (a1 + b2) / 2;
                for (int k = a1; k < mid; ++k) pkL = juce::jmax (pkL, band[(size_t) k]);
                for (int k = mid; k < b2; ++k) pkR = juce::jmax (pkR, band[(size_t) k]);
                for (int k = a1; k < b2; ++k) mn = juce::jmin (mn, band[(size_t) k]);
                return mn / juce::jmax (1.0e-9, juce::jmin (pkL, pkR));   // near 1 = no real dip
            };
            while ((int) merged.size() > expectedSyllables && merged.size() > 1)
            {
                int bestK = -1; double bestScore = -1.0;
                for (int k = 0; k + 1 < (int) merged.size(); ++k)
                {
                    const auto a = merged[(size_t) k], b = merged[(size_t) k + 1];
                    const double gapSec = (b.first - a.second) * c.hopSec;
                    if (gapSec > 0.25) continue;                                  // a real pause: never join across it
                    const double score = valleyDepth (a.first, b.second) - 0.5 * gapSec;
                    if (score > bestScore) { bestScore = score; bestK = k; }
                }
                if (bestK < 0) break;
                merged[(size_t) bestK].second = merged[(size_t) bestK + 1].second;
                merged.erase (merged.begin() + bestK + 1);
            }
            while ((int) merged.size() < expectedSyllables)
            {
                int longest = -1, len = 0;
                for (int k = 0; k < (int) merged.size(); ++k)
                    if (merged[(size_t) k].second - merged[(size_t) k].first > len) { len = merged[(size_t) k].second - merged[(size_t) k].first; longest = k; }
                if (longest < 0 || len < 2 * minLenFrames + 2) break;
                const auto r = merged[(size_t) longest];
                int cut = (r.first + r.second) / 2; double mn = 1.0e30;
                for (int m = r.first + minLenFrames; m < r.second - minLenFrames; ++m)
                    if (band[(size_t) m] < mn) { mn = band[(size_t) m]; cut = m; }
                merged[(size_t) longest] = { r.first, cut };
                merged.insert (merged.begin() + longest + 1, { cut + 1, r.second });
            }
        }

        if (std::getenv ("VS_DBG_SEG")) { fprintf (stderr, "seg: after count loops %d pieces (want %d):", (int) merged.size(), expectedSyllables); for (auto& r : merged) fprintf (stderr, " %.2f-%.2f", r.first * c.hopSec, r.second * c.hopSec); fprintf (stderr, "\n"); }
        // Trim each nucleus to its STRONG part. Speech lets words fade in and out;
        // held on a note, those quiet edges read as the voice breaking up.
        const int minLen = juce::jmax (1, (int) (0.045 / c.hopSec));
        for (auto& r : merged)
        {
            const auto untrimmed = r;
            double pk = 0.0;
            for (int k = r.first; k < r.second; ++k) pk = juce::jmax (pk, energy[(size_t) k]);
            const int keep = minLen;
            while (r.second - r.first > keep && energy[(size_t) (r.second - 1)] < 0.25 * pk) --r.second;
            while (r.second - r.first > keep && energy[(size_t) r.first] < 0.12 * pk) ++r.first;
            // 2.17: with a typed lyric the count is binding - a piece the trim made too short would be
            // dropped below and the line would sing one syllable short, so keep its untrimmed span
            if (expectedSyllables > 0 && r.second - r.first < minLen) r = untrimmed;
        }

        // drop nuclei that are too short to be a syllable (with a typed lyric: only ones that were
        // already too short before trimming - the count loops above never make those)
        const double maxCons = 0.16;                       // a consonant is never longer than this
        double prevEnd = 0.0;
        for (auto& r : merged)
        {
            if (r.second - r.first < minLen) continue;
            Syllable sy;
            sy.nucleusStart = r.first  * c.hopSec;
            sy.nucleusEnd   = r.second * c.hopSec;

            // The consonant is the AUDIBLE run just before the vowel - not the whole
            // gap, which would drag in TTS lead-in silence (a silent "consonant"
            // otherwise ate up to 35% of the first note).
            double cs = juce::jmax (prevEnd, sy.nucleusStart - maxCons);
            int fi = juce::jlimit (0, frames - 1, (int) (cs / c.hopSec));
            const int ni = juce::jlimit (0, frames - 1, (int) (sy.nucleusStart / c.hopSec));
            while (fi < ni && energy[(size_t) fi] < eThresh * 0.5) ++fi;   // skip silence
            sy.onsetStart = juce::jmin ((double) fi * c.hopSec, sy.nucleusStart);

            // Classify the consonant.
            //
            // Zero-crossing rate cannot separate a plosive from a fricative - a
            // plosive burst IS noise. What separates them is DURATION: a burst lasts
            // a few tens of milliseconds, a fricative sustains.
            //
            // A nasal is voiced, so it never appears in the unvoiced gap at all - the
            // voiced-run detector swallows it into the vowel. We find it instead as a
            // quiet voiced murmur at the FRONT of the nucleus, and split it off.
            {
                // Unvoiced onset first: a short burst is a plosive, sustained noise a
                // fricative. Duration - not zero-crossing rate - separates them.
                const double consSec = sy.nucleusStart - sy.onsetStart;
                if (consSec <= 0.001)      sy.cons = ConsType::None;
                else if (consSec < 0.060)  sy.cons = ConsType::Plosive;
                else                       sy.cons = ConsType::Fricative;

                // Only hunt for a nasal murmur when no real unvoiced consonant came
                // first. Otherwise the ramp-up of a vowel after "s" is mistaken for a
                // murmur and the vowel's attack gets chopped off.
                if (consSec < 0.025)
                {
                    double peakE = 0.0;
                    for (int fr = r.first; fr < r.second && fr < frames; ++fr)
                        peakE = juce::jmax (peakE, energy[(size_t) fr]);

                    int murmur = r.first;
                    const int maxMurmur = r.first + juce::jmax (1, (int) (0.090 / c.hopSec));
                    while (murmur < r.second && murmur < maxMurmur
                           && energy[(size_t) murmur] < 0.45 * peakE
                           && c.f0[(size_t) murmur] > 0.0f)          // a murmur is VOICED
                        ++murmur;

                    if ((murmur - r.first) * c.hopSec >= 0.030)
                    {
                        sy.cons         = ConsType::Nasal;
                        sy.onsetStart   = juce::jmin (sy.onsetStart, (double) r.first * c.hopSec);
                        sy.nucleusStart = murmur * c.hopSec;
                    }
                }
            }

            // Steady region: the stretch of the nucleus whose spectrum moves least.
            // Use frame-to-frame change in (energy, pitch) as a cheap proxy.
            {
                // measured on the post-split nucleus: otherwise a nasal's murmur looks
                // like the steadiest part, and a held note would sustain the hum
                const int a = juce::jlimit (0, frames - 1, (int) (sy.nucleusStart / c.hopSec));
                const int b = juce::jlimit (0, frames - 1, (int) (sy.nucleusEnd   / c.hopSec));
                const int len = b - a;
                if (len >= 4)
                {
                    std::vector<double> change ((size_t) len, 0.0);
                    for (int k = 1; k < len; ++k)
                    {
                        const double de = std::abs (energy[(size_t) (a + k)] - energy[(size_t) (a + k - 1)])
                                          / juce::jmax (1.0e-6, meanE);
                        const double df = (c.f0[(size_t) (a + k)] > 0 && c.f0[(size_t) (a + k - 1)] > 0)
                                        ? std::abs (c.f0[(size_t) (a + k)] - c.f0[(size_t) (a + k - 1)]) / 50.0 : 0.0;
                        change[(size_t) k] = de + df;
                    }
                    // Lowest-change window among the STRONG frames of the vowel. Picking
                    // on change alone often chose a quiet decaying tail (measured 20 dB
                    // below the word), and a note held on that sounded like a dropout.
                    // The window is also longer (half the vowel, >= 60 ms): a 40 ms
                    // snippet stretched over a one-second note repeats a handful of
                    // grains and turns buzzy.
                    double peakE = 0.0;
                    for (int k = 0; k < len; ++k) peakE = juce::jmax (peakE, energy[(size_t) (a + k)]);
                    const int wlen = juce::jlimit (2, juce::jmax (2, len - 2),
                                                   juce::jmax (len / 2, (int) std::ceil (0.060 / c.hopSec)));
                    double best = std::numeric_limits<double>::max(); int bs = a + len / 4, be = juce::jmin (b, bs + wlen);
                    for (int st = 1; st + wlen < len; ++st)
                    {
                        double acc = 0.0; bool strong = true; int unvoiced = 0;
                        for (int k = st; k < st + wlen; ++k)
                        {
                            acc += change[(size_t) k];
                            if (energy[(size_t) (a + k)] < 0.45 * peakE) strong = false;
                            if (c.f0[(size_t) (a + k)] <= 0.0f) ++unvoiced;
                        }
                        if (! strong) acc += 1.0e6;          // only fall back to weak frames if nothing else fits
                        // An unvoiced frame (s, sh, t, breath) inside the window is the worst
                        // choice of all: a held note loops this window, so the hiss repeated
                        // every ~140 ms - heard as a stutter / broken-up sustain.
                        acc += 1.0e8 * unvoiced;
                        if (acc < best) { best = acc; bs = a + st; be = a + st + wlen; }
                    }
                    // still unvoiced at the edges (short vowel)? shrink to the longest voiced run
                    {
                        int rs = bs, re = bs, cs = bs;
                        for (int k = bs; k <= be; ++k)
                        {
                            const bool v = k < be && c.f0[(size_t) k] > 0.0f;
                            if (! v) { if (k - cs > re - rs) { rs = cs; re = k; } cs = k + 1; }
                        }
                        if (re - rs >= 2) { bs = rs; be = re; }
                    }
                    sy.steadyStart = bs * c.hopSec;
                    sy.steadyEnd   = be * c.hopSec;
                }
                else { sy.steadyStart = sy.nucleusStart; sy.steadyEnd = sy.nucleusEnd; }
            }

            out.push_back (sy);
            prevEnd = sy.nucleusEnd;
        }
        if (std::getenv ("VS_DBG_SEG")) fprintf (stderr, "seg: %d syllables out\n", (int) out.size());
        return out;
    }

    //--------------------------------------------------------------------------
    // Split the melody into notes: runs of one quantised pitch, long enough to
    // count. Rests (f0 == 0) break notes apart.
    //--------------------------------------------------------------------------
    inline std::vector<Note> segmentNotes (const Contour& melody, double startSec,
                                           const std::vector<double>& onsets = {},
                                           double minNoteSec = 0.09)
    {
        std::vector<Note> notes;
        if (melody.isEmpty()) return notes;

        const int first = juce::jlimit (0, (int) melody.f0.size() - 1,
                                        (int) ((startSec - melody.t0) / melody.hopSec));
        int i = first;
        const int n = (int) melody.f0.size();

        while (i < n)
        {
            const float f = melody.f0[(size_t) i];
            if (f <= 0.0f) { ++i; continue; }
            int j = i;
            while (j < n && std::abs (melody.f0[(size_t) j] - f) < 0.5f) ++j;

            const double s = melody.t0 + i * melody.hopSec, e = melody.t0 + j * melody.hopSec;

            // Re-articulated notes keep the same pitch, so pitch alone cannot split
            // them. Cut the run at any energy onset that falls inside it.
            std::vector<double> cuts { s };
            for (double o : onsets)
                if (o > s + minNoteSec && o < e - minNoteSec && o - cuts.back() >= minNoteSec)
                    cuts.push_back (o);
            cuts.push_back (e);

            for (size_t k = 0; k + 1 < cuts.size(); ++k)
                if (cuts[k + 1] - cuts[k] >= minNoteSec)
                    notes.push_back ({ cuts[k], cuts[k + 1], f });

            i = j;
        }
        return notes;
    }

    //--------------------------------------------------------------------------
    // Fold the melody into the voice's natural range. A TTS voice speaking around
    // 190 Hz asked to sing at 440 Hz sounds thin and unnatural; singers simply
    // choose their octave. Returns the octave shift applied.
    inline int fitToVoiceRange (std::vector<Note>& notes, double speechMedianHz)
    {
        if (notes.empty() || speechMedianHz <= 0.0) return 0;

        std::vector<float> f;
        for (auto& n : notes) f.push_back (n.f0);
        std::sort (f.begin(), f.end());
        const double medNote = f[f.size() / 2];
        if (medNote <= 0.0) return 0;

        // singers sit well above their speaking pitch (3.0: 1.7x, was 1.25x - a male TTS voice
        // was folded down to ~73 Hz, a growl the vocoder renders faithfully as rough)
        const double ideal = speechMedianHz * 1.7;
        const int oct = juce::jlimit (-2, 2, (int) std::lround (std::log2 (medNote / ideal)));
        if (oct == 0) return 0;

        const double mult = std::pow (2.0, -oct);
        for (auto& n : notes) n.f0 = (float) (n.f0 * mult);
        return -oct;
    }

    //--------------------------------------------------------------------------
    // Key detection + diatonic harmony.
    //
    // A fixed "+4 semitones" third is wrong roughly half the time: in a major key
    // some degrees take a minor third above. So detect the key from the melody
    // (duration-weighted pitch-class histogram vs the 12 major rotations - a minor
    // key shares its relative major's set) and harmonise by SCALE DEGREES.
    //--------------------------------------------------------------------------
    inline int detectKey (const std::vector<Note>& notes)
    {
        double weight[12] = {};
        for (const auto& n : notes)
        {
            if (n.f0 <= 0.0f) continue;
            const int midi = (int) std::lround (69.0 + 12.0 * std::log2 (n.f0 / 440.0));
            weight[((midi % 12) + 12) % 12] += juce::jmax (0.0, n.end - n.start);
        }
        static const int major[7] = { 0, 2, 4, 5, 7, 9, 11 };
        int bestKey = 0; double bestScore = -1.0;
        for (int k = 0; k < 12; ++k)
        {
            double in = 0.0, out = 0.0;
            for (int pc = 0; pc < 12; ++pc)
            {
                bool inScale = false;
                for (int d : major) if (((k + d) % 12) == pc) { inScale = true; break; }
                (inScale ? in : out) += weight[pc];
            }
            const double score = in - 1.5 * out;      // penalise notes outside the key
            if (score > bestScore) { bestScore = score; bestKey = k; }
        }
        return bestKey;
    }

    // Move a note by `steps` scale degrees within `key`. Falls back to the nearest
    // scale tone if the melody note is chromatic.
    inline float diatonicShift (float f0, int key, int steps)
    {
        if (f0 <= 0.0f || steps == 0) return f0;
        static const int sc[7] = { 0, 2, 4, 5, 7, 9, 11 };   // major scale degrees

        const int midi = (int) std::lround (69.0 + 12.0 * std::log2 (f0 / 440.0));
        const int rel  = ((midi - key) % 12 + 12) % 12;
        const int oct  = (midi - key - rel) / 12;

        int degree = 0, bestDist = 99;
        for (int d = 0; d < 7; ++d)
        {
            const int dist = std::abs (sc[d] - rel);
            if (dist < bestDist) { bestDist = dist; degree = d; }
        }
        int nd = degree + steps;
        int octShift = (int) std::floor (nd / 7.0);
        nd -= octShift * 7;

        const int outMidi = key + (oct + octShift) * 12 + sc[nd];
        return (float) (440.0 * std::pow (2.0, (outMidi - 69) / 12.0));
    }

    // Semitone quantisation alone still leaves tracker slips a semitone out of key.
    // Pull every note onto the nearest tone of the detected scale.
    inline int snapNotesToKey (std::vector<Note>& notes, int key)
    {
        static const int sc[7] = { 0, 2, 4, 5, 7, 9, 11 };
        int moved = 0;
        for (auto& n : notes)
        {
            if (n.f0 <= 0.0f) continue;
            const int midi = (int) std::lround (69.0 + 12.0 * std::log2 (n.f0 / 440.0));
            const int rel  = ((midi - key) % 12 + 12) % 12;

            int bestPc = rel, bestDist = 99;
            for (int d = 0; d < 7; ++d)
            {
                const int dist = std::abs (sc[d] - rel);
                if (dist < bestDist) { bestDist = dist; bestPc = sc[d]; }
            }
            if (bestPc != rel)
            {
                const int outMidi = midi + (bestPc - rel);
                n.f0 = (float) (440.0 * std::pow (2.0, (outMidi - 69) / 12.0));
                ++moved;
            }
        }
        return moved;
    }

    inline void transpose (std::vector<Note>& notes, int octaves)
    {
        if (octaves == 0) return;
        const double m = std::pow (2.0, octaves);
        for (auto& n : notes) n.f0 = (float) (n.f0 * m);
    }

    //--------------------------------------------------------------------------
    // Assign syllables to notes, then build the time warp.
    //--------------------------------------------------------------------------
    inline std::vector<WarpSeg> buildWarp (const std::vector<Syllable>& syls,
                                           const std::vector<Note>& notes,
                                           double /*startSec (unused: see below)*/, const Params& p,
                                           double& outLenSec)
    {
        std::vector<WarpSeg> segs;
        outLenSec = 0.0;
        if (syls.empty() || notes.empty()) return segs;

        // The output timeline is ALWAYS zero-based, anchored to where the melody
        // actually begins - NOT to the "Vocal Starts At" slider or the host
        // timeline. Referencing an unrelated slider here was making every note time
        // negative when the melody was recorded mid-song (t0 > 0), which collapsed
        // outLenSec to 0 and forced the spoken-word fallback.
        const double melodyStart = notes.front().start;

        const int nSyl = (int) syls.size(), nNote = (int) notes.size();

        // Assign syllables to notes. Every syllable is used - none are dropped.
        //  * fewer syllables than notes -> spare notes sustain the previous vowel (melisma)
        //  * more syllables than notes  -> a note carries several, sharing its time
        std::vector<std::vector<int>> sylsForNote ((size_t) nNote);

        // Distribute syllables EVENLY across the whole melody, so the lyrics span the
        // entire recorded line - not crammed onto the first few notes (which made the
        // words rush past in the opening second while the rest of the melody ran on
        // empty). Each syllable lands on the note at its proportional position.
        if (nSyl >= nNote)
        {
            // more (or equal) syllables than notes: every note gets its share
            for (int sIdx = 0; sIdx < nSyl; ++sIdx)
            {
                const int note = juce::jlimit (0, nNote - 1,
                                               (int) ((double) sIdx * nNote / nSyl));
                sylsForNote[(size_t) note].push_back (sIdx);
            }
        }
        else
        {
            // fewer syllables than notes: place each syllable on an evenly spaced
            // note across the FULL span; the notes between them become held/melisma
            // (capped) so the phrase still reaches the end of the melody.
            for (int k = 0; k < nSyl; ++k)
            {
                const int note = juce::jlimit (0, nNote - 1,
                                               (int) std::round ((double) k * (nNote - 1) / juce::jmax (1, nSyl - 1)));
                sylsForNote[(size_t) note].push_back (k);
            }

            // A phrase starts after a rest. Its first note must begin a NEW word: a
            // singer does not carry the last vowel across a breath. Pull the next
            // assigned word forward onto it (the note it leaves becomes a held note).
            for (int k = 1; k < nNote; ++k)
            {
                const bool afterRest = notes[(size_t) k].start - notes[(size_t) (k - 1)].end > 0.15;
                if (! afterRest || ! sylsForNote[(size_t) k].empty()) continue;
                for (int q = k + 1; q < nNote; ++q)
                    if (! sylsForNote[(size_t) q].empty())
                    {
                        const bool qIsPhraseStart = notes[(size_t) q].start - notes[(size_t) (q - 1)].end > 0.15;
                        if (qIsPhraseStart && sylsForNote[(size_t) q].size() == 1) break;   // don't rob another phrase start
                        sylsForNote[(size_t) k].push_back (sylsForNote[(size_t) q].front());
                        sylsForNote[(size_t) q].erase (sylsForNote[(size_t) q].begin());
                        break;
                    }
            }
        }

        auto natLen = [&syls] (int i)
        {
            const auto& sy = syls[(size_t) i];
            return juce::jmax (0.02, sy.nucleusEnd - sy.onsetStart);
        };

        // TRACK-LOCKED timeline. Output time t corresponds to track time
        // melodyStart + t, for EVERY note - rests included. The previous design ran its
        // own cursor that skipped rests and stretched short notes, so after the first
        // rest every syllable arrived early and landed on the wrong note (measured:
        // half a second early after one rest, and the last notes of a phrase never
        // sung at all). Now a note's syllables live inside that note.
        //
        // A word that needs more time than its note has may borrow the rest that
        // follows (never the next note); beyond that it is sung faster - a singer
        // shortens a word to stay on the beat, never drags the beat.
        int lastSyl = -1;
        int notesSinceSyllable = 0;
        const int melismaCap = p.spread ? 64 : 6;
        for (int k = 0; k < nNote; ++k)
        {
            const double a = notes[(size_t) k].start - melodyStart;
            const double bNote = notes[(size_t) k].end - melodyStart;
            if (bNote - a <= 0.0) continue;
            const double nextStart = (k + 1 < nNote) ? notes[(size_t) (k + 1)].start - melodyStart : bNote + 0.4;
            const float noteF0 = notes[(size_t) k].f0;

            const auto& list = sylsForNote[(size_t) k];
            if (list.empty())
            {
                // Melisma: hold the previous vowel's STEADY part on this note. Reading
                // the whole nucleus again re-played the vowel's on-glide on every note,
                // heard as a hiccup at each pitch change.
                if (lastSyl < 0 || notesSinceSyllable >= melismaCap) continue;
                if (k > 0 && notes[(size_t) k].start - notes[(size_t) (k - 1)].end > 0.15) continue;   // no vowel across a breath
                ++notesSinceSyllable;
                const auto& sy = syls[(size_t) lastSyl];
                const double ss = juce::jlimit (sy.nucleusStart, sy.nucleusEnd, sy.steadyStart > 0 ? sy.steadyStart : sy.nucleusStart);
                const double se = juce::jlimit (ss, sy.nucleusEnd, sy.steadyEnd > 0 ? sy.steadyEnd : sy.nucleusEnd);
                const bool usable = se - ss > 0.03;
                segs.push_back ({ a, bNote, usable ? ss : sy.nucleusStart, usable ? se : sy.nucleusEnd, noteF0, a, bNote, sy.gain, true });
                outLenSec = juce::jmax (outLenSec, bNote);
                continue;
            }
            notesSinceSyllable = 0;

            // time the words on this note need, sung at most ~1.8x faster than spoken
            double total = 0.0, need = 0.0;
            for (int i : list) { total += natLen (i); need += juce::jmax (0.07, natLen (i) * 0.55); }
            const double b = juce::jmax (bNote, juce::jmin (a + need, nextStart - 0.015));
            const double spanLen = b - a;
            outLenSec = juce::jmax (outLenSec, b);

            const double noteOut0 = a, noteOut1 = b;
            double cursor = a;
            for (int i : list)
            {
                // 2.16: several syllables on one note are sung as an EVEN rhythmic
                // subdivision of the note (two eighths, three triplets...), each with its own
                // sustained vowel - the way a singer re-articulates a repeated note. Sharing
                // the note in proportion to the SPOKEN syllable lengths kept the speech
                // rhythm on a single pitch: heard as words crammed in, chanted, not sung.
                const double share = list.size() > 1 ? spanLen / (double) list.size()
                                                     : spanLen * (natLen (i) / total);
                const double t0 = cursor, t1 = cursor + share;
                cursor = t1;
                lastSyl = i;

                const auto& sy = syls[(size_t) i];

                const double consNat = juce::jmax (0.0, sy.nucleusStart - sy.onsetStart);
                const double consDur = juce::jmin (juce::jmin (consNat, consonantBudget (sy.cons)),
                                                   share * p.consonantMax);

                // the consonant may lead the beat, but never back into the previous
                // note's sung time by more than its own length
                const double lead = juce::jmin (0.10, consDur * juce::jlimit (0.0f, 1.0f, p.anticipate));
                const double cStart = juce::jmax (0.0, t0 - lead);

                // The early consonant ENDS the previous word's vowel. Segments of the
                // previous word that were scheduled after cStart used to play AFTER the
                // consonant had begun - a 20 ms blip of the old vowel in the middle of
                // the new consonant, heard as a hiccup at word joins.
                if (consDur > 0.001)
                {
                    for (size_t q = 0; q < segs.size();)
                    {
                        auto& g = segs[q];
                        if (g.outEnd > cStart && g.outStart < t0)
                        {
                            if (g.outStart >= cStart) { segs.erase (segs.begin() + (long) q); continue; }
                            // squeeze the vowel into the time left (whole vowel kept), but
                            // never read it more than 2x faster - beyond that drop its tail
                            const double keep = cStart - g.outStart;
                            if (! g.loop && (g.inEnd - g.inStart) > 2.0 * keep) g.inEnd = g.inStart + 2.0 * keep;
                            g.outEnd = cStart;
                        }
                        ++q;
                    }
                }

                if (consDur > 0.001)
                    segs.push_back ({ cStart, cStart + consDur, sy.nucleusStart - consDur, sy.nucleusStart, noteF0, noteOut0, noteOut1,
                                      juce::jmin (sy.gain, 1.4f) });   // a boosted 's' turns harsh: lift consonants only a little

                const double vStart = juce::jmax (cStart + consDur, t0);
                const double vRoom  = t1 - vStart;
                if (vRoom > 0.001)
                {
                    const double ns = sy.nucleusStart, ne = sy.nucleusEnd;
                    const double ss = juce::jlimit (ns, ne, sy.steadyStart > 0 ? sy.steadyStart : ns);
                    const double se = juce::jlimit (ss, ne, sy.steadyEnd   > 0 ? sy.steadyEnd   : ne);
                    const double head = ss - ns, tail = ne - se, steady = se - ss;

                    const bool sustain = steady > 0.02 && vRoom > (head + tail) + 1.5 * steady;
                    if (sustain)
                    {
                        const double hOut = juce::jmin (head, vRoom * 0.25);
                        const double tOut = juce::jmin (tail, vRoom * 0.25);
                        const double sOut = vRoom - hOut - tOut;
                        double cur = vStart;
                        if (hOut > 0.001) { segs.push_back ({ cur, cur + hOut, ns, ss, noteF0, noteOut0, noteOut1, sy.gain }); cur += hOut; }
                        segs.push_back ({ cur, cur + sOut, ss, se, noteF0, noteOut0, noteOut1, sy.gain, sOut > 1.5 * steady });
                        cur += sOut;
                        if (tOut > 0.001) segs.push_back ({ cur, t1, se, ne, noteF0, noteOut0, noteOut1, sy.gain });
                    }
                    else
                    {
                        // a note too short for the whole vowel: sing it at most 2x faster,
                        // and beyond that let the vowel's tail go (staying on the beat)
                        const double neFit = juce::jmin (ne, ns + 2.0 * vRoom);
                        segs.push_back ({ vStart, t1, ns, neFit, noteF0, noteOut0, noteOut1, sy.gain });
                    }
                }
            }
        }

        std::sort (segs.begin(), segs.end(),
                   [] (const WarpSeg& a, const WarpSeg& b) { return a.outStart < b.outStart; });
        return segs;
    }

    //--------------------------------------------------------------------------
    inline double inTimeAt (const std::vector<WarpSeg>& segs, double tOut)
    {
        if (segs.empty()) return tOut;
        if (tOut <= segs.front().outStart) return segs.front().inStart;

        // binary search on outStart
        size_t lo = 0, hi = segs.size() - 1;
        while (lo < hi)
        {
            const size_t mid = (lo + hi + 1) / 2;
            if (segs[mid].outStart <= tOut) lo = mid; else hi = mid - 1;
        }
        const auto& s = segs[lo];
        if (tOut >= s.outEnd) return s.inEnd;
        if (s.loop && s.inEnd - s.inStart > 0.02)
        {
            // Held vowel: move through the steady span at a natural pace and turn
            // around at its ends (ping-pong). Crawling through it slowly re-used the
            // same few glottal periods hundreds of times - measured as a perfectly
            // periodic (correlation 1.00), buzzy, robotic tone. A held note should
            // vary cycle to cycle like a real voice.
            //
            // 2.12: no hard turnarounds. Ping-pong reversed at the very edges of the span
            // every ~140 ms, and the edges touch the consonant/vowel transitions - a
            // breathy burst repeated in rhythm, heard as a stutter. Now the read point
            // wanders smoothly (three incommensurate sines) around the MIDDLE of the
            // steady span, never closer than ~8% to an edge, easing in from the span
            // start and back out to the span end so the joins stay continuous.
            const double L = s.inEnd - s.inStart, tt = tOut - s.outStart, segLen = s.outEnd - s.outStart;
            const double mid = 0.5 * (s.inStart + s.inEnd), A = 0.42 * L;
            const double tw = 2.0 * juce::MathConstants<double>::pi;
            const double w = 0.55 * std::sin (tw * 1.10 * tt) + 0.30 * std::sin (tw * 2.30 * tt + 1.3)
                           + 0.15 * std::sin (tw * 4.10 * tt + 2.1);
            auto ease = [] (double x) { x = juce::jlimit (0.0, 1.0, x); return x * x * (3.0 - 2.0 * x); };
            const double ramp = juce::jmin (0.08, 0.3 * segLen);
            double pos = mid + A * w;
            pos = s.inStart + (pos - s.inStart) * ease (tt / ramp);
            pos = s.inEnd   + (pos - s.inEnd)   * ease ((segLen - tt) / ramp);
            return juce::jlimit (s.inStart, s.inEnd, pos);
        }
        const double u = (tOut - s.outStart) / juce::jmax (1.0e-9, s.outEnd - s.outStart);
        return s.inStart + u * (s.inEnd - s.inStart);
    }

    // Deterministic smooth "noise" for humanising: incommensurate sines, so the
    // drift never repeats but the render is reproducible.
    inline double smoothDrift (double t, double phase = 0.0)
    {
        t += phase;
        return 0.6 * std::sin (2.0 * juce::MathConstants<double>::pi * 0.31 * t + 1.7)
             + 0.3 * std::sin (2.0 * juce::MathConstants<double>::pi * 0.73 * t + 0.4)
             + 0.1 * std::sin (2.0 * juce::MathConstants<double>::pi * 1.90 * t + 2.9);
    }

    // note pitch + legato glide + vibrato that fades in on sustained notes
    // Pitch at output time tOut, read from the warp segments (which already carry
    // each note's f0 and its output span on the cursor timeline). This replaces the
    // old note-time lookup, which broke once the output timeline stopped matching
    // note times. pitchMult applies a harmony interval.
    inline float segPitchAt (const std::vector<WarpSeg>& segs, double tOut, const Params& p,
                             double pitchMult = 1.0)
    {
        if (segs.empty()) return 0.0f;

        // find the segment covering tOut (segments are sorted by outStart) and the
        // pitch of the PREVIOUS note (for legato glide + leap overshoot).
        // binary search (segments are sorted by outStart; this runs once per output frame)
        auto it = std::upper_bound (segs.begin(), segs.end(), tOut,
                                    [] (double t, const WarpSeg& g) { return t < g.outStart; });
        const WarpSeg* seg = it == segs.begin() ? &segs.front() : &*(it - 1);
        const size_t segIdx = (size_t) (seg - segs.data());

        // pitch of the previous note (last note starting before this one)
        float prevNoteF0 = 0.0f; double prevNoteEnd = -1.0e9;
        for (const auto& g : segs) {
            if (g.noteStart < seg->noteStart) { prevNoteF0 = g.f0; prevNoteEnd = g.noteEnd; }
            else break;
        }
        // 2.17: after a rest the voice starts fresh on the new note (scoop only) - gliding in from
        // a note that ended a breath ago is the siren-like swoop heard at phrase starts
        if (seg->noteStart - prevNoteEnd > 0.15) prevNoteF0 = 0.0f;

        double f = seg->f0 * pitchMult;
        if (f <= 0.0) return 0.0f;

        // time into the note. 2.17: a syllable's consonant is placed just BEFORE its note, so tau can be
        // negative there; the glide and the scoop are measured from the note start, never before it.
        // (Negative tau extrapolated both: the glide started an octave below the previous note and swept
        // up for 150 ms, the scoop dipped by over 100 cents - the "swoops" measured against real singers.)
        const double tau = juce::jmax (0.0, tOut - seg->noteStart);
        const double noteLen = juce::jmax (1.0e-3, seg->noteEnd - seg->noteStart);

        // LEGATO glide + leap OVERSHOOT, in the log-pitch domain. These were stranded
        // in the old note-time lookup and never reached the output after the timeline
        // rewrite - restoring them here is what makes the LEGATO and OVERSHOOT
        // controls audible again.
        if (prevNoteF0 > 0.0f)
        {
            const double prev = prevNoteF0 * pitchMult;
            const double glide = p.legatoMs / 1000.0;
            const double leapSemis = std::abs (12.0 * std::log2 (f / juce::jmax (1.0, prev)));

            if (glide > 0.0 && tau < glide)
            {
                const double u = tau / glide;
                f = prev * std::pow (f / prev, u);             // glide from previous pitch
            }
            else if (p.overshoot > 0.001f && leapSemis > 3.0 && tau < glide + 0.09)
            {
                // overshoot past the target on a big leap, then settle
                const double amt = p.overshoot * juce::jmin (1.0, leapSemis / 7.0) * 22.0;  // cents
                const double u = (tau - glide) / 0.09;
                const double env = std::sin (juce::MathConstants<double>::pi * juce::jlimit (0.0, 1.0, u));
                const double dir = f > prev ? 1.0 : -1.0;
                f *= std::pow (2.0, dir * amt * env / 1200.0);
            }
        }

        // vibrato, ramped in, scaled by note length (adaptive)
        if (p.vibratoDepth > 0.001f)
        {
            const double ramp = juce::jlimit (0.0, 1.0, (tau - p.vibratoDelay) / 0.25);
            if (ramp > 0.0)
            {
                const double lenScale = 1.0 - p.adaptiveVib
                                      + p.adaptiveVib * juce::jlimit (0.0, 1.0, (noteLen - 0.25) / 0.75);
                // A singer's vibrato is not a sine generator: its rate wanders a few
                // percent and its depth breathes. A perfectly regular vibrato is one of
                // the strongest "synthetic" cues, so both are modulated slowly here.
                const double twoPi = 2.0 * juce::MathConstants<double>::pi;
                const double ph    = twoPi * p.vibratoRate * tau
                                   + 0.55 * std::sin (twoPi * 0.83 * tau + p.driftPhase + seg->noteStart)   // rate wander (+-~8%)
                                   + 0.25 * std::sin (twoPi * 1.37 * tau + 2.1 * p.driftPhase);
                const double breathe = 1.0 + 0.22 * std::sin (twoPi * 0.61 * tau + 1.3 + seg->noteStart * 3.1);
                const double v = p.vibratoDepth * ramp * lenScale * breathe * std::sin (ph);
                f *= std::pow (2.0, v / 12.0);
            }
        }

        // humanise: scoop + drift + micro-jitter
        if (p.humanize > 0.001f)
        {
            const double twoPi = 2.0 * juce::MathConstants<double>::pi;
            const double driftCents = 6.0 * p.humanize * smoothDrift (tOut, p.driftPhase);
            const double scoopCents = -28.0 * p.humanize * std::exp (-tau / 0.045);
            // fast, small, irregular pitch flutter (a real larynx never holds a pitch
            // dead still): three incommensurate partials, ~4 cents at full HUMANIZE
            const double jitterCents = p.humanize * (2.2 * std::sin (twoPi * 7.3  * tOut + p.driftPhase)
                                                   + 1.4 * std::sin (twoPi * 11.9 * tOut + 1.1 + p.driftPhase)
                                                   + 0.9 * std::sin (twoPi * 17.3 * tOut + 2.3));
            // release: the pitch relaxes slightly at the end of a phrase-final note
            double releaseCents = 0.0;
            const double toEnd = seg->noteEnd - tOut;
            if (toEnd < 0.09 && toEnd > -0.05)
            {
                bool phraseEnd = true;
                for (size_t j = segIdx + 1; j < segs.size(); ++j)
                    if (segs[j].noteStart > seg->noteStart) { phraseEnd = segs[j].noteStart - seg->noteEnd > 0.15; break; }
                if (phraseEnd) releaseCents = -30.0 * p.humanize * juce::jlimit (0.0, 1.0, (0.09 - toEnd) / 0.12);
            }
            f *= std::pow (2.0, (driftCents + scoopCents + jitterCents + releaseCents) / 1200.0);
        }
        return (float) f;
    }

    //--------------------------------------------------------------------------
    // Silence anything outside a note. Without this the synthesiser keeps emitting
    // pitch periods through rests and the vocal drones continuously.
    inline std::vector<float> gateAndShape (juce::AudioBuffer<float>& buf,
                                            const std::vector<WarpSeg>& segs,
                                            double sr, float dynamics)
    {
        const int n = buf.getNumSamples();
        if (n <= 0) return {};
        std::vector<float> gain ((size_t) n, 0.0f);

        // Open the gate over the WARP SEGMENTS, not the note spans. A consonant is
        // deliberately placed before its note's downbeat; gating on notes alone
        // would silence it entirely.
        std::vector<float> level ((size_t) n, 0.0f);   // per-word level (smoothed below)
        for (const auto& g : segs)
        {
            const int a = juce::jlimit (0, n, (int) std::round (g.outStart * sr));
            const int b = juce::jlimit (0, n, (int) std::round (g.outEnd   * sr));
            for (int i = a; i < b; ++i) { gain[(size_t) i] = 1.0f; level[(size_t) i] = g.gain; }
        }
        // Bridge short holes between syllables (< 60 ms). Closing the gate for 10-40 ms
        // between two sung syllables was heard as a choppy, broken-up line; a singer
        // carries the voice straight through. Real rests stay silent.
        {
            const int maxHole = (int) (0.060 * sr);
            int i = 0;
            while (i < n)
            {
                if (gain[(size_t) i] > 0.5f) { ++i; continue; }
                int j = i; while (j < n && gain[(size_t) j] < 0.5f) ++j;
                if (i > 0 && j < n && j - i <= maxHole)
                    for (int k = i; k < j; ++k)
                    {
                        const float u = (float) (k - i + 1) / (float) (j - i + 1);
                        gain[(size_t) k] = 1.0f;
                        level[(size_t) k] = level[(size_t) (i - 1)] * (1.0f - u) + level[(size_t) j] * u;
                    }
                i = j;
            }
        }
        // glide between word levels over ~15 ms so a level change never steps
        {
            const float k = 1.0f - std::exp (-1.0f / (float) (0.015 * sr));
            float z = 1.0f; bool started = false;
            for (int i = 0; i < n; ++i)
            {
                if (gain[(size_t) i] < 0.5f) continue;
                if (! started) { z = level[(size_t) i]; started = true; }
                z += k * (level[(size_t) i] - z);
                level[(size_t) i] = z;
            }
        }

        // Per-note dynamics: a small accent on the attack, easing back over a long
        // sustain, so held notes do not sit like an organ.
        //
        // The synthesis output is already bounded to +/-1, so an accent above unity
        // would hard-clip every attack. Scale the whole envelope into headroom
        // instead: peak gain becomes exactly 1.0 and the accent is a relative lift.
        const float accentPeak = 1.0f + 0.16f * juce::jmax (0.0f, dynamics);
        const float headroom   = 1.0f / accentPeak;
        if (dynamics > 0.001f)
        {
            double lastNoteStart = -1.0;
            for (const auto& g : segs)
            {
                if (g.noteStart == lastNoteStart) continue;   // one accent per note
                lastNoteStart = g.noteStart;
                const int a = juce::jlimit (0, n, (int) std::round (g.noteStart * sr));
                const int b = juce::jlimit (0, n, (int) std::round (g.noteEnd   * sr));
                for (int i = a; i < b; ++i)
                {
                    if (gain[(size_t) i] < 0.5f) continue;
                    const double tau = (i - a) / sr;
                    const double accent = 1.0 + 0.16 * std::exp (-tau / 0.05);
                    const double decay  = 1.0 - 0.10 * (1.0 - std::exp (-tau / 0.9));
                    gain[(size_t) i] *= (float) (1.0 + dynamics * (accent * decay - 1.0)) * headroom;
                }
            }
        }

        // Smooth (raised-cosine) ramps at every gate edge: 12 ms in, 45 ms out. The old
        // 6 ms linear ramps cut phrases off at full level - heard as a pop and an
        // abrupt gap at every rest. A sung note releases; it does not stop dead.
        const int fadeIn = juce::jmax (16, (int) (0.012 * sr)), fadeOut = juce::jmax (16, (int) (0.045 * sr));
        auto rc = [] (float u) { return 0.5f - 0.5f * std::cos (juce::MathConstants<float>::pi * juce::jlimit (0.0f, 1.0f, u)); };
        std::vector<float> shaped = gain;
        for (int i = 1; i < n; ++i)
        {
            const bool openNow = gain[(size_t) i] > 0.001f, openPrev = gain[(size_t) (i - 1)] > 0.001f;
            if (openNow && ! openPrev)
            {
                int len = 0; while (i + len < n && gain[(size_t) (i + len)] > 0.001f) ++len;
                const int f = juce::jmin (fadeIn, juce::jmax (1, len / 3));
                for (int k = 0; k < f && i + k < n; ++k)
                    shaped[(size_t) (i + k)] = juce::jmin (shaped[(size_t) (i + k)], gain[(size_t) (i + k)] * rc ((float) k / f));
            }
            if (! openNow && openPrev)
            {
                int len = 0; while (i - 1 - len >= 0 && gain[(size_t) (i - 1 - len)] > 0.001f) ++len;
                const int f = juce::jmin (fadeOut, juce::jmax (1, len / 3));
                for (int k = 0; k < f && i - 1 - k >= 0; ++k)
                    shaped[(size_t) (i - 1 - k)] = juce::jmin (shaped[(size_t) (i - 1 - k)], gain[(size_t) (i - 1 - k)] * rc ((float) k / f));
            }
        }

        auto* d = buf.getWritePointer (0);
        for (int i = 0; i < n; ++i)
        {
            const float v = d[i] * shaped[(size_t) i] * (shaped[(size_t) i] > 0.0f ? level[(size_t) i] : 1.0f);
            const float av = std::abs (v);                                     // soft knee above 0.8,
            d[i] = av <= 0.8f ? v : std::copysign (0.8f + 0.2f * std::tanh ((av - 0.8f) / 0.2f), v);   // never a hard clip
        }
        return shaped;
    }

    //--------------------------------------------------------------------------
    // The whole job: spoken take + melody -> sung line starting at startSec.
    //--------------------------------------------------------------------------
    inline juce::AudioBuffer<float> sing (const juce::AudioBuffer<float>& speech, double sr,
                                          const Contour& melody, double startSec,
                                          const Params& p, juce::String& info,
                                          const std::vector<double>& melodyOnsets = {},
                                          double* outStartSec = nullptr,
                                          std::vector<Note>* outScore = nullptr)   // the notes actually sung: seconds from the clip start, final pitch
    {
        const int n = speech.getNumSamples();
        std::vector<float> mono ((size_t) juce::jmax (0, n));
        if (n > 0) std::copy (speech.getReadPointer (0), speech.getReadPointer (0) + n, mono.begin());

        // Analyse the speech ONCE - it is the expensive step. RAW keeps voicing
        // (what is unvoiced must not be re-pitched); FILLED places the pitch marks.
        auto rawContour = PitchAnalyzer::analyse (mono.data(), (int) mono.size(), sr, 60.0f, 400.0f);
        auto srcContour = rawContour;
        srcContour.fillGaps();

        auto syls  = segmentSyllables (mono, sr, rawContour, p.expectedSyllables);
        auto notes = segmentNotes (melody, startSec, melodyOnsets);

        // Even out the words. Text-to-speech drops some syllables 15-20 dB below
        // others (unstressed words, phrase endings); spoken that is natural, but held
        // on a sung note it reads as a dropout. A singer sustains every note at a
        // similar level, so bring each vowel toward the median, within -6..+10 dB.
        if (! syls.empty())
        {
            std::vector<double> lv;
            for (auto& sy : syls)
            {
                const int a = juce::jlimit (0, n, (int) (sy.steadyStart * sr)), b = juce::jlimit (0, n, (int) (sy.steadyEnd * sr));
                double acc = 0.0; for (int i = a; i < b; ++i) acc += (double) mono[(size_t) i] * mono[(size_t) i];
                lv.push_back (b > a ? std::sqrt (acc / (b - a)) : 0.0);
            }
            auto sorted = lv; std::sort (sorted.begin(), sorted.end());
            const double ref = sorted[sorted.size() / 2];
            for (size_t i = 0; i < syls.size(); ++i)
                syls[i].gain = (ref > 1.0e-5 && lv[i] > 1.0e-6) ? (float) juce::jlimit (0.5, 3.2, ref / lv[i]) : 1.0f;
        }

        if (syls.empty() || notes.empty())
        {
            info = notes.empty() ? "No notes found in the melody - speaking instead."
                                 : "No syllables found in the speech.";
            return {};
        }

        // 3.0: the vocoder analysis (pitch / envelope / aperiodicity) is made once, here, and
        // shared by the lead and every harmony voice. Its pitch track is also steadier than
        // the quick YIN contour, so it sets the speaking median for range fitting.
        std::shared_ptr<WorldSinger::Analysis> wa;
        if (p.engine == 1)
        {
            wa = WorldSinger::analyse (mono, sr);
            if (juce::Thread::currentThreadShouldExit()) { info = "Cancelled."; return {}; }
            if (! wa->ok()) wa.reset();
        }

        // median speaking pitch, for range fitting
        std::vector<float> voicedF;
        if (wa != nullptr) { for (auto v : wa->f0) if (v > 0.0) voicedF.push_back ((float) v); }
        else for (auto v : rawContour.f0) if (v > 0.0f) voicedF.push_back (v);
        double speechMedian = 0.0;
        if (! voicedF.empty())
        {
            std::sort (voicedF.begin(), voicedF.end());
            speechMedian = voicedF[voicedF.size() / 2];
        }

        int octApplied = 0;
        if (p.autoOctave) octApplied = fitToVoiceRange (notes, speechMedian);
        else              { transpose (notes, p.octave); octApplied = p.octave; }

        // Pull stray notes onto the scale before anything is sung from them.
        int snapped = 0;
        const int detectedKey = detectKey (notes);
        if (p.snapToKey) snapped = snapNotesToKey (notes, detectedKey);

        // buildWarp's output time 0 is the first note: report where that is on the
        // host timeline so playback lines the vocal up with the melody it was sung to.
        if (outStartSec != nullptr) *outStartSec = notes.front().start;

        double outLenSec = 0.0;
        auto segs = buildWarp (syls, notes, startSec, p, outLenSec);
        if (segs.empty() || outLenSec <= 0.01) { info = "Could not align lyrics to the melody."; return {}; }
        if (outLenSec > 600.0) { info = "Melody span is too long (>10 min)."; return {}; }

        const int outLen = (int) std::round (outLenSec * sr);

        if (outScore != nullptr)
        {
            // one entry per sung note, seconds from the clip start (= *outStartSec on the host timeline), final (fitted, snapped) pitch
            outScore->clear();
            for (const auto& g : segs)
                if (g.f0 > 0.0f && (outScore->empty() || std::abs (outScore->back().start - g.noteStart) > 1.0e-6))
                    outScore->push_back ({ g.noteStart, g.noteEnd, g.f0 });
        }

        auto warp    = [&segs] (double t) { return inTimeAt (segs, t); };
        // Which source moments are periodic (re-pitch them) and which are noise (stream
        // them as they are). The raw YIN track drops out on weak voiced stretches - the
        // glides between words, nasals, the soft end of a vowel - and streaming those
        // carried the SPEAKING pitch into the song: audible dips of a few semitones at
        // every word join. So a frame inside a voiced run (gap-filled contour) also counts
        // as voiced when it is clearly not noise: a low zero-crossing rate and real level.
        // Fricatives and bursts (high zero-crossing rate) keep the unvoiced path, so they
        // never pick up a buzz.
        const int zHop = juce::jmax (1, (int) (sr * 0.005));
        std::vector<float> zcr ((size_t) (mono.size() / (size_t) zHop + 1), 1.0f), zrms (zcr.size(), 0.0f);
        for (size_t f = 0; f < zcr.size(); ++f)
        {
            const int a = (int) f * zHop - zHop, b = juce::jmin ((int) mono.size(), (int) f * zHop + 2 * zHop);
            int zc = 0, cnt = 0; double e = 0.0;
            for (int i = juce::jmax (1, a); i < b; ++i) { zc += (mono[(size_t) i] >= 0.0f) != (mono[(size_t) i - 1] >= 0.0f); e += (double) mono[(size_t) i] * mono[(size_t) i]; ++cnt; }
            if (cnt > 0) { zcr[f] = (float) zc / (float) cnt; zrms[f] = (float) std::sqrt (e / cnt); }
        }
        float peakRms = 1.0e-6f; for (auto v : zrms) peakRms = juce::jmax (peakRms, v);
        auto voiced  = [&rawContour, &srcContour, &zcr, &zrms, zHop, sr, peakRms] (double tIn)
        {
            if (rawContour.at (tIn) > 0.0f) return true;
            if (srcContour.at (tIn) <= 0.0f) return false;
            const size_t f = (size_t) juce::jlimit (0, (int) zcr.size() - 1, (int) std::lround (tIn * sr / zHop));
            return zcr[f] < 0.09f && zrms[f] > peakRms * 0.03f;
        };
        if (std::getenv ("VS_DBG_SEGS")) for (auto& g : segs) fprintf (stderr, "wseg out %.3f-%.3f in %.3f-%.3f note %.3f-%.3f f0 %.1f%s\n", g.outStart, g.outEnd, g.inStart, g.inEnd, g.noteStart, g.noteEnd, g.f0, g.loop ? " loop" : "");
        auto target  = [&segs, &p] (double t) { return segPitchAt (segs, t, p); };

        // Vowel opening: as the sung pitch rises above comfortable speaking range the
        // formants rise with it, the way a singer opens up on high notes. Bounded so
        // it never turns into a chipmunk.
        const double comfort = juce::jmax (80.0, speechMedian * 1.5);
        auto formantCurve = [&segs, &p, comfort] (double t)
        {
            const double f = segPitchAt (segs, t, p);
            const double lift = juce::jlimit (0.0, 1.0, (f - comfort) / comfort);
            return (float) (p.formantShift * (1.0 + 0.18 * p.vowelOpen * lift));
        };
        const float formantPeak = p.formantShift * (1.0f + 0.18f * p.vowelOpen);

        if (juce::Thread::currentThreadShouldExit()) { info = "Cancelled."; return {}; }

        // 3.0: held notes (looping segments) - the vocoder smooths the envelope there
        auto holdAt = [&segs] (double t)
        {
            for (const auto& g : segs) if (t >= g.outStart && t < g.outEnd) return g.loop;
            return false;
        };
        // syllable levels: the vocoder applies them itself (smoothly, before its dynamics stage)
        auto gainAt = [&segs] (double t)
        {
            for (const auto& g : segs) if (t >= g.outStart && t < g.outEnd) return g.gain;
            return 1.0f;
        };
        // the vocoder reads a held note as a slow, straight crawl through the vowel's steady
        // region (what the research engine does), not the PSOLA loop's back-and-forth wander:
        // wandering re-reads the vowel's edges and was heard as rough, pumping artefacts
        auto warpV = [&segs] (double t)
        {
            for (const auto& g : segs)
                if (t >= g.outStart && t < g.outEnd)
                {
                    if (! g.loop) break;
                    const double u = (t - g.outStart) / juce::jmax (1.0e-6, g.outEnd - g.outStart);
                    return g.inStart + (g.inEnd - g.inStart) * u;
                }
            return inTimeAt (segs, t);
        };
        auto lead = wa != nullptr
            ? WorldSinger::synthWarped (*wa, outLen, warpV, target, voiced, formantCurve, holdAt, 0.0, gainAt)
            : PSOLA::synthWarped (mono, srcContour, sr, outLen, warp, target, voiced,
                                  p.formantShift, 0.0, formantCurve, formantPeak,
                                  juce::jlimit (0.0f, 1.5f, p.humanize / 0.4f));   // HUMANIZE 0 = perfectly clean cycles
        if (juce::Thread::currentThreadShouldExit()) { info = "Cancelled."; return {}; }

        juce::AudioBuffer<float> out (1, outLen);
        std::copy (lead.begin(), lead.begin() + outLen, out.getWritePointer (0));

        // --- optional harmony voices (a choir, not clones) ---------------------
        //
        // Each extra voice gets its own micro-timing, drift phase, vibrato rate and
        // vocal-tract size. Rendering them from the same source with identical
        // settings would give perfectly correlated copies - one louder voice with
        // comb colouration, not harmony.
        const int key = p.diatonic ? detectedKey : 0;
        static const std::map<int,int> semiToDegrees {
            { -4, -2 }, { 4, 2 }, { 5, 3 }, { 7, 4 }, { 12, 7 }
        };

        auto renderHarmony = [&] (int semis, int voiceIdx) -> std::vector<float>
        {
            Singing::Params hp = p;
            hp.driftPhase   = 3.7 * voiceIdx;
            hp.vibratoRate  = p.vibratoRate  * (1.0f + 0.06f * voiceIdx);
            hp.vibratoDelay = p.vibratoDelay * (1.0f + 0.15f * voiceIdx);
            hp.formantShift = p.formantShift * (1.0f + 0.04f * voiceIdx);

            // harmony interval. Fixed mode: one ratio for the whole song. Diatonic mode: each
            // note moves by scale degrees in the key, so a third is major or minor as the key
            // demands on EVERY note (one ratio taken from the first note was wrong whenever
            // the song opened on a degree other than the tonic).
            double hmult = std::pow (2.0, semis / 12.0);
            std::vector<WarpSeg> hsegs;
            if (p.diatonic)
            {
                auto dit = semiToDegrees.find (semis);
                const int steps = dit != semiToDegrees.end() ? dit->second : 0;
                if (steps != 0)
                {
                    hsegs = segs;
                    for (auto& g : hsegs) if (g.f0 > 0.0f) g.f0 = diatonicShift (g.f0, key, steps);
                    hmult = 1.0;
                }
            }
            const auto& vsegs = hsegs.empty() ? segs : hsegs;
            auto tgt = [&vsegs, &hp, hmult] (double t) { return segPitchAt (vsegs, t, hp, hmult); };
            auto fcv = [&vsegs, &hp, hmult, comfort] (double t)
            {
                const double f = segPitchAt (vsegs, t, hp, hmult);
                const double lift = juce::jlimit (0.0, 1.0, (f - comfort) / comfort);
                return (float) (hp.formantShift * (1.0 + 0.18 * hp.vowelOpen * lift));
            };
            const float peak = hp.formantShift * (1.0f + 0.18f * hp.vowelOpen);
            const double offs = 0.011 * voiceIdx;   // ms-scale source offset per voice
            if (wa != nullptr)
                return WorldSinger::synthWarped (*wa, outLen, warpV, tgt, voiced, fcv, holdAt, offs, gainAt);
            return PSOLA::synthWarped (mono, srcContour, sr, outLen, warp, tgt, voiced,
                                       hp.formantShift, offs, fcv, peak,
                                       juce::jlimit (0.0f, 1.5f, hp.humanize / 0.4f));
        };

        std::vector<std::vector<float>> harmonies;
        if (p.harmonySemis  != 0 && p.harmonyLevel > 0.001f) harmonies.push_back (renderHarmony (p.harmonySemis, 1));
        if (p.harmony2Semis != 0 && p.harmonyLevel > 0.001f) harmonies.push_back (renderHarmony (p.harmony2Semis, 2));
        if (juce::Thread::currentThreadShouldExit()) { info = "Cancelled."; return {}; }

        if (! harmonies.empty())
        {
            // Gain staging: summing voices and hard-clamping to +/-1 distorts every
            // loud moment. Sum, then soft-limit smoothly.
            const float hl = juce::jlimit (0.0f, 1.0f, p.harmonyLevel);
            auto* d = out.getWritePointer (0);
            for (int i = 0; i < outLen; ++i)
            {
                float sum = d[i];
                for (auto& h : harmonies) sum += h[(size_t) i] * hl;
                d[i] = sum / (1.0f + std::abs (sum) * 0.35f);   // smooth, no hard clip
            }
        }

        auto gateSegs = segs;
        if (wa != nullptr) for (auto& g : gateSegs) g.gain = 1.0f;   // the vocoder already applied them
        const auto gateEnv = gateAndShape (out, gateSegs, sr, p.dynamics);   // rests silent; notes shaped
        {
            // 3.0: the last note ended at full level on the very last sample (the gate never
            // closes there) - heard as a click at the end of every take. Release it (60 ms).
            const int fl = juce::jmin (outLen, (int) (0.06 * sr));
            auto* d = out.getWritePointer (0);
            for (int i = 0; i < fl; ++i)
                d[outLen - fl + i] *= 0.5f + 0.5f * std::cos (juce::MathConstants<float>::pi * (float) (i + 1) / (float) fl);
        }

        // ---- quality check + repair ---------------------------------------
        // Speech varies a lot in level from word to word and within a word; sung, that
        // is heard as an inconsistent, broken-up voice. Measure the sung (voiced) level
        // every 10 ms, bring it toward the take's median with a smooth leveler
        // (-6..+9 dB, 30 ms attack / 120 ms release), then count what is still broken.
        int qcBreaks = 0; double qcSpread = 0.0;
        {
            auto* d = out.getWritePointer (0);
            const int hop = juce::jmax (1, (int) (0.010 * sr)), NF = outLen / hop;
            std::vector<float> rms ((size_t) NF, 0.0f); std::vector<char> vox ((size_t) NF, 0);
            std::vector<float> lv;
            for (int f = 0; f < NF; ++f)
            {
                double a = 0.0; for (int i = 0; i < hop; ++i) { const double v = d[f * hop + i]; a += v * v; }
                rms[(size_t) f] = (float) std::sqrt (a / hop);
                const double t = (f + 0.5) * hop / sr;
                // only fully-open gate frames count: boosting the release ramps would undo them
                float gmin = 1.0f; for (int i = 0; i < hop; ++i) gmin = juce::jmin (gmin, gateEnv.empty() ? 1.0f : gateEnv[(size_t) juce::jmin ((int) gateEnv.size() - 1, f * hop + i)]);
                vox[(size_t) f] = (gmin > 0.95f && rms[(size_t) f] > 1.0e-3f && rawContour.at (inTimeAt (segs, t)) > 0.0f) ? 1 : 0;
                if (vox[(size_t) f]) lv.push_back (rms[(size_t) f]);
            }
            if (lv.size() > 10)
            {
                auto sorted = lv; std::sort (sorted.begin(), sorted.end());
                const float ref = sorted[sorted.size() / 2];
                std::vector<float> g ((size_t) NF, 1.0f);
                float z = 1.0f;
                const float aA = 1.0f - std::exp (-1.0f / 3.0f), aR = 1.0f - std::exp (-1.0f / 12.0f);   // per 10 ms frame: 30 ms / 120 ms
                // target per frame; non-voiced frames hold the neighbouring target
                std::vector<float> tg ((size_t) NF, 1.0f);
                { float last = 1.0f;
                  for (int f = 0; f < NF; ++f) { if (vox[(size_t) f]) last = juce::jlimit (0.5f, 2.5f, ref / juce::jmax (1.0e-5f, rms[(size_t) f])); tg[(size_t) f] = last; } }
                // forward then backward pass: zero-phase, so a loud onset is turned down
                // BEFORE it arrives instead of 30 ms after (the old one let bursts through)
                for (int f = 0; f < NF; ++f)      { z += (tg[(size_t) f] < z ? aA : aR) * (tg[(size_t) f] - z); g[(size_t) f] = z; }
                z = g[(size_t) (NF - 1)];
                for (int f = NF - 1; f >= 0; --f) { z += (g[(size_t) f] < z ? aA : aR) * (g[(size_t) f] - z); g[(size_t) f] = z; }
                for (int i = 0; i < NF * hop; ++i)
                {
                    const float pos = (float) i / hop - 0.5f;
                    const int f0 = juce::jlimit (0, NF - 1, (int) std::floor (pos)), f1 = juce::jmin (NF - 1, f0 + 1);
                    const float u = juce::jlimit (0.0f, 1.0f, pos - (float) f0);
                    const float v = d[i] * (g[(size_t) f0] * (1.0f - u) + g[(size_t) f1] * u);
                    const float av = std::abs (v);
                    d[i] = av <= 0.8f ? v : std::copysign (0.8f + 0.2f * std::tanh ((av - 0.8f) / 0.2f), v);
                }
                // Transient limiter: no 5 ms window may sit more than 6 dB over the sung
                // median. Speech has plosive and glottal bursts 8-10 dB above the vowels;
                // re-pitched and held, they jump out as pops. Look-ahead, zero-phase.
                {
                    const int h5 = juce::jmax (1, (int) (0.005 * sr)), N5 = outLen / h5;
                    std::vector<float> r5 ((size_t) N5), lim ((size_t) N5, 1.0f), on5;
                    for (int f = 0; f < N5; ++f)
                    {
                        double a = 0.0; for (int i = 0; i < h5; ++i) { const double v = d[f * h5 + i]; a += v * v; }
                        r5[(size_t) f] = (float) std::sqrt (a / h5);
                        if (r5[(size_t) f] > 1.0e-3f) on5.push_back (r5[(size_t) f]);
                    }
                    if (on5.size() > 10)
                    {
                        std::nth_element (on5.begin(), on5.begin() + (long) on5.size() / 2, on5.end());
                        const float ceilLvl = 2.0f * on5[on5.size() / 2];
                        std::vector<float> raw ((size_t) N5);
                        for (int f = 0; f < N5; ++f) raw[(size_t) f] = juce::jmin (1.0f, ceilLvl / juce::jmax (1.0e-6f, r5[(size_t) f]));
                        for (int f = 0; f < N5; ++f)      // hold the lowest gain +/-15 ms
                        { float m = 1.0f; for (int k = -3; k <= 3; ++k) { const int q = f + k; if (q >= 0 && q < N5) m = juce::jmin (m, raw[(size_t) q]); } lim[(size_t) f] = m; }
                        const float a5 = 1.0f - std::exp (-1.0f / 2.0f);
                        float y = 1.0f; for (int f = 0; f < N5; ++f) { y += a5 * (lim[(size_t) f] - y); lim[(size_t) f] = y; }
                        y = lim[(size_t) (N5 - 1)]; for (int f = N5 - 1; f >= 0; --f) { y += a5 * (lim[(size_t) f] - y); lim[(size_t) f] = juce::jmin (lim[(size_t) f], y); }
                        for (int i = 0; i < N5 * h5; ++i)
                        {
                            const float pos = (float) i / h5 - 0.5f;
                            const int f0 = juce::jlimit (0, N5 - 1, (int) std::floor (pos)), f1 = juce::jmin (N5 - 1, f0 + 1);
                            const float u = juce::jlimit (0.0f, 1.0f, pos - (float) f0);
                            d[i] *= lim[(size_t) f0] * (1.0f - u) + lim[(size_t) f1] * u;
                        }
                    }
                }
                // QC after repair: level spread of sung frames, and breaks (a sung note
                // dropping >18 dB below the median for 30 ms or more, then coming back)
                std::vector<double> after;
                for (int f = 0; f < NF; ++f)
                {
                    double a = 0.0; for (int i = 0; i < hop; ++i) { const double v = d[f * hop + i]; a += v * v; }
                    rms[(size_t) f] = (float) std::sqrt (a / hop);
                    // 50 ms-scale level: average this frame with its neighbours
                    if (vox[(size_t) f] && f > 0 && f + 1 < NF && vox[(size_t) f - 1] && vox[(size_t) f + 1])
                        after.push_back (10.0 * std::log10 ((rms[(size_t) f - 1] * rms[(size_t) f - 1] + rms[(size_t) f] * rms[(size_t) f]
                                                             + rms[(size_t) f + 1] * rms[(size_t) f + 1]) / 3.0 + 1.0e-12));
                }
                double mu = 0.0; for (auto v : after) mu += v; mu /= juce::jmax ((size_t) 1, after.size());
                for (auto v : after) qcSpread += (v - mu) * (v - mu);
                qcSpread = std::sqrt (qcSpread / juce::jmax ((size_t) 1, after.size()));
                for (const auto& sg : segs)
                {
                    const int a0 = (int) (sg.outStart * sr / hop) + 2, a1 = (int) (sg.outEnd * sr / hop) - 2;
                    int run = 0;
                    for (int f = juce::jmax (0, a0); f < juce::jmin (NF, a1); ++f)
                    {
                        if (rms[(size_t) f] < ref * 0.125f) ++run;
                        else { if (run >= 3) ++qcBreaks; run = 0; }
                    }
                }
            }
        }

        info = juce::String (syls.size()) + " syllables over " + juce::String (notes.size()) + " notes ("
             + juce::String (outLenSec, 1) + "s)";
        if (snapped > 0) info += ", " + juce::String (snapped) + " note(s) snapped to key";
        if (octApplied != 0) info += ", octave " + juce::String (octApplied > 0 ? "+" : "") + juce::String (octApplied);
        if (! harmonies.empty()) info += ", +" + juce::String ((int) harmonies.size())
                                       + (p.diatonic ? " diatonic voice(s)" : " voice(s)");
        if ((int) syls.size() > (int) notes.size()) info += " - several syllables per note";
        info += qcBreaks == 0 && qcSpread < 3.0 ? " | quality check OK"
                                                : " | quality check: " + juce::String (qcBreaks) + " break(s), level spread " + juce::String (qcSpread, 1) + " dB";
        return out;
    }
}
