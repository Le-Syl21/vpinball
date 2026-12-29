// license:GPLv3+

#pragma once

#include "InGameUIPage.h"

namespace VPX::InGameUI
{

class AudioSettingsPage final : public InGameUIPage
{
public:
   AudioSettingsPage();

   void Open(bool isBackwardAnimation) override;

private:
   void BuildPage() override;

   bool m_lockVolume = true;
   // Applied when a table starts: the gains of a game are fixed
   bool m_pendingLoudness = false;
   float m_pendingLoudnessTarget = -28.f;
   vector<string> m_devices;
   vector<string> m_hapticDevices;
};

}
