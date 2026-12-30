// license:GPLv3+

#pragma once

#include <optional>
#include <string_view>

namespace VPX
{

// The loudness of the sound of the PinMAME games, measured outside of VPX: each sound of a ROM recorded in PinMAME at
// the factory volume of the game, and all of them measured together (the catalog of rom2altsound, see
// tools/loudness-catalog.py). It is not the loudness of a game being played, which depends on what the game plays and
// how often, but it is close to it: Loudness starts from it on a table it never heard, when it is over the target
// (LoudnessNormalizer::SetKnownLevels).
struct RomLoudness
{
   float loudness; // LUFS
   float peak; // Highest true peak of its sounds (linear)
};

// rom is the name of a PinMAME set ('afm_113b'), in any case
std::optional<RomLoudness> FindRomLoudness(std::string_view rom);

}
