#pragma once

#include "PlacementUtil.h"
#include "ProtossDefense.h"

namespace scai
{
void issueBatchedCombatMove(Runtime&, const std::vector<BWAPI::Unit>&, const BWAPI::Position&, bool);

namespace protossGround
{
using namespace BWAPI::UnitTypes;
using BWAPI::Position;
using BWAPI::Unit;
using Force = std::vector<Unit>;

inline bool groundThreat(Unit u)
{
  const auto t = u->getType();
  if (t.isWorker()) return u->isAttacking();
  return t.groundWeapon() != BWAPI::WeaponTypes::None || t == Protoss_High_Templar ||
         t == Protoss_Reaver || t == Protoss_Carrier || t == Terran_Bunker || t == Zerg_Defiler;
}

inline bool lineUnit(Unit u)
{
  const auto t = u->getType();
  return !u->isFlying() && (t.groundWeapon() != BWAPI::WeaponTypes::None || t == Protoss_Reaver);
}

// A passing Overlord must not steer the ground wave. Stay on the same
// contact while it remains useful, unless a closer threat takes priority.
inline Position contact(Runtime& rt, Position center)
{
  Unit best = nullptr;
  int score = 100000;
  for (auto e : BWAPI::Broodwar->enemies())
    if (e && !e->isDefeated())
      for (auto u : e->getUnits())
      {
        if (!u || !u->exists() || u->isInvincible() || u->isStasised() || u->isFlying() ||
            !u->getPosition().isValid() || !u->isDetected()) continue;
        const int distance = int(center.getDistance(u->getPosition()));
        if (distance > 18 * 32 || !rt.groundRoute_.direct(center, u->getPosition())) continue;
        const int value = distance - (groundThreat(u) ? 5 * 32 : 0) -
                          (rt.strikeContactId_ == u->getID() ? 4 * 32 : 0);
        if (value < score) { best = u; score = value; }
      }
  rt.strikeContactId_ = best ? best->getID() : -1;
  return best ? best->getPosition() : BWAPI::Positions::None;
}

// Only retarget ready ranged units that don't already have a shot. Allocate
// a volley across wounded targets without pulling units out of formation.
inline void focusFire(Runtime& rt)
{
  if (rt.bb().visibleEnemyPos.empty() || rt.strikePhase_ == StrikePhase::Retreat) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  Force targets;
  for (auto e : BWAPI::Broodwar->enemies())
    if (e && !e->isDefeated())
      for (auto u : e->getUnits())
        if (u && u->exists() && u->isDetected() && !u->isInvincible() && !u->isStasised() &&
            u->getPosition().isValid() && groundThreat(u)) targets.push_back(u);
  if (targets.empty()) return;
  std::map<Unit, BWAPI::Unitset> shots;
  std::map<Unit, int> damage;
  for (Unit u : rt.bb().combatUnits)
  {
    if (!u || !u->exists() || u->isLoaded() || u->isStasised() ||
        (u->getType() != Protoss_Dragoon && u->getType() != Protoss_Archon) ||
        u->isAttackFrame() || u->isStartingAttack() || u->getOrder() == BWAPI::Orders::Move ||
        u->getGroundWeaponCooldown() > 2 || u->getAirWeaponCooldown() > 2) continue;
    const auto lock = rt.disengageUntil_.find(u->getID());
    if (lock != rt.disengageUntil_.end() && frame < lock->second) continue;
    if (frame - u->getLastCommandFrame() < 8 &&
        u->getLastCommand().getType() == BWAPI::UnitCommandTypes::Move) continue;
    const auto old = u->getOrderTarget();
    if (old && old->exists() && !old->isStasised() && u->isInWeaponRange(old) && groundThreat(old)) continue;
    Unit best = nullptr;
    int score = 100000;
    for (auto target : targets)
    {
      if (!u->isInWeaponRange(target)) continue;
      const int health = target->getHitPoints() + target->getShields() - damage[target];
      if (health <= 0) continue;
      const auto type = target->getType();
      const int value = health + u->getDistance(target) / 4 -
          ((target->isSieged() || type == Protoss_Reaver || type == Protoss_High_Templar ||
            type == Zerg_Lurker || type == Zerg_Defiler) ? 150 : 0);
      if (value < score) { score = value; best = target; }
    }
    if (!best || best == old || shots[best].size() >= 12) continue;
    shots[best].insert(u);
    damage[best] += u->getType().groundWeapon().damageAmount();
  }
  for (auto& volley : shots)
  {
    if (!rt.allowAction(ApmPriority::Standard)) break;
    if (volley.second.attack(volley.first)) rt.commitAction();
  }
}

// Reserve real ground fighters before forming either the launch or reinforcement wave.
// Keep the same fighters whenever possible; casters and aircraft cannot fill the quota.
inline Force takeGuard(Runtime& rt, Force& field, Position goal, double quota)
{
  Force guards;
  while (quota > 0 && !field.empty())
  {
    auto best = field.end();
    double score = 1e9;
    for (auto it = field.begin(); it != field.end(); ++it)
    {
      Unit u = *it;
      if (!lineUnit(u)) continue;
      const double cost = u->getDistance(goal) + (rt.strikeSquadIds_.count(u->getID()) ? 8 * 32 : 0)
                          + (rt.thuban_.relief.count(u->getID()) ? 10000 : 0)
                          - (guards.empty() && u->getType() == Protoss_Dragoon ? 6 * 32 : 0);
      if (cost < score) { best = it; score = cost; }
    }
    if (best == field.end()) break;
    quota -= (*best)->getType().supplyRequired() * 0.5;
    guards.push_back(*best);
    field.erase(best);
  }
  return guards;
}

inline void rally(Runtime& rt, const Force& units, Position goal, bool contact)
{
  Force returning, fighting;
  for (Unit u : units)
  {
    const int distance = u->getDistance(goal);
    const auto oldGoal = u->getOrderTargetPosition();
    const bool leaving = (u->getOrder() == BWAPI::Orders::AttackMove || u->getOrder() == BWAPI::Orders::Move) &&
                         oldGoal.isValid() && oldGoal.getDistance(goal) > 6 * 32;
    // Break an existing AttackUnit lock on the far side of the map; switch
    // back to attack-move as soon as the defenders approach the engagement.
    if (distance > 11 * 32) returning.push_back(u);
    else if (contact || leaving || distance > 4 * 32) fighting.push_back(u);
  }
  issueBatchedCombatMove(rt, returning, goal, true);
  issueBatchedCombatMove(rt, fighting, goal, false);
}

struct Post
{
  Position depot;
  Position goal;
  double pressure = 0;
  int nearest = 22 * 32 + 1;
};

inline void defend(Runtime& rt, Force& army, Position guard)
{
  const auto& b = rt.bb();
  const Position main = placement::baseCenter(b.selfBase);
  std::vector<Post> posts;
  for (auto p : b.ownDepotPos) posts.push_back({p, p});
  if (posts.empty()) posts.push_back({main, main});
  for (auto enemy : BWAPI::Broodwar->enemies())
  {
    if (!enemy || enemy->isDefeated()) continue;
    for (auto u : enemy->getUnits())
    {
      if (!u || !u->exists() || !u->getPosition().isValid()) continue;
      const auto t = u->getType();
      if (!groundThreat(u) && t != Terran_Dropship && t != Protoss_Shuttle) continue;
      auto& post = *std::min_element(posts.begin(), posts.end(), [&](const Post& a, const Post& c) {
        return u->getDistance(a.depot) < u->getDistance(c.depot);
      });
      const int d = u->getDistance(post.depot);
      if (d > (t.isBuilding() ? 10 : 22) * 32) continue;
      post.pressure += std::max(1.0, t.supplyRequired() * 0.5) * (d < 9 * 32 ? 2 : 1);
      if (d < post.nearest)
      {
        post.nearest = d;
        post.goal = u->getPosition();
      }
    }
  }
  if (b.frame < b.homeAlertUntil && b.homeAlertPos.isValid())
  {
    auto& post = *std::min_element(posts.begin(), posts.end(), [&](const Post& a, const Post& c) {
      return a.depot.getDistance(b.homeAlertPos) < c.depot.getDistance(b.homeAlertPos);
    });
    if (!post.pressure) post.goal = b.homeAlertPos;
    post.pressure += 2;
  }
  std::sort(posts.begin(), posts.end(), [](const Post& a, const Post& c) { return a.pressure > c.pressure; });
  if (posts.front().pressure == 0)
  {
    if (posts.size() > 1 && b.armySupply >= 8)
      rally(rt, takeGuard(rt, army, main, std::min(8.0, b.armySupply / 4)), main, false);
    rally(rt, army, guard.isValid() ? guard : main, false);
    return;
  }

  // A drop in the main must not pull the entire natural defense away from a second attack.
  double pressure = 0;
  for (const auto& post : posts) pressure += post.pressure;
  for (size_t i = 1; i < posts.size() && posts[i].pressure > 0; ++i)
    rally(rt, takeGuard(rt, army, posts[i].goal, b.armySupply * posts[i].pressure / pressure), posts[i].goal, true);
  rally(rt, army, posts.front().goal, true);
}

inline double stationGuards(Runtime& rt, Force& field, Position guard)
{
  const auto& b = rt.bb();
  const auto main = placement::baseCenter(b.selfBase);
  const bool expanded = b.ownDepotPos.size() >= 2;
  double quota = expanded ? std::min(16.0, std::max(8.0, b.armySupply * 0.25)) : 4.0;
  if (expanded && b.threatLevel < 3 && b.frame >= b.homeAlertUntil && b.seconds - b.lastDamagedSelf > 20)
  {
    const auto second = protossDefense::natural(rt);
    if (second.isValid())
    {
      const protossDefense::Battery line(rt, second);
      if (line.finishedCannons >= 5 && line.unpowered.empty())
        quota = b.recentMutalisks || !b.countDone(Protoss_Observer) ? 8 : (line.finishedCannons >= 6 ? 4 : 6);
    }
  }
  const double rearQuota = expanded && quota <= 6 ? 2 : 4;
  auto rear = takeGuard(rt, field, main, rearQuota);
  auto front = expanded ? takeGuard(rt, field, guard, quota - rearQuota) : Force{};
  rally(rt, rear, main, false);
  rally(rt, front, guard, false);
  double held = 0;
  for (const auto* group : {&rear, &front})
    for (Unit u : *group) held += u->getType().supplyRequired() * 0.5;
  return held;
}

// Automatic relief is a local assignment, not a change of the main objective.
// Keep the same volunteers while the alarm lasts and replace casualties from
// the reserve before peeling anyone off the advancing column.
inline double sendRelief(Runtime& rt, Force& field)
{
  const auto& b = rt.bb();
  auto& prior = rt.thuban_.relief;
  if (!rt.thuban_.active || !b.allyExists || b.playerOrder != "none" || b.threatLevel >= 3 ||
      b.frame < b.homeAlertUntil || b.seconds - b.lastDamagedAlly > 16 || !b.lastDamagedAllyPosValid ||
      !b.lastDamagedAllyPos.isValid())
  {
    prior.clear();
    return 0;
  }
  const auto goal = b.lastDamagedAllyPos;
  double pressure = 0, available = 0;
  for (auto e : BWAPI::Broodwar->enemies())
    if (e && !e->isDefeated())
      for (auto u : e->getUnits())
        if (u && u->exists() && u->getDistance(goal) <= 14 * 32 && groundThreat(u))
          pressure += std::max(1.0, u->getType().supplyRequired() * 0.5);
  Force ranked;
  for (Unit u : field)
  {
    if (!lineUnit(u)) continue;
    available += u->getType().supplyRequired() * 0.5;
    if (rt.strikeSquadIds_.count(u->getID()) && (u->isAttacking() || u->isUnderAttack())) continue;
    ranked.push_back(u);
  }
  const double keep = b.mode == "attack" ? 14.0 : 4.0;
  const double quota = std::min(available - keep, std::min(6 + rt.thuban_.support * 0.2, 8 + pressure));
  auto cost = [&](Unit u) {
    return u->getDistance(goal) - (prior.count(u->getID()) ? 30000 : 0)
           + (rt.strikeSquadIds_.count(u->getID()) ? 16 * 32 : 0)
           - (u->getType() == Protoss_Dragoon ? 4 * 32 : 0);
  };
  std::sort(ranked.begin(), ranked.end(), [&](Unit a, Unit c) { return cost(a) < cost(c); });
  const bool fresh = prior.empty();
  prior.clear();
  Force rescue;
  double sent = 0;
  for (Unit u : ranked)
  {
    const double size = u->getType().supplyRequired() * 0.5;
    if (sent + size > quota) continue;
    prior.insert(u->getID());
    rescue.push_back(u);
    sent += size;
  }
  field.erase(std::remove_if(field.begin(), field.end(), [&](Unit u) { return prior.count(u->getID()); }), field.end());
  if (fresh && sent) rt.recordEvent("squad: ally relief " + std::to_string(int(sent)) + " supply");
  rally(rt, rescue, goal, true);
  return sent;
}

// Test actual lines of retreat. Do not aim through a cliff or at the center of a cannon.
inline Position escapeStep(Position from, Position cover, const Force& threats)
{
  static const int directions[][2] = {
    {5,0},{5,2},{4,4},{2,5},{0,5},{-2,5},{-4,4},{-5,2},
    {-5,0},{-5,-2},{-4,-4},{-2,-5},{0,-5},{2,-5},{4,-4},{5,-2}
  };
  const int mw = BWAPI::Broodwar->mapWidth(), mh = BWAPI::Broodwar->mapHeight();
  Position best = BWAPI::Positions::None;
  double bestScore = -1e9;
  for (const auto& d : directions)
  {
    const Position p = from + Position(d[0] * 32, d[1] * 32);
    if (!p.isValid()) continue;
    bool blocked = false;
    for (int step = 1; step <= 5 && !blocked; ++step)
    {
      const BWAPI::TilePosition t(from + (p - from) * step / 5);
      if (!placement::isTileFullyWalkable(t.x, t.y, mw, mh)) { blocked = true; break; }
      for (auto obstacle : BWAPI::Broodwar->getUnitsOnTile(t))
        if (obstacle && obstacle->exists() && !obstacle->isFlying() &&
            (obstacle->getType().isBuilding() || obstacle->getType().isResourceContainer())) { blocked = true; break; }
    }
    if (blocked) continue;
    double score = (from.getDistance(cover) - p.getDistance(cover)) * 0.7;
    for (auto enemy : threats)
    {
      const double dist = enemy->getDistance(p);
      score -= std::max(0.0, 6 * 32 - dist);
      score -= std::max(0, 3 * 32 - enemy->getDistance((from + p) / 2));
    }
    if (score > bestScore) { bestScore = score; best = p; }
  }
  return best;
}

inline void disengage(Runtime& rt)
{
  const int frame = BWAPI::Broodwar->getFrameCount();
  auto& cooldown = rt.disengageUntil_;
  // After breaking contact, allow a volley or a regroup order before stepping back again.
  for (auto it = cooldown.begin(); it != cooldown.end(); )
    if (it->second + 60 <= frame) it = cooldown.erase(it); else ++it;
  const auto& b = rt.bb();
  if (b.combatUnits.empty() || b.visibleEnemyPos.empty()) return;
  Force enemies, cannons, allies;
  for (auto e : BWAPI::Broodwar->enemies())
    if (e && !e->isDefeated())
      for (auto u : e->getUnits())
        if (u && u->exists() && !u->isStasised() && u->getPosition().isValid() && groundThreat(u)) enemies.push_back(u);
  if (enemies.empty()) return;
  for (auto ally : BWAPI::Broodwar->allies())
    if (ally && ally != BWAPI::Broodwar->self() && !ally->isDefeated() && !ally->isObserver())
      for (auto u : ally->getUnits())
        if (u && u->exists() && u->isCompleted() && !u->isLoaded() && !u->getType().isWorker() &&
            u->getType().supplyRequired() > 0 && groundThreat(u)) allies.push_back(u);
  for (auto u : BWAPI::Broodwar->self()->getUnits())
    if (u && u->exists() && u->getType() == Protoss_Photon_Cannon && u->isCompleted() && u->isPowered())
      cannons.push_back(u);

  // Evaluate local groups, not the total army including reinforcements still at home.
  std::set<int> checked;
  for (Unit lead : b.combatUnits)
  {
    if (!lead || !lead->exists() || lead->isLoaded() || lead->isFlying() ||
        checked.count(lead->getID()) || cooldown.count(lead->getID())) continue;
    const Position center = lead->getPosition();
    Force threats;
    double hostile = 0, friendly = 0;
    bool surrounded = false, close = false;
    for (auto e : enemies)
    {
      const int dist = e->getDistance(center);
      if (dist > 9 * 32) continue;
      if (!e->isFlying() && e->getType().groundWeapon() != BWAPI::WeaponTypes::None &&
          !e->isInWeaponRange(lead) && !rt.groundRoute_.direct(center, e->getPosition())) continue;
      if (dist <= 5 * 32 || lead->isUnderAttack()) close = true;
      const Position a = e->getPosition() - center;
      for (auto other : threats)
      {
        const Position c = other->getPosition() - center;
        if (a.x * c.x + a.y * c.y < -0.5 * a.getLength() * c.getLength()) { surrounded = true; break; }
      }
      threats.push_back(e);
      hostile += e->getType().isBuilding() ? 3.0 : std::max(0.5, e->getType().supplyRequired() * 0.5);
    }
    if (!close) continue;
    Force exposed;
    for (auto u : allies)
      if (u->getDistance(center) <= 8 * 32) friendly += u->getType().supplyRequired() * 0.5;
    for (Unit u : b.combatUnits)
    {
      if (!u || !u->exists() || u->isLoaded() || u->isFlying() || u->getDistance(center) > 8 * 32) continue;
      if (lineUnit(u)) friendly += u->getType().supplyRequired() * 0.5;
      if (u->getDistance(center) > 4 * 32) continue;
      checked.insert(u->getID());
      if (!cooldown.count(u->getID()) && !u->isAttackFrame() && !u->isStartingAttack() &&
          u->getOrder() != BWAPI::Orders::CastPsionicStorm && u->getOrder() != BWAPI::Orders::CompletingArchonSummon &&
          u->getOrder() != BWAPI::Orders::ArchonWarp && u->getOrder() != BWAPI::Orders::DarkArchonMeld)
        exposed.push_back(u);
    }
    Position cover = placement::baseCenter(b.selfBase);
    for (auto depot : b.ownDepotPos)
      if (depot.getDistance(center) < cover.getDistance(center)) cover = depot;
    double nearest = 18 * 32;
    for (auto cannon : cannons)
    {
      const int dist = cannon->getDistance(center);
      if (dist <= 6 * 32) friendly += 3;
      if (dist < nearest) { nearest = dist; cover = cannon->getPosition(); }
    }
    if (exposed.empty() || hostile < 2 || (hostile <= friendly * 1.35 &&
        !(surrounded && hostile >= friendly * 0.9))) continue;
    Position step = escapeStep(center, cover, threats);
    if (!step.isValid()) continue;
    BWAPI::Unitset group;
    for (auto u : exposed)
    {
      // Do not trade a ready volley for a move order, or pull healthy
      // Zealots off their melee targets while they screen the Dragoons.
      const auto enemy = u->getOrderTarget();
      if (enemy && enemy->exists() && !enemy->isStasised() && u->isInWeaponRange(enemy) &&
          !u->isUnderStorm() && u->getShields() > 10 &&
          (u->getType() == Protoss_Zealot || u->getGroundWeaponCooldown() <= 4)) continue;
      if (u->getDistance(step) >= 2 * 32) group.insert(u);
      if (group.size() == 12) break;
    }
    if (!group.empty() && rt.allowAction(ApmPriority::Critical) && group.move(step))
    {
      rt.commitAction();
      for (auto u : group) cooldown[u->getID()] = frame + 30;
      rt.recordEvent(surrounded ? "protoss: break encirclement" : "protoss: fall back to cover");
    }
  }
}
} // namespace protossGround
} // namespace scai
