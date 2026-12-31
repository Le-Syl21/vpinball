// license:GPLv3+

#include "core/stdafx.h"
#include "LoudnessNormalizer.h"

#ifndef MINI_CASE_SENSITIVE
#define MINI_CASE_SENSITIVE // As for the settings files (see LayeredINIPropertyStore.h)
#endif
#include "mINI/ini.h"

#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_CUSTOM
#include "miniaudio/miniaudio.h"

namespace VPX
{

namespace
{
   constexpr int kFileVersion = 1;
   const string kFileSection = "Loudness"s;
   // Says that the file was written by a build whose PuP plugin plays a pack at the level PinUP Player gives it. The
   // builds before played the clips under level 100 louder, up to +20 dB for the ones meant to be silent: what they
   // measured of a pack is not its level any more
   const string kPupLevelKey = "PuPVolumeCurve"s;
   const string kPupLane = "PUP"s;

   float ToDecibels(const float linear) { return linear > 0.f ? 20.f * log10f(linear) : -1000.f; }
}

// A lane and its bus: a node of the engine's graph, between the sources of the lane and the endpoint
struct LoudnessNormalizer::Lane
{
   // The node must come first: miniaudio hands it back to OnProcess
   struct Bus
   {
      ma_node_base node;
      Lane* lane;
   } bus;
   bool busInitialized = false;

   string id;
   ma_engine* engine = nullptr;
   Output output = Output::Backglass;

   std::mutex mutex; // Guards the meter, between the audio thread and the session
   LoudnessMeter meter; // What the lane played during the session
   std::atomic<float> gain { 1.f };
   bool learning = false; // Session side: the lane had no gain when the session began, see UpdateLearning
   bool learned = false; // Enough of it was heard since: its gain is the one of what was measured
   bool known = false; // Its gain is the one of a level known beforehand, see SetKnownLevels
   bool knownSaid = false; // The log says it once per session
   // Counts the gains to be reached at once (in kGainRampMs while the lane plays): all of them but the ones a lane
   // gets as it learns, which are reached at kLearnDecibelsPerSecond. Changed after the gain, read before it
   std::atomic<uint32_t> gainsAtOnce { 0 };
   float sampleRate = 48000.f;
   // Audio thread: a gain changed while the lane plays is reached in kGainRampMs, see OnProcess
   uint32_t seenGainsAtOnce = 0;
   bool atOnce = false; // The gain being reached is one of them
   float appliedGain = 1.f; // Gain of the last frame played
   float rampTarget = 1.f;
   float rampStep = 0.f; // Per frame
   unsigned int rampFrames = 1;
   ma_uint64 lastTime = ~0ull, nextTime = 0; // Time of the graph when the lane last played, and when what it played ends
   std::atomic<float> measureScale { 0.f }; // Brings the samples back to main volumes at 100 %. 0: not measured
};

LoudnessNormalizer::LoudnessNormalizer() = default;

LoudnessNormalizer::~LoudnessNormalizer() { ReleaseBuses(); }

float LoudnessNormalizer::ComputeGain(const float loudness, const float gatedSeconds, const float peak, const float targetLUFS)
{
   if (gatedSeconds < kMinGatedSeconds || loudness <= LoudnessHistogram::kSilence)
      return 1.f;
   float gain = min(powf(10.f, (targetLUFS - loudness) / 20.f), kMaxGain);
   if (peak * gain > kPeakCeiling)
      gain = kPeakCeiling / peak;
   return gain;
}

void LoudnessNormalizer::OnProcess(void* pNode, const float** ppFramesIn, uint32_t* pFrameCountIn, float** ppFramesOut, uint32_t* pFrameCountOut)
{
   Lane* const lane = static_cast<Lane::Bus*>(pNode)->lane;
   const ma_uint32 channels = ma_node_get_output_channels(pNode, 0);
   const ma_uint32 frameCount = min(*pFrameCountIn, *pFrameCountOut);
   const float* const in = ppFramesIn[0];
   float* const out = ppFramesOut[0];

   if (const float scale = lane->measureScale.load(std::memory_order_relaxed); scale > 0.f)
   {
      // The audio thread never waits: while the session reads the meter (a few times a second at most), what the
      // lane plays is not measured
      if (const std::unique_lock lock(lane->mutex, std::try_to_lock); lock.owns_lock())
         lane->meter.Process(in, frameCount, scale);
   }

   const uint32_t gainsAtOnce = lane->gainsAtOnce.load();
   const float gain = lane->gain.load();
   const size_t sampleCount = static_cast<size_t>(frameCount) * channels;
   if (gainsAtOnce != lane->seenGainsAtOnce)
   {
      lane->seenGainsAtOnce = gainsAtOnce;
      lane->atOnce = true;
   }

   // A lane is only processed while one of its sources plays. If it was silent since the gain changed, there is
   // nothing to smooth: its next sound has the new gain from its first sample
   const bool slow = !lane->atOnce && gain > 0.f && lane->appliedGain > 0.f;
   const ma_uint64 now = ma_node_graph_get_time(ma_engine_get_node_graph(lane->engine));
   if (now < lane->lastTime || now > lane->nextTime)
   {
      if (slow && lane->lastTime != ~0ull && now > lane->nextTime && gain != lane->appliedGain)
      {
         // Unless it learns: its gain went on moving at its own pace during the silence
         const float silenceDecibels = kLearnDecibelsPerSecond * static_cast<float>(now - lane->nextTime) / lane->sampleRate;
         const float decibels = 20.f * log10f(gain / lane->appliedGain);
         lane->appliedGain = fabsf(decibels) <= silenceDecibels ? gain : lane->appliedGain * powf(10.f, copysignf(silenceDecibels, decibels) / 20.f);
      }
      else
         lane->appliedGain = gain;
      lane->rampTarget = lane->appliedGain;
   }
   lane->lastTime = now;
   lane->nextTime = now + *pFrameCountOut;

   if (gain != lane->appliedGain && slow)
   {
      // A lane that learns: the same number of decibels each second
      const double step = pow(10., (gain > lane->appliedGain ? 1. : -1.) * kLearnDecibelsPerSecond / (20. * lane->sampleRate));
      double current = lane->appliedGain;
      for (ma_uint32 frame = 0, i = 0; frame < frameCount; frame++)
      {
         current *= step;
         if ((step >= 1.) == (current >= gain))
            current = gain;
         for (ma_uint32 ch = 0; ch < channels; ch++, i++)
            out[i] = static_cast<float>(in[i] * current);
      }
      lane->appliedGain = lane->rampTarget = static_cast<float>(current);
   }
   else if (gain != lane->appliedGain)
   {
      // Changed while the lane plays: the new gain is reached in kGainRampMs, without a step in the signal
      if (gain != lane->rampTarget)
      {
         lane->rampTarget = gain;
         lane->rampStep = (gain - lane->appliedGain) / static_cast<float>(lane->rampFrames);
      }
      float current = lane->appliedGain;
      for (ma_uint32 frame = 0, i = 0; frame < frameCount; frame++)
      {
         current += lane->rampStep;
         if ((lane->rampStep >= 0.f) == (current >= gain))
            current = gain;
         for (ma_uint32 ch = 0; ch < channels; ch++, i++)
            out[i] = in[i] * current;
      }
      lane->appliedGain = current;
   }
   else if (gain == 1.f)
      memcpy(out, in, sampleCount * sizeof(float));
   else
      for (size_t i = 0; i < sampleCount; i++)
         out[i] = in[i] * gain;
   if (lane->appliedGain == gain)
      lane->atOnce = false;
   *pFrameCountIn = frameCount;
   *pFrameCountOut = frameCount;
}

void* LoudnessNormalizer::GetLaneBus(ma_engine* engine, const string& laneId, const Output output)
{
   static ma_node_vtable vtable = { &LoudnessNormalizer::OnProcess, nullptr, 1, 1, 0 };

   std::lock_guard lock(m_mutex);
   for (const auto& lane : m_lanes)
      if (lane->engine == engine && lane->id == laneId)
         return &lane->bus.node;

   auto lane = std::make_unique<Lane>();
   lane->id = laneId;
   lane->engine = engine;
   lane->output = output;
   lane->bus.lane = lane.get();
   lane->sampleRate = static_cast<float>(ma_engine_get_sample_rate(engine));
   lane->rampFrames = max(1u, static_cast<unsigned int>(lane->sampleRate * kGainRampMs / 1000.f));
   const ma_uint32 channels = ma_engine_get_channels(engine);
   ma_node_config config = ma_node_config_init();
   config.vtable = &vtable;
   config.pInputChannels = &channels;
   config.pOutputChannels = &channels;
   if (ma_node_init(ma_engine_get_node_graph(engine), &config, nullptr, &lane->bus.node) != MA_SUCCESS)
   {
      PLOGE << "Failed to initialize the bus of audio lane '" << laneId << '\'';
      return ma_engine_get_endpoint(engine);
   }
   lane->busInitialized = true;
   ma_node_attach_output_bus(&lane->bus.node, 0, ma_engine_get_endpoint(engine), 0);
   lane->meter.Init(ma_engine_get_sample_rate(engine), channels);
   if (IsActive())
   {
      lane->learning = !HasStoredGain(laneId);
      lane->learned = lane->knownSaid = false;
      SetLaneGain(*lane);
      lane->gainsAtOnce++;
      UpdateMeasureScale(*lane);
   }
   m_lanes.push_back(std::move(lane));
   return &m_lanes.back()->bus.node;
}

float LoudnessNormalizer::GetStoredGain(const string& laneId) const
{
   const auto it = m_stored.find(laneId);
   return it == m_stored.end() ? 1.f : ComputeGain(it->second.histogram.GetIntegratedLoudness(), it->second.histogram.GetGatedSeconds(), it->second.peak, m_target);
}

bool LoudnessNormalizer::IsHeardEnough(const LoudnessHistogram& histogram)
{
   return histogram.GetGatedSeconds() >= kMinGatedSeconds && histogram.GetIntegratedLoudness() > LoudnessHistogram::kSilence;
}

bool LoudnessNormalizer::HasStoredGain(const string& laneId) const
{
   const auto it = m_stored.find(laneId);
   return it != m_stored.end() && IsHeardEnough(it->second.histogram);
}

// What was measured for a lane over all the sessions, the running one included
LoudnessNormalizer::Stored LoudnessNormalizer::GetTotal(Lane& lane) const
{
   Stored total;
   if (const auto it = m_stored.find(lane.id); it != m_stored.end())
      total = it->second;
   std::lock_guard laneLock(lane.mutex);
   total.histogram.Add(lane.meter.GetHistogram());
   total.peak = max(total.peak, lane.meter.GetPeak());
   return total;
}

// The gain of a lane of the running session: the one of the previous sessions, or for a lane that learns the one of
// what was measured so far, and before enough was measured the one of the level known for it beforehand
void LoudnessNormalizer::SetLaneGain(Lane& lane) const
{
   lane.known = false;
   if (!lane.learning)
   {
      lane.gain = GetStoredGain(lane.id);
      return;
   }
   const Stored total = GetTotal(lane);
   if (const auto it = m_known.find(lane.id); it != m_known.end() && !IsHeardEnough(total.histogram))
   {
      // Only to turn a source down. The level known for a game is the one of its factory volume, and its player may
      // have turned it up in its menu: turned up further from a level it does not play at, it would be far too loud.
      // This way, a table never starts louder than it does without a known level
      if (const float gain = ComputeGain(it->second.loudness, kMinGatedSeconds, it->second.peak, m_target); gain < 1.f)
      {
         lane.gain = gain;
         lane.known = true;
         if (!lane.knownSaid)
         {
            lane.knownSaid = true;
            PLOGI << std::format("Loudness of '{}': never heard enough on this table, it starts from the level known for its game ({:.1f} LUFS): gain {:+.1f} dB for a target of {:.1f} LUFS", lane.id,
               it->second.loudness, ToDecibels(gain), m_target);
         }
         return;
      }
   }
   lane.gain = ComputeGain(total.histogram.GetIntegratedLoudness(), total.histogram.GetGatedSeconds(), total.peak, m_target);
}

void LoudnessNormalizer::SetKnownLevels(const std::vector<KnownLevel>& levels)
{
   std::lock_guard lock(m_mutex);
   m_known.clear();
   for (const KnownLevel& level : levels)
      if (level.loudness > LoudnessHistogram::kSilence && std::isfinite(level.loudness) && std::isfinite(level.peak) && level.peak >= 0.f)
         m_known[level.laneId] = level;
   if (!IsActive())
      return;
   for (const auto& lane : m_lanes)
      if (lane->learning && !lane->learned)
      {
         // A game is starting: its lane has this gain from its first sound
         SetLaneGain(*lane);
         lane->gainsAtOnce++;
      }
}

void LoudnessNormalizer::UpdateLearning()
{
   std::lock_guard lock(m_mutex);
   if (!IsActive())
      return;
   for (const auto& lane : m_lanes)
   {
      if (!lane->learning)
         continue;
      SetLaneGain(*lane); // Reached slowly: see Lane::gainsAtOnce
      if (lane->learned)
         continue;
      const Stored total = GetTotal(*lane);
      if (!IsHeardEnough(total.histogram))
         continue;
      lane->learned = true;
      PLOGI << std::format("Loudness of '{}': {:.0f} s of it were heard, at {:.1f} LUFS: it learns its gain during this session, now {:+.1f} dB for a target of {:.1f} LUFS", lane->id,
         total.histogram.GetGatedSeconds(), total.histogram.GetIntegratedLoudness(), ToDecibels(lane->gain.load(std::memory_order_relaxed)), m_target);
   }
}

void LoudnessNormalizer::ReleaseBuses()
{
   std::lock_guard lock(m_mutex);
   for (const auto& lane : m_lanes)
      if (lane->busInitialized)
         ma_node_uninit(&lane->bus.node, nullptr);
   m_lanes.clear();
}

void LoudnessNormalizer::UpdateMeasureScale(Lane& lane) const
{
   // Sounds and streams are played at sqrt(their volume x main volume): see SoundPlayer and AudioStreamPlayer
   const float mainVolume = lane.output == Output::Playfield ? m_playfieldVolume : m_backglassVolume;
   lane.measureScale = IsActive() && IsMeasuring() && mainVolume > 0.001f ? 1.f / sqrtf(mainVolume) : 0.f;
}

void LoudnessNormalizer::SetMeasuring(const bool measuring)
{
   if (m_measuring.exchange(measuring, std::memory_order_relaxed) == measuring)
      return;
   std::lock_guard lock(m_mutex);
   for (const auto& lane : m_lanes)
      UpdateMeasureScale(*lane);
}

void LoudnessNormalizer::SetMainVolume(const float backglassVolume, const float playfieldVolume)
{
   std::lock_guard lock(m_mutex);
   m_backglassVolume = backglassVolume;
   m_playfieldVolume = playfieldVolume;
   for (const auto& lane : m_lanes)
      UpdateMeasureScale(*lane);
}

void LoudnessNormalizer::BeginSession(const std::filesystem::path& measureFile, const float targetLUFS)
{
   if (IsActive())
      EndSession();
   std::lock_guard lock(m_mutex);
   m_measureFile = measureFile;
   m_target = targetLUFS;
   m_lastReport.clear();
   Load();
   m_active = true;
   for (const auto& lane : m_lanes)
   {
      {
         std::lock_guard laneLock(lane->mutex);
         lane->meter.Clear();
      }
      lane->learning = !HasStoredGain(lane->id);
      lane->learned = lane->knownSaid = false;
      SetLaneGain(*lane);
      lane->gainsAtOnce++;
      UpdateMeasureScale(*lane);
   }
}

void LoudnessNormalizer::SetTarget(const float targetLUFS)
{
   std::lock_guard lock(m_mutex);
   m_target = targetLUFS;
   if (IsActive())
      for (const auto& lane : m_lanes)
      {
         SetLaneGain(*lane);
         lane->gainsAtOnce++;
      }
}

float LoudnessNormalizer::GetTarget() const
{
   std::lock_guard lock(m_mutex);
   return m_target;
}

void LoudnessNormalizer::ResetMeasurements()
{
   if (!IsActive())
      return;
   std::lock_guard lock(m_mutex);
   m_stored.clear();
   m_lastReport.clear();
   for (const auto& lane : m_lanes)
   {
      // Back to its own level, or to the one known for it beforehand, then learning again
      lane->learning = true;
      lane->learned = lane->knownSaid = false;
      {
         std::lock_guard laneLock(lane->mutex);
         lane->meter.Clear();
      }
      SetLaneGain(*lane);
      lane->gainsAtOnce++;
   }
   if (!m_measureFile.empty())
   {
      std::error_code ec;
      std::filesystem::remove(m_measureFile, ec);
      if (ec)
         PLOGE << "Failed to delete the loudness measurements " << m_measureFile << ": " << ec.message();
   }
}

std::vector<LoudnessNormalizer::LaneReport> LoudnessNormalizer::GetReport() const
{
   std::lock_guard lock(m_mutex);
   if (!IsActive())
      return m_lastReport;
   std::vector<LaneReport> report;
   for (const auto& lane : m_lanes)
   {
      Stored total;
      if (const auto it = m_stored.find(lane->id); it != m_stored.end())
         total = it->second;
      LaneReport item;
      item.id = lane->id;
      item.gain = lane->gain.load(std::memory_order_relaxed);
      item.learning = lane->learning;
      item.known = lane->known;
      {
         std::lock_guard laneLock(lane->mutex);
         const LoudnessHistogram& session = lane->meter.GetHistogram();
         item.sessionSeconds = session.GetGatedSeconds();
         item.sessionLoudness = session.GetIntegratedLoudness();
         item.sessionPeak = lane->meter.GetPeak();
         total.histogram.Add(session);
         total.peak = max(total.peak, item.sessionPeak);
      }
      item.totalSeconds = total.histogram.GetGatedSeconds();
      item.totalLoudness = total.histogram.GetIntegratedLoudness();
      item.totalPeak = total.peak;
      if (item.totalSeconds > 0.f)
         report.push_back(item);
   }
   std::ranges::sort(report, {}, &LaneReport::id);
   return report;
}

void LoudnessNormalizer::EndSession()
{
   if (!IsActive())
      return;
   std::vector<LaneReport> report = GetReport();
   std::lock_guard lock(m_mutex);
   m_active = false;
   bool measured = false;
   for (const auto& lane : m_lanes)
   {
      lane->gain = 1.f;
      lane->gainsAtOnce++;
      lane->learning = lane->known = false;
      lane->measureScale = 0.f;
      std::lock_guard laneLock(lane->mutex);
      if (lane->meter.GetHistogram().GetGatedBlockCount() != 0)
      {
         m_stored[lane->id].AddSession(lane->meter.GetHistogram(), lane->meter.GetPeak());
         measured = true;
      }
      lane->meter.Clear();
   }
   if (measured)
      Save();
   for (const LaneReport& lane : report)
   {
      const string played = lane.sessionSeconds > 0.f
         ? std::format("{:.1f} LUFS over {:.0f} s, peak {:.1f} dBFS", lane.sessionLoudness, lane.sessionSeconds, ToDecibels(lane.sessionPeak))
         : "not played"s;
      PLOGI << std::format("Loudness of '{}': {}, gain {:+.1f} dB{} for a target of {:.1f} LUFS (all sessions: {:.1f} LUFS over {:.0f} s, peak {:.1f} dBFS)", lane.id, played,
         ToDecibels(lane.gain),
         !lane.learning ? string() : lane.known ? " from the level known for its game (not enough of it heard yet)"s : lane.gain != 1.f ? " learned during this session"s : " (not enough of it heard yet)"s,
         m_target, lane.totalLoudness, lane.totalSeconds,
         ToDecibels(lane.totalPeak));
   }
   m_lastReport = std::move(report);
}

void LoudnessNormalizer::Stored::AddSession(const LoudnessHistogram& session, const float sessionPeak)
{
   static constexpr size_t maxPeaks = 64;
   const float seconds = session.GetGatedSeconds();
   if (const float kept = histogram.GetGatedSeconds(); kept + seconds > kMemorySeconds)
      histogram.Scale(max(0.f, kMemorySeconds - seconds) / kept);
   histogram.Add(session);
   peaks.emplace_back(sessionPeak, seconds);
   float newer = 0.f;
   for (const auto& [value, heard] : peaks)
      newer += heard;
   while (peaks.size() > 1 && newer - peaks.front().second >= kMemorySeconds)
   {
      newer -= peaks.front().second;
      peaks.erase(peaks.begin());
   }
   // Many very short sessions: the 2 oldest ones count as one
   while (peaks.size() > maxPeaks)
   {
      peaks[1] = { max(peaks[0].first, peaks[1].first), peaks[0].second + peaks[1].second };
      peaks.erase(peaks.begin());
   }
   peak = 0.f;
   for (const auto& [value, heard] : peaks)
      peak = max(peak, value);
}

void LoudnessNormalizer::Stored::SetPeaks(const string& text)
{
   peaks.clear();
   peak = 0.f;
   size_t pos = 0;
   while (pos < text.size())
   {
      const size_t end = min(text.find(' ', pos), text.size());
      const string item = text.substr(pos, end - pos);
      pos = end + 1;
      const size_t colon = item.find(':');
      if (colon == string::npos)
         continue;
      try
      {
         const float value = std::stof(item.substr(0, colon));
         const float heard = std::stof(item.substr(colon + 1));
         if (std::isfinite(value) && value >= 0.f && std::isfinite(heard) && heard >= 0.f)
         {
            peaks.emplace_back(value, heard);
            peak = max(peak, value);
         }
      }
      catch (...)
      {
      }
   }
}

string LoudnessNormalizer::Stored::GetPeaks() const
{
   string text;
   for (const auto& [value, heard] : peaks)
      text += std::format("{}{:.6f}:{:.1f}", text.empty() ? "" : " ", value, heard);
   return text;
}

void LoudnessNormalizer::Load()
{
   m_stored.clear();
   if (m_measureFile.empty())
      return;
   mINI::INIStructure ini;
   const mINI::INIFile file(m_measureFile);
   if (!file.read(ini) || !ini.has(kFileSection) || ini[kFileSection]["Version"] != std::to_string(kFileVersion))
      return;
   const bool pupLevelKept = ini[kFileSection].has(kPupLevelKey);
   for (const auto& [section, values] : ini)
   {
      if (section == kFileSection || !values.has("Blocks"))
         continue;
      if (section == kPupLane && !pupLevelKept)
         continue; // Measured again, at the level the pack now has
      Stored stored;
      stored.histogram = LoudnessHistogram::FromString(values.get("Blocks"));
      try
      {
         stored.peak = std::stof(values.get("Peak"));
      }
      catch (...)
      {
         continue;
      }
      if (stored.histogram.GetGatedBlockCount() == 0 || !std::isfinite(stored.peak) || stored.peak < 0.f)
         continue;
      // A file written before the sessions were remembered apart has one peak for all of them
      const float peak = stored.peak;
      stored.SetPeaks(values.has("Peaks") ? values.get("Peaks") : string());
      if (stored.peaks.empty())
      {
         stored.peaks.emplace_back(peak, stored.histogram.GetGatedSeconds());
         stored.peak = peak;
      }
      m_stored[section] = stored;
   }
}

void LoudnessNormalizer::Save() const
{
   if (m_measureFile.empty())
      return;
   mINI::INIStructure ini;
   ini[kFileSection]["Version"] = std::to_string(kFileVersion);
   ini[kFileSection][kPupLevelKey] = "1";
   for (const auto& [id, stored] : m_stored)
   {
      ini[id]["Peak"] = std::format("{:.6f}", stored.peak);
      ini[id]["Peaks"] = stored.GetPeaks();
      ini[id]["Loudness"] = std::format("{:.2f}", stored.histogram.GetIntegratedLoudness()); // For the reader of the file: derived from the blocks
      ini[id]["Blocks"] = stored.histogram.ToString();
   }
   const mINI::INIFile file(m_measureFile);
   if (!file.generate(ini, true))
      PLOGE << "Failed to save the loudness measurements to " << m_measureFile;
}

}
