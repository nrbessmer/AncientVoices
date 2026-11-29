#pragma once
#include <JuceHeader.h>
#include "TTSRenderer.h"
#include <algorithm>
#include <vector>

//==============================================================================
// Plays the rendered speech clip locked to the host timeline, starting at a
// user-set offset. The instrument always passes through; the voice is ADDED on
// top, scaled by Mix - so you never lose the track.
//
// Clips are handed over lock-free: the message thread publishes a raw pointer with
// an atomic store and bumps a generation counter; the audio thread reads it and
// acknowledges the generation. A retired clip is only freed once the audio thread
// has acknowledged a newer generation, so it can never be reading freed memory.
// The audio thread therefore takes no lock, allocates nothing, and frees nothing.
//==============================================================================
class SpeechPlayer
{
public:
    static constexpr int kMaxRetired = 32;   // hard bound on retained (unacked) clips

public:
    void prepare (double sampleRate)
    {
        hostRate = sampleRate;
        fadeSamples = juce::jmax (32, (int) (0.004 * sampleRate)); // 4 ms edge fades
    }

    //-- message thread ---------------------------------------------------------
    // Message thread. Ownership stays here; the audio thread only ever reads a raw
    // pointer that this class guarantees stays alive until the audio thread has
    // acknowledged moving off it.
    // True while it is safe to publish another clip. If the audio thread has stalled
    // and retired clips have piled up to the cap, we stop producing rather than free
    // clips that may still be read on the audio thread.
    bool canRetireMore() const { return (int) retiredOwners.size() < kMaxRetired; }

    void setClip (SpeechClipPtr clip)
    {
        clipLenAtomic.store (clip ? clip->lengthSeconds() : 0.0);

        collectGarbage();                       // reclaim whatever is already safe

        if (! canRetireMore())
        {
            // Audio thread has not consumed in a long time; refuse to grow further.
            // Dropping the incoming clip is safe (nothing points at it yet) and keeps
            // memory bounded. The current clip keeps playing.
            return;
        }

        published.store (clip.get(), std::memory_order_release);
        const uint64_t gen = publishGen.fetch_add (1, std::memory_order_release) + 1;

        // Retire the outgoing clip, tagged with the generation that SUPERSEDED it.
        // It becomes unreachable once the audio thread has completed an addTo() that
        // adopted generation >= gen (see collectGarbage).
        if (liveOwner != nullptr)
            retiredOwners.push_back ({ gen, std::move (liveOwner) });

        liveOwner = std::move (clip);
    }

    // Message thread. A retired clip may only be freed once the audio thread has
    // acknowledged the newer generation - i.e. it is no longer reading the old
    // pointer. Until then we simply hold on to it.
    // Message thread. A clip retired at generation G is unreachable once the audio
    // thread has finished an addTo() that adopted generation >= G: addTo reads the
    // generation, then the pointer (published before the bump), uses it, and only
    // then acks. There is one audio thread, so ackGen never moves backwards.
    //
    // This frees each clip as soon as it is provably dead, rather than requiring
    // ackGen == publishGen - which would retain every clip whenever the audio
    // thread lagged behind, and retain them for ever if it never ran.
    void collectGarbage()
    {
        if (retiredOwners.empty()) return;
        const uint64_t acked = ackGen.load (std::memory_order_acquire);
        retiredOwners.erase (std::remove_if (retiredOwners.begin(), retiredOwners.end(),
                                             [acked] (const Retired& r) { return r.gen <= acked; }),
                             retiredOwners.end());

        // NOTE: we deliberately do NOT force-drop retired clips beyond a cap. A clip
        // with gen > ackGen may still be in use: the audio thread can have loaded the
        // old pointer into a local before setClip swapped it, and be inside addTo()
        // right now. Freeing it here would be a use-after-free (verified: with a naive
        // "drop oldest" cap the audio thread can still hold gen=1 while ackGen=0).
        //
        // Unbounded growth only happens if the audio thread stops advancing ackGen -
        // i.e. it has stalled or the host has torn down processing. In that state
        // nothing is consuming clips, so the answer is to stop PRODUCING them, which
        // setClip enforces via canRetireMore() below - not to free clips that may be
        // read concurrently. Memory stays bounded without risking a UAF.
    }

    // for tests / diagnostics
    int retiredCount() const { return (int) retiredOwners.size(); }

    void setStartSeconds (double s) { startSeconds.store (s); }
    void setGain (float g)          { gain.store (g); }

    double clipLengthSeconds() const { return clipLenAtomic.load(); }

    //-- audio thread -----------------------------------------------------------
    // Adds the voice into `buffer` at the right timeline position. Returns the
    // peak voice sample written (for the UI meter).
    float addTo (juce::AudioBuffer<float>& buffer, double hostTimeSec, bool hostPlaying)
    {
        // Lock-free pickup. ORDER IS LOAD-BEARING:
        //   1. read the generation, 2. read the pointer, 3. use it, 4. THEN ack.
        // Acknowledging before use would tell the message thread we had moved on to
        // the new clip while we were still reading the old one - it would free it
        // underneath us (confirmed as a heap-use-after-free under AddressSanitizer).
        // We ack the generation we ACTUALLY ADOPTED, at the end of the block.
        const uint64_t adopted = publishGen.load (std::memory_order_acquire);
        const SpeechClip* cur  = published.load (std::memory_order_acquire);

        struct AckOnExit
        {
            std::atomic<uint64_t>& ack; uint64_t g;
            ~AckOnExit() { ack.store (g, std::memory_order_release); }
        } ackOnExit { ackGen, adopted };

        if (! hostPlaying || cur == nullptr || cur->buffer.getNumSamples() == 0)
            return 0.0f;

        const auto& clip = *cur;
        const int numSamples = buffer.getNumSamples();
        const int outCh = buffer.getNumChannels();
        const int srcCh = clip.buffer.getNumChannels();
        const int total = clip.buffer.getNumSamples();
        const double ratio = clip.sampleRate / hostRate;
        const double startSrc = (hostTimeSec - startSeconds.load()) * clip.sampleRate;
        const float g = gain.load();

        // early out if this block lies entirely outside the clip
        const double endPos = startSrc + (numSamples - 1) * ratio;
        if (endPos < 0.0 || startSrc >= total) return 0.0f;

        float peak = 0.0f;
        for (int ch = 0; ch < outCh; ++ch)
        {
            const float* src = clip.buffer.getReadPointer (juce::jmin (ch, srcCh - 1));
            float* dst = buffer.getWritePointer (ch);

            for (int i = 0; i < numSamples; ++i)
            {
                const double pos = startSrc + i * ratio;
                if (pos < 0.0 || pos >= total) continue;

                const float v = readCubic (src, total, pos) * edgeFade (pos, total) * g;
                dst[i] += v;
                const float a = std::abs (v);
                if (a > peak) peak = a;
            }
        }
        return peak;
    }

private:
    static inline float at (const float* p, int n, int i) { return (i < 0 || i >= n) ? 0.0f : p[i]; }

    static inline float readCubic (const float* p, int n, double pos)
    {
        const int i = (int) pos;
        const float t = (float) (pos - i);
        const float x0 = at (p, n, i - 1), x1 = at (p, n, i);
        const float x2 = at (p, n, i + 1), x3 = at (p, n, i + 2);
        const float a = -0.5f * x0 + 1.5f * x1 - 1.5f * x2 + 0.5f * x3;
        const float b = x0 - 2.5f * x1 + 2.0f * x2 - 0.5f * x3;
        const float cc = -0.5f * x0 + 0.5f * x2;
        return ((a * t + b) * t + cc) * t + x1;
    }

    float edgeFade (double pos, int total) const
    {
        const double f1 = pos, f2 = total - pos;
        double f = 1.0;
        if (f1 < fadeSamples) f = juce::jmin (f, f1 / fadeSamples);
        if (f2 < fadeSamples) f = juce::jmin (f, f2 / fadeSamples);
        return (float) juce::jlimit (0.0, 1.0, f);
    }

    // Audio thread: park the old clip in a free slot. Never resets it here - the
    // message thread frees retired clips in collectGarbage().
    // ---- ownership: message thread only -------------------------------------
    struct Retired { uint64_t gen; SpeechClipPtr clip; };
    SpeechClipPtr liveOwner;                    // the clip currently published
    std::vector<Retired> retiredOwners;         // freed once provably unreachable

    // ---- shared with the audio thread (it only ever reads) -------------------
    std::atomic<const SpeechClip*> published { nullptr };
    std::atomic<uint64_t> publishGen { 0 };     // bumped by setClip
    std::atomic<uint64_t> ackGen { 0 };         // echoed by the audio thread after use

    double hostRate = 44100.0, fadeSamples = 176.0;
    std::atomic<double> startSeconds { 0.0 };
    std::atomic<double> clipLenAtomic { 0.0 };
    std::atomic<float>  gain { 1.0f };
};
