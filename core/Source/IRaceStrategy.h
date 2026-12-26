#pragma once

#include <BWAPI.h>

namespace scai
{
class Runtime;
struct PlayerState;
struct Demand;

// Race-specialized runtime strategy interface (Strategy + Factory pattern).
// Shared macro/combat/plan logic lives in Runtime + Executor; race-native mechanics
// (SimCity vs Creep vs Pylon power, Terran repair/addons, Zerg larva/morphs, Protoss
// archon merge/ammo/observer, race unit micro) are encapsulated cleanly per race.
class IRaceStrategy
{
public:
  virtual ~IRaceStrategy() {}

  virtual const char* raceName() const = 0;
  virtual const char* aiName() const { return "Gemini Polaris v1.0"; }
  virtual void reset() {}

  // Additional equivalent morphed unit/building count to merge into base `type`
  // (e.g. Siege Mode -> Tank Mode; Lair/Hive -> Hatchery; Greater Spire -> Spire).
  virtual int countEquivalentUnits(const PlayerState& st, BWAPI::UnitType type, bool includePending) const = 0;

  // How many supply providers (Depot / Pylon / Overlord) may be in progress concurrently.
  virtual int maxConcurrentSupplyProviders(const Runtime& rt) const = 0;

  // Race-specific worker-train gate (e.g. Zerg Larva anti-starvation so Drones do not
  // consume 100% of shared Larvae when combat units are needed).
  virtual bool allowWorkerTrain(const Runtime& rt) const { (void)rt; return true; }

  // Race-specific non-worker structure construction (Terran addons, Zerg building morphs).
  virtual bool isSpecialBuildType(BWAPI::UnitType type) const = 0;
  virtual bool canBuildSpecial(const Runtime& rt, BWAPI::UnitType type) const = 0;
  virtual bool tryBuildSpecial(Runtime& rt, const Demand& d) = 0;
  virtual bool shouldFastRetryBuild(const Runtime& rt, const Demand& d) const { (void)rt; (void)d; return false; }

  // Race-specific non-standard unit production (Zerg Larva/unit morphs, Protoss Archon merge).
  virtual bool isSpecialTrainType(BWAPI::UnitType type) const = 0;
  virtual bool hasIdleSpecialProducer(const Runtime& rt, BWAPI::UnitType type) const = 0;
  virtual bool tryTrainSpecial(Runtime& rt, const Demand& d, int reserveM, int reserveG) = 0;

  // Race-specific near-base building placement (Terran SimCity, Zerg Creep, Protoss Pylon power).
  virtual BWAPI::TilePosition findBuildTile(const Runtime& rt, const BWAPI::TilePosition& base, BWAPI::UnitType type) = 0;

  // Periodic base maintenance (e.g. Terran resume abandoned construction & repair damaged buildings).
  virtual void maintainBase(Runtime& rt) = 0;

  // Periodic race-specific unit micro (Stim/Siege/Comsat, Lurker/Overlord, Carrier/Reaver/Observer/Storm).
  virtual void microSpecialUnits(Runtime& rt) = 0;
};
}  // namespace scai
