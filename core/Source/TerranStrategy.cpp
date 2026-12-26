#include "TerranStrategy.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <vector>

#include "PlacementUtil.h"
#include "Runtime.h"

namespace scai
{
using namespace placement;

TerranStrategy::TerranStrategy()
  : activeScanPos_(BWAPI::Positions::None),
    activeScanUntilFrame_(0),
    lastHighGroundScanFrame_(-100000),
    lastScanFrame_(-100000),
    lastVesselOrderFrame_(-100000),
    lastVesselSpellFrame_(-100000),
    lastMineFrame_(-100000),
    lastBaseMineFrame_(-100000),
    lastForwardMineFrame_(-100000),
    lastWraithOrderFrame_(-100000),
    wraithPatrolIdx_(0),
    lastVultureWingFrame_(-100000),
    vulturePatrolIdx_(0),
    vultureFlankDir_(1),
    lastForwardFortFrame_(-100000),
    lastCombatRepairFrame_(-100000),
    lastGhostFrame_(-100000),
    lastBcFrame_(-100000),
    lastNukeFrame_(-100000)
{
}

void TerranStrategy::reset()
{
  resumeTriedFrame_.clear();
  repairTriedFrame_.clear();
  bunkerLoadFrame_.clear();
  bunkerUnloadFrame_.clear();
  bunkerLastThreatFrame_.clear();
  knownEnemyTanks_.clear();
  activeScanPos_ = BWAPI::Positions::None;
  activeScanUntilFrame_ = 0;
  lastHighGroundScanFrame_ = -100000;
  lastScanFrame_ = -100000;
  lastVesselOrderFrame_ = -100000;
  lastVesselSpellFrame_ = -100000;
  lastMineFrame_ = -100000;
  lastBaseMineFrame_ = -100000;
  lastForwardMineFrame_ = -100000;
  lastWraithOrderFrame_ = -100000;
  wraithPatrolIdx_ = 0;
  lastVultureWingFrame_ = -100000;
  vulturePatrolIdx_ = 0;
  vultureFlankDir_ = 1;
  lastForwardFortFrame_ = -100000;
  lastCombatRepairFrame_ = -100000;
  lastGhostFrame_ = -100000;
  lastBcFrame_ = -100000;
  lastNukeFrame_ = -100000;
  matrixTargetFrame_.clear();
  yamatoCastFrame_.clear();
  yamatoTargetFrame_.clear();
}

int TerranStrategy::countEquivalentUnits(const PlayerState& st, BWAPI::UnitType type, bool includePending) const
{
  if (type == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode)
  {
    return includePending ? st.countAll(BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode)
                          : st.countDone(BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode);
  }
  return 0;
}

int TerranStrategy::maxConcurrentSupplyProviders(const Runtime& rt) const
{
  if (rt.bb().supplyTotal >= 120.0) return 3;
  return (rt.bb().supplyTotal >= 60.0) ? 2 : 1;
}

bool TerranStrategy::isSpecialBuildType(BWAPI::UnitType type) const
{
  return type.isValid() && type.isAddon();
}

namespace
{
bool hasBuildableAddonSlot(BWAPI::Unit u, BWAPI::UnitType addon)
{
  if (!u || !u->exists() || !addon.isValid() || !addon.isAddon()) return false;
  const BWAPI::TilePosition tp = u->getTilePosition();
  if (!tp.isValid()) return false;
  const BWAPI::TilePosition addonTile(tp.x + u->getType().tileWidth(),
                                      tp.y + u->getType().tileHeight() - addon.tileHeight());
  return addonTile.isValid() && BWAPI::Broodwar->canBuildHere(addonTile, addon);
}
}  // namespace

bool TerranStrategy::canBuildSpecial(const Runtime& rt, BWAPI::UnitType type) const
{
  if (!type.isValid() || !type.isAddon()) return false;
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  const BWAPI::UnitType parent = type.whatBuilds().first;
  if (!parent.isValid() || rt.bb().countDone(parent) <= 0) return false;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->getType() == parent && u->isCompleted() &&
        !u->getAddon() && u->isIdle() && hasBuildableAddonSlot(u, type))
      return true;
  }
  return false;
}

bool TerranStrategy::tryBuildSpecial(Runtime& rt, const Demand& d)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  const BWAPI::UnitType type = d.unit;
  if (!type.isValid() || !type.isAddon()) return false;
  const BWAPI::UnitType parent = type.whatBuilds().first;
  if (!parent.isValid()) return false;

  const std::string tname = type.getName();
  bool attempted = false;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    if (u->getType() != parent || !u->isCompleted()) continue;
    if (u->getAddon() != nullptr || !u->isIdle()) continue;
    if (!hasBuildableAddonSlot(u, type)) continue;
    attempted = true;
    if (!rt.allowAction(ApmPriority::Critical)) return false;
    if (u->buildAddon(type))
    {
      rt.commitAction();
      rt.recordEvent("cmd: buildAddon " + tname + " on " + parent.getName() + "#" + std::to_string(u->getID()));
      return true;
    }
    rt.recordEvent("fail: buildAddon " + tname + " err=" + BWAPI::Broodwar->getLastError().c_str());
  }
  if (attempted) rt.blockBuildAttempt(d.label, BWAPI::TilePositions::None, BWAPI::Broodwar->getFrameCount());
  return false;
}

bool TerranStrategy::shouldFastRetryBuild(const Runtime& rt, const Demand& d) const
{
  return d.unit.isValid() && d.unit.isAddon() && !rt.isBuildLabelCoolingDown(d.label);
}

// Terran SimCity building placement:
//   - Supply Depots snap flush in bounded 2x2 grid blocks with 2-tile avenues around blocks.
//   - Barracks snap flush in clean rows/columns (up to 3 per cluster).
//   - Addon-capable Production (Factory / Starport) aligns in vertical columns with 1-tile gap
//     and reserved 2-tile right addon slot so Tanks never jam.
//   - Command Center, mineral lanes, cliffs, and different building types keep clean clearance.
BWAPI::TilePosition TerranStrategy::findBuildTile(const Runtime& rt, const BWAPI::TilePosition& base, BWAPI::UnitType type)
{
  if (type == BWAPI::UnitTypes::Terran_Bunker) return findBunkerTile(rt);
  if (type == BWAPI::UnitTypes::Terran_Missile_Turret) return findTurretTile(rt);
  if (!base.isValid()) return BWAPI::TilePositions::None;
  const int w = type.tileWidth();
  const int h = type.tileHeight();
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  const int baseLevel = BWAPI::Broodwar->getGroundHeight(base) / 2;
  const BWAPI::Position basePos = baseCenter(base);
  const double bcx = static_cast<double>(base.x) + 2.0;
  const double bcy = static_cast<double>(base.y) + 1.5;

  const int R = 24;

  const bool isSupplyType = (type.supplyProvided() > 0 && !type.isResourceDepot());
  const bool isProdType = (!type.isResourceDepot() &&
                           (type == BWAPI::UnitTypes::Terran_Barracks ||
                            type == BWAPI::UnitTypes::Terran_Factory ||
                            type == BWAPI::UnitTypes::Terran_Starport));
  const bool allowFlushCluster = isSupplyType || (isProdType && !type.canBuildAddon());
  const bool allowVerticalColumn = isProdType && type.canBuildAddon();
  const int maxClusterCount = isSupplyType ? 4 : (isProdType ? 3 : 1);
  const int maxClusterW = w * 3;
  const int maxClusterH = isSupplyType ? (h * 2) : (h * 3);
  const int maxVertColCount = 4;

  struct BldgBox
  {
    int x0, y0, x1, y1;
    int x1Addon;
    BWAPI::UnitType type;
  };
  struct ResBox { int x0, y0, x1, y1; double cx, cy; int elev; bool isForeign; };

  std::vector<BWAPI::TilePosition> otherDepots;
  for (auto& u : BWAPI::Broodwar->self()->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isResourceDepot()) continue;
    const BWAPI::TilePosition dtp = u->getTilePosition();
    if (dtp.isValid() && tileDist(dtp, base) > 4.0) otherDepots.push_back(dtp);
  }

  const PlayerState& st = rt.bb();
  auto isForeignResource = [&](const BWAPI::TilePosition& rtTile, int rElev) -> bool
  {
    const double dBase = tileDist(rtTile, base);
    if (rElev != baseLevel || dBase > 13.0) return true;
    for (size_t i = 0; i < otherDepots.size(); ++i)
    {
      if (tileDist(rtTile, otherDepots[i]) + 1.5 < dBase) return true;
    }
    for (size_t i = 0; i < st.expansionSites.size(); ++i)
    {
      const BWAPI::TilePosition& es = st.expansionSites[i].tile;
      if (!es.isValid() || tileDist(es, base) <= 4.0) continue;
      if (tileDist(rtTile, es) + 1.5 < dBase) return true;
    }
    return false;
  };

  std::vector<ResBox> localRes;
  double msx = 0.0, msy = 0.0;
  int mCount = 0;
  for (size_t i = 0; i < st.mineralSpots.size(); ++i)
  {
    const BWAPI::TilePosition& mt = st.mineralSpots[i].tile;
    if (!mt.isValid() || tileDist(mt, base) > static_cast<double>(R + 12)) continue;
    const int rElev = BWAPI::Broodwar->getGroundHeight(mt.x, mt.y) / 2;
    const bool foreign = isForeignResource(mt, rElev);
    ResBox rb;
    rb.x0 = mt.x; rb.y0 = mt.y; rb.x1 = mt.x + 2; rb.y1 = mt.y + 1;
    rb.cx = mt.x + 1.0; rb.cy = mt.y + 0.5;
    rb.elev = rElev;
    rb.isForeign = foreign;
    localRes.push_back(rb);
    if (!foreign)
    {
      msx += rb.cx;
      msy += rb.cy;
      ++mCount;
    }
  }
  const BWAPI::Unitset& geysers = BWAPI::Broodwar->getStaticGeysers();
  for (auto& g : geysers)
  {
    if (!g) continue;
    const BWAPI::TilePosition gt = (g->exists() && g->getTilePosition().isValid())
                                       ? g->getTilePosition()
                                       : g->getInitialTilePosition();
    if (!gt.isValid() || tileDist(gt, base) > static_cast<double>(R + 12)) continue;
    const int gElev = BWAPI::Broodwar->getGroundHeight(gt.x, gt.y) / 2;
    ResBox rb;
    rb.x0 = gt.x; rb.y0 = gt.y; rb.x1 = gt.x + 4; rb.y1 = gt.y + 2;
    rb.cx = gt.x + 2.0; rb.cy = gt.y + 1.0;
    rb.elev = gElev;
    rb.isForeign = isForeignResource(gt, gElev);
    localRes.push_back(rb);
  }

  double ux = 0.0, uy = 0.0;
  bool hasAwayDir = false;
  if (mCount > 0)
  {
    const double mx = msx / mCount;
    const double my = msy / mCount;
    const double vx = bcx - mx;
    const double vy = bcy - my;
    const double vl = std::sqrt(vx * vx + vy * vy);
    if (vl > 1.0)
    {
      ux = vx / vl;
      uy = vy / vl;
      hasAwayDir = true;
    }
  }

  std::vector<BldgBox> localBuildings;
  std::vector<size_t> sameTypeIndices;
  for (auto& u : BWAPI::Broodwar->getAllUnits())
  {
    if (!u || !u->exists()) continue;
    const BWAPI::UnitType ut = u->getType();
    if (!ut.isBuilding() || ut.isResourceContainer()) continue;
    const BWAPI::TilePosition tp = u->getTilePosition();
    if (!tp.isValid() || tileDist(tp, base) > static_cast<double>(R + 8)) continue;
    BldgBox rc;
    rc.x0 = tp.x;
    rc.y0 = tp.y;
    rc.x1 = tp.x + ut.tileWidth();
    rc.y1 = tp.y + ut.tileHeight();
    rc.x1Addon = rc.x1 + (ut.canBuildAddon() ? 2 : 0);
    rc.type = ut;
    if (ut == type && u->getPlayer() == BWAPI::Broodwar->self())
      sameTypeIndices.push_back(localBuildings.size());
    localBuildings.push_back(rc);
  }
  for (size_t i = 0; i < rt.pendingBuilds_.size(); ++i)
  {
    const Runtime::PendingBuild& pb = rt.pendingBuilds_[i];
    if (!pb.tile.isValid()) continue;
    BldgBox rc;
    rc.x0 = pb.tile.x;
    rc.y0 = pb.tile.y;
    rc.x1 = pb.tile.x + pb.type.tileWidth();
    rc.y1 = pb.tile.y + pb.type.tileHeight();
    rc.x1Addon = rc.x1 + (pb.type.canBuildAddon() ? 2 : 0);
    rc.type = pb.type;
    if (pb.type == type) sameTypeIndices.push_back(localBuildings.size());
    localBuildings.push_back(rc);
  }

  auto isOrthFlushAligned = [](int ax0, int ay0, int ax1, int ay1, const BldgBox& b) -> bool
  {
    const bool hFlush = (ax0 == b.x1 || ax1 == b.x0) && (ay0 == b.y0);
    const bool vFlush = (ay0 == b.y1 || ay1 == b.y0) && (ax0 == b.x0);
    return hFlush || vFlush;
  };

  auto flushClusterAllowed = [&](int x0, int y0, int x1, int y1) -> bool
  {
    if (!allowFlushCluster || sameTypeIndices.empty()) return false;
    bool hasOrthAnchor = false;
    std::vector<size_t> queue;
    std::vector<bool> visited(localBuildings.size(), false);
    for (size_t si = 0; si < sameTypeIndices.size(); ++si)
    {
      const size_t idx = sameTypeIndices[si];
      const BldgBox& rc = localBuildings[idx];
      if (!rectsOverlap(rc.x0 - 1, rc.y0 - 1, rc.x1 + 1, rc.y1 + 1, x0, y0, x1, y1)) continue;
      if (((x0 - rc.x0) % w) != 0 || ((y0 - rc.y0) % h) != 0) return false;
      if (isOrthFlushAligned(x0, y0, x1, y1, rc)) hasOrthAnchor = true;
      visited[idx] = true;
      queue.push_back(idx);
    }
    if (!hasOrthAnchor) return false;

    int count = 1;
    int minX = x0, minY = y0, maxX = x1, maxY = y1;
    for (size_t qi = 0; qi < queue.size(); ++qi)
    {
      const BldgBox& cur = localBuildings[queue[qi]];
      ++count;
      if (cur.x0 < minX) minX = cur.x0;
      if (cur.y0 < minY) minY = cur.y0;
      if (cur.x1 > maxX) maxX = cur.x1;
      if (cur.y1 > maxY) maxY = cur.y1;
      if (count > maxClusterCount) return false;
      if ((maxX - minX) > maxClusterW || (maxY - minY) > maxClusterH) return false;
      for (size_t si = 0; si < sameTypeIndices.size(); ++si)
      {
        const size_t nidx = sameTypeIndices[si];
        if (visited[nidx]) continue;
        const BldgBox& nb = localBuildings[nidx];
        if (rectsOverlap(cur.x0 - 1, cur.y0 - 1, cur.x1 + 1, cur.y1 + 1, nb.x0, nb.y0, nb.x1, nb.y1))
        {
          visited[nidx] = true;
          queue.push_back(nidx);
        }
      }
    }
    return count <= maxClusterCount && (maxX - minX) <= maxClusterW && (maxY - minY) <= maxClusterH;
  };

  auto verticalColumnAllowed = [&](int x0, int y0, int y1) -> bool
  {
    if (!allowVerticalColumn) return false;
    int count = 1;
    int minY = y0;
    int maxY = y1;
    std::vector<bool> visited(localBuildings.size(), false);
    std::vector<size_t> queue;
    for (size_t si = 0; si < sameTypeIndices.size(); ++si)
    {
      const size_t idx = sameTypeIndices[si];
      const BldgBox& rc = localBuildings[idx];
      if (rc.x0 != x0) continue;
      if (rc.y1 == y0 || rc.y0 == y1)
      {
        visited[idx] = true;
        queue.push_back(idx);
      }
    }
    for (size_t qi = 0; qi < queue.size(); ++qi)
    {
      const BldgBox& cur = localBuildings[queue[qi]];
      ++count;
      if (cur.y0 < minY) minY = cur.y0;
      if (cur.y1 > maxY) maxY = cur.y1;
      if (count > maxVertColCount || (maxY - minY) > h * maxVertColCount) return false;
      for (size_t si = 0; si < sameTypeIndices.size(); ++si)
      {
        const size_t nidx = sameTypeIndices[si];
        if (visited[nidx]) continue;
        const BldgBox& nb = localBuildings[nidx];
        if (nb.x0 != x0) continue;
        if (nb.y1 == cur.y0 || nb.y0 == cur.y1)
        {
          visited[nidx] = true;
          queue.push_back(nidx);
        }
      }
    }
    return count <= maxVertColCount && (maxY - minY) <= h * maxVertColCount;
  };

  const int selfAddonRight = type.canBuildAddon() ? 2 : 0;

  struct Cand { BWAPI::TilePosition tp; double score; };
  std::vector<Cand> cands;
  cands.reserve(768);
  for (int dy = -R; dy <= R; ++dy)
  {
    for (int dx = -R; dx <= R; ++dx)
    {
      const int tx = base.x + dx;
      const int ty = base.y + dy;
      if (tx < 2 || ty < 2 || tx + w + selfAddonRight + 2 >= mw || ty + h + 2 >= mh) continue;
      if (!BWAPI::Broodwar->isBuildable(tx, ty, true)) continue;
      const double cx = tx + w * 0.5;
      const double cy = ty + h * 0.5;
      const double db = std::sqrt((cx - bcx) * (cx - bcx) + (cy - bcy) * (cy - bcy));
      if (db < 3.5 || db > static_cast<double>(R)) continue;

      double score = db;
      if (hasAwayDir)
      {
        const double proj = (cx - bcx) * ux + (cy - bcy) * uy;
        if (proj >= 0.0)
          score -= std::min(proj, 10.0) * 0.35;
        else
          score += (-proj) * 1.4;
      }

      if ((isSupplyType || isProdType) && !sameTypeIndices.empty())
      {
        bool orthSnap = false;
        bool colSnap = false;
        bool pairedColSnap = false;
        double minSameDist = 1e9;
        for (size_t si = 0; si < sameTypeIndices.size(); ++si)
        {
          const BldgBox& rc = localBuildings[sameTypeIndices[si]];
          const double rcx = (rc.x0 + rc.x1) * 0.5;
          const double rcy = (rc.y0 + rc.y1) * 0.5;
          const double d = std::sqrt((cx - rcx) * (cx - rcx) + (cy - rcy) * (cy - rcy));
          if (d < minSameDist) minSameDist = d;
          if (allowFlushCluster && isOrthFlushAligned(tx, ty, tx + w, ty + h, rc))
            orthSnap = true;
          if (allowVerticalColumn && tx == rc.x0 && (ty == rc.y1 || ty + h == rc.y0))
            colSnap = true;
          if (allowVerticalColumn && ty == rc.y0 &&
              (tx == rc.x1Addon + 2 || tx + w + selfAddonRight + 2 == rc.x0))
            pairedColSnap = true;
        }
        if (orthSnap || colSnap)
          score -= 6.5;
        else if (pairedColSnap)
          score -= 4.5;
        else if (minSameDist < 18.0)
          score += minSameDist * 0.25;
      }

      cands.push_back(Cand{ BWAPI::TilePosition(tx, ty), score });
    }
  }
  std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.score < b.score; });

  struct Tier { int bldgPad; int ccPad; int cliffPad; int resPad; bool sameHeight; };
  static const Tier kTiers[3] = {
    { 2, 2, 2, 2, true  },
    { 1, 1, 1, 2, true  },
    { 1, 1, 1, 2, false }
  };

  auto exitStripClear = [&](int ex0, int ey0, int ex1, int ey1, int fpLevel) -> bool
  {
    for (size_t k = 0; k < localBuildings.size(); ++k)
    {
      const BldgBox& rc = localBuildings[k];
      if (rectsOverlap(rc.x0, rc.y0, rc.x1Addon, rc.y1, ex0, ey0, ex1, ey1)) return false;
    }
    for (size_t k = 0; k < localRes.size(); ++k)
    {
      const ResBox& rb = localRes[k];
      if (rectsOverlap(rb.x0, rb.y0, rb.x1, rb.y1, ex0, ey0, ex1, ey1)) return false;
    }
    for (int py = ey0; py < ey1; ++py)
    {
      for (int px = ex0; px < ex1; ++px)
      {
        if (!isTileFullyWalkable(px, py, mw, mh)) return false;
        if ((BWAPI::Broodwar->getGroundHeight(px, py) / 2) != fpLevel) return false;
      }
    }
    return true;
  };

  for (int ti = 0; ti < 3; ++ti)
  {
    const Tier& tr = kTiers[ti];
    for (size_t i = 0; i < cands.size(); ++i)
    {
      const BWAPI::TilePosition& t = cands[i].tp;
      const int x0 = t.x;
      const int y0 = t.y;
      const int x1 = x0 + w;
      const int y1 = y0 + h;
      const int x1Addon = x1 + selfAddonRight;

      const int fpLevel = BWAPI::Broodwar->getGroundHeight(x0, y0) / 2;
      if (tr.sameHeight && fpLevel != baseLevel) continue;
      if (overlapsReservedExpansion(rt, base, x0, y0, x1Addon, y1, fpLevel)) continue;

      if (rectsOverlap(base.x - tr.ccPad, base.y - tr.ccPad,
                       base.x + 4 + 2 + tr.ccPad, base.y + 3 + tr.ccPad,
                       x0, y0, x1Addon, y1))
        continue;

      bool bad = false;
      bool touchesSameType = false;
      bool touchesVertCol = false;
      for (size_t k = 0; k < localBuildings.size(); ++k)
      {
        const BldgBox& rc = localBuildings[k];
        if (rectsOverlap(rc.x0, rc.y0, rc.x1Addon, rc.y1, x0, y0, x1Addon, y1))
        {
          bad = true;
          break;
        }
        // Protect every existing Factory's 2-tile left Tank-exit corridor and right addon slot.
        if (rc.type == BWAPI::UnitTypes::Terran_Factory)
        {
          const bool sameVertNeighbor = (type == BWAPI::UnitTypes::Terran_Factory &&
                                         x0 == rc.x0 && (y0 == rc.y1 || y1 == rc.y0));
          if (!sameVertNeighbor)
          {
            if (rectsOverlap(rc.x0 - 2, rc.y0, rc.x0, rc.y1, x0, y0, x1Addon, y1) ||
                rectsOverlap(rc.x1, rc.y0, rc.x1Addon, rc.y1, x0, y0, x1Addon, y1))
            {
              bad = true;
              break;
            }
          }
        }
        const bool withinPad = rectsOverlap(rc.x0 - tr.bldgPad, rc.y0 - tr.bldgPad,
                                            rc.x1Addon + tr.bldgPad, rc.y1 + tr.bldgPad,
                                            x0, y0, x1Addon, y1);
        if (!withinPad) continue;

        if (rc.type == type && allowFlushCluster)
        {
          if (rectsOverlap(rc.x0 - 1, rc.y0 - 1, rc.x1 + 1, rc.y1 + 1, x0, y0, x1, y1))
          {
            touchesSameType = true;
            continue;
          }
        }
        if (rc.type == type && allowVerticalColumn)
        {
          if (x0 == rc.x0 && (y0 == rc.y1 || y1 == rc.y0))
          {
            touchesVertCol = true;
            continue;
          }
        }
        bad = true;
        break;
      }
      if (bad) continue;
      if (touchesSameType && !flushClusterAllowed(x0, y0, x1, y1)) continue;
      if (touchesVertCol && !verticalColumnAllowed(x0, y0, y1)) continue;

      // Guarantee spawn exit clearance for every Factory (never trap Tanks against addons/walls).
      if (type == BWAPI::UnitTypes::Terran_Factory)
      {
        const bool leftOk = exitStripClear(x0 - 2, y0, x0, y1, fpLevel);
        const bool bottomOk = (ti >= 1) && exitStripClear(x0, y1, x1, y1 + 2, fpLevel);
        if (!leftOk && !bottomOk) continue;
      }

      const double cx = x0 + w * 0.5;
      const double cy = y0 + h * 0.5;
      const int foreignPad = (ti < 2) ? 7 : 6;
      for (size_t k = 0; k < localRes.size(); ++k)
      {
        const ResBox& rb = localRes[k];
        if (rb.isForeign)
        {
          if (rb.elev == fpLevel &&
              rectsOverlap(rb.x0 - foreignPad, rb.y0 - foreignPad,
                           rb.x1 + foreignPad, rb.y1 + foreignPad,
                           x0, y0, x1Addon, y1))
          {
            bad = true;
            break;
          }
          continue;
        }
        if (rectsOverlap(rb.x0 - tr.resPad, rb.y0 - tr.resPad,
                         rb.x1 + tr.resPad, rb.y1 + tr.resPad,
                         x0, y0, x1Addon, y1))
        {
          bad = true;
          break;
        }
        if (pointNearSegment(cx, cy, bcx, bcy, rb.cx, rb.cy, 2.4) ||
            pointNearSegment(x0, y0, bcx, bcy, rb.cx, rb.cy, 2.0) ||
            pointNearSegment(x1, y0, bcx, bcy, rb.cx, rb.cy, 2.0) ||
            pointNearSegment(x0, y1, bcx, bcy, rb.cx, rb.cy, 2.0) ||
            pointNearSegment(x1, y1, bcx, bcy, rb.cx, rb.cy, 2.0))
        {
          bad = true;
          break;
        }
      }
      if (bad) continue;

      for (int py = y0 - tr.cliffPad; py < y1 + tr.cliffPad && !bad; ++py)
      {
        for (int px = x0 - tr.cliffPad; px < x1Addon + tr.cliffPad; ++px)
        {
          if (!isTileFullyWalkable(px, py, mw, mh)) { bad = true; break; }
          if ((BWAPI::Broodwar->getGroundHeight(px, py) / 2) != fpLevel) { bad = true; break; }
        }
      }
      if (bad) continue;

      if (selfAddonRight > 0)
      {
        for (int ay = y0 + 1; ay <= y0 + 2 && !bad; ++ay)
        {
          for (int ax = x1; ax < x1 + 2; ++ax)
          {
            if (!BWAPI::Broodwar->isBuildable(ax, ay, true)) { bad = true; break; }
          }
        }
        if (bad) continue;
      }

      if (!placementReady(rt, t, type, false)) continue;
      if (!BWAPI::Broodwar->hasPath(basePos, tileToCenter(t, w, h))) continue;

      return t;
    }
  }
  return BWAPI::TilePositions::None;
}

BWAPI::TilePosition TerranStrategy::findBunkerTile(const Runtime& rt) const
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return BWAPI::TilePositions::None;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  const PlayerState& st = rt.bb();
  const BWAPI::Position mainPos = st.selfBase.isValid() ? baseCenter(st.selfBase) : BWAPI::Positions::None;
  const BWAPI::Position enemyPos = st.enemyBase.isValid() ? baseCenter(st.enemyBase) : BWAPI::Positions::None;

  std::vector<BWAPI::TilePosition> depots;
  std::vector<BWAPI::TilePosition> bunkers;
  struct GuardBox { int x0, y0, x1, y1; };
  std::vector<GuardBox> factoryExits;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    const BWAPI::UnitType ut = u->getType();
    const BWAPI::TilePosition tp = u->getTilePosition();
    if (!tp.isValid()) continue;
    if (ut.isResourceDepot()) depots.push_back(tp);
    else if (ut == BWAPI::UnitTypes::Terran_Bunker) bunkers.push_back(tp);
    else if (ut == BWAPI::UnitTypes::Terran_Factory)
    {
      factoryExits.push_back(GuardBox{ tp.x - 2, tp.y, tp.x, tp.y + ut.tileHeight() });
      factoryExits.push_back(GuardBox{ tp.x + ut.tileWidth(), tp.y, tp.x + ut.tileWidth() + 2, tp.y + ut.tileHeight() });
    }
  }
  for (size_t i = 0; i < rt.pendingBuilds_.size(); ++i)
  {
    const Runtime::PendingBuild& pb = rt.pendingBuilds_[i];
    if (!pb.tile.isValid()) continue;
    if (pb.type.isResourceDepot())
    {
      bool dup = false;
      for (size_t k = 0; k < depots.size(); ++k)
      {
        if (tileDist(depots[k], pb.tile) <= 2.0) { dup = true; break; }
      }
      if (!dup) depots.push_back(pb.tile);
    }
    else if (pb.type == BWAPI::UnitTypes::Terran_Bunker) bunkers.push_back(pb.tile);
    else if (pb.type == BWAPI::UnitTypes::Terran_Factory)
    {
      factoryExits.push_back(GuardBox{ pb.tile.x - 2, pb.tile.y, pb.tile.x, pb.tile.y + pb.type.tileHeight() });
      factoryExits.push_back(GuardBox{ pb.tile.x + pb.type.tileWidth(), pb.tile.y,
                                       pb.tile.x + pb.type.tileWidth() + 2, pb.tile.y + pb.type.tileHeight() });
    }
  }
  if (depots.empty()) return BWAPI::TilePositions::None;

  // Assign each Bunker to its single nearest depot (completed, in-construction, or pending)
  // and prioritize expansions with < 2 Bunkers first.
  std::vector<int> bunkerCounts(depots.size(), 0);
  for (size_t k = 0; k < bunkers.size(); ++k)
  {
    int bestIdx = -1;
    double bestD = 24.0001;
    for (size_t i = 0; i < depots.size(); ++i)
    {
      const double dd = tileDist(bunkers[k], depots[i]);
      if (dd < bestD) { bestD = dd; bestIdx = static_cast<int>(i); }
    }
    if (bestIdx >= 0) bunkerCounts[static_cast<size_t>(bestIdx)] += 1;
  }

  const BWAPI::UnitType bType = BWAPI::UnitTypes::Terran_Bunker;
  const int bw = bType.tileWidth();
  const int bh = bType.tileHeight();
  const BWAPI::TilePosition outGoal = st.enemyBase.isValid()
                                          ? st.enemyBase
                                          : BWAPI::TilePosition(mw / 2, mh / 2);
  const BaseExitInfo mainExit = st.selfBase.isValid() ? analyzeBaseExit(st.selfBase, outGoal) : BaseExitInfo();

  struct DepotInfo
  {
    BWAPI::TilePosition tp;
    int nearBunkers;
    int bfDist;
    BaseExitInfo exitInfo;
    std::vector<int> bfsDist;
  };
  std::vector<DepotInfo> ordered;
  ordered.reserve(depots.size());
  for (size_t i = 0; i < depots.size(); ++i)
  {
    const BWAPI::TilePosition& dp = depots[i];
    const int nb = bunkerCounts[i];
    if (nb >= 2) continue;
    const bool isExp = st.selfBase.isValid() && tileDist(dp, st.selfBase) > 8.0;
    std::vector<int> candBfsDist;
    const BaseExitInfo exitInfo = analyzeBaseExit(dp, outGoal, &candBfsDist);
    if (!exitInfo.valid) continue;
    // Skip safe back-door peninsula expansions for Bunkers (they sit behind Main's ramp;
    // Missile Turrets still protect them against drops/air).
    if (isExp && mainExit.leadsToBattlefield && exitInfo.leadsToBattlefield &&
        exitInfo.battlefieldDist > mainExit.battlefieldDist + 6)
      continue;
    const int bfDist = (exitInfo.battlefieldDist >= 0) ? exitInfo.battlefieldDist : 0x7fffffff;
    ordered.push_back(DepotInfo{ dp, nb, bfDist, exitInfo, std::move(candBfsDist) });
  }
  if (ordered.empty()) return BWAPI::TilePositions::None;
  std::sort(ordered.begin(), ordered.end(), [](const DepotInfo& a, const DepotInfo& b)
  {
    if (a.nearBunkers != b.nearBunkers) return a.nearBunkers < b.nearBunkers;
    return a.bfDist < b.bfDist;
  });

  for (size_t di = 0; di < ordered.size(); ++di)
  {
    const BWAPI::TilePosition& dp = ordered[di].tp;
    const BWAPI::Position dpos = baseCenter(dp);
    const double bcx = dp.x + 2.0;
    const double bcy = dp.y + 1.5;

    const BaseExitInfo& exitInfo = ordered[di].exitInfo;
    const std::vector<int>& bfsDist = ordered[di].bfsDist;

    const int depotElev = exitInfo.depotElev;
    const double anchorX = exitInfo.anchorX;
    const double anchorY = exitInfo.anchorY;
    const int anchorDist = exitInfo.anchorDist;

    std::vector<std::pair<double, double>> localMins;
    for (size_t i = 0; i < st.mineralSpots.size(); ++i)
    {
      const BWAPI::TilePosition& mt = st.mineralSpots[i].tile;
      if (mt.isValid() && tileDist(mt, dp) <= 13.0)
        localMins.push_back(std::make_pair(mt.x + 1.0, mt.y + 0.5));
    }

    const int ax = static_cast<int>(anchorX);
    const int ay = static_cast<int>(anchorY);
    BWAPI::TilePosition bestTile = BWAPI::TilePositions::None;
    double bestScore = -1e18;

    for (int ty = ay - 7; ty <= ay + 7; ++ty)
    {
      for (int tx = ax - 7; tx <= ax + 7; ++tx)
      {
        if (tx < 2 || ty < 2 || tx + bw + 2 >= mw || ty + bh + 2 >= mh) continue;
        const double cx = tx + bw * 0.5;
        const double cy = ty + bh * 0.5;
        const double distToAnchor = std::sqrt((cx - anchorX) * (cx - anchorX) + (cy - anchorY) * (cy - anchorY));
        if (distToAnchor < 2.0 || distToAnchor > 6.5) continue;

        if (rectsOverlap(dp.x - 3, dp.y - 3, dp.x + 7, dp.y + 6, tx, ty, tx + bw, ty + bh)) continue;

        bool exitHit = false;
        for (size_t k = 0; k < factoryExits.size(); ++k)
        {
          const GuardBox& g = factoryExits[k];
          if (rectsOverlap(g.x0, g.y0, g.x1, g.y1, tx, ty, tx + bw, ty + bh)) { exitHit = true; break; }
        }
        if (exitHit) continue;

        bool bunkerClose = false;
        bool bunkerCluster = false;
        for (size_t k = 0; k < bunkers.size(); ++k)
        {
          const double bd = tileDist(bunkers[k], BWAPI::TilePosition(tx, ty));
          if (bd < 3.0) { bunkerClose = true; break; }
          if (bd <= 5.8) bunkerCluster = true;
        }
        if (bunkerClose) continue;

        bool fpOk = true;
        int candBfsDist = 0x7fffffff;
        for (int py = ty; py < ty + bh && fpOk; ++py)
        {
          for (int px = tx; px < tx + bw; ++px)
          {
            if (!isTileFullyWalkable(px, py, mw, mh) || (BWAPI::Broodwar->getGroundHeight(px, py) / 2) != depotElev)
            {
              fpOk = false;
              break;
            }
            const int bd = bfsDist[static_cast<size_t>(py * mw + px)];
            if (bd >= 0 && bd < candBfsDist) candBfsDist = bd;
          }
        }
        if (!fpOk) continue;
        if (candBfsDist == 0x7fffffff) candBfsDist = -1;

        bool blocksMining = false;
        for (size_t m = 0; m < localMins.size(); ++m)
        {
          if (pointNearSegment(cx, cy, bcx, bcy, localMins[m].first, localMins[m].second, 2.5))
          {
            blocksMining = true;
            break;
          }
        }
        if (blocksMining) continue;
        if (overlapsReservedExpansion(rt, dp, tx, ty, tx + bw, ty + bh, depotElev)) continue;
        if (isNarrowChokeTile(tx, ty, mw, mh) || isNarrowChokeTile(tx + 1, ty, mw, mh)) continue;

        // Pass-through safety: keep at least one 2x2 walkable passage adjacent to the Bunker.
        auto sideOpen = [&](int sx0, int sy0, int sx1, int sy1) -> bool
        {
          for (int py = sy0; py < sy1; ++py)
            for (int px = sx0; px < sx1; ++px)
              if (!isTileFullyWalkable(px, py, mw, mh)) return false;
          return true;
        };
        const bool passOk = sideOpen(tx - 2, ty, tx, ty + 2) ||
                            sideOpen(tx + bw, ty, tx + bw + 2, ty + 2) ||
                            sideOpen(tx, ty - 2, tx + 2, ty) ||
                            sideOpen(tx, ty + bh, tx + 2, ty + bh + 2);
        if (!passOk) continue;

        const BWAPI::TilePosition tp(tx, ty);
        if (!placementReady(rt, tp, bType, false)) continue;
        const BWAPI::Position center = tileToCenter(tp, bw, bh);
        if (!BWAPI::Broodwar->hasPath(dpos, center)) continue;

        bool underEnemyFire = false;
        for (BWAPI::Player e : BWAPI::Broodwar->enemies())
        {
          if (!e || e->isDefeated()) continue;
          for (auto& eu : e->getUnits())
          {
            if (!eu || !eu->exists()) continue;
            const BWAPI::UnitType et = eu->getType();
            if (et.isWorker() || et.isBeacon() || et.isSpecialBuilding()) continue;
            if ((et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
                 et == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode) &&
                eu->getDistance(center) <= 14 * 32)
            {
              underEnemyFire = true;
              break;
            }
            if ((et.canAttack() || et == BWAPI::UnitTypes::Terran_Bunker) &&
                eu->getDistance(center) <= 9 * 32)
            {
              underEnemyFire = true;
              break;
            }
          }
          if (underEnemyFire) break;
        }
        if (underEnemyFire) continue;

        double score = -std::fabs(distToAnchor - 3.2) * 12.0 - distToAnchor * 2.0;
        if (candBfsDist >= 0 && candBfsDist <= anchorDist + 1) score += 22.0;
        else if (candBfsDist > anchorDist + 2) score -= 25.0;
        if (bunkerCluster) score += 12.0;
        if (score > bestScore)
        {
          bestScore = score;
          bestTile = tp;
        }
      }
    }
    if (bestTile.isValid()) return bestTile;
  }
  return BWAPI::TilePositions::None;
}

BWAPI::TilePosition TerranStrategy::findTurretTile(const Runtime& rt) const
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return BWAPI::TilePositions::None;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  const PlayerState& st = rt.bb();

  std::vector<BWAPI::TilePosition> depots;
  std::vector<BWAPI::TilePosition> turrets;
  std::vector<BWAPI::TilePosition> bunkers;
  struct GuardBox { int x0, y0, x1, y1; };
  std::vector<GuardBox> factoryExits;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    const BWAPI::UnitType ut = u->getType();
    const BWAPI::TilePosition tp = u->getTilePosition();
    if (!tp.isValid()) continue;
    if (ut.isResourceDepot()) depots.push_back(tp);
    else if (ut == BWAPI::UnitTypes::Terran_Missile_Turret) turrets.push_back(tp);
    else if (ut == BWAPI::UnitTypes::Terran_Bunker) bunkers.push_back(tp);
    else if (ut == BWAPI::UnitTypes::Terran_Factory)
    {
      factoryExits.push_back(GuardBox{ tp.x - 2, tp.y, tp.x, tp.y + ut.tileHeight() });
      factoryExits.push_back(GuardBox{ tp.x + ut.tileWidth(), tp.y, tp.x + ut.tileWidth() + 2, tp.y + ut.tileHeight() });
    }
  }
  for (size_t i = 0; i < rt.pendingBuilds_.size(); ++i)
  {
    const Runtime::PendingBuild& pb = rt.pendingBuilds_[i];
    if (!pb.tile.isValid()) continue;
    if (pb.type.isResourceDepot())
    {
      bool dup = false;
      for (size_t k = 0; k < depots.size(); ++k)
      {
        if (tileDist(depots[k], pb.tile) <= 2.0) { dup = true; break; }
      }
      if (!dup) depots.push_back(pb.tile);
    }
    else if (pb.type == BWAPI::UnitTypes::Terran_Missile_Turret) turrets.push_back(pb.tile);
    else if (pb.type == BWAPI::UnitTypes::Terran_Bunker) bunkers.push_back(pb.tile);
    else if (pb.type == BWAPI::UnitTypes::Terran_Factory)
    {
      factoryExits.push_back(GuardBox{ pb.tile.x - 2, pb.tile.y, pb.tile.x, pb.tile.y + pb.type.tileHeight() });
      factoryExits.push_back(GuardBox{ pb.tile.x + pb.type.tileWidth(), pb.tile.y,
                                       pb.tile.x + pb.type.tileWidth() + 2, pb.tile.y + pb.type.tileHeight() });
    }
  }
  if (depots.empty()) return BWAPI::TilePositions::None;

  // Assign each Turret to its single nearest depot (completed, in-construction, or pending)
  // so no single base double-counts or hogs Turrets before others reach 4-6.
  std::vector<int> turretCounts(depots.size(), 0);
  for (size_t k = 0; k < turrets.size(); ++k)
  {
    int bestIdx = -1;
    double bestD = 16.0001;
    for (size_t i = 0; i < depots.size(); ++i)
    {
      const double dd = tileDist(turrets[k], depots[i]);
      if (dd < bestD) { bestD = dd; bestIdx = static_cast<int>(i); }
    }
    if (bestIdx >= 0) turretCounts[static_cast<size_t>(bestIdx)] += 1;
  }

  struct DepotInfo { BWAPI::TilePosition tp; int nearTurrets; bool isExpansion; };
  std::vector<DepotInfo> ordered;
  for (size_t i = 0; i < depots.size(); ++i)
  {
    if (turretCounts[i] >= 6) continue;
    const bool isExp = st.selfBase.isValid() && tileDist(depots[i], st.selfBase) > 8.0;
    ordered.push_back(DepotInfo{ depots[i], turretCounts[i], isExp });
  }
  if (ordered.empty()) return BWAPI::TilePositions::None;
  std::sort(ordered.begin(), ordered.end(), [](const DepotInfo& a, const DepotInfo& b)
  {
    if (a.nearTurrets != b.nearTurrets) return a.nearTurrets < b.nearTurrets;
    if (a.isExpansion != b.isExpansion) return a.isExpansion && !b.isExpansion;
    return false;
  });

  const BWAPI::UnitType tType = BWAPI::UnitTypes::Terran_Missile_Turret;
  const int tw = tType.tileWidth();
  const int th = tType.tileHeight();
  const BWAPI::Unitset& geysers = BWAPI::Broodwar->getStaticGeysers();

  for (size_t di = 0; di < ordered.size(); ++di)
  {
    const BWAPI::TilePosition& dp = ordered[di].tp;
    const int dElev = BWAPI::Broodwar->getGroundHeight(dp.x + 1, dp.y + 1) / 2;
    const int depotEdgeDist = std::min(std::min(dp.x, dp.y), std::min(mw - 4 - dp.x, mh - 3 - dp.y));
    const double bcx = dp.x + 2.0;
    const double bcy = dp.y + 1.5;
    const BWAPI::Position dpos = baseCenter(dp);

    std::vector<std::pair<double, double>> localRes;
    for (size_t i = 0; i < st.mineralSpots.size(); ++i)
    {
      const BWAPI::TilePosition& mt = st.mineralSpots[i].tile;
      if (!mt.isValid() || tileDist(mt, dp) > 11.0) continue;
      if ((BWAPI::Broodwar->getGroundHeight(mt.x, mt.y) / 2) != dElev) continue;
      localRes.push_back(std::make_pair(mt.x + 1.0, mt.y + 0.5));
    }
    for (auto& g : geysers)
    {
      if (!g || !g->exists()) continue;
      const BWAPI::TilePosition gt = g->getTilePosition();
      if (!gt.isValid() || tileDist(gt, dp) > 11.0) continue;
      if ((BWAPI::Broodwar->getGroundHeight(gt.x, gt.y) / 2) != dElev) continue;
      localRes.push_back(std::make_pair(gt.x + 2.0, gt.y + 1.0));
    }

    BWAPI::TilePosition bestTile = BWAPI::TilePositions::None;
    double bestScore = -1e18;

    for (int dy = -12; dy <= 12; ++dy)
    {
      for (int dx = -12; dx <= 12; ++dx)
      {
        const int tx = dp.x + dx;
        const int ty = dp.y + dy;
        if (tx < 2 || ty < 2 || tx + tw >= mw - 2 || ty + th >= mh - 2) continue;
        const int edgeDist = std::min(std::min(tx, ty), std::min(mw - tw - tx, mh - th - ty));
        if (edgeDist < 3) continue;  // avoid map-edge corners where drops rarely route

        const double cx = tx + tw * 0.5;
        const double cy = ty + th * 0.5;
        const double distD = std::sqrt((cx - bcx) * (cx - bcx) + (cy - bcy) * (cy - bcy));
        if (distD < 3.5 || distD > 12.5) continue;

        if ((BWAPI::Broodwar->getGroundHeight(tx, ty) / 2) != dElev) continue;
        if (rectsOverlap(dp.x - 1, dp.y - 1, dp.x + 6 + 1, dp.y + 3 + 1, tx, ty, tx + tw, ty + th)) continue;

        bool exitHit = false;
        for (size_t k = 0; k < factoryExits.size(); ++k)
        {
          const GuardBox& g = factoryExits[k];
          if (rectsOverlap(g.x0, g.y0, g.x1, g.y1, tx, ty, tx + tw, ty + th)) { exitHit = true; break; }
        }
        if (exitHit) continue;

        bool turretClose = false;
        for (size_t k = 0; k < turrets.size(); ++k)
          if (tileDist(turrets[k], BWAPI::TilePosition(tx, ty)) < 3.6) { turretClose = true; break; }
        if (turretClose) continue;

        bool blocksMining = false;
        double minResD = 1e9;
        for (size_t m = 0; m < localRes.size(); ++m)
        {
          if (pointNearSegment(cx, cy, bcx, bcy, localRes[m].first, localRes[m].second, 1.8))
          {
            blocksMining = true;
            break;
          }
          const double rdx = cx - localRes[m].first;
          const double rdy = cy - localRes[m].second;
          const double rd = std::sqrt(rdx * rdx + rdy * rdy);
          if (rd < minResD) minResD = rd;
        }
        if (blocksMining) continue;
        if (overlapsReservedExpansion(rt, dp, tx, ty, tx + tw, ty + th, dElev)) continue;

        const BWAPI::TilePosition tp(tx, ty);
        if (!placementReady(rt, tp, tType, false)) continue;
        if (!BWAPI::Broodwar->hasPath(dpos, tileToCenter(tp, tw, th))) continue;

        double score = 0.0;
        if (edgeDist >= 7) score += 20.0;
        else if (edgeDist < depotEdgeDist - 1) score -= 25.0;
        if (minResD >= 1.5 && minResD <= 5.5) score += 22.0;
        // Pair a Turret with any Bunker that lacks detection coverage nearby.
        bool coversUncoveredBunker = false;
        for (size_t bk = 0; bk < bunkers.size(); ++bk)
        {
          if (tileDist(bunkers[bk], tp) > 5.5) continue;
          bool alreadyCovered = false;
          for (size_t tk = 0; tk < turrets.size(); ++tk)
          {
            if (tileDist(turrets[tk], bunkers[bk]) <= 6.5) { alreadyCovered = true; break; }
          }
          if (!alreadyCovered) { coversUncoveredBunker = true; break; }
        }
        if (coversUncoveredBunker) score += 18.0;
        if (distD >= 5.0 && distD <= 8.5) score += 8.0;
        else score -= std::fabs(distD - 6.75) * 1.5;

        if (score > bestScore)
        {
          bestScore = score;
          bestTile = tp;
        }
      }
    }
    if (bestTile.isValid()) return bestTile;
  }
  return BWAPI::TilePositions::None;
}

void TerranStrategy::maintainBase(Runtime& rt)
{
  resumeAbandonedBuildings(rt);
  repairDamagedBuildings(rt);
  manageBunkers(rt);
  manageForwardFortification(rt);
  manageCombatRepairScvs(rt);
  manageNukes(rt);
}

void TerranStrategy::manageForwardFortification(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  const PlayerState& b = rt.bb();
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();

  // Validate existing forward engineer SCV & pull it home if low HP or threatened.
  BWAPI::Unit scv = (rt.forwardScvId_ >= 0) ? BWAPI::Broodwar->getUnit(rt.forwardScvId_) : nullptr;
  if (!scv || !scv->exists() || !scv->isCompleted() || !scv->getType().isWorker())
  {
    scv = nullptr;
    rt.forwardScvId_ = -1;
  }
  else
  {
    bool enemyDanger = false;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (et.isWorker() || et.isBeacon() || et.isSpecialBuilding()) continue;
        if (et.isBuilding() && et != BWAPI::UnitTypes::Protoss_Photon_Cannon &&
            et != BWAPI::UnitTypes::Zerg_Sunken_Colony && et != BWAPI::UnitTypes::Terran_Bunker)
          continue;
        if (scv->getDistance(eu) <= static_cast<int>(6.5 * 32)) { enemyDanger = true; break; }
      }
      if (enemyDanger) break;
    }
    if (scv->getHitPoints() < 25 || enemyDanger)
    {
      const BWAPI::Position safePos = rt.homeGuardPos_.isValid()
                                          ? rt.homeGuardPos_
                                          : (b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None);
      if (safePos.isValid() && rt.allowAction(ApmPriority::Critical) && scv->move(safePos))
        rt.commitAction();
      scv = nullptr;
      rt.forwardScvId_ = -1;
    }
  }

  // Clear forward anchor when not actively attacking with a large corps.
  if (b.mode != "attack" || frame < rt.elasticRetreatUntilFrame_ ||
      b.ownDepotPos.size() < 2 || b.workers < 36 || b.mineralWorkers < 22 ||
      b.armySupply < 50.0 || rt.lastStrikeSupply_ < 40.0 || rt.strikeSquadIds_.size() < 14)
  {
    rt.forwardAnchorPos_ = BWAPI::Positions::None;
    if (rt.forwardScvId_ >= 0)
    {
      BWAPI::Unit fscv = BWAPI::Broodwar->getUnit(rt.forwardScvId_);
      const BWAPI::Position homeRef = rt.homeGuardPos_.isValid()
          ? rt.homeGuardPos_
          : (b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None);
      if (fscv && fscv->exists() && !fscv->isConstructing() && homeRef.isValid() &&
          b.selfBase.isValid() && fscv->getDistance(baseCenter(b.selfBase)) > 12 * 32)
      {
        if (rt.allowAction(ApmPriority::Standard) && fscv->move(homeRef))
          rt.commitAction();
      }
      rt.forwardScvId_ = -1;
    }
    return;
  }

  if (frame - lastForwardFortFrame_ < 36) return;
  lastForwardFortFrame_ = frame;

  // Compute strike force center, supply, and Marine count.
  double sx = 0.0, sy = 0.0;
  int strikeCount = 0;
  double strikeSupply = 0.0;
  int strikeMarines = 0;
  std::vector<BWAPI::Position> strikeSiegedPos;
  for (size_t i = 0; i < b.combatUnits.size(); ++i)
  {
    BWAPI::Unit u = b.combatUnits[i];
    if (!u || !u->exists() || !u->isCompleted() || u->isLoaded()) continue;
    if (rt.strikeSquadIds_.find(u->getID()) == rt.strikeSquadIds_.end()) continue;
    const BWAPI::Position up = u->getPosition();
    if (!up.isValid()) continue;
    sx += up.x;
    sy += up.y;
    ++strikeCount;
    strikeSupply += static_cast<double>(u->getType().supplyRequired()) * 0.5;
    if (u->getType() == BWAPI::UnitTypes::Terran_Marine) ++strikeMarines;
    if (u->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) strikeSiegedPos.push_back(up);
  }
  if (strikeCount < 6 || b.workers < 24) return;
  const BWAPI::Position strikeCenter(static_cast<int>(sx / strikeCount),
                                     static_cast<int>(sy / strikeCount));

  bool farFromOwnBases = true;
  for (size_t i = 0; i < b.ownDepotPos.size(); ++i)
  {
    if (strikeCenter.getDistance(b.ownDepotPos[i]) < 18.0 * 32.0) { farFromOwnBases = false; break; }
  }
  if (!farFromOwnBases) return;

  double localEnemySupply = 0.0;
  for (BWAPI::Player e : BWAPI::Broodwar->enemies())
  {
    if (!e || e->isDefeated()) continue;
    for (auto& eu : e->getUnits())
    {
      if (!eu || !eu->exists()) continue;
      const BWAPI::UnitType et = eu->getType();
      if (et.isWorker() || et.isBuilding() || et.isBeacon() || et.isSpecialBuilding()) continue;
      if (eu->getDistance(strikeCenter) <= 12.0 * 32.0)
        localEnemySupply += static_cast<double>(et.supplyRequired()) * 0.5;
    }
  }
  if (localEnemySupply > strikeSupply * 1.1) return;

  // Establish or advance the forward fortification anchor 3..7 tiles behind strikeCenter toward home.
  const BWAPI::Position backRef = rt.homeGuardPos_.isValid()
                                      ? rt.homeGuardPos_
                                      : (b.selfBase.isValid() ? baseCenter(b.selfBase) : strikeCenter);
  if (!rt.forwardAnchorPos_.isValid() ||
      strikeCenter.getDistance(rt.forwardAnchorPos_) >= 12.0 * 32.0)
  {
    double vx = static_cast<double>(backRef.x - strikeCenter.x);
    double vy = static_cast<double>(backRef.y - strikeCenter.y);
    const double vl = std::sqrt(vx * vx + vy * vy);
    if (vl > 32.0) { vx /= vl; vy /= vl; } else { vx = 0.0; vy = 1.0; }
    const int cx = std::max(4, std::min(mw - 5, static_cast<int>((strikeCenter.x + vx * 5.0 * 32.0) / 32.0)));
    const int cy = std::max(4, std::min(mh - 5, static_cast<int>((strikeCenter.y + vy * 5.0 * 32.0) / 32.0)));

    BWAPI::Position bestAnchor = BWAPI::Positions::None;
    double bestAnchorScore = -1e18;
    for (int oy = -3; oy <= 3; ++oy)
    {
      for (int ox = -3; ox <= 3; ++ox)
      {
        const int tx = cx + ox;
        const int ty = cy + oy;
        if (tx < 2 || ty < 2 || tx >= mw - 2 || ty >= mh - 2) continue;
        if (!isTileFullyWalkable(tx, ty, mw, mh)) continue;
        const BWAPI::Position pos(tx * 32 + 16, ty * 32 + 16);
        const double dStrike = pos.getDistance(strikeCenter);
        if (dStrike < 3.0 * 32.0 || dStrike > 8.0 * 32.0) continue;
        if (!BWAPI::Broodwar->hasPath(strikeCenter, pos)) continue;
        const int elev = BWAPI::Broodwar->getGroundHeight(tx, ty) / 2;
        const double sc = static_cast<double>(elev) * 20.0 - std::fabs(dStrike - 5.0 * 32.0) * 0.25;
        if (sc > bestAnchorScore) { bestAnchorScore = sc; bestAnchor = pos; }
      }
    }
    if (bestAnchor.isValid())
    {
      rt.forwardAnchorPos_ = bestAnchor;
      rt.forwardAnchorFrame_ = frame;
      rt.recordEvent("push: forward SimCity anchor at (" +
                     std::to_string(bestAnchor.x / 32) + "," +
                     std::to_string(bestAnchor.y / 32) + ")");
    }
  }
  if (!rt.forwardAnchorPos_.isValid()) return;

  // Count existing/pending forward Turrets & Bunkers near the anchor.
  int nearTurrets = 0;
  int nearBunkers = 0;
  bool hasPendingForward = false;
  std::vector<BWAPI::Position> nearTurretPos;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists()) continue;
    const BWAPI::UnitType ut = u->getType();
    if (ut == BWAPI::UnitTypes::Terran_Missile_Turret &&
        u->getDistance(rt.forwardAnchorPos_) <= 11 * 32)
    {
      ++nearTurrets;
      nearTurretPos.push_back(u->getPosition());
    }
    else if (ut == BWAPI::UnitTypes::Terran_Bunker &&
             u->getDistance(rt.forwardAnchorPos_) <= 12 * 32)
    {
      ++nearBunkers;
    }
  }
  for (size_t i = 0; i < rt.pendingBuilds_.size(); ++i)
  {
    const Runtime::PendingBuild& pb = rt.pendingBuilds_[i];
    if (!pb.tile.isValid()) continue;
    const BWAPI::Position pc = tileToCenter(pb.tile, pb.type.tileWidth(), pb.type.tileHeight());
    if (pc.getDistance(rt.forwardAnchorPos_) <= 12.0 * 32.0)
    {
      hasPendingForward = true;
      if (pb.type == BWAPI::UnitTypes::Terran_Missile_Turret)
      {
        ++nearTurrets;
        nearTurretPos.push_back(pc);
      }
      else if (pb.type == BWAPI::UnitTypes::Terran_Bunker)
      {
        ++nearBunkers;
      }
    }
  }

  // Acquire 1 dedicated forward engineer SCV if needed.
  if (!scv)
  {
    int bestScvDist = 0x7fffffff;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->isCompleted() || !u->getType().isWorker()) continue;
      if (u->isConstructing() || u->isRepairing() || u->isGatheringGas() || u->isCarryingGas()) continue;
      if (u->isCarryingMinerals()) continue;
      if (isWorkerReserved(rt, u->getID())) continue;
      if (!u->hasPath(rt.forwardAnchorPos_)) continue;
      int d = u->getDistance(rt.forwardAnchorPos_);
      if (u->isIdle()) d -= 50000;
      if (d < bestScvDist) { bestScvDist = d; scv = u; }
    }
    if (!scv) return;
    rt.forwardScvId_ = scv->getID();
  }

  if (scv->isConstructing() || scv->getOrder() == BWAPI::Orders::PlaceBuilding) return;

  // Priority A: Field-repair damaged frontline mech/fortifications.
  BWAPI::Unit repairTarget = nullptr;
  int bestRepairPct = 95;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType ut = u->getType();
    const bool repairable = (ut == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
                             ut == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
                             ut == BWAPI::UnitTypes::Terran_Goliath ||
                             ut == BWAPI::UnitTypes::Terran_Vulture ||
                             ut == BWAPI::UnitTypes::Terran_Bunker ||
                             ut == BWAPI::UnitTypes::Terran_Missile_Turret);
    if (!repairable) continue;
    if (u->getDistance(rt.forwardAnchorPos_) > 14 * 32) continue;
    const int maxHp = ut.maxHitPoints();
    if (maxHp <= 0 || u->getHitPoints() >= maxHp) continue;
    const int pct = u->getHitPoints() * 100 / maxHp;
    if (pct < bestRepairPct) { bestRepairPct = pct; repairTarget = u; }
  }
  if (repairTarget && self->minerals() >= 10)
  {
    if (scv->getOrder() != BWAPI::Orders::Repair || scv->getOrderTarget() != repairTarget)
    {
      if (rt.allowAction(ApmPriority::Standard) && scv->repair(repairTarget))
        rt.commitAction();
    }
    return;
  }

  int pendM = 0, pendG = 0;
  rt.pendingBuildCost(pendM, pendG);
  const int availM = self->minerals() - pendM;
  const int ax = rt.forwardAnchorPos_.x / 32;
  const int ay = rt.forwardAnchorPos_.y / 32;

  auto sideOpen2x2 = [&](int sx0, int sy0, int sx1, int sy1) -> bool
  {
    for (int py = sy0; py < sy1; ++py)
      for (int px = sx0; px < sx1; ++px)
        if (!isTileFullyWalkable(px, py, mw, mh)) return false;
    return true;
  };

  // Priority B: Forward Missile Turret (anti-DT / Shuttle / air detection).
  if (!hasPendingForward && nearTurrets < 2 && availM >= 220 &&
      b.countDone(BWAPI::UnitTypes::Terran_Engineering_Bay) > 0)
  {
    const BWAPI::UnitType tType = BWAPI::UnitTypes::Terran_Missile_Turret;
    BWAPI::TilePosition bestTile = BWAPI::TilePositions::None;
    double bestTurretScore = -1e18;
    for (int ty = ay - 7; ty <= ay + 7; ++ty)
    {
      for (int tx = ax - 7; tx <= ax + 7; ++tx)
      {
        if (tx < 2 || ty < 2 || tx + 3 >= mw || ty + 3 >= mh) continue;
        const BWAPI::TilePosition tp(tx, ty);
        const BWAPI::Position tc = tileToCenter(tp, 2, 2);
        const double dAnchor = tc.getDistance(rt.forwardAnchorPos_);
        if (dAnchor < 3.0 * 32.0 || dAnchor > 7.5 * 32.0) continue;
        bool tooClose = false;
        for (size_t k = 0; k < nearTurretPos.size(); ++k)
        {
          if (nearTurretPos[k].getDistance(tc) < 3.5 * 32.0) { tooClose = true; break; }
        }
        if (tooClose) continue;
        if (!placementReady(rt, tp, tType, false)) continue;
        const int tElev = BWAPI::Broodwar->getGroundHeight(tx, ty) / 2;
        if (overlapsReservedExpansion(rt, BWAPI::TilePositions::None, tx, ty, tx + 2, ty + 2, tElev)) continue;
        if (!BWAPI::Broodwar->hasPath(scv->getPosition(), tc)) continue;
        double score = -std::fabs(dAnchor - 4.8 * 32.0) * 0.2;
        for (size_t k = 0; k < strikeSiegedPos.size(); ++k)
        {
          if (strikeSiegedPos[k].getDistance(tc) <= 7.0 * 32.0) { score += 12.0; break; }
        }
        if (score > bestTurretScore) { bestTurretScore = score; bestTile = tp; }
      }
    }
    if (bestTile.isValid() && rt.allowAction(ApmPriority::Standard) && scv->build(tType, bestTile))
    {
      rt.commitAction();
      Runtime::PendingBuild pb;
      pb.type = tType;
      pb.tile = bestTile;
      pb.workerId = scv->getID();
      pb.startFrame = frame;
      pb.label = "forwardTurret";
      rt.pendingBuilds_.push_back(pb);
      rt.recordEvent("push: build forward Turret at (" + std::to_string(bestTile.x) + "," +
                     std::to_string(bestTile.y) + ")");
      return;
    }
  }

  // Priority C: Forward Bunker with guaranteed 2x2 Tank pass-through clearance.
  if (!hasPendingForward && nearBunkers == 0 && availM >= 260 &&
      strikeMarines >= 4 && b.countDone(BWAPI::UnitTypes::Terran_Barracks) > 0)
  {
    const BWAPI::UnitType bType = BWAPI::UnitTypes::Terran_Bunker;
    const int bw = bType.tileWidth();
    const int bh = bType.tileHeight();
    BWAPI::TilePosition bestTile = BWAPI::TilePositions::None;
    double bestBunkerScore = -1e18;
    for (int ty = ay - 7; ty <= ay + 7; ++ty)
    {
      for (int tx = ax - 7; tx <= ax + 7; ++tx)
      {
        if (tx < 2 || ty < 2 || tx + bw + 2 >= mw || ty + bh + 2 >= mh) continue;
        const BWAPI::TilePosition tp(tx, ty);
        const BWAPI::Position tc = tileToCenter(tp, bw, bh);
        const double dAnchor = tc.getDistance(rt.forwardAnchorPos_);
        if (dAnchor < 2.5 * 32.0 || dAnchor > 6.5 * 32.0) continue;
        const bool passOk = sideOpen2x2(tx - 2, ty, tx, ty + 2) ||
                            sideOpen2x2(tx + bw, ty, tx + bw + 2, ty + 2) ||
                            sideOpen2x2(tx, ty - 2, tx + 2, ty) ||
                            sideOpen2x2(tx, ty + bh, tx + 2, ty + bh + 2);
        if (!passOk) continue;
        if (!placementReady(rt, tp, bType, false)) continue;
        if (!BWAPI::Broodwar->hasPath(scv->getPosition(), tc)) continue;
        const int elev = BWAPI::Broodwar->getGroundHeight(tx, ty) / 2;
        if (overlapsReservedExpansion(rt, BWAPI::TilePositions::None, tx, ty, tx + bw, ty + bh, elev)) continue;
        const double score = static_cast<double>(elev) * 18.0 - std::fabs(dAnchor - 4.0 * 32.0) * 0.25;
        if (score > bestBunkerScore) { bestBunkerScore = score; bestTile = tp; }
      }
    }
    if (bestTile.isValid() && rt.allowAction(ApmPriority::Standard) && scv->build(bType, bestTile))
    {
      rt.commitAction();
      Runtime::PendingBuild pb;
      pb.type = bType;
      pb.tile = bestTile;
      pb.workerId = scv->getID();
      pb.startFrame = frame;
      pb.label = "forwardBunker";
      rt.pendingBuilds_.push_back(pb);
      rt.recordEvent("push: build forward Bunker at (" + std::to_string(bestTile.x) + "," +
                     std::to_string(bestTile.y) + ")");
      return;
    }
  }

  // Stage engineer SCV safely 4 tiles behind forwardAnchorPos_.
  if (scv->getDistance(rt.forwardAnchorPos_) > 7 * 32 && !scv->isRepairing())
  {
    double vx = static_cast<double>(backRef.x - rt.forwardAnchorPos_.x);
    double vy = static_cast<double>(backRef.y - rt.forwardAnchorPos_.y);
    const double vl = std::sqrt(vx * vx + vy * vy);
    if (vl > 32.0) { vx /= vl; vy /= vl; } else { vx = 0.0; vy = 1.0; }
    const BWAPI::Position waitPos(
        std::max(64, std::min(mw * 32 - 64, rt.forwardAnchorPos_.x + static_cast<int>(vx * 4.0 * 32.0))),
        std::max(64, std::min(mh * 32 - 64, rt.forwardAnchorPos_.y + static_cast<int>(vy * 4.0 * 32.0))));
    if (waitPos.isValid() &&
        !(scv->getOrder() == BWAPI::Orders::Move &&
          scv->getOrderTargetPosition().isValid() &&
          scv->getOrderTargetPosition().getDistance(waitPos) <= 3 * 32))
    {
      if (rt.allowAction(ApmPriority::Standard) && scv->move(waitPos))
        rt.commitAction();
    }
  }
}

void TerranStrategy::manageBunkers(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const PlayerState& b = rt.bb();
  const int frame = BWAPI::Broodwar->getFrameCount();

  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted() || u->getType() != BWAPI::UnitTypes::Terran_Bunker)
      continue;
    const int bid = u->getID();
    const BWAPI::Position bp = u->getPosition();
    bool enemyNear = false;
    bool enemyGroundNear = false;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const int d = eu->getDistance(bp);
        if (d <= 26 * 32) enemyNear = true;
        if (d <= 18 * 32 && !eu->getType().isFlyer()) enemyGroundNear = true;
      }
    }
    if (enemyNear) bunkerLastThreatFrame_[bid] = frame;
    const std::map<int, int>::const_iterator thrIt = bunkerLastThreatFrame_.find(bid);
    const bool threatActive = enemyNear || (thrIt != bunkerLastThreatFrame_.end() && (frame - thrIt->second) < 360);

    const bool isFrontBunker = (b.ownDepotPos.size() < 2) ||
                               !rt.homeGuardPos_.isValid() ||
                               (u->getDistance(rt.homeGuardPos_) <= 18 * 32) ||
                               (rt.forwardAnchorPos_.isValid() && u->getDistance(rt.forwardAnchorPos_) <= 14 * 32);
    const int desiredGarrison = threatActive ? 4 : ((b.mode == "attack") ? (isFrontBunker ? 2 : 0) : (isFrontBunker ? 2 : 1));
    const int loadedCount = static_cast<int>(u->getLoadedUnits().size());

    int inboundCount = 0;
    for (auto& f : self->getUnits())
    {
      if (!f || !f->exists() || !f->isCompleted() || f->isLoaded()) continue;
      const BWAPI::UnitType ft = f->getType();
      if (ft != BWAPI::UnitTypes::Terran_Marine && ft != BWAPI::UnitTypes::Terran_Firebat) continue;
      const BWAPI::Order ord = f->getOrder();
      if (ord == BWAPI::Orders::EnterTransport && f->getOrderTarget() == u)
        ++inboundCount;
    }

    const std::map<int, int>::const_iterator loadIt = bunkerLoadFrame_.find(bid);
    const bool loadCooldown = (!enemyNear && loadIt != bunkerLoadFrame_.end() && (frame - loadIt->second) < 48);
    if (!loadCooldown && (loadedCount + inboundCount) < desiredGarrison && u->getSpaceRemaining() > 0)
    {
      BWAPI::Unit bestUnit = nullptr;
      int bestDist = 0x7fffffff;
      for (auto& f : self->getUnits())
      {
        if (!f || !f->exists() || !f->isCompleted() || f->isLoaded()) continue;
        const BWAPI::UnitType ft = f->getType();
        const bool isMarine = (ft == BWAPI::UnitTypes::Terran_Marine);
        const bool isFirebat = (ft == BWAPI::UnitTypes::Terran_Firebat && b.enemyHasZerg && enemyGroundNear);
        if (!isMarine && !isFirebat) continue;
        const BWAPI::Order ord = f->getOrder();
        if (ord == BWAPI::Orders::EnterTransport) continue;
        if (rt.strikeSquadIds_.find(f->getID()) != rt.strikeSquadIds_.end() &&
            b.mode != "defend" && !threatActive)
          continue;
        const int d = f->getDistance(bp);
        if (d > 18 * 32 || d >= bestDist) continue;
        if (!f->hasPath(bp)) continue;
        bestDist = d;
        bestUnit = f;
      }
      if (bestUnit && rt.allowAction(ApmPriority::Standard) && u->load(bestUnit))
      {
        rt.commitAction();
        bunkerLoadFrame_[bid] = frame;
        bunkerUnloadFrame_[bid] = frame + 144;
        rt.recordEvent("cmd: bunker load " + bestUnit->getType().getName());
      }
    }
    else if (!threatActive && loadedCount > desiredGarrison)
    {
      const std::map<int, int>::const_iterator unloadIt = bunkerUnloadFrame_.find(bid);
      if (unloadIt == bunkerUnloadFrame_.end() || (frame - unloadIt->second) >= 96)
      {
        if (rt.allowAction(ApmPriority::Standard))
        {
          const BWAPI::Unitset loaded = u->getLoadedUnits();
          for (auto& lu : loaded)
          {
            if (lu && lu->exists() && u->unload(lu))
            {
              rt.commitAction();
              bunkerUnloadFrame_[bid] = frame;
              bunkerLoadFrame_[bid] = frame + 132;
              rt.recordEvent("cmd: bunker unload extra defender for mobile army");
              break;
            }
          }
        }
      }
    }
  }
}

void TerranStrategy::resumeAbandonedBuildings(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  const std::vector<BWAPI::Unit>& list = rt.bb().unfinishedBuildings;
  for (size_t i = 0; i < list.size(); ++i)
  {
    BWAPI::Unit b = list[i];
    if (!b || !b->exists() || b->isCompleted()) continue;
    if (b->isUnderAttack()) continue;
    BWAPI::Unit bu = b->getBuildUnit();
    if (bu && bu->exists() && bu->isConstructing()) continue;
    bool enemyNearSite = false;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (et.isWorker() || et.isBeacon() || et.isSpecialBuilding()) continue;
        if ((et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
             et == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode) &&
            eu->getDistance(b) <= 14 * 32)
        {
          enemyNearSite = true;
          break;
        }
        if ((et.canAttack() || et == BWAPI::UnitTypes::Terran_Bunker) &&
            eu->getDistance(b) <= 9 * 32)
        {
          enemyNearSite = true;
          break;
        }
      }
      if (enemyNearSite) break;
    }
    if (enemyNearSite) continue;
    const int id = b->getID();
    const std::map<int, int>::iterator it = resumeTriedFrame_.find(id);
    if (it != resumeTriedFrame_.end() && frame - it->second < 120) continue;
    BWAPI::Unit worker = nullptr;
    int best = 0x7fffffff;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (!u->getType().isWorker() || !u->isCompleted() || u->isConstructing()) continue;
      if (isWorkerReserved(rt, u->getID())) continue;
      if (u->isGatheringGas() || u->isCarryingGas()) continue;
      const bool avail = u->isIdle() || u->isGatheringMinerals() || u->isCarryingMinerals();
      if (!avail) continue;
      int d = u->getDistance(b);
      if (u->isIdle()) d -= 100000;
      if (d < best) { best = d; worker = u; }
    }
    if (!worker) continue;
    if (!rt.allowAction(ApmPriority::Standard)) break;
    resumeTriedFrame_[id] = frame;
    bool ok = worker->rightClick(b);
    if (!ok) ok = worker->repair(b);
    if (ok)
    {
      rt.commitAction();
      rt.logOnce("resume:" + std::to_string(id),
                 "exec: resuming construction of " + b->getType().getName() + " at (" +
                 std::to_string(b->getTilePosition().x) + "," + std::to_string(b->getTilePosition().y) + ")");
      rt.recordEvent("cmd: worker#" + std::to_string(worker->getID()) + " resume " + b->getType().getName() +
                     " at (" + std::to_string(b->getTilePosition().x) + "," + std::to_string(b->getTilePosition().y) + ")");
    }
  }
}

void TerranStrategy::repairDamagedBuildings(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self || self->minerals() < 5) return;

  const int frame = BWAPI::Broodwar->getFrameCount();
  int totalWorkers = 0;
  int activeRepairers = 0;
  std::map<int, int> repairersOn;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->getType().isWorker() || !u->isCompleted()) continue;
    ++totalWorkers;
    if (u->isRepairing() || u->getOrder() == BWAPI::Orders::Repair)
    {
      ++activeRepairers;
      BWAPI::Unit tgt = u->getOrderTarget();
      if (tgt && tgt->exists()) repairersOn[tgt->getID()] += 1;
    }
  }
  const int maxTotalRepairers = std::min(4, std::max(1, totalWorkers / 3));
  if (activeRepairers >= maxTotalRepairers) return;

  struct DamagedBldg { BWAPI::Unit u; int prio; };
  std::vector<DamagedBldg> damaged;
  const PlayerState& bb = rt.bb();
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType t = u->getType();
    const bool isHomeMech =
        (t == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
         t == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
         t == BWAPI::UnitTypes::Terran_Goliath);
    if (!t.isBuilding() && !isHomeMech) continue;
    const int maxHp = t.maxHitPoints();
    if (maxHp <= 0 || u->getHitPoints() >= maxHp) continue;
    const int hpPct = u->getHitPoints() * 100 / maxHp;
    if (isHomeMech)
    {
      if (hpPct >= 85) continue;
      bool nearHome = rt.homeGuardPos_.isValid() && u->getDistance(rt.homeGuardPos_) <= 16 * 32;
      if (!nearHome)
      {
        for (size_t di = 0; di < bb.ownDepotPos.size(); ++di)
        {
          if (u->getDistance(bb.ownDepotPos[di]) <= 16 * 32) { nearHome = true; break; }
        }
      }
      if (!nearHome) continue;
      damaged.push_back(DamagedBldg{ u, hpPct - 35 });
      continue;
    }
    int prio = hpPct;
    if (t == BWAPI::UnitTypes::Terran_Bunker || t == BWAPI::UnitTypes::Terran_Command_Center ||
        t == BWAPI::UnitTypes::Terran_Missile_Turret)
      prio -= 50;
    damaged.push_back(DamagedBldg{ u, prio });
  }
  if (damaged.empty()) return;
  std::sort(damaged.begin(), damaged.end(),
            [](const DamagedBldg& a, const DamagedBldg& b) { return a.prio < b.prio; });

  for (size_t i = 0; i < damaged.size() && activeRepairers < maxTotalRepairers; ++i)
  {
    BWAPI::Unit b = damaged[i].u;
    const BWAPI::UnitType t = b->getType();
    const int maxHp = t.maxHitPoints();
    const bool critical = (t == BWAPI::UnitTypes::Terran_Bunker ||
                           t == BWAPI::UnitTypes::Terran_Command_Center ||
                           t == BWAPI::UnitTypes::Terran_Missile_Turret ||
                           t == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
                           t == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
                           b->getHitPoints() * 100 < maxHp * 50);
    const int desired = critical ? 2 : 1;
    if (repairersOn[b->getID()] >= desired) continue;

    const int id = b->getID();
    const std::map<int, int>::iterator it = repairTriedFrame_.find(id);
    if (it != repairTriedFrame_.end() && frame - it->second < 48) continue;

    BWAPI::Unit worker = nullptr;
    int best = 0x7fffffff;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists()) continue;
      if (!u->getType().isWorker() || !u->isCompleted()) continue;
      if (u->isConstructing() || u->isRepairing() || u->getOrder() == BWAPI::Orders::Repair) continue;
      if (isWorkerReserved(rt, u->getID())) continue;
      if (u->isGatheringGas() || u->isCarryingGas()) continue;
      const bool avail = u->isIdle() || u->isGatheringMinerals() || u->isCarryingMinerals();
      if (!avail) continue;
      if (!u->hasPath(b)) continue;
      int d = u->getDistance(b);
      if (u->isIdle()) d -= 100000;
      if (d < best) { best = d; worker = u; }
    }
    if (!worker) break;
    if (!rt.allowAction(ApmPriority::Standard)) break;
    repairTriedFrame_[id] = frame;
    if (worker->repair(b))
    {
      rt.commitAction();
      ++activeRepairers;
      repairersOn[id] += 1;
      rt.recordEvent("cmd: worker#" + std::to_string(worker->getID()) + " repair " + t.getName() +
                     " (" + std::to_string(b->getHitPoints()) + "/" + std::to_string(maxHp) + ")");
    }
  }
}

void TerranStrategy::microSpecialUnits(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const PlayerState& b = rt.bb();
  const bool hasStim = self->hasResearched(BWAPI::TechTypes::Stim_Packs);
  const bool hasSiege = self->hasResearched(BWAPI::TechTypes::Tank_Siege_Mode);

  const int frame = BWAPI::Broodwar->getFrameCount();
  const int mapW = BWAPI::Broodwar->mapWidth();
  const int mapH = BWAPI::Broodwar->mapHeight();

  // Track & prune remembered enemy Siege Tanks / static defenses for high-ground counter-battery.
  for (BWAPI::Player e : BWAPI::Broodwar->enemies())
  {
    if (!e || e->isDefeated()) continue;
    for (auto& eu : e->getUnits())
    {
      if (!eu || !eu->exists()) continue;
      const BWAPI::UnitType et = eu->getType();
      if (et != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode &&
          et != BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode &&
          et != BWAPI::UnitTypes::Terran_Bunker &&
          et != BWAPI::UnitTypes::Protoss_Photon_Cannon &&
          et != BWAPI::UnitTypes::Zerg_Sunken_Colony &&
          et != BWAPI::UnitTypes::Zerg_Lurker)
        continue;
      const BWAPI::Position ep = eu->getPosition();
      if (!ep.isValid()) continue;
      const int tx = std::max(0, std::min(mapW - 1, ep.x / 32));
      const int ty = std::max(0, std::min(mapH - 1, ep.y / 32));
      const int elev = BWAPI::Broodwar->getGroundHeight(tx, ty) / 2;
      knownEnemyTanks_[eu->getID()] = RememberedThreat{ ep, frame, elev };
    }
  }
  for (std::map<int, RememberedThreat>::iterator it = knownEnemyTanks_.begin(); it != knownEnemyTanks_.end(); )
  {
    if (frame - it->second.lastSeenFrame > 1080)
    {
      it = knownEnemyTanks_.erase(it);
      continue;
    }
    const int tx = std::max(0, std::min(mapW - 1, it->second.pos.x / 32));
    const int ty = std::max(0, std::min(mapH - 1, it->second.pos.y / 32));
    if (BWAPI::Broodwar->isVisible(tx, ty))
    {
      bool stillThere = false;
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          const BWAPI::UnitType et = eu->getType();
          if (et != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode &&
              et != BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode &&
              et != BWAPI::UnitTypes::Terran_Bunker &&
              et != BWAPI::UnitTypes::Protoss_Photon_Cannon &&
              et != BWAPI::UnitTypes::Zerg_Sunken_Colony &&
              et != BWAPI::UnitTypes::Zerg_Lurker)
            continue;
          if (eu->getDistance(it->second.pos) <= 3 * 32) { stillThere = true; break; }
        }
        if (stillThere) break;
      }
      if (!stillThere)
      {
        it = knownEnemyTanks_.erase(it);
        continue;
      }
    }
    ++it;
  }

  // 1) Auto Comsat Station Scanner Sweep against cloaked threats and high-ground / fogged Siege lines.
  BWAPI::Unit readyComsat = nullptr;
  int bestComsatEnergy = 49;
  int totalReadyScans = 0;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->isCompleted() &&
        u->getType() == BWAPI::UnitTypes::Terran_Comsat_Station && u->getEnergy() >= 50)
    {
      totalReadyScans += u->getEnergy() / 50;
      if (u->getEnergy() > bestComsatEnergy)
      {
        bestComsatEnergy = u->getEnergy();
        readyComsat = u;
      }
    }
  }
  const bool hasReadyComsat = (totalReadyScans >= 1);

  if (readyComsat)
  {
    bool didCloakScan = false;
    if (frame - lastScanFrame_ >= 96)
    {
      BWAPI::Position scanPos = BWAPI::Positions::None;
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          if (!(eu->isCloaked() || eu->isBurrowed()) || eu->isDetected()) continue;
          const BWAPI::Position ep = eu->getPosition();
          if (!ep.isValid()) continue;
          bool nearFriendly = false;
          for (size_t i = 0; i < b.combatUnits.size(); ++i)
          {
            if (b.combatUnits[i]->getPosition().getDistance(ep) <= 14.0 * 32.0) { nearFriendly = true; break; }
          }
          if (!nearFriendly)
          {
            for (size_t i = 0; i < b.ownDepotPos.size(); ++i)
            {
              if (b.ownDepotPos[i].getDistance(ep) <= 16.0 * 32.0) { nearFriendly = true; break; }
            }
          }
          if (nearFriendly) { scanPos = ep; break; }
        }
        if (scanPos.isValid()) break;
      }
      if (scanPos.isValid() && rt.allowAction(ApmPriority::Critical) &&
          readyComsat->useTech(BWAPI::TechTypes::Scanner_Sweep, scanPos))
      {
        rt.commitAction();
        lastScanFrame_ = frame;
        didCloakScan = true;
        rt.recordEvent("cmd: Scanner_Sweep at (" + std::to_string(scanPos.x / 32) + "," +
                       std::to_string(scanPos.y / 32) + ")");
      }
    }

    const int hgCooldown = (totalReadyScans >= 2) ? 144 : 192;
    if (!didCloakScan && hasSiege && frame - lastHighGroundScanFrame_ >= hgCooldown)
    {
      struct MyTankInfo { BWAPI::Position pos; int elev; bool isSieged; };
      std::vector<MyTankInfo> myTanks;
      for (auto& fu : self->getUnits())
      {
        if (!fu || !fu->exists() || !fu->isCompleted()) continue;
        const BWAPI::UnitType ft = fu->getType();
        if (ft != BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode &&
            ft != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode)
          continue;
        const BWAPI::Position fp = fu->getPosition();
        if (!fp.isValid()) continue;
        const int ftx = std::max(0, std::min(mapW - 1, fp.x / 32));
        const int fty = std::max(0, std::min(mapH - 1, fp.y / 32));
        myTanks.push_back(MyTankInfo{ fp, BWAPI::Broodwar->getGroundHeight(ftx, fty) / 2,
                                      ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode });
      }

      if (!myTanks.empty())
      {
        const BWAPI::Position aimPos = (rt.attackSweepValid_ && rt.attackSweep_.isValid())
                                           ? rt.attackSweep_
                                           : (b.enemyBase.isValid() ? baseCenter(b.enemyBase) : BWAPI::Positions::None);
        BWAPI::Position hgScanPos = BWAPI::Positions::None;

        // Trigger A: Remembered fogged / high-ground enemy Tank or defense in Siege range.
        int bestTrigAScore = -0x7fffffff;
        for (std::map<int, RememberedThreat>::const_iterator it = knownEnemyTanks_.begin();
             it != knownEnemyTanks_.end(); ++it)
        {
          const BWAPI::Position& ep = it->second.pos;
          const int etx = std::max(0, std::min(mapW - 1, ep.x / 32));
          const int ety = std::max(0, std::min(mapH - 1, ep.y / 32));
          if (BWAPI::Broodwar->isVisible(etx, ety)) continue;
          bool inRange = false;
          bool siegedInRange = false;
          bool higherElev = false;
          for (size_t ti = 0; ti < myTanks.size(); ++ti)
          {
            const int d = myTanks[ti].pos.getDistance(ep);
            if (d >= 3 * 32 && d <= static_cast<int>(12.5 * 32))
            {
              inRange = true;
              if (myTanks[ti].isSieged) siegedInRange = true;
              if (it->second.elev > myTanks[ti].elev) higherElev = true;
            }
          }
          if (!inRange) continue;
          const int score = (siegedInRange ? 200 : 0) + (higherElev ? 160 : 0) - (frame - it->second.lastSeenFrame);
          if (score > bestTrigAScore)
          {
            bestTrigAScore = score;
            hgScanPos = ep;
          }
        }

        // Trigger B: Frontline unit taking blind fire from fog / high ground.
        if (!hgScanPos.isValid())
        {
          BWAPI::Unit victim = nullptr;
          for (auto& fu : self->getUnits())
          {
            if (!fu || !fu->exists() || !fu->isCompleted() || !fu->isUnderAttack()) continue;
            const BWAPI::UnitType ft = fu->getType();
            if (ft != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode &&
                ft != BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode &&
                ft != BWAPI::UnitTypes::Terran_Goliath &&
                ft != BWAPI::UnitTypes::Terran_Vulture &&
                ft != BWAPI::UnitTypes::Terran_Marine &&
                ft != BWAPI::UnitTypes::Terran_Bunker)
              continue;
            bool visibleGroundNear = false;
            for (BWAPI::Player e : BWAPI::Broodwar->enemies())
            {
              if (!e || e->isDefeated()) continue;
              for (auto& eu : e->getUnits())
              {
                if (!eu || !eu->exists() || eu->isFlying()) continue;
                if (fu->getDistance(eu) <= 12 * 32) { visibleGroundNear = true; break; }
              }
              if (visibleGroundNear) break;
            }
            if (visibleGroundNear) continue;
            bool tankNearby = false;
            for (size_t ti = 0; ti < myTanks.size(); ++ti)
            {
              if (fu->getDistance(myTanks[ti].pos) <= 13 * 32) { tankNearby = true; break; }
            }
            if (tankNearby) { victim = fu; break; }
          }

          if (victim)
          {
            const BWAPI::Position vp = victim->getPosition();
            const int vtx = std::max(0, std::min(mapW - 1, vp.x / 32));
            const int vty = std::max(0, std::min(mapH - 1, vp.y / 32));
            const int victimElev = BWAPI::Broodwar->getGroundHeight(vtx, vty) / 2;
            double aimDx = 0.0, aimDy = 0.0;
            if (aimPos.isValid())
            {
              const double dx = static_cast<double>(aimPos.x - vp.x);
              const double dy = static_cast<double>(aimPos.y - vp.y);
              const double dl = std::sqrt(dx * dx + dy * dy);
              if (dl > 1.0) { aimDx = dx / dl; aimDy = dy / dl; }
            }
            const double dirs[8][2] = {
              {1.0, 0.0}, {0.707, 0.707}, {0.0, 1.0}, {-0.707, 0.707},
              {-1.0, 0.0}, {-0.707, -0.707}, {0.0, -1.0}, {0.707, -0.707}
            };
            const int radii[3] = { 6 * 32, 8 * 32, 10 * 32 };
            int bestCandScore = -0x7fffffff;
            for (int r = 0; r < 3; ++r)
            {
              for (int d = 0; d < 8; ++d)
              {
                const int cx = vp.x + static_cast<int>(dirs[d][0] * radii[r]);
                const int cy = vp.y + static_cast<int>(dirs[d][1] * radii[r]);
                if (cx < 32 || cy < 32 || cx >= mapW * 32 - 32 || cy >= mapH * 32 - 32) continue;
                const int ctx = cx / 32;
                const int cty = cy / 32;
                if (BWAPI::Broodwar->isVisible(ctx, cty)) continue;
                if (!BWAPI::Broodwar->isWalkable(cx / 8, cy / 8)) continue;
                const int candElev = BWAPI::Broodwar->getGroundHeight(ctx, cty) / 2;
                int cScore = (candElev > victimElev) ? 200 : 0;
                if (aimDx != 0.0 || aimDy != 0.0)
                  cScore += static_cast<int>((dirs[d][0] * aimDx + dirs[d][1] * aimDy) * 60.0);
                if (cScore > bestCandScore)
                {
                  bestCandScore = cScore;
                  hgScanPos = BWAPI::Position(cx, cy);
                }
              }
            }
          }
        }

        // Trigger C: Proactive high-ground probe ahead of advancing Sieged Tanks.
        if (!hgScanPos.isValid() && aimPos.isValid() && (totalReadyScans >= 2 || bestComsatEnergy >= 100))
        {
          int siegedCount = 0;
          int frontIdx = -1;
          double bestFrontDist = 1e18;
          for (size_t ti = 0; ti < myTanks.size(); ++ti)
          {
            if (!myTanks[ti].isSieged) continue;
            ++siegedCount;
            const double d = myTanks[ti].pos.getDistance(aimPos);
            if (d < bestFrontDist) { bestFrontDist = d; frontIdx = static_cast<int>(ti); }
          }
          if (siegedCount >= 2 && frontIdx >= 0)
          {
            const MyTankInfo& ft = myTanks[static_cast<size_t>(frontIdx)];
            const double dx = static_cast<double>(aimPos.x - ft.pos.x);
            const double dy = static_cast<double>(aimPos.y - ft.pos.y);
            const double dl = std::sqrt(dx * dx + dy * dy);
            if (dl > 32.0)
            {
              const int probeRadii[3] = { 7 * 32, 9 * 32, 10 * 32 };
              for (int r = 0; r < 3; ++r)
              {
                const int cx = ft.pos.x + static_cast<int>((dx / dl) * probeRadii[r]);
                const int cy = ft.pos.y + static_cast<int>((dy / dl) * probeRadii[r]);
                if (cx < 32 || cy < 32 || cx >= mapW * 32 - 32 || cy >= mapH * 32 - 32) continue;
                const int ctx = cx / 32;
                const int cty = cy / 32;
                if (BWAPI::Broodwar->isVisible(ctx, cty)) continue;
                if (!BWAPI::Broodwar->isWalkable(cx / 8, cy / 8)) continue;
                if ((BWAPI::Broodwar->getGroundHeight(ctx, cty) / 2) > ft.elev)
                {
                  hgScanPos = BWAPI::Position(cx, cy);
                  break;
                }
              }
            }
          }
        }

        // Trigger D: Endgame mop-up sweep scan for hidden/lifted enemy buildings.
        bool mopUpScan = false;
        if (!hgScanPos.isValid() && rt.attackSearching_ && totalReadyScans >= 2 &&
            frame - lastScanFrame_ >= 24 * 10)
        {
          std::vector<BWAPI::Position> scanCands;
          for (size_t i = 0; i < b.allStartLocations.size(); ++i)
          {
            const BWAPI::TilePosition& tp = b.allStartLocations[i];
            if (!tp.isValid()) continue;
            if (b.selfBase.isValid() && tp.getDistance(b.selfBase) < 12.0) continue;
            if (b.allyExists && b.allyBase.isValid() && tp.getDistance(b.allyBase) < 12.0) continue;
            scanCands.push_back(baseCenter(tp));
          }
          const int mapPxW = mapW * 32;
          const int mapPxH = mapH * 32;
          const int inset = 8 * 32;
          const int cxs[2] = { std::min(mapPxW - 64, inset), std::max(64, mapPxW - inset) };
          const int cys[2] = { std::min(mapPxH - 64, inset), std::max(64, mapPxH - inset) };
          for (int xi = 0; xi < 2; ++xi)
            for (int yi = 0; yi < 2; ++yi)
              scanCands.push_back(BWAPI::Position(cxs[xi], cys[yi]));
          for (size_t i = 0; i < b.mineralSpots.size(); ++i)
          {
            const PlayerState::MineralSpot& ms = b.mineralSpots[i];
            if (!ms.tile.isValid()) continue;
            if (b.selfBase.isValid() && ms.tile.getDistance(b.selfBase) < 14.0) continue;
            if (b.allyExists && b.allyBase.isValid() && ms.tile.getDistance(b.allyBase) < 14.0) continue;
            scanCands.push_back(ms.pos);
          }
          for (size_t i = 0; i < scanCands.size(); ++i)
          {
            const BWAPI::Position& cp = scanCands[i];
            if (!cp.isValid()) continue;
            if (BWAPI::Broodwar->isVisible(cp.x / 32, cp.y / 32)) continue;
            bool visited = false;
            for (size_t vi = 0; vi < rt.attackVisited_.size(); ++vi)
            {
              if (cp.getDistance(rt.attackVisited_[vi]) <= 6.0 * 32.0) { visited = true; break; }
            }
            if (visited) continue;
            hgScanPos = cp;
            mopUpScan = true;
            break;
          }
        }

        if (hgScanPos.isValid() && rt.allowAction(ApmPriority::Critical) &&
            readyComsat->useTech(BWAPI::TechTypes::Scanner_Sweep, hgScanPos))
        {
          rt.commitAction();
          lastScanFrame_ = frame;
          lastHighGroundScanFrame_ = frame;
          activeScanPos_ = hgScanPos;
          activeScanUntilFrame_ = frame + 240;
          rt.recordEvent(std::string(mopUpScan ? "cmd: Scanner_Sweep mop-up at ("
                                               : "cmd: Scanner_Sweep high-ground/fog at (") +
                         std::to_string(hgScanPos.x / 32) + "," +
                         std::to_string(hgScanPos.y / 32) + ")");
        }
      }
    }
  }

  // 2) Marine/Firebat Stim Packs, Siege Tank auto siege/unsiege, and Vulture hit-and-run + mines.
  const bool hasMines = self->hasResearched(BWAPI::TechTypes::Spider_Mines);
  const BWAPI::Position homeCenter = b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None;
  const int mapPxW = mapW * 32;
  const int mapPxH = mapH * 32;

  // Precompute defensive line anchors, clearance zones, and Tank leapfrog state.
  struct ClearBox { int x0, y0, x1, y1; };
  std::vector<BWAPI::Position> frontBunkers;
  std::vector<BWAPI::Position> defSiegedPos;
  std::vector<BWAPI::Position> allSiegedTanks;
  std::vector<ClearBox> factoryClearBoxes;
  std::vector<BWAPI::Position> friendlyRefineries;
  std::vector<BWAPI::Unit> strikeTankList;
  std::vector<std::pair<int, double>> siegedStrikeEntries;
  BWAPI::Position strikeCenter = BWAPI::Positions::None;
  BWAPI::Position advTarget = BWAPI::Positions::None;
  bool inLeapfrogZone = false;
  int leapfrogCoverCount = 1;
  double frontSiegedDist = 1e18;
  const int maxPreSiege = rt.strikeSquadIds_.empty() ? (b.ownDepotPos.size() >= 2 ? 3 : 2) : 2;
  if (hasSiege)
  {
    const bool useFrontFilter = (b.ownDepotPos.size() >= 2 && rt.homeGuardPos_.isValid());
    double scx = 0.0, scy = 0.0;
    int scnt = 0;
    for (auto& f : self->getUnits())
    {
      if (!f || !f->exists()) continue;
      const BWAPI::UnitType ft = f->getType();
      if (f->isCompleted() && rt.strikeSquadIds_.find(f->getID()) != rt.strikeSquadIds_.end())
      {
        scx += f->getPosition().x;
        scy += f->getPosition().y;
        ++scnt;
        if (ft == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
            ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode)
          strikeTankList.push_back(f);
      }
      if (ft == BWAPI::UnitTypes::Terran_Bunker && f->isCompleted())
      {
        const BWAPI::Position fp = f->getPosition();
        if (!useFrontFilter ||
            fp.getDistance(rt.homeGuardPos_) <= 18.0 * 32.0 ||
            (homeCenter.isValid() && fp.getDistance(rt.homeGuardPos_) < fp.getDistance(homeCenter)))
        {
          frontBunkers.push_back(fp);
        }
      }
      else if (ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode && f->isCompleted())
      {
        allSiegedTanks.push_back(f->getPosition());
        if (rt.strikeSquadIds_.find(f->getID()) == rt.strikeSquadIds_.end())
          defSiegedPos.push_back(f->getPosition());
      }
      else if (ft == BWAPI::UnitTypes::Terran_Factory)
      {
        const BWAPI::TilePosition tp = f->getTilePosition();
        if (tp.isValid())
          factoryClearBoxes.push_back(ClearBox{ tp.x - 2, tp.y - 1, tp.x + ft.tileWidth() + 2, tp.y + ft.tileHeight() + 1 });
      }
      else if (ft.isRefinery())
      {
        friendlyRefineries.push_back(f->getPosition());
      }
    }

    if (scnt > 0)
      strikeCenter = BWAPI::Position(static_cast<int>(scx / scnt), static_cast<int>(scy / scnt));

    if (b.order.kind == "attack" && frame >= rt.elasticRetreatUntilFrame_ &&
        strikeTankList.size() >= 2 && strikeCenter.isValid())
    {
      const BWAPI::Position nearEn = nearestVisibleEnemyPos(b, strikeCenter);
      const double nearEnDist = nearEn.isValid() ? nearEn.getDistance(strikeCenter) : 1e18;
      if (nearEn.isValid() && nearEnDist <= 20.0 * 32.0)
        advTarget = nearEn;
      else if (rt.attackSearching_ && rt.attackSweepValid_ && rt.attackSweep_.isValid())
        advTarget = rt.attackSweep_;
      else if (b.enemyBase.isValid())
        advTarget = baseCenter(b.enemyBase);

      if (advTarget.isValid())
      {
        if (nearEnDist <= 22.0 * 32.0 ||
            strikeCenter.getDistance(advTarget) <= 24.0 * 32.0)
        {
          inLeapfrogZone = true;
          leapfrogCoverCount = std::max(1, static_cast<int>(strikeTankList.size()) / 2);
          for (size_t i = 0; i < strikeTankList.size(); ++i)
          {
            BWAPI::Unit tk = strikeTankList[i];
            if (tk->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode)
            {
              const double td = tk->getDistance(advTarget);
              siegedStrikeEntries.push_back(std::make_pair(tk->getID(), td));
              if (td < frontSiegedDist) frontSiegedDist = td;
            }
          }
        }
      }
    }
  }

  auto inFrontDefensivePocket = [&](BWAPI::Unit u) -> bool
  {
    if (rt.homeGuardPos_.isValid() && u->getDistance(rt.homeGuardPos_) <= static_cast<int>(7.5 * 32))
      return true;
    for (size_t i = 0; i < frontBunkers.size(); ++i)
    {
      const BWAPI::Position& bp = frontBunkers[i];
      const int db = u->getDistance(bp);
      if (db < static_cast<int>(2.0 * 32) || db > static_cast<int>(6.5 * 32)) continue;
      BWAPI::Position nearestDepot = BWAPI::Positions::None;
      double bestDd = 1e18;
      for (size_t k = 0; k < b.ownDepotPos.size(); ++k)
      {
        const double dd = bp.getDistance(b.ownDepotPos[k]);
        if (dd < bestDd) { bestDd = dd; nearestDepot = b.ownDepotPos[k]; }
      }
      if (nearestDepot.isValid() &&
          u->getDistance(nearestDepot) > bp.getDistance(nearestDepot) + 2.5 * 32.0)
        continue;
      return true;
    }
    return false;
  };

  auto canPreSiegeHere = [&](BWAPI::Unit u) -> bool
  {
    const BWAPI::Position up = u->getPosition();
    if (!up.isValid()) return false;
    const int tx = up.x / 32;
    const int ty = up.y / 32;
    if (tx < 2 || ty < 2 || tx >= mapW - 2 || ty >= mapH - 2) return false;
    if (isNarrowChokeTile(tx, ty, mapW, mapH)) return false;
    for (size_t i = 0; i < factoryClearBoxes.size(); ++i)
    {
      const ClearBox& box = factoryClearBoxes[i];
      if (tx >= box.x0 && tx < box.x1 && ty >= box.y0 && ty < box.y1) return false;
    }
    for (size_t i = 0; i < b.ownDepotPos.size(); ++i)
    {
      if (up.getDistance(b.ownDepotPos[i]) < 4.5 * 32.0) return false;
    }
    for (size_t i = 0; i < b.mineralSpots.size(); ++i)
    {
      if (up.getDistance(b.mineralSpots[i].pos) < 3.0 * 32.0) return false;
    }
    for (size_t i = 0; i < friendlyRefineries.size(); ++i)
    {
      if (up.getDistance(friendlyRefineries[i]) < 3.0 * 32.0) return false;
    }
    for (size_t i = 0; i < defSiegedPos.size(); ++i)
    {
      if (up.getDistance(defSiegedPos[i]) < 2.2 * 32.0) return false;
    }
    const int myElev = BWAPI::Broodwar->getGroundHeight(tx, ty) / 2;
    int walkableCnt = 0;
    int sameElevCnt = 0;
    for (int dy = -1; dy <= 1; ++dy)
    {
      for (int dx = -1; dx <= 1; ++dx)
      {
        const int nx = tx + dx;
        const int ny = ty + dy;
        if (isTileFullyWalkable(nx, ny, mapW, mapH)) ++walkableCnt;
        if ((BWAPI::Broodwar->getGroundHeight(nx, ny) / 2) == myElev) ++sameElevCnt;
      }
    }
    return walkableCnt >= 6 && sameElevCnt >= 6;
  };

  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType t = u->getType();

    if (t == BWAPI::UnitTypes::Terran_Vulture)
    {
      if (rt.mapControlVultureIds_.find(u->getID()) != rt.mapControlVultureIds_.end()) continue;
      if (u->isAttackFrame() || u->isStartingAttack()) continue;
      if (u->getOrder() == BWAPI::Orders::PlaceMine) continue;

      bool nearSiegedTank = false;
      for (size_t i = 0; i < allSiegedTanks.size(); ++i)
      {
        if (u->getDistance(allSiegedTanks[i]) <= 13 * 32)
        {
          nearSiegedTank = true;
          break;
        }
      }
      const int scanRange = nearSiegedTank ? (10 * 32) : (8 * 32);

      BWAPI::Unit nearest = nullptr;
      BWAPI::Position bestThreatTank = BWAPI::Positions::None;
      int bestEnemyTankDist = 0x7fffffff;
      int bestScore = 0x7fffffff;
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          const BWAPI::UnitType et = eu->getType();
          if (et.isFlyer() || et.isBeacon() || et.isSpecialBuilding()) continue;
          const int dist = u->getDistance(eu);
          if (dist > scanRange) continue;

          int enemyTankDist = 0x7fffffff;
          BWAPI::Position enemyThreatTank = BWAPI::Positions::None;
          for (size_t i = 0; i < allSiegedTanks.size(); ++i)
          {
            const int td = eu->getDistance(allSiegedTanks[i]);
            if (td < enemyTankDist)
            {
              enemyTankDist = td;
              enemyThreatTank = allSiegedTanks[i];
            }
          }

          // Prefer mobile combat/worker targets, prioritizing divers closing on Sieged Tanks.
          int score = dist + (et.isBuilding() ? 160 : 0);
          if (!et.isBuilding() &&
              et != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode &&
              enemyTankDist <= static_cast<int>(9.5 * 32))
          {
            score -= 200;
            if (enemyTankDist <= static_cast<int>(6.5 * 32)) score -= 120;
            if (et == BWAPI::UnitTypes::Protoss_Zealot ||
                et == BWAPI::UnitTypes::Protoss_Dark_Templar ||
                et == BWAPI::UnitTypes::Protoss_Archon ||
                et == BWAPI::UnitTypes::Zerg_Zergling ||
                et == BWAPI::UnitTypes::Zerg_Ultralisk ||
                et == BWAPI::UnitTypes::Terran_Vulture ||
                et == BWAPI::UnitTypes::Terran_Firebat)
            {
              score -= 100;
            }
            else if (et == BWAPI::UnitTypes::Protoss_Dragoon ||
                     et == BWAPI::UnitTypes::Zerg_Hydralisk ||
                     et == BWAPI::UnitTypes::Zerg_Lurker)
            {
              score -= 50;
            }
          }
          if (score < bestScore)
          {
            bestScore = score;
            nearest = eu;
            bestThreatTank = enemyThreatTank;
            bestEnemyTankDist = enemyTankDist;
          }
        }
      }
      if (!nearest) continue;

      const bool screeningTankDiver = bestThreatTank.isValid() &&
                                      bestEnemyTankDist <= static_cast<int>(9.5 * 32);

      // Forward Spider Mine deployment (safe spacing away from friendly Tanks and units).
      const int mineCooldown = screeningTankDiver ? 5 : 8;
      if (hasMines && u->getSpiderMineCount() > 0 && frame - lastMineFrame_ >= mineCooldown)
      {
        const int dist = u->getDistance(nearest);
        const int minDropDist = screeningTankDiver ? static_cast<int>(1.75 * 32) : static_cast<int>(2.0 * 32);
        if (dist >= minDropDist && dist <= static_cast<int>(8.5 * 32))
        {
          const BWAPI::Position minePos = u->getPosition();
          bool safe = true;
          for (auto& f : self->getUnits())
          {
            if (!f || !f->exists() || f->getID() == u->getID()) continue;
            const BWAPI::UnitType ft = f->getType();
            if (ft == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine)
            {
              if (f->getDistance(minePos) < static_cast<int>(2.5 * 32)) { safe = false; break; }
              continue;
            }
            if (ft == BWAPI::UnitTypes::Terran_Vulture || ft.isFlyer()) continue;
            int minClear = static_cast<int>(2.5 * 32);
            if (ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
                ft == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode)
              minClear = static_cast<int>(3.25 * 32);
            else if (ft.isBuilding())
              minClear = static_cast<int>(2.0 * 32);
            if (f->getDistance(minePos) < minClear) { safe = false; break; }
          }
          if (safe && rt.allowAction(ApmPriority::Critical) &&
              u->useTech(BWAPI::TechTypes::Spider_Mines, minePos))
          {
            rt.commitAction();
            lastMineFrame_ = frame;
            rt.recordEvent("cmd: Spider_Mine at (" + std::to_string(minePos.x / 32) + "," +
                           std::to_string(minePos.y / 32) + ")");
            continue;
          }
        }
      }

      // Hit-and-run kiting: intercept Tank divers, snap-fire when ready, weave laterally in front of Tanks.
      const int cd = u->getGroundWeaponCooldown();
      if (cd == 0 || (screeningTankDiver && u->getDistance(nearest) > static_cast<int>(5.5 * 32)))
      {
        if (u->getOrderTarget() != nearest || u->getOrder() != BWAPI::Orders::AttackUnit)
        {
          if (rt.allowAction(ApmPriority::Micro) && u->attack(nearest))
            rt.commitAction();
        }
      }
      else if (cd > 4 && u->getDistance(nearest) <= static_cast<int>(5.5 * 32))
      {
        const BWAPI::Position up = u->getPosition();
        const BWAPI::Position ep = nearest->getPosition();
        double ax = static_cast<double>(up.x - ep.x);
        double ay = static_cast<double>(up.y - ep.y);
        const double al = std::sqrt(ax * ax + ay * ay);
        if (al > 1.0) { ax /= al; ay /= al; }
        else { ax = 1.0; ay = 0.0; }

        BWAPI::Position kitePos = BWAPI::Positions::None;
        if (screeningTankDiver)
        {
          double ex = static_cast<double>(ep.x - bestThreatTank.x);
          double ey = static_cast<double>(ep.y - bestThreatTank.y);
          const double el = std::sqrt(ex * ex + ey * ey);
          if (el > 1.0) { ex /= el; ey /= el; }
          else { ex = -ax; ey = -ay; }

          const double cross = ex * static_cast<double>(up.y - bestThreatTank.y) -
                               ey * static_cast<double>(up.x - bestThreatTank.x);
          const double prefSide = (std::fabs(cross) > 24.0)
                                    ? (cross > 0.0 ? 1.0 : -1.0)
                                    : (((u->getID() & 1) != 0) ? 1.0 : -1.0);

          double ox = static_cast<double>(up.x - bestThreatTank.x);
          double oy = static_cast<double>(up.y - bestThreatTank.y);
          const double ol = std::sqrt(ox * ox + oy * oy);
          if (ol > 1.0) { ox /= ol; oy /= ol; }
          else { ox = ex; oy = ey; }

          const bool holdFront = (up.getDistance(bestThreatTank) < static_cast<int>(4.0 * 32) &&
                                  up.getDistance(ep) >= static_cast<int>(2.75 * 32));

          auto makeEntanglePos = [&](double side) -> BWAPI::Position
          {
            const double tx = -ey * side;
            const double ty = ex * side;
            double vx = holdFront ? (ax * 0.40 + tx * 0.45 + ox * 0.15) : (ax * 0.55 + tx * 0.45);
            double vy = holdFront ? (ay * 0.40 + ty * 0.45 + oy * 0.15) : (ay * 0.55 + ty * 0.45);
            const double vl = std::sqrt(vx * vx + vy * vy);
            if (vl > 1.0) { vx /= vl; vy /= vl; }
            else { vx = ax; vy = ay; }
            const int kx = std::max(64, std::min(mapPxW - 64, up.x + static_cast<int>(vx * (3.25 * 32.0))));
            const int ky = std::max(64, std::min(mapPxH - 64, up.y + static_cast<int>(vy * (3.25 * 32.0))));
            return BWAPI::Position(kx, ky);
          };

          const BWAPI::Position c1 = makeEntanglePos(prefSide);
          const BWAPI::Position c2 = makeEntanglePos(-prefSide);
          if (c1.isValid() && BWAPI::Broodwar->isWalkable(c1.x / 8, c1.y / 8))
            kitePos = c1;
          else if (c2.isValid() && BWAPI::Broodwar->isWalkable(c2.x / 8, c2.y / 8))
            kitePos = c2;
          else
          {
            const int kx = std::max(64, std::min(mapPxW - 64, up.x + static_cast<int>(ax * (3.25 * 32.0))));
            const int ky = std::max(64, std::min(mapPxH - 64, up.y + static_cast<int>(ay * (3.25 * 32.0))));
            kitePos = BWAPI::Position(kx, ky);
          }
        }
        else
        {
          double vx = ax;
          double vy = ay;
          if (homeCenter.isValid())
          {
            double hx = static_cast<double>(homeCenter.x - up.x);
            double hy = static_cast<double>(homeCenter.y - up.y);
            const double hl = std::sqrt(hx * hx + hy * hy);
            if (hl > 1.0)
            {
              hx /= hl;
              hy /= hl;
              vx = ax * 0.75 + hx * 0.25;
              vy = ay * 0.75 + hy * 0.25;
              const double vl = std::sqrt(vx * vx + vy * vy);
              if (vl > 1.0) { vx /= vl; vy /= vl; }
            }
          }
          const int kx = std::max(64, std::min(mapPxW - 64, up.x + static_cast<int>(vx * (3.5 * 32.0))));
          const int ky = std::max(64, std::min(mapPxH - 64, up.y + static_cast<int>(vy * (3.5 * 32.0))));
          kitePos = BWAPI::Position(kx, ky);
        }
        if (kitePos.isValid() && rt.allowAction(ApmPriority::Micro) && u->move(kitePos))
          rt.commitAction();
      }
      continue;
    }

    if (hasStim && (t == BWAPI::UnitTypes::Terran_Marine || t == BWAPI::UnitTypes::Terran_Firebat))
    {
      if (!u->isStimmed() && u->getHitPoints() >= 25 && (u->isAttacking() || u->isStartingAttack()))
      {
        const BWAPI::Position ep = nearestVisibleEnemyPos(b, u->getPosition());
        if (ep.isValid() && ep.getDistance(u->getPosition()) <= 8.0 * 32.0 &&
            rt.allowAction(ApmPriority::Critical) && u->useTech(BWAPI::TechTypes::Stim_Packs))
          rt.commitAction();
      }
      continue;
    }

    if (hasSiege && t == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode)
    {
      double minGd = 1e18;
      bool hasMidGround = false;
      int midGroundCount = 0;
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          const BWAPI::UnitType et = eu->getType();
          if (et.isFlyer() || et.isBeacon() || et.isSpecialBuilding()) continue;
          const double d = static_cast<double>(u->getDistance(eu));
          if (d < minGd) minGd = d;
          if (d >= 3.5 * 32.0 && d <= 11.5 * 32.0) { hasMidGround = true; ++midGroundCount; }
        }
      }
      const bool inElasticRetreat = (frame < rt.elasticRetreatUntilFrame_);
      const bool nearDefLine = rt.homeGuardPos_.isValid() && u->getDistance(rt.homeGuardPos_) <= 12 * 32;
      const bool safeToSiege = !inElasticRetreat || nearDefLine || minGd >= 8.0 * 32.0;
      const bool onNarrowBridge = isNarrowChokeTile(u->getPosition().x / 32, u->getPosition().y / 32, mapW, mapH);
      const bool onChokeApproach = isChokeOrApproachTile(u->getPosition().x / 32, u->getPosition().y / 32, mapW, mapH);
      bool chokeTraffic = false;
      if (onNarrowBridge)
      {
        for (auto& fu : self->getUnits())
        {
          if (!fu || !fu->exists() || fu->getID() == u->getID() || fu->isFlying() || fu->isLoaded()) continue;
          if (!fu->getType().isBuilding() && fu->getDistance(u) <= static_cast<int>(4.5 * 32))
          {
            chokeTraffic = true;
            break;
          }
        }
        if (!chokeTraffic)
        {
          for (BWAPI::Player ally : BWAPI::Broodwar->allies())
          {
            if (!ally || ally->isObserver() || ally->isDefeated()) continue;
            for (auto& au : ally->getUnits())
            {
              if (au && au->exists() && !au->isFlying() && !au->getType().isBuilding() &&
                  au->getDistance(u) <= static_cast<int>(4.5 * 32))
              {
                chokeTraffic = true;
                break;
              }
            }
            if (chokeTraffic) break;
          }
        }
      }
      bool fogHighGroundDuel = false;
      if (activeScanPos_.isValid() && frame < activeScanUntilFrame_ &&
          u->getDistance(activeScanPos_) >= static_cast<int>(3.5 * 32) &&
          u->getDistance(activeScanPos_) <= static_cast<int>(12.5 * 32))
      {
        fogHighGroundDuel = true;
      }
      else if (hasReadyComsat)
      {
        for (std::map<int, RememberedThreat>::const_iterator it = knownEnemyTanks_.begin();
             it != knownEnemyTanks_.end(); ++it)
        {
          if (frame - it->second.lastSeenFrame > 480) continue;
          const int td = u->getDistance(it->second.pos);
          if (td >= 4 * 32 && td <= 12 * 32) { fogHighGroundDuel = true; break; }
        }
      }
      if (!fogHighGroundDuel && u->isUnderAttack() && minGd > 12.0 * 32.0)
        fogHighGroundDuel = true;

      const bool urgentHold = (b.mode == "defend" || midGroundCount >= 4);
      const bool combatSiege = (safeToSiege &&
                                ((hasMidGround && minGd >= 2.5 * 32.0) || fogHighGroundDuel) &&
                                (!onNarrowBridge || !chokeTraffic || urgentHold || fogHighGroundDuel));
      const bool inStrike = (rt.strikeSquadIds_.find(u->getID()) != rt.strikeSquadIds_.end());
      const bool passiveOrGuardOrder = (b.order.kind != "follow" && b.order.kind != "retreat");
      const bool distantDefThreat = (b.order.kind == "defend" && b.order.target != "allyBase" &&
                                     rt.defendAnchor_.isValid() &&
                                     frame < rt.defendAnchorUntilFrame_ &&
                                     u->getDistance(rt.defendAnchor_) > 12.5 * 32.0);
      const bool wantPreSiege = !combatSiege && !onChokeApproach && !inStrike && passiveOrGuardOrder && !distantDefThreat &&
                                safeToSiege && minGd >= 3.0 * 32.0 &&
                                static_cast<int>(defSiegedPos.size()) < maxPreSiege &&
                                inFrontDefensivePocket(u) && canPreSiegeHere(u);
      bool wantLeapfrogSiege = false;
      double myAdvDist = 0.0;
      if (!combatSiege && !onChokeApproach && inStrike && inLeapfrogZone && safeToSiege && minGd >= 3.0 * 32.0 &&
          advTarget.isValid() && strikeCenter.isValid() && canPreSiegeHere(u))
      {
        myAdvDist = u->getDistance(advTarget);
        const bool initialLine = (static_cast<int>(siegedStrikeEntries.size()) < leapfrogCoverCount &&
                                  myAdvDist <= strikeCenter.getDistance(advTarget) + 4.0 * 32.0);
        const bool pushedAhead = (!siegedStrikeEntries.empty() &&
                                  myAdvDist <= frontSiegedDist - 4.0 * 32.0 &&
                                  u->getDistance(strikeCenter) <= 16.0 * 32.0);
        wantLeapfrogSiege = initialLine || pushedAhead;
      }
      if ((combatSiege || wantPreSiege || wantLeapfrogSiege) &&
          rt.allowAction(ApmPriority::Standard) && u->siege())
      {
        rt.commitAction();
        if (!inStrike) defSiegedPos.push_back(u->getPosition());
        if (wantLeapfrogSiege)
        {
          siegedStrikeEntries.push_back(std::make_pair(u->getID(), myAdvDist));
          if (myAdvDist < frontSiegedDist) frontSiegedDist = myAdvDist;
        }
        if (wantPreSiege)
        {
          rt.recordEvent("cmd: pre-siege defensive tank at (" +
                         std::to_string(u->getPosition().x / 32) + "," +
                         std::to_string(u->getPosition().y / 32) + ")");
        }
      }
      continue;
    }
    if (hasSiege && t == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode)
    {
      double minGd = 1e18;
      bool anyGround13 = false;
      bool hasMidGround = false;
      int midGroundCount = 0;
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          const BWAPI::UnitType et = eu->getType();
          if (et.isFlyer() || et.isBeacon() || et.isSpecialBuilding()) continue;
          const double d = static_cast<double>(u->getDistance(eu));
          if (d < minGd) minGd = d;
          if (d <= 13.0 * 32.0) anyGround13 = true;
          if (d >= 3.0 * 32.0 && d <= 12.5 * 32.0) { hasMidGround = true; ++midGroundCount; }
        }
      }
      const bool inElasticRetreat = (frame < rt.elasticRetreatUntilFrame_);
      const bool farForward = !rt.homeGuardPos_.isValid() || u->getDistance(rt.homeGuardPos_) > 12 * 32;
      const bool retreatUnsiege = inElasticRetreat && farForward && minGd < 7.0 * 32.0;
      const bool meleeTrapped = (minGd < 2.5 * 32.0 && !hasMidGround);
      const bool inStrike = (rt.strikeSquadIds_.find(u->getID()) != rt.strikeSquadIds_.end());
      bool strikeAllowUnsiege = (b.order.kind == "attack" && inStrike);
      if (strikeAllowUnsiege && inLeapfrogZone && advTarget.isValid())
      {
        const double myAdvDist = u->getDistance(advTarget);
        int closerSieged = 0;
        for (size_t si = 0; si < siegedStrikeEntries.size(); ++si)
        {
          if (siegedStrikeEntries[si].first == u->getID()) continue;
          if (siegedStrikeEntries[si].second < myAdvDist - 1.5 * 32.0) ++closerSieged;
        }
        const bool behindFrontSiege = (closerSieged >= 1 && myAdvDist > frontSiegedDist + 5.0 * 32.0);
        const bool stragglerCatchUp = (closerSieged >= 1 && strikeCenter.isValid() &&
                                       u->getDistance(strikeCenter) > 10.0 * 32.0);
        strikeAllowUnsiege = (closerSieged >= leapfrogCoverCount) || behindFrontSiege || stragglerCatchUp;
      }
      const bool allyRescueOrder = (b.order.kind == "assist") ||
                                   (b.order.kind == "defend" && b.order.target == "allyBase");
      const bool tankNeedsToMove = (b.order.kind == "follow" || b.order.kind == "retreat") ||
                                   (allyRescueOrder && inStrike) ||
                                   (b.order.kind == "attack" && inStrike && strikeAllowUnsiege) ||
                                   (b.order.kind == "defend" && b.order.target != "allyBase" &&
                                    rt.defendAnchor_.isValid() &&
                                    frame < rt.defendAnchorUntilFrame_ &&
                                    u->getDistance(rt.defendAnchor_) > 12.5 * 32.0);
      bool staleDefPos = false;
      if (!inStrike && !tankNeedsToMove && !anyGround13 &&
          rt.homeGuardPos_.isValid() && u->getDistance(rt.homeGuardPos_) > 9.0 * 32.0)
      {
        staleDefPos = true;
        for (size_t bi = 0; bi < frontBunkers.size(); ++bi)
        {
          if (u->getDistance(frontBunkers[bi]) <= 6.5 * 32.0)
          {
            staleDefPos = false;
            break;
          }
        }
      }
      const bool onNarrowBridge = isNarrowChokeTile(u->getPosition().x / 32, u->getPosition().y / 32, mapW, mapH);
      bool chokeTraffic = false;
      if (onNarrowBridge)
      {
        for (auto& fu : self->getUnits())
        {
          if (!fu || !fu->exists() || fu->getID() == u->getID() || fu->isFlying() || fu->isLoaded()) continue;
          if (!fu->getType().isBuilding() && fu->getDistance(u) <= static_cast<int>(4.5 * 32))
          {
            chokeTraffic = true;
            break;
          }
        }
        if (!chokeTraffic)
        {
          for (BWAPI::Player ally : BWAPI::Broodwar->allies())
          {
            if (!ally || ally->isObserver() || ally->isDefeated()) continue;
            for (auto& au : ally->getUnits())
            {
              if (au && au->exists() && !au->isFlying() && !au->getType().isBuilding() &&
                  au->getDistance(u) <= static_cast<int>(4.5 * 32))
              {
                chokeTraffic = true;
                break;
              }
            }
            if (chokeTraffic) break;
          }
        }
      }
      const bool activelyHolding = hasMidGround &&
          (b.mode == "defend" || midGroundCount >= 3 || u->isAttacking() || u->isStartingAttack());
      const bool unblockChoke = onNarrowBridge && (!anyGround13 || (chokeTraffic && !activelyHolding));
      bool holdHighGroundDuel = false;
      if (!meleeTrapped && !retreatUnsiege && !unblockChoke)
      {
        if (activeScanPos_.isValid() && frame < activeScanUntilFrame_ &&
            u->getDistance(activeScanPos_) <= 13 * 32)
        {
          holdHighGroundDuel = true;
        }
        else if (u->isUnderAttack() && !anyGround13)
        {
          holdHighGroundDuel = true;
        }
        else
        {
          for (std::map<int, RememberedThreat>::const_iterator it = knownEnemyTanks_.begin();
               it != knownEnemyTanks_.end(); ++it)
          {
            if (frame - it->second.lastSeenFrame > 360) continue;
            const int td = u->getDistance(it->second.pos);
            if (td >= static_cast<int>(3.5 * 32) && td <= static_cast<int>(12.5 * 32))
            {
              holdHighGroundDuel = true;
              break;
            }
          }
        }
      }

      if (((!anyGround13 && !holdHighGroundDuel && (tankNeedsToMove || staleDefPos)) ||
           meleeTrapped || retreatUnsiege || unblockChoke) &&
          rt.allowAction(ApmPriority::Standard) && u->unsiege())
      {
        rt.commitAction();
        if (unblockChoke)
          rt.recordEvent("cmd: unsiege tank blocking bridge/choke");
        for (size_t si = 0; si < siegedStrikeEntries.size(); ++si)
        {
          if (siegedStrikeEntries[si].first == u->getID())
          {
            siegedStrikeEntries.erase(siegedStrikeEntries.begin() + static_cast<long>(si));
            break;
          }
        }
      }
      else if (u->getGroundWeaponCooldown() == 0 && !u->isAttackFrame() && !u->isStartingAttack())
      {
        BWAPI::Unit curTarget = u->getOrderTarget();
        const bool alreadyTargetingTank = curTarget && curTarget->exists() &&
                                          (curTarget->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
                                           curTarget->getType() == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode);
        if (!alreadyTargetingTank)
        {
          const int myTx = std::max(0, std::min(mapW - 1, u->getPosition().x / 32));
          const int myTy = std::max(0, std::min(mapH - 1, u->getPosition().y / 32));
          const int myElev = BWAPI::Broodwar->getGroundHeight(myTx, myTy) / 2;
          BWAPI::Unit bestCounter = nullptr;
          int bestCounterScore = -0x7fffffff;
          for (BWAPI::Player e : BWAPI::Broodwar->enemies())
          {
            if (!e || e->isDefeated()) continue;
            for (auto& eu : e->getUnits())
            {
              if (!eu || !eu->exists()) continue;
              const BWAPI::UnitType et = eu->getType();
              if (et != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode &&
                  et != BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode)
                continue;
              const int d = u->getDistance(eu);
              if (d < 3 * 32 || d > 12 * 32) continue;
              const int etx = std::max(0, std::min(mapW - 1, eu->getPosition().x / 32));
              const int ety = std::max(0, std::min(mapH - 1, eu->getPosition().y / 32));
              const int euElev = BWAPI::Broodwar->getGroundHeight(etx, ety) / 2;
              const int cScore = (et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ? 200 : 100) +
                                 (euElev > myElev ? 180 : 0) - (d / 4);
              if (cScore > bestCounterScore)
              {
                bestCounterScore = cScore;
                bestCounter = eu;
              }
            }
          }
          if (bestCounter && rt.allowAction(ApmPriority::Micro) && u->attack(bestCounter))
            rt.commitAction();
        }
      }
      continue;
    }
  }

  // 2b) Bio-Tank synergy: peel melee threats off sieged Tanks, and keep idle Medics glued to Bio.
  {
    std::vector<BWAPI::Unit> tankThreats;
    for (auto& f : self->getUnits())
    {
      if (!f || !f->exists() || !f->isCompleted()) continue;
      if (f->getType() != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) continue;
      const int radius = f->isUnderAttack() ? static_cast<int>(5.5 * 32) : static_cast<int>(4.5 * 32);
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          const BWAPI::UnitType et = eu->getType();
          if (et.isFlyer() || et.isBuilding() || et.isBeacon() || et.isSpecialBuilding()) continue;
          if (f->getDistance(eu) <= radius) tankThreats.push_back(eu);
        }
      }
    }

    int peelIssued = 0;
    std::vector<BWAPI::Unit> bioUnits;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->isCompleted() || u->isLoaded()) continue;
      const BWAPI::UnitType ut = u->getType();
      if (ut == BWAPI::UnitTypes::Terran_Marine || ut == BWAPI::UnitTypes::Terran_Firebat)
      {
        bioUnits.push_back(u);
        if (!tankThreats.empty() && peelIssued < 4 && !u->isAttackFrame() && !u->isStartingAttack())
        {
          BWAPI::Unit bestThreat = nullptr;
          int bestD = 10 * 32 + 1;
          for (size_t k = 0; k < tankThreats.size(); ++k)
          {
            const int d = u->getDistance(tankThreats[k]);
            if (d < bestD) { bestD = d; bestThreat = tankThreats[k]; }
          }
          if (bestThreat &&
              !(u->getOrder() == BWAPI::Orders::AttackUnit && u->getOrderTarget() == bestThreat))
          {
            if (rt.allowAction(ApmPriority::Micro) && u->attack(bestThreat))
            {
              rt.commitAction();
              ++peelIssued;
            }
          }
        }
      }
    }

    if (!bioUnits.empty())
    {
      for (auto& u : self->getUnits())
      {
        if (!u || !u->exists() || !u->isCompleted() || u->isLoaded()) continue;
        if (u->getType() != BWAPI::UnitTypes::Terran_Medic) continue;
        if (!u->isIdle() || u->getOrder() == BWAPI::Orders::MedicHeal ||
            u->getOrder() == BWAPI::Orders::Move)
          continue;
        BWAPI::Unit nearestBio = nullptr;
        int bestD = 16 * 32 + 1;
        for (size_t k = 0; k < bioUnits.size(); ++k)
        {
          const int d = u->getDistance(bioUnits[k]);
          if (d < bestD) { bestD = d; nearestBio = bioUnits[k]; }
        }
        if (nearestBio && bestD > 3 * 32 &&
            rt.allowAction(ApmPriority::Standard) && u->move(nearestBio->getPosition()))
          rt.commitAction();
      }
    }
  }

  // 3) Science Vessel escort, detection, EMP Shockwave, Irradiate, and Defensive Matrix micro.
  const bool hasEmp = self->hasResearched(BWAPI::TechTypes::EMP_Shockwave);
  const bool hasIrradiate = self->hasResearched(BWAPI::TechTypes::Irradiate);
  const bool doVesselMove = (frame - lastVesselOrderFrame_ >= 16);
  const bool doVesselSpell = (frame - lastVesselSpellFrame_ >= 8);
  if (doVesselMove || doVesselSpell)
  {
    BWAPI::Position cloakTarget = BWAPI::Positions::None;
    if (doVesselMove)
    {
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          if (!(eu->isCloaked() || eu->isBurrowed()) || eu->isDetected()) continue;
          const BWAPI::Position ep = eu->getPosition();
          if (!ep.isValid()) continue;
          if ((b.armyCenterValid && ep.getDistance(b.armyCenter) <= 20.0 * 32.0) ||
              (b.selfBase.isValid() && ep.getDistance(baseCenter(b.selfBase)) <= 20.0 * 32.0))
          {
            cloakTarget = ep;
            break;
          }
        }
        if (cloakTarget.isValid()) break;
      }
      lastVesselOrderFrame_ = frame;
    }

    BWAPI::Position engagedFrontPos = BWAPI::Positions::None;
    BWAPI::Position strikeVesselTarget = BWAPI::Positions::None;
    {
      std::vector<BWAPI::Position> visibleEnemies;
      for (BWAPI::Player e : BWAPI::Broodwar->enemies())
      {
        if (!e || e->isDefeated()) continue;
        for (auto& eu : e->getUnits())
        {
          if (!eu || !eu->exists()) continue;
          const BWAPI::UnitType et = eu->getType();
          if (et.isWorker() || et.isBeacon() || et.isSpecialBuilding()) continue;
          if (eu->getPosition().isValid()) visibleEnemies.push_back(eu->getPosition());
        }
      }

      struct FrontNode { BWAPI::Position pos; double w; };
      std::vector<FrontNode> engagedNodes;
      std::vector<FrontNode> strikeNodes;
      for (size_t si = 0; si < b.combatUnits.size(); ++si)
      {
        BWAPI::Unit su = b.combatUnits[si];
        if (!su || !su->exists() || !su->isCompleted() || su->isLoaded()) continue;
        const BWAPI::UnitType st = su->getType();
        if (st == BWAPI::UnitTypes::Terran_Science_Vessel) continue;
        const BWAPI::Position sp = su->getPosition();
        if (!sp.isValid()) continue;

        double w = static_cast<double>(std::max(1, st.supplyRequired())) * 0.5;
        if (st == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
            st == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
            st == BWAPI::UnitTypes::Terran_Battlecruiser)
          w *= 2.5;
        else if (st == BWAPI::UnitTypes::Terran_Goliath)
          w *= 1.5;

        if (rt.strikeSquadIds_.find(su->getID()) != rt.strikeSquadIds_.end())
          strikeNodes.push_back(FrontNode{ sp, w });

        if (st != BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode &&
            st != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode &&
            st != BWAPI::UnitTypes::Terran_Battlecruiser &&
            st != BWAPI::UnitTypes::Terran_Goliath &&
            st != BWAPI::UnitTypes::Terran_Vulture &&
            st != BWAPI::UnitTypes::Terran_Marine &&
            st != BWAPI::UnitTypes::Terran_Firebat &&
            st != BWAPI::UnitTypes::Terran_Valkyrie)
          continue;

        bool nearEnemy = false;
        for (size_t ei = 0; ei < visibleEnemies.size(); ++ei)
        {
          if (sp.getDistance(visibleEnemies[ei]) <= 12.0 * 32.0) { nearEnemy = true; break; }
        }
        if (su->isUnderAttack() || su->isAttacking() || nearEnemy)
        {
          const double ew = w * (su->isUnderAttack() ? 1.8 : 1.0);
          engagedNodes.push_back(FrontNode{ sp, ew });
        }
      }

      auto densestPos = [&](const std::vector<FrontNode>& nodes) -> BWAPI::Position
      {
        if (nodes.empty()) return BWAPI::Positions::None;
        size_t bestIdx = 0;
        double bestDens = -1.0;
        for (size_t i = 0; i < nodes.size(); ++i)
        {
          double d = 0.0;
          for (size_t j = 0; j < nodes.size(); ++j)
          {
            if (nodes[i].pos.getDistance(nodes[j].pos) <= 16.0 * 32.0) d += nodes[j].w;
          }
          if (d > bestDens) { bestDens = d; bestIdx = i; }
        }
        double sx = 0.0, sy = 0.0, sw = 0.0;
        for (size_t j = 0; j < nodes.size(); ++j)
        {
          if (nodes[bestIdx].pos.getDistance(nodes[j].pos) > 16.0 * 32.0) continue;
          sx += nodes[j].pos.x * nodes[j].w;
          sy += nodes[j].pos.y * nodes[j].w;
          sw += nodes[j].w;
        }
        if (sw <= 0.0) return nodes[bestIdx].pos;
        return BWAPI::Position(static_cast<int>(sx / sw), static_cast<int>(sy / sw));
      };

      engagedFrontPos = densestPos(engagedNodes);
      if (engagedFrontPos.isValid() && homeCenter.isValid())
      {
        double hx = static_cast<double>(homeCenter.x - engagedFrontPos.x);
        double hy = static_cast<double>(homeCenter.y - engagedFrontPos.y);
        const double hl = std::sqrt(hx * hx + hy * hy);
        if (hl > 32.0)
        {
          const int ox = std::max(64, std::min(mapPxW - 64, engagedFrontPos.x + static_cast<int>((hx / hl) * (2.5 * 32.0))));
          const int oy = std::max(64, std::min(mapPxH - 64, engagedFrontPos.y + static_cast<int>((hy / hl) * (2.5 * 32.0))));
          engagedFrontPos = BWAPI::Position(ox, oy);
        }
      }
      if (strikeNodes.size() >= 3)
        strikeVesselTarget = densestPos(strikeNodes);
    }

    const BWAPI::Position baseDesired = cloakTarget.isValid() ? cloakTarget
                                      : (engagedFrontPos.isValid() ? engagedFrontPos
                                      : (strikeVesselTarget.isValid() ? strikeVesselTarget
                                      : (b.armyCenterValid ? b.armyCenter
                                      : (rt.homeGuardPos_.isValid() ? rt.homeGuardPos_ : BWAPI::Positions::None))));
    int totalVessels = 0;
    for (auto& fu : self->getUnits())
    {
      if (fu && fu->exists() && fu->isCompleted() &&
          fu->getType() == BWAPI::UnitTypes::Terran_Science_Vessel)
        ++totalVessels;
    }

    int casts = 0;
    std::set<int> usedTargets;
    int vesselIdx = 0;

    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->isCompleted() ||
          u->getType() != BWAPI::UnitTypes::Terran_Science_Vessel)
        continue;
      const int curIdx = vesselIdx++;

      // Pull critically damaged Vessels back toward home when taking fire.
      if (doVesselMove && u->isUnderAttack() && u->getHitPoints() * 2 < u->getType().maxHitPoints() &&
          homeCenter.isValid())
      {
        const BWAPI::Position up = u->getPosition();
        double hx = static_cast<double>(homeCenter.x - up.x);
        double hy = static_cast<double>(homeCenter.y - up.y);
        const double hl = std::sqrt(hx * hx + hy * hy);
        if (hl > 32.0)
        {
          const int rx = std::max(64, std::min(mapPxW - 64, up.x + static_cast<int>((hx / hl) * (5.0 * 32.0))));
          const int ry = std::max(64, std::min(mapPxH - 64, up.y + static_cast<int>((hy / hl) * (5.0 * 32.0))));
          if (rt.allowAction(ApmPriority::Standard) && u->move(BWAPI::Position(rx, ry)))
            rt.commitAction();
          continue;
        }
      }

      const BWAPI::Order vord = u->getOrder();
      const bool castingSpell = (vord == BWAPI::Orders::CastDefensiveMatrix ||
                                 vord == BWAPI::Orders::CastIrradiate ||
                                 vord == BWAPI::Orders::CastEMPShockwave);
      if (doVesselSpell && !castingSpell && casts < 3)
      {
        bool castThisVessel = false;
        if (hasEmp && u->getEnergy() >= 100)
        {
          std::vector<BWAPI::Unit> enemyUnits;
          for (BWAPI::Player e : BWAPI::Broodwar->enemies())
          {
            if (!e || e->isDefeated()) continue;
            for (auto& eu : e->getUnits())
            {
              if (!eu || !eu->exists() || eu->getType().isBuilding()) continue;
              if (u->getDistance(eu) <= 11 * 32) enemyUnits.push_back(eu);
            }
          }
          BWAPI::Position bestEmpPos = BWAPI::Positions::None;
          int bestEmpScore = 0;
          bool bestHitsMajorCaster = false;
          for (size_t ei = 0; ei < enemyUnits.size(); ++ei)
          {
            BWAPI::Unit eu = enemyUnits[ei];
            if (u->getDistance(eu) > 8 * 32) continue;
            const BWAPI::Position ep = eu->getPosition();
            if (!ep.isValid()) continue;
            int score = 0;
            bool hitsMajorCaster = false;
            for (size_t ej = 0; ej < enemyUnits.size(); ++ej)
            {
              BWAPI::Unit eu2 = enemyUnits[ej];
              if (eu2->getDistance(ep) > 3 * 32) continue;
              const BWAPI::UnitType et2 = eu2->getType();
              const bool isEnergyUnit = et2.isSpellcaster() ||
                                        et2 == BWAPI::UnitTypes::Terran_Battlecruiser ||
                                        et2 == BWAPI::UnitTypes::Terran_Science_Vessel ||
                                        et2 == BWAPI::UnitTypes::Terran_Ghost ||
                                        et2 == BWAPI::UnitTypes::Terran_Medic;
              if (isEnergyUnit && eu2->getEnergy() >= 40)
              {
                score += eu2->getEnergy() * 2;
                if (eu2->getEnergy() >= 60 &&
                    (et2 == BWAPI::UnitTypes::Terran_Battlecruiser ||
                     et2 == BWAPI::UnitTypes::Terran_Science_Vessel ||
                     et2 == BWAPI::UnitTypes::Protoss_High_Templar ||
                     et2 == BWAPI::UnitTypes::Protoss_Dark_Archon ||
                     et2 == BWAPI::UnitTypes::Zerg_Defiler ||
                     et2 == BWAPI::UnitTypes::Protoss_Arbiter))
                  hitsMajorCaster = true;
              }
              score += eu2->getShields();
            }
            if (score > bestEmpScore)
            {
              bestEmpScore = score;
              bestEmpPos = ep;
              bestHitsMajorCaster = hitsMajorCaster;
            }
          }
          const int empMinScore = bestHitsMajorCaster ? 120 : 160;
          if (bestEmpPos.isValid() && bestEmpScore >= empMinScore &&
              rt.allowAction(ApmPriority::Critical) &&
              u->useTech(BWAPI::TechTypes::EMP_Shockwave, bestEmpPos))
          {
            rt.commitAction();
            ++casts;
            castThisVessel = true;
            lastVesselSpellFrame_ = frame;
            rt.recordEvent("cmd: EMP_Shockwave at (" + std::to_string(bestEmpPos.x / 32) + "," +
                           std::to_string(bestEmpPos.y / 32) + ") score=" + std::to_string(bestEmpScore));
            continue;
          }
        }

        if (!castThisVessel && hasIrradiate && u->getEnergy() >= 75)
        {
          std::vector<BWAPI::Unit> orgEnemies;
          for (BWAPI::Player e : BWAPI::Broodwar->enemies())
          {
            if (!e || e->isDefeated()) continue;
            for (auto& eu : e->getUnits())
            {
              if (!eu || !eu->exists()) continue;
              const BWAPI::UnitType et = eu->getType();
              if (!et.isOrganic() || et.isBuilding()) continue;
              if (u->getDistance(eu) <= 12 * 32) orgEnemies.push_back(eu);
            }
          }

          BWAPI::Unit bestTarget = nullptr;
          int bestScore = 0x7fffffff;
          for (size_t oi = 0; oi < orgEnemies.size(); ++oi)
          {
            BWAPI::Unit eu = orgEnemies[oi];
            if (eu->isIrradiated()) continue;
            if (usedTargets.find(eu->getID()) != usedTargets.end()) continue;
            const int dist = u->getDistance(eu);
            if (dist > static_cast<int>(9.5 * 32)) continue;
            int adjOrg = 0;
            for (size_t oj = 0; oj < orgEnemies.size(); ++oj)
            {
              if (oi != oj && eu->getDistance(orgEnemies[oj]) <= static_cast<int>(2.5 * 32))
                ++adjOrg;
            }
            const BWAPI::UnitType et = eu->getType();
            int score = dist;
            if (et == BWAPI::UnitTypes::Zerg_Defiler ||
                et == BWAPI::UnitTypes::Zerg_Lurker)
            {
              score -= 300;
            }
            else if (et == BWAPI::UnitTypes::Zerg_Ultralisk ||
                     et == BWAPI::UnitTypes::Zerg_Mutalisk ||
                     et == BWAPI::UnitTypes::Zerg_Guardian ||
                     et == BWAPI::UnitTypes::Zerg_Devourer ||
                     et == BWAPI::UnitTypes::Protoss_High_Templar ||
                     et == BWAPI::UnitTypes::Protoss_Dark_Archon)
            {
              score -= 240;
            }
            else if (et == BWAPI::UnitTypes::Terran_SCV ||
                     et == BWAPI::UnitTypes::Zerg_Drone)
            {
              score -= 220 + adjOrg * 60;
            }
            else if (et == BWAPI::UnitTypes::Terran_Medic ||
                     et == BWAPI::UnitTypes::Terran_Ghost)
            {
              score -= 180 + adjOrg * 45;
            }
            else if (et == BWAPI::UnitTypes::Terran_Marine ||
                     et == BWAPI::UnitTypes::Terran_Firebat)
            {
              score -= 130 + adjOrg * 45;
            }
            else
            {
              score -= adjOrg * 35;
            }
            if (score < bestScore)
            {
              bestScore = score;
              bestTarget = eu;
            }
          }
          if (bestTarget && rt.allowAction(ApmPriority::Critical) &&
              u->useTech(BWAPI::TechTypes::Irradiate, bestTarget))
          {
            rt.commitAction();
            ++casts;
            castThisVessel = true;
            usedTargets.insert(bestTarget->getID());
            lastVesselSpellFrame_ = frame;
            rt.recordEvent("cmd: Irradiate " + bestTarget->getType().getName());
            continue;
          }
        }

        if (!castThisVessel && u->getEnergy() >= 100)
        {
          std::vector<BWAPI::Position> enemyCombatPos;
          for (BWAPI::Player e : BWAPI::Broodwar->enemies())
          {
            if (!e || e->isDefeated()) continue;
            for (auto& eu : e->getUnits())
            {
              if (!eu || !eu->exists()) continue;
              const BWAPI::UnitType et = eu->getType();
              if (et.isWorker() || et.isBeacon() || et.isSpecialBuilding()) continue;
              if (!et.canAttack() && et != BWAPI::UnitTypes::Terran_Bunker &&
                  et != BWAPI::UnitTypes::Zerg_Lurker && et != BWAPI::UnitTypes::Protoss_Reaver)
                continue;
              if (eu->getPosition().isValid()) enemyCombatPos.push_back(eu->getPosition());
            }
          }

          BWAPI::Unit protect = nullptr;
          int bestMatrixScore = -0x7fffffff;
          for (auto& f : self->getUnits())
          {
            if (!f || !f->exists() || !f->isCompleted()) continue;
            if (f->isDefenseMatrixed()) continue;
            if (usedTargets.find(f->getID()) != usedTargets.end()) continue;
            const auto mit = matrixTargetFrame_.find(f->getID());
            if (mit != matrixTargetFrame_.end() && frame - mit->second < 72) continue;
            const BWAPI::UnitType ft = f->getType();
            int baseVal = 0;
            if (ft == BWAPI::UnitTypes::Terran_Battlecruiser) baseVal = 220;
            else if (ft == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
                     ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) baseVal = 180;
            else if (ft == BWAPI::UnitTypes::Terran_Science_Vessel) baseVal = 170;
            else if (ft == BWAPI::UnitTypes::Terran_Goliath) baseVal = 130;
            else if (ft == BWAPI::UnitTypes::Terran_Valkyrie) baseVal = 110;
            else if (ft == BWAPI::UnitTypes::Terran_Vulture) baseVal = 90;
            else if (ft == BWAPI::UnitTypes::Terran_Medic ||
                     ft == BWAPI::UnitTypes::Terran_Ghost) baseVal = 80;
            else continue;

            const int dist = u->getDistance(f);
            if (dist > 10 * 32) continue;

            bool enemyNearby13 = false;
            bool enemyNearby9 = false;
            for (size_t ei = 0; ei < enemyCombatPos.size(); ++ei)
            {
              const int ed = f->getDistance(enemyCombatPos[ei]);
              if (ed <= 13 * 32) enemyNearby13 = true;
              if (ed <= 9 * 32) { enemyNearby9 = true; break; }
            }

            const int maxHp = std::max(1, ft.maxHitPoints());
            const int hpPct = (f->getHitPoints() * 100) / maxHp;
            if (ft == BWAPI::UnitTypes::Terran_Science_Vessel &&
                !f->isUnderAttack() && hpPct >= 80)
              continue;

            const bool qualify = f->isUnderAttack() ||
                                 (hpPct < 88 && enemyNearby13) ||
                                 (u->getEnergy() >= 130 && (f->isAttacking() || enemyNearby9) &&
                                  (ft == BWAPI::UnitTypes::Terran_Battlecruiser ||
                                   ft == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
                                   ft == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
                                   ft == BWAPI::UnitTypes::Terran_Goliath ||
                                   ft == BWAPI::UnitTypes::Terran_Vulture));
            if (!qualify) continue;

            const int mScore = baseVal + (f->isUnderAttack() ? 160 : 0) + (hpPct < 65 ? 100 : 0) - (dist / 4);
            if (mScore > bestMatrixScore)
            {
              bestMatrixScore = mScore;
              protect = f;
            }
          }
          if (protect && rt.allowAction(ApmPriority::Critical) &&
              u->useTech(BWAPI::TechTypes::Defensive_Matrix, protect))
          {
            rt.commitAction();
            ++casts;
            usedTargets.insert(protect->getID());
            matrixTargetFrame_[protect->getID()] = frame;
            lastVesselSpellFrame_ = frame;
            rt.recordEvent("cmd: Defensive_Matrix on " + protect->getType().getName());
            continue;
          }
        }
      }

      if (doVesselMove)
      {
        BWAPI::Position harassApproach = BWAPI::Positions::None;
        if (hasIrradiate && !cloakTarget.isValid() && u->getEnergy() >= 85 &&
            u->getHitPoints() * 100 >= u->getType().maxHitPoints() * 65 &&
            !u->isUnderAttack())
        {
          std::vector<BWAPI::Unit> allOrg;
          std::vector<BWAPI::Position> aaUnits;
          for (BWAPI::Player e : BWAPI::Broodwar->enemies())
          {
            if (!e || e->isDefeated()) continue;
            for (auto& eu : e->getUnits())
            {
              if (!eu || !eu->exists()) continue;
              const BWAPI::UnitType et = eu->getType();
              if (et.isOrganic() && !et.isBuilding()) allOrg.push_back(eu);
              if (et == BWAPI::UnitTypes::Terran_Goliath ||
                  et == BWAPI::UnitTypes::Terran_Marine ||
                  et == BWAPI::UnitTypes::Terran_Valkyrie ||
                  et == BWAPI::UnitTypes::Terran_Wraith ||
                  et == BWAPI::UnitTypes::Terran_Missile_Turret ||
                  et == BWAPI::UnitTypes::Protoss_Dragoon ||
                  et == BWAPI::UnitTypes::Protoss_Corsair ||
                  et == BWAPI::UnitTypes::Protoss_Scout ||
                  et == BWAPI::UnitTypes::Protoss_Photon_Cannon ||
                  et == BWAPI::UnitTypes::Zerg_Hydralisk ||
                  et == BWAPI::UnitTypes::Zerg_Mutalisk ||
                  et == BWAPI::UnitTypes::Zerg_Scourge ||
                  et == BWAPI::UnitTypes::Zerg_Spore_Colony)
              {
                if (eu->getPosition().isValid()) aaUnits.push_back(eu->getPosition());
              }
            }
          }

          BWAPI::Unit bestHarass = nullptr;
          int bestHarassScore = -0x7fffffff;
          for (size_t i = 0; i < allOrg.size(); ++i)
          {
            BWAPI::Unit eu = allOrg[i];
            if (eu->isIrradiated()) continue;
            const int dist = u->getDistance(eu);
            if (dist <= static_cast<int>(8.5 * 32) || dist > 20 * 32) continue;
            if (!(totalVessels >= 2 || (baseDesired.isValid() && eu->getDistance(baseDesired) <= 15 * 32)))
              continue;

            int adjOrg = 0;
            for (size_t j = 0; j < allOrg.size(); ++j)
            {
              if (i != j && eu->getDistance(allOrg[j]) <= static_cast<int>(2.5 * 32)) ++adjOrg;
            }
            const BWAPI::UnitType et = eu->getType();
            const bool isWorkerCluster = ((et == BWAPI::UnitTypes::Terran_SCV || et == BWAPI::UnitTypes::Zerg_Drone) && adjOrg >= 1);
            const bool isBioCluster = ((et == BWAPI::UnitTypes::Terran_Marine ||
                                        et == BWAPI::UnitTypes::Terran_Medic ||
                                        et == BWAPI::UnitTypes::Terran_Firebat ||
                                        et == BWAPI::UnitTypes::Terran_Ghost) && adjOrg >= 2);
            const bool isHighVal = (et == BWAPI::UnitTypes::Zerg_Defiler ||
                                    et == BWAPI::UnitTypes::Zerg_Lurker ||
                                    et == BWAPI::UnitTypes::Zerg_Ultralisk ||
                                    et == BWAPI::UnitTypes::Zerg_Mutalisk ||
                                    et == BWAPI::UnitTypes::Protoss_High_Templar);
            if (!isWorkerCluster && !isBioCluster && !isHighVal) continue;

            int aaDanger = 0;
            for (size_t a = 0; a < aaUnits.size(); ++a)
            {
              if (eu->getDistance(aaUnits[a]) <= 9 * 32) ++aaDanger;
            }
            if (aaDanger > 2) continue;

            const int hScore = (isHighVal ? 260 : (isWorkerCluster ? 220 : 160)) + adjOrg * 55 - (dist / 8) - aaDanger * 40;
            if (hScore > bestHarassScore)
            {
              bestHarassScore = hScore;
              bestHarass = eu;
            }
          }

          if (bestHarass)
          {
            const BWAPI::Position ep = bestHarass->getPosition();
            const BWAPI::Position up = u->getPosition();
            double vx = static_cast<double>(up.x - ep.x);
            double vy = static_cast<double>(up.y - ep.y);
            const double vl = std::sqrt(vx * vx + vy * vy);
            if (vl > 32.0)
            {
              const int hx = std::max(64, std::min(mapPxW - 64, ep.x + static_cast<int>((vx / vl) * (7.5 * 32.0))));
              const int hy = std::max(64, std::min(mapPxH - 64, ep.y + static_cast<int>((vy / vl) * (7.5 * 32.0))));
              harassApproach = BWAPI::Position(hx, hy);
            }
          }
        }

        if (harassApproach.isValid())
        {
          if (u->getDistance(harassApproach) > 2 * 32 &&
              rt.allowAction(ApmPriority::Standard) && u->move(harassApproach))
            rt.commitAction();
        }
        else if (baseDesired.isValid())
        {
          const double angle = static_cast<double>(curIdx) * 1.25;
          const int ox = static_cast<int>(std::cos(angle) * (2.5 * 32.0));
          const int oy = static_cast<int>(std::sin(angle) * (2.5 * 32.0));
          const BWAPI::Position spreadPos(std::max(64, std::min(mapPxW - 64, baseDesired.x + ox)),
                                          std::max(64, std::min(mapPxH - 64, baseDesired.y + oy)));
          if (spreadPos.isValid() && u->getDistance(spreadPos) > 2 * 32 &&
              rt.allowAction(ApmPriority::Standard) && u->move(spreadPos))
            rt.commitAction();
        }
      }
    }
  }

  // 4) Non-edge perimeter Spider Mines around bases to catch drops & flanks,
  //    plus proactive forward/map-control Spider Mines as Vultures patrol and advance.
  manageBasePerimeterMines(rt);
  manageForwardMines(rt);
  manageVultureMapControl(rt);

  // 5) Cloaked Wraith wing (Overlord snipe vs Zerg, BC/Carrier interception vs T/P), Ghost Lockdown, BC Yamato.
  microWraiths(rt);
  microGhosts(rt);
  microBattlecruisers(rt);
}

void TerranStrategy::manageBasePerimeterMines(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self || !self->hasResearched(BWAPI::TechTypes::Spider_Mines)) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame - lastBaseMineFrame_ < 24) return;

  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  const PlayerState& b = rt.bb();
  const BWAPI::Position enemyPos = b.enemyBase.isValid() ? baseCenter(b.enemyBase) : BWAPI::Positions::None;
  const BWAPI::Position mapCenter(mw * 16, mh * 16);

  std::vector<BWAPI::TilePosition> depots;
  std::vector<BWAPI::Position> mines;
  std::vector<BWAPI::Unit> freeVultures;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType ut = u->getType();
    if (ut.isResourceDepot()) depots.push_back(u->getTilePosition());
    else if (ut == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine) mines.push_back(u->getPosition());
    else if (ut == BWAPI::UnitTypes::Terran_Vulture && u->getSpiderMineCount() >= 2 &&
             u->getOrder() != BWAPI::Orders::PlaceMine && !u->isAttacking() &&
             rt.strikeSquadIds_.find(u->getID()) == rt.strikeSquadIds_.end())
    {
      const BWAPI::Position ep = nearestVisibleEnemyPos(b, u->getPosition());
      if (!ep.isValid() || ep.getDistance(u->getPosition()) > 9.0 * 32.0)
        freeVultures.push_back(u);
    }
  }
  if (depots.empty() || freeVultures.empty()) return;

  for (size_t di = 0; di < depots.size(); ++di)
  {
    const BWAPI::TilePosition& dp = depots[di];
    const BWAPI::Position dpos = baseCenter(dp);
    int nearMines = 0;
    for (size_t m = 0; m < mines.size(); ++m)
      if (mines[m].getDistance(dpos) <= 13.0 * 32.0) ++nearMines;
    if (nearMines >= 4) continue;

    // Prefer fresh 3-mine Vultures so they drop 1 mine at home and head out with 2 mines ready.
    BWAPI::Unit vulture = nullptr;
    int bestVScore = 0x7fffffff;
    for (size_t vi = 0; vi < freeVultures.size(); ++vi)
    {
      const int vd = freeVultures[vi]->getDistance(dpos);
      if (vd > 22 * 32) continue;
      const int vscore = vd - (freeVultures[vi]->getSpiderMineCount() >= 3 ? 600 : 0);
      if (vscore < bestVScore) { bestVScore = vscore; vulture = freeVultures[vi]; }
    }
    if (!vulture) continue;

    const int dElev = BWAPI::Broodwar->getGroundHeight(dp.x + 1, dp.y + 1) / 2;
    const int depotEdgeDist = std::min(std::min(dp.x, dp.y), std::min(mw - 4 - dp.x, mh - 3 - dp.y));
    BWAPI::Position bestSpot = BWAPI::Positions::None;
    double bestScore = -1e18;

    for (int oy = -11; oy <= 11; oy += 2)
    {
      for (int ox = -11; ox <= 11; ox += 2)
      {
        const int r2 = ox * ox + oy * oy;
        if (r2 < 7 * 7 || r2 > 11 * 11) continue;
        const int tx = dp.x + 2 + ox;
        const int ty = dp.y + 1 + oy;
        if (tx < 5 || ty < 5 || tx > mw - 6 || ty > mh - 6) continue;
        const int edgeDist = std::min(std::min(tx, ty), std::min(mw - 1 - tx, mh - 1 - ty));
        if (edgeDist < depotEdgeDist - 1) continue;
        if (!isTileFullyWalkable(tx, ty, mw, mh)) continue;
        if ((BWAPI::Broodwar->getGroundHeight(tx, ty) / 2) != dElev) continue;

        const BWAPI::Position cand(tx * 32 + 16, ty * 32 + 16);
        if (!cand.isValid() || !vulture->hasPath(cand)) continue;

        bool tooClose = false;
        for (size_t m = 0; m < mines.size(); ++m)
          if (mines[m].getDistance(cand) < 4.5 * 32.0) { tooClose = true; break; }
        if (tooClose) continue;

        for (auto& f : self->getUnits())
        {
          if (!f || !f->exists() || f->getID() == vulture->getID()) continue;
          const BWAPI::UnitType ft = f->getType();
          if (ft.isFlyer() || ft == BWAPI::UnitTypes::Terran_Vulture ||
              ft == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine)
            continue;
          if (f->getDistance(cand) < static_cast<int>(3.5 * 32)) { tooClose = true; break; }
        }
        if (tooClose) continue;

        for (size_t i = 0; i < b.mineralSpots.size(); ++i)
          if (b.mineralSpots[i].pos.getDistance(cand) < 3.5 * 32.0) { tooClose = true; break; }
        if (tooClose) continue;

        // Bias base mines toward ramps, narrow flanks, and enemy/drop approaches.
        int narrowBonus = 0;
        bool nearRamp = false;
        for (int ny = -4; ny <= 4; ++ny)
        {
          for (int nx = -4; nx <= 4; ++nx)
          {
            const int kx = tx + nx;
            const int ky = ty + ny;
            if (kx < 2 || ky < 2 || kx >= mw - 2 || ky >= mh - 2) continue;
            if (!isTileFullyWalkable(kx, ky, mw, mh)) ++narrowBonus;
            else if ((BWAPI::Broodwar->getGroundHeight(kx, ky) / 2) != dElev) nearRamp = true;
          }
        }
        double score = static_cast<double>(edgeDist) * 1.5 +
                       static_cast<double>(std::min(narrowBonus, 16)) * 0.6 +
                       (nearRamp ? 10.0 : 0.0);
        if (enemyPos.isValid()) score -= cand.getDistance(enemyPos) * (0.3 / 32.0);
        else score -= cand.getDistance(mapCenter) * (0.2 / 32.0);
        if (score > bestScore) { bestScore = score; bestSpot = cand; }
      }
    }

    if (bestSpot.isValid() && rt.allowAction(ApmPriority::Standard) &&
        vulture->useTech(BWAPI::TechTypes::Spider_Mines, bestSpot))
    {
      rt.commitAction();
      lastBaseMineFrame_ = frame;
      rt.recordEvent("cmd: base perimeter Spider_Mine at (" +
                     std::to_string(bestSpot.x / 32) + "," + std::to_string(bestSpot.y / 32) + ")");
      return;
    }
  }
}

void TerranStrategy::manageForwardMines(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self || !self->hasResearched(BWAPI::TechTypes::Spider_Mines)) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame - lastForwardMineFrame_ < 16) return;

  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  const PlayerState& b = rt.bb();

  std::vector<BWAPI::Position> mines;
  int vultureCount = 0;
  std::vector<BWAPI::Unit> readyVultures;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType ut = u->getType();
    if (ut == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine) mines.push_back(u->getPosition());
    else if (ut == BWAPI::UnitTypes::Terran_Vulture)
    {
      ++vultureCount;
      // Keep at least 1 mine reserved per Vulture for active mobile combat engagement.
      if (u->getSpiderMineCount() >= 2 && u->getOrder() != BWAPI::Orders::PlaceMine &&
          !u->isAttackFrame() && !u->isStartingAttack())
        readyVultures.push_back(u);
    }
  }
  if (readyVultures.empty()) return;

  for (size_t i = 0; i < readyVultures.size(); ++i)
  {
    BWAPI::Unit v = readyVultures[i];
    const BWAPI::Position pos = v->getPosition();
    if (!pos.isValid()) continue;
    const int tx = pos.x / 32;
    const int ty = pos.y / 32;
    if (!isTileFullyWalkable(tx, ty, mw, mh)) continue;

    bool outsideMineralLine = true;
    for (size_t d = 0; d < b.ownDepotPos.size(); ++d)
    {
      if (pos.getDistance(b.ownDepotPos[d]) <= 12.0 * 32.0)
      {
        outsideMineralLine = false;
        break;
      }
    }
    const bool atGuardPos = rt.homeGuardPos_.isValid() && pos.getDistance(rt.homeGuardPos_) <= 8.0 * 32.0;
    const bool atRallyPos = rt.strikeRallyPos_.isValid() && pos.getDistance(rt.strikeRallyPos_) <= 8.0 * 32.0;
    const bool atForwardAnchor = rt.forwardAnchorPos_.isValid() && pos.getDistance(rt.forwardAnchorPos_) <= 11.0 * 32.0;
    if (!outsideMineralLine && !atGuardPos && !atRallyPos && !atForwardAnchor) continue;

    // Targeted placement: only spend proactive field mines on chokes/bridges/ramps,
    // guard/rally/forward anchors, or enemy-side mineral clusters (denying expansions).
    const int myElev = BWAPI::Broodwar->getGroundHeight(tx, ty) / 2;
    int unwalkNeighbors = 0;
    bool nearRamp = false;
    for (int ny = -4; ny <= 4; ++ny)
    {
      for (int nx = -4; nx <= 4; ++nx)
      {
        const int kx = tx + nx;
        const int ky = ty + ny;
        if (kx < 2 || ky < 2 || kx >= mw - 2 || ky >= mh - 2) continue;
        if (!isTileFullyWalkable(kx, ky, mw, mh)) ++unwalkNeighbors;
        else if ((BWAPI::Broodwar->getGroundHeight(kx, ky) / 2) != myElev) nearRamp = true;
      }
    }
    const bool isTacticalTerrain = (unwalkNeighbors >= 6 || nearRamp);

    bool nearEnemyMineral = false;
    if (!isTacticalTerrain && !atGuardPos && !atRallyPos && !atForwardAnchor)
    {
      for (size_t m = 0; m < b.mineralSpots.size(); ++m)
      {
        if (b.mineralSpots[m].pos.getDistance(pos) > 9.0 * 32.0) continue;
        bool nearOwn = false;
        for (size_t d = 0; d < b.ownDepotPos.size(); ++d)
        {
          if (b.mineralSpots[m].pos.getDistance(b.ownDepotPos[d]) <= 16.0 * 32.0) { nearOwn = true; break; }
        }
        if (nearOwn) continue;
        if (b.allyExists && b.allyBase.isValid() &&
            b.mineralSpots[m].pos.getDistance(baseCenter(b.allyBase)) <= 14.0 * 32.0)
          continue;
        nearEnemyMineral = true;
        break;
      }
    }
    if (!isTacticalTerrain && !atGuardPos && !atRallyPos && !atForwardAnchor && !nearEnemyMineral) continue;

    bool blocked = false;
    const double minMineGap = atForwardAnchor ? (3.8 * 32.0) : (5.5 * 32.0);
    for (size_t m = 0; m < mines.size(); ++m)
    {
      if (mines[m].getDistance(pos) < minMineGap) { blocked = true; break; }
    }
    if (blocked) continue;

    for (auto& f : self->getUnits())
    {
      if (!f || !f->exists() || f->getID() == v->getID()) continue;
      const BWAPI::UnitType ft = f->getType();
      if (ft.isFlyer() || ft == BWAPI::UnitTypes::Terran_Vulture ||
          ft == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine)
        continue;
      if (f->getDistance(pos) < static_cast<int>(2.5 * 32)) { blocked = true; break; }
    }
    if (blocked) continue;

    for (size_t m = 0; m < b.mineralSpots.size(); ++m)
    {
      if (b.mineralSpots[m].pos.getDistance(pos) < 3.0 * 32.0) { blocked = true; break; }
    }
    if (blocked) continue;

    if (rt.allowAction(ApmPriority::Standard) && v->useTech(BWAPI::TechTypes::Spider_Mines, pos))
    {
      rt.commitAction();
      lastForwardMineFrame_ = frame;
      rt.recordEvent("cmd: forward Spider_Mine at (" + std::to_string(tx) + "," + std::to_string(ty) + ")");
      return;
    }
  }
}

void TerranStrategy::manageVultureMapControl(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  const PlayerState& b = rt.bb();
  const bool hasMines = self->hasResearched(BWAPI::TechTypes::Spider_Mines);
  const bool hasSpeed = self->getUpgradeLevel(BWAPI::UpgradeTypes::Ion_Thrusters) > 0;
  const int mapPxW = BWAPI::Broodwar->mapWidth() * 32;
  const int mapPxH = BWAPI::Broodwar->mapHeight() * 32;
  const BWAPI::Position homeCenter = b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None;

  // 1) Collect completed Vultures & manage wing lifecycle.
  std::vector<BWAPI::Unit> allVultures;
  std::map<int, BWAPI::Unit> vultureById;
  std::vector<BWAPI::Position> friendlyMines;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType ut = u->getType();
    if (ut == BWAPI::UnitTypes::Terran_Vulture)
    {
      allVultures.push_back(u);
      vultureById[u->getID()] = u;
    }
    else if (ut == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine)
    {
      friendlyMines.push_back(u->getPosition());
    }
  }

  const int totalVultures = static_cast<int>(allVultures.size());
  if (b.mode == "defend" || (b.mode == "assist" && totalVultures < 6) || totalVultures < 4)
  {
    rt.mapControlVultureIds_.clear();
    return;
  }

  const size_t targetWing = (totalVultures >= 12) ? 4 : ((totalVultures >= 8) ? 3 : ((totalVultures >= 4) ? 2 : 1));
  for (std::set<int>::iterator it = rt.mapControlVultureIds_.begin(); it != rt.mapControlVultureIds_.end(); )
  {
    std::map<int, BWAPI::Unit>::iterator vit = vultureById.find(*it);
    if (vit == vultureById.end())
    {
      it = rt.mapControlVultureIds_.erase(it);
      continue;
    }
    BWAPI::Unit v = vit->second;
    if (v->getSpiderMineCount() == 0 && v->getHitPoints() < 30)
    {
      it = rt.mapControlVultureIds_.erase(it);
      continue;
    }
    ++it;
  }

  if (rt.mapControlVultureIds_.size() < targetWing)
  {
    std::vector<BWAPI::Unit> candidates;
    for (size_t i = 0; i < allVultures.size(); ++i)
    {
      BWAPI::Unit v = allVultures[i];
      if (rt.mapControlVultureIds_.find(v->getID()) != rt.mapControlVultureIds_.end()) continue;
      if (v->getHitPoints() < 55) continue;
      candidates.push_back(v);
    }
    std::sort(candidates.begin(), candidates.end(), [&](BWAPI::Unit a, BWAPI::Unit c)
    {
      const bool aStrike = (rt.strikeSquadIds_.find(a->getID()) != rt.strikeSquadIds_.end());
      const bool cStrike = (rt.strikeSquadIds_.find(c->getID()) != rt.strikeSquadIds_.end());
      if (aStrike != cStrike) return !aStrike && cStrike;
      if (a->getSpiderMineCount() != c->getSpiderMineCount())
        return a->getSpiderMineCount() > c->getSpiderMineCount();
      return a->getHitPoints() > c->getHitPoints();
    });
    for (size_t i = 0; i < candidates.size() && rt.mapControlVultureIds_.size() < targetWing; ++i)
    {
      const int id = candidates[i]->getID();
      rt.mapControlVultureIds_.insert(id);
      rt.strikeSquadIds_.erase(id);
    }
  }

  std::vector<BWAPI::Unit> wing;
  wing.reserve(rt.mapControlVultureIds_.size());
  for (std::set<int>::const_iterator it = rt.mapControlVultureIds_.begin(); it != rt.mapControlVultureIds_.end(); ++it)
  {
    std::map<int, BWAPI::Unit>::iterator vit = vultureById.find(*it);
    if (vit != vultureById.end()) wing.push_back(vit->second);
  }
  if (wing.empty()) return;

  // 2) Cluster neutral/enemy expansions & build flanking patrol ring.
  struct MinCluster { double sx, sy; int cnt; };
  std::vector<MinCluster> clusters;
  for (size_t i = 0; i < b.mineralSpots.size(); ++i)
  {
    const BWAPI::Position& mp = b.mineralSpots[i].pos;
    if (!mp.isValid()) continue;
    int match = -1;
    for (size_t c = 0; c < clusters.size(); ++c)
    {
      const double cx = clusters[c].sx / clusters[c].cnt;
      const double cy = clusters[c].sy / clusters[c].cnt;
      const double dx = mp.x - cx;
      const double dy = mp.y - cy;
      if (dx * dx + dy * dy <= (9.0 * 32.0) * (9.0 * 32.0))
      {
        match = static_cast<int>(c);
        break;
      }
    }
    if (match >= 0)
    {
      clusters[static_cast<size_t>(match)].sx += mp.x;
      clusters[static_cast<size_t>(match)].sy += mp.y;
      clusters[static_cast<size_t>(match)].cnt += 1;
    }
    else
    {
      clusters.push_back(MinCluster{ static_cast<double>(mp.x), static_cast<double>(mp.y), 1 });
    }
  }

  std::vector<BWAPI::Position> expDenialCenters;
  std::vector<BWAPI::Position> patrol;
  auto isExcludedBase = [&](const BWAPI::Position& p) -> bool
  {
    for (size_t d = 0; d < b.ownDepotPos.size(); ++d)
    {
      if (p.getDistance(b.ownDepotPos[d]) <= 16.0 * 32.0) return true;
    }
    if (b.allyExists && b.allyBase.isValid() &&
        p.getDistance(baseCenter(b.allyBase)) <= 14.0 * 32.0)
      return true;
    return false;
  };

  for (size_t c = 0; c < clusters.size(); ++c)
  {
    if (clusters[c].cnt < 4) continue;
    const BWAPI::Position cp(static_cast<int>(clusters[c].sx / clusters[c].cnt),
                             static_cast<int>(clusters[c].sy / clusters[c].cnt));
    if (!cp.isValid() || isExcludedBase(cp)) continue;
    if (homeCenter.isValid() && !BWAPI::Broodwar->hasPath(homeCenter, cp)) continue;
    patrol.push_back(cp);
    bool mined = false;
    for (size_t m = 0; m < friendlyMines.size(); ++m)
    {
      if (friendlyMines[m].getDistance(cp) <= 7.0 * 32.0) { mined = true; break; }
    }
    if (!mined) expDenialCenters.push_back(cp);
  }

  for (size_t i = 0; i < b.allStartLocations.size(); ++i)
  {
    const BWAPI::TilePosition& tp = b.allStartLocations[i];
    if (!tp.isValid()) continue;
    const BWAPI::Position sp = baseCenter(tp);
    if (isExcludedBase(sp)) continue;
    if (homeCenter.isValid() && !BWAPI::Broodwar->hasPath(homeCenter, sp)) continue;
    bool dup = false;
    for (size_t p = 0; p < patrol.size(); ++p)
    {
      if (patrol[p].getDistance(sp) <= 10.0 * 32.0) { dup = true; break; }
    }
    if (!dup) patrol.push_back(sp);
  }

  if (!patrol.empty())
  {
    const double midX = mapPxW * 0.5;
    const double midY = mapPxH * 0.5;
    const double baseAng = homeCenter.isValid()
                               ? std::atan2(homeCenter.y - midY, homeCenter.x - midX)
                               : 0.0;
    const double twoPi = 6.283185307179586;
    auto arcOffset = [&](const BWAPI::Position& p) -> double
    {
      double diff = (std::atan2(p.y - midY, p.x - midX) - baseAng) * vultureFlankDir_;
      while (diff < 0.0) diff += twoPi;
      while (diff >= twoPi) diff -= twoPi;
      return diff;
    };
    std::sort(patrol.begin(), patrol.end(), [&](const BWAPI::Position& a, const BWAPI::Position& c)
    {
      return arcOffset(a) < arcOffset(c);
    });
  }

  // Helper to steer away from heavy anti-light defense while preserving flank sweep.
  auto issueKite = [&](BWAPI::Unit v, const BWAPI::Position& threatPos, double lateralWeight)
  {
    const BWAPI::Position vp = v->getPosition();
    double ax = static_cast<double>(vp.x - threatPos.x);
    double ay = static_cast<double>(vp.y - threatPos.y);
    const double al = std::sqrt(ax * ax + ay * ay);
    if (al > 1.0) { ax /= al; ay /= al; } else { ax = 1.0; ay = 0.0; }
    double vx = ax;
    double vy = ay;
    if (lateralWeight > 0.0)
    {
      const double lx = -ay * vultureFlankDir_;
      const double ly = ax * vultureFlankDir_;
      vx = ax * (1.0 - lateralWeight) + lx * lateralWeight;
      vy = ay * (1.0 - lateralWeight) + ly * lateralWeight;
      const double vl = std::sqrt(vx * vx + vy * vy);
      if (vl > 1.0) { vx /= vl; vy /= vl; }
    }
    const BWAPI::Position kitePos(
        std::max(64, std::min(mapPxW - 64, vp.x + static_cast<int>(vx * 4.5 * 32.0))),
        std::max(64, std::min(mapPxH - 64, vp.y + static_cast<int>(vy * 4.5 * 32.0))));
    if (kitePos.isValid() && rt.allowAction(ApmPriority::Micro) && v->move(kitePos))
      rt.commitAction();
  };

  auto isHeavyThreat = [](const BWAPI::UnitType& et) -> bool
  {
    return et == BWAPI::UnitTypes::Protoss_Photon_Cannon ||
           et == BWAPI::UnitTypes::Zerg_Sunken_Colony ||
           et == BWAPI::UnitTypes::Terran_Bunker ||
           et == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
           et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
           et == BWAPI::UnitTypes::Protoss_Dragoon ||
           et == BWAPI::UnitTypes::Terran_Goliath ||
           et == BWAPI::UnitTypes::Zerg_Lurker ||
           et == BWAPI::UnitTypes::Zerg_Ultralisk ||
           et == BWAPI::UnitTypes::Protoss_Reaver ||
           et == BWAPI::UnitTypes::Protoss_Archon;
  };

  auto isStaticHeavy = [](const BWAPI::UnitType& et) -> bool
  {
    return et == BWAPI::UnitTypes::Protoss_Photon_Cannon ||
           et == BWAPI::UnitTypes::Zerg_Sunken_Colony ||
           et == BWAPI::UnitTypes::Terran_Bunker ||
           et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode;
  };

  // 3) Per-Vulture tactical micro (danger swerve, expansion denial mining, worker raid, skirmish kite).
  std::vector<BWAPI::Unit> navigators;
  navigators.reserve(wing.size());
  bool swervedAway = false;
  for (size_t i = 0; i < wing.size(); ++i)
  {
    BWAPI::Unit v = wing[i];
    if (v->isAttackFrame() || v->isStartingAttack()) continue;
    if (v->getOrder() == BWAPI::Orders::PlaceMine) continue;
    const BWAPI::Position vp = v->getPosition();

    BWAPI::Unit nearestWorker = nullptr;
    int bestWorkerDist = 11 * 32 + 1;
    BWAPI::Unit nearestGround = nullptr;
    int bestGroundDist = static_cast<int>(7.5 * 32) + 1;
    int heavyCount9 = 0;
    int heavyCount8 = 0;
    bool staticHeavyClose = false;
    double txSum = 0.0, tySum = 0.0;
    int threatCnt = 0;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (et.isFlyer() || et.isBeacon() || et.isSpecialBuilding()) continue;
        const int d = v->getDistance(eu);
        if (d > 11 * 32) continue;
        if (et.isWorker())
        {
          if (d < bestWorkerDist) { bestWorkerDist = d; nearestWorker = eu; }
        }
        else if (isHeavyThreat(et))
        {
          if (d <= 9 * 32)
          {
            ++heavyCount9;
            txSum += eu->getPosition().x;
            tySum += eu->getPosition().y;
            ++threatCnt;
          }
          if (d <= 8 * 32) ++heavyCount8;
          if (isStaticHeavy(et) && d <= static_cast<int>(8.5 * 32)) staticHeavyClose = true;
        }
        else if (!et.isBuilding() && d < bestGroundDist)
        {
          bestGroundDist = d;
          nearestGround = eu;
        }
      }
    }

    // Danger swerve away from heavy defenses/tanks/groups or when low HP under fire.
    if (heavyCount9 >= 2 || staticHeavyClose || (v->getHitPoints() < 32 && v->isUnderAttack()))
    {
      const BWAPI::Position threatCenter = (threatCnt > 0)
          ? BWAPI::Position(static_cast<int>(txSum / threatCnt), static_cast<int>(tySum / threatCnt))
          : (nearestGround ? nearestGround->getPosition() : homeCenter);
      if (threatCenter.isValid())
      {
        issueKite(v, threatCenter, 0.30);
        swervedAway = true;
      }
      continue;
    }

    // Expansion-denial mining on unmined neutral/enemy mineral clusters.
    if (hasMines && v->getSpiderMineCount() >= 1 && frame - lastMineFrame_ >= 8)
    {
      bool nearExpDenial = false;
      for (size_t e = 0; e < expDenialCenters.size(); ++e)
      {
        if (vp.getDistance(expDenialCenters[e]) <= 6.5 * 32.0) { nearExpDenial = true; break; }
      }
      if (nearExpDenial)
      {
        bool safe = true;
        for (size_t m = 0; m < friendlyMines.size(); ++m)
        {
          if (friendlyMines[m].getDistance(vp) < 5.5 * 32.0) { safe = false; break; }
        }
        if (safe)
        {
          for (size_t m = 0; m < b.mineralSpots.size(); ++m)
          {
            if (b.mineralSpots[m].pos.getDistance(vp) < 2.2 * 32.0) { safe = false; break; }
          }
        }
        if (safe)
        {
          for (auto& f : self->getUnits())
          {
            if (!f || !f->exists() || f->getID() == v->getID()) continue;
            const BWAPI::UnitType ft = f->getType();
            if (ft.isFlyer() || ft == BWAPI::UnitTypes::Terran_Vulture ||
                ft == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine)
              continue;
            if (f->getDistance(vp) < static_cast<int>(2.5 * 32)) { safe = false; break; }
          }
        }
        if (safe && rt.allowAction(ApmPriority::Standard) &&
            v->useTech(BWAPI::TechTypes::Spider_Mines, vp))
        {
          rt.commitAction();
          lastMineFrame_ = frame;
          friendlyMines.push_back(vp);
          rt.recordEvent("cmd: vulture wing deny-mine expansion at (" +
                         std::to_string(vp.x / 32) + "," + std::to_string(vp.y / 32) + ")");
          continue;
        }
      }
    }

    // Flank worker raid when enemy mineral line is lightly guarded.
    if (nearestWorker && heavyCount8 < 2)
    {
      const int cd = v->getGroundWeaponCooldown();
      if (cd == 0)
      {
        if (v->getOrder() != BWAPI::Orders::AttackUnit || v->getOrderTarget() != nearestWorker)
        {
          if (rt.allowAction(ApmPriority::Micro) && v->attack(nearestWorker))
            rt.commitAction();
        }
      }
      else if (cd > 4 && bestWorkerDist <= static_cast<int>(5.5 * 32))
      {
        issueKite(v, nearestWorker->getPosition(), 0.25);
      }
      continue;
    }

    // Opportunistic skirmish kite against stray enemy ground units.
    if (nearestGround)
    {
      if (hasMines && v->getSpiderMineCount() >= 2 && frame - lastMineFrame_ >= 8 &&
          bestGroundDist >= static_cast<int>(2.2 * 32) && bestGroundDist <= static_cast<int>(7.5 * 32))
      {
        bool safe = true;
        for (size_t m = 0; m < friendlyMines.size(); ++m)
        {
          if (friendlyMines[m].getDistance(vp) < 2.5 * 32.0) { safe = false; break; }
        }
        if (safe)
        {
          for (auto& f : self->getUnits())
          {
            if (!f || !f->exists() || f->getID() == v->getID()) continue;
            const BWAPI::UnitType ft = f->getType();
            if (ft.isFlyer() || ft == BWAPI::UnitTypes::Terran_Vulture ||
                ft == BWAPI::UnitTypes::Terran_Vulture_Spider_Mine)
              continue;
            if (f->getDistance(vp) < static_cast<int>(2.5 * 32)) { safe = false; break; }
          }
        }
        if (safe && rt.allowAction(ApmPriority::Critical) &&
            v->useTech(BWAPI::TechTypes::Spider_Mines, vp))
        {
          rt.commitAction();
          lastMineFrame_ = frame;
          friendlyMines.push_back(vp);
          continue;
        }
      }
      const int cd = v->getGroundWeaponCooldown();
      if (cd == 0)
      {
        if (v->getOrder() != BWAPI::Orders::AttackUnit || v->getOrderTarget() != nearestGround)
        {
          if (rt.allowAction(ApmPriority::Micro) && v->attack(nearestGround))
            rt.commitAction();
        }
      }
      else if (cd > 4 && bestGroundDist <= static_cast<int>(5.5 * 32))
      {
        issueKite(v, nearestGround->getPosition(), 0.25);
      }
      continue;
    }

    navigators.push_back(v);
  }

  // 4) Coordinated flank-ring navigation (every 18 frames).
  if (patrol.empty())
  {
    rt.mapControlVultureIds_.clear();
    return;
  }
  if (frame - lastVultureWingFrame_ < 18) return;
  lastVultureWingFrame_ = frame;
  if (vulturePatrolIdx_ >= patrol.size()) vulturePatrolIdx_ = 0;

  if (swervedAway)
  {
    vulturePatrolIdx_ = (vulturePatrolIdx_ + 1) % patrol.size();
    if (vulturePatrolIdx_ == 0) vultureFlankDir_ = -vultureFlankDir_;
  }
  if (navigators.empty()) return;

  double wx = 0.0, wy = 0.0;
  for (size_t i = 0; i < navigators.size(); ++i)
  {
    wx += navigators[i]->getPosition().x;
    wy += navigators[i]->getPosition().y;
  }
  const BWAPI::Position wingCenter(static_cast<int>(wx / navigators.size()),
                                   static_cast<int>(wy / navigators.size()));

  BWAPI::Position goal = patrol[vulturePatrolIdx_];
  bool goalNeedsMine = false;
  if (hasMines)
  {
    for (size_t i = 0; i < navigators.size(); ++i)
    {
      if (navigators[i]->getSpiderMineCount() >= 1)
      {
        for (size_t e = 0; e < expDenialCenters.size(); ++e)
        {
          if (expDenialCenters[e].getDistance(goal) <= 8.0 * 32.0) { goalNeedsMine = true; break; }
        }
        break;
      }
    }
  }
  if (wingCenter.getDistance(goal) <= 6.5 * 32.0 && !goalNeedsMine)
  {
    vulturePatrolIdx_ = (vulturePatrolIdx_ + 1) % patrol.size();
    if (vulturePatrolIdx_ == 0) vultureFlankDir_ = -vultureFlankDir_;
    goal = patrol[vulturePatrolIdx_];
  }

  // Prefer nearby unmined expansion spots within 24 tiles when wing has mines.
  if (hasMines)
  {
    bool anyMine = false;
    for (size_t i = 0; i < navigators.size(); ++i)
      if (navigators[i]->getSpiderMineCount() >= 1) { anyMine = true; break; }
    if (anyMine)
    {
      BWAPI::Position bestDeny = BWAPI::Positions::None;
      double bestDenyD = 24.0 * 32.0;
      for (size_t e = 0; e < expDenialCenters.size(); ++e)
      {
        const double d = wingCenter.getDistance(expDenialCenters[e]);
        if (d < bestDenyD) { bestDenyD = d; bestDeny = expDenialCenters[e]; }
      }
      if (bestDeny.isValid()) goal = bestDeny;
    }
  }

  struct WingBatch { BWAPI::Position stepGoal; BWAPI::Unitset units; };
  std::vector<WingBatch> batches;
  std::vector<BWAPI::Position> turns;
  bool anyStalled = false;
  for (size_t i = 0; i < navigators.size(); ++i)
  {
    BWAPI::Unit v = navigators[i];
    BWAPI::Position stepGoal = goal;
    bool retry = false;
    if (!rt.groundRoute_.direct(v->getPosition(), goal))
    {
      retry = rt.groundRoute_.stalled(v, frame);
      const BWAPI::Position prev = (v->getOrder() == BWAPI::Orders::Move)
                                       ? v->getOrderTargetPosition()
                                       : BWAPI::Positions::None;
      stepGoal = rt.groundRoute_.waypoint(v->getPosition(), goal, turns, prev, retry);
      if (stepGoal != goal && std::find(turns.begin(), turns.end(), stepGoal) == turns.end())
        turns.push_back(stepGoal);
    }
    else if (v->getDistance(goal) > 5 * 32)
    {
      retry = rt.groundRoute_.stalled(v, frame);
    }
    if (retry) anyStalled = true;
    const int skipRad = (stepGoal != goal) ? 8 : (5 * 32);
    if (!retry && !v->isIdle() &&
        v->getOrder() == BWAPI::Orders::Move &&
        v->getOrderTargetPosition().isValid() &&
        v->getOrderTargetPosition().getDistance(stepGoal) <= skipRad)
      continue;
    auto batch = std::find_if(batches.begin(), batches.end(), [&](const WingBatch& wb) {
      return wb.stepGoal == stepGoal && wb.units.size() < 12;
    });
    if (batch == batches.end())
    {
      batches.push_back(WingBatch{ stepGoal, {} });
      batch = batches.end() - 1;
    }
    batch->units.insert(v);
  }
  if (anyStalled)
    vulturePatrolIdx_ = (vulturePatrolIdx_ + 1) % patrol.size();
  for (size_t i = 0; i < batches.size(); ++i)
  {
    if (!rt.allowAction(ApmPriority::Standard)) break;
    if (batches[i].units.move(batches[i].stepGoal))
      rt.commitAction();
  }
}

void TerranStrategy::microWraiths(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  const PlayerState& b = rt.bb();
  const int mapPxW = BWAPI::Broodwar->mapWidth() * 32;
  const int mapPxH = BWAPI::Broodwar->mapHeight() * 32;
  const BWAPI::Position homeCenter = b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None;

  std::vector<BWAPI::Unit> wraiths;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->isCompleted() && u->getType() == BWAPI::UnitTypes::Terran_Wraith)
      wraiths.push_back(u);
  }
  if (wraiths.empty()) return;

  std::vector<BWAPI::Unit> overlords;
  std::vector<BWAPI::Unit> scourge;
  std::vector<BWAPI::Unit> antiAir;
  std::vector<BWAPI::Unit> bonusTargets;
  std::vector<BWAPI::Unit> capitalAir;
  for (BWAPI::Player e : BWAPI::Broodwar->enemies())
  {
    if (!e || e->isDefeated()) continue;
    for (auto& eu : e->getUnits())
    {
      if (!eu || !eu->exists()) continue;
      const BWAPI::UnitType et = eu->getType();
      if (et == BWAPI::UnitTypes::Zerg_Overlord) overlords.push_back(eu);
      else if (et == BWAPI::UnitTypes::Zerg_Scourge) { scourge.push_back(eu); antiAir.push_back(eu); }
      else if (et == BWAPI::UnitTypes::Zerg_Spore_Colony ||
               et == BWAPI::UnitTypes::Zerg_Hydralisk ||
               et == BWAPI::UnitTypes::Zerg_Mutalisk ||
               et == BWAPI::UnitTypes::Zerg_Devourer)
      {
        antiAir.push_back(eu);
        if (et == BWAPI::UnitTypes::Zerg_Mutalisk) bonusTargets.push_back(eu);
      }
      else if (et == BWAPI::UnitTypes::Zerg_Guardian || et == BWAPI::UnitTypes::Zerg_Drone)
      {
        bonusTargets.push_back(eu);
      }
      else if (et == BWAPI::UnitTypes::Terran_Battlecruiser ||
               et == BWAPI::UnitTypes::Protoss_Carrier ||
               et == BWAPI::UnitTypes::Protoss_Arbiter ||
               et == BWAPI::UnitTypes::Terran_Science_Vessel ||
               et == BWAPI::UnitTypes::Terran_Valkyrie ||
               et == BWAPI::UnitTypes::Terran_Dropship ||
               et == BWAPI::UnitTypes::Protoss_Shuttle ||
               et == BWAPI::UnitTypes::Terran_Wraith)
      {
        capitalAir.push_back(eu);
        if (et == BWAPI::UnitTypes::Terran_Battlecruiser ||
            et == BWAPI::UnitTypes::Protoss_Carrier ||
            et == BWAPI::UnitTypes::Terran_Valkyrie ||
            et == BWAPI::UnitTypes::Terran_Wraith)
          antiAir.push_back(eu);
      }
      else if (et == BWAPI::UnitTypes::Terran_Goliath ||
               et == BWAPI::UnitTypes::Terran_Marine ||
               et == BWAPI::UnitTypes::Terran_Missile_Turret ||
               et == BWAPI::UnitTypes::Protoss_Dragoon ||
               et == BWAPI::UnitTypes::Protoss_Corsair ||
               et == BWAPI::UnitTypes::Protoss_Scout ||
               et == BWAPI::UnitTypes::Protoss_Photon_Cannon ||
               et == BWAPI::UnitTypes::Protoss_Archon)
      {
        antiAir.push_back(eu);
      }
    }
  }

  const bool hasCloak = self->hasResearched(BWAPI::TechTypes::Cloaking_Field);
  std::vector<BWAPI::Unit> hunters;
  hunters.reserve(wraiths.size());

  for (size_t i = 0; i < wraiths.size(); ++i)
  {
    BWAPI::Unit w = wraiths[i];
    const BWAPI::Position wp = w->getPosition();

    bool nearAA9 = false;
    bool nearAA12 = false;
    BWAPI::Position nearestThreatPos = BWAPI::Positions::None;
    int bestThreatD = 0x7fffffff;
    for (size_t k = 0; k < antiAir.size(); ++k)
    {
      const int d = w->getDistance(antiAir[k]);
      if (d <= 9 * 32) nearAA9 = true;
      if (d <= 12 * 32) nearAA12 = true;
      if (d < bestThreatD) { bestThreatD = d; nearestThreatPos = antiAir[k]->getPosition(); }
    }

    if (hasCloak && !w->isCloaked() && w->getEnergy() >= 30 && (w->isUnderAttack() || nearAA9))
    {
      if (rt.allowAction(ApmPriority::Critical) && w->cloak())
        rt.commitAction();
    }
    else if (w->isCloaked() && !w->isUnderAttack() && !nearAA12)
    {
      if (rt.allowAction(ApmPriority::Standard) && w->decloak())
        rt.commitAction();
    }

    // Emergency Scourge kite / snipe.
    BWAPI::Unit nearScourge = nullptr;
    int bestScourgeD = 7 * 32 + 1;
    for (size_t k = 0; k < scourge.size(); ++k)
    {
      const int d = w->getDistance(scourge[k]);
      if (d < bestScourgeD) { bestScourgeD = d; nearScourge = scourge[k]; }
    }
    if (nearScourge)
    {
      if (w->getAirWeaponCooldown() == 0)
      {
        if (rt.allowAction(ApmPriority::Micro) && w->attack(nearScourge))
          rt.commitAction();
      }
      else
      {
        const BWAPI::Position sp = nearScourge->getPosition();
        double ax = static_cast<double>(wp.x - sp.x);
        double ay = static_cast<double>(wp.y - sp.y);
        const double al = std::sqrt(ax * ax + ay * ay);
        if (al > 1.0) { ax /= al; ay /= al; } else { ax = 1.0; ay = 0.0; }
        const BWAPI::Position kite(std::max(64, std::min(mapPxW - 64, wp.x + static_cast<int>(ax * 5.0 * 32.0))),
                                   std::max(64, std::min(mapPxH - 64, wp.y + static_cast<int>(ay * 5.0 * 32.0))));
        if (kite.isValid() && rt.allowAction(ApmPriority::Micro) && w->move(kite))
          rt.commitAction();
      }
      continue;
    }

    // Low-HP retreat away from anti-air toward home.
    if (w->getHitPoints() < 45 && (w->isUnderAttack() || nearAA9))
    {
      double vx = 0.0, vy = 0.0;
      if (nearestThreatPos.isValid())
      {
        vx += static_cast<double>(wp.x - nearestThreatPos.x);
        vy += static_cast<double>(wp.y - nearestThreatPos.y);
      }
      if (homeCenter.isValid())
      {
        vx += static_cast<double>(homeCenter.x - wp.x) * 0.5;
        vy += static_cast<double>(homeCenter.y - wp.y) * 0.5;
      }
      const double vl = std::sqrt(vx * vx + vy * vy);
      if (vl > 1.0) { vx /= vl; vy /= vl; } else { vx = 1.0; vy = 0.0; }
      const BWAPI::Position retreat(std::max(64, std::min(mapPxW - 64, wp.x + static_cast<int>(vx * 6.0 * 32.0))),
                                    std::max(64, std::min(mapPxH - 64, wp.y + static_cast<int>(vy * 6.0 * 32.0))));
      if (retreat.isValid() && rt.allowAction(ApmPriority::Micro) && w->move(retreat))
        rt.commitAction();
      continue;
    }

    hunters.push_back(w);
  }

  if (hunters.empty() || frame - lastWraithOrderFrame_ < 12) return;
  lastWraithOrderFrame_ = frame;

  double sx = 0.0, sy = 0.0;
  for (size_t i = 0; i < hunters.size(); ++i)
  {
    sx += hunters[i]->getPosition().x;
    sy += hunters[i]->getPosition().y;
  }
  const BWAPI::Position wingCenter(static_cast<int>(sx / hunters.size()),
                                   static_cast<int>(sy / hunters.size()));

  // Anti-capital-ship mode (TvT Battlecruisers / TvP Carriers / Air threats):
  // focus-fire lowest-HP enemy capital ships with Cloak, or escort our main army/guard line.
  if (!b.enemyHasZerg || !capitalAir.empty())
  {
    BWAPI::Unit bestAir = nullptr;
    int bestAirScore = -0x7fffffff;
    for (size_t i = 0; i < capitalAir.size(); ++i)
    {
      BWAPI::Unit eu = capitalAir[i];
      const BWAPI::UnitType et = eu->getType();
      const int dWing = wingCenter.getDistance(eu->getPosition());
      bool nearUs = (dWing <= 22 * 32) || (b.armyCenterValid && eu->getDistance(b.armyCenter) <= 22 * 32);
      if (!nearUs)
      {
        for (size_t k = 0; k < b.ownDepotPos.size(); ++k)
        {
          if (eu->getDistance(b.ownDepotPos[k]) <= 22 * 32) { nearUs = true; break; }
        }
      }
      if (!nearUs) continue;
      int basePrio = 100;
      if (et == BWAPI::UnitTypes::Terran_Battlecruiser || et == BWAPI::UnitTypes::Protoss_Carrier)
        basePrio = 400;
      else if (et == BWAPI::UnitTypes::Terran_Science_Vessel || et == BWAPI::UnitTypes::Protoss_Arbiter)
        basePrio = 300;
      else if (et == BWAPI::UnitTypes::Terran_Valkyrie || et == BWAPI::UnitTypes::Terran_Dropship ||
               et == BWAPI::UnitTypes::Protoss_Shuttle)
        basePrio = 220;
      const int maxHp = std::max(1, et.maxHitPoints() + et.maxShields());
      const int missingPct = 100 - (((eu->getHitPoints() + eu->getShields()) * 100) / maxHp);
      const int score = basePrio + missingPct * 2 - (dWing / 8);
      if (score > bestAirScore) { bestAirScore = score; bestAir = eu; }
    }
    if (bestAir)
    {
      BWAPI::Unitset batch;
      for (size_t i = 0; i < hunters.size(); ++i)
      {
        BWAPI::Unit w = hunters[i];
        if (w->isAttackFrame() || w->isStartingAttack()) continue;
        if (w->getOrder() == BWAPI::Orders::AttackUnit && w->getOrderTarget() == bestAir) continue;
        batch.insert(w);
      }
      if (!batch.empty() && rt.allowAction(ApmPriority::Standard) && batch.attack(bestAir))
      {
        rt.commitAction();
        rt.recordEvent("cmd: wraith pack focus " + bestAir->getType().getName() +
                       " (" + std::to_string(batch.size()) + ")");
      }
      return;
    }

    const BWAPI::Position escort = b.armyCenterValid ? b.armyCenter
                                 : (rt.homeGuardPos_.isValid() ? rt.homeGuardPos_ : homeCenter);
    if (escort.isValid())
    {
      BWAPI::Unitset batch;
      for (size_t i = 0; i < hunters.size(); ++i)
      {
        if (hunters[i]->getDistance(escort) > 7 * 32 &&
            hunters[i]->getOrder() != BWAPI::Orders::Move)
          batch.insert(hunters[i]);
      }
      if (!batch.empty() && rt.allowAction(ApmPriority::Standard) && batch.move(escort))
        rt.commitAction();
    }
    if (!b.enemyHasZerg) return;
  }

  // Pick best isolated Overlord to snipe.
  BWAPI::Unit bestOv = nullptr;
  double bestOvScore = 1e18;
  for (size_t i = 0; i < overlords.size(); ++i)
  {
    BWAPI::Unit ov = overlords[i];
    bool sporeClose = false;
    int nearFighters = 0;
    for (size_t k = 0; k < antiAir.size(); ++k)
    {
      const int d = ov->getDistance(antiAir[k]);
      if (d > 8 * 32) continue;
      if (antiAir[k]->getType() == BWAPI::UnitTypes::Zerg_Spore_Colony) sporeClose = true;
      else if (antiAir[k]->getType() == BWAPI::UnitTypes::Zerg_Hydralisk ||
               antiAir[k]->getType() == BWAPI::UnitTypes::Zerg_Mutalisk)
        ++nearFighters;
    }
    if (sporeClose && nearFighters >= 4 && wraiths.size() < 5) continue;
    double score = wingCenter.getDistance(ov->getPosition()) +
                   (sporeClose ? 1500.0 : 0.0) +
                   static_cast<double>(nearFighters) * 220.0;
    if (score < bestOvScore) { bestOvScore = score; bestOv = ov; }
  }

  // Stage into a pack of >= 3 Wraiths before flying deep for snipes.
  if (wraiths.size() < 3 && (!bestOv || wingCenter.getDistance(bestOv->getPosition()) > 14.0 * 32.0))
  {
    if (homeCenter.isValid())
    {
      BWAPI::Unitset batch;
      for (size_t i = 0; i < hunters.size(); ++i)
      {
        if (hunters[i]->getDistance(homeCenter) > 8 * 32 &&
            hunters[i]->getOrder() != BWAPI::Orders::Move)
          batch.insert(hunters[i]);
      }
      if (!batch.empty() && rt.allowAction(ApmPriority::Standard) && batch.move(homeCenter))
        rt.commitAction();
    }
    return;
  }

  if (bestOv)
  {
    BWAPI::Unitset batch;
    for (size_t i = 0; i < hunters.size(); ++i)
    {
      BWAPI::Unit w = hunters[i];
      if (w->isAttackFrame() || w->isStartingAttack()) continue;
      if (w->getOrder() == BWAPI::Orders::AttackUnit && w->getOrderTarget() == bestOv) continue;
      batch.insert(w);
    }
    if (!batch.empty() && rt.allowAction(ApmPriority::Standard) && batch.attack(bestOv))
    {
      rt.commitAction();
      rt.recordEvent("cmd: wraith pack snipe Overlord (" + std::to_string(batch.size()) + ")");
    }
    return;
  }

  // Opportunistic isolated Guardian/Drone pick-off while patrolling.
  BWAPI::Unit bonus = nullptr;
  double bestBonusD = 12.0 * 32.0;
  for (size_t i = 0; i < bonusTargets.size(); ++i)
  {
    const double d = wingCenter.getDistance(bonusTargets[i]->getPosition());
    if (d < bestBonusD) { bestBonusD = d; bonus = bonusTargets[i]; }
  }
  if (bonus)
  {
    BWAPI::Unitset batch;
    for (size_t i = 0; i < hunters.size(); ++i)
    {
      BWAPI::Unit w = hunters[i];
      if (w->isAttackFrame() || w->isStartingAttack()) continue;
      if (w->getOrder() == BWAPI::Orders::AttackUnit && w->getOrderTarget() == bonus) continue;
      batch.insert(w);
    }
    if (!batch.empty() && rt.allowAction(ApmPriority::Standard) && batch.attack(bonus))
      rt.commitAction();
    return;
  }

  // Patrol enemy-side mineral spots & map perimeter edges to hunt lurking Overlords.
  std::vector<BWAPI::Position> patrol;
  const int inset = 6 * 32;
  if (b.enemyBase.isValid()) patrol.push_back(baseCenter(b.enemyBase));
  for (size_t i = 0; i < b.allStartLocations.size(); ++i)
  {
    const BWAPI::TilePosition& tp = b.allStartLocations[i];
    if (!tp.isValid()) continue;
    if (b.selfBase.isValid() && tileDist(tp, b.selfBase) < 14.0) continue;
    if (b.allyExists && b.allyBase.isValid() && tileDist(tp, b.allyBase) < 14.0) continue;
    patrol.push_back(baseCenter(tp));
  }
  patrol.push_back(BWAPI::Position(inset, inset));
  patrol.push_back(BWAPI::Position(mapPxW - inset, inset));
  patrol.push_back(BWAPI::Position(mapPxW - inset, mapPxH - inset));
  patrol.push_back(BWAPI::Position(inset, mapPxH - inset));
  if (patrol.empty()) return;

  if (wraithPatrolIdx_ >= patrol.size()) wraithPatrolIdx_ = 0;
  BWAPI::Position wp = patrol[wraithPatrolIdx_];
  if (wingCenter.getDistance(wp) <= 6.0 * 32.0)
  {
    wraithPatrolIdx_ = (wraithPatrolIdx_ + 1) % patrol.size();
    wp = patrol[wraithPatrolIdx_];
  }
  BWAPI::Unitset batch;
  for (size_t i = 0; i < hunters.size(); ++i)
  {
    BWAPI::Unit w = hunters[i];
    if (w->getOrder() == BWAPI::Orders::Move &&
        w->getOrderTargetPosition().isValid() &&
        w->getOrderTargetPosition().getDistance(wp) <= 5 * 32)
      continue;
    batch.insert(w);
  }
  if (!batch.empty() && rt.allowAction(ApmPriority::Standard) && batch.move(wp))
    rt.commitAction();
}

void TerranStrategy::manageCombatRepairScvs(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame - lastCombatRepairFrame_ < 12) return;
  lastCombatRepairFrame_ = frame;

  const PlayerState& b = rt.bb();
  auto isMechCore = [](const BWAPI::UnitType& ut) -> bool
  {
    return ut == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode ||
           ut == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
           ut == BWAPI::UnitTypes::Terran_Goliath ||
           ut == BWAPI::UnitTypes::Terran_Battlecruiser ||
           ut == BWAPI::UnitTypes::Terran_Science_Vessel;
  };

  int mechCount = 0;
  double sx = 0.0, sy = 0.0;
  int sc = 0;
  std::vector<BWAPI::Unit> damagedMech;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType ut = u->getType();
    if (!isMechCore(ut)) continue;
    ++mechCount;
    if (rt.strikeSquadIds_.find(u->getID()) != rt.strikeSquadIds_.end())
    {
      sx += u->getPosition().x;
      sy += u->getPosition().y;
      ++sc;
    }
    if (u->getHitPoints() * 100 < ut.maxHitPoints() * 88)
      damagedMech.push_back(u);
  }

  const BWAPI::Position homeRef = rt.homeGuardPos_.isValid()
                                      ? rt.homeGuardPos_
                                      : (b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None);

  if (b.mode != "attack" || frame < rt.elasticRetreatUntilFrame_ ||
      sc < 8 || mechCount < 8 || b.workers < 36 || b.mineralWorkers < 22 ||
      b.armySupply < 60.0 || rt.lastStrikeSupply_ < 45.0)
  {
    if (homeRef.isValid() && b.selfBase.isValid())
    {
      const BWAPI::Position selfCenter = baseCenter(b.selfBase);
      for (int id : rt.combatRepairScvIds_)
      {
        BWAPI::Unit scv = BWAPI::Broodwar->getUnit(id);
        if (scv && scv->exists() && !scv->isConstructing() &&
            scv->getDistance(selfCenter) > 14 * 32)
        {
          if (rt.allowAction(ApmPriority::Standard) && scv->move(homeRef))
            rt.commitAction();
        }
      }
    }
    rt.combatRepairScvIds_.clear();
    return;
  }

  BWAPI::Position escortAnchor(static_cast<int>(sx / sc), static_cast<int>(sy / sc));
  if (!escortAnchor.isValid()) return;

  const BWAPI::Position safeHomeRef = homeRef.isValid() ? homeRef : escortAnchor;
  const size_t forwardUsed = (rt.forwardScvId_ >= 0) ? 1u : 0u;
  const size_t desiredRepair = (sc >= 12 && b.mineralWorkers >= 26) ? 3u : 2u;
  const size_t targetCount = (desiredRepair > forwardUsed)
                                 ? std::min<size_t>(3u - forwardUsed, desiredRepair)
                                 : 0u;

  // Validate existing combat repair SCVs and pull endangered, solo-transit, or excess ones back.
  std::vector<BWAPI::Unit> repairSquad;
  for (std::set<int>::iterator it = rt.combatRepairScvIds_.begin(); it != rt.combatRepairScvIds_.end(); )
  {
    BWAPI::Unit scv = BWAPI::Broodwar->getUnit(*it);
    if (!scv || !scv->exists() || !scv->isCompleted() || !scv->getType().isWorker() ||
        scv->isConstructing())
    {
      it = rt.combatRepairScvIds_.erase(it);
      continue;
    }
    if (repairSquad.size() >= targetCount)
    {
      if (safeHomeRef.isValid() && b.selfBase.isValid() &&
          scv->getDistance(baseCenter(b.selfBase)) > 14 * 32)
      {
        if (rt.allowAction(ApmPriority::Standard) && scv->move(safeHomeRef))
          rt.commitAction();
      }
      it = rt.combatRepairScvIds_.erase(it);
      continue;
    }
    bool enemyThreatClose = false;
    for (auto& ep : BWAPI::Broodwar->enemies())
    {
      if (!ep) continue;
      for (auto& eu : ep->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const BWAPI::UnitType eut = eu->getType();
        if (eut.isWorker()) continue;
        if (!eut.canAttack() && eut != BWAPI::UnitTypes::Terran_Bunker &&
            eut != BWAPI::UnitTypes::Zerg_Lurker && eut != BWAPI::UnitTypes::Protoss_Reaver)
          continue;
        if (eu->getDistance(scv) <= 9 * 32) { enemyThreatClose = true; break; }
      }
      if (enemyThreatClose) break;
    }
    int friendlyEscorts = 0;
    if (enemyThreatClose)
    {
      for (size_t fi = 0; fi < b.combatUnits.size(); ++fi)
      {
        BWAPI::Unit fu = b.combatUnits[fi];
        if (!fu || !fu->exists() || !fu->isCompleted() || fu->isLoaded()) continue;
        if (fu->getDistance(scv) <= 10 * 32) ++friendlyEscorts;
      }
    }
    const bool soloInDanger = enemyThreatClose && friendlyEscorts < 2;
    if ((scv->getHitPoints() < 30 && scv->isUnderAttack()) || soloInDanger)
    {
      if (safeHomeRef.isValid() && rt.allowAction(ApmPriority::Critical) && scv->move(safeHomeRef))
        rt.commitAction();
      it = rt.combatRepairScvIds_.erase(it);
      continue;
    }
    repairSquad.push_back(scv);
    ++it;
  }

  // Only recruit new repair SCVs if escortAnchor is near an own depot or guarded by >= 4 combat units.
  bool anchorSafeForRecruit = false;
  for (size_t di = 0; di < b.ownDepotPos.size(); ++di)
  {
    if (b.ownDepotPos[di].getDistance(escortAnchor) <= 24.0 * 32.0)
    {
      anchorSafeForRecruit = true;
      break;
    }
  }
  if (!anchorSafeForRecruit)
  {
    int anchorGuards = 0;
    for (size_t fi = 0; fi < b.combatUnits.size(); ++fi)
    {
      BWAPI::Unit fu = b.combatUnits[fi];
      if (!fu || !fu->exists() || !fu->isCompleted() || fu->isLoaded()) continue;
      if (fu->getDistance(escortAnchor) <= 12 * 32 && ++anchorGuards >= 4)
      {
        anchorSafeForRecruit = true;
        break;
      }
    }
  }

  // Recruit up to targetCount empty-handed non-reserved SCVs.
  if (anchorSafeForRecruit && rt.combatRepairScvIds_.size() < targetCount)
  {
    struct Cand { BWAPI::Unit u; int d; };
    std::vector<Cand> cands;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->isCompleted() || !u->getType().isWorker()) continue;
      if (u->isConstructing() || u->isRepairing() || u->isGatheringGas() || u->isCarryingGas()) continue;
      if (u->isCarryingMinerals()) continue;
      if (isWorkerReserved(rt, u->getID())) continue;
      if (!(u->isIdle() || u->isGatheringMinerals())) continue;
      if (!u->hasPath(escortAnchor)) continue;
      cands.push_back(Cand{ u, u->getDistance(escortAnchor) });
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& c) { return a.d < c.d; });
    for (size_t i = 0; i < cands.size() && rt.combatRepairScvIds_.size() < targetCount; ++i)
    {
      rt.combatRepairScvIds_.insert(cands[i].u->getID());
      repairSquad.push_back(cands[i].u);
    }
  }
  if (repairSquad.empty()) return;

  // Compute staging point 4 tiles behind escortAnchor toward home.
  const int mwPx = BWAPI::Broodwar->mapWidth() * 32;
  const int mhPx = BWAPI::Broodwar->mapHeight() * 32;
  BWAPI::Position stagePos = escortAnchor;
  if (homeRef.isValid())
  {
    const double vx = static_cast<double>(homeRef.x - escortAnchor.x);
    const double vy = static_cast<double>(homeRef.y - escortAnchor.y);
    const double vl = std::sqrt(vx * vx + vy * vy);
    if (vl > 32.0)
    {
      stagePos = BWAPI::Position(
          std::max(64, std::min(mwPx - 64, escortAnchor.x + static_cast<int>((vx / vl) * (4.0 * 32.0)))),
          std::max(64, std::min(mhPx - 64, escortAnchor.y + static_cast<int>((vy / vl) * (4.0 * 32.0)))));
    }
  }
  if (stagePos.isValid() &&
      isNarrowChokeTile(stagePos.x / 32, stagePos.y / 32,
                        BWAPI::Broodwar->mapWidth(), BWAPI::Broodwar->mapHeight()))
  {
    const BWAPI::Position openStage = findNearestOpenTilePos(stagePos, homeRef, 2, 8);
    if (openStage.isValid()) stagePos = openStage;
  }

  std::vector<BWAPI::Position> turns;
  for (size_t i = 0; i < repairSquad.size(); ++i)
  {
    BWAPI::Unit scv = repairSquad[i];
    if (scv->isRepairing() && scv->getOrderTarget() && scv->getOrderTarget()->exists() &&
        scv->getOrderTarget()->getHitPoints() < scv->getOrderTarget()->getType().maxHitPoints())
      continue;

    BWAPI::Unit bestTarget = nullptr;
    double bestScore = 1e18;
    for (size_t k = 0; k < damagedMech.size(); ++k)
    {
      BWAPI::Unit mu = damagedMech[k];
      if (mu->getDistance(escortAnchor) > 16 * 32) continue;
      if (!scv->hasPath(mu)) continue;
      const BWAPI::UnitType mt = mu->getType();
      const double hpRatio = static_cast<double>(mu->getHitPoints()) /
                             static_cast<double>(std::max(1, mt.maxHitPoints()));
      double prio = (mt == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode ||
                     mt == BWAPI::UnitTypes::Terran_Battlecruiser ||
                     mt == BWAPI::UnitTypes::Terran_Science_Vessel)
                        ? -160.0
                        : 0.0;
      const double score = static_cast<double>(scv->getDistance(mu)) + hpRatio * 200.0 + prio;
      if (score < bestScore) { bestScore = score; bestTarget = mu; }
    }

    if (bestTarget)
    {
      if (scv->getOrder() == BWAPI::Orders::Repair && scv->getOrderTarget() == bestTarget) continue;
      if (rt.allowAction(ApmPriority::Standard) && scv->repair(bestTarget))
        rt.commitAction();
      continue;
    }

    if (stagePos.isValid() && scv->getDistance(stagePos) > 4 * 32)
    {
      BWAPI::Position stepGoal = stagePos;
      if (!rt.groundRoute_.direct(scv->getPosition(), stagePos))
      {
        const bool retry = rt.groundRoute_.stalled(scv, frame);
        const BWAPI::Position prev = (scv->getOrder() == BWAPI::Orders::Move)
                                         ? scv->getOrderTargetPosition()
                                         : BWAPI::Positions::None;
        stepGoal = rt.groundRoute_.waypoint(scv->getPosition(), stagePos, turns, prev, retry);
        if (stepGoal != stagePos && std::find(turns.begin(), turns.end(), stepGoal) == turns.end())
          turns.push_back(stepGoal);
      }
      if (scv->getOrder() == BWAPI::Orders::Move &&
          scv->getOrderTargetPosition().isValid() &&
          scv->getOrderTargetPosition().getDistance(stepGoal) <= 3 * 32)
        continue;
      if (rt.allowAction(ApmPriority::Standard) && scv->move(stepGoal))
        rt.commitAction();
    }
  }
}

void TerranStrategy::microGhosts(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame - lastGhostFrame_ < 8) return;
  lastGhostFrame_ = frame;

  const bool hasCloak = self->hasResearched(BWAPI::TechTypes::Personnel_Cloaking);
  const bool hasLockdown = self->hasResearched(BWAPI::TechTypes::Lockdown);
  std::set<int> usedLockdownTargets;

  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted() || u->getType() != BWAPI::UnitTypes::Terran_Ghost)
      continue;
    if (u->getID() == rt.nukeGhostId_ ||
        u->getOrder() == BWAPI::Orders::NukePaint ||
        u->getOrder() == BWAPI::Orders::NukeTrack)
      continue;

    int nearestEnemy = 0x7fffffff;
    BWAPI::Unit lockTarget = nullptr;
    int bestLockScore = 0;

    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists()) continue;
        const int d = u->getDistance(eu);
        if (d < nearestEnemy) nearestEnemy = d;
        if (!hasLockdown || u->getEnergy() < 100 || d > 10 * 32) continue;
        if (eu->isLockedDown() || eu->isStasised()) continue;
        if (usedLockdownTargets.find(eu->getID()) != usedLockdownTargets.end()) continue;
        const BWAPI::UnitType et = eu->getType();
        if (!et.isMechanical() || et.isBuilding() || et.isWorker()) continue;

        int prio = 0;
        if (et == BWAPI::UnitTypes::Protoss_Carrier) prio = 1000;
        else if (et == BWAPI::UnitTypes::Protoss_Arbiter) prio = 950;
        else if (et == BWAPI::UnitTypes::Terran_Battlecruiser) prio = 920;
        else if (et == BWAPI::UnitTypes::Protoss_Reaver) prio = 850;
        else if (et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) prio = 800;
        else if (et == BWAPI::UnitTypes::Terran_Science_Vessel) prio = 750;
        else if (et == BWAPI::UnitTypes::Protoss_Shuttle || et == BWAPI::UnitTypes::Terran_Dropship) prio = 700;
        else if (et == BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode) prio = 600;
        else if (et == BWAPI::UnitTypes::Protoss_Dragoon || et == BWAPI::UnitTypes::Terran_Goliath)
          prio = (u->getEnergy() >= 175) ? 350 : 0;

        if (prio > bestLockScore)
        {
          bestLockScore = prio;
          lockTarget = eu;
        }
      }
    }

    if (hasCloak && !u->isCloaked() && u->getEnergy() >= 30 &&
        (u->isUnderAttack() || nearestEnemy <= 10 * 32))
    {
      if (rt.allowAction(ApmPriority::Critical) && u->cloak())
        rt.commitAction();
    }
    else if (u->isCloaked() && !u->isUnderAttack() && nearestEnemy > 13 * 32)
    {
      if (rt.allowAction(ApmPriority::Standard) && u->decloak())
        rt.commitAction();
    }

    if (lockTarget && bestLockScore >= 350 &&
        rt.allowAction(ApmPriority::Critical) &&
        u->useTech(BWAPI::TechTypes::Lockdown, lockTarget))
    {
      rt.commitAction();
      usedLockdownTargets.insert(lockTarget->getID());
      rt.recordEvent("cmd: Lockdown " + lockTarget->getType().getName() +
                     " by Ghost#" + std::to_string(u->getID()));
    }
  }
}

void TerranStrategy::microBattlecruisers(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame - lastBcFrame_ < 12) return;
  lastBcFrame_ = frame;

  const PlayerState& b = rt.bb();
  const bool hasYamato = self->hasResearched(BWAPI::TechTypes::Yamato_Gun);
  const BWAPI::Position homeRef = rt.homeGuardPos_.isValid()
                                      ? rt.homeGuardPos_
                                      : (b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None);
  const int mapPxW = BWAPI::Broodwar->mapWidth() * 32;
  const int mapPxH = BWAPI::Broodwar->mapHeight() * 32;
  std::set<int> usedYamatoTargets;

  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted() ||
        u->getType() != BWAPI::UnitTypes::Terran_Battlecruiser)
      continue;

    if (u->getHitPoints() * 100 < u->getType().maxHitPoints() * 35 &&
        u->isUnderAttack() && homeRef.isValid())
    {
      const BWAPI::Position up = u->getPosition();
      const double vx = static_cast<double>(homeRef.x - up.x);
      const double vy = static_cast<double>(homeRef.y - up.y);
      const double vl = std::sqrt(vx * vx + vy * vy);
      if (vl > 32.0)
      {
        const BWAPI::Position pull(
            std::max(64, std::min(mapPxW - 64, up.x + static_cast<int>((vx / vl) * (6.0 * 32.0)))),
            std::max(64, std::min(mapPxH - 64, up.y + static_cast<int>((vy / vl) * (6.0 * 32.0)))));
        if (pull.isValid() && rt.allowAction(ApmPriority::Micro) && u->move(pull))
          rt.commitAction();
      }
      continue;
    }

    if (!hasYamato || u->getEnergy() < 150 || u->getOrder() == BWAPI::Orders::FireYamatoGun)
      continue;
    const auto ycit = yamatoCastFrame_.find(u->getID());
    if (ycit != yamatoCastFrame_.end() && frame - ycit->second < 72)
      continue;

    BWAPI::Unit bestTarget = nullptr;
    int bestScore = 0;
    for (BWAPI::Player e : BWAPI::Broodwar->enemies())
    {
      if (!e || e->isDefeated()) continue;
      for (auto& eu : e->getUnits())
      {
        if (!eu || !eu->exists() || eu->isStasised()) continue;
        if (usedYamatoTargets.find(eu->getID()) != usedYamatoTargets.end()) continue;
        const auto ytit = yamatoTargetFrame_.find(eu->getID());
        if (ytit != yamatoTargetFrame_.end() && frame - ytit->second < 96) continue;
        const int d = u->getDistance(eu);
        if (d > 11 * 32) continue;
        const BWAPI::UnitType et = eu->getType();
        int score = 0;
        if (et == BWAPI::UnitTypes::Protoss_Carrier) score = 1000;
        else if (et == BWAPI::UnitTypes::Protoss_Arbiter) score = 950;
        else if (et == BWAPI::UnitTypes::Terran_Battlecruiser) score = 920;
        else if (et == BWAPI::UnitTypes::Zerg_Ultralisk) score = 880;
        else if (et == BWAPI::UnitTypes::Protoss_Archon) score = 860;
        else if (et == BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode) score = 840;
        else if (et == BWAPI::UnitTypes::Protoss_Reaver) score = 820;
        else if (et == BWAPI::UnitTypes::Protoss_Photon_Cannon ||
                 et == BWAPI::UnitTypes::Zerg_Spore_Colony ||
                 et == BWAPI::UnitTypes::Terran_Missile_Turret ||
                 et == BWAPI::UnitTypes::Terran_Bunker ||
                 et == BWAPI::UnitTypes::Zerg_Sunken_Colony)
          score = 720;
        else if (et == BWAPI::UnitTypes::Terran_Goliath || et == BWAPI::UnitTypes::Protoss_Dragoon)
          score = 520;
        if (score > bestScore)
        {
          bestScore = score;
          bestTarget = eu;
        }
      }
    }

    if (bestTarget && rt.allowAction(ApmPriority::Critical) &&
        u->useTech(BWAPI::TechTypes::Yamato_Gun, bestTarget))
    {
      rt.commitAction();
      usedYamatoTargets.insert(bestTarget->getID());
      yamatoCastFrame_[u->getID()] = frame;
      yamatoTargetFrame_[bestTarget->getID()] = frame;
      rt.recordEvent("cmd: Yamato_Gun " + bestTarget->getType().getName() +
                     " by BC#" + std::to_string(u->getID()));
    }
  }
}

void TerranStrategy::manageNukes(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame - lastNukeFrame_ < 18) return;
  lastNukeFrame_ = frame;

  const PlayerState& b = rt.bb();
  int pendM = 0, pendG = 0;
  rt.pendingBuildCost(pendM, pendG);
  const int availM = self->minerals() - pendM;
  const int availG = self->gas() - pendG;

  bool hasReadyNuke = false;
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted() || u->getType() != BWAPI::UnitTypes::Terran_Nuclear_Silo)
      continue;
    if (u->hasNuke())
    {
      hasReadyNuke = true;
    }
    else if (!u->isTraining() && availM >= 200 && availG >= 200 && b.supplyLeft >= 8.0)
    {
      if (rt.allowAction(ApmPriority::Standard) && u->train(BWAPI::UnitTypes::Terran_Nuclear_Missile))
      {
        rt.commitAction();
        rt.recordEvent("cmd: arming Nuclear_Missile");
      }
    }
  }

  BWAPI::Unit ghost = (rt.nukeGhostId_ >= 0) ? BWAPI::Broodwar->getUnit(rt.nukeGhostId_) : nullptr;
  if (!ghost || !ghost->exists() || !ghost->isCompleted() ||
      ghost->getType() != BWAPI::UnitTypes::Terran_Ghost)
  {
    ghost = nullptr;
    rt.nukeGhostId_ = -1;
  }

  if (ghost && (ghost->getOrder() == BWAPI::Orders::NukePaint ||
                ghost->getOrder() == BWAPI::Orders::NukeTrack))
  {
    if (self->hasResearched(BWAPI::TechTypes::Personnel_Cloaking) &&
        !ghost->isCloaked() && ghost->getEnergy() >= 25 &&
        rt.allowAction(ApmPriority::Critical) && ghost->cloak())
      rt.commitAction();
    return;
  }

  if (!hasReadyNuke)
  {
    rt.nukeGhostId_ = -1;
    return;
  }

  if (!ghost)
  {
    int bestEnergy = -1;
    for (auto& u : self->getUnits())
    {
      if (!u || !u->exists() || !u->isCompleted() || u->getType() != BWAPI::UnitTypes::Terran_Ghost)
        continue;
      if (u->getEnergy() > bestEnergy)
      {
        bestEnergy = u->getEnergy();
        ghost = u;
      }
    }
    if (!ghost) return;
    rt.nukeGhostId_ = ghost->getID();
  }

  // Pick safest high-value enemy cluster >= 14 tiles away from all friendly/ally units.
  BWAPI::Position bestTarget = BWAPI::Positions::None;
  int bestScore = 0;
  for (BWAPI::Player e : BWAPI::Broodwar->enemies())
  {
    if (!e || e->isDefeated()) continue;
    for (auto& eu : e->getUnits())
    {
      if (!eu || !eu->exists()) continue;
      const BWAPI::UnitType et = eu->getType();
      if (!et.isBuilding() && !et.isResourceDepot()) continue;
      const BWAPI::Position ep = eu->getPosition();
      if (!ep.isValid() || !ghost->hasPath(ep)) continue;

      bool safe = true;
      for (auto& f : self->getUnits())
      {
        if (!f || !f->exists() || f->getID() == ghost->getID()) continue;
        if (f->getDistance(ep) < 14 * 32) { safe = false; break; }
      }
      if (!safe) continue;
      for (BWAPI::Player ally : BWAPI::Broodwar->allies())
      {
        if (!ally || ally->isObserver() || ally->isDefeated()) continue;
        for (auto& au : ally->getUnits())
        {
          if (au && au->exists() && au->getDistance(ep) < 14 * 32) { safe = false; break; }
        }
        if (!safe) break;
      }
      if (!safe) continue;

      int score = et.isResourceDepot() ? 60 : 20;
      for (auto& eu2 : e->getUnits())
      {
        if (!eu2 || !eu2->exists()) continue;
        if (eu2->getDistance(ep) <= 8 * 32)
        {
          const BWAPI::UnitType t2 = eu2->getType();
          if (t2.isResourceDepot()) score += 40;
          else if (t2.isBuilding()) score += 15;
          else if (!t2.isWorker()) score += 12;
          else score += 6;
        }
      }
      score -= ghost->getDistance(ep) / 64;
      if (score > bestScore) { bestScore = score; bestTarget = ep; }
    }
  }
  if (!bestTarget.isValid() || bestScore < 45) return;

  const BWAPI::Position nearEnemy = nearestVisibleEnemyPos(b, ghost->getPosition());
  if (self->hasResearched(BWAPI::TechTypes::Personnel_Cloaking) &&
      !ghost->isCloaked() && ghost->getEnergy() >= 30 &&
      nearEnemy.isValid() && nearEnemy.getDistance(ghost->getPosition()) <= 11.0 * 32.0)
  {
    if (rt.allowAction(ApmPriority::Critical) && ghost->cloak())
      rt.commitAction();
  }

  if (ghost->getDistance(bestTarget) <= 8.5 * 32.0)
  {
    if (rt.allowAction(ApmPriority::Critical) &&
        ghost->useTech(BWAPI::TechTypes::Nuclear_Strike, bestTarget))
    {
      rt.commitAction();
      rt.recordEvent("cmd: NUCLEAR LAUNCH at (" + std::to_string(bestTarget.x / 32) + "," +
                     std::to_string(bestTarget.y / 32) + ")");
    }
    return;
  }

  BWAPI::Position stepGoal = bestTarget;
  if (!rt.groundRoute_.direct(ghost->getPosition(), bestTarget))
  {
    std::vector<BWAPI::Position> turns;
    const bool retry = rt.groundRoute_.stalled(ghost, frame);
    const BWAPI::Position prev = (ghost->getOrder() == BWAPI::Orders::Move)
                                     ? ghost->getOrderTargetPosition()
                                     : BWAPI::Positions::None;
    stepGoal = rt.groundRoute_.waypoint(ghost->getPosition(), bestTarget, turns, prev, retry);
  }
  if (!(ghost->getOrder() == BWAPI::Orders::Move &&
        ghost->getOrderTargetPosition().isValid() &&
        ghost->getOrderTargetPosition().getDistance(stepGoal) <= 3 * 32))
  {
    if (rt.allowAction(ApmPriority::Standard) && ghost->move(stepGoal))
      rt.commitAction();
  }
}
}  // namespace scai
