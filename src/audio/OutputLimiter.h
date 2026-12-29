// license:GPLv3+

#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace VPX
{

// Safety net on the final mix of an output device: a look-ahead peak limiter. Below its ceiling the signal is not
// changed, only delayed by the look-ahead. A peak that would pass the ceiling lowers the gain of all the channels
// together, just enough, reached when the peak comes out of the delay line, then the gain is released.
// It is not a compressor: the level of each source is set once per session by the LoudnessNormalizer.
class OutputLimiter final
{
public:
   static constexpr float kCeiling = 0.8912509f; // -1 dBFS
   static constexpr float kLookAheadMs = 2.f; // Also the latency added to the output
   static constexpr float kReleaseMs = 80.f; // Time constant of the return to unity gain

   void Init(unsigned int sampleRate, unsigned int channels);
   void Reset(); // Clears the delay line and the gain, keeps the format

   // In place, interleaved frames. Returns the lowest gain applied
   float Process(float* frames, unsigned int frameCount, uint64_t* limitedFrames = nullptr);

   unsigned int GetLatencyFrames() const { return m_lookAhead; }

private:
   unsigned int m_channels = 0;
   unsigned int m_lookAhead = 0; // Frames
   float m_releaseCoef = 0.f;

   std::vector<float> m_delay; // m_lookAhead frames
   std::vector<float> m_required; // Gain required by each of the last m_lookAhead + 1 frames
   std::vector<float> m_released; // Last m_lookAhead gains after release, averaged into the applied gain
   unsigned int m_delayPos = 0;
   unsigned int m_requiredPos = 0;
   unsigned int m_releasedPos = 0;
   unsigned int m_requiredBelowUnity = 0; // Frames of m_required asking for a reduction
   unsigned int m_unityRun = 0; // Consecutive frames released at unity
   float m_gain = 1.f; // Gain after release
   double m_releasedSum = 0.;
};

// What an output device does with its final mix: counts what passes full scale, and limits it when asked to.
// The limiter can be switched while the device plays: the output then moves between the direct and the limited mix,
// which are 2 ms apart, over kFadeMs, with neither a gap nor a step (what has a half period near these 2 ms is
// weakened for the time of the fade). During the fade to the limited mix, the direct one is clipped at the ceiling
// of the limiter, so nothing passes it from the first frame after SetLimiting(true).
// Process is called on the audio thread, the rest from any thread.
class OutputStage final
{
public:
   struct Stats
   {
      uint64_t frames = 0;
      uint64_t overFullScaleSamples = 0; // In the mix as it comes out of the engine, before the limiter
      float peak = 0.f; // Highest sample of that mix
      uint64_t limitedFrames = 0; // Frames whose gain was lowered by the limiter
      float minGain = 1.f; // Lowest gain applied by the limiter
   };

   static constexpr float kFadeMs = 10.f;

   void Init(unsigned int sampleRate, unsigned int channels);
   void SetLimiting(bool limit) { m_limit.store(limit, std::memory_order_relaxed); }
   bool IsLimiting() const { return m_limit.load(std::memory_order_relaxed); }
   void ResetStats() { m_resetStats.store(true, std::memory_order_relaxed); }
   Stats GetStats() const;
   float GetLatencyMs() const { return IsLimiting() ? OutputLimiter::kLookAheadMs : 0.f; }

   void Process(float* frames, unsigned int frameCount);

private:
   OutputLimiter m_limiter;
   unsigned int m_channels = 0;
   // Audio thread
   bool m_limiterRunning = false; // The limiter is fed: limiting, or fading out of it
   float m_limitedShare = 0.f; // Of the limited mix in the output: 0 direct, 1 limited
   float m_fadeStep = 1.f; // Per frame
   unsigned int m_fadeHold = 0; // Frames left before fading to the limited mix, while its delay line fills
   std::vector<float> m_direct;
   std::atomic<bool> m_limit { false };
   std::atomic<bool> m_resetStats { false };
   std::atomic<uint64_t> m_frames { 0 };
   std::atomic<uint64_t> m_overFullScaleSamples { 0 };
   std::atomic<float> m_peak { 0.f };
   std::atomic<uint64_t> m_limitedFrames { 0 };
   std::atomic<float> m_minGain { 1.f };
};

}
