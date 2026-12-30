// license:GPLv3+

#include "core/stdafx.h"
#include "LoudnessMeter.h"

#include <charconv>

namespace VPX
{

namespace
{
   // L = -0.691 + 10 log10(mean square), ITU-R BS.1770
   constexpr double kLoudnessOffset = -0.691;

   double BinLoudness(const int bin) { return LoudnessHistogram::kMinLoudness + (bin + 0.5) / LoudnessHistogram::kBinsPerLU; }
   double BinEnergy(const int bin) { return pow(10., (BinLoudness(bin) - kLoudnessOffset) / 10.); }
}

void LoudnessHistogram::AddBlock(const double meanSquare)
{
   if (!(meanSquare > 0.))
      return;
   const double loudness = kLoudnessOffset + 10. * log10(meanSquare);
   if (loudness < kMinLoudness)
      return;
   const int bin = static_cast<int>((loudness - kMinLoudness) * kBinsPerLU);
   m_counts[bin < kBinCount ? bin : kBinCount - 1]++;
   m_gatedBlocks++;
}

void LoudnessHistogram::Add(const LoudnessHistogram& other)
{
   for (int i = 0; i < kBinCount; i++)
      m_counts[i] += other.m_counts[i];
   m_gatedBlocks += other.m_gatedBlocks;
}

void LoudnessHistogram::Scale(const double factor)
{
   if (!(factor < 1.))
      return;
   if (!(factor > 0.))
   {
      Clear();
      return;
   }
   double carry = 0.; // -0.5 to 0.5
   m_gatedBlocks = 0;
   for (int i = 0; i < kBinCount; i++)
      if (m_counts[i])
      {
         const double scaled = m_counts[i] * factor + carry;
         const double count = floor(scaled + 0.5);
         carry = scaled - count;
         m_counts[i] = static_cast<uint32_t>(count);
         m_gatedBlocks += m_counts[i];
      }
}

void LoudnessHistogram::Clear()
{
   m_counts.fill(0);
   m_gatedBlocks = 0;
}

float LoudnessHistogram::GetIntegratedLoudness() const
{
   if (m_gatedBlocks == 0)
      return kSilence;
   // Mean of the blocks over the absolute gate, which sets the relative gate 10 LU below
   double sum = 0.;
   for (int i = 0; i < kBinCount; i++)
      if (m_counts[i])
         sum += m_counts[i] * BinEnergy(i);
   const double relativeGate = kLoudnessOffset + 10. * log10(sum / static_cast<double>(m_gatedBlocks)) - 10.;
   // Mean of the blocks over the relative gate
   sum = 0.;
   uint64_t count = 0;
   for (int i = 0; i < kBinCount; i++)
      if (m_counts[i] && BinLoudness(i) >= relativeGate)
      {
         sum += m_counts[i] * BinEnergy(i);
         count += m_counts[i];
      }
   return count == 0 ? kSilence : static_cast<float>(kLoudnessOffset + 10. * log10(sum / static_cast<double>(count)));
}

string LoudnessHistogram::ToString() const
{
   string text;
   for (int i = 0; i < kBinCount; i++)
      if (m_counts[i])
      {
         if (!text.empty())
            text += ' ';
         text += std::to_string(i) + ':' + std::to_string(m_counts[i]);
      }
   return text;
}

LoudnessHistogram LoudnessHistogram::FromString(const string& text)
{
   LoudnessHistogram histogram;
   const char* pos = text.data();
   const char* const end = pos + text.size();
   while (pos < end)
   {
      while (pos < end && *pos == ' ')
         pos++;
      int bin = 0;
      uint32_t count = 0;
      auto res = std::from_chars(pos, end, bin);
      if (res.ec != std::errc() || res.ptr == end || *res.ptr != ':')
         break;
      res = std::from_chars(res.ptr + 1, end, count);
      if (res.ec != std::errc())
         break;
      pos = res.ptr;
      if (bin >= 0 && bin < kBinCount)
      {
         histogram.m_counts[bin] += count;
         histogram.m_gatedBlocks += count;
      }
   }
   return histogram;
}


void LoudnessMeter::Init(const unsigned int sampleRate, const unsigned int channels)
{
   m_sampleRate = sampleRate;
   m_channels = channels;
   m_subBlockFrames = sampleRate / 10;
   m_states.assign(channels, ChannelState());
   if (sampleRate != 0)
   {
      // The 2 filters of the K-weighting, from the analog prototypes that give the coefficients of BS.1770 at 48 kHz
      {
         const double f0 = 1681.974450955533, gain = 3.999843853973347, q = 0.7071752369554196;
         const double k = tan(M_PI * f0 / sampleRate);
         const double vh = pow(10., gain / 20.), vb = pow(vh, 0.4996667741545416);
         const double a0 = 1. + k / q + k * k;
         m_shelf = { (vh + vb * k / q + k * k) / a0, 2. * (k * k - vh) / a0, (vh - vb * k / q + k * k) / a0, 2. * (k * k - 1.) / a0, (1. - k / q + k * k) / a0 };
      }
      {
         const double f0 = 38.13547087602444, q = 0.5003270373238773;
         const double k = tan(M_PI * f0 / sampleRate);
         const double a0 = 1. + k / q + k * k;
         m_highpass = { 1., -2., 1., 2. * (k * k - 1.) / a0, (1. - k / q + k * k) / a0 };
      }
   }
   Clear();
}

void LoudnessMeter::Clear()
{
   for (auto& state : m_states)
      state = ChannelState();
   m_subBlockPos = 0;
   m_subBlockSum = 0.;
   m_subBlockCount = 0;
   m_histogram.Clear();
   m_peak = 0.f;
   m_frames = 0;
}

void LoudnessMeter::Process(const float* frames, const unsigned int frameCount, const float scale)
{
   if (m_subBlockFrames == 0 || m_channels == 0)
      return;
   m_frames += frameCount;
   float peak = 0.f;
   for (unsigned int i = 0; i < frameCount; i++)
   {
      for (unsigned int ch = 0; ch < m_channels; ch++)
      {
         const float sample = *frames++;
         peak = max(peak, fabsf(sample));
         ChannelState& state = m_states[ch];
         // Transposed direct form II
         const double x = static_cast<double>(sample) * scale;
         const double y = m_shelf.b0 * x + state.shelf[0];
         state.shelf[0] = m_shelf.b1 * x - m_shelf.a1 * y + state.shelf[1];
         state.shelf[1] = m_shelf.b2 * x - m_shelf.a2 * y;
         const double z = m_highpass.b0 * y + state.highpass[0];
         state.highpass[0] = m_highpass.b1 * y - m_highpass.a1 * z + state.highpass[1];
         state.highpass[1] = m_highpass.b2 * y - m_highpass.a2 * z;
         m_subBlockSum += z * z;
      }
      if (++m_subBlockPos == m_subBlockFrames)
      {
         m_subBlocks[m_subBlockCount % 4] = m_subBlockSum;
         m_subBlockCount++;
         m_subBlockPos = 0;
         m_subBlockSum = 0.;
         if (m_subBlockCount >= 4)
            m_histogram.AddBlock((m_subBlocks[0] + m_subBlocks[1] + m_subBlocks[2] + m_subBlocks[3]) / (4. * m_subBlockFrames));
      }
   }
   m_peak = max(m_peak, peak * scale);
   // A filter left with a denormal state would slow the audio thread down on some processors
   for (auto& state : m_states)
      for (double* const v : { &state.shelf[0], &state.shelf[1], &state.highpass[0], &state.highpass[1] })
         if (fabs(*v) < 1e-30)
            *v = 0.;
}

}
