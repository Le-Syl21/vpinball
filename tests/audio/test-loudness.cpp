// license:GPLv3+

#include "core/stdafx.h"
#include "../vpx-test.h"

#include "audio/AudioPlayer.h"
#include "audio/LoudnessCatalog.h"
#include "audio/LoudnessNormalizer.h"
#include "audio/LoudnessMeter.h"
#include "audio/OutputLimiter.h"

#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_CUSTOM
#include "miniaudio/miniaudio.h"

#include "doctest.h"

#include <SDL3/SDL.h>
#include <fstream>

using namespace VPX;

namespace
{

float FromDecibels(const float db) { return powf(10.f, db / 20.f); }

// Appends a sine (1 kHz unless told otherwise) on all the channels, peaking at the given level, phase continuing from the frames already there
void AppendSine(vector<float>& frames, const unsigned int sampleRate, const unsigned int channels, const float seconds, const float peakDb, const double frequency = 1000.)
{
   const size_t first = frames.size() / channels;
   const size_t count = static_cast<size_t>(static_cast<double>(seconds) * sampleRate + 0.5);
   const float amplitude = FromDecibels(peakDb);
   frames.reserve(frames.size() + count * channels);
   for (size_t i = first; i < first + count; i++)
   {
      const float v = amplitude * static_cast<float>(sin(2. * M_PI * frequency * static_cast<double>(i) / sampleRate));
      for (unsigned int ch = 0; ch < channels; ch++)
         frames.push_back(v);
   }
}

float Measure(const vector<float>& frames, const unsigned int sampleRate, const unsigned int channels, const float scale = 1.f)
{
   LoudnessMeter meter;
   meter.Init(sampleRate, channels);
   // By pieces of odd sizes, as an audio device asks for them
   for (size_t pos = 0; pos < frames.size() / channels; pos += 441)
      meter.Process(&frames[pos * channels], static_cast<unsigned int>(min<size_t>(441, frames.size() / channels - pos)), scale);
   return meter.GetHistogram().GetIntegratedLoudness();
}

// Node of a graph playing a signal held in memory, then silence
struct SignalNode
{
   ma_node_base node;
   const vector<float>* frames;
   size_t pos;
   float volume;
};

void SignalNodeProcess(ma_node* pNode, const float**, ma_uint32*, float** ppFramesOut, ma_uint32* pFrameCountOut)
{
   SignalNode* const signal = static_cast<SignalNode*>(pNode);
   const ma_uint32 channels = ma_node_get_output_channels(pNode, 0);
   for (size_t i = 0; i < static_cast<size_t>(*pFrameCountOut) * channels; i++, signal->pos++)
      ppFramesOut[0][i] = signal->pos < signal->frames->size() ? (*signal->frames)[signal->pos] * signal->volume : 0.f;
}

ma_node_vtable g_signalNodeVTable = { SignalNodeProcess, nullptr, 0, 1, 0 };

std::filesystem::path MeasureFile(const string& name)
{
   const std::filesystem::path path = GetTestTmpDir() / name;
   std::error_code ec;
   std::filesystem::remove(path, ec);
   return path;
}

} // namespace

// The signals and tolerances of EBU Tech 3341 (the compliance tests of an EBU R128 meter), generated instead of read from its files
TEST_CASE("Loudness meter")
{
   for (const unsigned int sampleRate : { 48000u, 44100u })
   {
      CAPTURE(sampleRate);

      SUBCASE("a 1 kHz stereo sine at -23 dBFS reads -23 LUFS, at -33 dBFS -33 LUFS")
      {
         vector<float> frames;
         AppendSine(frames, sampleRate, 2, 20.f, -23.f);
         CHECK(Measure(frames, sampleRate, 2) == doctest::Approx(-23.f).epsilon(0.1 / 23.));
         frames.clear();
         AppendSine(frames, sampleRate, 2, 20.f, -33.f);
         CHECK(Measure(frames, sampleRate, 2) == doctest::Approx(-33.f).epsilon(0.1 / 33.));
      }

      SUBCASE("the quiet parts are left out by the relative gate")
      {
         vector<float> frames;
         AppendSine(frames, sampleRate, 2, 10.f, -36.f);
         AppendSine(frames, sampleRate, 2, 60.f, -23.f);
         AppendSine(frames, sampleRate, 2, 10.f, -36.f);
         CHECK(Measure(frames, sampleRate, 2) == doctest::Approx(-23.f).epsilon(0.1 / 23.));
      }

      SUBCASE("what is under -70 LUFS is left out by the absolute gate")
      {
         vector<float> frames;
         AppendSine(frames, sampleRate, 2, 10.f, -72.f);
         AppendSine(frames, sampleRate, 2, 10.f, -36.f);
         AppendSine(frames, sampleRate, 2, 60.f, -23.f);
         AppendSine(frames, sampleRate, 2, 10.f, -36.f);
         AppendSine(frames, sampleRate, 2, 10.f, -72.f);
         CHECK(Measure(frames, sampleRate, 2) == doctest::Approx(-23.f).epsilon(0.1 / 23.));
      }

      SUBCASE("levels on both sides of the result")
      {
         vector<float> frames;
         AppendSine(frames, sampleRate, 2, 20.f, -26.f);
         AppendSine(frames, sampleRate, 2, 20.1f, -20.f);
         AppendSine(frames, sampleRate, 2, 20.f, -26.f);
         CHECK(Measure(frames, sampleRate, 2) == doctest::Approx(-23.f).epsilon(0.1 / 23.));
      }

      SUBCASE("the K-weighting: low frequencies count less, high ones more")
      {
         vector<float> frames;
         AppendSine(frames, sampleRate, 2, 20.f, -23.f, 100.);
         const float low = Measure(frames, sampleRate, 2);
         frames.clear();
         AppendSine(frames, sampleRate, 2, 20.f, -23.f, 4000.);
         const float high = Measure(frames, sampleRate, 2);
         // The filter of the standard (given at 48 kHz) has a gain of -1.13 dB at 100 Hz, +0.70 dB at 1 kHz and +3.97 dB at 4 kHz
         CHECK(low == doctest::Approx(-24.82f).epsilon(0.1 / 24.));
         CHECK(high == doctest::Approx(-19.72f).epsilon(0.1 / 20.));
      }
   }

   SUBCASE("a mono signal is 3 LU below the same on 2 channels, each channel counting the same")
   {
      vector<float> frames;
      AppendSine(frames, 48000, 1, 20.f, -23.f);
      CHECK(Measure(frames, 48000, 1) == doctest::Approx(-26.f).epsilon(0.1 / 26.));
      frames.clear();
      AppendSine(frames, 48000, 6, 20.f, -23.f);
      CHECK(Measure(frames, 48000, 6) == doctest::Approx(-23.f + 10.f * log10f(3.f)).epsilon(0.1 / 18.));
   }

   SUBCASE("the scale and the peak")
   {
      vector<float> frames;
      AppendSine(frames, 48000, 2, 20.f, -29.f);
      LoudnessMeter meter;
      meter.Init(48000, 2);
      meter.Process(frames.data(), static_cast<unsigned int>(frames.size() / 2), 2.f); // +6 dB
      CHECK(meter.GetHistogram().GetIntegratedLoudness() == doctest::Approx(-23.f).epsilon(0.1 / 23.));
      CHECK(meter.GetPeak() == doctest::Approx(2.f * FromDecibels(-29.f)).epsilon(0.001));
      CHECK(meter.GetSeconds() == doctest::Approx(20.f));
      CHECK(meter.GetHistogram().GetGatedSeconds() == doctest::Approx(19.7f).epsilon(0.01)); // A first block after 400 ms, then one every 100 ms
   }

   SUBCASE("silence measures nothing")
   {
      const vector<float> frames(48000 * 2 * 5, 0.f);
      LoudnessMeter meter;
      meter.Init(48000, 2);
      meter.Process(frames.data(), 48000 * 5);
      CHECK(meter.GetHistogram().GetGatedBlockCount() == 0);
      CHECK(meter.GetHistogram().GetIntegratedLoudness() == LoudnessHistogram::kSilence);
   }
}

TEST_CASE("Loudness histogram")
{
   SUBCASE("sessions add up to what one long session would have measured")
   {
      // A loud and a quiet part, measured at once then in 2 sessions
      vector<float> loud, quiet, both;
      AppendSine(loud, 48000, 2, 40.f, -20.f);
      AppendSine(quiet, 48000, 2, 40.f, -26.f);
      both = loud;
      both.insert(both.end(), quiet.begin(), quiet.end());
      LoudnessMeter whole, first, second;
      whole.Init(48000, 2);
      first.Init(48000, 2);
      second.Init(48000, 2);
      whole.Process(both.data(), static_cast<unsigned int>(both.size() / 2));
      first.Process(loud.data(), static_cast<unsigned int>(loud.size() / 2));
      second.Process(quiet.data(), static_cast<unsigned int>(quiet.size() / 2));
      LoudnessHistogram sum = first.GetHistogram();
      sum.Add(second.GetHistogram());
      CHECK(sum.GetIntegratedLoudness() == doctest::Approx(whole.GetHistogram().GetIntegratedLoudness()).epsilon(0.05 / 23.));
      // And neither is the mean of the 2 loudness values: the loud part weighs more
      CHECK(sum.GetIntegratedLoudness() > -22.5f);
      CHECK(sum.GetIntegratedLoudness() < -21.5f);
   }

   SUBCASE("scaled down, it keeps its loudness: old measurements fade without changing what they say")
   {
      vector<float> loud, quiet;
      AppendSine(loud, 48000, 2, 40.f, -20.f);
      AppendSine(quiet, 48000, 2, 40.f, -26.f);
      LoudnessMeter meter;
      meter.Init(48000, 2);
      meter.Process(loud.data(), static_cast<unsigned int>(loud.size() / 2));
      meter.Process(quiet.data(), static_cast<unsigned int>(quiet.size() / 2));
      const LoudnessHistogram whole = meter.GetHistogram();
      LoudnessHistogram half = whole, tenth = whole, same = whole, none = whole;
      half.Scale(0.5);
      tenth.Scale(0.1);
      same.Scale(1.);
      none.Scale(0.);
      CHECK(same == whole);
      CHECK(none.GetGatedBlockCount() == 0);
      CHECK(static_cast<double>(half.GetGatedBlockCount()) == doctest::Approx(0.5 * static_cast<double>(whole.GetGatedBlockCount())).epsilon(0.002));
      CHECK(static_cast<double>(tenth.GetGatedBlockCount()) == doctest::Approx(0.1 * static_cast<double>(whole.GetGatedBlockCount())).epsilon(0.02));
      CHECK(half.GetIntegratedLoudness() == doctest::Approx(whole.GetIntegratedLoudness()).epsilon(0.05 / 23.));
      CHECK(tenth.GetIntegratedLoudness() == doctest::Approx(whole.GetIntegratedLoudness()).epsilon(0.1 / 23.));
      // A single block is kept or dropped, never split
      LoudnessHistogram one;
      one.AddBlock(1e-3);
      one.Scale(0.6);
      CHECK(one.GetGatedBlockCount() == 1);
      one.Scale(0.4);
      CHECK(one.GetGatedBlockCount() == 0);
   }

   SUBCASE("text form")
   {
      LoudnessHistogram histogram;
      for (int i = 0; i < 1000; i++)
         histogram.AddBlock(pow(10., (-60. + 0.05 * i + 0.691) / 10.));
      histogram.AddBlock(1e-12); // Under the absolute gate
      histogram.AddBlock(1e9); // Over the last bin
      CHECK(histogram.GetGatedBlockCount() == 1001);
      const LoudnessHistogram read = LoudnessHistogram::FromString(histogram.ToString());
      CHECK(read == histogram);
      CHECK(read.GetGatedBlockCount() == 1001);
      CHECK(read.GetIntegratedLoudness() == histogram.GetIntegratedLoudness());
      // Whatever is in the file, nothing is read out of the histogram
      CHECK(LoudnessHistogram::FromString("12:3 x 4:5"s).GetGatedBlockCount() == 3);
      CHECK(LoudnessHistogram::FromString("-4:3 99999:7 5:"s).GetGatedBlockCount() == 0);
      CHECK(LoudnessHistogram::FromString(""s).GetIntegratedLoudness() == LoudnessHistogram::kSilence);
   }
}

TEST_CASE("Loudness normalizer gain")
{
   const float minSeconds = LoudnessNormalizer::kMinGatedSeconds;

   SUBCASE("target minus measured, up or down")
   {
      CHECK(LoudnessNormalizer::ComputeGain(-34.f, 120.f, FromDecibels(-20.f), -28.f) == doctest::Approx(FromDecibels(6.f)));
      CHECK(LoudnessNormalizer::ComputeGain(-18.f, 120.f, FromDecibels(-3.f), -28.f) == doctest::Approx(FromDecibels(-10.f)));
      CHECK(LoudnessNormalizer::ComputeGain(-28.f, 120.f, FromDecibels(-12.f), -28.f) == doctest::Approx(1.f));
   }

   SUBCASE("never bringing the measured peak over -1 dBFS")
   {
      // 20 dB asked, 11 dB of room
      CHECK(LoudnessNormalizer::ComputeGain(-48.f, 120.f, FromDecibels(-12.f), -28.f) == doctest::Approx(FromDecibels(11.f)));
      // A source already peaking over the ceiling is lowered more than its loudness asks for
      CHECK(LoudnessNormalizer::ComputeGain(-26.f, 120.f, FromDecibels(3.f), -28.f) == doctest::Approx(FromDecibels(-4.f)));
   }

   SUBCASE("never more than +30 dB: what is next to silent is not turned up with its noise")
   {
      CHECK(LoudnessNormalizer::ComputeGain(-56.f, 120.f, FromDecibels(-40.f), -28.f) == doctest::Approx(FromDecibels(28.f)));
      CHECK(LoudnessNormalizer::ComputeGain(-66.f, 120.f, FromDecibels(-50.f), -28.f) == doctest::Approx(FromDecibels(30.f)));
      CHECK(LoudnessNormalizer::ComputeGain(-66.f, 120.f, FromDecibels(-50.f), -28.f) == LoudnessNormalizer::kMaxGain);
   }

   SUBCASE("no gain before enough was measured")
   {
      CHECK(LoudnessNormalizer::ComputeGain(-48.f, minSeconds - 1.f, FromDecibels(-12.f), -28.f) == 1.f);
      CHECK(LoudnessNormalizer::ComputeGain(LoudnessHistogram::kSilence, 0.f, 0.f, -28.f) == 1.f);
      CHECK(LoudnessNormalizer::ComputeGain(LoudnessHistogram::kSilence, 500.f, 0.f, -28.f) == 1.f);
   }
}

// The lanes of an engine without device: its graph is read here as an audio device would do
TEST_CASE("Loudness normalizer sessions")
{
   ma_engine engine;
   ma_engine_config engineConfig = ma_engine_config_init();
   engineConfig.noDevice = MA_TRUE;
   engineConfig.channels = 2;
   engineConfig.sampleRate = 48000;
   REQUIRE(ma_engine_init(&engineConfig, &engine) == MA_SUCCESS);

   // 2 sources: a quiet "rom" at -40 LUFS peaking at -40 dBFS, and "sounds" at -20 LUFS
   vector<float> romFrames, soundFrames;
   AppendSine(romFrames, 48000, 2, 60.f, -40.f);
   AppendSine(soundFrames, 48000, 2, 60.f, -20.f);
   SignalNode rom {}, sounds {};
   const ma_uint32 channels = 2;
   ma_node_config nodeConfig = ma_node_config_init();
   nodeConfig.vtable = &g_signalNodeVTable;
   nodeConfig.pOutputChannels = &channels;
   REQUIRE(ma_node_init(ma_engine_get_node_graph(&engine), &nodeConfig, nullptr, &rom.node) == MA_SUCCESS);
   REQUIRE(ma_node_init(ma_engine_get_node_graph(&engine), &nodeConfig, nullptr, &sounds.node) == MA_SUCCESS);
   rom.frames = &romFrames;
   sounds.frames = &soundFrames;

   const auto play = [&](const float seconds, const float romVolume, const float soundsVolume)
   {
      rom.pos = sounds.pos = 0;
      rom.volume = romVolume;
      sounds.volume = soundsVolume;
      vector<float> out(480 * 2);
      vector<float> mix;
      for (int i = 0; i < static_cast<int>(seconds * 100.f); i++)
      {
         ma_engine_read_pcm_frames(&engine, out.data(), 480, nullptr);
         mix.insert(mix.end(), out.begin(), out.end());
      }
      return mix;
   };
   const auto lane = [](const std::vector<LoudnessNormalizer::LaneReport>& report, const string& id)
   {
      const auto it = std::ranges::find(report, id, &LoudnessNormalizer::LaneReport::id);
      REQUIRE(it != report.end());
      return *it;
   };

   {
      LoudnessNormalizer normalizer;
      ma_node* const romBus = normalizer.GetLaneBus(&engine, "PinMAME"s, LoudnessNormalizer::Output::Backglass);
      ma_node* const soundsBus = normalizer.GetLaneBus(&engine, "Playfield"s, LoudnessNormalizer::Output::Playfield);
      REQUIRE(romBus != ma_engine_get_endpoint(&engine));
      CHECK(normalizer.GetLaneBus(&engine, "PinMAME"s, LoudnessNormalizer::Output::Backglass) == romBus); // One bus per lane
      REQUIRE(ma_node_attach_output_bus(&rom.node, 0, romBus, 0) == MA_SUCCESS);
      REQUIRE(ma_node_attach_output_bus(&sounds.node, 0, soundsBus, 0) == MA_SUCCESS);

      SUBCASE("without session, the lanes are played as they are and nothing is measured")
      {
         const vector<float> mix = play(1.f, 1.f, 0.f);
         CHECK(romFrames[4824] != 0.f);
         CHECK(mix[4824] == romFrames[4824]);
         CHECK(normalizer.GetReport().empty());
      }

      SUBCASE("first session measures, the next ones apply a fixed gain")
      {
         const std::filesystem::path file = MeasureFile("first.loudness.ini"s);

         // First session of the table: measured, and played untouched here, where nothing calls UpdateLearning
         normalizer.BeginSession(file, -28.f);
         CHECK(normalizer.IsActive());
         vector<float> mix = play(60.f, 1.f, 1.f);
         CHECK(Measure(mix, 48000, 2) == doctest::Approx(-19.17f).epsilon(0.1 / 20.)); // The sum of both, in phase: -20 dBFS + -40 dBFS
         std::vector<LoudnessNormalizer::LaneReport> report = normalizer.GetReport();
         REQUIRE(report.size() == 2);
         CHECK(lane(report, "PinMAME"s).sessionLoudness == doctest::Approx(-40.f).epsilon(0.1 / 40.));
         CHECK(lane(report, "PinMAME"s).sessionPeak == doctest::Approx(FromDecibels(-40.f)).epsilon(0.001));
         CHECK(lane(report, "PinMAME"s).gain == 1.f);
         CHECK(lane(report, "Playfield"s).sessionLoudness == doctest::Approx(-20.f).epsilon(0.1 / 20.));
         CHECK(lane(report, "Playfield"s).gain == 1.f);
         normalizer.EndSession();
         CHECK(!normalizer.IsActive());
         CHECK(std::filesystem::exists(file));
         CHECK(normalizer.GetReport().size() == 2); // What the session ended with

         // Second session: each lane comes out at the target, with the gain it had from its first to its last sample
         normalizer.BeginSession(file, -28.f);
         report = normalizer.GetReport();
         CHECK(lane(report, "PinMAME"s).gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         CHECK(lane(report, "Playfield"s).gain == doctest::Approx(FromDecibels(-8.f)).epsilon(0.01));
         mix = play(60.f, 1.f, 0.f);
         CHECK(Measure(mix, 48000, 2) == doctest::Approx(-28.f).epsilon(0.1 / 28.));
         const float romGain = lane(report, "PinMAME"s).gain;
         CHECK(mix[4824] == doctest::Approx(romFrames[4824] * romGain));
         CHECK(mix[mix.size() / 2 + 13] == doctest::Approx(romFrames[mix.size() / 2 + 13] * romGain));
         mix = play(30.f, 0.f, 1.f);
         CHECK(Measure(mix, 48000, 2) == doctest::Approx(-28.f).epsilon(0.1 / 28.));
         // The measurement does not depend on the gain: what was played is what is measured
         report = normalizer.GetReport();
         CHECK(lane(report, "PinMAME"s).sessionLoudness == doctest::Approx(-40.f).epsilon(0.1 / 40.));
         CHECK(lane(report, "PinMAME"s).totalSeconds == doctest::Approx(119.7f).epsilon(0.005));
         CHECK(lane(report, "Playfield"s).totalSeconds == doctest::Approx(89.7f).epsilon(0.005));
         normalizer.EndSession();

         // Another target: applied at the next start, from the same measurements, which nothing measures again
         const auto fileTime = std::filesystem::last_write_time(file);
         normalizer.BeginSession(file, -23.f);
         report = normalizer.GetReport();
         CHECK(lane(report, "PinMAME"s).gain == doctest::Approx(FromDecibels(17.f)).epsilon(0.01));
         CHECK(lane(report, "Playfield"s).gain == doctest::Approx(FromDecibels(-3.f)).epsilon(0.01));
         CHECK(lane(report, "PinMAME"s).sessionSeconds == 0.f);
         normalizer.EndSession();
         CHECK(std::filesystem::last_write_time(file) == fileTime); // Nothing played, nothing written

         // And another normalizer (the next launch of the application) starts from the file
         LoudnessNormalizer next;
         ma_node* const nextBus = next.GetLaneBus(&engine, "PinMAME"s, LoudnessNormalizer::Output::Backglass);
         next.BeginSession(file, -28.f);
         REQUIRE(ma_node_attach_output_bus(&rom.node, 0, nextBus, 0) == MA_SUCCESS);
         mix = play(1.f, 1.f, 0.f);
         CHECK(mix[4824] == doctest::Approx(romFrames[4824] * FromDecibels(12.f)).epsilon(0.01));
         CHECK(lane(next.GetReport(), "PinMAME"s).totalLoudness == doctest::Approx(-40.f).epsilon(0.1 / 40.));
         next.EndSession();
         ma_node_detach_output_bus(&rom.node, 0);
      }

      SUBCASE("the target can be changed during a game: the gains follow at once, without a step in the sound")
      {
         const std::filesystem::path file = MeasureFile("target.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         play(60.f, 1.f, 1.f);
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         CHECK(normalizer.GetTarget() == -28.f);
         vector<float> mix = play(1.f, 1.f, 0.f);
         const float before = lane(normalizer.GetReport(), "PinMAME"s).gain;
         CHECK(before == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         CHECK(mix[mix.size() - 3] == doctest::Approx(romFrames[mix.size() - 3] * before).epsilon(0.001));

         // While the lane plays: from the gain it had to the new one in kGainRampMs, each frame a little closer
         normalizer.SetTarget(-23.f);
         CHECK(normalizer.GetTarget() == -23.f);
         std::vector<LoudnessNormalizer::LaneReport> report = normalizer.GetReport();
         const float after = lane(report, "PinMAME"s).gain;
         CHECK(after == doctest::Approx(FromDecibels(17.f)).epsilon(0.01));
         CHECK(after == doctest::Approx(before * FromDecibels(5.f)).epsilon(0.0001));
         CHECK(lane(report, "Playfield"s).gain == doctest::Approx(FromDecibels(-3.f)).epsilon(0.01));
         mix = play(1.f, 1.f, 0.f);
         const size_t rampFrames = static_cast<size_t>(48000.f * LoudnessNormalizer::kGainRampMs / 1000.f);
         float previous = before;
         size_t checked = 0;
         for (size_t frame = 0; frame < 2 * rampFrames; frame++)
         {
            if (fabsf(romFrames[frame * 2]) < FromDecibels(-46.f)) // Around the zeros of the sine, the ratio says nothing
               continue;
            const float gain = mix[frame * 2] / romFrames[frame * 2];
            const float expected = frame + 1 >= rampFrames ? after : before + (after - before) * static_cast<float>(frame + 1) / static_cast<float>(rampFrames);
            CHECK(gain == doctest::Approx(expected).epsilon(0.002));
            CHECK(gain >= previous * 0.9999f);
            previous = gain;
            checked++;
         }
         CHECK(checked > rampFrames);
         CHECK(mix[mix.size() - 3] == doctest::Approx(romFrames[mix.size() - 3] * after).epsilon(0.001));
         // What is measured is what the source plays: neither the gain nor its change is in it
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).sessionLoudness == doctest::Approx(-40.f).epsilon(0.1 / 40.));

         // While the lane is silent, there is nothing to smooth: its next sound has the new gain from its first sample
         ma_node_detach_output_bus(&rom.node, 0);
         play(0.5f, 1.f, 0.f);
         normalizer.SetTarget(-28.f);
         REQUIRE(ma_node_attach_output_bus(&rom.node, 0, romBus, 0) == MA_SUCCESS);
         mix = play(0.1f, 1.f, 0.f);
         CHECK(romFrames[2] != 0.f);
         CHECK(mix[2] == doctest::Approx(romFrames[2] * before).epsilon(0.001));
         CHECK(mix[26] == doctest::Approx(romFrames[26] * before).epsilon(0.001));
         normalizer.EndSession();

         // The target is not stored with the measurements: it is the one given to the next session
         normalizer.BeginSession(file, -30.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(10.f)).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("a session can end and begin during a game: the lanes go back to their own level, and to the target")
      {
         const std::filesystem::path file = MeasureFile("switch.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         play(60.f, 1.f, 1.f);
         normalizer.EndSession();

         normalizer.BeginSession(file, -28.f);
         vector<float> mix = play(1.f, 1.f, 0.f);
         CHECK(mix[mix.size() - 3] == doctest::Approx(romFrames[mix.size() - 3] * FromDecibels(12.f)).epsilon(0.01));
         normalizer.EndSession(); // Switched off
         mix = play(1.f, 1.f, 0.f);
         CHECK(fabsf(mix[0]) <= fabsf(romFrames[0]) * FromDecibels(12.f)); // No step up
         CHECK(mix[4824] == romFrames[4824]);
         CHECK(mix[mix.size() - 3] == romFrames[mix.size() - 3]);
         normalizer.BeginSession(file, -28.f); // And on again
         mix = play(1.f, 1.f, 0.f);
         CHECK(mix[4824] == doctest::Approx(romFrames[4824] * FromDecibels(12.f)).epsilon(0.01));
         // What was played while it was off was not measured
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).totalSeconds == doctest::Approx(61.4f).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("the measurements of a table can be forgotten: it is measured again from there")
      {
         const std::filesystem::path file = MeasureFile("reset.loudness.ini"s);
         normalizer.ResetMeasurements(); // Without session: nothing to forget
         normalizer.BeginSession(file, -28.f);
         play(60.f, 1.f, 1.f);
         normalizer.EndSession();
         REQUIRE(std::filesystem::exists(file));

         normalizer.BeginSession(file, -28.f);
         vector<float> mix = play(1.f, 1.f, 0.f);
         CHECK(mix[mix.size() - 3] == doctest::Approx(romFrames[mix.size() - 3] * FromDecibels(12.f)).epsilon(0.01));
         normalizer.ResetMeasurements();
         CHECK(!std::filesystem::exists(file));
         CHECK(normalizer.GetReport().empty());
         CHECK(normalizer.IsActive());
         // The lanes are back to their own level...
         mix = play(1.f, 1.f, 0.f);
         CHECK(mix[4824] == romFrames[4824]);
         // ...and measured as those of a table never played: no gain before the next start (nothing calls UpdateLearning here)
         play(40.f, 1.f, 0.f);
         const LoudnessNormalizer::LaneReport measured = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(measured.totalSeconds == doctest::Approx(40.7f).epsilon(0.02));
         CHECK(measured.sessionSeconds == measured.totalSeconds);
         CHECK(measured.gain == 1.f);
         CHECK(normalizer.GetReport().size() == 1); // The other lane did not play since
         normalizer.EndSession();
         CHECK(std::filesystem::exists(file));
         normalizer.BeginSession(file, -28.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("the gain stops where the peak of the lane would pass -1 dBFS")
      {
         const std::filesystem::path file = MeasureFile("peak.loudness.ini"s);
         // A rom that is quiet on average (-50 dBFS), with a click at -6 dBFS every second
         vector<float> clicks;
         AppendSine(clicks, 48000, 2, 60.f, -50.f);
         for (size_t second = 0; second < 60; second++)
            clicks[second * 48000 * 2] = clicks[second * 48000 * 2 + 1] = FromDecibels(-6.f);
         rom.frames = &clicks;
         normalizer.BeginSession(file, -28.f);
         play(60.f, 1.f, 0.f);
         const LoudnessNormalizer::LaneReport measured = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(measured.sessionLoudness < -40.f);
         CHECK(measured.sessionPeak == doctest::Approx(FromDecibels(-6.f)).epsilon(0.001));
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(5.f)).epsilon(0.001));
         const vector<float> mix = play(2.f, 1.f, 0.f);
         CHECK(*std::ranges::max_element(mix) == doctest::Approx(FromDecibels(-1.f)).epsilon(0.001));
         normalizer.EndSession();
         rom.frames = &romFrames;
      }

      SUBCASE("a lane gets no gain before enough of it was heard")
      {
         const std::filesystem::path file = MeasureFile("short.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         play(LoudnessNormalizer::kMinGatedSeconds - 5.f, 1.f, 0.f);
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == 1.f);
         play(10.f, 1.f, 0.f);
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("a lane without a gain learns it during the session, and moves there 1 dB a second")
      {
         const std::filesystem::path file = MeasureFile("learning.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         // The host calls UpdateLearning every second. Returns the last second played
         const auto playLearning = [&](const int seconds)
         {
            vector<float> mix;
            for (int i = 0; i < seconds; i++)
            {
               mix = play(1.f, 1.f, 0.f);
               normalizer.UpdateLearning();
            }
            return mix;
         };
         // The sine is at a crest every 48 frames from frame 12 on: frame, and the gain reached after it since the gain was `from`
         const auto at = [&](const vector<float>& mix, const size_t frame) { return mix[frame * 2] / romFrames[frame * 2]; };
         const auto reached = [](const float fromDb, const size_t frame) { return FromDecibels(fromDb + static_cast<float>(frame + 1) / 48000.f); };

         // Not enough heard yet: the lane is played as it is
         vector<float> mix = playLearning(static_cast<int>(LoudnessNormalizer::kMinGatedSeconds) - 5);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).learning);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == 1.f);
         CHECK(mix[4824] == romFrames[4824]);
         // Enough of it: where it goes is the gain of what was measured, -40 LUFS for a target of -28
         mix = playLearning(6);
         CHECK(mix[4824] == romFrames[4824]);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).learning);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         // It gets there 1 dB a second, without a step
         mix = playLearning(1);
         CHECK(at(mix, 12) == doctest::Approx(reached(0.f, 12)).epsilon(0.0005));
         CHECK(at(mix, 24012) == doctest::Approx(reached(0.f, 24012)).epsilon(0.0005));
         CHECK(at(mix, 47964) == doctest::Approx(reached(0.f, 47964)).epsilon(0.0005));
         mix = playLearning(5);
         CHECK(at(mix, 12) == doctest::Approx(reached(5.f, 12)).epsilon(0.0005));
         CHECK(at(mix, 47964) == doctest::Approx(reached(5.f, 47964)).epsilon(0.0005));
         // And stays there: the lane is at the target for the rest of its first session
         mix = playLearning(10);
         CHECK(at(mix, 12) == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         CHECK(at(mix, 47964) == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         CHECK(Measure(mix, 48000, 2) == doctest::Approx(-28.f).epsilon(0.1 / 28.));
         // Switched off, it is back to its own level at once
         normalizer.EndSession();
         mix = play(1.f, 1.f, 0.f);
         CHECK(mix[4824] == romFrames[4824]);
         // The next session starts from what was learned: a fixed gain, from the first sample
         normalizer.BeginSession(file, -28.f);
         CHECK(!lane(normalizer.GetReport(), "PinMAME"s).learning);
         mix = playLearning(2);
         CHECK(at(mix, 12) == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("the gain of a lane that learns goes on moving while the lane is silent")
      {
         const std::filesystem::path file = MeasureFile("learning-silence.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         for (int i = 0; i < 31; i++)
         {
            play(1.f, 1.f, 0.f);
            normalizer.UpdateLearning();
         }
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         // 6 s without a sound of the rom: its next one starts 6 dB up, and goes on from there
         REQUIRE(ma_node_detach_output_bus(&rom.node, 0) == MA_SUCCESS);
         play(6.f, 1.f, 0.f);
         REQUIRE(ma_node_attach_output_bus(&rom.node, 0, romBus, 0) == MA_SUCCESS);
         vector<float> mix = play(1.f, 1.f, 0.f);
         CHECK(mix[12 * 2] / romFrames[12 * 2] == doctest::Approx(FromDecibels(6.f + 13.f / 48000.f)).epsilon(0.001));
         CHECK(mix[47964 * 2] / romFrames[47964 * 2] == doctest::Approx(FromDecibels(6.f + 47965.f / 48000.f)).epsilon(0.001));
         // A silence longer than what was left: it is there
         REQUIRE(ma_node_detach_output_bus(&rom.node, 0) == MA_SUCCESS);
         play(20.f, 1.f, 0.f);
         REQUIRE(ma_node_attach_output_bus(&rom.node, 0, romBus, 0) == MA_SUCCESS);
         mix = play(1.f, 1.f, 0.f);
         CHECK(mix[12 * 2] / romFrames[12 * 2] == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("measurements forgotten during a game: the lane is back to its own level at once, then learns again")
      {
         const std::filesystem::path file = MeasureFile("learning-reset.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         play(60.f, 1.f, 0.f);
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         vector<float> mix = play(1.f, 1.f, 0.f);
         CHECK(mix[4824] == doctest::Approx(romFrames[4824] * FromDecibels(12.f)).epsilon(0.01));
         normalizer.ResetMeasurements();
         normalizer.UpdateLearning();
         mix = play(1.f, 1.f, 0.f);
         CHECK(mix[4824] == romFrames[4824]); // 50 ms later
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).learning);
         for (int i = 0; i < 30; i++) // With the second above: enough was heard again
         {
            play(1.f, 1.f, 0.f);
            normalizer.UpdateLearning();
         }
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         mix = play(1.f, 1.f, 0.f);
         CHECK(mix[47964 * 2] / romFrames[47964 * 2] == doctest::Approx(FromDecibels(47965.f / 48000.f)).epsilon(0.001));
         normalizer.EndSession();
      }

      SUBCASE("the main volumes are left to the user: they change neither the measurement nor the gain")
      {
         const std::filesystem::path file = MeasureFile("volume.loudness.ini"s);
         // Backglass volume at 25 %: sources are played at sqrt(0.25) of their level
         normalizer.SetMainVolume(0.25f, 1.f);
         normalizer.BeginSession(file, -28.f);
         play(60.f, 0.5f, 0.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).sessionLoudness == doctest::Approx(-40.f).epsilon(0.1 / 40.));
         normalizer.EndSession();
         // A muted output is not measured
         normalizer.SetMainVolume(0.f, 1.f);
         normalizer.BeginSession(file, -28.f);
         play(60.f, 0.f, 0.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).sessionSeconds == 0.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).totalLoudness == doctest::Approx(-40.f).epsilon(0.1 / 40.));
         normalizer.EndSession();
      }

      SUBCASE("nothing is measured while the host says nobody plays")
      {
         const std::filesystem::path file = MeasureFile("attract.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         CHECK(normalizer.IsMeasuring());
         // Attract mode: a loud loop, that the table does not play during a game
         normalizer.SetMeasuring(false);
         play(60.f, 30.f, 0.f);
         CHECK(normalizer.GetReport().empty());
         // The game
         normalizer.SetMeasuring(true);
         play(40.f, 1.f, 0.f);
         normalizer.SetMeasuring(false);
         play(60.f, 30.f, 0.f);
         const LoudnessNormalizer::LaneReport measured = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(measured.sessionLoudness == doctest::Approx(-40.f).epsilon(0.1 / 40.));
         CHECK(measured.sessionSeconds == doctest::Approx(40.f).epsilon(0.02));
         CHECK(measured.sessionPeak == doctest::Approx(FromDecibels(-40.f)).epsilon(0.001));
         normalizer.EndSession();
         normalizer.SetMeasuring(true);
      }

      SUBCASE("a level known beforehand: a loud lane is turned down from its first sound, then learns")
      {
         const std::filesystem::path file = MeasureFile("known.loudness.ini"s);
         // The catalog says -16 LUFS for this rom, the game plays it at -20 (the rom of these tests, 20 dB louder)
         normalizer.SetKnownLevels({ { "PinMAME"s, -16.f, FromDecibels(-10.f) } });
         normalizer.BeginSession(file, -28.f);
         vector<float> mix = play(1.f, 10.f, 1.f);
         CHECK(mix[24] != 0.f);
         CHECK(mix[24] == doctest::Approx(romFrames[24] * 10.f * FromDecibels(-12.f) + soundFrames[24]).epsilon(0.001)); // The other lane has no known level: as it is
         normalizer.UpdateLearning();
         LoudnessNormalizer::LaneReport known = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(known.learning);
         CHECK(known.known);
         CHECK(known.gain == doctest::Approx(FromDecibels(-12.f)).epsilon(0.001));
         CHECK(!lane(normalizer.GetReport(), "Playfield"s).known);
         // Until enough of it was heard...
         for (int i = 0; i < 27; i++)
         {
            mix = play(1.f, 10.f, 0.f);
            normalizer.UpdateLearning();
         }
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).known);
         CHECK(mix[47964 * 2] == doctest::Approx(romFrames[47964 * 2] * 10.f * FromDecibels(-12.f)).epsilon(0.001));
         // ...then it moves to the gain of what was measured, 1 dB a second
         for (int i = 0; i < 3; i++)
         {
            play(1.f, 10.f, 0.f);
            normalizer.UpdateLearning();
         }
         known = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(!known.known);
         CHECK(known.learning);
         CHECK(known.gain == doctest::Approx(FromDecibels(-8.f)).epsilon(0.01));
         for (int i = 0; i < 6; i++)
         {
            mix = play(1.f, 10.f, 0.f);
            normalizer.UpdateLearning();
         }
         CHECK(mix[47964 * 2] == doctest::Approx(romFrames[47964 * 2] * 10.f * FromDecibels(-8.f)).epsilon(0.01));
         // Measurements forgotten: back to the known level, at once
         normalizer.ResetMeasurements();
         mix = play(1.f, 10.f, 0.f);
         CHECK(mix[4824] == doctest::Approx(romFrames[4824] * 10.f * FromDecibels(-12.f)).epsilon(0.001));
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).known);
         // A setting changed during the game ends the session and begins another one: the known level is still there
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         mix = play(1.f, 10.f, 0.f);
         CHECK(mix[4824] == doctest::Approx(romFrames[4824] * 10.f * FromDecibels(-12.f)).epsilon(0.001));
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).known);
         // The table is closed before enough was heard again: nothing is kept of the known level for the next one
         normalizer.EndSession();
         normalizer.SetKnownLevels({});
         normalizer.BeginSession(file, -28.f);
         mix = play(1.f, 10.f, 0.f);
         CHECK(mix[4824] == romFrames[4824] * 10.f);
         CHECK(!lane(normalizer.GetReport(), "PinMAME"s).known);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == 1.f);
         normalizer.EndSession();
      }

      SUBCASE("a level known beforehand only turns a lane down: its game may have been turned up since")
      {
         const std::filesystem::path file = MeasureFile("known-quiet.loudness.ini"s);
         // The catalog says -46 LUFS: 18 dB to add, if the game still plays at its factory volume. Nothing says so
         normalizer.SetKnownLevels({ { "PinMAME"s, -46.f, FromDecibels(-46.f) } });
         normalizer.BeginSession(file, -28.f);
         vector<float> mix = play(1.f, 1.f, 0.f);
         CHECK(mix[4824] == romFrames[4824]);
         normalizer.UpdateLearning();
         CHECK(!lane(normalizer.GetReport(), "PinMAME"s).known);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == 1.f);
         // It learns as a lane nothing is known about
         for (int i = 0; i < 30; i++)
         {
            play(1.f, 1.f, 0.f);
            normalizer.UpdateLearning();
         }
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         normalizer.EndSession();
         normalizer.SetKnownLevels({});
      }

      SUBCASE("a level known beforehand comes after the session began (the game starts), and never replaces a measurement")
      {
         const std::filesystem::path file = MeasureFile("known-late.loudness.ini"s);
         normalizer.BeginSession(file, -28.f);
         vector<float> mix = play(1.f, 10.f, 0.f);
         CHECK(mix[4824] == romFrames[4824] * 10.f);
         normalizer.SetKnownLevels({ { "PinMAME"s, -16.f, FromDecibels(-10.f) }, { "Nobody"s, -20.f, 1.f } });
         mix = play(1.f, 10.f, 0.f);
         CHECK(mix[4824] == doctest::Approx(romFrames[4824] * 10.f * FromDecibels(-12.f)).epsilon(0.001)); // 50 ms later
         // Its peak limits the gain as a measured one does
         normalizer.SetKnownLevels({ { "PinMAME"s, -16.f, FromDecibels(20.f) } });
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(-21.f)).epsilon(0.001));
         play(60.f, 10.f, 0.f);
         normalizer.EndSession();
         // The table was measured: the known level is of no use anymore
         normalizer.SetKnownLevels({ { "PinMAME"s, -16.f, FromDecibels(-10.f) } });
         normalizer.BeginSession(file, -28.f);
         const LoudnessNormalizer::LaneReport measured = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(!measured.known);
         CHECK(!measured.learning);
         CHECK(measured.gain == doctest::Approx(FromDecibels(-8.f)).epsilon(0.01));
         normalizer.EndSession();
         normalizer.SetKnownLevels({});
      }

      SUBCASE("past 30 minutes of sound, the older games fade as new ones come")
      {
         const std::filesystem::path file = MeasureFile("fading.loudness.ini"s);
         {
            // 30 minutes at -40 LUFS (bin 300), in the file of a version that kept one peak for all the games
            std::ofstream out(file);
            out << "[Loudness]\nVersion = 1\n[PinMAME]\nPeak = 0.010000\nBlocks = 300:18000\n";
         }
         normalizer.BeginSession(file, -28.f);
         LoudnessNormalizer::LaneReport report = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(report.totalSeconds == doctest::Approx(LoudnessNormalizer::kMemorySeconds));
         CHECK(report.gain == doctest::Approx(FromDecibels(12.05f)).epsilon(0.01)); // The middle of the bin
         // The game now plays it 12 dB louder (its volume was changed in its menu)
         play(60.f, 4.f, 0.f);
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         report = lane(normalizer.GetReport(), "PinMAME"s);
         // The minute just played took the place of a minute of the older games: 29 min at -40, 1 min at -28
         CHECK(report.totalSeconds == doctest::Approx(LoudnessNormalizer::kMemorySeconds).epsilon(0.001));
         CHECK(report.totalLoudness == doctest::Approx(-38.2f).epsilon(0.15 / 38.));
         CHECK(report.totalPeak == doctest::Approx(FromDecibels(-28.f)).epsilon(0.001));
         normalizer.EndSession();
      }

      SUBCASE("the peak of a game is forgotten once the games after it fill the memory")
      {
         const std::filesystem::path file = MeasureFile("fading-peak.loudness.ini"s);
         {
            // A game of 1 minute with a loud accident, then 30 minutes of games without
            std::ofstream out(file);
            out << "[Loudness]\nVersion = 1\n[PinMAME]\nPeak = 0.500000\nPeaks = 0.500000:60.0 0.010000:1800.0\nBlocks = 300:18000\n";
         }
         normalizer.BeginSession(file, -28.f);
         CHECK(lane(normalizer.GetReport(), "PinMAME"s).gain == doctest::Approx(FromDecibels(-1.f) / 0.5f).epsilon(0.001)); // Held by the accident
         play(60.f, 1.f, 0.f);
         normalizer.EndSession();
         normalizer.BeginSession(file, -28.f);
         const LoudnessNormalizer::LaneReport report = lane(normalizer.GetReport(), "PinMAME"s);
         CHECK(report.totalPeak == doctest::Approx(0.01f).epsilon(0.001));
         CHECK(report.gain == doctest::Approx(FromDecibels(12.f)).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("what an earlier build measured of a PuP pack is measured again: the pack is not played at that level any more")
      {
         const std::filesystem::path file = MeasureFile("pup-level.loudness.ini"s);
         normalizer.GetLaneBus(&engine, "PUP"s, LoudnessNormalizer::Output::Backglass);
         {
            // The file of a build that played the pack louder than PinUP Player does: it does not say how the pack was played
            std::ofstream out(file);
            out << "[Loudness]\nVersion = 1\n[PinMAME]\nPeak = 0.010000\nBlocks = 300:5000\n[PUP]\nPeak = 0.010000\nBlocks = 300:5000\n";
         }
         normalizer.BeginSession(file, -28.f);
         std::vector<LoudnessNormalizer::LaneReport> report = normalizer.GetReport();
         REQUIRE(report.size() == 1);
         CHECK(report[0].id == "PinMAME"s); // The other sources keep what was measured of them
         CHECK(report[0].gain == doctest::Approx(FromDecibels(12.05f)).epsilon(0.01));
         play(60.f, 1.f, 0.f);
         normalizer.EndSession();
         {
            // The file written from there says so
            std::ifstream in(file);
            const string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            CHECK(text.find("PuPVolumeCurve"s) != string::npos);
            CHECK(text.find("[PUP]"s) == string::npos);
         }
         {
            // And what is measured of the pack from there is kept
            std::ofstream out(file);
            out << "[Loudness]\nVersion = 1\nPuPVolumeCurve = 1\n[PUP]\nPeak = 0.010000\nBlocks = 300:5000\n";
         }
         normalizer.BeginSession(file, -28.f);
         report = normalizer.GetReport();
         REQUIRE(report.size() == 1);
         CHECK(report[0].id == "PUP"s);
         CHECK(report[0].gain == doctest::Approx(FromDecibels(12.05f)).epsilon(0.01));
         normalizer.EndSession();
      }

      SUBCASE("a damaged file is a table never measured")
      {
         const std::filesystem::path file = MeasureFile("damaged.loudness.ini"s);
         {
            std::ofstream out(file);
            out << "[Loudness]\nVersion = 1\n[PinMAME]\nPeak = abc\nBlocks = 300:5000\n[Playfield]\nPeak = 0.5\nBlocks = junk\n";
         }
         normalizer.BeginSession(file, -28.f);
         CHECK(normalizer.GetReport().empty());
         normalizer.EndSession();
      }

      ma_node_detach_output_bus(&rom.node, 0);
      ma_node_detach_output_bus(&sounds.node, 0);
   } // The normalizer releases its buses before the engine goes

   ma_node_uninit(&rom.node, nullptr);
   ma_node_uninit(&sounds.node, nullptr);
   ma_engine_uninit(&engine);
}

TEST_CASE("Loudness catalog of the ROMs")
{
   const std::optional<RomLoudness> afm = FindRomLoudness("afm_113b"sv);
   REQUIRE(afm.has_value());
   CHECK(afm->loudness == doctest::Approx(-40.3f));
   CHECK(afm->peak == doctest::Approx(FromDecibels(-22.1f)).epsilon(0.001));
   // Any case, as a table may write it
   REQUIRE(FindRomLoudness("AFM_113b"sv).has_value());
   CHECK(FindRomLoudness("AFM_113b"sv)->loudness == afm->loudness);
   // The first and the last of the list, and what is not in it
   CHECK(FindRomLoudness("aar_101"sv).has_value());
   CHECK(!FindRomLoudness("afm_113"sv.substr(0, 3)).has_value());
   CHECK(!FindRomLoudness(""sv).has_value());
   CHECK(!FindRomLoudness("zzzzzzzz"sv).has_value());
}

// What the processing itself adds to a source, measured against the exact result computed in double precision.
// The source is the kind a quiet ROM gives: 16 bit samples peaking at -34 dBFS, turned up by 26 dB
TEST_CASE("Loudness noise")
{
   constexpr unsigned int sampleRate = 48000;
   constexpr double seconds = 70.;
   const size_t frameCount = static_cast<size_t>(seconds * sampleRate);
   // Three tones, their sum peaking at -34 dBFS: what the source would be without rounding, and as 16 bit samples
   vector<double> exact(frameCount);
   vector<float> frames(frameCount * 2);
   const double amplitude = pow(10., -34. / 20.) / 2.35;
   double sourceError = 0.;
   for (size_t i = 0; i < frameCount; i++)
   {
      const double t = static_cast<double>(i) / sampleRate;
      exact[i] = amplitude * (sin(2. * M_PI * 220. * t) + sin(2. * M_PI * 1000. * t + 1.) + 0.35 * sin(2. * M_PI * 3301. * t + 2.));
      const double rounded = round(exact[i] * 32768.) / 32768.;
      frames[i * 2] = frames[i * 2 + 1] = static_cast<float>(rounded); // Exact: a 16 bit integer over a power of 2
      sourceError += (rounded - exact[i]) * (rounded - exact[i]);
   }
   const auto toDb = [](const double sumOfSquares, const size_t count) { return sumOfSquares <= 0. ? -1000. : 10. * log10(sumOfSquares / static_cast<double>(count)); };
   const double sourceNoise = toDb(sourceError, frameCount);

   ma_engine engine;
   ma_engine_config engineConfig = ma_engine_config_init();
   engineConfig.noDevice = MA_TRUE;
   engineConfig.channels = 2;
   engineConfig.sampleRate = sampleRate;
   REQUIRE(ma_engine_init(&engineConfig, &engine) == MA_SUCCESS);
   SignalNode rom {};
   const ma_uint32 channels = 2;
   ma_node_config nodeConfig = ma_node_config_init();
   nodeConfig.vtable = &g_signalNodeVTable;
   nodeConfig.pOutputChannels = &channels;
   REQUIRE(ma_node_init(ma_engine_get_node_graph(&engine), &nodeConfig, nullptr, &rom.node) == MA_SUCCESS);
   rom.frames = &frames;
   rom.volume = 1.f;
   {
      LoudnessNormalizer normalizer;
      ma_node* const bus = normalizer.GetLaneBus(&engine, "PinMAME"s, LoudnessNormalizer::Output::Backglass);
      REQUIRE(ma_node_attach_output_bus(&rom.node, 0, bus, 0) == MA_SUCCESS);
      const auto play = [&]()
      {
         rom.pos = 0;
         vector<float> out(frames.size());
         for (size_t pos = 0; pos < frameCount; pos += 480)
            ma_engine_read_pcm_frames(&engine, &out[pos * 2], min<size_t>(480, frameCount - pos), nullptr);
         return out;
      };

      // A first game to measure the source, then one where it is turned up by 26 dB
      const std::filesystem::path file = MeasureFile("noise.loudness.ini"s);
      normalizer.BeginSession(file, -28.f);
      play();
      const float loudness = normalizer.GetReport()[0].sessionLoudness;
      normalizer.EndSession();
      normalizer.BeginSession(file, loudness + 26.f);
      const float gain = normalizer.GetReport()[0].gain;
      CHECK(gain == doctest::Approx(FromDecibels(26.f)).epsilon(0.001));
      const vector<float> out = play();
      normalizer.EndSession();

      // Past the first second: the gain is the one of the session
      const size_t first = sampleRate;
      double ownError = 0., totalError = 0., signal = 0.;
      for (size_t i = first; i < frameCount; i++)
      {
         const double ideal = static_cast<double>(frames[i * 2]) * static_cast<double>(gain); // What it was given, times the gain
         const double wanted = exact[i] * static_cast<double>(gain); // What the source would be without its rounding, times the gain
         ownError += (out[i * 2] - ideal) * (out[i * 2] - ideal);
         totalError += (out[i * 2] - wanted) * (out[i * 2] - wanted);
         signal += wanted * wanted;
      }
      const size_t count = frameCount - first;
      const double ownNoise = toDb(ownError, count), totalNoise = toDb(totalError, count), signalLevel = toDb(signal, count);

      // The same sound given 26 dB louder by its source, and left as it is
      double loudSourceError = 0.;
      for (size_t i = first; i < frameCount; i++)
      {
         const double wanted = exact[i] * static_cast<double>(gain);
         const double rounded = round(wanted * 32768.) / 32768.;
         loudSourceError += (rounded - wanted) * (rounded - wanted);
      }
      const double loudSourceNoise = toDb(loudSourceError, count);

      // The limiter, on a mix under its ceiling: the same samples, 2 ms later
      OutputStage stage;
      stage.Init(sampleRate, 2);
      stage.SetLimiting(true);
      vector<float> limited = out;
      for (size_t pos = 0; pos < frameCount; pos += 480)
         stage.Process(&limited[pos * 2], static_cast<unsigned int>(min<size_t>(480, frameCount - pos)));
      const size_t lookAhead = static_cast<size_t>(sampleRate * OutputLimiter::kLookAheadMs / 1000.f);
      size_t changed = 0;
      for (size_t i = first; i < frameCount; i++)
         changed += limited[i * 2] != out[(i - lookAhead) * 2] ? 1 : 0;

      // And what a 16 bit device does to the result
      double deviceError = 0.;
      for (size_t i = first; i < frameCount; i++)
      {
         const double rounded = round(static_cast<double>(out[i * 2]) * 32768.) / 32768.;
         deviceError += (rounded - out[i * 2]) * (rounded - out[i * 2]);
      }
      const double deviceNoise = toDb(deviceError, count);

      MESSAGE("signal after the gain: " << signalLevel << " dBFS RMS");
      MESSAGE("rounding of the 16 bit source, before the gain: " << sourceNoise << " dBFS RMS");
      MESSAGE("the same after the gain of +26 dB: " << totalNoise << " dBFS RMS, " << (signalLevel - totalNoise) << " dB under the signal");
      MESSAGE("added by the gain itself: " << ownNoise << " dBFS RMS");
      MESSAGE("samples changed by the idle limiter: " << changed);
      MESSAGE("same sound given 26 dB louder by its source: " << loudSourceNoise << " dBFS RMS");
      MESSAGE("rounding of a 16 bit output device: " << deviceNoise << " dBFS RMS");

      CHECK(ownNoise < -140.); // Nothing that can be heard, or measured on a sound card
      CHECK(changed == 0);
      CHECK(totalNoise == doctest::Approx(sourceNoise + 26.).epsilon(0.005)); // The noise of the source follows its gain, no more
      CHECK(loudSourceNoise == doctest::Approx(sourceNoise).epsilon(0.005));
      ma_node_detach_output_bus(&rom.node, 0);
   }
   ma_node_uninit(&rom.node, nullptr);
   ma_engine_uninit(&engine);
}

TEST_CASE("Output limiter")
{
   const unsigned int sampleRate = 48000;
   OutputLimiter limiter;
   limiter.Init(sampleRate, 2);
   const unsigned int latency = limiter.GetLatencyFrames();
   CHECK(latency == 96); // 2 ms

   SUBCASE("under its ceiling, the samples go out as they came in, 2 ms later")
   {
      vector<float> frames;
      AppendSine(frames, sampleRate, 2, 1.f, -1.5f, 440.);
      vector<float> out = frames;
      uint64_t limited = 0;
      CHECK(limiter.Process(out.data(), static_cast<unsigned int>(out.size() / 2), &limited) == 1.f);
      CHECK(limited == 0);
      bool same = true;
      for (size_t i = 0; i < frames.size() - latency * 2; i++)
         same &= out[i + latency * 2] == frames[i];
      CHECK(same);
   }

   SUBCASE("over it, nothing passes the ceiling and the channels keep their balance")
   {
      // Left at +6 dBFS during 100 ms in the middle of a second at -12 dBFS, right always 12 dB below left
      vector<float> frames;
      AppendSine(frames, sampleRate, 2, 0.45f, -12.f, 220.);
      AppendSine(frames, sampleRate, 2, 0.1f, 6.f, 220.);
      AppendSine(frames, sampleRate, 2, 1.45f, -12.f, 220.);
      for (size_t i = 1; i < frames.size(); i += 2)
         frames[i] *= 0.25f;
      vector<float> out = frames;
      uint64_t limited = 0;
      // By pieces, as a device asks for them
      float minGain = 1.f;
      for (size_t pos = 0; pos < out.size() / 2; pos += 128)
         minGain = min(minGain, limiter.Process(&out[pos * 2], static_cast<unsigned int>(min<size_t>(128, out.size() / 2 - pos)), &limited));
      float peak = 0.f;
      bool balanced = true;
      for (size_t i = 0; i < out.size(); i += 2)
      {
         peak = max(peak, fabsf(out[i]));
         balanced &= fabsf(out[i + 1] - 0.25f * out[i]) < 1e-6f;
      }
      CHECK(peak <= OutputLimiter::kCeiling * 1.0001f);
      CHECK(peak > OutputLimiter::kCeiling * 0.98f); // No more reduction than needed
      CHECK(balanced);
      CHECK(minGain == doctest::Approx(OutputLimiter::kCeiling / FromDecibels(6.f)).epsilon(0.01));
      // Active around the burst only: the 100 ms, the look-ahead before and the release after
      CHECK(limited > 4800);
      CHECK(limited < 4800 + 96 + 48000 * 0.6);
      // Before the burst reaches the look-ahead, and once released, the samples are untouched
      CHECK(out[2 * (10000 + latency)] == frames[2 * 10000]);
      CHECK(frames[2 * 90050] != 0.f);
      CHECK(out[2 * (90050 + latency)] == frames[2 * 90050]);
   }

   SUBCASE("a single sample over full scale is caught, the gain coming down smoothly before it")
   {
      vector<float> frames(sampleRate * 2, 0.25f);
      frames[2 * 24000] = 2.f;
      vector<float> out = frames;
      limiter.Process(out.data(), sampleRate);
      const size_t at = 2 * (24000 + latency);
      CHECK(out[at] == doctest::Approx(OutputLimiter::kCeiling).epsilon(0.0001));
      // The constant signal around it shows the gain: lowered little by little over the look-ahead, never by a jump
      float maxStep = 0.f;
      for (size_t i = at - 2 * latency; i < at - 2; i += 2)
         maxStep = max(maxStep, fabsf(out[i + 2] - out[i]));
      CHECK(maxStep < 0.25f * 0.02f);
      CHECK(out[at - 2 * (latency + 1)] == 0.25f);
      // Half way back to unity after about 55 ms (80 ms time constant)
      const float gainAfter = out[at + 2 * 2640] / 0.25f;
      CHECK(gainAfter > 0.70f);
      CHECK(gainAfter < 0.76f);
   }

   SUBCASE("the output stage counts what would have saturated and what the limiter did")
   {
      OutputStage stage;
      stage.Init(sampleRate, 2);
      vector<float> frames;
      AppendSine(frames, sampleRate, 2, 1.f, -12.f, 220.);
      AppendSine(frames, sampleRate, 2, 0.1f, 6.f, 220.);
      AppendSine(frames, sampleRate, 2, 0.9f, -12.f, 220.);
      size_t over = 0;
      for (const float v : frames)
         over += fabsf(v) > 1.f ? 1 : 0;
      REQUIRE(over > 0);

      // Not limiting: the mix is counted and left as it is
      vector<float> out = frames;
      stage.Process(out.data(), static_cast<unsigned int>(out.size() / 2));
      CHECK(out == frames);
      OutputStage::Stats stats = stage.GetStats();
      CHECK(stats.frames == frames.size() / 2);
      CHECK(stats.overFullScaleSamples == over);
      CHECK(stats.peak == doctest::Approx(FromDecibels(6.f)).epsilon(0.001));
      CHECK(stats.limitedFrames == 0);
      CHECK(stats.minGain == 1.f);
      CHECK(stage.GetLatencyMs() == 0.f);

      // Limiting: the same counts of what came in, and what it did to it
      stage.ResetStats();
      stage.SetLimiting(true);
      CHECK(stage.GetStats().frames == 0);
      CHECK(stage.GetLatencyMs() == 2.f);
      stage.Process(out.data(), static_cast<unsigned int>(out.size() / 2));
      stats = stage.GetStats();
      CHECK(stats.overFullScaleSamples == over);
      CHECK(stats.limitedFrames > 4800);
      CHECK(stats.minGain == doctest::Approx(OutputLimiter::kCeiling / FromDecibels(6.f)).epsilon(0.01));
      float peak = 0.f;
      for (const float v : out)
         peak = max(peak, fabsf(v));
      CHECK(peak <= OutputLimiter::kCeiling * 1.0001f);
   }
}

TEST_CASE("Output limiter switched while playing")
{
   // A device asking for 256 frames at a time, playing a 60 Hz tone at -12 dBFS
   constexpr unsigned int sampleRate = 48000, block = 256;
   const float amplitude = FromDecibels(-12.f);
   vector<float> frames;
   AppendSine(frames, sampleRate, 2, 0.4f, -12.f, 60.);
   const unsigned int lookAhead = static_cast<unsigned int>(sampleRate * OutputLimiter::kLookAheadMs / 1000.f);
   const unsigned int fade = static_cast<unsigned int>(sampleRate * OutputStage::kFadeMs / 1000.f);
   OutputStage stage;
   stage.Init(sampleRate, 2);

   vector<float> out = frames;
   const unsigned int total = static_cast<unsigned int>(frames.size() / 2);
   const unsigned int onAt = 20 * block, offAt = 40 * block; // Frames
   for (unsigned int pos = 0; pos < total; pos += block)
   {
      if (pos == onAt)
         stage.SetLimiting(true);
      if (pos == offAt)
         stage.SetLimiting(false);
      stage.Process(&out[static_cast<size_t>(pos) * 2], min(block, total - pos));
   }

   SUBCASE("before, between and after: the direct mix, the mix 2 ms later, the direct mix")
   {
      for (unsigned int frame = 0; frame < onAt; frame++)
         REQUIRE(out[frame * 2] == frames[frame * 2]);
      for (unsigned int frame = onAt + lookAhead + fade + 1; frame < offAt; frame++)
         REQUIRE(out[frame * 2 + 1] == frames[(frame - lookAhead) * 2 + 1]);
      for (unsigned int frame = offAt + fade + 1; frame < total; frame++)
         REQUIRE(out[frame * 2] == frames[frame * 2]);
   }

   SUBCASE("at both switches: neither a gap nor a step")
   {
      // From one frame to the next, the tone moves by at most this much. Moving from a mix to the same 2 ms apart adds a little
      const float toneStep = amplitude * static_cast<float>(2. * M_PI * 60. / sampleRate);
      float largestStep = 0.f;
      for (unsigned int frame = 1; frame < total; frame++)
         largestStep = max(largestStep, fabsf(out[frame * 2] - out[(frame - 1) * 2]));
      CHECK(largestStep <= toneStep * 1.25f);
      // During both fades, each sample is between the direct one and the one of 2 ms before: never a silence in place of the tone
      size_t between = 0;
      for (const unsigned int start : { onAt, offAt })
         for (unsigned int frame = start; frame < start + lookAhead + fade + 1; frame++)
         {
            const float direct = frames[frame * 2], delayed = frames[(frame - lookAhead) * 2];
            REQUIRE(out[frame * 2] >= min(direct, delayed) - 1e-6f);
            REQUIRE(out[frame * 2] <= max(direct, delayed) + 1e-6f);
            if (out[frame * 2] != direct && out[frame * 2] != delayed)
               between++;
         }
      CHECK(between > fade); // And most of them are neither: the output is moving from one to the other
   }

   SUBCASE("nothing passes the ceiling from the first frame after the limiter is asked for")
   {
      vector<float> loud;
      AppendSine(loud, sampleRate, 2, 0.2f, 6.f, 220.);
      OutputStage other;
      other.Init(sampleRate, 2);
      other.Process(loud.data(), block); // Direct
      float peak = 0.f;
      for (unsigned int i = 0; i < block * 2; i++)
         peak = max(peak, fabsf(loud[i]));
      CHECK(peak > 1.5f);
      other.SetLimiting(true);
      peak = 0.f;
      for (unsigned int pos = block; pos + block <= loud.size() / 2; pos += block)
      {
         other.Process(&loud[static_cast<size_t>(pos) * 2], block);
         for (unsigned int i = pos * 2; i < (pos + block) * 2; i++)
            peak = max(peak, fabsf(loud[i]));
      }
      CHECK(peak <= OutputLimiter::kCeiling * 1.0001f);
      CHECK(peak >= OutputLimiter::kCeiling * 0.99f);
   }
}

TEST_CASE("Audio player loudness session")
{
   // Use the SDL dummy audio driver so the tests do not depend on audio hardware
   SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
   AudioPlayer player(""s, ""s, SNDCFG_SND3D2CH, SNDCFG_BG2CH, ""s, SNDCFG_SND3D2CH);
   REQUIRE(player.GetEngine(SoundOutTypes::SNDOUT_BACKGLASS) != nullptr);
   CHECK(!player.IsLoudnessActive());
   CHECK(!player.GetOutputInfo(SoundOutTypes::SNDOUT_BACKGLASS).limiting);

   // Sounds are mixed on the bus of their lane, haptic ones straight to their output
   CHECK(player.GetMixOutput(SoundOutTypes::SNDOUT_TABLE) != ma_engine_get_endpoint(player.GetEngine(SoundOutTypes::SNDOUT_TABLE)));
   CHECK(player.GetMixOutput(SoundOutTypes::SNDOUT_BACKGLASS) != ma_engine_get_endpoint(player.GetEngine(SoundOutTypes::SNDOUT_BACKGLASS)));
   CHECK(player.GetMixOutput(SoundOutTypes::SNDOUT_HAPTIC) == nullptr); // No haptic output here

   const std::filesystem::path file = MeasureFile("player.loudness.ini"s);
   player.BeginLoudnessSession(file, -28.f);
   CHECK(player.IsLoudnessActive());
   CHECK(player.GetOutputInfo(SoundOutTypes::SNDOUT_BACKGLASS).limiting);
   CHECK(player.GetOutputInfo(SoundOutTypes::SNDOUT_TABLE).limiting);

   // A stream of a plugin lane, with and without a lane
   AudioPlayer::AudioStreamID stream = player.OpenAudioStream("rom", 48000, 2, true, "PinMAME"s);
   REQUIRE(stream != nullptr);
   AudioPlayer::AudioStreamID other = player.OpenAudioStream("other", 44100, 1, false);
   REQUIRE(other != nullptr);
   vector<float> frames;
   AppendSine(frames, 48000, 2, 0.5f, -20.f);
   player.EnqueueStream(stream, reinterpret_cast<uint8_t*>(frames.data()), static_cast<int>(frames.size() * sizeof(float)));
   SDL_Delay(700); // The dummy driver plays in real time
   player.CloseAudioStream(stream, false);
   player.CloseAudioStream(other, false);

   const std::vector<LoudnessNormalizer::LaneReport> report = player.GetLoudnessNormalizer()->GetReport();
   REQUIRE(report.size() == 1);
   CHECK(report[0].id == "PinMAME"s);
   CHECK(report[0].sessionPeak == doctest::Approx(FromDecibels(-20.f)).epsilon(0.05));
   CHECK(player.GetOutputInfo(SoundOutTypes::SNDOUT_BACKGLASS).frames > 0);
   CHECK(player.GetOutputInfo(SoundOutTypes::SNDOUT_BACKGLASS).overFullScaleSamples == 0);

   // During the session: another target, and the measurements forgotten
   player.SetLoudnessTarget(-23.f);
   CHECK(player.GetLoudnessNormalizer()->GetTarget() == -23.f);
   player.ResetLoudnessMeasurements(file);
   CHECK(player.IsLoudnessActive());
   CHECK(player.GetLoudnessNormalizer()->GetReport().empty());

   stream = player.OpenAudioStream("rom", 48000, 2, true, "PinMAME"s);
   REQUIRE(stream != nullptr);
   player.EnqueueStream(stream, reinterpret_cast<uint8_t*>(frames.data()), static_cast<int>(frames.size() * sizeof(float)));
   SDL_Delay(700);
   player.CloseAudioStream(stream, false);

   player.EndLoudnessSession();
   CHECK(!player.IsLoudnessActive());
   CHECK(!player.GetOutputInfo(SoundOutTypes::SNDOUT_BACKGLASS).limiting);
   CHECK(std::filesystem::exists(file));

   // Without session: the file of the table is all there is to forget
   player.ResetLoudnessMeasurements(file);
   CHECK(!std::filesystem::exists(file));
}
