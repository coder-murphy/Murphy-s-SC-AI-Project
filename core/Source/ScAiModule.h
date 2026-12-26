#pragma once

#include <BWAPI.h>

#include "Runtime.h"

// BWAPI AI module entry: forwards callbacks to the block runtime.
class ScAiModule : public BWAPI::AIModule
{
public:
  ScAiModule();
  virtual ~ScAiModule();

  virtual void onStart() override;
  virtual void onEnd(bool isWinner) override;
  virtual void onFrame() override;
  virtual void onSendText(std::string text) override;
  virtual void onReceiveText(BWAPI::Player player, std::string text) override;
  virtual void onPlayerLeft(BWAPI::Player player) override;
  virtual void onUnitDestroy(BWAPI::Unit unit) override;

private:
  scai::Runtime runtime_;
};
