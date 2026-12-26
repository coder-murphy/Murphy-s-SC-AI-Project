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
}
} // namespace protossProduction
} // namespace scai
