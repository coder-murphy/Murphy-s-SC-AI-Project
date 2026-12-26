#include "ScAiModule.h"

ScAiModule::ScAiModule()
{
}

ScAiModule::~ScAiModule()
{
}

void ScAiModule::onStart()
{
  runtime_.onStart();
}

void ScAiModule::onEnd(bool isWinner)
{
  runtime_.onEnd(isWinner);
}

void ScAiModule::onFrame()
{
  runtime_.onFrame();
}

void ScAiModule::onSendText(std::string text)
{
  runtime_.onSendText(text);
}

void ScAiModule::onReceiveText(BWAPI::Player player, std::string text)
{
  runtime_.onReceiveText(player, text);
}

void ScAiModule::onPlayerLeft(BWAPI::Player player)
{
  runtime_.onPlayerLeft(player);
}

void ScAiModule::onUnitDestroy(BWAPI::Unit unit)
{
  runtime_.onUnitDestroy(unit);
}
