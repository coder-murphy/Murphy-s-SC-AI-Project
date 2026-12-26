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
inline bool local(const PlayerState& b, BWAPI::Position center, BWAPI::Position p)
{
  const double distance = center.getDistance(p);
  if (distance > 10 * 32) return false;
  for (const auto& other : b.ownDepotPos)
    if (other != center && other.getDistance(p) <= distance) return false;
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

inline void schedule(Runtime& rt, DemandSet& ds)
{
  const auto& b = rt.bb();
  const auto base = natural(rt);
  if (!base.isValid() || b.workers == 0) return;
  const auto& current = ds.slots[ChBuild];
  if (ds.filled[ChBuild] && (current.label == "ensureSupply" || current.label == "ensureGas")) return;
  if (ds.filled[ChBuild] && b.threatLevel < 3 &&
      ((current.unit == Protoss_Forge && !b.countAll(Protoss_Forge)) ||
       (current.unit == Protoss_Gateway && rt.countOwn(Protoss_Gateway, true) < 4))) return;

  const Battery line(rt, base);
  const int count = static_cast<int>(line.cannons.size());
  const int target = b.enemyAirSupplyPeak >= 2 || b.threatLevel >= 3 ? 6 : 5;
  const bool restore = !line.unpowered.empty();
  if (count >= target && !restore) return;

  // Get two guns started together. Then let the production tree spend while
  // each additional gun warps in. A second Pylon covers the opposite flank.
  if (count >= 2 && !restore &&
      (count > line.finishedCannons || (b.armySupply < 12 && b.minerals < 300))) return;
  const bool powerPending = line.poweredPylons < static_cast<int>(line.pylons.size());
  const bool needsBackup = line.pylons.size() < 2 &&
      (count >= 2 || rt.isBuildLabelCoolingDown("naturalDefense:Protoss_Photon_Cannon"));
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
  d.label = "naturalDefense:" + d.unit.getName();
  if (rt.isBuildLabelCoolingDown(d.label) || !rt.prereqsMet(d.unit)) return;
  ds.slots[ChBuild] = d;
  ds.filled[ChBuild] = true;
}

// Score only the natural's cannon/power sites. The normal candidate loop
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
    if ((!pylon_ && type != Protoss_Photon_Cannon) || base != natural(rt)) return;
    Battery line(rt, base);
    if (pylon_ && line.pylons.size() >= 2 && line.unpowered.empty()) return;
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
