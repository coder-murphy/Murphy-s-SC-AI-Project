#pragma once

#include <BWAPI.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

#include "Runtime.h"

namespace scai
{
namespace placement
{
inline double tileDist(const BWAPI::TilePosition& a, const BWAPI::TilePosition& b)
{
  const double dx = static_cast<double>(a.x - b.x);
  const double dy = static_cast<double>(a.y - b.y);
  return std::sqrt(dx * dx + dy * dy);
}

inline BWAPI::Position tileToCenter(const BWAPI::TilePosition& tp, int wTiles, int hTiles)
{
  BWAPI::Position p(tp);
  p.x += (wTiles * 32) / 2;
  p.y += (hTiles * 32) / 2;
  return p;
}

inline BWAPI::Position baseCenter(const BWAPI::TilePosition& tp)
{
  return tileToCenter(tp, 4, 3);
}

inline bool rectsOverlap(int ax0, int ay0, int ax1, int ay1, int bx0, int by0, int bx1, int by1)
{
  return ax0 < bx1 && bx0 < ax1 && ay0 < by1 && by0 < ay1;
}

inline bool overlapsPending(const Runtime& rt, const BWAPI::TilePosition& tile, const BWAPI::UnitType& type)
{
  const int wAddon = type.tileWidth() + (type.canBuildAddon() ? 2 : 0);
  const int h = type.tileHeight();
  for (size_t i = 0; i < rt.pendingBuilds_.size(); ++i)
  {
    const Runtime::PendingBuild& pb = rt.pendingBuilds_[i];
    if (!pb.tile.isValid()) continue;
    const int pwAddon = pb.type.tileWidth() + (pb.type.canBuildAddon() ? 2 : 0);
    const int ph = pb.type.tileHeight();
    // Always reject true footprint + addon overlap.
    if (rectsOverlap(pb.tile.x, pb.tile.y, pb.tile.x + pwAddon, pb.tile.y + ph,
                     tile.x, tile.y, tile.x + wAddon, tile.y + h))
      return true;
    // Keep 1-tile padding between non-identical types so concurrent builders never collide.
    if (pb.type != type)
    {
      if (rectsOverlap(pb.tile.x - 1, pb.tile.y - 1, pb.tile.x + pwAddon + 1, pb.tile.y + ph + 1,
                       tile.x, tile.y, tile.x + wAddon, tile.y + h))
        return true;
    }
  }
  return false;
}

inline bool placementReady(const Runtime& rt, const BWAPI::TilePosition& tile, const BWAPI::UnitType& type, bool isRefinery)
{
  if (!tile.isValid()) return false;
  if (rt.isTileBlocked(tile)) return false;
  if (!rt.isFootprintFree(tile, type, isRefinery)) return false;
  return !overlapsPending(rt, tile, type);
}

inline bool isTileFullyWalkable(int tx, int ty, int mw, int mh)
{
  if (tx < 1 || ty < 1 || tx >= mw - 1 || ty >= mh - 1) return false;
  const int wx0 = tx * 4;
  const int wy0 = ty * 4;
  for (int dy = 0; dy < 4; ++dy)
  {
    for (int dx = 0; dx < 4; ++dx)
    {
      if (!BWAPI::Broodwar->isWalkable(wx0 + dx, wy0 + dy)) return false;
    }
  }
  return true;
}

inline bool pointNearSegment(double px, double py, double ax, double ay, double bx, double by, double maxDist)
{
  const double sx = bx - ax, sy = by - ay;
  const double len2 = sx * sx + sy * sy;
  if (len2 < 1e-6) return false;
  const double t = ((px - ax) * sx + (py - ay) * sy) / len2;
  if (t < -0.10 || t > 1.15) return false;
  const double clamped = (t < 0.0) ? 0.0 : ((t > 1.0) ? 1.0 : t);
  const double qx = px - (ax + clamped * sx);
  const double qy = py - (ay + clamped * sy);
  return (qx * qx + qy * qy) < (maxDist * maxDist);
}

inline bool isWorkerReserved(const Runtime& rt, int workerId)
{
  if (workerId == rt.rescueProbeId_) return true;
  for (size_t i = 0; i < rt.pendingBuilds_.size(); ++i)
  {
    if (rt.pendingBuilds_[i].workerId == workerId) return true;
  }
  for (size_t i = 0; i < rt.openingScouts_.size(); ++i)
  {
    if (rt.openingScouts_[i].workerId == workerId) return true;
  }
  if (rt.militiaWorkerIds_.find(workerId) != rt.militiaWorkerIds_.end()) return true;
  if (rt.forwardScvId_ >= 0 && workerId == rt.forwardScvId_) return true;
  if (rt.expandBuilderId_ >= 0 && workerId == rt.expandBuilderId_) return true;
  if (rt.combatRepairScvIds_.find(workerId) != rt.combatRepairScvIds_.end()) return true;
  return false;
}

// Prevents placing non-depot structures inside any unclaimed candidate expansion's
// Command Center + addon footprint (with 3-tile perimeter clearance) on the same elevation.
inline bool overlapsReservedExpansion(const Runtime& rt,
                                      const BWAPI::TilePosition& ownDepot,
                                      int x0, int y0, int x1, int y1,
                                      int fpLevel)
{
  const PlayerState& st = rt.bb();
  for (size_t i = 0; i < st.expansionSites.size(); ++i)
  {
    const BWAPI::TilePosition& es = st.expansionSites[i].tile;
    if (!es.isValid()) continue;
    if (ownDepot.isValid() && tileDist(es, ownDepot) <= 4.0) continue;
    const int esElev = BWAPI::Broodwar->getGroundHeight(es.x + 1, es.y + 1) / 2;
    if (esElev != fpLevel) continue;
    if (rectsOverlap(es.x - 3, es.y - 3, es.x + 6 + 3, es.y + 3 + 3, x0, y0, x1, y1))
      return true;
  }
  return false;
}

// Returns true when build tile (tx, ty) lies inside a narrow bridge, ramp, or corridor
// (<= 5 build tiles wide along any of the 4 cardinal/diagonal axes).
inline bool isNarrowChokeTile(int tx, int ty, int mw, int mh)
{
  if (!isTileFullyWalkable(tx, ty, mw, mh)) return true;
  static const int kAxes[4][2] = { { 1, 0 }, { 0, 1 }, { 1, 1 }, { 1, -1 } };
  for (int a = 0; a < 4; ++a)
  {
    const int dx = kAxes[a][0];
    const int dy = kAxes[a][1];
    int posSpan = 0;
    for (int s = 1; s <= 4; ++s)
    {
      if (!isTileFullyWalkable(tx + dx * s, ty + dy * s, mw, mh)) break;
      ++posSpan;
    }
    int negSpan = 0;
    for (int s = 1; s <= 4; ++s)
    {
      if (!isTileFullyWalkable(tx - dx * s, ty - dy * s, mw, mh)) break;
      ++negSpan;
    }
    if (posSpan < 4 && negSpan < 4 && (posSpan + negSpan + 1) <= 5)
      return true;
  }
  return false;
}

// Returns true when (tx, ty) is a narrow choke/bridge tile or immediately adjacent (1-tile bridge lip).
inline bool isChokeOrApproachTile(int tx, int ty, int mw, int mh)
{
  if (isNarrowChokeTile(tx, ty, mw, mh)) return true;
  static const int kDirs[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
  for (int i = 0; i < 4; ++i)
  {
    if (isNarrowChokeTile(tx + kDirs[i][0], ty + kDirs[i][1], mw, mh)) return true;
  }
  return false;
}

// Finds the nearest walkable non-choke open-ground tile center within minR..maxR tiles,
// optionally biased toward `biasToward`.
inline BWAPI::Position findNearestOpenTilePos(const BWAPI::Position& from,
                                              const BWAPI::Position& biasToward,
                                              int minR,
                                              int maxR)
{
  if (!from.isValid()) return BWAPI::Positions::None;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  const int cx = from.x / 32;
  const int cy = from.y / 32;
  const int minR2 = minR * minR;
  const int maxR2 = maxR * maxR;
  const int step = (maxR <= 9) ? 1 : 2;
  BWAPI::Position bestPos = BWAPI::Positions::None;
  double bestScore = -1e18;
  for (int oy = -maxR; oy <= maxR; oy += step)
  {
    for (int ox = -maxR; ox <= maxR; ox += step)
    {
      const int r2 = ox * ox + oy * oy;
      if (r2 < minR2 || r2 > maxR2) continue;
      const int tx = cx + ox;
      const int ty = cy + oy;
      if (tx < 2 || ty < 2 || tx >= mw - 2 || ty >= mh - 2) continue;
      if (isNarrowChokeTile(tx, ty, mw, mh)) continue;
      const BWAPI::TilePosition tp(tx, ty);
      bool hasBldg = false;
      for (auto& u : BWAPI::Broodwar->getUnitsOnTile(tp))
      {
        if (u && u->exists() && (u->getType().isBuilding() || u->getType().isResourceContainer()))
        {
          hasBldg = true;
          break;
        }
      }
      if (hasBldg) continue;
      const BWAPI::Position pos(tx * 32 + 16, ty * 32 + 16);
      if (!pos.isValid() || !BWAPI::Broodwar->hasPath(from, pos)) continue;
      double score = -pos.getDistance(from);
      if (biasToward.isValid()) score -= pos.getDistance(biasToward) * 0.35;
      if (score > bestScore) { bestScore = score; bestPos = pos; }
    }
  }
  return bestPos;
}

struct BaseExitInfo
{
  bool valid = false;
  bool isRamp = false;
  bool isInvertedRamp = false;
  bool leadsToBattlefield = false;
  int depotElev = 0;
  int battlefieldDist = -1;
  double anchorX = 0.0;
  double anchorY = 0.0;
  int anchorDist = -1;
  BWAPI::TilePosition guardTile = BWAPI::TilePositions::None;
};

// Traces the shortest genuine walkable exit path from a base toward the real battlefield
// (explicit enemy base, closest ground-reachable enemy-candidate start location, or map center)
// using full-map 4-mini-tile edge BFS. Never picks a dead-end peninsula or side cliff.
inline BaseExitInfo analyzeBaseExit(const BWAPI::TilePosition& dp,
                                    const BWAPI::TilePosition& outGoal,
                                    std::vector<int>* outBfsDist = nullptr)
{
  BaseExitInfo info;
  if (!dp.isValid()) return info;
  const int mw = BWAPI::Broodwar->mapWidth();
  const int mh = BWAPI::Broodwar->mapHeight();
  if (mw <= 0 || mh <= 0) return info;
  const BWAPI::TilePosition goal = outGoal.isValid() ? outGoal : BWAPI::TilePosition(mw / 2, mh / 2);

  auto tileWalkCount = [&](int tx, int ty) -> int
  {
    if (tx < 0 || ty < 0 || tx >= mw || ty >= mh) return 0;
    int cnt = 0;
    for (int wy = 0; wy < 4; ++wy)
      for (int wx = 0; wx < 4; ++wx)
        if (BWAPI::Broodwar->isWalkable(tx * 4 + wx, ty * 4 + wy)) ++cnt;
    return cnt;
  };

  auto canWalkEdge = [&](int x, int y, int nx, int ny) -> bool
  {
    if (nx < 0 || ny < 0 || nx >= mw || ny >= mh) return false;
    int pass = 0;
    if (nx == x + 1)
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4 + 3, y * 4 + k) &&
            BWAPI::Broodwar->isWalkable(nx * 4, ny * 4 + k)) ++pass;
    }
    else if (nx == x - 1)
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4, y * 4 + k) &&
            BWAPI::Broodwar->isWalkable(nx * 4 + 3, ny * 4 + k)) ++pass;
    }
    else if (ny == y + 1)
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4 + k, y * 4 + 3) &&
            BWAPI::Broodwar->isWalkable(nx * 4 + k, ny * 4)) ++pass;
    }
    else
    {
      for (int k = 0; k < 4; ++k)
        if (BWAPI::Broodwar->isWalkable(x * 4 + k, y * 4) &&
            BWAPI::Broodwar->isWalkable(nx * 4 + k, ny * 4 + 3)) ++pass;
    }
    return pass >= 2;
  };

  auto chokeWidth = [&](int tx, int ty) -> int
  {
    static const int kDirs[4][2] = { { 1, 0 }, { 0, 1 }, { 1, 1 }, { 1, -1 } };
    int minSpan = 99;
    for (int d = 0; d < 4; ++d)
    {
      int span = 1;
      for (int s = 1; s <= 8; ++s)
      {
        if (tileWalkCount(tx + kDirs[d][0] * s, ty + kDirs[d][1] * s) < 10) break;
        ++span;
      }
      for (int s = 1; s <= 8; ++s)
      {
        if (tileWalkCount(tx - kDirs[d][0] * s, ty - kDirs[d][1] * s) < 10) break;
        ++span;
      }
      if (span < minSpan) minSpan = span;
    }
    return minSpan;
  };

  static const int kDx[4] = { 1, -1, 0, 0 };
  static const int kDy[4] = { 0, 0, 1, -1 };

  info.depotElev = BWAPI::Broodwar->getGroundHeight(dp.x + 1, dp.y + 1) / 2;

  std::vector<int> bfsDist(static_cast<size_t>(mw * mh), -1);
  std::vector<int> bfsParent(static_cast<size_t>(mw * mh), -1);
  std::vector<int> queue;
  queue.reserve(static_cast<size_t>(mw * mh / 3));

  for (int dy = -1; dy <= 3; ++dy)
  {
    for (int dx = -1; dx <= 4; ++dx)
    {
      const int sx = dp.x + dx;
      const int sy = dp.y + dy;
      if (sx < 0 || sy < 0 || sx >= mw || sy >= mh) continue;
      if (tileWalkCount(sx, sy) < 4) continue;
      const int idx = sy * mw + sx;
      if (bfsDist[static_cast<size_t>(idx)] == -1)
      {
        bfsDist[static_cast<size_t>(idx)] = 0;
        queue.push_back(idx);
      }
    }
  }

  int farFallbackIdx = -1;
  int maxReachedDist = -1;
  for (size_t qi = 0; qi < queue.size(); ++qi)
  {
    const int cur = queue[qi];
    const int cx = cur % mw;
    const int cy = cur / mw;
    const int cd = bfsDist[static_cast<size_t>(cur)];
    if (cd > maxReachedDist)
    {
      maxReachedDist = cd;
      farFallbackIdx = cur;
    }
    for (int d = 0; d < 4; ++d)
    {
      const int nx = cx + kDx[d];
      const int ny = cy + kDy[d];
      if (nx < 0 || ny < 0 || nx >= mw || ny >= mh) continue;
      const int nidx = ny * mw + nx;
      if (bfsDist[static_cast<size_t>(nidx)] != -1) continue;
      if (!canWalkEdge(cx, cy, nx, ny)) continue;
      bfsDist[static_cast<size_t>(nidx)] = cd + 1;
      bfsParent[static_cast<size_t>(nidx)] = cur;
      queue.push_back(nidx);
    }
  }

  if (maxReachedDist < 0)
  {
    if (outBfsDist) outBfsDist->swap(bfsDist);
    return info;
  }

  auto findReachedNear = [&](const BWAPI::TilePosition& tgt, int radiusTiles) -> int
  {
    if (!tgt.isValid()) return -1;
    int bestIdx = -1;
    int bestDist = 0x7fffffff;
    for (int oy = -radiusTiles; oy <= radiusTiles; ++oy)
    {
      for (int ox = -radiusTiles; ox <= radiusTiles; ++ox)
      {
        const int tx = tgt.x + ox;
        const int ty = tgt.y + oy;
        if (tx < 0 || ty < 0 || tx >= mw || ty >= mh) continue;
        const int idx = ty * mw + tx;
        const int d = bfsDist[static_cast<size_t>(idx)];
        if (d >= 0 && d < bestDist)
        {
          bestDist = d;
          bestIdx = idx;
        }
      }
    }
    return bestIdx;
  };

  int frontierIdx = -1;
  const BWAPI::TilePosition mapMid(mw / 2, mh / 2);

  // Priority A: Explicit known enemy base when ground-reachable.
  if (outGoal.isValid() && tileDist(outGoal, mapMid) > 4.0)
  {
    frontierIdx = findReachedNear(outGoal, 10);
    if (frontierIdx >= 0) info.leadsToBattlefield = true;
  }

  // Priority B: Closest ground-reachable enemy-candidate start location (excludes self & allies).
  if (frontierIdx < 0)
  {
    BWAPI::Player self = BWAPI::Broodwar->self();
    const BWAPI::TilePosition selfStart = self ? self->getStartLocation() : BWAPI::TilePositions::None;
    std::vector<BWAPI::TilePosition> allyStarts;
    if (self)
    {
      for (BWAPI::Player p : BWAPI::Broodwar->allies())
      {
        if (!p || p->isObserver() || p->isDefeated()) continue;
        if (p->getStartLocation().isValid()) allyStarts.push_back(p->getStartLocation());
      }
    }

    int bestEnemyDist = 0x7fffffff;
    for (const BWAPI::TilePosition& sl : BWAPI::Broodwar->getStartLocations())
    {
      if (!sl.isValid()) continue;
      if (selfStart.isValid() && tileDist(sl, selfStart) <= 14.0) continue;
      bool isAllyStart = false;
      for (size_t i = 0; i < allyStarts.size(); ++i)
      {
        if (tileDist(sl, allyStarts[i]) <= 14.0) { isAllyStart = true; break; }
      }
      if (isAllyStart) continue;
      const int idx = findReachedNear(sl, 8);
      if (idx >= 0 && bfsDist[static_cast<size_t>(idx)] < bestEnemyDist)
      {
        bestEnemyDist = bfsDist[static_cast<size_t>(idx)];
        frontierIdx = idx;
      }
    }
    if (frontierIdx >= 0) info.leadsToBattlefield = true;
  }

  // Priority C: Ground-reachable walkable map center.
  if (frontierIdx < 0)
  {
    frontierIdx = findReachedNear(mapMid, 14);
    if (frontierIdx >= 0) info.leadsToBattlefield = true;
  }

  // Priority D: Pure island spawn fallback.
  if (frontierIdx < 0) frontierIdx = farFallbackIdx;
  if (frontierIdx < 0)
  {
    if (outBfsDist) outBfsDist->swap(bfsDist);
    return info;
  }

  info.battlefieldDist = bfsDist[static_cast<size_t>(frontierIdx)];

  std::vector<BWAPI::TilePosition> exitPath;
  for (int cur = frontierIdx; cur >= 0; cur = bfsParent[static_cast<size_t>(cur)])
    exitPath.push_back(BWAPI::TilePosition(cur % mw, cur / mw));
  std::reverse(exitPath.begin(), exitPath.end());

  auto rampLipDir = [&](int tx, int ty) -> int
  {
    if ((BWAPI::Broodwar->getGroundHeight(tx, ty) / 2) != info.depotElev) return 0;
    for (int d = 0; d < 4; ++d)
    {
      const int nx = tx + kDx[d];
      const int ny = ty + kDy[d];
      if (nx < 0 || ny < 0 || nx >= mw || ny >= mh) continue;
      if (!canWalkEdge(tx, ty, nx, ny)) continue;
      const int ne = BWAPI::Broodwar->getGroundHeight(nx, ny) / 2;
      if (ne < info.depotElev) return -1;
      if (ne > info.depotElev) return 1;
    }
    return 0;
  };

  auto hasRampDir = [&](int tx, int ty, int dir) -> bool
  {
    if ((BWAPI::Broodwar->getGroundHeight(tx, ty) / 2) != info.depotElev) return false;
    for (int d = 0; d < 4; ++d)
    {
      const int nx = tx + kDx[d];
      const int ny = ty + kDy[d];
      if (nx < 0 || ny < 0 || nx >= mw || ny >= mh) continue;
      if (!canWalkEdge(tx, ty, nx, ny)) continue;
      const int ne = BWAPI::Broodwar->getGroundHeight(nx, ny) / 2;
      if (dir < 0 && ne < info.depotElev) return true;
      if (dir > 0 && ne > info.depotElev) return true;
    }
    return false;
  };

  // Priority 1: Genuine walkable ramp mouth strictly along exitPath (normal OR inverted).
  // Never jump off exitPath onto an unrelated back-door peninsula ramp.
  BWAPI::TilePosition seedLip = BWAPI::TilePositions::None;
  int rampDir = 0;
  int anchorPathIdx = -1;
  for (size_t i = 0; i + 1 < exitPath.size(); ++i)
  {
    const BWAPI::TilePosition& cur = exitPath[i];
    const BWAPI::TilePosition& nxt = exitPath[i + 1];
    const int cd = bfsDist[static_cast<size_t>(cur.y * mw + cur.x)];
    if (cd > 28) break;
    const int ce = BWAPI::Broodwar->getGroundHeight(cur.x, cur.y) / 2;
    const int ne = BWAPI::Broodwar->getGroundHeight(nxt.x, nxt.y) / 2;
    if (ce == info.depotElev && ne != info.depotElev)
    {
      seedLip = cur;
      rampDir = (ne < info.depotElev) ? -1 : 1;
      anchorPathIdx = static_cast<int>(i);
      break;
    }
  }

  if (seedLip.isValid() && rampDir != 0)
  {
    double sumX = 0.0, sumY = 0.0;
    int cnt = 0;
    int minLipDist = 0x7fffffff;
    for (size_t qi = 0; qi < queue.size(); ++qi)
    {
      const int cur = queue[qi];
      const int tx = cur % mw;
      const int ty = cur / mw;
      if (tileDist(BWAPI::TilePosition(tx, ty), seedLip) > 5.0) continue;
      if (!hasRampDir(tx, ty, rampDir)) continue;
      sumX += tx + 0.5;
      sumY += ty + 0.5;
      ++cnt;
      const int cd = bfsDist[static_cast<size_t>(cur)];
      if (cd >= 0 && cd < minLipDist) minLipDist = cd;
    }
    if (cnt > 0)
    {
      info.anchorX = sumX / cnt;
      info.anchorY = sumY / cnt;
      info.anchorDist = minLipDist;
      info.isRamp = true;
      info.isInvertedRamp = (rampDir > 0);
      if (anchorPathIdx >= 0)
      {
        int gi = std::max(0, anchorPathIdx - 3);
        while (gi > 0 && (BWAPI::Broodwar->getGroundHeight(exitPath[gi].x, exitPath[gi].y) / 2) != info.depotElev)
          --gi;
        info.guardTile = exitPath[gi];
      }
      else
      {
        info.guardTile = seedLip;
      }
      info.valid = true;
    }
  }

  // Priority 2: Narrow bridge / choke along exitPath when no ramp exists.
  if (!info.valid)
  {
    int bestCw = 99;
    int bestDistDelta = 999;
    BWAPI::TilePosition bestChoke = BWAPI::TilePositions::None;
    int bestChokeDist = -1;
    int bestChokePathIdx = -1;
    for (size_t i = 0; i < exitPath.size(); ++i)
    {
      const BWAPI::TilePosition& p = exitPath[i];
      const int cd = bfsDist[static_cast<size_t>(p.y * mw + p.x)];
      if (cd < 6 || cd > 26) continue;
      if ((BWAPI::Broodwar->getGroundHeight(p.x, p.y) / 2) != info.depotElev) continue;
      const int cw = chokeWidth(p.x, p.y);
      const int distDelta = std::abs(cd - 12);
      if (cw < bestCw || (cw == bestCw && distDelta < bestDistDelta))
      {
        bestCw = cw;
        bestDistDelta = distDelta;
        bestChoke = p;
        bestChokeDist = cd;
        bestChokePathIdx = static_cast<int>(i);
      }
    }
    if (bestChoke.isValid() && bestCw <= 9)
    {
      info.anchorX = bestChoke.x + 0.5;
      info.anchorY = bestChoke.y + 0.5;
      info.anchorDist = bestChokeDist;
      info.guardTile = exitPath[std::max(0, bestChokePathIdx - 3)];
      info.valid = true;
    }
  }

  // Priority 3: Open terrace exit along exitPath (never projects blindly into a cliff wall).
  if (!info.valid && !exitPath.empty())
  {
    size_t pathIdx = std::min(exitPath.size() - 1, static_cast<size_t>(9));
    while (pathIdx > 0 &&
           (BWAPI::Broodwar->getGroundHeight(exitPath[pathIdx].x, exitPath[pathIdx].y) / 2) != info.depotElev)
    {
      --pathIdx;
    }
    const BWAPI::TilePosition& p = exitPath[pathIdx];
    const int cd = bfsDist[static_cast<size_t>(p.y * mw + p.x)];
    if (cd >= 5)
    {
      info.anchorX = p.x + 0.5;
      info.anchorY = p.y + 0.5;
      info.anchorDist = cd;
      info.guardTile = exitPath[static_cast<size_t>(std::max(0, static_cast<int>(pathIdx) - 2))];
      info.valid = true;
    }
    else
    {
      info.anchorX = exitPath.back().x + 0.5;
      info.anchorY = exitPath.back().y + 0.5;
      info.anchorDist = bfsDist[static_cast<size_t>(exitPath.back().y * mw + exitPath.back().x)];
      info.guardTile = exitPath[exitPath.size() / 2];
      info.valid = true;
    }
  }

  if (outBfsDist) outBfsDist->swap(bfsDist);
  return info;
}

inline BWAPI::Position nearestVisibleEnemyPos(const PlayerState& st, const BWAPI::Position& from)
{
  int bestD = 0x7fffffff;
  BWAPI::Position best = BWAPI::Positions::None;
  for (size_t i = 0; i < st.visibleEnemyPos.size(); ++i)
  {
    const int d = static_cast<int>(st.visibleEnemyPos[i].getDistance(from));
    if (d < bestD)
    {
      bestD = d;
      best = st.visibleEnemyPos[i];
    }
  }
  return best;
}
}  // namespace placement
}  // namespace scai
