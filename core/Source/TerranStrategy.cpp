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
  : lastScanFrame_(-100000),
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
    lastForwardFortFrame_(-100000)
{
}

void TerranStrategy::reset()
{
  resumeTriedFrame_.clear();
  repairTriedFrame_.clear();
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

bool TerranStrategy::canBuildSpecial(const Runtime& rt, BWAPI::UnitType type) const
{
  if (!type.isValid() || !type.isAddon()) return false;
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return false;
  const BWAPI::UnitType parent = type.whatBuilds().first;
  if (!parent.isValid() || rt.bb().countDone(parent) <= 0) return false;
  for (auto& u : self->getUnits())
  {
    if (u && u->exists() && u->getType() == parent && u->isCompleted() && !u->getAddon())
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
  struct ResBox { int x0, y0, x1, y1; double cx, cy; };

  std::vector<ResBox> localRes;
  double msx = 0.0, msy = 0.0;
  int mCount = 0;
  const PlayerState& st = rt.bb();
  for (size_t i = 0; i < st.mineralSpots.size(); ++i)
  {
    const BWAPI::TilePosition& mt = st.mineralSpots[i].tile;
    if (!mt.isValid() || tileDist(mt, base) > 14.0) continue;
    ResBox rb;
    rb.x0 = mt.x; rb.y0 = mt.y; rb.x1 = mt.x + 2; rb.y1 = mt.y + 1;
    rb.cx = mt.x + 1.0; rb.cy = mt.y + 0.5;
    localRes.push_back(rb);
    msx += rb.cx;
    msy += rb.cy;
    ++mCount;
  }
  const BWAPI::Unitset& geysers = BWAPI::Broodwar->getStaticGeysers();
  for (auto& g : geysers)
  {
    if (!g || !g->exists()) continue;
    const BWAPI::TilePosition gt = g->getTilePosition();
    if (!gt.isValid() || tileDist(gt, base) > 16.0) continue;
    ResBox rb;
    rb.x0 = gt.x; rb.y0 = gt.y; rb.x1 = gt.x + 4; rb.y1 = gt.y + 2;
    rb.cx = gt.x + 2.0; rb.cy = gt.y + 1.0;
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
      for (size_t k = 0; k < localRes.size(); ++k)
      {
        const ResBox& rb = localRes[k];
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

  // Clear forward anchor when retreating, defending, or before the push is substantial.
  if (b.mode == "defend" || frame < rt.elasticRetreatUntilFrame_ ||
      b.ownDepotPos.size() < 2 || b.armySupply < 24.0 || rt.strikeSquadIds_.size() < 6)
  {
    rt.forwardAnchorPos_ = BWAPI::Positions::None;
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

  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted() || u->getType() != BWAPI::UnitTypes::Terran_Bunker)
      continue;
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

    const bool isFrontBunker = (b.ownDepotPos.size() < 2) ||
                               !rt.homeGuardPos_.isValid() ||
                               (u->getDistance(rt.homeGuardPos_) <= 18 * 32) ||
                               (rt.forwardAnchorPos_.isValid() && u->getDistance(rt.forwardAnchorPos_) <= 14 * 32);
    const int desiredGarrison = enemyNear ? 4 : ((b.mode == "attack") ? (isFrontBunker ? 2 : 0) : (isFrontBunker ? 2 : 1));
    const int loadedCount = static_cast<int>(u->getLoadedUnits().size());

    if (loadedCount < desiredGarrison && u->getSpaceRemaining() > 0)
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
        if (rt.strikeSquadIds_.find(f->getID()) != rt.strikeSquadIds_.end() &&
            b.mode != "defend" && !enemyNear)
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
        rt.recordEvent("cmd: bunker load " + bestUnit->getType().getName());
      }
    }
    else if (!enemyNear && loadedCount > desiredGarrison && rt.allowAction(ApmPriority::Standard))
    {
      const BWAPI::Unitset loaded = u->getLoadedUnits();
      for (auto& lu : loaded)
      {
        if (lu && lu->exists() && u->unload(lu))
        {
          rt.commitAction();
          rt.recordEvent("cmd: bunker unload extra defender for mobile army");
          break;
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
    BWAPI::Unit bu = b->getBuildUnit();
    if (bu && bu->exists() && bu->isConstructing()) continue;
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
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType t = u->getType();
    if (!t.isBuilding()) continue;
    const int maxHp = t.maxHitPoints();
    if (maxHp <= 0 || u->getHitPoints() >= maxHp) continue;
    const int hpPct = u->getHitPoints() * 100 / maxHp;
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

  // 1) Auto Comsat Station Scanner Sweep against undetected cloaked / burrowed threats.
  const int frame = BWAPI::Broodwar->getFrameCount();
  if (frame - lastScanFrame_ >= 96)
  {
    BWAPI::Unit readyComsat = nullptr;
    for (auto& u : self->getUnits())
    {
      if (u && u->exists() && u->isCompleted() &&
          u->getType() == BWAPI::UnitTypes::Terran_Comsat_Station && u->getEnergy() >= 50)
      {
        readyComsat = u;
        break;
      }
    }
    if (readyComsat)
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
        rt.recordEvent("cmd: Scanner_Sweep at (" + std::to_string(scanPos.x / 32) + "," +
                       std::to_string(scanPos.y / 32) + ")");
      }
    }
  }

  // 2) Marine/Firebat Stim Packs, Siege Tank auto siege/unsiege, and Vulture hit-and-run + mines.
  const bool hasMines = self->hasResearched(BWAPI::TechTypes::Spider_Mines);
  const BWAPI::Position homeCenter = b.selfBase.isValid() ? baseCenter(b.selfBase) : BWAPI::Positions::None;
  const int mapPxW = BWAPI::Broodwar->mapWidth() * 32;
  const int mapPxH = BWAPI::Broodwar->mapHeight() * 32;
  const int mapW = BWAPI::Broodwar->mapWidth();
  const int mapH = BWAPI::Broodwar->mapHeight();

  // Precompute defensive line anchors, clearance zones, and Tank leapfrog state.
  struct ClearBox { int x0, y0, x1, y1; };
  std::vector<BWAPI::Position> frontBunkers;
  std::vector<BWAPI::Position> defSiegedPos;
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

      BWAPI::Unit nearest = nullptr;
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
          if (dist > 8 * 32) continue;
          // Prefer mobile combat/worker targets over static buildings.
          const int score = dist + (et.isBuilding() ? 160 : 0);
          if (score < bestScore)
          {
            bestScore = score;
            nearest = eu;
          }
        }
      }
      if (!nearest) continue;

      // Forward Spider Mine deployment (safe spacing away from friendly non-Vulture units/buildings).
      if (hasMines && u->getSpiderMineCount() > 0 && frame - lastMineFrame_ >= 8)
      {
        const int dist = u->getDistance(nearest);
        if (dist >= static_cast<int>(2.0 * 32) && dist <= static_cast<int>(8.5 * 32))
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
            const int minClear = ft.isBuilding() ? static_cast<int>(2.0 * 32) : static_cast<int>(2.5 * 32);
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

      // Hit-and-run kiting: snap-fire when ready, kite away (blended toward home/Tanks) on cooldown.
      const int cd = u->getGroundWeaponCooldown();
      if (cd == 0)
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
        const BWAPI::Position kitePos(kx, ky);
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
          if (d >= 3.5 * 32.0 && d <= 11.5 * 32.0) hasMidGround = true;
        }
      }
      const bool inElasticRetreat = (frame < rt.elasticRetreatUntilFrame_);
      const bool nearDefLine = rt.homeGuardPos_.isValid() && u->getDistance(rt.homeGuardPos_) <= 12 * 32;
      const bool safeToSiege = !inElasticRetreat || nearDefLine || minGd >= 8.0 * 32.0;
      const bool combatSiege = (safeToSiege && hasMidGround && minGd >= 2.5 * 32.0);
      const bool inStrike = (rt.strikeSquadIds_.find(u->getID()) != rt.strikeSquadIds_.end());
      const bool passiveOrGuardOrder = (b.order.kind != "follow" && b.order.kind != "retreat");
      const bool distantDefThreat = (b.order.kind == "defend" && b.order.target != "allyBase" &&
                                     rt.defendAnchor_.isValid() &&
                                     frame < rt.defendAnchorUntilFrame_ &&
                                     u->getDistance(rt.defendAnchor_) > 12.5 * 32.0);
      const bool wantPreSiege = !combatSiege && !inStrike && passiveOrGuardOrder && !distantDefThreat &&
                                safeToSiege && minGd >= 3.0 * 32.0 &&
                                static_cast<int>(defSiegedPos.size()) < maxPreSiege &&
                                inFrontDefensivePocket(u) && canPreSiegeHere(u);
      bool wantLeapfrogSiege = false;
      double myAdvDist = 0.0;
      if (!combatSiege && inStrike && inLeapfrogZone && safeToSiege && minGd >= 3.0 * 32.0 &&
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
          if (d >= 3.0 * 32.0 && d <= 12.5 * 32.0) hasMidGround = true;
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
          rt.homeGuardPos_.isValid() && u->getDistance(rt.homeGuardPos_) > 14.0 * 32.0)
      {
        staleDefPos = true;
        for (size_t bi = 0; bi < frontBunkers.size(); ++bi)
        {
          if (u->getDistance(frontBunkers[bi]) <= 8.5 * 32.0)
          {
            staleDefPos = false;
            break;
          }
        }
      }
      if (((!anyGround13 && (tankNeedsToMove || staleDefPos)) || meleeTrapped || retreatUnsiege) &&
          rt.allowAction(ApmPriority::Standard) && u->unsiege())
      {
        rt.commitAction();
        for (size_t si = 0; si < siegedStrikeEntries.size(); ++si)
        {
          if (siegedStrikeEntries[si].first == u->getID())
          {
            siegedStrikeEntries.erase(siegedStrikeEntries.begin() + static_cast<long>(si));
            break;
          }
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
  const bool doVesselMove = (frame - lastVesselOrderFrame_ >= 24);
  const bool doVesselSpell = (frame - lastVesselSpellFrame_ >= 24);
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
          if ((b.armyCenterValid && ep.getDistance(b.armyCenter) <= 18.0 * 32.0) ||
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

    const BWAPI::Position baseDesired = cloakTarget.isValid() ? cloakTarget
                                      : (b.armyCenterValid ? b.armyCenter : BWAPI::Positions::None);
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

      if (doVesselSpell && casts < 2)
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
          for (size_t ei = 0; ei < enemyUnits.size(); ++ei)
          {
            BWAPI::Unit eu = enemyUnits[ei];
            if (u->getDistance(eu) > 8 * 32) continue;
            const BWAPI::Position ep = eu->getPosition();
            if (!ep.isValid()) continue;
            int score = 0;
            for (size_t ej = 0; ej < enemyUnits.size(); ++ej)
            {
              BWAPI::Unit eu2 = enemyUnits[ej];
              if (eu2->getDistance(ep) > 3 * 32) continue;
              if (eu2->getType().isSpellcaster() && eu2->getEnergy() >= 40)
                score += eu2->getEnergy() * 2;
              score += eu2->getShields();
            }
            if (score > bestEmpScore)
            {
              bestEmpScore = score;
              bestEmpPos = ep;
            }
          }
          if (bestEmpPos.isValid() && bestEmpScore >= 160 &&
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
          BWAPI::Unit bestTarget = nullptr;
          int bestScore = 0x7fffffff;
          for (BWAPI::Player e : BWAPI::Broodwar->enemies())
          {
            if (!e || e->isDefeated()) continue;
            for (auto& eu : e->getUnits())
            {
              if (!eu || !eu->exists() || eu->isIrradiated()) continue;
              if (usedTargets.find(eu->getID()) != usedTargets.end()) continue;
              const BWAPI::UnitType et = eu->getType();
              if (!et.isOrganic() || et.isBuilding()) continue;
              const int dist = u->getDistance(eu);
              if (dist > 9 * 32) continue;
              int score = dist;
              if (et == BWAPI::UnitTypes::Zerg_Defiler ||
                  et == BWAPI::UnitTypes::Zerg_Lurker)
              {
                score -= 260;
              }
              else if (et == BWAPI::UnitTypes::Zerg_Mutalisk ||
                       et == BWAPI::UnitTypes::Zerg_Guardian ||
                       et == BWAPI::UnitTypes::Zerg_Devourer ||
                       et == BWAPI::UnitTypes::Zerg_Ultralisk ||
                       et == BWAPI::UnitTypes::Protoss_High_Templar)
              {
                score -= 200;
              }
              if (score < bestScore)
              {
                bestScore = score;
                bestTarget = eu;
              }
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
          BWAPI::Unit protect = nullptr;
          int bestDist = 0x7fffffff;
          for (auto& f : self->getUnits())
          {
            if (!f || !f->exists() || !f->isCompleted()) continue;
            if (!f->isUnderAttack() || f->isDefenseMatrixed()) continue;
            if (usedTargets.find(f->getID()) != usedTargets.end()) continue;
            const BWAPI::UnitType ft = f->getType();
            if (ft != BWAPI::UnitTypes::Terran_Siege_Tank_Tank_Mode &&
                ft != BWAPI::UnitTypes::Terran_Siege_Tank_Siege_Mode &&
                ft != BWAPI::UnitTypes::Terran_Medic &&
                ft != BWAPI::UnitTypes::Terran_Science_Vessel &&
                ft != BWAPI::UnitTypes::Terran_Goliath)
              continue;
            const int dist = u->getDistance(f);
            if (dist > 10 * 32) continue;
            if (dist < bestDist)
            {
              bestDist = dist;
              protect = f;
            }
          }
          if (protect && rt.allowAction(ApmPriority::Critical) &&
              u->useTech(BWAPI::TechTypes::Defensive_Matrix, protect))
          {
            rt.commitAction();
            ++casts;
            usedTargets.insert(protect->getID());
            lastVesselSpellFrame_ = frame;
            rt.recordEvent("cmd: Defensive_Matrix on " + protect->getType().getName());
            continue;
          }
        }
      }

      if (doVesselMove && baseDesired.isValid())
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

  // 4) Non-edge perimeter Spider Mines around bases to catch drops & flanks,
  //    plus proactive forward/map-control Spider Mines as Vultures patrol and advance.
  manageBasePerimeterMines(rt);
  manageForwardMines(rt);
  manageVultureMapControl(rt);

  // 5) Overlord-sniping Cloaked Wraith wing vs Zerg.
  if (b.enemyHasZerg) microWraiths(rt);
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
  if (b.mode == "defend" && b.armySupply < 14.0)
  {
    rt.mapControlVultureIds_.clear();
    return;
  }
  if (totalVultures < 2)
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
  if (patrol.empty() || frame - lastVultureWingFrame_ < 18) return;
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
  for (size_t i = 0; i < navigators.size(); ++i)
  {
    BWAPI::Unit v = navigators[i];
    BWAPI::Position stepGoal = goal;
    if (!rt.groundRoute_.direct(v->getPosition(), goal))
    {
      const bool retry = rt.groundRoute_.stalled(v, frame);
      const BWAPI::Position prev = (v->getOrder() == BWAPI::Orders::Move)
                                       ? v->getOrderTargetPosition()
                                       : BWAPI::Positions::None;
      stepGoal = rt.groundRoute_.waypoint(v->getPosition(), goal, turns, prev, retry);
      if (stepGoal != goal && std::find(turns.begin(), turns.end(), stepGoal) == turns.end())
        turns.push_back(stepGoal);
    }
    const int skipRad = (stepGoal != goal) ? 8 : (5 * 32);
    if (v->getOrder() == BWAPI::Orders::Move &&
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
}  // namespace scai
