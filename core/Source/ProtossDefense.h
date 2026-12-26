#pragma once

#include "PlacementUtil.h"

namespace scai
{
namespace protossDefense
{
using namespace BWAPI::UnitTypes;

inline bool isDefense(const Demand& d)
{
  return d.label.compare(0, 15, "naturalDefense:") == 0;
}

inline bool isLocal(const Demand& d)
{
  return isDefense(d) && d.unit != Protoss_Forge;
}

// Use the nearest actual expansion by ground route, including a warping Nexus.
// A queued expansion may still be cancelled or sent to another mineral patch.
inline BWAPI::TilePosition natural(const Runtime& rt)
{
  const auto& b = rt.bb();
  auto best = BWAPI::TilePositions::None;
  if (b.countAll(Protoss_Nexus) < 2 || !b.selfBase.isValid()) return best;
  double nearest = 1e9;
  for (auto u : BWAPI::Broodwar->self()->getUnits())
  {
    if (!u || !u->exists() || u->getType() != Protoss_Nexus) continue;
    const auto tile = u->getTilePosition();
    if (!tile.isValid() || placement::tileDist(tile, b.selfBase) < 6) continue;
    const int ground = rt.groundDistTiles(tile, 4, 3);
    const double distance = ground >= 0 ? ground : 10000 + placement::tileDist(tile, b.selfBase);
    if (distance < nearest) { nearest = distance; best = tile; }
  }
  return best;
}

// Give each structure to its nearest Nexus, including when two bases are
// close enough for their ranges to overlap. The same test gates placement.
inline bool local(const PlayerState& b, BWAPI::Position center, BWAPI::Position p, int radius = 10)
{
  const double distance = center.getDistance(p);
  if (distance > radius * 32) return false;
  for (const auto& other : b.ownDepotPos)
    if (other != center && other.getDistance(p) <= distance) return false;
  return true;
}

// Fastest maps can have several geysers at each Nexus. Global refinery totals
// alone do not tell us whether a new expansion has any gas income.
inline BWAPI::TilePosition geyserAt(const Runtime& rt, BWAPI::TilePosition base)
{
  const auto center = placement::baseCenter(base);
  const int level = BWAPI::Broodwar->getGroundHeight(base.x + 1, base.y + 1) / 2;
  auto best = BWAPI::TilePositions::None;
  double nearest = 1e9;
  for (auto g : BWAPI::Broodwar->getStaticGeysers())
  {
    if (!g || !g->exists() || g->getType() != Resource_Vespene_Geyser || g->getResources() <= 0) continue;
    const auto tile = g->getTilePosition();
    const double distance = center.getDistance(g->getPosition());
    if (distance >= nearest || !tile.isValid() || !local(rt.bb(), center, g->getPosition(), 12)) continue;
    if (BWAPI::Broodwar->getGroundHeight(tile) / 2 != level ||
        !placement::placementReady(rt, tile, Protoss_Assimilator, true)) continue;
    nearest = distance;
    best = tile;
  }
  return best;
}

inline bool scheduleGas(Runtime& rt, DemandSet& ds, int freeMinerals)
{
  const auto& b = rt.bb();
  const int total = rt.countOwn(Protoss_Assimilator, true);
  if (total >= 6 || rt.isBuildLabelCoolingDown("ensureGas")) return false;
  const bool extra = freeMinerals >= 1000 && b.gas * 3 < freeMinerals &&
                     b.workers >= (total + 1) * 5 && total == b.countDone(Protoss_Assimilator);
  int fewest = extra ? 2 : 1;
  auto best = BWAPI::TilePositions::None;
  const auto& units = BWAPI::Broodwar->self()->getUnits();
  for (auto nexus : units)
  {
    if (!nexus || !nexus->exists() || !nexus->isCompleted() || nexus->getType() != Protoss_Nexus) continue;
    const auto base = nexus->getTilePosition();
    if (!base.isValid()) continue;
    int count = 0;
    for (auto u : units)
      if (u && u->exists() && u->getType() == Protoss_Assimilator &&
          local(b, nexus->getPosition(), u->getPosition(), 12)) ++count;
    for (const auto& p : rt.pendingBuilds_)
      if (p.type == Protoss_Assimilator && local(b, nexus->getPosition(), placement::tileToCenter(p.tile, 4, 2), 12))
        ++count;
    if (count >= fewest || !geyserAt(rt, base).isValid()) continue;
    best = base;
    fewest = count;
    if (!count) break;
  }
  if (!best.isValid() || !rt.prereqsMet(Protoss_Assimilator)) return false;
  Demand d;
  d.kind = DemandKind::BuildStructure;
  d.unit = Protoss_Assimilator;
  d.base = best;
  d.placement = BuildPlacement::Geyser;
  d.label = "ensureGas";
  ds.slots[ChBuild] = d;
  ds.filled[ChBuild] = true;
  return true;
}

struct Battery
{
  std::vector<BWAPI::Position> pylons, cannons, unpowered;
  int poweredPylons = 0, startedCannons = 0, finishedCannons = 0;

  Battery(const Runtime& rt, BWAPI::TilePosition base)
  {
    const auto center = placement::baseCenter(base);
    auto add = [&](BWAPI::UnitType type, BWAPI::TilePosition t, bool done, bool powered) {
      if (type != Protoss_Pylon && type != Protoss_Photon_Cannon) return;
      const auto pos = placement::tileToCenter(t, 2, 2);
      if (!local(rt.bb(), center, pos)) return;
      if (type == Protoss_Pylon)
      {
        pylons.push_back(pos);
        if (done) ++poweredPylons;
      }
      else
      {
        cannons.push_back(pos);
        if (done) ++finishedCannons;
        if (done && !powered) unpowered.push_back(pos);
      }
    };
    for (auto u : BWAPI::Broodwar->self()->getUnits())
      if (u && u->exists() && (u->getType() == Protoss_Pylon || u->getType() == Protoss_Photon_Cannon))
        add(u->getType(), u->getTilePosition(), u->isCompleted(), u->isPowered());
    startedCannons = static_cast<int>(cannons.size());
    for (const auto& p : rt.pendingBuilds_) add(p.type, p.tile, false, false);
  }
};

// A main-base cannon cannot cover the natural. Count the first pair only
// once placed, and let a mineral-rich single base or a blocked site recover.
inline bool waitingForCannons(Runtime& rt)
{
  const auto base = natural(rt);
  if (!base.isValid())
  {
    if (rt.countOwn(Protoss_Nexus, true) >= 2) return true;  // Probe still travelling.
    return rt.bb().minerals < 600 && (rt.bb().seconds < 480 || !rt.bb().expansionSites.empty());
  }
  if (rt.bb().minerals >= 600 && (rt.isBuildLabelCoolingDown("naturalDefense:Protoss_Pylon") ||
                                rt.isBuildLabelCoolingDown("naturalDefense:Protoss_Photon_Cannon"))) return false;
  return Battery(rt, base).startedCannons < 2;
}

// Keep the opening's original labels for the natural. A failed site at a
// different base should only cool down requests for that particular base.
inline std::string defenseLabel(BWAPI::UnitType type, BWAPI::TilePosition base, BWAPI::TilePosition second)
{
  std::string label = "naturalDefense:" + type.getName();
  if (base != second && type != Protoss_Forge)
    label += ":" + std::to_string(base.x) + "," + std::to_string(base.y);
  return label;
}

inline void offerDefense(Runtime& rt, BWAPI::TilePosition base, BWAPI::TilePosition second,
                         int target, Demand& best, int& bestCount)
{
  const auto& b = rt.bb();
  const Battery line(rt, base);
  const int count = static_cast<int>(line.cannons.size());
  const bool restore = !line.unpowered.empty();
  const int priority = restore ? -1 : count;
  if (priority >= bestCount || (count >= target && !restore)) return;

  // Get two guns started together. Then let the production tree spend while
  // each additional gun warps in. A second Pylon covers the opposite flank.
  if (count >= 2 && !restore &&
      (count > line.finishedCannons || (b.armySupply < 12 && b.minerals < 300))) return;
  const bool powerPending = line.poweredPylons < static_cast<int>(line.pylons.size());
  const bool blocked = rt.isBuildLabelCoolingDown(defenseLabel(Protoss_Photon_Cannon, base, second));
  const bool needsBackup = (line.pylons.size() < 2 && count >= 2) ||
                           (blocked && line.pylons.size() < (target == 10 ? 3u : 2u));
  Demand d;
  if (!powerPending && (line.pylons.empty() || needsBackup || (restore && line.pylons.size() < 3)))
  {
    if (rt.countOwn(Protoss_Pylon, true) - b.countDone(Protoss_Pylon) >=
        rt.raceStrategy().maxConcurrentSupplyProviders(rt)) return;
    d.unit = Protoss_Pylon;
  }
  else if (rt.countOwn(Protoss_Forge, true) == 0)
    d.unit = Protoss_Forge;
  else if (count < target && line.poweredPylons > 0 && !powerPending && b.countDone(Protoss_Forge) > 0)
    d.unit = Protoss_Photon_Cannon;
  else return;

  d.kind = DemandKind::BuildStructure;
  if (d.unit != Protoss_Forge) d.base = base;
  d.label = defenseLabel(d.unit, base, second);
  if (rt.isBuildLabelCoolingDown(d.label) || !rt.prereqsMet(d.unit)) return;
  best = d;
  bestCount = priority;
}

inline void schedule(Runtime& rt, DemandSet& ds)
{
  const auto& b = rt.bb();
  const auto second = natural(rt);
  if (!second.isValid() || b.workers == 0) return;
  const auto& current = ds.slots[ChBuild];
  if (ds.filled[ChBuild] && current.label == "ensureSupply") return;
  int pendingM = 0, pendingG = 0;
  rt.pendingBuildCost(pendingM, pendingG);
  const int freeMinerals = b.minerals - pendingM;
  if (scheduleGas(rt, ds, freeMinerals)) return;
  if (ds.filled[ChBuild] && current.label == "ensureGas") return;
  if (ds.filled[ChBuild] && b.threatLevel < 3 &&
      ((current.unit == Protoss_Forge && !b.countAll(Protoss_Forge)) ||
       (current.unit == Protoss_Gateway && rt.countOwn(Protoss_Gateway, true) < 4))) return;

  // First cover bare expansions. Let the production tree run between
  // additional guns, especially when several bases are under construction.
  const bool reserveBuild = ds.filled[ChBuild] &&
      (current.unit == Protoss_Gateway || current.unit == Protoss_Robotics_Facility ||
       current.unit == Protoss_Stargate || current.unit == Protoss_Fleet_Beacon ||
       current.unit == Protoss_Arbiter_Tribunal || current.unit == Protoss_Templar_Archives);
  const bool spare = freeMinerals >= 1000 && b.countDone(Protoss_Gateway) >= 12;
  Demand best;
  int bestCount = 10;
  auto cover = [&](BWAPI::TilePosition base) {
    const bool siege = b.homeAlertUntil > b.frame && b.homeAlertPos.isValid() &&
                       b.homeAlertPos.getDistance(placement::baseCenter(base)) <= 16 * 32;
    int target = (spare || (siege && freeMinerals >= 1000)) ? 10 :
                 (b.enemyAirSupplyPeak >= 2 || siege ? 6 : 5);
    // Keep the first pair and power repairs urgent. Additional batteries
    // use gaps in production construction unless this mineral line is hit.
    if (reserveBuild && !siege) target = 2;
    offerDefense(rt, base, second, target, best, bestCount);
  };
  cover(second);
  for (auto u : BWAPI::Broodwar->self()->getUnits())
  {
    if (!u || !u->exists() || u->getType() != Protoss_Nexus) continue;
    const auto base = u->getTilePosition();
    if (!base.isValid() || base == second || placement::tileDist(base, b.selfBase) < 6) continue;
    cover(base);
  }
  if (best.kind == DemandKind::None) return;
  ds.slots[ChBuild] = best;
  ds.filled[ChBuild] = true;
}

// Score only expansion cannon/power sites. The normal candidate loop
// still applies mining-lane, footprint, reservation and spawn-route checks.
class Layout
{
  const PlayerState& b_;
  BWAPI::Position center_;
  double dx_ = 0, dy_ = 0;
  bool active_ = false, pylon_ = false;
  int balance_ = 0;
  std::vector<BWAPI::Position> peers_, unpowered_;

public:
  Layout(const Runtime& rt, BWAPI::TilePosition base, BWAPI::UnitType type)
    : b_(rt.bb()), center_(placement::baseCenter(base)), pylon_(type == Protoss_Pylon)
  {
    if ((!pylon_ && type != Protoss_Photon_Cannon) || !b_.selfBase.isValid() ||
        placement::tileDist(base, b_.selfBase) < 6) return;
    Battery line(rt, base);
    if (pylon_ && line.pylons.size() >= 3 && line.unpowered.empty()) return;
    active_ = true;
    const auto exit = placement::analyzeBaseExit(base, b_.enemyBase);
    dx_ = (exit.valid ? exit.anchorX : BWAPI::Broodwar->mapWidth() / 2.0) - center_.x / 32.0;
    dy_ = (exit.valid ? exit.anchorY : BWAPI::Broodwar->mapHeight() / 2.0) - center_.y / 32.0;
    const double distance = std::sqrt(dx_ * dx_ + dy_ * dy_);
    if (distance < 0.1) { dx_ = 1; dy_ = 0; }
    else { dx_ /= distance; dy_ /= distance; }
    peers_.swap(pylon_ ? line.pylons : line.cannons);
    if (pylon_) unpowered_.swap(line.unpowered);
    for (const auto& p : peers_)
      balance_ += (p.y - center_.y) * dx_ > (p.x - center_.x) * dy_ ? 1 : -1;
  }

  bool score(int x, int y, double& value) const
  {
    if (!active_) return true;
    const BWAPI::Position p((x + 1) * 32, (y + 1) * 32);
    if (!local(b_, center_, p)) return false;
    const double rx = (p.x - center_.x) / 32.0, ry = (p.y - center_.y) / 32.0;
    const double forward = rx * dx_ + ry * dy_, flank = ry * dx_ - rx * dy_;
    // Keep two build tiles clear down the middle even on diagonal approaches.
    if (forward >= 0 && std::abs(flank) < 1.0 + std::abs(dx_) + std::abs(dy_)) return false;
    value += 3.0 * std::abs(forward - (pylon_ ? 3.5 : 5.5)) + 2.0 * std::abs(std::abs(flank) - 3.0);
    if (balance_ * flank > 0) value += 12.0;
    for (const auto& peer : peers_)
      value += std::max(0.0, 3.0 - peer.getDistance(p) / 32.0) * 5.0;
    for (const auto& cannon : unpowered_)
      value += cannon.getDistance(p) / 8.0;
    return true;
  }
};
}  // namespace protossDefense
}  // namespace scai
