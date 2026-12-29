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
   std::atomic<float> measureScale { 0.f }; // Brings the samples back to main volumes at 100 %. 0: not measured
};

LoudnessNormalizer::LoudnessNormalizer() = default;

LoudnessNormalizer::~LoudnessNormalizer() { ReleaseBuses(); }

float LoudnessNormalizer::ComputeGain(const float loudness, const float gatedSeconds, const float peak, const float targetLUFS)
{
   if (gatedSeconds < kMinGatedSeconds || loudness <= LoudnessHistogram::kSilence)
      return 1.f;
   float gain = powf(10.f, (targetLUFS - loudness) / 20.f);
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
      std::lock_guard lock(lane->mutex);
      lane->meter.Process(in, frameCount, scale);
   }

   const float gain = lane->gain.load(std::memory_order_relaxed);
   const size_t sampleCount = static_cast<size_t>(frameCount) * channels;
   if (gain == 1.f)
      memcpy(out, in, sampleCount * sizeof(float));
   else
      for (size_t i = 0; i < sampleCount; i++)
         out[i] = in[i] * gain;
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
      if (const auto it = m_stored.find(laneId); it != m_stored.end())
         lane->gain = ComputeGain(it->second.histogram.GetIntegratedLoudness(), it->second.histogram.GetGatedSeconds(), it->second.peak, m_target);
      UpdateMeasureScale(*lane);
   }
   m_lanes.push_back(std::move(lane));
   return &m_lanes.back()->bus.node;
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
      const auto it = m_stored.find(lane->id);
      lane->gain = it == m_stored.end() ? 1.f : ComputeGain(it->second.histogram.GetIntegratedLoudness(), it->second.histogram.GetGatedSeconds(), it->second.peak, m_target);
      UpdateMeasureScale(*lane);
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
      lane->measureScale = 0.f;
      std::lock_guard laneLock(lane->mutex);
      if (lane->meter.GetHistogram().GetGatedBlockCount() != 0)
      {
         Stored& stored = m_stored[lane->id];
         stored.histogram.Add(lane->meter.GetHistogram());
         stored.peak = max(stored.peak, lane->meter.GetPeak());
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
      PLOGI << std::format("Loudness of '{}': {}, gain {:+.1f} dB for a target of {:.1f} LUFS (all sessions: {:.1f} LUFS over {:.0f} s, peak {:.1f} dBFS)", lane.id, played,
         ToDecibels(lane.gain), m_target, lane.totalLoudness, lane.totalSeconds, ToDecibels(lane.totalPeak));
   }
   m_lastReport = std::move(report);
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
   for (const auto& [section, values] : ini)
   {
      if (section == kFileSection || !values.has("Blocks"))
         continue;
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
      if (stored.histogram.GetGatedBlockCount() != 0 && std::isfinite(stored.peak) && stored.peak >= 0.f)
         m_stored[section] = stored;
   }
}

void LoudnessNormalizer::Save() const
{
   if (m_measureFile.empty())
      return;
   mINI::INIStructure ini;
   ini[kFileSection]["Version"] = std::to_string(kFileVersion);
   for (const auto& [id, stored] : m_stored)
   {
      ini[id]["Peak"] = std::format("{:.6f}", stored.peak);
      ini[id]["Loudness"] = std::format("{:.2f}", stored.histogram.GetIntegratedLoudness()); // For the reader of the file: derived from the blocks
      ini[id]["Blocks"] = stored.histogram.ToString();
   }
   const mINI::INIFile file(m_measureFile);
   if (!file.generate(ini, true))
      PLOGE << "Failed to save the loudness measurements to " << m_measureFile;
}

}
