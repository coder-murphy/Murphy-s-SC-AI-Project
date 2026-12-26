#pragma once

#include "Runtime.h"

namespace scai
{
namespace protossProduction
{
using namespace BWAPI::UnitTypes;

inline void train(DemandSet& ds, BWAPI::UnitType type)
{
  auto& d = ds.slots[ChTrain];
  d = Demand();
  d.kind = DemandKind::TrainUnit;
  d.unit = type;
  d.label = "trainUnit:" + type.getName();
  ds.filled[ChTrain] = true;
}

// Save for one ready producer at a time. The train channel remains free for
// mineral-only purchases until the next gas payment can actually be made.
inline void schedule(Runtime& rt, DemandSet& ds)
{
  const auto& b = rt.bb();
  const int corsairs = b.countAll(Protoss_Corsair);
  const int airGoal = b.enemyHasZerg && b.recentMutalisks ? std::min(12, std::max(8, 6 + b.recentMutalisks / 2)) : 0;
  const bool drop = b.countDone(Protoss_Nexus) >= 2 && b.countDone(Protoss_Observer) &&
                    b.countAll(Protoss_Shuttle) && !b.countAll(Protoss_Reaver);
  BWAPI::UnitType next = None;
  if (corsairs < airGoal && rt.hasIdleProducerFor(Protoss_Corsair) && rt.prereqsMet(Protoss_Corsair))
    next = Protoss_Corsair;
  else if (drop && rt.hasIdleProducerFor(Protoss_Reaver) && rt.prereqsMet(Protoss_Reaver))
    next = Protoss_Reaver;
  if (next == None || b.supplyLeft < next.supplyRequired() * 0.5) return;
  rt.priorityProduction_ = next;
  int pendingM, pendingG;
  rt.pendingBuildCost(pendingM, pendingG);
  if (b.minerals - pendingM >= next.mineralPrice() && b.gas - pendingG >= next.gasPrice())
    train(ds, next);
}

// Time recovery from the low point of a collapse, not the first build-up.
inline void trackRebuild(Runtime& rt)
{
  auto& s = rt.thuban_;
  const auto& b = rt.bb();
  const int supply = int(b.armySupply);
  if (s.fielded100 && supply <= 40 && (s.rebuildSince < 0 || supply < s.lowSupply))
  {
    s.lowSupply = supply;
    s.rebuildSince = b.frame;
  }
  if (supply < 100) return;
  if (s.rebuildSince >= 0)
    rt.logLine("Thuban: rebuild " + std::to_string(s.lowSupply) + " -> 100 in " +
               std::to_string((b.frame - s.rebuildSince) / 24) + "s");
  s.fielded100 = true;
  s.rebuildSince = -1;
}

inline void updateFleet(Runtime& rt, int minerals, int gas)
{
  auto& s = rt.thuban_;
  const auto& b = rt.bb();
  if (b.seconds < 720 || b.countDone(Protoss_Nexus) < 2) return;
  int aa = 0;
  for (auto enemy : BWAPI::Broodwar->enemies())
    if (enemy && !enemy->isDefeated())
      for (auto u : enemy->getUnits())
      {
        if (!u || !u->exists() || !u->isVisible() || !u->isCompleted() || u->isHallucination()) continue;
        const auto t = u->getType();
        if (t == Zerg_Scourge) aa += 3;
        else if (t == Zerg_Hydralisk || t == Terran_Goliath || t == Protoss_Corsair) aa += 2;
        else if (t == Terran_Bunker || t == Protoss_Carrier) aa += 4;
        else if (t.airWeapon() != BWAPI::WeaponTypes::None)
          aa += t.isBuilding() ? 3 : std::max(1, t.supplyRequired() / 2);
      }
  if (aa >= 16)
  {
    if (s.fleet && b.frame >= s.heavyAAUntil) rt.logLine("Thuban: pausing carriers for heavy anti-air");
    s.heavyAAUntil = b.frame + 45 * 24;
  }
  if (s.fleet || b.frame < s.heavyAAUntil || gas < 1200 || minerals < 1200 ||
      b.armySupply < 36 || b.countDone(Protoss_Gateway) < 8 || b.threatLevel >= 3) return;
  bool detour = false;
  if (b.selfBase.isValid() && b.enemyBase.isValid())
  {
    const int ground = rt.groundDistTiles(b.enemyBase, 4, 3);
    const double direct = b.selfBase.getDistance(b.enemyBase);
    detour = ground > direct * 1.45 + 8 || (ground < 0 && rt.groundDistTiles(b.selfBase, 4, 3) >= 0);
  }
  if (!detour && (gas < 1800 || b.seconds < 900)) return;
  s.fleet = true;
  rt.logLine(detour ? "Thuban: carriers for ground detour" : "Thuban: carriers for surplus gas");
}

// Only grow after a sustained surplus. At max supply pre-build replacement
// capacity; otherwise idle or unpowered Gateways need work before more gates.
inline void scale(Runtime& rt, DemandSet& ds)
{
  const auto& b = rt.bb();
  auto& s = rt.thuban_;
  trackRebuild(rt);
  int pendingM, pendingG;
  rt.pendingBuildCost(pendingM, pendingG);
  const int minerals = b.minerals - pendingM, gas = b.gas - pendingG;
  const int done = b.countDone(Protoss_Gateway), gates = rt.countOwn(Protoss_Gateway, true);
  const int tier = minerals >= 6000 ? 20 : minerals >= 4500 ? 18 :
                   minerals >= 3000 ? 16 : minerals >= 1500 ? 12 : 0;
  int busy = 0, powered = 0;
  if (tier > gates && done >= 5)
    for (auto u : BWAPI::Broodwar->self()->getUnits())
      if (u && u->exists() && u->getType() == Protoss_Gateway && u->isCompleted() && u->isPowered())
      {
        ++powered;
        if (u->isTraining() || !u->getTrainingQueue().empty()) ++busy;
      }
  const bool banked = b.supplyTotal >= 192 && b.supplyUsed >= 185 && minerals >= 3000;
  if (tier <= gates || done < 5 || powered * 4 < done * 3 || (!banked && busy * 4 < done * 3))
    s.pressureSince = -1;
  else if (s.pressureSince < 0) s.pressureSince = b.frame;
  if (s.pressureSince >= 0 && b.frame - s.pressureSince >= 4 * 24 && tier > s.gateTarget)
  {
    s.gateTarget = tier;
    rt.logLine("Thuban: Gateway target " + std::to_string(tier) + " busy=" +
               std::to_string(busy) + "/" + std::to_string(done));
  }
  if (tier == 0) s.gateTarget = 0;
  if (done < 5 || !b.workers) return;
  updateFleet(rt, minerals, gas);
  const bool fleet = s.fleet && b.frame >= s.heavyAAUntil && b.threatLevel < 3 &&
                     b.countDone(Protoss_Nexus) >= 2 && b.armySupply >= 30;
  const auto queued = ds.slots[ChTrain].unit;
  if (fleet && b.countDone(Protoss_Fleet_Beacon) && b.countAll(Protoss_Carrier) < 6 &&
      minerals >= 700 && gas >= 400 + rt.arbiterGasReserve_ && b.supplyLeft >= 6 &&
      rt.priorityProduction_ == None && queued != Protoss_Arbiter && queued != Protoss_Observer &&
      queued != Protoss_Archon && rt.hasIdleProducerFor(Protoss_Carrier) && rt.prereqsMet(Protoss_Carrier))
  {
    rt.priorityProduction_ = Protoss_Carrier;
    train(ds, Protoss_Carrier);
  }

  auto& d = ds.slots[ChBuild];
  if (ds.filled[ChBuild] && d.unit != Protoss_Gateway && d.unit != Protoss_Photon_Cannon) return;
  auto build = [&](BWAPI::UnitType type, int target) {
    const std::string label = "buildBuilding:" + type.getName();
    if (rt.countOwn(type, true) >= target || rt.isBuildLabelCoolingDown(label) ||
        !rt.prereqsMet(type) || minerals < type.mineralPrice() || gas < type.gasPrice()) return false;
    d = Demand();
    d.kind = DemandKind::BuildStructure;
    d.unit = type;
    d.label = label;
    ds.filled[ChBuild] = true;
    return true;
  };
  if (s.pressureSince >= 0 && gates - done < 2 &&
      build(Protoss_Gateway, std::min(tier, s.gateTarget))) return;
  if (gas < 800 || minerals < 600 || b.countDone(Protoss_Nexus) < 2) return;
  if (fleet && b.countDone(Protoss_Stargate) && build(Protoss_Fleet_Beacon, 1)) return;
  if (b.countDone(Protoss_Robotics_Facility) && build(Protoss_Robotics_Facility, 2)) return;
  if (fleet || b.enemyHasZerg || b.countAll(Protoss_Arbiter_Tribunal))
    build(Protoss_Stargate, fleet || b.recentMutalisks ? 3 : 2);
}

inline void balanceGround(Runtime& rt, DemandSet& ds)
{
  const auto& b = rt.bb();
  const auto queued = ds.slots[ChTrain].unit;
  const auto gasGoal = rt.priorityProduction_;
  const int reserve = gasGoal != None ? gasGoal.gasPrice() : rt.arbiterGasReserve_;
  const bool waiting = reserve && ds.filled[ChTrain] && queued != gasGoal && queued != Protoss_Arbiter &&
                       queued.gasPrice() > 0 && b.gas < reserve + queued.gasPrice();
  const bool lowGas = b.minerals >= 400 && b.minerals > 3 * b.gas;
  const int dragoons = b.countAll(Protoss_Dragoon);
  const int zealots = b.countAll(Protoss_Zealot);
  // Keep a ranged core. Aim for 3:2 on mineral-heavy maps, 1:1 against Mutalisks.
  const int target = b.recentMutalisks ? dragoons : (3 * dragoons + 1) / 2;
  const bool rebalance = lowGas && dragoons >= 4 && zealots < target &&
                         (!ds.filled[ChTrain] || queued == Protoss_Dragoon);
  if ((waiting || rebalance) && b.minerals >= 100 && b.supplyLeft >= 2 &&
      rt.hasIdleProducerFor(Protoss_Zealot)) train(ds, Protoss_Zealot);
  // The normal composition quotas need not leave rich-map reinforcements idle.
  if (!ds.filled[ChTrain] && b.countDone(Protoss_Gateway) >= 5 && b.minerals >= 500 &&
      b.supplyLeft >= 2 && rt.hasIdleProducerFor(Protoss_Zealot))
    train(ds, b.gas >= reserve + 50 && (!lowGas || zealots >= target) && rt.prereqsMet(Protoss_Dragoon)
              ? Protoss_Dragoon : Protoss_Zealot);
}
} // namespace protossProduction
} // namespace scai
