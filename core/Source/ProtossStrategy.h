#pragma once

#include "IRaceStrategy.h"
#include "ProtossArbiter.h"
#include "ProtossMerge.h"

#include <map>

namespace scai
{
// Protoss race-specialized strategy:
//   - Compact production blocks, corner infill and ground-unit outlets.
//   - Rescue of stranded Probes with a Shuttle.
//   - Archon / Dark Archon 2-Templar merge production.
//   - Corsair interception / evasion, Observer screens, Carrier and Reaver ammo,
//     High Templar auto Psionic Storm on enemy clusters.
class ProtossStrategy : public IRaceStrategy
{
public:
  const char* raceName() const override { return "protoss"; }
  const char* aiName() const override { return "GPT Thuban v1.0"; }
  void reset() override;

  int countEquivalentUnits(const PlayerState& st, BWAPI::UnitType type, bool includePending) const override { (void)st; (void)type; (void)includePending; return 0; }
  int maxConcurrentSupplyProviders(const Runtime& rt) const override;

  bool isSpecialBuildType(BWAPI::UnitType type) const override { (void)type; return false; }
  bool canBuildSpecial(const Runtime& rt, BWAPI::UnitType type) const override { (void)rt; (void)type; return false; }
  bool tryBuildSpecial(Runtime& rt, const Demand& d) override { (void)rt; (void)d; return false; }

  bool isSpecialTrainType(BWAPI::UnitType type) const override;
  bool hasIdleSpecialProducer(const Runtime& rt, BWAPI::UnitType type) const override;
  bool tryTrainSpecial(Runtime& rt, const Demand& d, int reserveM, int reserveG) override;

  BWAPI::TilePosition findBuildTile(const Runtime& rt, const BWAPI::TilePosition& base, BWAPI::UnitType type) override;
  void maintainBase(Runtime& rt) override;
  void microSpecialUnits(Runtime& rt) override;

private:
  struct ProbeWatch { BWAPI::Position position; int since; };
  std::map<int, ProbeWatch> probeWatch_;
  int rescueShuttleId_ = -1;
  int rescueSince_ = 0;
  bool pickedUp_ = false;
  ProtossMerge merge_;
  struct Flight
  {
    int health = -1;
    int evadeUntil = 0;
    bool evadePending = false;
    int lastTurn = -1000;
    int seen = 0;
  };
  std::map<int, Flight> flights_;
  protossArbiter::State arbiters_;
  void microAir(Runtime& rt, const BWAPI::Unitset& aircraft, int frame);
};
}  // namespace scai
