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
   bool m_loudness = false;
   float m_loudnessTarget = -28.f;
   unsigned int m_resetNotifId = 0;
   vector<string> m_devices;
   vector<string> m_hapticDevices;
};

}
