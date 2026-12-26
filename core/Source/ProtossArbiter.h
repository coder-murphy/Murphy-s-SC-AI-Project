#pragma once

#include "Runtime.h"
#include <algorithm>

namespace scai
{
namespace protossArbiter
{
using namespace BWAPI::UnitTypes;
using BWAPI::Position;
using BWAPI::Unit;
using Units = std::vector<Unit>;

// Save for one purchase at a time. Research can start while the first ship
// is in production. A training request must not idle the mineral-only queue.
inline void schedule(Runtime& rt, DemandSet& ds)
{
  const auto& b = rt.bb();
  const int bases = b.countDone(Protoss_Nexus);
  if (b.mode == "defend" || b.frame < b.homeAlertUntil || b.armySupply < 36 ||
      bases < 2 || (bases < 3 && b.seconds < 900) ||
      !b.countDone(Protoss_Stargate) || !b.countDone(Protoss_Templar_Archives) ||
      (ds.filled[ChTrain] && ds.slots[ChTrain].unit == Protoss_Corsair)) return;

  int pendingM, pendingG;
  rt.pendingBuildCost(pendingM, pendingG);
  const int gas = b.gas - pendingG;
  auto request = [&](DemandChannel ch, const Demand& d, int costM, int costG) {
    if (gas >= costG || b.gasWorkers > 0) rt.arbiterGasReserve_ = costG;
    if (gas < costG || b.minerals - pendingM < costM) return;
    ds.slots[ch] = d;
    ds.filled[ch] = true;
  };
  Demand d;
  if (!rt.countOwn(Protoss_Arbiter_Tribunal, true))
  {
    const auto& build = ds.slots[ChBuild];
    if (!b.workers || !rt.prereqsMet(Protoss_Arbiter_Tribunal) ||
        (ds.filled[ChBuild] && (build.unit == Protoss_Pylon || build.unit == Protoss_Assimilator))) return;
    d.kind = DemandKind::BuildStructure;
    d.unit = Protoss_Arbiter_Tribunal;
    d.label = "buildBuilding:" + d.unit.getName();
    if (!rt.isBuildLabelCoolingDown(d.label))
      request(ChBuild, d, d.unit.mineralPrice(), d.unit.gasPrice());
    return;
  }
  if (!b.countDone(Protoss_Arbiter_Tribunal)) return;

  const int ships = b.countAll(Protoss_Arbiter);
  if (ships > 0 && (!b.hasTech(BWAPI::TechTypes::Recall) || !b.hasTech(BWAPI::TechTypes::Stasis_Field)))
  {
    const auto tech = !b.hasTech(BWAPI::TechTypes::Stasis_Field) ?
                      BWAPI::TechTypes::Stasis_Field : BWAPI::TechTypes::Recall;
    if (!b.isResearchingTech(tech))
      for (auto u : BWAPI::Broodwar->self()->getUnits())
      {
        if (!u || !u->exists() || u->getType() != Protoss_Arbiter_Tribunal ||
            !u->isCompleted() || !u->isPowered() || !u->isIdle()) continue;
        d.kind = DemandKind::Research;
        d.tech = tech;
        d.label = "research:" + tech.getName();
        request(ChResearch, d, tech.mineralPrice(), tech.gasPrice());
        return;
      }
  }

  const int target = bases >= 3 && b.seconds >= 1200 && b.armySupply >= 60 ? 5 : 4;
  if (ships >= target || b.supplyLeft * 2 < Protoss_Arbiter.supplyRequired() ||
      !rt.prereqsMet(Protoss_Arbiter) || !rt.hasIdleProducerFor(Protoss_Arbiter) ||
      (ds.filled[ChTrain] && ds.slots[ChTrain].unit == Protoss_Observer && !b.countAll(Protoss_Observer))) return;
  d.kind = DemandKind::TrainUnit;
  d.unit = Protoss_Arbiter;
  d.label = "trainUnit:" + d.unit.getName();
  request(ChTrain, d, d.unit.mineralPrice(), d.unit.gasPrice());
}

struct State
{
  int caster = -1;
  int nextCast = 0;
  int nextRecall = 0;
};

inline Position stasisTarget(const Runtime& rt, Unit ship, const Units& enemies, const Units& friends)
{
  Position best = BWAPI::Positions::None;
  int score = 0;
  for (auto e : enemies)
  {
    const auto p = e->getPosition();
    if (e->getType().isBuilding() || e->getType().isWorker() ||
        ship->getPosition().getDistance(p) > BWAPI::WeaponTypes::Stasis_Field.maxRange()) continue;
    if (BWAPI::Broodwar->getFrameCount() - rt.stormFrame_ < 72 && rt.stormPos_.isValid() &&
        rt.stormPos_.getDistance(p) < 4 * 32) continue;
    // Leave a margin for friendly units moving into the field during latency.
    bool safe = true;
    for (auto u : friends)
      if (u->getDistance(p) < 3 * 32 || (u->getOrder() == BWAPI::Orders::CastPsionicStorm &&
          u->getOrderTargetPosition().getDistance(p) < 4 * 32)) { safe = false; break; }
    if (!safe) continue;
    int hits = 0, supply = 0;
    for (auto other : enemies)
    {
      if (other->getPosition().getDistance(p) > 48) continue;
      if (other->isUnderStorm()) { safe = false; break; }
      const auto t = other->getType();
      if (t.isBuilding() || t.isWorker() || !t.supplyRequired()) continue;
      ++hits;
      supply += t.supplyRequired();
    }
    if (!safe || (hits < 3 && !(hits == 2 && supply >= 12)) || supply < 6) continue;
    if (supply + hits > score) { score = supply + hits; best = p; }
  }
  return best;
}

// Recall targets the *source*. The caster is the landing zone. Use a
// conservative subset of the radius for the count, and a wider exclusion
// zone to protect workers, guards and transport operations.
inline Position recallSource(const Runtime& rt, Unit ship, const Units& troops, const Units& enemies, bool defending)
{
  const auto& b = rt.bb();
  const auto land = ship->getPosition();
  if (b.ownDepotPos.empty() || ship->isUnderAttack() || ship->isUnderStorm()) return BWAPI::Positions::None;
  const auto main = b.selfBase.isValid() ? Position(b.selfBase) + Position(64, 48) : b.ownDepotPos.front();
  if (defending)
  {
    if (!b.homeAlertPos.isValid() || land.getDistance(b.homeAlertPos) > 14 * 32) return BWAPI::Positions::None;
  }
  else if (b.order.kind != "attack" || rt.strikePhase_ == StrikePhase::Retreat ||
           land.getDistance(main) < 24 * 32 ||
           std::none_of(troops.begin(), troops.end(), [&](Unit u) { return u->getDistance(land) < 7 * 32; }))
    return BWAPI::Positions::None;
  for (auto e : enemies)
    if (e->getDistance(land) < 6 * 32 || e->isInWeaponRange(ship)) return BWAPI::Positions::None;
  int open = 0;
  const BWAPI::WalkPosition center(land);
  for (int y = -8; y <= 8; y += 4)
    for (int x = -8; x <= 8; x += 4)
      if (BWAPI::Broodwar->isWalkable(center.x + x, center.y + y)) ++open;
  if (open < 21 || !BWAPI::Broodwar->isWalkable(center)) return BWAPI::Positions::None;
  for (auto u : BWAPI::Broodwar->getUnitsInRadius(land, 48))
    if (u && (u->getType().isBuilding() || u->getType().isResourceContainer())) return BWAPI::Positions::None;

  Position best = BWAPI::Positions::None;
  int most = 2;
  for (auto lead : troops)
  {
    const auto p = lead->getPosition();
    if (p.getDistance(land) < 22 * 32) continue;
    if (defending && std::any_of(b.ownDepotPos.begin(), b.ownDepotPos.end(),
        [&](Position depot) { return p.getDistance(depot) < 14 * 32; })) continue;
    if (!defending && (!rt.strikeSquadIds_.count(lead->getID()) ||
        p.getDistance(main) + 12 * 32 >= land.getDistance(main))) continue;
    int n = 0;
    for (auto u : troops)
      if (p.getDistance(u->getPosition()) <= 64) ++n;
    if (n <= most) continue;
    bool safe = true;
    for (auto u : BWAPI::Broodwar->self()->getUnits())
    {
      if (!u || !u->exists() || u->isLoaded() || u->getType().isBuilding() || u->getDistance(p) > 96) continue;
      if (u->getType().isWorker() || u->getType() == Protoss_Shuttle || u->getType() == Protoss_Reaver ||
          (!defending && (!rt.strikeSquadIds_.count(u->getID()) || u->isUnderAttack())))
      { safe = false; break; }
    }
    if (safe) { most = n; best = p; }
  }
  return best;
}

inline void micro(Runtime& rt, State& state, int frame)
{
  const auto& b = rt.bb();
  if (frame % 8 || !b.countDone(Protoss_Arbiter)) return;
  const auto self = BWAPI::Broodwar->self();
  const bool defending = frame < b.homeAlertUntil && b.homeAlertPos.isValid();
  Units ships, troops, friends, enemies;
  auto mobile = [](Unit u) {
    return u && u->exists() && !u->isLoaded() && !u->getType().isBuilding() && u->getPosition().isValid();
  };
  for (auto u : self->getUnits())
  {
    if (!mobile(u)) continue;
    friends.push_back(u);
    if (u->getType() == Protoss_Arbiter && u->isCompleted() && !u->isHallucination() &&
        !u->isStasised() && !u->isLockedDown() && !u->isMaelstrommed()) ships.push_back(u);
  }
  if (ships.empty()) return;
  for (auto ally : BWAPI::Broodwar->allies())
    if (ally && ally != self && !ally->isObserver())
      for (auto u : ally->getUnits()) if (mobile(u)) friends.push_back(u);
  for (auto e : BWAPI::Broodwar->enemies())
    if (e && !e->isDefeated())
      for (auto u : e->getUnits())
        if (u && u->exists() && u->isVisible() && u->getPosition().isValid() && !u->isLoaded() &&
            !u->isInvincible() && !u->isStasised() && !u->isHallucination()) enemies.push_back(u);
  for (auto u : b.combatUnits)
    if (mobile(u) && !u->isFlying() && !u->isStasised() && !u->isHallucination() &&
        u->getType() != Protoss_Reaver && u->getType().groundWeapon() != BWAPI::WeaponTypes::None)
      troops.push_back(u);

  // Attach ships to actual soldiers rather than a centroid that can be in
  // the river. Spread coverage along the column and keep a recall post at home.
  const auto home = rt.homeGuardPos_.isValid() ? rt.homeGuardPos_ :
                    (b.ownDepotPos.empty() ? BWAPI::Positions::None : b.ownDepotPos.front());
  const auto center = defending ? b.homeAlertPos : (b.armyCenterValid ? b.armyCenter : home);
  std::sort(ships.begin(), ships.end(), [](Unit a, Unit c) { return a->getID() < c->getID(); });
  std::vector<Position> covered;
  for (size_t i = 0; i < ships.size(); ++i)
  {
    const auto ship = ships[i];
    if ((ship->getID() == state.caster && frame < state.nextCast) ||
        ship->getOrder() == BWAPI::Orders::CastRecall || ship->getOrder() == BWAPI::Orders::CastStasisField) continue;
    const auto stasis = BWAPI::TechTypes::Stasis_Field;
    const auto recall = BWAPI::TechTypes::Recall;
    auto cast = [&](BWAPI::TechType tech, Position p) {
      if (!p.isValid() || !rt.allowAction(ApmPriority::Critical) || !ship->useTech(tech, p)) return false;
      rt.commitAction();
      state.caster = ship->getID();
      state.nextCast = frame + 40;
      if (tech == recall) state.nextRecall = frame + 240;
      rt.recordEvent("cmd: " + tech.getName() + " at (" + std::to_string(p.x / 32) + "," +
                     std::to_string(p.y / 32) + ") by Arbiter#" + std::to_string(ship->getID()));
      return true;
    };
    if (frame >= state.nextCast)
    {
      if (b.hasTech(stasis) && ship->getEnergy() >= stasis.energyCost() &&
          cast(stasis, stasisTarget(rt, ship, enemies, friends))) continue;
      if (frame >= state.nextRecall && b.hasTech(recall) && ship->getEnergy() >= recall.energyCost() &&
          cast(recall, recallSource(rt, ship, troops, enemies, defending))) continue;
    }

    const bool danger = ship->isUnderAttack() || ship->isUnderStorm();
    Position goal = home;
    if (!danger && (i != 3 || defending))
    {
      double best = 1e9;
      for (auto u : troops)
      {
        if (!defending && !rt.strikeSquadIds_.empty() && !rt.strikeSquadIds_.count(u->getID())) continue;
        const auto p = u->getPosition();
        double score = p.getDistance(center);
        for (auto other : covered)
          score += std::max(0.0, 6 * 32 - p.getDistance(other)) * 1.5;
        if (score < best) { best = score; goal = p; }
      }
      if (defending && best > 10 * 32) goal = b.homeAlertPos;
    }
    if (!goal.isValid()) continue;
    covered.push_back(goal);
    if (ship->getOrder() == BWAPI::Orders::Move)
    {
      if (ship->getOrderTargetPosition().getDistance(goal) <= 2 * 32) continue;
    }
    else if (ship->getDistance(goal) <= 2 * 32) continue;
    if (rt.allowAction(danger ? ApmPriority::Critical : ApmPriority::Micro) && ship->move(goal)) rt.commitAction();
  }
}
} // namespace protossArbiter
} // namespace scai
