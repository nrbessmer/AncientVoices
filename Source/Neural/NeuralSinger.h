#pragma once
// VocalScribe 4: the NEURAL singer. Lyrics + the learned melody are sung directly by a DiffSinger voice model
// (OpenUtau "DS" voicebank layout, ONNX), not bent from speech:
//   lyric -> phonemes (the voicebank's English dictionary, rule-based guess for unknown words)
//   -> phoneme timing (dur model) -> natural pitch curve over the notes (pitch model)
//   -> mel spectrogram (acoustic model) -> audio (the voicebank's vocoder), 44.1 kHz
// ONNX Runtime is loaded at run time (dlopen) so the plugin still opens - and falls back to the speech engine -
// on a Mac without it (macOS 12, a missing library).
// (c)(p) 2026 Tully EDM Vibe - info@tullyedmvibe.com
#include <JuceHeader.h>
#include "PitchAnalyzer.h"
#include "SingingEngine.h"
#include "VoiceFX.h"
#if JUCE_WINDOWS
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #include <windows.h>
 namespace NeuralDl { inline void* open (const juce::File& f) { return (void*) LoadLibraryW (f.getFullPathName().toWideCharPointer()); }
                      inline void* sym (void* h, const char* s) { return (void*) GetProcAddress ((HMODULE) h, s); } }
#else
 #include <dlfcn.h>
 namespace NeuralDl { inline void* open (const juce::File& f) { return dlopen (f.getFullPathName().toRawUTF8(), RTLD_NOW | RTLD_LOCAL); }
                      inline void* sym (void* h, const char* s) { return dlsym (h, s); } }
#endif
#include <map>
#include <set>
#include <functional>
#include <thread>
#include <atomic>
#include <mutex>

#define ORT_API_MANUAL_INIT
#include "../ThirdParty/onnxruntime/include/onnxruntime_cxx_api.h"   // header-only use: the library is dlopen-ed
#undef ORT_API_MANUAL_INIT

namespace Neural
{
    inline void releaseAllModels();   // at process exit, before ONNX Runtime's own teardown (below)

    //==========================================================================
    // ONNX Runtime, loaded once per process
    //==========================================================================
    struct Runtime
    {
        bool ok = false;
        juce::String error;
        std::unique_ptr<Ort::Env> env;

        static Runtime& get()
        {
            static Runtime rt;
            static std::once_flag once;
            std::call_once (once, [] { rt.load(); });
            return rt;
        }

        static juce::Array<juce::File> libraryCandidates()
        {
            juce::Array<juce::File> c;
            // 1. inside the plugin bundle: Contents/MacOS/<binary> -> Contents/Frameworks/libonnxruntime.dylib
            const auto exe = juce::File::getSpecialLocation (juce::File::currentExecutableFile);
           #if JUCE_WINDOWS
            c.add (exe.getSiblingFile ("onnxruntime.dll"));
            c.add (juce::File::getSpecialLocation (juce::File::commonApplicationDataDirectory).getChildFile ("Tully EDM Vibe").getChildFile ("onnxruntime").getChildFile ("onnxruntime.dll"));
           #endif
            c.add (exe.getParentDirectory().getSiblingFile ("Frameworks").getChildFile ("libonnxruntime.dylib"));
            // 2. where the installer puts it (one copy shared by the AU, VST3 and app), then the user's folder
            c.add (juce::File ("/Library/Application Support/VocalScribe/onnxruntime/libonnxruntime.dylib"));
            c.add (supportFolder().getChildFile ("onnxruntime").getChildFile ("libonnxruntime.dylib"));
            if (auto* e = std::getenv ("VS_ORT_LIB")) c.add (juce::File (juce::String::fromUTF8 (e)));
            return c;
        }

        static juce::File supportFolder()
        {
            return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory)
                       .getChildFile ("Application Support").getChildFile ("VocalScribe");
        }

    private:
        void load()
        {
            // (the library itself needs macOS 13.3+: on an older system dlopen fails and we fall back)
            void* h = nullptr;
            for (auto& f : libraryCandidates())
                if (f.existsAsFile() && (h = NeuralDl::open (f)) != nullptr) break;
            if (h == nullptr) { error = "The neural singer needs macOS 13.3 or later (its ONNX Runtime library could not be loaded)."; return; }
            using GetBase = const OrtApiBase* (*)();
            auto getBase = (GetBase) NeuralDl::sym (h, "OrtGetApiBase");
            const OrtApi* api = getBase != nullptr ? getBase()->GetApi (ORT_API_VERSION) : nullptr;
            if (api == nullptr) { error = "The neural singer's runtime is the wrong version."; return; }
            Ort::InitApi (api);
            try
            {
                env = std::make_unique<Ort::Env> (ORT_LOGGING_LEVEL_ERROR, "VocalScribe");
                ok = true;
                // ONNX Runtime registered its own exit-time teardown when the Env was made. Ours is registered
                // after it, so it runs FIRST: the models and our Env are released while the runtime is still
                // whole. (The other order aborts the host when it quits: "mutex lock failed".)
                std::atexit ([] { releaseAllModels(); Runtime::get().env.reset(); });
            }
            catch (const std::exception& e) { error = juce::String ("Could not start ONNX Runtime: ") + e.what(); }
        }
    };

    //==========================================================================
    // tiny readers for the voicebank's YAML files (only what DS voicebanks use)
    //==========================================================================
    namespace yaml
    {
        inline juce::String unquote (juce::String s)
        {
            s = s.upToFirstOccurrenceOf (" #", false, false).trim();
            if (s.length() >= 2 && (s[0] == '"' || s[0] == '\'') && s[s.length() - 1] == s[0]) s = s.substring (1, s.length() - 1);
            return s;
        }
        // top-level "key: value"
        inline juce::String value (const juce::StringArray& lines, const juce::String& key)
        {
            for (auto& l : lines)
                if (l.startsWith (key + ":")) return unquote (l.fromFirstOccurrenceOf (":", false, false));
            return {};
        }
        // top-level "key:" followed by "  - item" lines
        inline juce::StringArray list (const juce::StringArray& lines, const juce::String& key)
        {
            juce::StringArray out; bool in = false;
            for (auto& l : lines)
            {
                if (l.startsWith (key + ":")) { in = true; continue; }
                if (! in) continue;
                const auto t = l.trim();
                if (t.startsWith ("- ")) out.add (unquote (t.substring (2)));
                else if (t.isNotEmpty() && ! t.startsWith ("#") && ! l.startsWithChar (' ')) break;
            }
            return out;
        }
        inline juce::StringArray read (const juce::File& f) { juce::StringArray a; a.addLines (f.loadFileAsString()); return a; }
    }

    //==========================================================================
    // English letter-to-sound guess for words the dictionary lacks (typos, names, slang)
    //==========================================================================
    inline std::vector<std::string> guessPhonemes (const std::string& w)
    {
        std::vector<std::string> p;
        const size_t n = w.size();
        auto at = [&] (size_t i) { return i < n ? w[i] : '\0'; };
        auto isV = [] (char c) { return c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u' || c == 'y'; };
        size_t i = 0;
        while (i < n)
        {
            const char c = w[i], d = at (i + 1);
            const std::string two = w.substr (i, 2), three = w.substr (i, 3);
            if (three == "igh") { p.push_back ("ay"); i += 3; continue; }
            if (three == "tch") { p.push_back ("ch"); i += 3; continue; }
            if (two == "th") { p.push_back (i == 0 ? "dh" : "th"); i += 2; continue; }
            if (two == "sh") { p.push_back ("sh"); i += 2; continue; }
            if (two == "ch") { p.push_back ("ch"); i += 2; continue; }
            if (two == "ph") { p.push_back ("f"); i += 2; continue; }
            if (two == "ng") { p.push_back ("ng"); i += 2; continue; }
            if (two == "ck") { p.push_back ("k"); i += 2; continue; }
            if (two == "qu") { p.push_back ("k"); p.push_back ("w"); i += 2; continue; }
            if (two == "wh") { p.push_back ("w"); i += 2; continue; }
            if (two == "ee" || two == "ea") { p.push_back ("iy"); i += 2; continue; }
            if (two == "oo") { p.push_back ("uw"); i += 2; continue; }
            if (two == "ai" || two == "ay") { p.push_back ("ey"); i += 2; continue; }
            if (two == "oa") { p.push_back ("ow"); i += 2; continue; }
            if (two == "ou" || two == "ow") { p.push_back ("aw"); i += 2; continue; }
            if (two == "oi" || two == "oy") { p.push_back ("oy"); i += 2; continue; }
            if (two == "au" || two == "aw") { p.push_back ("ao"); i += 2; continue; }
            if (two == "er" || two == "ir" || two == "ur") { p.push_back ("er"); i += 2; continue; }
            if (two == "ar") { p.push_back ("aa"); p.push_back ("r"); i += 2; continue; }
            if (two == "or") { p.push_back ("ao"); p.push_back ("r"); i += 2; continue; }
            if (c == d && ! isV (c)) { ++i; continue; }                    // doubled consonant
            const bool magicE = isV (c) && c != 'y' && ! isV (d) && d != '\0' && at (i + 2) == 'e' && i + 3 == n;
            switch (c)
            {
                case 'a': p.push_back (magicE ? "ey" : "ae"); break;
                case 'e': if (i + 1 == n && ! p.empty()) break; p.push_back (magicE ? "iy" : "eh"); break;   // silent final e
                case 'i': p.push_back (magicE ? "ay" : "ih"); break;
                case 'o': p.push_back (magicE ? "ow" : "aa"); break;
                case 'u': p.push_back (magicE ? "uw" : "ah"); break;
                case 'y': p.push_back (i == 0 ? "y" : (i + 1 == n ? "iy" : "ih")); break;
                case 'c': p.push_back (d == 'e' || d == 'i' || d == 'y' ? "s" : "k"); break;
                case 'g': p.push_back (d == 'e' || d == 'i' ? "jh" : "g"); break;
                case 'j': p.push_back ("jh"); break;
                case 'q': p.push_back ("k"); break;
                case 'x': p.push_back ("k"); p.push_back ("s"); break;
                case 'h': p.push_back ("hh"); break;
                case 'b': case 'd': case 'f': case 'k': case 'l': case 'm': case 'n': case 'p': case 'r':
                case 's': case 't': case 'v': case 'w': case 'z':
                    p.push_back (std::string (1, c)); break;
                default: break;
            }
            ++i;
        }
        return p;
    }

    //==========================================================================
    // one DS voicebank (shared by every plugin instance that uses it)
    //==========================================================================
    struct Voicebank
    {
        juce::File dir;
        juce::String name;
        juce::StringArray speakers;                       // acoustic speaker ids, e.g. "tiger_fresh"
        std::map<std::string, std::vector<std::string>> dict;
        std::set<std::string> vowels;
        std::map<std::string, int64_t> idDur, idPitch, idAc;   // phoneme -> token id, per model
        juce::File fAc, fVoc, fLingDur, fDur, fLingPitch, fPitch;
        juce::File embDurDir, embPitchDir, embAcDir;
        std::vector<juce::File> spkAc, spkDur, spkPitch;   // each model's speaker embedding, by speaker index (no extension)
        float melScale = 1.0f;          // the acoustic model's mel -> the vocoder's (ln vs log10)
        float maxDepth = 0.6f;          // shallow-diffusion depth limit, 0..1
        bool borrowedVocoder = false, borrowedDict = false;
        int sampleRate = 44100, hop = 512;
        bool usePitchModel = false;
        std::unique_ptr<Ort::Session> sAc, sVoc, sLingDur, sDur, sLingPitch, sPitch;
        std::mutex runLock;                               // one render at a time per voicebank

        static std::map<std::string, int64_t> readPhonemes (const juce::File& f)
        {
            std::map<std::string, int64_t> m; int64_t i = 0;
            for (auto& l : juce::StringArray::fromLines (f.loadFileAsString()))
            { const auto t = l.trim(); if (t.isNotEmpty() || i == 0) m[t.toStdString()] = i; ++i; }
            return m;
        }

        // reads the layout; models are opened on first use (they are hundreds of MB)
        bool open (const juce::File& d, juce::String& err)
        {
            dir = d;
            const auto top = yaml::read (d.getChildFile ("dsconfig.yaml"));
            const auto chr = yaml::read (d.getChildFile ("character.yaml"));
            name = yaml::value (chr, "name"); if (name.isEmpty()) name = d.getFileName();
            name = name.upToFirstOccurrenceOf (" DS", false, false).trim();
            fAc = d.getChildFile (yaml::value (top, "acoustic"));
            for (auto s : yaml::list (top, "speakers")) { embAcDir = d.getChildFile (s).getParentDirectory(); spkAc.push_back (d.getChildFile (s)); speakers.add (juce::File (s).getFileName()); }
            auto vocDir = d.getChildFile (yaml::value (top, "vocoder"));
            if (! vocDir.getChildFile ("vocoder.yaml").existsAsFile()) vocDir = d.getChildFile ("dsvocoder");   // "vocoder: titaniagan" names it, OpenUtau-style
            auto vocYaml = yaml::read (vocDir.getChildFile ("vocoder.yaml"));
            fVoc = vocDir.getChildFile (yaml::value (vocYaml, "model"));
            // a voicebank whose own vocoder is licensed non-commercial sings through TIGER's vocoder (same mel layout)
            {
                const auto tigerVoc = d.getSiblingFile ("TIGER").getChildFile ("dsvocoder");
                const auto lic = d.getChildFile ("__license").getChildFile ("LICENSE_vocoder.txt").loadFileAsString();
                if (lic.containsIgnoreCase ("NonCommercial") && tigerVoc.getChildFile ("vocoder.yaml").existsAsFile() && ! std::getenv ("VS_NATIVE_VOCODER"))
                {
                    vocYaml = yaml::read (tigerVoc.getChildFile ("vocoder.yaml"));
                    fVoc = tigerVoc.getChildFile (yaml::value (vocYaml, "model"));
                    borrowedVocoder = true;
                }
            }
            {
                auto base = [] (juce::String b) { b = yaml::unquote (b.trim()); return b.isEmpty() ? juce::String ("10") : b; };
                const auto ab = base (yaml::value (top, "mel_base")), vb_ = base (yaml::value (vocYaml, "mel_base"));
                if (ab == "e" && vb_ != "e") melScale = (float) (1.0 / std::log (10.0));
                else if (ab != "e" && vb_ == "e") melScale = (float) std::log (10.0);
                const auto md = yaml::value (top, "max_depth").trim();
                if (md.isNotEmpty()) maxDepth = md.containsChar ('.') ? md.getFloatValue() : md.getFloatValue() / 1000.0f;
                maxDepth = juce::jlimit (0.05f, 1.0f, maxDepth);
            }
            idAc = readPhonemes (d.getChildFile (yaml::value (top, "phonemes")));

            const auto durDir = d.getChildFile ("dsdur"), pitchDir = d.getChildFile ("dspitch");
            const auto dc = yaml::read (durDir.getChildFile ("dsconfig.yaml"));
            fLingDur = durDir.getChildFile (yaml::value (dc, "linguistic")); fDur = durDir.getChildFile (yaml::value (dc, "dur"));
            idDur = readPhonemes (durDir.getChildFile (yaml::value (dc, "phonemes")));
            embDurDir = fDur.getParentDirectory();
            for (auto s : yaml::list (dc, "speakers")) spkDur.push_back (durDir.getChildFile (s));
            const auto pc = yaml::read (pitchDir.getChildFile ("dsconfig.yaml"));
            fLingPitch = pitchDir.getChildFile (yaml::value (pc, "linguistic")); fPitch = pitchDir.getChildFile (yaml::value (pc, "pitch"));
            idPitch = readPhonemes (pitchDir.getChildFile (yaml::value (pc, "phonemes")));
            embPitchDir = fPitch.getParentDirectory();
            for (auto s : yaml::list (pc, "speakers")) spkPitch.push_back (pitchDir.getChildFile (s));
            usePitchModel = fPitch.existsAsFile() && fLingPitch.existsAsFile();

            auto dictFile = durDir.getChildFile ("dsdict-en.yaml");
            if (! dictFile.existsAsFile()) dictFile = durDir.getChildFile ("dsdict.yaml");
            for (auto& l : juce::StringArray::fromLines (dictFile.loadFileAsString()))
            {
                const auto t = l.trim();
                if (t.startsWith ("- {symbol:"))
                {
                    const auto sym = t.fromFirstOccurrenceOf ("symbol:", false, false).upToFirstOccurrenceOf (",", false, false).trim();
                    if (t.contains ("type: vowel")) vowels.insert (sym.toStdString());
                }
                else if (t.startsWith ("- {grapheme:"))
                {
                    const auto g = yaml::unquote (t.fromFirstOccurrenceOf ("grapheme:", false, false).upToFirstOccurrenceOf (", phonemes", false, false));
                    const auto ph = t.fromFirstOccurrenceOf ("[", false, false).upToLastOccurrenceOf ("]", false, false);
                    std::vector<std::string> v;
                    for (auto& p : juce::StringArray::fromTokens (ph, ",", "")) if (p.trim().isNotEmpty()) v.push_back (p.trim().toStdString());
                    dict[g.toLowerCase().toStdString()] = std::move (v);
                }
            }
            // a voicebank without an English word list (it relies on the host's G2P) borrows TIGER's, sounds mapped
            if (dict.size() < 1000)
            {
                const auto tdict = d.getSiblingFile ("TIGER").getChildFile ("dsdur").getChildFile ("dsdict-en.yaml");
                static const std::map<std::string, std::vector<std::string>> mapTo {
                    { "ax", { "ah" } }, { "c", { "k" } }, { "cl", {} }, { "q", {} }, { "dr", { "d", "r" } }, { "tr", { "t", "r" } },
                    { "dx", { "d" } }, { "ee", { "iy" } }, { "ing", { "ih", "ng" } }, { "ll", { "l" } }, { "nd", { "n", "d" } },
                    { "nn", { "n" } }, { "or", { "ao", "r" } }, { "vf", { "f" } } };
                for (auto& l : juce::StringArray::fromLines (tdict.loadFileAsString()))
                {
                    const auto t = l.trim();
                    if (! t.startsWith ("- {grapheme:")) continue;
                    const auto g = yaml::unquote (t.fromFirstOccurrenceOf ("grapheme:", false, false).upToFirstOccurrenceOf (", phonemes", false, false));
                    const auto ph = t.fromFirstOccurrenceOf ("[", false, false).upToLastOccurrenceOf ("]", false, false);
                    std::vector<std::string> v; bool ok = true;
                    for (auto& p : juce::StringArray::fromTokens (ph, ",", ""))
                    {
                        const auto x = p.trim().toStdString(); if (x.empty()) continue;
                        auto it = mapTo.find (x);
                        for (auto& y : it != mapTo.end() ? it->second : std::vector<std::string> { x })
                        { if (idAc.count (y) && idDur.count (y)) v.push_back (y); else ok = false; }
                    }
                    if (ok && ! v.empty()) dict.emplace (g.toLowerCase().toStdString(), std::move (v));
                }
                borrowedDict = true;
            }
            vowels.erase ("AP"); vowels.erase ("SP");
            if (! fAc.existsAsFile() || ! fVoc.existsAsFile() || ! fDur.existsAsFile() || ! fLingDur.existsAsFile()
                || speakers.isEmpty() || dict.empty() || vowels.empty())
            { err = "Voice '" + d.getFileName() + "' is incomplete."; return false; }
            return true;
        }

        bool ensureSessions (juce::String& err)
        {
            auto& rt = Runtime::get();
            if (! rt.ok) { err = rt.error; return false; }
            if (sAc) return true;
            try
            {
                Ort::SessionOptions o;
                o.SetIntraOpNumThreads (juce::jlimit (1, 8, juce::SystemStats::getNumPhysicalCpus()));
                o.SetGraphOptimizationLevel (GraphOptimizationLevel::ORT_ENABLE_BASIC);   // 1.22: the extended Conv+activation fusion crashes on DS vocoders
                auto mk = [&] (const juce::File& f) { 
                   #if JUCE_WINDOWS
                    return std::make_unique<Ort::Session> (*rt.env, f.getFullPathName().toWideCharPointer(), o);
                   #else
                    return std::make_unique<Ort::Session> (*rt.env, f.getFullPathName().toRawUTF8(), o);
                   #endif
                     };
                sLingDur = mk (fLingDur); sDur = mk (fDur);
                if (usePitchModel) { sLingPitch = mk (fLingPitch); sPitch = mk (fPitch); }
                sVoc = mk (fVoc);
                sAc = mk (fAc);
            }
            catch (const std::exception& e) { sAc.reset(); err = juce::String ("Could not load the voice model: ") + e.what(); return false; }
            return true;
        }

        // kind: 0 acoustic, 1 duration, 2 pitch. Each model has its own embedding file for the same speaker.
        std::vector<float> embed (int kind, const juce::String& speaker) const
        {
            const int idx = speakers.indexOf (speaker);
            const auto& list = kind == 0 ? spkAc : kind == 1 ? spkDur : spkPitch;
            if (juce::isPositiveAndBelow (idx, (int) list.size()))
            {
                const auto f = list[(size_t) idx].getSiblingFile (list[(size_t) idx].getFileName() + ".emb");
                if (f.existsAsFile()) return embedding (f.getParentDirectory(), f.getFileNameWithoutExtension());
            }
            return embedding (kind == 0 ? embAcDir : kind == 1 ? embDurDir : embPitchDir, speaker);
        }

        std::vector<float> embedding (const juce::File& folder, const juce::String& speaker) const
        {
            juce::MemoryBlock mb; folder.getChildFile (speaker + ".emb").loadFileAsData (mb);
            std::vector<float> e (mb.getSize() / sizeof (float));
            if (! e.empty()) memcpy (e.data(), mb.getData(), e.size() * sizeof (float));
            return e;
        }

        std::vector<std::string> phonemesFor (const juce::String& word, bool& guessed, juce::String& corrected) const
        {
            guessed = false; corrected.clear();
            const auto key = word.toLowerCase().toStdString();
            if (auto it = dict.find (key); it != dict.end()) return it->second;
            for (auto suf : { "'s", "s", "es", "ed", "ing" })          // simple inflections of a known word
            {
                const std::string s (suf);
                if (key.size() > s.size() + 1 && key.compare (key.size() - s.size(), s.size(), s) == 0)
                    if (auto it = dict.find (key.substr (0, key.size() - s.size())); it != dict.end())
                    {
                        auto v = it->second;
                        if (s == "ing") { v.push_back ("ih"); v.push_back ("ng"); }
                        else if (s == "ed") v.push_back ("d");
                        else if (s == "es") { v.push_back ("ih"); v.push_back ("z"); }
                        else v.push_back ("z");
                        return v;
                    }
            }
            // a typo of a known word (one letter wrong, missing, extra, or two swapped: "wtihin" -> "within")
            if (key.size() >= 4)
            {
                auto close = [] (const std::string& a, const std::string& b)
                {
                    const size_t n = a.size(), m = b.size();
                    if (n > m + 1 || m > n + 1) return false;
                    std::vector<std::vector<int>> d (n + 1, std::vector<int> (m + 1));
                    for (size_t i = 0; i <= n; ++i) d[i][0] = (int) i;
                    for (size_t j = 0; j <= m; ++j) d[0][j] = (int) j;
                    for (size_t i = 1; i <= n; ++i)
                        for (size_t j = 1; j <= m; ++j)
                        {
                            d[i][j] = std::min ({ d[i - 1][j] + 1, d[i][j - 1] + 1, d[i - 1][j - 1] + (a[i - 1] != b[j - 1]) });
                            if (i > 1 && j > 1 && a[i - 1] == b[j - 2] && a[i - 2] == b[j - 1]) d[i][j] = std::min (d[i][j], d[i - 2][j - 2] + 1);
                        }
                    return d[n][m] <= 1;
                };
                for (auto& [g, ph] : dict)
                    if (! g.empty() && g[0] == key[0] && close (key, g)) { corrected = juce::String (g); return ph; }
            }
            guessed = true;
            std::vector<std::string> v;
            for (auto& p : guessPhonemes (key)) if (idAc.count (p) && idDur.count (p)) v.push_back (p);
            return v;
        }
    };

    //==========================================================================
    // voice registry: ~/Library/Application Support/VocalScribe/Voices/<voicebank>/dsconfig.yaml
    //==========================================================================
    // 4.0 voices. SINGERS: the neural singer's own trained styles, as sung. CHARACTERS: the singer in a register of
    // its own, then turned into someone else (VoiceFX: formant, breath, whisper, robot, vocoder, layers...).
    struct VoiceRef
    {
        juce::String display; juce::File dir; juce::String speaker;
        juce::String style, blurb;  // the trained style it sings with; one line for the window
        bool character = false;     // false: a plain singer
        juce::String section;       // "FEMALE SINGERS", "MALE SINGERS", "CHARACTERS"
        juce::String bank;          // the voicebank folder it sings with
        float gender = 0.0f;        // -1 deeper .. +1 lighter (the acoustic model's formant control)
        double speechHz = 175.0;    // register: melodies are folded so their middle sits near 1.7x this
        float expr = 1.0f;          // how much the singer moves the pitch (scales the pitch model's expressiveness)
        float wobbleHz = 0.0f, wobbleSemis = 0.0f;
        bool robot = false;
        VoiceFX::Fx fx;
    };

    struct VoiceDef { juce::String name, style, blurb; bool character; double hz; float gender; VoiceFX::Fx fx; juce::String bank; };
    inline const std::vector<VoiceDef>& voiceDefs()
    {
        static const std::vector<VoiceDef> v = []
        {
            std::vector<VoiceDef> d;
            juce::String bank = "TIGER";
            auto add = [&d, &bank] (const char* n, const char* st, const char* b, bool ch, double hz, float g, std::function<void (VoiceFX::Fx&)> f = {})
            { VoiceDef x { n, st, b, ch, hz, g, {}, bank }; if (f) f (x.fx); d.push_back (x); };
            // female singers: Lotte V's Hanami (soprano) and LEONA, each in her own vocal modes. Listed first: where one of
            // these is installed, a character of the same name below sings with her instead of with TIGER.
            bank = "Hanami";
            add ("Hanami",           "Root",      "bright pop soprano",               false, 270, 0.0f);
            add ("Hanami Fragrance", "Fragrance", "lighter, brighter soprano",        false, 270, 0.0f);
            add ("Hanami Nectar",    "Nectar",    "warmer, fuller soprano",           false, 270, 0.0f);
            bank = "LEONA";
            add ("Leona",            "Core",      "clear, strong female lead",        false, 255, 0.0f);
            add ("Leona Catnip",     "CatNip",    "bright, edgy female voice",        false, 255, 0.0f);
            add ("Leona Catnap",     "CatNap",    "light, airy female voice",         false, 255, 0.0f);
            bank = "Hanami";
            add ("Diva",         "Root",      "big double-tracked female lead",  true, 280, 0.0f, [] (auto& f) { f.layers = 1; });
            add ("Angel",        "Fragrance", "airy, doubled, heavenly",         true, 290, 0.0f, [] (auto& f) { f.breath = 0.35f; f.layers = 1; });
            add ("Kid",          "Root",      "a child singing",                 true, 300, 0.0f, [] (auto& f) { f.formant = 1.15f; });
            add ("Girl Choir",   "Nectar",    "four female voices in unison",    true, 270, 0.0f, [] (auto& f) { f.layers = 3; f.breath = 0.15f; });
            add ("Whisper Girl", "Fragrance", "a whispered female voice",        true, 270, 0.0f, [] (auto& f) { f.whisper = true; });
            add ("Hyperpop",     "Root",      "pitched-up, hard-tuned pop",      true, 300, 0.0f, [] (auto& f) { f.hardTune = true; f.formant = 1.12f; });
            add ("Fairy",        "Fragrance", "tiny, sparkling, otherworldly",   true, 300, 0.0f, [] (auto& f) { f.formant = 1.22f; f.breath = 0.3f; f.octaveUp = 0.3f; });
            bank = "LEONA";
            add ("Alto",         "Core",      "warm, low female voice",          true, 170, 0.0f, [] (auto& f) { f.formant = 0.95f; });
            add ("Pop Tune",     "Core",      "snapped-to-the-note female pop",  true, 255, 0.0f, [] (auto& f) { f.hardTune = true; });
            add ("Fem Vocoder",  "CatNip",    "synth played by a female voice",  true, 255, 0.0f, [] (auto& f) { f.vocoder = 1; });
            bank = "TIGER";
            // singers: the voicebank's own styles (pitch models: Fresh/Vinyl/Royal standard, Disco/Mystic soft, Electric/Glam power)
            add ("Fresh",    "fresh",    "clean, natural pop lead", false, 165, -0.10f);
            add ("Disco",    "disco",    "soft, smooth delivery",   false, 165, -0.10f);
            add ("Electric", "electric", "powerful, driving lead",  false, 165, -0.10f);
            add ("Vinyl",    "vinyl",    "warm, classic tone",      false, 160, -0.10f);
            add ("Mystic",   "mystic",   "soft and airy",           false, 165, -0.10f);
            add ("Glam",     "glam",     "big, bright and bold",    false, 170, -0.10f);
            add ("Royal",    "royal",    "light falsetto",          false, 195, -0.10f);
            // characters
            add ("Diva",      "royal",    "high, bright female lead",     true, 245,  0.05f, [] (auto& f) { f.formant = 1.22f; });
            add ("Angel",     "mystic",   "airy, doubled, heavenly",      true, 250,  0.05f, [] (auto& f) { f.formant = 1.20f; f.breath = 0.35f; f.layers = 1; });
            add ("Kid",       "fresh",    "a child singing",              true, 270,  0.10f, [] (auto& f) { f.formant = 1.38f; });
            add ("Chipmunk",  "disco",    "tiny, squeaky cartoon",        true, 250,  0.10f, [] (auto& f) { f.formant = 1.45f; f.pitchSemis = 12.0f; });
            add ("Baritone",  "vinyl",    "deep, rich male",              true, 128, -0.20f, [] (auto& f) { f.formant = 0.88f; });
            add ("Giant",     "electric", "huge, booming",                true,  85, -0.25f, [] (auto& f) { f.formant = 0.76f; });
            add ("Monster",   "glam",     "growling beast",               true,  80, -0.30f, [] (auto& f) { f.formant = 0.66f; f.breath = 0.3f; f.layers = 1; f.drive = 1.8f; });
            add ("Whisper",   "mystic",   "whispered, no voice",          true, 170, -0.10f, [] (auto& f) { f.whisper = true; });
            add ("Breathy",   "fresh",    "soft and full of air",         true, 175, -0.10f, [] (auto& f) { f.breath = 0.8f; f.formant = 1.04f; });
            add ("Robot",     "electric", "dead-flat machine voice",      true, 150, -0.10f, [] (auto& f) { f.robot = true; f.formant = 0.97f; });
            add ("Hard Tune", "glam",     "snapped-to-the-note pop tune", true, 175, -0.10f, [] (auto& f) { f.hardTune = true; });
            add ("Vocoder",   "fresh",    "synth played by the voice",    true, 165, -0.10f, [] (auto& f) { f.vocoder = 1; });
            add ("Talk Box",  "disco",    "funky square-wave talk box",   true, 165, -0.10f, [] (auto& f) { f.vocoder = 2; });
            add ("Choir",     "royal",    "four voices in unison",        true, 200, -0.05f, [] (auto& f) { f.layers = 3; f.breath = 0.15f; });
            add ("Double",    "fresh",    "double-tracked lead",          true, 165, -0.10f, [] (auto& f) { f.layers = 1; });
            add ("Octaver",   "electric", "lead with an octave below",    true, 160, -0.10f, [] (auto& f) { f.octaveDown = 0.7f; });
            add ("Alien",     "mystic",   "warbling, otherworldly",       true, 220,  0.00f, [] (auto& f) { f.formant = 1.25f; f.warbleHz = 9.0f; f.warbleSemis = 0.6f; f.octaveUp = 0.35f; });
            add ("Radio",     "vinyl",    "old AM-radio singer",          true, 165, -0.10f, [] (auto& f) { f.radio = true; });
            add ("Ghost",     "mystic",   "a whispering choir",           true, 190, -0.05f, [] (auto& f) { f.whisper = true; f.layers = 2; f.formant = 1.10f; });
            return d;
        }();
        return v;
    }

    // the 3.x voice characters (and 4.0 test names), so a session saved with one opens with the nearest 4.0 voice
    inline const std::map<juce::String, juce::String>& legacyVoices()
    {
        static const std::map<juce::String, juce::String> m {
            { "Reed", "Fresh" }, { "Samantha", "Diva" }, { "Aman", "Electric" }, { "Albert", "Royal" }, { "Bad News", "Monster" },
            { "Bahh", "Alien" }, { "Bells", "Alien" }, { "Boing", "Alien" }, { "Bubbles", "Chipmunk" }, { "Cellos", "Choir" },
            { "Daniel", "Baritone" }, { "Eddy", "Electric" }, { "Flo", "Diva" }, { "Fred", "Robot" }, { "Good News", "Choir" },
            { "Grandma", "Breathy" }, { "Grandpa", "Baritone" }, { "Jester", "Chipmunk" }, { "Junior", "Kid" }, { "Karen", "Diva" },
            { "Kathy", "Angel" }, { "Moira", "Angel" }, { "Organ", "Talk Box" }, { "Ralph", "Giant" }, { "Rishi", "Mystic" },
            { "Rocko", "Vinyl" }, { "Sandy", "Diva" }, { "Shelley", "Angel" }, { "Superstar", "Hard Tune" }, { "Tara", "Diva" },
            { "Tessa", "Diva" }, { "Trinoids", "Vocoder" }, { "Whisper", "Whisper" }, { "Wobble", "Alien" }, { "Zarvox", "Robot" },
        };
        return m;
    }

    inline juce::File voicesFolder() { return Runtime::supportFolder().getChildFile ("Voices"); }

    // the menu shows the singer's style only ("Fresh", "Glam"), not the voicebank's name
    inline juce::String prettySpeaker (const juce::String& bankName, juce::String spk)
    {
        if (spk.startsWithIgnoreCase (bankName + "_")) spk = spk.substring (bankName.length() + 1);
        juce::StringArray w = juce::StringArray::fromTokens (spk.replaceCharacter ('_', ' '), " ", "");
        for (auto& x : w) x = x.substring (0, 1).toUpperCase() + x.substring (1);
        return w.joinIntoString (" ");
    }

    inline std::mutex& bankMutex() { static std::mutex m; return m; }
    inline std::map<juce::String, std::shared_ptr<Voicebank>>& banks() { static std::map<juce::String, std::shared_ptr<Voicebank>> b; return b; }   // models stay loaded for the session

    inline std::shared_ptr<Voicebank> bankFor (const juce::File& dir, juce::String& err)
    {
        std::lock_guard<std::mutex> lk (bankMutex());
        auto& b = banks()[dir.getFullPathName()];
        if (b) return b;
        auto vb = std::make_shared<Voicebank>();
        if (! vb->open (dir, err)) { banks().erase (dir.getFullPathName()); return {}; }
        b = vb;
        return vb;
    }

    inline void releaseAllModels()
    {
        std::lock_guard<std::mutex> lk (bankMutex());
        for (auto& [path, vb] : banks())
            if (vb) { vb->sAc.reset(); vb->sVoc.reset(); vb->sLingDur.reset(); vb->sDur.reset(); vb->sLingPitch.reset(); vb->sPitch.reset(); }
    }

    inline std::vector<VoiceRef> listVoices()
    {
        std::vector<VoiceRef> out;
        std::set<juce::String> names;
        std::vector<std::pair<juce::File, std::shared_ptr<Voicebank>>> found;
        for (auto& d : voicesFolder().findChildFiles (juce::File::findDirectories, false))
        {
            if (d.getFileName().startsWithChar ('.') || ! d.getChildFile ("dsconfig.yaml").existsAsFile()) continue;
            juce::String err; auto vb = bankFor (d, err);
            if (vb && ! vb->speakers.isEmpty()) found.push_back ({ d, vb });
        }
        auto speakerFor = [] (const Voicebank& vb, const juce::String& style)
        {
            for (auto& s : vb.speakers)
                if (s.equalsIgnoreCase (style) || s.endsWithIgnoreCase ("_" + style) || prettySpeaker (vb.name, s).equalsIgnoreCase (style)) return s;
            return juce::String();
        };
        std::set<juce::String> covered;
        for (auto& def : voiceDefs())
        {
            if (names.count (def.name)) continue;   // a female-voiced character wins over the TIGER one of the same name
            for (auto& [d, vb] : found)
            {
                if (! d.getFileName().equalsIgnoreCase (def.bank)) continue;
                const auto spk = speakerFor (*vb, def.style);
                if (spk.isEmpty()) continue;
                VoiceRef v; v.display = def.name; v.dir = d; v.speaker = spk; v.bank = d.getFileName();
                v.style = def.bank == "TIGER" ? prettySpeaker (vb->name, spk) : def.name.upToFirstOccurrenceOf (" ", false, false);
                if (def.character) v.style = def.bank == "TIGER" ? prettySpeaker (vb->name, spk) : juce::String (def.bank == "LEONA" ? "Leona" : "Hanami");
                v.blurb = def.blurb; v.character = def.character;
                v.section = def.character ? "CHARACTERS" : def.bank == "TIGER" ? "MALE SINGERS" : "FEMALE SINGERS";
                v.gender = def.gender; v.speechHz = def.hz; v.fx = def.fx;
                out.push_back (v); names.insert (def.name); covered.insert (d.getFullPathName());
                break;
            }
        }
        for (auto& [d, vb] : found)   // any other voicebank: one voice per speaker
            if (! covered.count (d.getFullPathName()))
                for (auto& s : vb->speakers)
                {
                    VoiceRef v; v.display = vb->name + " " + prettySpeaker (vb->name, s); v.dir = d; v.speaker = s; v.bank = d.getFileName();
                    v.style = vb->name; v.section = "MORE SINGERS"; v.gender = 0.0f; v.speechHz = 200;
                    out.push_back (v);
                }
        // the list reads female singers, male singers, characters
        auto rank = [] (const VoiceRef& v) { return v.section == "FEMALE SINGERS" ? 0 : v.section == "MALE SINGERS" ? 1 : v.section == "MORE SINGERS" ? 2 : 3; };
        std::stable_sort (out.begin(), out.end(), [&] (const VoiceRef& a, const VoiceRef& b) { return rank (a) < rank (b); });
        return out;
    }

    // a preset's voice when its own isn't installed (the female voices are a separate download)
    inline juce::String fallbackVoice (const juce::String& v)
    {
        static const std::map<juce::String, juce::String> m {
            { "Hanami", "Royal" }, { "Hanami Fragrance", "Royal" }, { "Hanami Nectar", "Royal" }, { "Leona", "Royal" },
            { "Leona Catnip", "Royal" }, { "Leona Catnap", "Mystic" }, { "Girl Choir", "Choir" }, { "Whisper Girl", "Whisper" },
            { "Hyperpop", "Hard Tune" }, { "Fairy", "Alien" }, { "Alto", "Mystic" }, { "Pop Tune", "Hard Tune" }, { "Fem Vocoder", "Vocoder" } };
        auto it = m.find (v);
        return it != m.end() ? it->second : juce::String ("Fresh");
    }

    // The 4.0 name for a saved voice: a 4.0 voice as it is, a 3.x character ("Rocko", "Rocko (English (US))") as its
    // nearest 4.0 voice, anything else empty.
    inline juce::String currentName (const juce::String& saved)
    {
        const auto all = listVoices();
        auto has = [&all] (const juce::String& n) { for (auto& v : all) if (v.display == n) return true; return false; };
        if (has (saved)) return saved;
        auto base = saved.upToFirstOccurrenceOf (" (", false, false).trim();
        if (auto it = legacyVoices().find (base); it != legacyVoices().end()) base = it->second;
        base = base.upToFirstOccurrenceOf (" Low", false, false).upToFirstOccurrenceOf (" High", false, false);
        return has (base) ? base : juce::String();
    }

    inline bool findVoice (const juce::String& display, VoiceRef& out)
    {
        const auto name = currentName (display);
        for (auto& v : listVoices()) if (v.display == name) { out = v; return true; }
        return false;
    }

    // what the singer will sing, as a phonetic line: vowels in capitals, words apart ("w IY  AA r  dh AH")
    inline juce::String phoneticLine (const juce::String& lyrics, int maxWords = 40)
    {
        std::shared_ptr<Voicebank> vb;
        auto dirs = voicesFolder().findChildFiles (juce::File::findDirectories, false);
        std::stable_sort (dirs.begin(), dirs.end(), [] (const juce::File& a, const juce::File& b) { return a.getFileName() == "TIGER" && b.getFileName() != "TIGER"; });
        for (auto& d : dirs)
            if (d.getChildFile ("dsconfig.yaml").existsAsFile()) { juce::String err; if ((vb = bankFor (d, err))) break; }
        if (! vb) return {};
        juce::StringArray out;
        auto words = juce::StringArray::fromTokens (lyrics, " \t\r\n,.;:!?\"()", "");
        words.removeEmptyStrings();
        for (int w = 0; w < juce::jmin (maxWords, words.size()); ++w)
        {
            bool g = false; juce::String corr;
            juce::StringArray ph;
            for (auto& x : vb->phonemesFor (words[w], g, corr))
            {
                if (vb->vowels.count (x)) { ph.add (juce::String (x).toUpperCase()); continue; }
                juce::String c (x);
                if (c == "cl") continue;                                              // the closure before a stop: silent
                else if (c == "dx") c = "d";                                          // the flap in "water"
                if (ph.isEmpty() || ph[ph.size() - 1] != c) ph.add (c);
            }
            if (! ph.isEmpty()) out.add (ph.joinIntoString ("") + (g ? "?" : ""));
        }
        return out.joinIntoString ("  ");
    }
    inline bool isNeuralVoice (const juce::String& display) { VoiceRef v; return findVoice (display, v); }

    // true when this Mac can sing with neural voices (runtime loads and at least one voice is installed)
    inline bool available() { return ! listVoices().empty() && Runtime::get().ok; }

    //==========================================================================
    // sing
    //==========================================================================
    struct Result
    {
        juce::AudioBuffer<float> audio;   // mono, `sampleRate`
        double sampleRate = 44100.0;
        double startSec = 0.0;            // host time of sample 0
        std::vector<Singing::Note> score; // seconds from sample 0
        juce::StringArray words;
        juce::String info, error;
    };

    namespace detail
    {
        inline Ort::Value tensor (std::vector<int64_t>& v, std::vector<int64_t> shape)
        {
            static auto mi = Ort::MemoryInfo::CreateCpu (OrtArenaAllocator, OrtMemTypeDefault);
            return Ort::Value::CreateTensor<int64_t> (mi, v.data(), v.size(), shape.data(), shape.size());
        }
        inline Ort::Value tensor (std::vector<float>& v, std::vector<int64_t> shape)
        {
            static auto mi = Ort::MemoryInfo::CreateCpu (OrtArenaAllocator, OrtMemTypeDefault);
            return Ort::Value::CreateTensor<float> (mi, v.data(), v.size(), shape.data(), shape.size());
        }
        inline Ort::Value tensorBool (std::vector<char>& v, std::vector<int64_t> shape)
        {
            static auto mi = Ort::MemoryInfo::CreateCpu (OrtArenaAllocator, OrtMemTypeDefault);
            return Ort::Value::CreateTensor (mi, v.data(), v.size(), shape.data(), shape.size(), ONNX_TENSOR_ELEMENT_DATA_TYPE_BOOL);
        }
        // runs a session with the inputs it declares (extra ones are ignored, as OpenUtau does)
        inline Ort::RunOptions*& currentRunOptions() { thread_local Ort::RunOptions* ro = nullptr; return ro; }
        inline std::vector<Ort::Value> run (Ort::Session& s, std::map<std::string, Ort::Value>& in)
        {
            Ort::AllocatorWithDefaultOptions a;
            std::vector<std::string> names; std::vector<const char*> inN; std::vector<Ort::Value> inV;
            for (size_t i = 0; i < s.GetInputCount(); ++i) names.push_back (s.GetInputNameAllocated (i, a).get());
            for (auto& nm : names)
            {
                auto it = in.find (nm);
                if (it == in.end()) throw std::runtime_error ("model input missing: " + nm);
                inN.push_back (nm.c_str()); inV.push_back (std::move (it->second)); in.erase (it);
            }
            std::vector<std::string> on; std::vector<const char*> outN;
            for (size_t i = 0; i < s.GetOutputCount(); ++i) on.push_back (s.GetOutputNameAllocated (i, a).get());
            for (auto& nm : on) outN.push_back (nm.c_str());
            Ort::RunOptions none { nullptr };
            auto* ro = currentRunOptions();
            return s.Run (ro != nullptr ? *ro : none, inN.data(), inV.data(), inV.size(), outN.data(), outN.size());
        }
        inline std::vector<float> tile (const std::vector<float>& e, int n)
        {
            std::vector<float> o ((size_t) n * e.size());
            for (int i = 0; i < n; ++i) std::copy (e.begin(), e.end(), o.begin() + (long) i * (long) e.size());
            return o;
        }
        inline double midiOf (double hz) { return 69.0 + 12.0 * std::log2 (std::max (20.0, hz) / 440.0); }
    }

    // notes: the melody (host seconds, Hz), already folded/snapped. words: the lyric's words.
    // shouldExit: polled between model runs.
    inline Result sing (const VoiceRef& voice, const juce::StringArray& words, std::vector<Singing::Note> notes,
                        const Singing::Params& p, std::function<bool()> shouldExit, std::function<void (const juce::String&)> status)
    {
        using namespace detail;
        Result r;
        juce::String err;
        auto vb = bankFor (voice.dir, err);
        if (! vb) { r.error = err; return r; }
        std::lock_guard<std::mutex> lk (vb->runLock);
        status ("Creating the vocal: loading the " + vb->name + " voice...");
        if (! vb->ensureSessions (err)) { r.error = err; return r; }
        if (shouldExit()) return r;

        // ---- 1. lyric -> phonemes; syllable = vowel (+ the consonants after it)
        struct Ph { std::string p; int word; };
        std::vector<Ph> seq; juce::StringArray guessed, fixedTypos;
        for (int w = 0; w < words.size(); ++w)
        {
            bool g = false; juce::String corr;
            auto v = vb->phonemesFor (words[w], g, corr);
            if (v.empty()) continue;
            if (g) guessed.add (words[w]);
            if (corr.isNotEmpty()) fixedTypos.add (words[w] + " -> " + corr);
            r.words.add (words[w]);
            for (auto& x : v) seq.push_back ({ x, r.words.size() - 1 });
        }
        std::vector<int> vIdx;
        for (int i = 0; i < (int) seq.size(); ++i) if (vb->vowels.count (seq[(size_t) i].p)) vIdx.push_back (i);
        const int S = (int) vIdx.size();
        if (S == 0) { r.error = "No singable words in the lyrics."; return r; }
        if (notes.empty()) { r.error = "No notes found in the melody."; return r; }

        // ---- 2. notes for the syllables
        int splits = 0;
        while ((int) notes.size() < S && splits < 96)
        {
            int k = 0; for (int i = 1; i < (int) notes.size(); ++i) if (notes[(size_t) i].end - notes[(size_t) i].start > notes[(size_t) k].end - notes[(size_t) k].start) k = i;
            const auto nt = notes[(size_t) k]; const double mid = 0.5 * (nt.start + nt.end);
            notes[(size_t) k].end = mid; notes.insert (notes.begin() + k + 1, Singing::Note { mid, nt.end, nt.f0 }); ++splits;
        }
        std::vector<std::vector<int>> groups;   // syllable -> note indexes
        if (p.spread)
        {
            for (int i = 0; i < (int) notes.size(); ++i) groups.push_back ({ i });
            auto dur = [&] (const std::vector<int>& g) { double d = 0; for (int i : g) d += notes[(size_t) i].end - notes[(size_t) i].start; return d; };
            while ((int) groups.size() > S)
            {
                int k = 0; double best = 1e9;
                for (int i = 0; i + 1 < (int) groups.size(); ++i)
                    if (notes[(size_t) groups[(size_t) i + 1].front()].start - notes[(size_t) groups[(size_t) i].back()].end < 0.15)   // never across a rest
                    { const double d = dur (groups[(size_t) i]) + dur (groups[(size_t) i + 1]); if (d < best) { best = d; k = i; } }
                if (best > 1e8) break;
                groups[(size_t) k].insert (groups[(size_t) k].end(), groups[(size_t) k + 1].begin(), groups[(size_t) k + 1].end());
                groups.erase (groups.begin() + k + 1);
            }
            while ((int) groups.size() > S) groups.pop_back();
        }
        else
        {
            for (int k = 0; k < S; ++k) groups.push_back ({ k });
            // the last word is held over the notes that follow it without a break (up to 3 notes, 2 s)
            for (int i = S; i < (int) notes.size() && (int) groups.back().size() < 4; ++i)
            {
                if (notes[(size_t) i].start - notes[(size_t) i - 1].end > 0.15) break;
                if (notes[(size_t) i].end - notes[(size_t) groups.back().front()].start > 2.5) break;
                groups.back().push_back (i);
            }
        }
        const int G = (int) groups.size();

        // ---- 3. the timeline: lead-in rest, syllables (legato unless the melody rests), rests, tail
        const double fps = vb->sampleRate / (double) vb->hop;
        const double lead = 0.5, tail = 0.4;
        const double t0 = notes[(size_t) groups[0].front()].start - lead;
        auto fr = [&] (double t) { return (int) std::lround ((t - t0) * fps); };
        struct Item { bool rest; int syl; double a, b; };
        std::vector<Item> items;
        items.push_back ({ true, -1, t0, notes[(size_t) groups[0].front()].start });
        for (int k = 0; k < G; ++k)
        {
            const double a = notes[(size_t) groups[(size_t) k].front()].start;
            double b = notes[(size_t) groups[(size_t) k].back()].end;
            if (k + 1 < G)
            {
                const double nx = notes[(size_t) groups[(size_t) k + 1].front()].start;
                if (nx - b < 0.15) b = nx;
                items.push_back ({ false, k, a, b });
                if (nx > b) items.push_back ({ true, -1, b, nx });
            }
            else { items.push_back ({ false, k, a, b }); items.push_back ({ true, -1, b, b + tail }); }
        }

        // phonemes per item: syllable k = its vowel + following consonants of the SAME word; the next word's onset
        // consonants go to the item before that word's vowel (the previous syllable, or the rest in between)
        std::vector<std::vector<Ph>> ph (items.size());
        auto itemOfSyl = [&] (int k) { for (int i = 0; i < (int) items.size(); ++i) if (! items[(size_t) i].rest && items[(size_t) i].syl == k) return i; return -1; };
        ph[0].push_back ({ "SP", -1 });
        for (int i = 0; i < vIdx[0]; ++i) ph[0].push_back (seq[(size_t) i]);
        for (int k = 0; k < S && k < G; ++k)
        {
            const int it = itemOfSyl (k);
            const int vi = vIdx[(size_t) k], end = k + 1 < S ? vIdx[(size_t) k + 1] : (int) seq.size();
            ph[(size_t) it].push_back (seq[(size_t) vi]);
            const bool restAfter = it + 1 < (int) items.size() && items[(size_t) it + 1].rest;
            for (int i = vi + 1; i < end; ++i)
            {
                const bool sameWord = seq[(size_t) i].word == seq[(size_t) vi].word;
                ph[(size_t) ((restAfter && ! sameWord) ? it + 1 : it)].push_back (seq[(size_t) i]);
            }
        }
        for (size_t i = 0; i < items.size(); ++i) if (items[i].rest && (ph[i].empty() || ph[i].front().p != "SP")) ph[i].insert (ph[i].begin(), { "SP", -1 });

        std::vector<int64_t> wordDur; int Nf = 0;
        for (auto& it : items) { const int d = juce::jmax (1, fr (it.b) - fr (it.a)); wordDur.push_back (d); Nf += d; }
        std::vector<int64_t> tokDur, tokPitch, tokAc, wordDiv, phMidi;
        for (size_t i = 0; i < items.size(); ++i)
        {
            const auto& it = items[i];
            int noteIdx = it.rest ? -1 : groups[(size_t) it.syl].front();
            if (it.rest) for (size_t j = i + 1; j < items.size(); ++j) if (! items[j].rest) { noteIdx = groups[(size_t) items[j].syl].front(); break; }
            if (noteIdx < 0) noteIdx = groups.back().back();
            const int64_t m = (int64_t) std::lround (midiOf (notes[(size_t) noteIdx].f0));
            for (auto& x : ph[i])
            {
                if (! vb->idDur.count (x.p) || ! vb->idAc.count (x.p)) continue;
                tokDur.push_back (vb->idDur.at (x.p)); tokAc.push_back (vb->idAc.at (x.p));
                tokPitch.push_back (vb->idPitch.count (x.p) ? vb->idPitch.at (x.p) : vb->idPitch["SP"]);
                phMidi.push_back (m);
            }
            wordDiv.push_back (0);
            for (auto& x : ph[i]) if (vb->idDur.count (x.p) && vb->idAc.count (x.p)) ++wordDiv.back();
        }
        // a word whose phonemes were all unknown: drop it from the timeline by merging its frames forward
        for (size_t i = 0; i + 1 < wordDiv.size(); ++i) if (wordDiv[i] == 0) { wordDur[i + 1] += wordDur[i]; wordDur[i] = 0; }
        {
            std::vector<int64_t> wd2, wv2;
            for (size_t i = 0; i < wordDiv.size(); ++i) if (wordDiv[i] > 0) { wd2.push_back (wordDur[i]); wv2.push_back (wordDiv[i]); }
            wordDur = wd2; wordDiv = wv2;
        }
        const int64_t T = (int64_t) tokDur.size(), W = (int64_t) wordDiv.size();
        if (T == 0) { r.error = "No singable words in the lyrics."; return r; }

        // cancel: a model run takes seconds and cannot be left half-way by the thread, so a watcher asks ONNX Runtime
        // to stop it when the host deletes the plugin mid-render
        Ort::RunOptions runOpts;
        currentRunOptions() = &runOpts;
        std::atomic<bool> done { false };
        std::thread watcher ([&] { while (! done.load()) { if (shouldExit()) { runOpts.SetTerminate(); return; } std::this_thread::sleep_for (std::chrono::milliseconds (20)); } });
        struct Join { std::atomic<bool>& d; std::thread& t; ~Join() { d.store (true); if (t.joinable()) t.join(); currentRunOptions() = nullptr; } } join { done, watcher };

        std::vector<float> sungF0;   // the pitch curve as sung, for the character step
        try
        {
            // ---- 4. phoneme timing
            status ("Creating the vocal: timing the words...");
            std::vector<int64_t> phDur ((size_t) T, 1);
            {
                std::map<std::string, Ort::Value> in;
                in.emplace ("tokens", tensor (tokDur, { 1, T }));
                in.emplace ("word_div", tensor (wordDiv, { 1, W }));
                in.emplace ("word_dur", tensor (wordDur, { 1, W }));
                auto enc = run (*vb->sLingDur, in);
                auto spk = tile (vb->embed (1, voice.speaker), (int) T);
                std::map<std::string, Ort::Value> in2;
                in2.emplace ("encoder_out", std::move (enc[0]));
                in2.emplace ("x_masks", std::move (enc[1]));
                in2.emplace ("ph_midi", tensor (phMidi, { 1, T }));
                in2.emplace ("spk_embed", tensor (spk, { 1, T, (int64_t) (spk.size() / (size_t) T) }));
                auto out = run (*vb->sDur, in2);
                const float* pd = out[0].GetTensorData<float>();
                // fit each word's predicted phoneme lengths to the word's frames (integer, no drift)
                int64_t i0 = 0;
                for (int64_t w = 0; w < W; ++w)
                {
                    const int64_t n = wordDiv[(size_t) w], wd = wordDur[(size_t) w];
                    double sum = 0; for (int64_t j = 0; j < n; ++j) sum += std::max (1e-3f, pd[i0 + j]);
                    double acc = 0; int64_t prev = 0;
                    for (int64_t j = 0; j < n; ++j)
                    {
                        acc += std::max (1e-3f, pd[i0 + j]);
                        int64_t c = j + 1 == n ? wd : (int64_t) std::lround (acc / sum * (double) wd);
                        c = juce::jlimit (prev + 1, wd - (n - j - 1), c);
                        phDur[(size_t) (i0 + j)] = c - prev; prev = c;
                    }
                    i0 += n;
                }
            }
            int64_t N = 0; for (auto d : phDur) N += d;
            if (shouldExit()) return r;

            // ---- 5. pitch: the notes on the frame grid, then the singer's own movement from the pitch model
            status ("Creating the vocal: shaping the melody...");
            std::vector<float> base ((size_t) N, 0.0f);
            std::vector<float> noteMidi; std::vector<char> noteRest; std::vector<int64_t> noteDur;
            {
                std::vector<std::pair<double, double>> segs; std::vector<float> segMidi; std::vector<char> segRest;
                for (auto& it : items)
                {
                    if (it.rest)
                    {
                        int nx = -1; for (auto& j : items) if (! j.rest && j.a >= it.b - 1e-6) { nx = groups[(size_t) j.syl].front(); break; }
                        if (nx < 0) nx = groups.back().back();
                        segs.push_back ({ it.a, it.b }); segMidi.push_back ((float) midiOf (notes[(size_t) nx].f0)); segRest.push_back (1);
                        continue;
                    }
                    const auto& g = groups[(size_t) it.syl];
                    for (size_t q = 0; q < g.size(); ++q)
                    {
                        const double a = q == 0 ? it.a : notes[(size_t) g[q]].start;
                        const double b = q + 1 < g.size() ? notes[(size_t) g[q + 1]].start : it.b;
                        segs.push_back ({ a, b }); segMidi.push_back ((float) midiOf (notes[(size_t) g[q]].f0)); segRest.push_back (0);
                    }
                }
                int64_t prev = 0;
                for (size_t i = 0; i < segs.size(); ++i)
                {
                    int64_t e = i + 1 == segs.size() ? N : juce::jlimit (prev + 1, N, (int64_t) fr (segs[i].second));
                    if (e <= prev) continue;
                    for (int64_t f = prev; f < e; ++f) base[(size_t) f] = segMidi[i];
                    noteMidi.push_back (segMidi[i]); noteRest.push_back (segRest[i]); noteDur.push_back (e - prev); prev = e;
                }
            }
            std::vector<float> midiCurve = base;
            if (vb->usePitchModel && ! voice.robot && ! std::getenv ("VS_NOPITCHMODEL"))
            {
                std::map<std::string, Ort::Value> in;
                in.emplace ("tokens", tensor (tokPitch, { 1, T }));
                in.emplace ("word_div", tensor (wordDiv, { 1, W }));
                in.emplace ("word_dur", tensor (wordDur, { 1, W }));
                in.emplace ("ph_dur", tensor (phDur, { 1, T }));
                Ort::AllocatorWithDefaultOptions a;
                std::map<std::string, Ort::Value> lin;   // the pitch linguistic model takes either word_* or ph_dur
                for (size_t i = 0; i < vb->sLingPitch->GetInputCount(); ++i)
                {
                    const std::string nm = vb->sLingPitch->GetInputNameAllocated (i, a).get();
                    if (auto it = in.find (nm); it != in.end()) { lin.emplace (nm, std::move (it->second)); in.erase (it); }
                }
                auto enc = run (*vb->sLingPitch, lin);
                const int64_t NN = (int64_t) noteMidi.size();
                std::vector<float> expr ((size_t) N, juce::jlimit (0.0f, 1.0f, (0.6f + 0.8f * p.humanize) * voice.expr));
                std::vector<char> retake ((size_t) N, 1);
                auto spk = tile (vb->embed (2, voice.speaker), (int) N);
                std::vector<int64_t> steps { 10 };
                std::map<std::string, Ort::Value> in2;
                in2.emplace ("encoder_out", std::move (enc[0]));
                in2.emplace ("ph_dur", tensor (phDur, { 1, T }));
                in2.emplace ("note_midi", tensor (noteMidi, { 1, NN }));
                in2.emplace ("note_rest", tensorBool (noteRest, { 1, NN }));
                in2.emplace ("note_dur", tensor (noteDur, { 1, NN }));
                in2.emplace ("pitch", tensor (base, { 1, N }));
                in2.emplace ("expr", tensor (expr, { 1, N }));
                in2.emplace ("retake", tensorBool (retake, { 1, N }));
                in2.emplace ("spk_embed", tensor (spk, { 1, N, (int64_t) (spk.size() / (size_t) N) }));
                in2.emplace ("steps", tensor (steps, {}));
                std::vector<int64_t> speedupP { 100 };   // older models: 1000 diffusion steps / 100 = 10 steps
                in2.emplace ("speedup", tensor (speedupP, {}));
                Ort::AllocatorWithDefaultOptions a2;
                std::map<std::string, Ort::Value> use;
                for (size_t i = 0; i < vb->sPitch->GetInputCount(); ++i)
                {
                    const std::string nm = vb->sPitch->GetInputNameAllocated (i, a2).get();
                    if (auto it = in2.find (nm); it != in2.end()) { use.emplace (nm, std::move (it->second)); in2.erase (it); }
                }
                auto out = run (*vb->sPitch, use);
                const float* pc = out[0].GetTensorData<float>();
                for (int64_t f = 0; f < N; ++f) midiCurve[(size_t) f] = pc[f];
            }
            // ---- the singing controls, applied to the singer's pitch curve note by note
            //   Vibrato Depth / Rate / Adaptive: the model's own vibrato is replaced by one you set (a one-period
            //   average removes the model's ~5.5 Hz wobble and keeps its scoops and drift); Legato Glide smooths the
            //   moves between notes; Leap Overshoot sails past the target on big leaps, then settles.
            std::vector<float> noteStart; noteStart.reserve (noteDur.size());
            {
                const double fps = 44100.0 / 512.0;
                std::vector<int64_t> segA, segB; int64_t acc = 0;
                for (size_t i = 0; i < noteDur.size(); ++i) { segA.push_back (acc); acc += noteDur[i]; segB.push_back (juce::jmin (acc, N)); }
                if (! voice.robot)
                {
                    const int per = juce::jmax (3, (int) std::lround (fps / 5.5));
                    std::vector<float> dev ((size_t) N), smooth ((size_t) N);
                    for (int64_t f = 0; f < N; ++f) dev[(size_t) f] = midiCurve[(size_t) f] - base[(size_t) f];
                    for (int64_t f = 0; f < N; ++f)
                    {
                        double sum = 0; int cnt = 0;
                        for (int64_t k = f - per / 2; k <= f + per / 2; ++k) if (k >= 0 && k < N) { sum += dev[(size_t) k]; ++cnt; }
                        smooth[(size_t) f] = (float) (sum / juce::jmax (1, cnt));
                    }
                    constexpr float kDefVibDepth = 0.28f, kDefVibRate = 5.5f;   // the plugin's defaults
                    const float depth = juce::jlimit (0.0f, 2.0f, p.vibratoDepth), rate = juce::jlimit (2.0f, 9.0f, p.vibratoRate);
                    const double rateMix = juce::jlimit (0.0, 1.0, std::abs (rate - kDefVibRate) / 1.0);
                    juce::Random rnd (1234 + (int) (rate * 100));
                    for (size_t i = 0; i < noteDur.size(); ++i)
                    {
                        if (noteRest[i]) continue;
                        const double len = (segB[i] - segA[i]) / fps;
                        const double delay = juce::jmax (0.08, (double) p.vibratoDelay);
                        // adaptive: short notes get little or no vibrato, long notes the full amount
                        const double lenScale = p.adaptiveVib > 0.5f ? juce::jlimit (0.0, 1.0, (len - 0.25) / 0.6) : 1.0;
                        const double ph0 = rnd.nextDouble() * juce::MathConstants<double>::twoPi;
                        const double wob = 1.0 + 0.04 * p.humanize * (rnd.nextDouble() - 0.5);
                        for (int64_t f = segA[i]; f < segB[i]; ++f)
                        {
                            const double t = (f - segA[i]) / fps;
                            const double ease = juce::jlimit (0.0, 1.0, (t - delay) / 0.25) * juce::jlimit (0.0, 1.0, (len - t) / 0.06);
                            const double mix = juce::jlimit (0.0, 1.0, (t - 0.05) / 0.12);   // keep the model's onset scoop untouched
                            // at the default rate the singer's own vibrato is kept, scaled by the depth (defaults = untouched);
                            // move the rate and it crossfades to a vibrato at the rate you set
                            const double synth = ease * lenScale * depth * 0.7 * std::sin (ph0 + juce::MathConstants<double>::twoPi * rate * wob * t);
                            const double model = (dev[(size_t) f] - smooth[(size_t) f]) * (depth / kDefVibDepth);
                            const float own = smooth[(size_t) f] + (float) ((1.0 - rateMix) * model + rateMix * synth);
                            midiCurve[(size_t) f] = base[(size_t) f] + (float) ((1.0 - mix) * dev[(size_t) f] + mix * own);
                        }
                    }
                }
                // legato glide: smooth the curve across each note change over the glide time
                // robots step dead-straight from note to note: a 35 ms minimum glide stops the vocoder clicking on the jump
                const int g = juce::jlimit (voice.robot ? 3 : 0, 40, (int) std::lround ((p.legatoMs - 45.0f) / 1000.0 * fps));   // above the default 45 ms
                if (g >= 2)
                {
                    auto src = midiCurve;
                    for (size_t i = 1; i < noteDur.size(); ++i)
                    {
                        if (noteRest[i] || noteRest[i - 1]) continue;
                        for (int64_t f = segA[i] - g; f < segA[i] + g; ++f)
                        {
                            if (f < 0 || f >= N) continue;
                            double sum = 0; int cnt = 0;
                            for (int64_t k = f - g; k <= f + g; ++k) if (k >= 0 && k < N) { sum += src[(size_t) k]; ++cnt; }
                            midiCurve[(size_t) f] = (float) (sum / juce::jmax (1, cnt));
                        }
                    }
                }
                // leap overshoot: past the new note by up to ~22 cents on a big jump, settling within ~0.12 s
                if (p.overshoot > 0.001f)
                    for (size_t i = 1; i < noteDur.size(); ++i)
                    {
                        if (noteRest[i] || noteRest[i - 1]) continue;
                        const float leap = noteMidi[i] - noteMidi[i - 1];
                        if (std::abs (leap) <= 3.0f) continue;
                        const float amt = p.overshoot * juce::jmin (1.0f, std::abs (leap) / 7.0f) * 0.22f * (leap > 0 ? 1.0f : -1.0f);
                        for (int64_t f = segA[i]; f < juce::jmin (segB[i], segA[i] + (int64_t) (0.2 * fps)); ++f)
                        {
                            const double t = (f - segA[i]) / fps;
                            midiCurve[(size_t) f] += (float) (amt * std::sin (juce::MathConstants<double>::pi * juce::jmin (1.0, t / 0.12)) * std::exp (-t / 0.08));
                        }
                    }
                for (size_t i = 0; i < noteDur.size(); ++i) noteStart.push_back ((float) (segA[i] / fps));
            }
            if (voice.wobbleHz > 0.0f && voice.wobbleSemis > 0.0f)   // the character's own wobble, eased in over each note
            {
                const double fps = 44100.0 / 512.0;
                int64_t since = 0;
                for (int64_t f = 0; f < N; ++f)
                {
                    since = (f > 0 && std::abs (base[(size_t) f] - base[(size_t) f - 1]) > 0.01f) ? 0 : since + 1;
                    const float ease = (float) juce::jmin (1.0, since / (0.12 * fps));
                    midiCurve[(size_t) f] += ease * voice.wobbleSemis * (float) std::sin (2.0 * juce::MathConstants<double>::pi * voice.wobbleHz * (double) f / fps);
                }
            }
            std::vector<float> f0 ((size_t) N);
            for (int64_t f = 0; f < N; ++f) f0[(size_t) f] = (float) (440.0 * std::pow (2.0, (midiCurve[(size_t) f] - 69.0) / 12.0));
            sungF0 = f0;
            if (shouldExit()) return r;

            // ---- 6. the voice
            status ("Creating the vocal: singing...");
            std::vector<float> gender ((size_t) N, juce::jlimit (-1.0f, 1.0f, voice.gender + (1.0f - p.formantShift) / 0.3f));   // bigger tract = deeper
            if (p.vowelOpen > 0.001f && ! noteMidi.empty())   // Vowel Opening: the vowels open up (formants rise a little) as the pitch climbs
            {
                std::vector<float> mids; for (size_t i = 0; i < noteMidi.size(); ++i) if (! noteRest[i]) mids.push_back (noteMidi[i]);
                if (! mids.empty())
                {
                    std::nth_element (mids.begin(), mids.begin() + (long) mids.size() / 2, mids.end());
                    const float med = mids[mids.size() / 2];
                    for (int64_t f = 0; f < N; ++f)
                        gender[(size_t) f] = juce::jlimit (-1.0f, 1.0f, gender[(size_t) f]
                                             + p.vowelOpen * 0.25f * juce::jlimit (0.0f, 1.0f, (midiCurve[(size_t) f] - med) / 7.0f));
                }
            }
            std::vector<float> velocity ((size_t) N, 1.0f);
            auto spk = tile (vb->embed (0, voice.speaker), (int) N);
            std::vector<float> depth { juce::jmin (0.6f, vb->maxDepth) };
            std::vector<int64_t> steps { std::getenv ("VS_STEPS") ? (int64_t) atoi (std::getenv ("VS_STEPS")) : 20 };
            // older (non-reflow) models count depth in diffusion steps and take a speedup instead of steps
            std::vector<int64_t> speedup { 1000 / juce::jmax ((int64_t) 1, steps[0]) };
            std::vector<int64_t> depthSteps { (int64_t) std::lround (depth[0] * 1000.0f / (float) speedup[0]) * speedup[0] };
            std::map<std::string, Ort::Value> in;
            in.emplace ("tokens", tensor (tokAc, { 1, T }));
            in.emplace ("durations", tensor (phDur, { 1, T }));
            in.emplace ("f0", tensor (f0, { 1, N }));
            in.emplace ("gender", tensor (gender, { 1, N }));
            in.emplace ("velocity", tensor (velocity, { 1, N }));
            in.emplace ("spk_embed", tensor (spk, { 1, N, (int64_t) (spk.size() / (size_t) N) }));
            in.emplace ("steps", tensor (steps, {}));
            in.emplace ("speedup", tensor (speedup, {}));
            Ort::AllocatorWithDefaultOptions a;
            std::map<std::string, Ort::Value> use;
            for (size_t i = 0; i < vb->sAc->GetInputCount(); ++i)
            {
                const std::string nm = vb->sAc->GetInputNameAllocated (i, a).get();
                if (nm == "depth")
                {
                    auto ti = vb->sAc->GetInputTypeInfo (i);
                    const bool isInt = ti.GetTensorTypeAndShapeInfo().GetElementType() == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64;
                    use.emplace (nm, isInt ? tensor (depthSteps, {}) : tensor (depth, {}));
                    continue;
                }
                if (auto it = in.find (nm); it != in.end()) { use.emplace (nm, std::move (it->second)); in.erase (it); }
            }
            auto mel = run (*vb->sAc, use);
            if (shouldExit()) return r;
            if (std::abs (vb->melScale - 1.0f) > 1e-6f)   // natural-log mel into a log10 vocoder (or back)
            {
                float* m = mel[0].GetTensorMutableData<float>();
                const size_t cnt = mel[0].GetTensorTypeAndShapeInfo().GetElementCount();
                for (size_t i = 0; i < cnt; ++i) m[i] *= vb->melScale;
            }
            std::map<std::string, Ort::Value> vin;
            vin.emplace ("mel", std::move (mel[0]));
            vin.emplace ("f0", tensor (f0, { 1, N }));
            auto wav = run (*vb->sVoc, vin);
            const auto info = wav[0].GetTensorTypeAndShapeInfo();
            const size_t ns = info.GetElementCount();
            const float* w = wav[0].GetTensorData<float>();
            r.audio.setSize (1, (int) ns);
            for (size_t i = 0; i < ns; ++i) r.audio.setSample (0, (int) i, w[i]);
            if (std::abs (p.dynamics - 0.35f) > 0.001f)   // Dynamics (default 0.35 = the singer as is): more or less accent as each note starts, easing off through long notes
            {
                const double sr = vb->sampleRate;
                auto* d = r.audio.getWritePointer (0);
                for (size_t i = 0; i < noteDur.size() && i < noteStart.size(); ++i)
                {
                    if (noteRest[i]) continue;
                    const double a = noteStart[i], len = noteDur[i] * 512.0 / sr;
                    const int s0 = (int) (a * sr), s1 = juce::jmin ((int) ns, (int) ((a + len) * sr));
                    for (int k = juce::jmax (0, s0); k < s1; ++k)
                    {
                        const double t = (k - s0) / sr;
                        const double dd = p.dynamics - 0.35;
                        d[k] *= (float) juce::jmax (0.2, 1.0 + dd * 0.45 * std::exp (-t / 0.12) - dd * 0.25 * juce::jlimit (0.0, 1.0, (t - 0.25) / juce::jmax (0.3, len)));
                    }
                }
            }
            // level: normalise to the loud part of the singing, not to a rare click (a single spike used to set the
            // gain and left the voice quiet); anything above that is softly limited
            {
                std::vector<float> mag ((size_t) ns);
                for (size_t i = 0; i < ns; ++i) mag[i] = std::abs (r.audio.getSample (0, (int) i));
                const float pk = r.audio.getMagnitude (0, (int) ns);
                auto nth = mag.begin() + (long) (ns * 0.998);
                std::nth_element (mag.begin(), nth, mag.end());
                const float loud = juce::jmax (*nth, pk * 0.3f);
                if (pk > 1e-6f)
                {
                    if (pk <= loud * 1.4f) r.audio.applyGain (0.89f / pk);   // no stray spikes: as before
                    else
                    {
                        r.audio.applyGain (0.7f / loud);
                        auto* d = r.audio.getWritePointer (0);
                        for (size_t i = 0; i < ns; ++i)
                        {
                            const float a = std::abs (d[i]);
                            if (a > 0.7f) d[i] = std::copysign (0.7f + 0.19f * std::tanh ((a - 0.7f) / 0.19f), d[i]);
                        }
                    }
                }
            }
            r.sampleRate = vb->sampleRate;
            r.startSec = t0;
        }
        catch (const std::exception& e) { r.audio.setSize (0, 0); r.error = juce::String ("The neural singer failed: ") + e.what(); return r; }

        // score for DRAG MIDI: every note sung, the syllable's word on its first note
        for (int k = 0; k < G; ++k)
        {
            const int wordIdx = k < S ? seq[(size_t) vIdx[(size_t) k]].word : -1;
            int part = 0; for (int j = 0; j < k; ++j) if (seq[(size_t) vIdx[(size_t) j]].word == wordIdx) ++part;
            for (size_t q = 0; q < groups[(size_t) k].size(); ++q)
            {
                const auto& nt = notes[(size_t) groups[(size_t) k][q]];
                r.score.push_back ({ nt.start - t0, nt.end - t0, nt.f0, q == 0 ? wordIdx : -1, q == 0 ? part : 0 });
            }
        }
        if (voice.fx.active() && ! sungF0.empty())   // the character: the vocal turned into someone else
        {
            status ("Creating the vocal: turning it into " + voice.display + "...");
            std::vector<VoiceFX::NoteSpan> spans;
            for (auto& nt : r.score) spans.push_back ({ nt.start, nt.end, nt.f0 });
            VoiceFX::apply (r.audio, r.sampleRate, sungF0, vb->hop, spans, voice.fx);
            if (shouldExit()) return r;
        }
        r.info = juce::String (S) + " syllables over " + juce::String ((int) r.score.size()) + " notes, " + voice.display.upToFirstOccurrenceOf (" (", false, false);
        if (splits > 0) r.info += " - " + juce::String (splits) + " note(s) split to fit every syllable";
        if (! fixedTypos.isEmpty()) r.info += ". Sung as: " + fixedTypos.joinIntoString (", ");
        if (! guessed.isEmpty()) r.info += ". Guessed how to say: " + guessed.joinIntoString (", ");
        return r;
    }

    //==========================================================================
    // the one-time voice download: VocalScribe's installer stays small, the voice (~500 MB) comes from here
    //==========================================================================
    class VoiceInstaller : private juce::Thread
    {
    public:
        enum State { idle, downloading, unpacking, done, failed };
        // the voices VocalScribe sings with. TIGER comes from our release; Lotte V's voicebanks (CC BY 4.0) are fetched from
        // her own release pages, as her terms ask (no re-uploads).
        struct Pack { const char* folder; const char* url; int mb; };
        static const std::vector<Pack>& packs()
        {
            static const std::vector<Pack> p {
                { "TIGER",  "https://github.com/nrbessmer/tullyedmvibe-downloads/releases/download/voice-tiger-v106/VocalScribe-Voice-TIGER-v106.zip", 550 },
                { "Hanami", "https://github.com/lottev1991/LotteV-Voicebank-Update-Repo/releases/download/v0.0.2b/Hoshino.Hanami.-LoveSong-.AI.For.DiffSinger.Beta2.zip", 536 },
                { "LEONA",  "https://github.com/lottev1991/LotteV-Voicebank-Update-Repo/releases/download/v0.0.1b-leona/LEONA.-Ubasti-.AI.for.DiffSinger.BETA.zip", 536 },
            };
            return p;
        }
        static constexpr const char* kVoice = "TIGER";

        static VoiceInstaller& get() { static VoiceInstaller v; return v; }

        static bool isInstalled (const char* folder = kVoice) { return voicesFolder().getChildFile (folder).getChildFile ("dsconfig.yaml").existsAsFile(); }
        static std::vector<Pack> missing() { std::vector<Pack> m; for (auto& p : packs()) if (! isInstalled (p.folder)) m.push_back (p); return m; }
        static int missingMB() { int t = 0; for (auto& p : missing()) t += p.mb; return t; }
        void start()               { if (isThreadRunning()) return; progress = 0.0f; state = downloading; startThread(); }
        State getState() const     { return state.load(); }
        float getProgress() const  { return progress.load(); }
        juce::String getError()    { const juce::ScopedLock sl (lock); return error; }

    private:
        VoiceInstaller() : juce::Thread ("VocalScribe voice download") {}
        ~VoiceInstaller() override { stopThread (4000); }

        void fail (const juce::String& e) { { const juce::ScopedLock sl (lock); error = e; } state = failed; }

        void run() override
        {
            const auto todo = missing();
            double totalMB = 0, doneMB = 0; for (auto& p : todo) totalMB += p.mb;
            for (auto& pk : todo)
            {
                if (! installOne (pk, doneMB, totalMB)) return;
                doneMB += pk.mb;
            }
            progress = 1.0f;
            state = done;
        }

        bool installOne (const Pack& pk, double doneMB, double totalMB)
        {
            state = downloading;
            const auto tmp = juce::File::createTempFile (".zip");
            struct Del { juce::File f; ~Del() { f.deleteFile(); } } del { tmp };
            auto opts = juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                            .withConnectionTimeoutMs (20000).withNumRedirectsToFollow (8);
            const bool tiger = juce::String (pk.folder) == kVoice;
            const juce::String url = tiger && std::getenv ("VS_VOICE_URL") ? juce::String (std::getenv ("VS_VOICE_URL")) : juce::String (pk.url);   // tests point this at a local file
            auto in = juce::URL (url).createInputStream (opts);
            if (in == nullptr) { fail ("Could not reach the voice download. Check the internet connection and try again."); return false; }
            const auto total = in->getTotalLength();
            {
                juce::FileOutputStream out (tmp);
                if (! out.openedOk()) { fail ("Could not write the download to disk."); return false; }
                juce::HeapBlock<char> buf (1 << 20);
                juce::int64 got = 0;
                for (;;)
                {
                    if (threadShouldExit()) { state = idle; return false; }
                    const int n = in->read (buf.get(), 1 << 20);
                    if (n <= 0) break;
                    if (! out.write (buf.get(), (size_t) n)) { fail ("The disk is full: each voice needs about 1.2 GB free while it installs."); return false; }
                    got += n;
                    const double part = total > 0 ? (double) got / (double) total : 0.0;
                    progress = (float) juce::jlimit (0.0, 1.0, (doneMB + part * pk.mb) / juce::jmax (1.0, totalMB));
                }
                out.flush();
                if (total > 0 && got < total) { fail ("The download was cut short. Try again."); return false; }
            }
            state = unpacking;
            juce::ZipFile zip (tmp);
            if (zip.getNumEntries() == 0) { fail ("The voice download is damaged. Try again."); return false; }
            const auto dest = voicesFolder();
            dest.createDirectory();
            // unpack beside the Voices folder's contents, then move into place: a half-unpacked voice is never listed
            const auto staging = dest.getChildFile (".installing");
            staging.deleteRecursively();
            const auto r = zip.uncompressTo (staging, true);
            juce::File fresh;   // the voicebank's own folder inside the zip, whatever it is called
            if (staging.getChildFile ("dsconfig.yaml").existsAsFile()) fresh = staging;
            for (auto& d : staging.findChildFiles (juce::File::findDirectories, false))
                if (fresh == juce::File() && d.getChildFile ("dsconfig.yaml").existsAsFile()) fresh = d;
            if (r.failed() || fresh == juce::File())
            {
                staging.deleteRecursively();
                fail ("Could not unpack the voice. " + r.getErrorMessage());
                return false;
            }
            const auto old = dest.getChildFile (pk.folder);
            if (old.isSymbolicLink()) old.deleteFile(); else old.deleteRecursively();
            const bool moved = fresh.moveFileTo (old);
            staging.deleteRecursively();
            if (! moved || ! isInstalled (pk.folder)) { fail ("Could not install the voice into " + dest.getFullPathName()); return false; }
            return true;
        }

        std::atomic<State> state { idle };
        std::atomic<float> progress { 0.0f };
        juce::CriticalSection lock;
        juce::String error;
    };
}
