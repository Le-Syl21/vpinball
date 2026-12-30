// license:GPLv3+

#include "core/stdafx.h"
#include "LoudnessCatalog.h"

namespace VPX
{

namespace
{
   struct Entry
   {
      std::string_view rom;
      int16_t loudness; // LUFS x 10
      int16_t peak; // dBTP x 10
   };

   constexpr Entry kEntries[] = {
#include "LoudnessCatalog.inc"
   };
}

std::optional<RomLoudness> FindRomLoudness(const std::string_view rom)
{
   string name(rom);
   std::ranges::transform(name, name.begin(), [](const unsigned char c) { return static_cast<char>(tolower(c)); });
   const auto it = std::ranges::lower_bound(kEntries, std::string_view(name), {}, &Entry::rom);
   if (it == std::end(kEntries) || it->rom != name)
      return std::nullopt;
   return RomLoudness { 0.1f * static_cast<float>(it->loudness), powf(10.f, static_cast<float>(it->peak) / 200.f) };
}

}
