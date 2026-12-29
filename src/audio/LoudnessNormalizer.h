// license:GPLv3+

#pragma once

#include "LoudnessMeter.h"

#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

struct ma_engine;

namespace VPX
{

// Brings the audio lanes of a table to the same loudness: the 2 internal ones (playfield sounds, backglass sounds
// and music) and the ones of the plugins (PinMAME, AltSound, PUP...). Each lane gets one gain, fixed for the whole
// session unless the user changes the target, so what a source plays is never reworked: its dynamics, and the balance
// between its sounds, are kept.
//
// The sources of a lane are attached to the bus of the lane instead of the endpoint of their engine. During a
// session the bus measures what the lane plays (BS.1770 integrated loudness and peak, as played with the main
// volumes at 100 %), while the host says the table is being played, and applies the gain of the lane. Measurements are kept per table, in a file given by the
// host, and added from session to session. The gain of a session only depends on the previous sessions:
// target - measured loudness, limited so that the measured peak stays below -1 dBFS.
//
// Without a session the buses pass the audio through, unmeasured and unchanged.
class LoudnessNormalizer final
{
public:
   enum class Output { Backglass, Playfield };

   static constexpr float kMinGatedSeconds = 30.f; // Sound needed, over the sessions, before a lane gets a gain
   static constexpr float kPeakCeiling = 0.8912509f; // -1 dBFS

   LoudnessNormalizer();
   ~LoudnessNormalizer();

   // Starts a session: loads the measurements of the table (none on its first session: no gain then) and sets the gains
   void BeginSession(const std::filesystem::path& measureFile, float targetLUFS);
   // Ends it: the gains are back to unity, the session's measurements are added to the file
   void EndSession();
   bool IsActive() const { return m_active.load(std::memory_order_relaxed); }
   // A session may begin or end, and its target change, while the lanes play: their gain then moves to its new
   // value in this time, instead of stepping to it
   static constexpr float kGainRampMs = 20.f;
   // Changes the target of the running session: the gains follow at once, from the same measurements
   void SetTarget(float targetLUFS);
   float GetTarget() const;
   // Forgets what was measured for the table of the running session, this session included, and deletes its file:
   // the lanes are back to their own level, and measured again from now on
   void ResetMeasurements();
   // Whether what is played is measured (it is by default). The host stops it while nobody plays: what a table plays in
   // attract mode is not what it plays during a game, and a cabinet spends hours in attract mode
   void SetMeasuring(bool measuring);
   bool IsMeasuring() const { return m_measuring.load(std::memory_order_relaxed); }

   // Node to attach the sources of a lane to, in place of ma_engine_get_endpoint(engine). Created on first use,
   // released by ReleaseBuses. Returns the endpoint if the bus could not be created.
   void* GetLaneBus(ma_engine* engine, const string& laneId, Output output);
   // To be called once the sources of an engine are gone, before the engine is uninitialized
   void ReleaseBuses();

   // Main volumes of the outputs, which the measurements are compensated for
   void SetMainVolume(float backglassVolume, float playfieldVolume);

   // Linear gain bringing a lane to the target
   static float ComputeGain(float loudness, float gatedSeconds, float peak, float targetLUFS);
   // Whether the running session has a gain for a lane: enough of it was measured in the previous sessions.
   // Without one the lane plays at its own level during this session
   bool HasGain(const string& laneId) const;

   struct LaneReport
   {
      string id;
      float sessionSeconds; // Sound over the absolute gate, in this session
      float sessionLoudness; // LUFS, LoudnessHistogram::kSilence when nothing was played
      float sessionPeak; // Highest sample (linear)
      float totalSeconds; // Same over all the sessions, this one included
      float totalLoudness;
      float totalPeak;
      float gain; // Applied during this session (linear)
   };
   // Lanes that played something, sorted by id: the state of the running session, or what the last one ended with
   std::vector<LaneReport> GetReport() const;

private:
   struct Lane;
   struct Stored
   {
      LoudnessHistogram histogram;
      float peak = 0.f;
   };

   void Load();
   void Save() const;
   void UpdateMeasureScale(Lane& lane) const;
   float GetStoredGain(const string& laneId) const;
   static void OnProcess(void* pNode, const float** ppFramesIn, uint32_t* pFrameCountIn, float** ppFramesOut, uint32_t* pFrameCountOut);

   mutable std::mutex m_mutex;
   std::vector<std::unique_ptr<Lane>> m_lanes;
   std::map<string, Stored> m_stored; // Measurements of the previous sessions, by lane id
   std::vector<LaneReport> m_lastReport;
   std::filesystem::path m_measureFile;
   float m_target = -28.f;
   float m_backglassVolume = 1.f;
   float m_playfieldVolume = 1.f;
   std::atomic<bool> m_active { false };
   std::atomic<bool> m_measuring { true };
};

}
