#pragma once

#include <map>

#include "IRaceStrategy.h"

namespace scai
{
// Terran race-specialized strategy:
//   - SimCity grid clustering (2x2 Depots, aligned Barracks, vertical Factory/Starport columns
//     with 2-tile right addon room, 2-tile avenues, anti-cliff ring).
//   - Addon construction (Comsat Station, Machine Shop, Control Tower) with 6-frame fast retry.
//   - Base maintenance: resume abandoned SCV construction & auto-repair damaged buildings.
//   - Unit micro: Comsat Scanner Sweep, Marine/Firebat Stim Packs, Siege Tank siege/unsiege.
class TerranStrategy : public IRaceStrategy
{
public:
  TerranStrategy();

  const char* raceName() const override { return "terran"; }
  void reset() override;

  int countEquivalentUnits(const PlayerState& st, BWAPI::UnitType type, bool includePending) const override;
  int maxConcurrentSupplyProviders(const Runtime& rt) const override;

  bool isSpecialBuildType(BWAPI::UnitType type) const override;
  bool canBuildSpecial(const Runtime& rt, BWAPI::UnitType type) const override;
  bool tryBuildSpecial(Runtime& rt, const Demand& d) override;
  bool shouldFastRetryBuild(const Runtime& rt, const Demand& d) const override;

  bool isSpecialTrainType(BWAPI::UnitType type) const override { (void)type; return false; }
  bool hasIdleSpecialProducer(const Runtime& rt, BWAPI::UnitType type) const override { (void)rt; (void)type; return false; }
  bool tryTrainSpecial(Runtime& rt, const Demand& d, int reserveM, int reserveG) override { (void)rt; (void)d; (void)reserveM; (void)reserveG; return false; }

  BWAPI::TilePosition findBuildTile(const Runtime& rt, const BWAPI::TilePosition& base, BWAPI::UnitType type) override;
  void maintainBase(Runtime& rt) override;
  void microSpecialUnits(Runtime& rt) override;

private:
  BWAPI::TilePosition findBunkerTile(const Runtime& rt) const;
  BWAPI::TilePosition findTurretTile(const Runtime& rt) const;
  void resumeAbandonedBuildings(Runtime& rt);
  void repairDamagedBuildings(Runtime& rt);
  void manageBunkers(Runtime& rt);
  void manageForwardFortification(Runtime& rt);
  void manageBasePerimeterMines(Runtime& rt);
  void manageForwardMines(Runtime& rt);
  void manageVultureMapControl(Runtime& rt);
  void microWraiths(Runtime& rt);
  void manageCombatRepairScvs(Runtime& rt);
  void microGhosts(Runtime& rt);
  void microBattlecruisers(Runtime& rt);
  void manageNukes(Runtime& rt);

  std::map<int, int> resumeTriedFrame_;
  std::map<int, int> repairTriedFrame_;
  std::map<int, int> bunkerLoadFrame_;
  std::map<int, int> bunkerUnloadFrame_;
  std::map<int, int> bunkerLastThreatFrame_;
  struct RememberedThreat { BWAPI::Position pos; int lastSeenFrame; int elev; };
  std::map<int, RememberedThreat> knownEnemyTanks_;
  BWAPI::Position activeScanPos_;
  int activeScanUntilFrame_;
  int lastHighGroundScanFrame_;
  int lastScanFrame_;
  int lastVesselOrderFrame_;
  int lastVesselSpellFrame_;
  int lastMineFrame_;
  int lastBaseMineFrame_;
  int lastForwardMineFrame_;
  int lastWraithOrderFrame_;
  size_t wraithPatrolIdx_;
  int lastVultureWingFrame_;
  size_t vulturePatrolIdx_;
  int vultureFlankDir_;
  int lastForwardFortFrame_;
  int lastCombatRepairFrame_;
  int lastGhostFrame_;
  int lastBcFrame_;
  int lastNukeFrame_;
  std::map<int, int> matrixTargetFrame_;
  std::map<int, int> yamatoCastFrame_;
  std::map<int, int> yamatoTargetFrame_;
};
}  // namespace scai
