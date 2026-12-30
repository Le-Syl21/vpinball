// license:GPLv3+

#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace VPX
{

// Loudness of the gating blocks of a signal as defined by ITU-R BS.1770 / EBU R128 (400 ms blocks, every 100 ms),
// kept as a histogram. Histograms add up: the sessions of a table are summed, and the integrated loudness of the
// whole is the one a single measurement would have given, to the width of a bin (0.1 LU).
class LoudnessHistogram final
{
public:
   static constexpr int kBinsPerLU = 10;
   static constexpr float kMinLoudness = -70.f; // Absolute gate of BS.1770: quieter blocks are not part of a measurement
   static constexpr float kMaxLoudness = 10.f;
   static constexpr int kBinCount = 800; // (kMaxLoudness - kMinLoudness) * kBinsPerLU
   static constexpr float kBlockPeriod = 0.1f; // Seconds between 2 blocks
   static constexpr float kSilence = -1000.f; // Loudness reported when nothing was measured

   void AddBlock(double meanSquare); // K-weighted mean square of a block, summed over its channels
   void Add(const LoudnessHistogram& other);
   // Scales the counts by a factor between 0 and 1, for measurements that fade as new ones come. What the rounding of
   // a bin leaves goes to the next bin in use: the whole keeps its shape, and its sum to a block
   void Scale(double factor);
   void Clear();

   // Integrated loudness in LUFS (relative gate 10 LU below the absolute gated loudness), kSilence if no block passed the absolute gate
   float GetIntegratedLoudness() const;
   // Duration of the blocks that passed the absolute gate
   float GetGatedSeconds() const { return kBlockPeriod * static_cast<float>(m_gatedBlocks); }
   uint64_t GetGatedBlockCount() const { return m_gatedBlocks; }
   bool operator==(const LoudnessHistogram& other) const { return m_counts == other.m_counts; }

   // Text form for persistence: 'bin:count' pairs separated by spaces, only for the bins in use
   string ToString() const;
   static LoudnessHistogram FromString(const string& text);

private:
   std::array<uint32_t, kBinCount> m_counts {};
   uint64_t m_gatedBlocks = 0;
};

// Measures interleaved frames: BS.1770 K-weighting, mean square over 400 ms blocks overlapping by 75 %, every channel
// with the same weight (the channels of a cabinet are not the ones of a surround layout), and the highest sample.
class LoudnessMeter final
{
public:
   void Init(unsigned int sampleRate, unsigned int channels); // Also clears the measurement
   void Clear(); // Drops what was measured, keeps the format

   // scale is applied to the samples before they are measured
   void Process(const float* frames, unsigned int frameCount, float scale = 1.f);

   const LoudnessHistogram& GetHistogram() const { return m_histogram; }
   float GetPeak() const { return m_peak; } // Highest absolute sample value
   float GetSeconds() const { return m_sampleRate == 0 ? 0.f : static_cast<float>(static_cast<double>(m_frames) / m_sampleRate); } // Duration processed, silence included

private:
   struct Biquad
   {
      double b0 = 1., b1 = 0., b2 = 0., a1 = 0., a2 = 0.;
   };
   struct ChannelState
   {
      double shelf[2] = { 0., 0. };
      double highpass[2] = { 0., 0. };
   };

   unsigned int m_sampleRate = 0;
   unsigned int m_channels = 0;
   Biquad m_shelf; // Stage 1 of the K-weighting: high shelf (acoustic effect of the head)
   Biquad m_highpass; // Stage 2: RLB high pass
   std::vector<ChannelState> m_states;

   unsigned int m_subBlockFrames = 0; // 100 ms
   unsigned int m_subBlockPos = 0;
   double m_subBlockSum = 0.;
   double m_subBlocks[4] = { 0., 0., 0., 0. }; // Sums of squares of the last 4 sub blocks (a 400 ms block)
   unsigned int m_subBlockCount = 0;

   LoudnessHistogram m_histogram;
   float m_peak = 0.f;
   uint64_t m_frames = 0;
};

}
