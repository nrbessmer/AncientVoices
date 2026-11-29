#pragma once
#include <JuceHeader.h>
#include "PSOLA.h"
#include "PitchAnalyzer.h"
#include "SingingEngine.h"
#include "WordSinger.h"
#include "NeuralSinger.h"

//==============================================================================
// Renders typed text to a natural speaking voice using the OS's built-in TTS
// engine. On macOS this is the system `say` synthesizer: offline, no API key,
// no network, and it already sounds like a person - which is exactly why we do
// not hand-roll a formant synth.
//
// Everything runs on a background thread. The finished audio is handed to the
// audio thread as an immutable buffer.
//==============================================================================
struct SpeechClip
{
    juce::AudioBuffer<float> buffer;
    double sampleRate = 44100.0;
    // Host-timeline second where sample 0 of this clip must sound. A sung clip is
    // anchored to the first note of the learned melody; -1 = use the START knob.
    double anchorSec = -1.0;
    // The notes actually sung (seconds from sample 0, final pitch) - empty for a spoken clip.
    // Exported as MIDI by the editor's DRAG MIDI tile.
    std::vector<Singing::Note> score;
    juce::StringArray words;   // the words actually rendered (Note::word indexes these); lyrics typed later don't change them
    juce::String lyrics;       // the lyric text this clip was made from
    double lengthSeconds() const
    {
        return sampleRate > 0.0 ? buffer.getNumSamples() / sampleRate : 0.0;
    }
};

using SpeechClipPtr = std::shared_ptr<const SpeechClip>;

class TTSRenderer : private juce::Thread
{
    static constexpr int kThreadStopMs = 5000;   // say-worker graceful stop budget
    static constexpr int kPollSliceMs  = 25;     // process-wait poll granularity

public:
    struct Listener
    {
        virtual ~Listener() = default;
        virtual void speechReady (SpeechClipPtr clip) = 0;
        virtual void speechFailed (const juce::String& error) = 0;
        virtual void speechStatus (const juce::String& message) = 0;
    };

    TTSRenderer() : juce::Thread ("VocalScribe TTS") {}

    ~TTSRenderer() override
    {
        // Invalidate any callAsync lambdas still queued on the message thread:
        // they capture this token, not `this`, so they become no-ops instead of
        // dereferencing a destroyed renderer.
        alive->store (false);
        stopThread (kThreadStopMs);
    }

    void setListener (Listener* l) { listener.store (l); }
    bool isBusy() const { return isThreadRunning(); }

    // Call before the owner starts tearing down: stops the worker and neutralises
    // any queued message-thread callbacks.
    void shutdown()
    {
        alive->store (false);
        signalThreadShouldExit();
        stopThread (kThreadStopMs);
        listener.store (nullptr);
    }

    // targetSeconds <= 0 = keep the natural speaking length.
    // melody empty       = speak (no singing); otherwise the speech is re-pitched
    //                      onto the melody with formants preserved.
    // targetSeconds > 0  = stretch the lyrics to exactly this long ("fit to track")
    // targetSeconds <= 0 = keep the natural speaking length (the default), so a
    //                      3 s lyric occupies the FIRST 3 s of the track, not all of it.
    // maxSeconds    > 0  = never exceed the track length (compress if the lyric is longer)
    void render (const juce::String& text, const juce::String& voiceName,
                 int wordsPerMinute, double outputSampleRate,
                 double targetSeconds, double maxSeconds, double melodyOffsetSec, Contour melody,
                 Singing::Params singParams = {}, std::vector<double> melodyOnsets = {})
    {
        if (isThreadRunning()) return;
        theSing = singParams;
        theOnsets = std::move (melodyOnsets);
        theText = text;
        theSing.expectedSyllables = Singing::countSyllables (text);   // 2.16: guides the word splitter
        theVoice = voiceName;
        theRate = juce::jlimit (90, 350, wordsPerMinute);
        theSampleRate = outputSampleRate;
        theTarget = targetSeconds;
        theMax = maxSeconds;
        theOffset = melodyOffsetSec;
        theMelody = std::move (melody);
        startThread();
    }

    // Available system voices (message thread). Cached: shelling out to `say -v ?`
    // on every editor open would stall the UI thread each time.
    static juce::StringArray& voiceCache() { static juce::StringArray cached; return cached; }
    static void refreshVoices() { voiceCache().clear(); }   // after a voice was installed

    static juce::StringArray listVoices()
    {
        auto& cached = voiceCache();
        if (! cached.isEmpty()) return cached;

        juce::StringArray voices;
        // 4.0: every voice is a neural singer. The system speech voices are only offered on a Mac that cannot
        // run the neural singer (macOS < 13.3 or no voice installed), as before.
        if (Neural::available())
        {
            for (auto& v : Neural::listVoices()) voices.add (v.display);
            cached = voices;
            return cached;
        }
       #if JUCE_MAC
        juce::ChildProcess proc;
        if (proc.start (juce::StringArray { "/usr/bin/say", "-v", "?" }))
            voices.addArray (parseVoiceList (proc.readAllProcessOutput()));
       #endif
        if (voices.isEmpty()) voices.add ("Samantha");
        cached = voices;
        return cached;
    }

    // Parses `say -v ?` output. Each line is "<name>  <locale>  # <sample>", and the
    // NAME MAY CONTAIN SPACES: "Samantha (Enhanced)", "Ava (Premium)". Cutting at the
    // first space (as before) turned every Enhanced/Premium voice into the old compact
    // voice of the same name - the robotic one - even when the user had downloaded the
    // natural-sounding version. English voices only; Premium first, then Enhanced,
    // then the rest, so the default (item 1) is the most natural voice installed.
    static juce::StringArray parseVoiceList (const juce::String& out)
    {
        juce::StringArray premium, enhanced, plain;
        for (auto& line : juce::StringArray::fromLines (out))
        {
            const auto head = line.upToFirstOccurrenceOf ("#", false, false);
            const auto toks = juce::StringArray::fromTokens (head, " \t", "");
            int loc = -1;
            for (int i = toks.size() - 1; i >= 1; --i)
                if (toks[i].length() >= 5 && toks[i][2] == '_' && toks[i].startsWith ("en")) { loc = i; break; }
            if (loc < 1) continue;

            juce::StringArray nameToks;
            for (int i = 0; i < loc; ++i) if (toks[i].isNotEmpty()) nameToks.add (toks[i]);
            const auto name = nameToks.joinIntoString (" ").trim();
            if (name.isEmpty()) continue;

            auto& bucket = name.containsIgnoreCase ("(Premium)") ? premium
                         : name.containsIgnoreCase ("(Enhanced)") ? enhanced : plain;
            bucket.addIfNotAlreadyThere (name);
        }
        juce::StringArray all;
        all.addArray (premium); all.addArray (enhanced); all.addArray (plain);
        return all;
    }

private:
    void run() override
    {
       #if ! JUCE_MAC
        fail ("Built-in TTS requires macOS.");
        return;
       #else
        if (theText.trim().isEmpty()) { fail ("Type some lyrics first."); return; }

        if (Neural::isNeuralVoice (theVoice)) { singNeural(); return; }

        status ("Creating the vocal: speaking your lyrics...");

        auto tmp = juce::File::createTempFile (".wav");   // unique: two instances can render at the same moment
        tmp.deleteFile();

        // Pass the lyrics through a FILE, not argv. A line that begins with "-"
        // would otherwise be swallowed by `say` as an option, and long lyrics can
        // run into argument-length limits.
        auto tmpTxt = juce::File::createTempFile (".txt");
        if (! tmpTxt.replaceWithText (theText, false, false, "\n"))
        {
            fail ("Could not write the lyrics to a temporary file.");
            tmp.deleteFile();
            return;
        }

        juce::StringArray args;
        args.add ("/usr/bin/say");
        args.add ("-v"); args.add (theVoice);
        args.add ("-r"); args.add (juce::String (theRate));
        args.add ("-o"); args.add (tmp.getFullPathName());
        args.add ("--data-format=LEF32@" + juce::String ((int) theSampleRate));
        args.add ("--file-format=WAVE");
        args.add ("-f"); args.add (tmpTxt.getFullPathName());

        auto cleanup = [&tmp, &tmpTxt] { tmp.deleteFile(); tmpTxt.deleteFile(); };

        juce::ChildProcess proc;
        if (! proc.start (args)) { fail ("Could not start the system speech synthesizer."); cleanup(); return; }

        // Poll instead of blocking for 30 s. A blocking wait ignores
        // threadShouldExit(), so deleting the plugin mid-generation would stall for
        // 5 s and then have the thread force-killed, orphaning the `say` process.
        // Thread::wait() is woken immediately by stopThread()'s notify().
        const double deadline = juce::Time::getMillisecondCounterHiRes() + 30000.0;
        while (proc.isRunning())
        {
            if (threadShouldExit())                                   { proc.kill(); cleanup(); return; }
            if (juce::Time::getMillisecondCounterHiRes() > deadline)
            {
                proc.kill();
                fail ("The speech synthesizer timed out.");
                cleanup();
                return;
            }
            wait (kPollSliceMs);
        }
        tmpTxt.deleteFile();

        if (threadShouldExit()) { tmp.deleteFile(); return; }

        // A non-zero exit from `say` means the render failed even if a stale/partial
        // file is present - report it rather than reading garbage or falling silent.
        const juce::uint32 exitCode = proc.getExitCode();
        if (exitCode != 0)
        {
            fail ("The speech synthesizer reported an error (code "
                  + juce::String ((int) exitCode) + "). Check the selected voice.");
            tmp.deleteFile();
            return;
        }
        if (! tmp.existsAsFile() || tmp.getSize() == 0)
        {
            fail ("Speech synthesis produced no audio. Try another voice.");
            tmp.deleteFile();
            return;
        }

        juce::AudioFormatManager fm; fm.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (fm.createReaderFor (tmp));
        if (reader == nullptr) { fail ("Could not read the synthesized speech."); tmp.deleteFile(); return; }

        auto clip = std::make_shared<SpeechClip>();
        clip->sampleRate = reader->sampleRate;
        clip->buffer.setSize ((int) reader->numChannels, (int) reader->lengthInSamples);
        reader->read (&clip->buffer, 0, (int) reader->lengthInSamples, 0, true, true);
        reader.reset();
        tmp.deleteFile();

        const double natural = clip->lengthSeconds();

        // RULE: the sung passage occupies exactly the spoken length of the lyrics.
        // Trim the melody to the notes that fall within `natural` seconds from the
        // start, so a 10 s lyric sings over 10 s of the track - never stretched to
        // fill the whole song, never crushed.
        Contour singMelody = theMelody;
        double melodySpanEnd = singMelody.t0 + natural;
        if (! singMelody.isEmpty())
        {
            // The vocal begins at the melody's OWN start, so the passage length is
            // simply `natural` seconds of melody frames from the beginning - NOT an
            // absolute host time (theOffset/t0), which made this trim a no-op whenever
            // the melody was recorded mid-song.
            //
            // Measured from the FIRST NOTE (at or after where the vocal may start), not
            // from where capture began: playing an 8-second intro before the melody used
            // to spend 8 of the lyric's seconds on silence - 21 syllables were crammed
            // onto 7 notes and the rest of the melody was never sung.
            const int startFrame = juce::jlimit (0, (int) singMelody.f0.size(),
                                                 (int) std::floor ((theOffset - singMelody.t0) / singMelody.hopSec));
            int firstVoiced = startFrame;
            while (firstVoiced < (int) singMelody.f0.size() && singMelody.f0[(size_t) firstVoiced] <= 0.0f) ++firstVoiced;
            const int spanFrames = firstVoiced + (int) std::ceil (natural / singMelody.hopSec);
            // "Spread lyrics over the whole melody" must not be cut back to the spoken
            // length - that made the switch do nothing but loosen the melisma cap.
            if (! theSing.spread && spanFrames > 0 && spanFrames < (int) singMelody.f0.size())
                singMelody.f0.resize ((size_t) spanFrames);
            melodySpanEnd = singMelody.t0 + (int) singMelody.f0.size() * singMelody.hopSec;
        }

        // ---- make it SING -------------------------------------------------
        // Note-aligned articulation: consonants stay short, vowels are held out
        // across each note, spare notes become melisma, and sustained notes get
        // vibrato. This is what separates singing from re-pitched speech.
        if (! theMelody.isEmpty())
        {
            status ("Creating the vocal: fitting the words to the melody...");
            std::vector<double> spanOnsets;
            const double onsetSpanEnd = melodySpanEnd;   // host-time end of the trimmed span
            for (double o : theOnsets) if (o <= onsetSpanEnd) spanOnsets.push_back (o);
            juce::String info;
            double sungStart = -1.0;
            std::vector<Singing::Note> score;
            juce::AudioBuffer<float> sung;
            juce::StringArray wordTexts;
            // 3.0: sing word by word - every word spoken on its own, so its boundaries are exact (no guessing
            // inside a sentence). Harmony voices still use the phrase engine below.
            if (theSing.engine == 1 && theSing.harmonySemis == 0 && theSing.harmony2Semis == 0)
            {
                status ("Creating the vocal: speaking each word...");
                std::vector<WordSing::Word> words;
                wordTexts.clear();
                auto toks = juce::StringArray::fromTokens (theText, " \t\r\n,.;:!?\"()", "");
                toks.removeEmptyStrings();
                bool ok = toks.size() > 0 && toks.size() <= 150;
                for (int i = 0; ok && i < toks.size(); ++i)
                {
                    const auto w = toks[i].retainCharacters ("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789'-");
                    if (w.isEmpty()) continue;
                    WordSing::Word wd; wd.text = w; double wsr = 0;
                    ok = sayToBuffer (w, wd.audio, wsr) && std::abs (wsr - clip->sampleRate) < 1.0;
                    if (ok) { wordTexts.add (wd.text); words.push_back (std::move (wd)); }
                    if (threadShouldExit()) return;
                }
                if (ok && ! words.empty())
                {
                    status ("Creating the vocal: singing word by word...");
                    sung = WordSing::sing (words, clip->sampleRate, singMelody, theOffset, theSing, info, spanOnsets, &sungStart, &score);
                }
            }
            if (sung.getNumSamples() == 0)
            {
                wordTexts.clear();   // the phrase engine labels no words
                sung = Singing::sing (clip->buffer, clip->sampleRate, singMelody, theOffset, theSing, info, spanOnsets, &sungStart, &score);
            }

            if (sung.getNumSamples() > 0)
            {
                auto out = std::make_shared<SpeechClip>();
                out->sampleRate = clip->sampleRate;
                out->buffer = std::move (sung);
                out->anchorSec = sungStart;   // play it where the melody actually is
                out->score = std::move (score);
                out->lyrics = theText;
                for (auto& w : wordTexts) out->words.add (w);
                clip = out;
                status ("Vocal created: " + info);
            }
            else
            {
                // The melody was present but singing produced nothing - say WHY, in
                // plain language, instead of quietly reverting to speech.
                status ("Could not sing these lyrics on the melody, so the vocal is spoken: " + (info.isNotEmpty() ? info
                        : "the lyrics could not be aligned to the melody."));
            }
        }
        else
        {
            // The #1 reason people hear speech instead of singing: no melody was
            // ever learned. Make that unmistakable rather than silently speaking.
            status ("No melody learned yet, so the vocal is spoken. Put this plugin on a track "
                    "with a clear single-note melody, press LISTEN, play that part, then SING IT.");
        }

        if (theMelody.isEmpty() && (theTarget > 0.05 || (theMax > 0.05 && natural > theMax)))
        {
            // no melody learned: just fit the spoken take to the requested length
            double target = theTarget > 0.05 ? theTarget : juce::jmax (theMax, natural * 0.5);
            if (target > natural * 4.0)
                status ("Stretching " + juce::String (natural, 1) + "s of lyrics over "
                        + juce::String (target, 1) + "s - this will sound very slow.");
            Contour none;
            auto fitted = std::make_shared<SpeechClip>();
            fitted->sampleRate = clip->sampleRate;
            fitted->buffer = PSOLA::sing (clip->buffer, clip->sampleRate, none, target);
            clip = fitted;
        }

        if (threadShouldExit()) return;

        SpeechClipPtr result = clip;
        auto token = alive;
        auto* l = listener.load();
        juce::MessageManager::callAsync ([token, l, result]
        {
            if (token->load() && l != nullptr) l->speechReady (result);
        });
       #endif
    }

    // 4.0: the neural singer - the lyric is sung straight from the melody, no speech involved
    void singNeural()
    {
        Neural::VoiceRef voice;
        if (! Neural::findVoice (theVoice, voice)) { fail ("The voice '" + theVoice + "' is not installed."); return; }
        if (theMelody.isEmpty())
        {
            fail ("Neural voices sing on a melody. Press LISTEN and play your melody track first (or drop a .mid file).");
            return;
        }
        auto notes = Singing::segmentNotes (theMelody, theOffset, theOnsets);
        if (notes.empty()) { fail ("No notes found in the learned melody. Press LISTEN and play the melody again."); return; }
        int oct = 0;
        if (theSing.autoOctave) oct = Singing::fitToVoiceRange (notes, voice.speechHz);   // each character has its own register
        else                    { Singing::transpose (notes, theSing.octave); oct = theSing.octave; }
        // 4.0: pitch moves the whole line; a chosen key keeps it (and the harmonies) in that key
        auto shift = [&notes] (double semis) { const float m = (float) std::pow (2.0, semis / 12.0); for (auto& n : notes) if (n.f0 > 0.0f) n.f0 *= m; };
        if (std::abs (theSing.pitchSemis) > 0.001f) shift (theSing.pitchSemis);            // whole semitones first
        const int songKey = theSing.keyOverride >= 0 ? theSing.keyOverride : Singing::detectKey (notes);
        int snapped = 0;
        if (theSing.snapToKey || theSing.keyOverride >= 0) snapped = Singing::snapNotesToKey (notes, songKey);
        if (std::abs (theSing.fineCents) > 0.001f) shift (theSing.fineCents / 100.0);       // cents last: snapping is on the semitone grid

        auto r = Neural::sing (voice, juce::StringArray::fromTokens (theText, " \t\r\n,.;:!?\"()", ""), notes, theSing,
                               [this] { return threadShouldExit(); }, [this] (const juce::String& m) { status (m); });
        if (threadShouldExit()) return;
        if (r.audio.getNumSamples() == 0) { fail (r.error.isNotEmpty() ? r.error : juce::String ("The neural singer produced no audio.")); return; }

        // harmony: the same singer sings the line again on the harmony notes (in key, or a fixed interval), mixed under the lead
        int harmonies = 0;
        if (theSing.harmonyLevel > 0.001f)
        {
            static const std::map<int, int> semiToDegrees { { -4, -2 }, { 4, 2 }, { 5, 3 }, { 7, 4 }, { 12, 7 } };
            const int key = songKey;
            const auto words = juce::StringArray::fromTokens (theText, " \t\r\n,.;:!?\"()", "");
            const float hl = juce::jlimit (0.0f, 1.0f, theSing.harmonyLevel);
            int idx = 0;
            for (int semis : { theSing.harmonySemis, theSing.harmony2Semis })
            {
                if (semis == 0) continue;
                ++idx;
                auto hn = notes;
                auto dit = semiToDegrees.find (semis);
                for (auto& n : hn)
                    if (n.f0 > 0.0f)
                    {
                        const float fine = (float) std::pow (2.0, theSing.fineCents / 1200.0);   // the key grid is in whole semitones
                        n.f0 = theSing.diatonic && dit != semiToDegrees.end() ? Singing::diatonicShift (n.f0 / fine, key, dit->second) * fine
                                                                              : n.f0 * (float) std::pow (2.0, semis / 12.0);
                    }
                auto hv = voice;
                hv.gender = juce::jlimit (-1.0f, 1.0f, voice.gender + 0.08f * (float) idx);   // a slightly different throat per voice
                auto hp = theSing;
                hp.humanize = juce::jlimit (0.0f, 1.0f, theSing.humanize + 0.1f * (float) idx);
                const juce::String tag = "Harmony " + juce::String (idx) + ": ";
                auto h = Neural::sing (hv, words, hn, hp, [this] { return threadShouldExit(); },
                                       [this, tag] (const juce::String& m) { status (tag + m); });
                if (threadShouldExit()) return;
                if (h.audio.getNumSamples() == 0) continue;
                const int off = (int) std::lround ((h.startSec - r.startSec) * r.sampleRate);
                const int n = r.audio.getNumSamples();
                auto* d = r.audio.getWritePointer (0);
                const auto* hs = h.audio.getReadPointer (0);
                for (int i = 0; i < n; ++i)
                {
                    const int j = i - off;
                    if (j >= 0 && j < h.audio.getNumSamples()) d[i] += hs[j] * hl * 0.8f;
                }
                ++harmonies;
            }
            if (harmonies > 0)
            {
                auto* d = r.audio.getWritePointer (0);
                for (int i = 0; i < r.audio.getNumSamples(); ++i) d[i] = d[i] / (1.0f + std::abs (d[i]) * 0.35f);   // smooth, no hard clip
                const float pk = r.audio.getMagnitude (0, r.audio.getNumSamples());
                if (pk > 1e-6f) r.audio.applyGain (0.89f / pk);
            }
        }

        if (r.startSec < 0.0)   // the first note sits under the 0.5 s lead-in (a song starting at bar 1): drop what falls before 0:00
        {
            const int cut = juce::jmin (r.audio.getNumSamples() - 1, (int) std::ceil (-r.startSec * r.sampleRate));
            juce::AudioBuffer<float> t (1, r.audio.getNumSamples() - cut);
            t.copyFrom (0, 0, r.audio, 0, cut, t.getNumSamples());
            const int fade = juce::jmin (t.getNumSamples(), (int) (0.005 * r.sampleRate));
            t.applyGainRamp (0, fade, 0.0f, 1.0f);
            for (auto& n : r.score) { n.start = juce::jmax (0.0, n.start + r.startSec); n.end = juce::jmax (0.0, n.end + r.startSec); }
            r.audio = std::move (t);
            r.startSec = 0.0;
        }
        auto clip = std::make_shared<SpeechClip>();
        clip->sampleRate = r.sampleRate;
        clip->buffer = std::move (r.audio);
        clip->anchorSec = r.startSec;
        clip->score = std::move (r.score);
        clip->words = r.words;
        clip->lyrics = theText;
        juce::String info = r.info;
        if (oct != 0) info += ", octave " + juce::String (oct > 0 ? "+" : "") + juce::String (oct);
        if (snapped > 0) info += ", " + juce::String (snapped) + " note(s) snapped to key";
        if (harmonies > 0) info += ", " + juce::String (harmonies) + (theSing.diatonic ? " harmony voice(s) in key" : " harmony voice(s)");
        status ("Vocal created: " + info);

        SpeechClipPtr result = clip;
        auto token = alive;
        auto* l = listener.load();
        juce::MessageManager::callAsync ([token, l, result] { if (token->load() && l != nullptr) l->speechReady (result); });
    }

    // 3.0: speak one word with the same voice and rate; false on any failure (the caller then falls back)
    bool sayToBuffer (const juce::String& word, juce::AudioBuffer<float>& out, double& srOut)
    {
        auto wav = juce::File::createTempFile (".wav");
        auto txt = juce::File::createTempFile (".txt");
        auto cleanup = [&] { wav.deleteFile(); txt.deleteFile(); };
        if (! txt.replaceWithText (word, false, false, "\n")) { cleanup(); return false; }
        juce::StringArray args { "/usr/bin/say", "-v", theVoice, "-r", juce::String (theRate), "-o", wav.getFullPathName(),
                                 "--data-format=LEF32@" + juce::String ((int) theSampleRate), "--file-format=WAVE", "-f", txt.getFullPathName() };
        juce::ChildProcess proc;
        if (! proc.start (args)) { cleanup(); return false; }
        const double deadline = juce::Time::getMillisecondCounterHiRes() + 10000.0;
        while (proc.isRunning())
        {
            if (threadShouldExit() || juce::Time::getMillisecondCounterHiRes() > deadline) { proc.kill(); cleanup(); return false; }
            wait (kPollSliceMs);
        }
        if (proc.getExitCode() != 0 || ! wav.existsAsFile() || wav.getSize() == 0) { cleanup(); return false; }
        if (wordFormats == nullptr) { wordFormats = std::make_unique<juce::AudioFormatManager>(); wordFormats->registerBasicFormats(); }
        std::unique_ptr<juce::AudioFormatReader> r (wordFormats->createReaderFor (wav));
        if (r == nullptr || r->lengthInSamples <= 0) { r.reset(); cleanup(); return false; }
        srOut = r->sampleRate;
        out.setSize (1, (int) r->lengthInSamples);
        r->read (&out, 0, (int) r->lengthInSamples, 0, true, false);
        r.reset(); cleanup();
        return true;
    }

    void fail (const juce::String& msg)
    {
        auto token = alive;
        auto* l = listener.load();
        juce::MessageManager::callAsync ([token, l, msg]
        {
            if (token->load() && l != nullptr) l->speechFailed (msg);
        });
    }

    void status (const juce::String& msg)
    {
        auto token = alive;
        auto* l = listener.load();
        juce::MessageManager::callAsync ([token, l, msg]
        {
            if (token->load() && l != nullptr) l->speechStatus (msg);
        });
    }

    std::atomic<Listener*> listener { nullptr };   // set on the message thread, read on the worker
    std::unique_ptr<juce::AudioFormatManager> wordFormats;   // worker thread only: one per renderer, not one per word
    std::shared_ptr<std::atomic<bool>> alive { std::make_shared<std::atomic<bool>> (true) };
    juce::String theText, theVoice { "Samantha" };
    int theRate = 180;
    double theSampleRate = 44100.0, theTarget = 0.0, theMax = 0.0, theOffset = 0.0;
    Contour theMelody;
    Singing::Params theSing;
    std::vector<double> theOnsets;
};
