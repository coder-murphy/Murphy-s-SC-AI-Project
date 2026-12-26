#pragma once

#include "PlacementUtil.h"

namespace scai
{
namespace protossDrop
{
using BWAPI::Position;
using BWAPI::Unit;
using namespace BWAPI::UnitTypes;

// Stay with a real concentration of fighters. A column spanning a bridge
// can have its arithmetic centre in water or far behind the engagement.
inline Position escortPoint(const Runtime& rt)
{
  const auto& b = rt.bb();
  const bool alert = b.frame < b.homeAlertUntil && b.homeAlertPos.isValid();
  Position best = alert ? b.homeAlertPos : (b.armyCenterValid ? b.armyCenter : rt.homeGuardPos_);
  if (!best.isValid() && b.selfBase.isValid()) best = placement::baseCenter(b.selfBase);
  std::vector<Unit> line;
  for (Unit u : b.combatUnits)
    if (u && u->exists() && !u->isFlying() && !u->isLoaded() && u->getPosition().isValid() &&
        u->getType().groundWeapon() != BWAPI::WeaponTypes::None) line.push_back(u);
  double highest = -1e9;
  for (Unit u : line)
  {
    double score = u->isAttacking() || u->isUnderAttack() ? 4.0 : 0.0;
    if (alert) score -= u->getDistance(b.homeAlertPos) / 32.0;
    else if (rt.strikeSquadIds_.count(u->getID())) score += 12;
    for (Unit f : line)
      if (u->getDistance(f) <= 7 * 32) score += 1;
    if (score > highest) { highest = score; best = u->getPosition(); }
  }
  return best;
}

struct Hazard { Position pos; int range; };

inline bool clearFlight(Position from, Position to, const std::vector<Hazard>& aa)
{
  for (const auto& h : aa)
    if (to.getDistance(h.pos) <= h.range ||
        placement::pointNearSegment(h.pos.x, h.pos.y, from.x, from.y, to.x, to.y, h.range)) return false;
  return true;
}

// Approach from the friendly side. Avoid dropping on cliffs, occupied
// tiles or a different bank from the target, where the Scarab cannot hit.
inline Position landing(Runtime& rt, Unit shuttle, Position escort, Unit target, const std::vector<Hazard>& aa,
                        Position reserved = BWAPI::Positions::None)
{
  const Position from = shuttle->getPosition();
  const Position centre = target ? target->getPosition() : escort;
  const int mw = BWAPI::Broodwar->mapWidth(), mh = BWAPI::Broodwar->mapHeight();
  Position best = BWAPI::Positions::None;
  double bestScore = 1e9;
  for (int radius : {7, 5})
    for (int i = 0; i < 16; ++i)
    {
      const double a = i * 3.14159265 / 8;
      const int r = (target ? radius : radius - 4) * 32;
      const Position point = centre + Position(int(r * std::cos(a)), int(r * std::sin(a)));
      if (!point.isValid()) continue;
      const BWAPI::TilePosition tile(point);
      const auto p = placement::tileToCenter(tile, 1, 1);
      const double score = p.getDistance(escort) + 0.45 * p.getDistance(from) + (7 - radius) * 24;
      if (score >= bestScore || p.getDistance(escort) > 8 * 32 || (reserved.isValid() && p.getDistance(reserved) < 64) ||
          !placement::isTileFullyWalkable(tile.x, tile.y, mw, mh) || !clearFlight(from, p, aa) ||
          (target && !rt.groundRoute_.direct(p, centre))) continue;
      bool occupied = false;
      for (auto u : BWAPI::Broodwar->getUnitsOnTile(tile))
        if (u && u->exists() && !u->isFlying()) { occupied = true; break; }
      if (!occupied) { best = p; bestScore = score; }
    }
  return best;
}

inline void command(Runtime& rt, Runtime::DropTeam& team, Unit reaver, Unit shuttle, Position escort,
                    const std::vector<Unit>& ground, const std::vector<Hazard>& aa, Position& reserved)
{
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame < team.nextFrame) return;
  const bool loaded = reaver->isLoaded();
  const bool armed = reaver->getScarabCount() > 0;
  Unit target = nullptr;
  int best = -1;
  for (Unit e : ground)
  {
    if (!loaded && (reaver->getDistance(e) > 8 * 32 ||
                    !rt.groundRoute_.direct(reaver->getPosition(), e->getPosition()))) continue;
    int score = e->getType().isBuilding() ? 0 : 2;
    if (e->isSieged() || e->getType() == Protoss_High_Templar || e->getType() == Protoss_Reaver) score += 3;
    if (!loaded && reaver->getOrderTarget() == e) score += 2;
    for (Unit other : ground)
      if (!other->getType().isBuilding() && other->getDistance(e) <= 48) ++score;
    if (score > best) { best = score; target = e; }
  }

  // Keep firing through the cooldown when protected. Lift under pressure
  // between shots, when the front moves away, or during a withdrawal.
  const bool retreat = rt.strikePhase_ == StrikePhase::Retreat;
  const bool exposed = !loaded && (reaver->isUnderStorm() || (reaver->isUnderAttack() &&
      (reaver->getGroundWeaponCooldown() > 8 || reaver->getShields() < 30)));
  const bool lift = !loaded && (exposed || (armed && (!target || retreat)));
  if (!loaded && !reaver->isStartingAttack() && !reaver->isAttackFrame())
  {
    if ((!lift || !shuttle) && armed && target && reaver->getGroundWeaponCooldown() == 0 &&
        reaver->getOrderTarget() != target && rt.allowAction(ApmPriority::Standard) && reaver->attack(target))
      rt.commitAction();
    else if (!shuttle && !target && reaver->getDistance(escort) > 5 * 32 &&
             (reaver->isIdle() || reaver->getOrderTargetPosition().getDistance(escort) > 5 * 32) &&
             rt.allowAction(ApmPriority::Micro) && reaver->attack(escort)) rt.commitAction();
  }
  if (!shuttle) return;
  const Position from = shuttle->getPosition();
  const bool danger = shuttle->isUnderAttack() || shuttle->isUnderStorm() || !clearFlight(from, from, aa);
  if (!danger && loaded && frame - shuttle->getLastCommandFrame() < 36 &&
      (shuttle->getOrder() == BWAPI::Orders::MoveUnload || shuttle->getOrder() == BWAPI::Orders::Unload)) return;
  Position goal = loaded ? escort : reaver->getPosition();
  if (!danger && loaded && frame >= team.readyFrame && (!armed || (target && !retreat)))
  {
    const Position pad = landing(rt, shuttle, escort, armed ? target : nullptr, aa, reserved);
    if (pad.isValid())
    {
      goal = pad;
      reserved = pad;
      if (from.getDistance(pad) <= 2 * 32)
      {
        if (rt.allowAction(ApmPriority::Standard) && shuttle->unloadAll(pad))
        {
          rt.commitAction();
          team.nextFrame = frame + 12;
          rt.recordEvent("cmd: Reaver drop at (" + std::to_string(pad.x / 32) + "," + std::to_string(pad.y / 32) + ")");
        }
        return;
      }
    }
  }
  if (!danger && lift && shuttle->getDistance(reaver) <= 2 * 32 && clearFlight(from, goal, aa) &&
      !reaver->isStartingAttack() && !reaver->isAttackFrame())
  {
    if (shuttle->getOrderTarget() != reaver && rt.allowAction(ApmPriority::Critical) && shuttle->load(reaver))
    {
      rt.commitAction();
      team.readyFrame = frame + (exposed ? 36 : 12);
      team.nextFrame = frame + 12;
      rt.recordEvent("cmd: Shuttle pickup Reaver");
    }
    return;
  }

  // Route around visible anti-air. Sample short alternatives so a Shuttle
  // under fire can exit a threat circle without flying into the next one.
  if (danger || !clearFlight(from, goal, aa))
  {
    if (danger && rt.bb().selfBase.isValid()) goal = placement::baseCenter(rt.bb().selfBase);
    Position bestPos = from;
    double cost = danger ? 1e9 : from.getDistance(goal) + 96;
    for (int i = 0; i < 12; ++i)
    {
      const double a = i * 3.14159265 / 6;
      Position p = from + Position(int(192 * std::cos(a)), int(192 * std::sin(a)));
      if (!p.isValid() || (!danger && !clearFlight(from, p, aa))) continue;
      double score = p.getDistance(goal);
      for (const auto& h : aa)
      {
        score += 4 * std::max(0.0, h.range + 96.0 - p.getDistance(h.pos));
        score += 2 * std::max(0.0, h.range - ((from + p) / 2).getDistance(h.pos));
      }
      if (score < cost) { cost = score; bestPos = p; }
    }
    goal = bestPos;
  }
  const auto last = shuttle->getOrderTargetPosition();
  if (from.getDistance(goal) < 32 || (shuttle->isMoving() && last.isValid() && last.getDistance(goal) < 48)) return;
  if (rt.allowAction(danger ? ApmPriority::Critical : ApmPriority::Standard) && shuttle->move(goal)) rt.commitAction();
}

inline void tick(Runtime& rt, int rescueShuttleId)
{
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame < rt.thuban_.nextDropCheck) return;
  rt.thuban_.nextDropCheck = frame + 8;
  std::vector<Unit> reavers, empty;
  for (Unit u : BWAPI::Broodwar->self()->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    if (u->getType() == Protoss_Reaver) reavers.push_back(u);
    if (u->getType() == Protoss_Shuttle && u->getID() != rescueShuttleId &&
        u->getLoadedUnits().empty()) empty.push_back(u);
  }
  for (auto& team : rt.drops_)
    if (std::none_of(reavers.begin(), reavers.end(), [&](Unit u){ return u->getID() == team.reaver; }))
      team = {};
  if (reavers.empty()) return;
  const Position escort = escortPoint(rt);
  if (!escort.isValid()) return;
  std::vector<Unit> ground;
  std::vector<Hazard> aa;
  for (auto enemy : BWAPI::Broodwar->enemies())
  {
    if (!enemy || enemy->isDefeated()) continue;
    for (Unit e : enemy->getUnits())
    {
      if (!e || !e->exists() || !e->getPosition().isValid() || e->isStasised()) continue;
      const auto type = e->getType();
      if (!e->isFlying() && !e->isInvincible() && e->isDetected() && e->getDistance(escort) <= 14 * 32)
        ground.push_back(e);
      if (!e->isCompleted()) continue;
      const auto weapon = type.airWeapon();
      int range = weapon == BWAPI::WeaponTypes::None ? 0 : enemy->weaponMaxRange(weapon);
      if (type == Terran_Bunker) range = 6 * 32;
      if (type == Protoss_Carrier) range = 8 * 32;
      if (type == Zerg_Scourge) range = 4 * 32;
      if (range > 0) aa.push_back({e->getPosition(), range + type.width() / 2 + 32});
    }
  }

  // Preserve both assignments before allocating replacements. A lost Shuttle
  // leaves its Reaver fighting on foot instead of stealing its partner's ride.
  Position reserved = BWAPI::Positions::None;
  std::set<int> used;
  for (int i = 0; i < 2; ++i)
  {
    auto& team = rt.drops_[i];
    const auto& other = rt.drops_[1-i];
    Unit reaver = nullptr;
    for (Unit u : reavers)
      if (u->getID() != other.reaver && (team.reaver < 0 || team.reaver == u->getID())) { reaver = u; break; }
    if (!reaver) continue;
    team.reaver = reaver->getID();
    Unit shuttle = reaver->getTransport();
    if (!shuttle)
      for (Unit u : empty)
      {
        if (u->getID() == other.shuttle || used.count(u->getID())) continue;
        if (!shuttle || u->getDistance(reaver) < shuttle->getDistance(reaver)) shuttle = u;
        if (team.shuttle == u->getID()) { shuttle = u; break; }
      }
    if (shuttle && (shuttle->getID() == rescueShuttleId || !used.insert(shuttle->getID()).second)) continue;
    team.shuttle = shuttle ? shuttle->getID() : -1;
    command(rt, team, reaver, shuttle, escort, ground, aa, reserved);
  }
}
} // namespace protossDrop
} // namespace scai
