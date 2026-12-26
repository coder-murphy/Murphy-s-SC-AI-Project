#pragma once

#include "Runtime.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace scai
{
// The merge command owns both Templars from the frame it is accepted, even
// before either unit reports ArchonWarp. Let the game bring the pair together.
class ProtossMerge
{
  using Unit = BWAPI::Unit;
  using Position = BWAPI::Position;
  using Pair = std::pair<Unit, Unit>;

  int first_ = -1, second_ = -1;
  int sent_ = -10000, nextClear_ = 0, expires_ = 0;
  int clears_ = 0;
  BWAPI::UnitType product_ = BWAPI::UnitTypes::None;
  std::pair<int, int> failed_{-1, -1};
  int avoidUntil_ = 0, cancelUntil_ = 0;

  static bool approaching(Unit u)
  {
    return u->getOrder() == BWAPI::Orders::ArchonWarp || u->getOrder() == BWAPI::Orders::DarkArchonMeld;
  }

  static bool mobile(Unit u)
  {
    return u && u->exists() && u->getPlayer() == BWAPI::Broodwar->self() && u->isCompleted() &&
           !u->isLoaded() && !u->isStasised() && !u->isMaelstrommed() && !u->isLockedDown() &&
           u->getPosition().isValid();
  }

  // A short, straight ground corridor. Moving units can yield along the
  // segment, but the landing space for a sidestep must actually be vacant.
  static bool clearPath(Unit u, Position end, bool sidestep)
  {
    if (!end.isValid()) return false;
    const auto start = u->getPosition();
    const auto t = u->getType();
    const auto nearby = BWAPI::Broodwar->getUnitsInRectangle(
        std::min(start.x, end.x) - t.dimensionLeft(), std::min(start.y, end.y) - t.dimensionUp(),
        std::max(start.x, end.x) + t.dimensionRight(), std::max(start.y, end.y) + t.dimensionDown());
    const int steps = std::max(1, int(std::ceil(start.getDistance(end) / 8)));
    for (int i = 1; i <= steps; ++i)
    {
      const auto p = start + (end - start) * i / steps;
      const Position tl(p.x - t.dimensionLeft(), p.y - t.dimensionUp());
      const Position br(p.x + t.dimensionRight(), p.y + t.dimensionDown());
      if (!tl.isValid() || !br.isValid()) return false;
      for (int y = tl.y / 8; y <= br.y / 8; ++y)
        for (int x = tl.x / 8; x <= br.x / 8; ++x)
          if (!BWAPI::Broodwar->isWalkable(x, y)) return false;
      for (auto v : nearby)
        if (v && v != u && v->exists() && !v->isFlying() && !v->isLoaded() && !v->isBurrowed() &&
            ((sidestep && i == steps) || v->getType().isBuilding() || v->getType().isResourceContainer()) &&
            v->getLeft() <= br.x && v->getRight() >= tl.x && v->getTop() <= br.y && v->getBottom() >= tl.y)
          return false;
    }
    return true;
  }

  // Move at most one unengaged fighter per check, straight out of the
  // corridor. The same short movement lock also keeps the squad from
  // immediately pulling it back into the gap.
  void makeRoom(Runtime& rt, Unit a, Unit b, int frame)
  {
    using namespace BWAPI::UnitTypes;
    const auto start = a->getPosition(), axis = b->getPosition() - start;
    const double length = axis.getLength();
    if (length < 40 || clears_ >= 4 || frame < nextClear_) return;
    nextClear_ = frame + 8;
    for (auto u : rt.bb().combatUnits)
    {
      if (!mobile(u) || u == a || u == b || rt.disengageUntil_.count(u->getID()) ||
          u->isAttacking() || u->isAttackFrame() || u->isStartingAttack() || u->isUnderAttack() ||
          u->isUnderStorm() || u->getOrder() == BWAPI::Orders::EnterTransport || !u->isInterruptible()) continue;
      const auto t = u->getType();
      if (t != Protoss_Zealot && t != Protoss_Dragoon && t != Protoss_Archon) continue;
      const auto delta = u->getPosition() - start;
      const double along = (axis.x * delta.x + axis.y * delta.y) / length;
      const double side = (axis.x * delta.y - axis.y * delta.x) / length;
      if (along <= 0 || along >= length || std::abs(side) > 14 + std::max(t.width(), t.height()) / 2) continue;
      for (int offset : {56, -56, 80, -80})
      {
        const double scale = ((side < 0 ? -offset : offset) - side) / length;
        const Position goal = u->getPosition() + Position(int(-axis.y * scale), int(axis.x * scale));
        if (!clearPath(u, goal, true)) continue;
        if (!rt.allowAction(ApmPriority::Standard)) return;
        if (!u->move(goal)) continue;
        rt.commitAction();
        rt.disengageUntil_[u->getID()] = frame + 30;
        ++clears_;
        return;
      }
    }
  }

  // Even after releasing our own locks, the game's approach order can
  // suppress squad moves. Cancel it as a group, allowing for a busy APM window.
  void cancelStalled(Runtime& rt, int frame)
  {
    BWAPI::Unitset stuck;
    for (int id : {failed_.first, failed_.second})
    {
      auto u = BWAPI::Broodwar->getUnit(id);
      if (mobile(u) && approaching(u) && u->getType() == product_.whatBuilds().first) stuck.insert(u);
    }
    if (!stuck.empty())
    {
      if (!rt.allowAction(ApmPriority::Critical) || !stuck.stop()) return;
      rt.commitAction();
    }
    cancelUntil_ = 0;
  }

public:
  bool busy(Unit u) const
  {
    return u->getID() == first_ || u->getID() == second_ || approaching(u) ||
           u->getOrder() == BWAPI::Orders::CompletingArchonSummon;
  }

  Pair pick(const Runtime& rt, BWAPI::UnitType product) const
  {
    const int frame = BWAPI::Broodwar->getFrameCount();
    auto self = BWAPI::Broodwar->self();
    if (!self || first_ >= 0 || frame < cancelUntil_ || frame - sent_ < 5 * 24) return {};
    const auto type = product.whatBuilds().first;
    std::vector<Unit> ready;
    Pair best{};
    double bestScore = 1e9;
    for (auto u : self->getUnits())
    {
      if (!u || !u->exists() || u->getType() != type || !mobile(u) || busy(u) || u->isHallucination() ||
          u->getOrder() == BWAPI::Orders::CastPsionicStorm || u->getOrder() == BWAPI::Orders::EnterTransport) continue;
      // Newly warped Templars have 50 energy. Save them and healthy casters
      // for Storm. A badly wounded Templar may still be rescued by a merge.
      if (rt.thuban_.active && product == BWAPI::UnitTypes::Protoss_Archon &&
          u->getEnergy() >= 50 && u->getHitPoints() + u->getShields() > 30) continue;
      const auto lock = rt.disengageUntil_.find(u->getID());
      if (lock != rt.disengageUntil_.end() && frame < lock->second) continue;
      for (auto v : ready)
      {
        const double distance = u->getPosition().getDistance(v->getPosition());
        if (distance > 8 * 32) continue;
        if (frame < avoidUntil_ && ((u->getID() == failed_.first && v->getID() == failed_.second) ||
                                    (u->getID() == failed_.second && v->getID() == failed_.first))) continue;
        const double score = distance + u->getEnergy() + v->getEnergy();
        if (score < bestScore && clearPath(u, v->getPosition(), false))
        {
          best = {u, v};
          bestScore = score;
        }
      }
      ready.push_back(u);
    }
    return best;
  }

  bool start(Runtime& rt, BWAPI::UnitType product)
  {
    const auto pair = pick(rt, product);
    if (!pair.first || !rt.allowAction(ApmPriority::Critical)) return false;
    sent_ = BWAPI::Broodwar->getFrameCount();
    const auto tech = product == BWAPI::UnitTypes::Protoss_Archon ?
                      BWAPI::TechTypes::Archon_Warp : BWAPI::TechTypes::Dark_Archon_Meld;
    if (!pair.first->useTech(tech, pair.second))
    {
      failed_ = {pair.first->getID(), pair.second->getID()};
      avoidUntil_ = sent_ + 10 * 24;
      rt.logLine("merge: rejected " + product.getName() + " " + BWAPI::Broodwar->getLastError().c_str());
      return false;
    }
    rt.commitAction();
    first_ = pair.first->getID();
    second_ = pair.second->getID();
    product_ = product;
    expires_ = sent_ + 6 * 24;
    nextClear_ = sent_ + 8;
    clears_ = 0;
    // Combat moves, focus fire and emergency retreats already honor these locks.
    rt.disengageUntil_[first_] = rt.disengageUntil_[second_] = expires_;
    rt.logLine("merge: start " + product.getName() + " " + std::to_string(first_) + "+" + std::to_string(second_));
    return true;
  }

  void tick(Runtime& rt, int frame)
  {
    if (frame < cancelUntil_) cancelStalled(rt, frame);
    if (first_ < 0) return;
    auto a = BWAPI::Broodwar->getUnit(first_), b = BWAPI::Broodwar->getUnit(second_);
    const auto warped = [&](Unit u) {
      return u && u->exists() && (u->getType() == product_ || u->getOrder() == BWAPI::Orders::CompletingArchonSummon);
    };
    const auto valid = [&](Unit u) { return mobile(u) && u->getType() == product_.whatBuilds().first; };
    const bool success = warped(a) || warped(b);
    const char* result;
    if (success) result = "warping";
    else if (!valid(a) || !valid(b)) result = "pair lost";
    else if (frame >= expires_) result = "timeout";
    else if (frame - sent_ > BWAPI::Broodwar->getLatencyFrames() + 12 &&
             !approaching(a) && !approaching(b)) result = "order lost";
    else
    {
      if (approaching(a) || approaching(b)) makeRoom(rt, a, b, frame);
      return;
    }

    if (!success)
    {
      failed_ = {first_, second_};
      avoidUntil_ = frame + 10 * 24;
      cancelUntil_ = frame + 2 * 24;
      cancelStalled(rt, frame);
    }
    rt.disengageUntil_.erase(first_);
    rt.disengageUntil_.erase(second_);
    first_ = second_ = -1;
    rt.logLine(std::string("merge: ") + result + " clears=" + std::to_string(clears_));
  }
};
} // namespace scai
