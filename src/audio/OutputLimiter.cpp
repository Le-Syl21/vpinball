// license:GPLv3+

#include "core/stdafx.h"
#include "OutputLimiter.h"

namespace VPX
{

void OutputLimiter::Init(const unsigned int sampleRate, const unsigned int channels)
{
   m_channels = channels;
   m_lookAhead = max(1u, static_cast<unsigned int>(sampleRate * kLookAheadMs / 1000.f + 0.5f));
   m_releaseCoef = sampleRate == 0 ? 1.f : 1.f - expf(-1000.f / (kReleaseMs * static_cast<float>(sampleRate)));
   Reset();
}

void OutputLimiter::Reset()
{
   m_delay.assign(static_cast<size_t>(m_lookAhead) * m_channels, 0.f);
   m_required.assign(m_lookAhead + 1, 1.f);
   m_released.assign(m_lookAhead, 1.f);
   m_delayPos = m_requiredPos = m_releasedPos = 0;
   m_requiredBelowUnity = 0;
   m_unityRun = m_lookAhead;
   m_gain = 1.f;
   m_releasedSum = m_lookAhead;
}

float OutputLimiter::Process(float* frames, const unsigned int frameCount, uint64_t* limitedFrames)
{
   float minGain = 1.f;
   if (m_channels == 0)
      return minGain;
   uint64_t limited = 0;
   for (unsigned int i = 0; i < frameCount; i++, frames += m_channels)
   {
      // The gain this frame needs, the same for all its channels
      float peak = 0.f;
      for (unsigned int ch = 0; ch < m_channels; ch++)
         peak = max(peak, fabsf(frames[ch]));
      const float required = peak > kCeiling ? kCeiling / peak : 1.f;
      if (m_required[m_requiredPos] < 1.f)
         m_requiredBelowUnity--;
      m_required[m_requiredPos] = required;
      if (required < 1.f)
         m_requiredBelowUnity++;
      m_requiredPos = (m_requiredPos + 1) % (m_lookAhead + 1);

      // The lowest gain needed by the frames of the delay line and this one: reached at once, left slowly
      float hold = 1.f;
      if (m_requiredBelowUnity != 0)
         for (const float v : m_required)
            hold = min(hold, v);
      m_gain = min(hold, m_gain + (1.f - m_gain) * m_releaseCoef);
      if (hold == 1.f && m_gain > 0.999f) // Less than 0.01 dB from unity: done
         m_gain = 1.f;
      m_unityRun = m_gain == 1.f ? m_unityRun + 1 : 0;

      // Averaged over the look-ahead, the gain comes down smoothly and is low enough when the peak leaves the delay line
      m_releasedSum += static_cast<double>(m_gain) - static_cast<double>(m_released[m_releasedPos]);
      m_released[m_releasedPos] = m_gain;
      m_releasedPos = (m_releasedPos + 1) % m_lookAhead;
      float gain;
      if (m_unityRun >= m_lookAhead)
      {
         // Nothing to limit: the samples go out as they came in
         gain = 1.f;
         m_releasedSum = m_lookAhead;
         m_unityRun = m_lookAhead;
      }
      else
      {
         gain = min(1.f, static_cast<float>(m_releasedSum / m_lookAhead));
         minGain = min(minGain, gain);
         limited++;
      }

      float* const delayed = &m_delay[static_cast<size_t>(m_delayPos) * m_channels];
      for (unsigned int ch = 0; ch < m_channels; ch++)
      {
         const float in = frames[ch];
         frames[ch] = gain == 1.f ? delayed[ch] : delayed[ch] * gain;
         delayed[ch] = in;
      }
      m_delayPos = (m_delayPos + 1) % m_lookAhead;
   }
   if (limitedFrames)
      *limitedFrames += limited;
   return minGain;
}


void OutputStage::Init(const unsigned int sampleRate, const unsigned int channels)
{
   m_channels = channels;
   m_limiter.Init(sampleRate, channels);
   m_fadeStep = sampleRate == 0 ? 1.f : 1000.f / (kFadeMs * static_cast<float>(sampleRate));
   m_direct.reserve(static_cast<size_t>(sampleRate) * channels / 10); // More than a device asks for at once
}

OutputStage::Stats OutputStage::GetStats() const
{
   Stats stats;
   if (m_resetStats.load(std::memory_order_relaxed)) // Asked, not processed yet
      return stats;
   stats.frames = m_frames.load(std::memory_order_relaxed);
   stats.overFullScaleSamples = m_overFullScaleSamples.load(std::memory_order_relaxed);
   stats.peak = m_peak.load(std::memory_order_relaxed);
   stats.limitedFrames = m_limitedFrames.load(std::memory_order_relaxed);
   stats.minGain = m_minGain.load(std::memory_order_relaxed);
   return stats;
}

void OutputStage::Process(float* frames, const unsigned int frameCount)
{
   if (m_channels == 0)
      return;
   Stats stats;
   if (!m_resetStats.exchange(false, std::memory_order_relaxed))
   {
      stats.frames = m_frames.load(std::memory_order_relaxed);
      stats.overFullScaleSamples = m_overFullScaleSamples.load(std::memory_order_relaxed);
      stats.peak = m_peak.load(std::memory_order_relaxed);
      stats.limitedFrames = m_limitedFrames.load(std::memory_order_relaxed);
      stats.minGain = m_minGain.load(std::memory_order_relaxed);
   }

   const size_t sampleCount = static_cast<size_t>(frameCount) * m_channels;
   for (size_t i = 0; i < sampleCount; i++)
   {
      const float v = fabsf(frames[i]);
      if (v > 1.f)
         stats.overFullScaleSamples++;
      stats.peak = max(stats.peak, v);
   }
   stats.frames += frameCount;

   const bool limit = m_limit.load(std::memory_order_relaxed);
   if (limit && !m_limiterRunning)
   {
      m_limiter.Reset();
      m_limiterRunning = true;
      m_limitedShare = 0.f;
      m_fadeHold = m_limiter.GetLatencyFrames();
   }
   if (m_limiterRunning && limit && m_limitedShare == 1.f)
      stats.minGain = min(stats.minGain, m_limiter.Process(frames, frameCount, &stats.limitedFrames));
   else if (m_limiterRunning)
   {
      // Switched a moment ago: the output moves between the direct mix and the limited one
      m_direct.assign(frames, frames + sampleCount);
      stats.minGain = min(stats.minGain, m_limiter.Process(frames, frameCount, &stats.limitedFrames));
      for (unsigned int frame = 0, i = 0; frame < frameCount; frame++)
      {
         if (!limit)
            m_limitedShare = max(0.f, m_limitedShare - m_fadeStep);
         else if (m_fadeHold > 0)
            m_fadeHold--;
         else
            m_limitedShare = min(1.f, m_limitedShare + m_fadeStep);
         if (m_limitedShare == 1.f)
         {
            i += m_channels; // The limited mix, as it is
            continue;
         }
         for (unsigned int ch = 0; ch < m_channels; ch++, i++)
         {
            const float direct = limit ? clamp(m_direct[i], -OutputLimiter::kCeiling, OutputLimiter::kCeiling) : m_direct[i];
            frames[i] = m_limitedShare == 0.f ? direct : direct + (frames[i] - direct) * m_limitedShare;
         }
      }
      if (!limit && m_limitedShare == 0.f)
         m_limiterRunning = false;
   }

   m_frames.store(stats.frames, std::memory_order_relaxed);
   m_overFullScaleSamples.store(stats.overFullScaleSamples, std::memory_order_relaxed);
   m_peak.store(stats.peak, std::memory_order_relaxed);
   m_limitedFrames.store(stats.limitedFrames, std::memory_order_relaxed);
   m_minGain.store(stats.minGain, std::memory_order_relaxed);
}

}
