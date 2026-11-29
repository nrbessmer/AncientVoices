// AVNeural: a DAW session without the DAW. Plays a vocal into the real Ancient Voices processor with LISTEN on,
// lets it learn the melody and the neural singer sing it, then plays the timeline again (input silent, then
// with the vocal) and writes what the plug-in outputs, for each style asked for.
//   AVNeural vocal.wav outDir profile[,profile...] [chant] [singer]
#include <JuceHeader.h>
#define private public
#include "PluginProcessor.h"
#define VS_WORLD_DECL_ONLY
#include "NeuralChoir.h"
#undef private
#include <cstdio>

static void pump (int ms) { juce::MessageManager::getInstance()->runDispatchLoopUntil (ms); }
struct PH : juce::AudioPlayHead
{
    double t = 0; bool playing = true;
    juce::Optional<PositionInfo> getPosition() const override
    { PositionInfo p; p.setIsPlaying (playing); p.setTimeInSeconds (t); p.setBpm (120.0); return p; }
};

int main (int argc, char** argv)
{
    juce::ScopedJuceInitialiser_GUI init;
    if (argc < 4) { printf ("usage: AVNeural vocal.wav outDir profiles [chant] [singer]\n"); return 2; }
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (juce::File (argv[1])));
    if (! r) { printf ("cannot read vocal\n"); return 1; }
    const double sr = r->sampleRate; const int bs = 512;
    juce::AudioBuffer<float> track (2, (int) r->lengthInSamples);
    r->read (&track, 0, (int) r->lengthInSamples, 0, true, true);
    const double len = track.getNumSamples() / sr + 0.5, from = 2.0;   // the vocal starts at 0:02 on the timeline

    AncientVoicesAudioProcessor p; PH ph; p.setPlayHead (&ph);
    p.setRateAndBufferSizeDetails (sr, bs);
    p.prepareToPlay (sr, bs);
    auto set = [&p] (const char* id, float v) { if (auto* prm = dynamic_cast<juce::RangedAudioParameter*> (p.getAPVTS().getParameter (id))) prm->setValueNotifyingHost (prm->convertTo0to1 (v)); };
    if (argc > 4) set ("CHANT", (float) atoi (argv[4]));
    if (argc > 5) set ("SINGER", (float) atoi (argv[5]));
    juce::AudioBuffer<float> buf (2, bs); juce::MidiBuffer mb;
    auto run = [&] (double sec, bool feed, juce::AudioBuffer<float>* out)
    {
        ph.t = from; ph.playing = true; int w = 0;
        for (int b = 0; b < (int) (sec * sr / bs); ++b)
        {
            const int s0 = (int) std::lround ((ph.t - from) * sr);
            for (int c = 0; c < 2; ++c)
                for (int i = 0; i < bs; ++i)
                    buf.setSample (c, i, feed && s0 + i >= 0 && s0 + i < track.getNumSamples() ? track.getSample (c, s0 + i) : 0.0f);
            p.processBlock (buf, mb);
            if (out && w + bs <= out->getNumSamples()) for (int c = 0; c < 2; ++c) out->copyFrom (c, w, buf, c, 0, bs);
            w += bs; ph.t += bs / sr;
            if (b % 64 == 0) pump (1);
        }
        ph.playing = false; buf.clear(); p.processBlock (buf, mb);
    };
    auto waitTake = [&]
    {
        const double t0 = juce::Time::getMillisecondCounterHiRes();
        for (int i = 0; i < 1800; ++i) { pump (100); if (! p.neuralBusy() && ! p.neuralListening() && p.neuralHasTake() && i > 12) break; }
        printf ("  take %d after %.1f s: %s\n", (int) p.neuralHasTake(), (juce::Time::getMillisecondCounterHiRes() - t0) / 1000.0, p.neuralStatus().toRawUTF8());
    };
    printf ("neural available %d, runtime %d\n", (int) p.neuralAvailable(), (int) p.neuralRuntimeOk());
    p.neuralListen();
    run (len, true, nullptr);
    for (int i = 0; i < 10; ++i) pump (50);
    for (auto& prof : juce::StringArray::fromTokens (argv[3], ",", ""))
    {
        set ("PROFILE_INDEX", (float) prof.getIntValue());
        for (int i = 0; i < 5; ++i) pump (50);
        printf ("profile %d\n", prof.getIntValue());
        waitTake();
        {
            juce::AudioBuffer<float> tmp (2, 4096);
            const double a = p.neural->anchor.load();
            const bool ok = p.neural->play (tmp, a + 1.0, true);
            printf ("  anchor %.2f len %.2f play %d peak %.3f  engineLatency %d\n", a, p.neural->takeSeconds(), (int) ok, tmp.getMagnitude (0, 4096), p.engineLatency);
        }
        for (int pass = 0; pass < 2; ++pass)   // 0: the sung voice alone (silent input), 1: as on the track (vocal playing)
        {
            juce::AudioBuffer<float> out (2, (int) ((len + 1) * sr)); out.clear();
            run (len, pass == 1, &out);
            const auto f = juce::File (argv[2]).getChildFile ("profile" + prof + (pass ? "-ontrack" : "-sung") + ".wav");
            f.deleteFile();
            juce::WavAudioFormat wav;
            std::unique_ptr<juce::AudioFormatWriter> wr (wav.createWriterFor (new juce::FileOutputStream (f), sr, 2, 24, {}, 0));
            wr->writeFromAudioSampleBuffer (out, 0, out.getNumSamples());
            float pk = out.getMagnitude (0, out.getNumSamples());
            printf ("  wrote %s  peak %.3f  rms %.4f\n", f.getFileName().toRawUTF8(), pk, out.getRMSLevel (0, 0, out.getNumSamples()));
        }
    }
    return 0;
}
