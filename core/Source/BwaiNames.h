#pragma once

#include <set>
#include <string>

namespace scai
{
namespace bwai
{
// Name is for presentation only. The BWAPI player ID remains the key for
// orders, combat stats and movement, even if two slots run the same script.
struct Identity
{
  std::string name, race, originalName, aiIntro, aiVersion;
  bool computer = false;
  std::string displayName() const;
};

class Opening
{
public:
  static constexpr int lastFrame = 24 * 60;
  static constexpr int lineCount = 11, lineBytes = 218;
  void begin();
  bool identify(Identity& player, const std::string& message) const;
  bool readLine(int index, std::string& sender, std::string& message) const;
  void showName(int index, const Identity& player) const;

private:
  void loadIntros(const char* file);
  std::set<std::string> intros_;
  char* lines_ = nullptr;
};
}
}
