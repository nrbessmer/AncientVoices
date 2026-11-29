/*
  Ancient Voices 2.0 - NeuralChoir.h

  The voice comes from VocalScribe's neural singer (DiffSinger voicebanks run with ONNX Runtime, Source/Neural/*).
  Ancient Voices listens to the vocal on its track, learns the melody, and the neural singer sings that melody
  again on a chant ("Kyrie eleison", "Om", "Ah"...). The style's pitch, formant and harmony are sung by the
  singer itself (no pitch shifter, no Rubber Band); the rest of the style (reverbs, drones, granular, delays...)
  then runs on the sung voice exactly as before.

  Threads: the message thread owns everything; the audio thread only calls capture() and play(), which are
  lock-free and never allocate. Include this from ONE .cpp only (it compiles the WORLD vocoder).
*/
#pragma once
#include <JuceHeader.h>
#include "Neural/TTSRenderer.h"
#include "Neural/SpeechPlayer.h"

namespace AV3
{
    // what the style asks the singer for (from the Ancient Voices profile + the user's PITCH knob)
    struct SingStyle
    {
        float semis = 0.0f;          // transpose the sung line
        float formantSemis = 0.0f;   // vocal-tract size
        float harmony = 0.0f;        // 0..1: a fifth above and an octave below, sung by the same singer
        float instability = 0.0f;    // the style's drift: more humanised singing
        int   category = 0;          // 0 classic, 1 chant, 2 drone, 3 choir, 4 ritual, 5 breath, 6 shimmer, 7 dark, 8 fusion
        bool operator== (const SingStyle& o) const
        {
            return std::abs (semis - o.semis) < 0.01f && std::abs (formantSemis - o.formantSemis) < 0.01f
                && std::abs (harmony - o.harmony) < 0.01f && std::abs (instability - o.instability) < 0.01f && category == o.category;
        }
        bool operator!= (const SingStyle& o) const { return ! (*this == o); }
    };

    inline const juce::StringArray& chantNames()
    {
        static const juce::StringArray c { "Auto (from the style)", "Ah", "Oh", "Oo", "Om", "Amen", "Alleluia",
                                           "Kyrie eleison", "Sanctus", "Gloria", "Ave", "Hallelujah" };
        return c;
    }
    inline const juce::StringArray& singerNames()
    {
        static const juce::StringArray s { "Auto (from the style)", "Choir", "Mystic", "Royal", "Vinyl", "Fresh", "Glam",
                                           "Baritone", "Giant", "Angel", "Ghost", "Breathy", "Whisper",
                                           "Girl Choir", "Hanami Nectar", "Hanami", "Leona", "Alto" };
        return s;
    }

    class NeuralChoir : private TTSRenderer::Listener, private juce::Timer
    {
    public:
        NeuralChoir()  { tts.setListener (this); startTimerHz (10); }
        ~NeuralChoir() override { alive->store (false); stopTimer(); tts.shutdown(); stopAnalysis(); }

        //== message thread ====================================================
        void prepare (double sampleRate)
        {
            if (sampleRate != sr) { stopListening (false); captureWrite.store (0); }
            sr = sampleRate;
            player.prepare (sampleRate);
        }

        static bool runtimeReady()     { return Neural::Runtime::get().ok; }
        static bool voicesInstalled()  { return ! Neural::listVoices().empty(); }
        static bool available()        { return Neural::available(); }
        static int  missingVoiceMB()   { return Neural::VoiceInstaller::missingMB(); }
        static void installVoices()    { Neural::VoiceInstaller::get().start(); }
        static bool installing()       { const auto s = Neural::VoiceInstaller::get().getState(); return s == Neural::VoiceInstaller::downloading || s == Neural::VoiceInstaller::unpacking; }
        static float installProgress() { return Neural::VoiceInstaller::get().getProgress(); }

        void startListening()
        {
            stopAnalysis();
            const auto wanted = (juce::int64) (sr * kMaxCaptureSec);
            if (captureBuffer.getNumSamples() != (int) wanted)
                captureBuffer.setSize (1, (int) wanted, false, true, false);   // allocated here, never on the audio thread
            captureCapacity.store (wanted);
            captureWrite.store (0);
            captureStartHost.store (0.0);
            captureWasRolling = false;
            captureFinished.store (false);
            listening.store (true);
            setStatus ("Listening - press PLAY in your DAW and play the vocal. Listening stops with the transport.");
        }

        // finish = learn what was heard (false: just stop)
        void stopListening (bool finish = true)
        {
            const bool was = listening.exchange (false);
            if (! was || ! finish) return;
            if ((double) captureWrite.load() < 0.5 * sr) { setStatus ("Heard nothing. Press LISTEN, then play the vocal in your DAW."); return; }
            stopAnalysis();
            analysing.store (true);
            setStatus ("Learning the melody...");
            analysisThread = std::make_unique<Analysis> (*this);
            analysisThread->startThread();
        }

        bool isListening() const   { return listening.load(); }
        bool isBusy() const        { return analysing.load() || tts.isBusy() || renderDueMs > 0.0 || awaiting; }
        bool hasTake() const       { return takeReady.load(); }
        bool hasMelody() const     { return ! melody.isEmpty(); }
        double takeSeconds() const { return player.clipLengthSeconds(); }
        juce::String getStatus() const { const juce::ScopedLock sl (statusLock); return status; }

        void clearTake()
        {
            takeReady.store (false);   // a render still in flight is ignored when it lands (no melody any more)
            renderDueMs = 0.0;
            player.setClip (nullptr);
            melody = {}; onsets.clear();
            setStatus ("Take cleared. Press LISTEN and play the vocal to make a new neural take.");
        }

        // the style / chant / singer: a changed one re-sings the learned melody (after a short pause, so a knob being
        // turned does not start a render for every step)
        void setRequest (const SingStyle& s, int chantIndex, int singerIndex)
        {
            if (s != style || chantIndex != chant || singerIndex != singer)
            {
                style = s; chant = chantIndex; singer = singerIndex;
                if (! melody.isEmpty()) renderDueMs = juce::Time::getMillisecondCounterHiRes() + 700.0;
            }
        }

        // the learned melody, saved with the session (the voice is sung again when the session opens)
        juce::String melodyToString() const
        {
            if (melody.isEmpty()) return {};
            juce::MemoryOutputStream m;
            m.writeInt (2); m.writeDouble (melody.hopSec); m.writeDouble (melody.t0);
            m.writeInt ((int) melody.f0.size()); for (auto f : melody.f0) m.writeFloat (f);
            m.writeInt ((int) onsets.size());    for (auto o : onsets) m.writeDouble (o);
            m.writeDouble (trackSec);
            return m.getMemoryBlock().toBase64Encoding();
        }
        void melodyFromString (const juce::String& s)
        {
            juce::MemoryBlock mb;
            if (s.isEmpty() || ! mb.fromBase64Encoding (s)) return;
            juce::MemoryInputStream in (mb, false);
            if (in.readInt() != 2) return;
            Contour c; c.hopSec = in.readDouble(); c.t0 = in.readDouble();
            const int n = in.readInt(); if (n <= 0 || n > 2000000 || c.hopSec <= 0.0) return;
            c.f0.resize ((size_t) n); for (auto& f : c.f0) f = in.readFloat();
            std::vector<double> o; const int k = in.readInt(); if (k < 0 || k > 200000) return;
            o.resize ((size_t) k); for (auto& x : o) x = in.readDouble();
            trackSec = in.readDouble();
            melody = std::move (c); onsets = std::move (o);
            renderDueMs = juce::Time::getMillisecondCounterHiRes() + 300.0;
        }

        //== audio thread (lock-free, no allocation) ===========================
        void capture (const juce::AudioBuffer<float>& in, int numChannels, double hostSec, bool playing)
        {
            lastBlockMs.store (juce::Time::getMillisecondCounterHiRes());
            if (! listening.load()) return;
            if (playing)
            {
                juce::int64 w = captureWrite.load();
                const juce::int64 cap = captureCapacity.load();
                if (w == 0) captureStartHost.store (hostSec);
                auto* dst = captureBuffer.getWritePointer (0);
                const int n = in.getNumSamples(), nc = juce::jmax (1, juce::jmin (numChannels, in.getNumChannels()));
                for (int i = 0; i < n && w < cap; ++i, ++w)
                {
                    float m = 0.0f;
                    for (int ch = 0; ch < nc; ++ch) m += in.getSample (ch, i);
                    dst[w] = m / (float) nc;
                }
                captureWrite.store (w);
                captureWasRolling = true;
                if (w >= cap) captureFinished.store (true);
            }
            else if (captureWasRolling) { captureWasRolling = false; captureFinished.store (true); }
        }

        // replaces `out` with the sung voice at this host time; false (out untouched) when there is no take
        bool play (juce::AudioBuffer<float>& out, double hostSec, bool playing)
        {
            if (! takeReady.load()) return false;
            out.clear();
            player.setStartSeconds (anchor.load());
            player.setGain (1.0f);
            player.addTo (out, hostSec, playing);
            return true;
        }

    private:
        static constexpr double kMaxCaptureSec = 300.0;

        struct Analysis : juce::Thread
        {
            NeuralChoir& c;
            explicit Analysis (NeuralChoir& o) : juce::Thread ("Ancient Voices melody"), c (o) {}
            void run() override { c.analyse(); }
        };

        void stopAnalysis() { if (analysisThread) { analysisThread->stopThread (10000); analysisThread.reset(); } }

        void analyse()   // analysis thread
        {
            const int n = (int) juce::jlimit ((juce::int64) 0, (juce::int64) captureBuffer.getNumSamples(), captureWrite.load());
            const float* x = captureBuffer.getReadPointer (0);
            auto o = PitchAnalyzer::detectOnsets (x, n, sr);
            if (juce::Thread::currentThreadShouldExit()) { analysing.store (false); return; }
            const double t0 = captureStartHost.load();
            for (auto& v : o) v += t0;
            Contour c = PitchAnalyzer::analyseMelody (x, n, sr);
            if (juce::Thread::currentThreadShouldExit()) { analysing.store (false); return; }
            c.t0 += t0;
            c.fillShortGaps (80.0);
            c.quantiseToSemitones();
            const double secs = PitchAnalyzer::audibleSeconds (x, n, sr);
            juce::MessageManager::callAsync ([this, alive = alive, c = std::move (c), o = std::move (o), secs]() mutable
            {
                if (! alive->load()) return;
                analysing.store (false);
                if (c.isEmpty()) { setStatus ("No melody found. Use a vocal that sings one note at a time, then press LISTEN again."); return; }
                melody = std::move (c); onsets = std::move (o); trackSec = secs;
                renderDueMs = juce::Time::getMillisecondCounterHiRes();   // sing it now
                setStatus ("Melody learned (" + juce::String (secs, 1) + " s). The neural choir is singing it...");
            });
        }

    public:
        void setRequestProvider (std::function<void()> f) { requestProvider = std::move (f); }
    private:
        std::function<void()> requestProvider;

        void timerCallback() override
        {
            if (requestProvider) requestProvider();
            // the transport stopped (or the host stopped calling us while rolling): the take is finished
            if (listening.load() && (captureFinished.exchange (false)
                 || (captureWasRolling && captureWrite.load() > 0 && juce::Time::getMillisecondCounterHiRes() - lastBlockMs.load() > 500.0)))
            {
                captureWasRolling = false;
                stopListening (true);
            }
            player.collectGarbage();
            if (renderDueMs > 0.0 && juce::Time::getMillisecondCounterHiRes() >= renderDueMs && ! tts.isBusy() && ! analysing.load())
            {
                renderDueMs = 0.0;
                sing();
            }
        }

        juce::String chantText (int notes) const
        {
            static const char* autoChant[] = { "Ah", "Kyrie eleison", "Om", "Ah", "Alleluia", "Oo", "Ah", "Om", "Amen" };
            juce::String base = chant <= 0 ? juce::String (autoChant[juce::jlimit (0, 8, style.category)]) : chantNames()[chant];
            // one syllable per note: the chant repeats over the whole melody
            juce::StringArray out;
            int syl = 0;
            const auto words = juce::StringArray::fromTokens (base, " ", "");
            for (int guard = 0; syl < juce::jmax (1, notes) && guard < 4000; ++guard)
            {
                const auto& w = words[guard % words.size()];
                out.add (w);
                syl += juce::jmax (1, Singing::countSyllables (w));
            }
            return out.joinIntoString (" ");
        }

        juce::String singerName (double medianHz) const
        {
            auto installed = [] (const juce::String& n) { return Neural::isNeuralVoice (n); };
            juce::StringArray wants;
            if (singer > 0) wants.add (singerNames()[singer]);
            const bool high = medianHz > 190.0;   // a high vocal: the female singers, where they are installed
            static const char* male[]   = { "Fresh", "Vinyl", "Baritone", "Choir", "Mystic", "Royal", "Breathy", "Giant", "Mystic" };
            static const char* female[] = { "Hanami", "Leona", "Alto", "Girl Choir", "Hanami Nectar", "Angel", "Whisper Girl", "Alto", "Leona Catnap" };
            const int k = juce::jlimit (0, 8, style.category);
            if (high) wants.add (female[k]);
            wants.add (male[k]); wants.add ("Choir"); wants.add ("Fresh");
            for (auto& w : wants) if (installed (w)) return w;
            auto all = Neural::listVoices();
            return all.empty() ? juce::String() : all.front().display;
        }

        void sing()   // message thread
        {
            if (melody.isEmpty()) return;
            if (! available())
            {
                setStatus (runtimeReady() ? "The neural voices are not installed yet. Press GET VOICES (a one-time download)."
                                          : Neural::Runtime::get().error);
                return;
            }
            auto notes = Singing::segmentNotes (melody, melody.t0, onsets);
            if (notes.empty()) { setStatus ("No notes found in the learned melody. Press LISTEN and play the vocal again."); return; }
            std::vector<float> f; for (auto& nt : notes) f.push_back (nt.f0);
            std::nth_element (f.begin(), f.begin() + (long) f.size() / 2, f.end());
            const double median = f[f.size() / 2];

            Singing::Params sp;
            sp.autoOctave = false; sp.octave = 0;
            sp.pitchSemis = juce::jlimit (-24.0f, 24.0f, style.semis);
            sp.snapToKey = false; sp.keyOverride = -1;
            sp.formantShift = juce::jlimit (0.7f, 1.4f, std::pow (2.0f, style.formantSemis / 12.0f));
            sp.vibratoDepth = style.category == 2 ? 0.08f : 0.18f;   // drones hold still
            sp.vibratoRate = 5.0f;
            sp.legatoMs = 70.0f;
            sp.humanize = juce::jlimit (0.0f, 1.0f, 0.2f + style.instability * 2.0f);
            sp.spread = false;
            sp.dynamics = 0.3f;
            if (style.harmony > 0.001f) { sp.harmonySemis = 7; sp.harmony2Semis = -12; sp.harmonyLevel = juce::jlimit (0.0f, 1.0f, style.harmony); sp.diatonic = false; }
            else sp.harmonyLevel = 0.0f;

            const auto voice = singerName (median * std::pow (2.0, sp.pitchSemis / 12.0));
            lastSinger = voice;
            awaiting = true;
            tts.render (chantText ((int) notes.size()), voice, 180, sr, 0.0, 0.0, melody.t0, melody, sp, onsets);
            setStatus ("The neural choir (" + voice + ") is singing the melody...");
        }

        void speechReady (SpeechClipPtr clip) override
        {
            awaiting = false;
            if (melody.isEmpty()) return;   // the take was cleared while it was being sung
            anchor.store (clip->anchorSec >= 0.0 ? clip->anchorSec : melody.t0);
            player.setClip (clip);
            takeReady.store (true);
            setStatus ("Neural take ready: " + lastSinger + ", " + juce::String (clip->lengthSeconds(), 1)
                       + " s. Press PLAY in your DAW - the style runs on the sung voice.");
        }
        void speechFailed (const juce::String& e) override { awaiting = false; setStatus (e); }
        void speechStatus (const juce::String& m) override { setStatus (m.replace ("Creating the vocal", "Singing")); }
        void setStatus (const juce::String& s) { const juce::ScopedLock sl (statusLock); status = s; }

        double sr = 44100.0;
        TTSRenderer tts;
        SpeechPlayer player;
        std::unique_ptr<Analysis> analysisThread;
        juce::AudioBuffer<float> captureBuffer;
        std::atomic<juce::int64> captureWrite { 0 }, captureCapacity { 0 };
        std::atomic<double> captureStartHost { 0.0 }, lastBlockMs { 0.0 }, anchor { 0.0 };
        std::atomic<bool> listening { false }, captureFinished { false }, analysing { false }, takeReady { false };
        std::atomic<bool> captureWasRolling { false };
        Contour melody; std::vector<double> onsets; double trackSec = 0.0;
        SingStyle style; int chant = 0, singer = 0;
        double renderDueMs = 0.0;
        bool awaiting = false;   // a render was started and its result has not landed yet
        juce::String lastSinger;
        juce::CriticalSection statusLock; juce::String status { "Press LISTEN and play your vocal: the neural choir learns the melody and sings it in this style." };
        std::shared_ptr<std::atomic<bool>> alive { std::make_shared<std::atomic<bool>> (true) };

        JUCE_DECLARE_NON_COPYABLE (NeuralChoir)
    };
}
