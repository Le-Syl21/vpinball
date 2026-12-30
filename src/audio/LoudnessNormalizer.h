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
// between its sounds, are kept. The exception is a lane that has no gain yet when the session begins (a table never
// played, or not enough): it learns during the session, see UpdateLearning.
//
// The sources of a lane are attached to the bus of the lane instead of the endpoint of their engine. During a
// session the bus measures what the lane plays (BS.1770 integrated loudness and peak, as played with the main
// volumes at 100 %), while the host says the table is being played, and applies the gain of the lane. Measurements are
// kept per table, in a file given by the host, and added from session to session up to kMemorySeconds of sound per
// lane: beyond, the older ones fade as new ones come, so a source whose level changed (the volume set in the game's
// menu, another pack) finds its gain again in a few games. The gain of a session only depends on the previous
// sessions: target - measured loudness, never more than kMaxGain, and limited so that the measured peak stays below
// -1 dBFS. The gain of a lane that learns is the same one, from what was measured so far, this session included.
// Until enough of it was heard, it is the gain of the level known for the lane beforehand, if there is one and if it
// turns the lane down (SetKnownLevels): a loud table then plays at the target from its first sound.
//
// Without a session the buses pass the audio through, unmeasured and unchanged.
class LoudnessNormalizer final
{
public:
   enum class Output { Backglass, Playfield };

   static constexpr float kMinGatedSeconds = 30.f; // Sound needed, over the sessions, before a lane gets a gain
   static constexpr float kLearnDecibelsPerSecond = 1.f; // How fast the gain of a lane that learns moves
   static constexpr float kPeakCeiling = 0.8912509f; // -1 dBFS
   static constexpr float kMaxGain = 31.622777f; // +30 dB: a source that is next to silent is not turned up further, with its noise
   static constexpr float kMemorySeconds = 1800.f; // Sound remembered per lane, over the sessions

   LoudnessNormalizer();
   ~LoudnessNormalizer();

   // Starts a session: loads the measurements of the table and sets the gains. A lane that has none yet learns
   void BeginSession(const std::filesystem::path& measureFile, float targetLUFS);
   // To be called regularly during a session, about once a second. A lane that had no gain when the session began
   // (or since ResetMeasurements) starts at its own level, and gets the gain of what was measured so far as soon as
   // enough of it was heard: it moves there, then follows the measurement as it settles, at kLearnDecibelsPerSecond,
   // whether the lane is playing or not. The table is leveled during its first game instead of from its second one.
   // Without these calls, such a lane plays at its own level for the whole session
   void UpdateLearning();
   // Ends it: the gains are back to unity, the session's measurements are added to the file
   void EndSession();
   bool IsActive() const { return m_active.load(std::memory_order_relaxed); }
   // A session may begin or end, and its target change, while the lanes play: their gain then moves to its new
   // value in this time, instead of stepping to it
   static constexpr float kGainRampMs = 20.f;
   // Changes the target of the running session: the gains follow at once, from the same measurements (a lane that
   // learns moves to its new gain as it moves to any other)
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

   // What is known of a lane before the table was ever heard: the loudness (LUFS) and the peak (linear) of its
   // source, measured elsewhere (the sound of a ROM: see LoudnessCatalog.h). When this level is over the target, a
   // lane that learns starts with its gain instead of its own level, from its first sound, until enough of it was
   // heard here: it then moves to the gain of what was measured, as any lane that learns. A level under the target
   // is not used: a known level turns a lane down, never up (see SetLaneGain)
   struct KnownLevel
   {
      string laneId;
      float loudness;
      float peak;
   };
   // Replaces the ones set before. They are kept from session to session, until they are replaced: the host sets them
   // when a game starts, and clears them when its table is closed (not when the game stops, while its sound ends)
   void SetKnownLevels(const std::vector<KnownLevel>& levels);

   // Linear gain bringing a lane to the target
   static float ComputeGain(float loudness, float gatedSeconds, float peak, float targetLUFS);

   struct LaneReport
   {
      string id;
      float sessionSeconds; // Sound over the absolute gate, in this session
      float sessionLoudness; // LUFS, LoudnessHistogram::kSilence when nothing was played
      float sessionPeak; // Highest sample (linear)
      float totalSeconds; // Same over all the sessions, this one included
      float totalLoudness;
      float totalPeak;
      float gain; // Applied during this session (linear). For a lane that learns: the one it is moving to
      bool learning; // The lane had no gain when the session began: its gain follows what is measured
      bool known; // A lane that learns, not heard enough yet: turned down to the level known for it beforehand
   };
   // Lanes that played something, sorted by id: the state of the running session, or what the last one ended with
   std::vector<LaneReport> GetReport() const;

private:
   struct Lane;
   struct Stored
   {
      LoudnessHistogram histogram;
      float peak = 0.f; // The highest of the sessions remembered
      std::vector<std::pair<float, float>> peaks; // Peak and seconds of sound of each of them, the oldest first

      // Adds a session. Past kMemorySeconds of sound, what was measured before fades by as much as the session
      // brings, and the peak of a session is forgotten once the ones after it fill the memory
      void AddSession(const LoudnessHistogram& session, float sessionPeak);
      void SetPeaks(const string& text); // From their text form, 'peak:seconds' pairs separated by spaces
      string GetPeaks() const;
   };

   void Load();
   void Save() const;
   void UpdateMeasureScale(Lane& lane) const;
   float GetStoredGain(const string& laneId) const;
   bool HasStoredGain(const string& laneId) const;
   static bool IsHeardEnough(const LoudnessHistogram& histogram);
   Stored GetTotal(Lane& lane) const;
   void SetLaneGain(Lane& lane) const;
   static void OnProcess(void* pNode, const float** ppFramesIn, uint32_t* pFrameCountIn, float** ppFramesOut, uint32_t* pFrameCountOut);

   mutable std::mutex m_mutex;
   std::vector<std::unique_ptr<Lane>> m_lanes;
   std::map<string, Stored> m_stored; // Measurements of the previous sessions, by lane id
   std::map<string, KnownLevel> m_known; // By lane id
   std::vector<LaneReport> m_lastReport;
   std::filesystem::path m_measureFile;
   float m_target = -28.f;
   float m_backglassVolume = 1.f;
   float m_playfieldVolume = 1.f;
   std::atomic<bool> m_active { false };
   std::atomic<bool> m_measuring { true };
};

}
