#include "ProtossStrategy.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "PlacementUtil.h"
#include "ProtossDefense.h"
#include "ProtossDrop.h"
#include "Runtime.h"

namespace scai
{
using namespace placement;

void ProtossStrategy::reset()
{
  probeWatch_.clear();
  rescueShuttleId_ = -1;
  rescueSince_ = 0;
  pickedUp_ = false;
  merge_ = {};
  flights_.clear();
  arbiters_ = {};
}

int ProtossStrategy::maxConcurrentSupplyProviders(const Runtime& rt) const
{
  if (rt.bb().countDone(BWAPI::UnitTypes::Protoss_Gateway) >= 12) return 4;
  if (rt.bb().countDone(BWAPI::UnitTypes::Protoss_Gateway) >= 8) return 3;
  return (rt.bb().supplyTotal >= 60.0 || rt.bb().countDone(BWAPI::UnitTypes::Protoss_Gateway) >= 4) ? 2 : 1;
}

bool ProtossStrategy::isSpecialTrainType(BWAPI::UnitType type) const
{
  return type == BWAPI::UnitTypes::Protoss_Archon ||
         type == BWAPI::UnitTypes::Protoss_Dark_Archon;
}

bool ProtossStrategy::hasIdleSpecialProducer(const Runtime& rt, BWAPI::UnitType type) const
{
  // Keep the shared train channel available while the pair moves together.
  return isSpecialTrainType(type) && merge_.pick(rt, type).first;
}

bool ProtossStrategy::tryTrainSpecial(Runtime& rt, const Demand& d, int reserveM, int reserveG)
{
  (void)reserveM;
  (void)reserveG;
  return isSpecialTrainType(d.unit) && rt.prereqsMet(d.unit) && merge_.start(rt, d.unit);
}

namespace
{
using namespace BWAPI::UnitTypes;

struct Plot
{
  int left, top, right, bottom;
  BWAPI::UnitType type;
  bool ours;

  Plot(int x, int y, BWAPI::UnitType t, bool own = true)
    : left(x), top(y), right(x + t.tileWidth()), bottom(y + t.tileHeight()), type(t), ours(own) {}

  bool overlaps(const Plot& b, int pad = 0) const
  {
    return rectsOverlap(left - pad, top - pad, right + pad, bottom + pad, b.left, b.top, b.right, b.bottom);
  }
  bool sharesEdge(const Plot& b) const
  {
    return ((left == b.right || right == b.left) && top < b.bottom && b.top < bottom) ||
           ((top == b.bottom || bottom == b.top) && left < b.right && b.left < right);
  }
  bool groundProducer() const { return type == Protoss_Gateway || type == Protoss_Robotics_Facility; }
  bool production() const { return groundProducer() || type == Protoss_Stargate; }
  bool research() const { return type.requiresPsi() && !production() && type != Protoss_Photon_Cannon; }
};

// Include walking builders' reservations. A fifth building starts a new block,
// and a site joining two groups must respect the limit for the combined group.
bool productionFit(const Plot& site, const std::vector<Plot>& buildings, double& score)
{
  const int w = site.type.tileWidth(), h = site.type.tileHeight();
  const Plot* group[4] = { &site };
  int n = 1;
  int x0 = site.left, x1 = x0, y0 = site.top, y1 = y0;
  for (int i = 0; i < n; ++i)
  {
    for (const auto& b : buildings)
    {
      if (!b.ours || b.type != site.type || !group[i]->sharesEdge(b)) continue;
      if (std::find(group, group + n, &b) != group + n) continue;
      if (n == 4 || (b.left - site.left) % w || (b.top - site.top) % h) return false;
      group[n++] = &b;
      x0 = std::min(x0, b.left); x1 = std::max(x1, b.left);
      y0 = std::min(y0, b.top);  y1 = std::max(y1, b.top);
    }
  }
  if (n == 1) return true;
  const bool twoDimensional = x0 != x1 && y0 != y1;
  if (twoDimensional && (x1 - x0 > w || y1 - y0 > h)) return false;
  score -= 18.0 + n * 2.0 + (twoDimensional ? 7.0 : 0.0);
  return true;
}

// Retain a staging area big enough for several units beside a production block.
bool hasOutlet(const Plot& producer, const Plot& site, const std::vector<Plot>& buildings, int mw, int mh)
{
  auto clear = [&](int x, int y)
  {
    auto hits = [&](const Plot& b) {
      return rectsOverlap(x, y, x + 2, y + 2, b.left, b.top, b.right, b.bottom);
    };
    if (hits(site)) return false;
    for (const auto& b : buildings)
      if (hits(b)) return false;
    return isTileFullyWalkable(x, y, mw, mh) && isTileFullyWalkable(x + 1, y, mw, mh) &&
           isTileFullyWalkable(x, y + 1, mw, mh) && isTileFullyWalkable(x + 1, y + 1, mw, mh);
  };
  for (int x = producer.left; x + 2 <= producer.right; ++x)
    if (clear(x, producer.bottom) || clear(x, producer.top - 2)) return true;
  for (int y = producer.top; y + 2 <= producer.bottom; ++y)
    if (clear(producer.right, y) || clear(producer.left - 2, y)) return true;
  return false;
}

// Walk cells represent the top-left of a ground unit, not a point.
// Build the local terrain + reservation map once per placement search. A free
// spawn square in a cliff pocket is dangerous even if another side is open.
class GroundRoutes
{
  enum { Radius = 34 * 4, Side = Radius * 2 + 1 };
  enum Cell : unsigned char { Blocked, Open, Before, After };
  using Grid = std::vector<unsigned char>;
  struct Paths
  {
    int width, exit = -1;
    Grid before;
    explicit Paths(int size) : width(size) {}
  };
  Paths large_{4}, small_{3}; // 32px Dragoon/Reaver and 24px Zealot/Templar clearance.
  Grid after_;
  std::vector<int> queue_;
  int ox_, oy_;

  // The perimeter of this rectangle is the first row of possible spawn
  // positions. Only the interior collides with the building. Round the
  // building's pixel bounds out to walk cells, including its sprite margins.
  struct Ring { int left, top, right, bottom; };
  Ring ring(const Plot& p, int width) const
  {
    const int cx = (p.left + p.right) * 2 - ox_;
    const int cy = (p.top + p.bottom) * 2 - oy_;
    return {cx - (p.type.dimensionLeft() + 7) / 8 - width,
            cy - (p.type.dimensionUp() + 7) / 8 - width,
            cx + (p.type.dimensionRight() + 8) / 8,
            cy + (p.type.dimensionDown() + 8) / 8};
  }

  static void block(Grid& grid, const Ring& r)
  {
    const int left = std::max(0, r.left + 1), right = std::min(int(Side), r.right);
    if (left >= right) return;
    for (int y = std::max(0, r.top + 1); y < std::min(int(Side), r.bottom); ++y)
      std::fill(grid.begin() + y * Side + left, grid.begin() + y * Side + right, Blocked);
  }

  template<class F>
  static void perimeter(const Ring& r, F visit)
  {
    for (int x = r.left; x <= r.right; ++x)
    {
      visit(r.top * Side + x);
      visit(r.bottom * Side + x);
    }
    for (int y = r.top + 1; y < r.bottom; ++y)
    {
      visit(y * Side + r.left);
      visit(y * Side + r.right);
    }
  }

  void flood(Grid& grid, int start, Cell from, Cell to)
  {
    queue_.clear();
    grid[start] = to;
    queue_.push_back(start);
    for (size_t head = 0; head < queue_.size(); ++head)
    {
      const int i = queue_[head];
      for (int next : {i - Side, i + Side, i - 1, i + 1})
      {
        if (grid[next] != from) continue;
        grid[next] = to;
        queue_.push_back(next);
      }
    }
  }

  bool safeSpawns(const Paths& paths, const Plot& producer, bool newBuilding) const
  {
    const Ring r = ring(producer, paths.width);
    if (r.left < 1 || r.top < 1 || r.right >= Side - 1 || r.bottom >= Side - 1) return !newBuilding;
    bool hadExit = false, hasExit = false, trapped = false;
    perimeter(r, [&](int i) {
      hadExit |= paths.before[i] == Before;
      hasExit |= after_[i] == After;
      // Flush neighbours can occupy a former spawn square. A square still
      // available for spawning must not lose its route to open ground.
      if (after_[i] == Before || (newBuilding && after_[i] == Open)) trapped = true;
    });
    return !trapped && (hasExit || (!newBuilding && !hadExit));
  }

  void prepare(Paths& paths, const Grid& clearance, const Plot& depot, const std::vector<Plot>& buildings)
  {
    paths.before = clearance;
    for (auto& cell : paths.before) cell = cell >= paths.width ? Open : Blocked;
    for (const auto& b : buildings) block(paths.before, ring(b, paths.width));

    // Start from the largest connected area touching the Nexus. Its far end
    // stays fixed across candidates, so sealing the base exit also fails.
    after_ = paths.before;
    size_t largest = 0;
    perimeter(ring(depot, paths.width), [&](int i) {
      if (after_[i] != Open) return;
      flood(after_, i, Open, Before);
      if (queue_.size() > largest) { largest = queue_.size(); paths.exit = queue_.back(); }
    });
    if (paths.exit >= 0) flood(paths.before, paths.exit, Open, Before);
  }

  bool preserves(const Paths& paths, const Plot& site, const std::vector<Plot>& buildings)
  {
    const bool allProducers = paths.width == large_.width;
    const bool checkNew = allProducers ? site.groundProducer() : site.type == Protoss_Gateway;
    if (paths.exit < 0) return !checkNew;
    after_ = paths.before;
    block(after_, ring(site, paths.width));
    if (after_[paths.exit] == Blocked) return false;
    flood(after_, paths.exit, Before, After);
    if (checkNew && !safeSpawns(paths, site, true)) return false;
    for (const auto& b : buildings)
      if (b.ours && (allProducers ? b.groundProducer() : b.type == Protoss_Gateway) &&
          !safeSpawns(paths, b, false)) return false;
    return true;
  }

public:
  GroundRoutes(const BWAPI::TilePosition& base, const std::vector<Plot>& buildings,
               BWAPI::UnitType type, int mw, int mh)
    : ox_(base.x * 4 - Radius), oy_(base.y * 4 - Radius)
  {
    const bool gateways = type == Protoss_Gateway || std::any_of(buildings.begin(), buildings.end(),
        [](const Plot& p) { return p.ours && p.type == Protoss_Gateway; });
    if (!gateways && type != Protoss_Robotics_Facility && std::none_of(buildings.begin(), buildings.end(),
        [](const Plot& p) { return p.ours && p.type == Protoss_Robotics_Facility; })) return;

    // Largest fully walkable square at each cell, computed bottom-up. Keep
    // a blocked border so the flood cannot wrap rows or cross the map edge.
    Grid clearance(Side * Side, 0);
    for (int y = Side - 2; y > 0; --y)
    {
      if (oy_ + y < 0 || oy_ + y >= mh * 4) continue;
      for (int x = Side - 2; x > 0; --x)
      {
        if (ox_ + x < 0 || ox_ + x >= mw * 4 || !BWAPI::Broodwar->isWalkable(ox_ + x, oy_ + y)) continue;
        const int i = y * Side + x;
        const int smaller = std::min({clearance[i + 1], clearance[i + Side], clearance[i + Side + 1]});
        clearance[i] = static_cast<unsigned char>(std::min(smaller + 1, large_.width));
      }
    }
    const Plot depot(base.x, base.y, Protoss_Nexus);
    prepare(large_, clearance, depot, buildings);
    if (gateways) prepare(small_, clearance, depot, buildings);
  }

  bool allows(const Plot& site, const std::vector<Plot>& buildings)
  {
    return preserves(large_, site, buildings) && preserves(small_, site, buildings);
  }
};
}  // namespace

// Score compact layouts before falling back to isolated sites. The executor
// tries each completed Nexus, so keep every search and its mining lanes local.
BWAPI::TilePosition ProtossStrategy::findBuildTile(const Runtime& rt, const BWAPI::TilePosition& base, BWAPI::UnitType type)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self || !base.isValid()) return BWAPI::TilePositions::None;
  const int mw = BWAPI::Broodwar->mapWidth(), mh = BWAPI::Broodwar->mapHeight();
  const int w = type.tileWidth(), h = type.tileHeight();
  const int baseLevel = BWAPI::Broodwar->getGroundHeight(base) / 2;
  const auto basePos = baseCenter(base);
  const bool isPylon = type == Protoss_Pylon;
  const bool needsPsi = type.requiresPsi();
  const bool production = Plot(0, 0, type).production();
  const bool research = Plot(0, 0, type).research();
  const protossDefense::Layout defense(rt, base, type);

  std::vector<Plot> buildings;
  std::vector<BWAPI::TilePosition> pylons;
  std::vector<BWAPI::TilePosition> depots;
  auto remember = [&](BWAPI::TilePosition t, BWAPI::UnitType ut, bool ours, bool done)
  {
    if (!t.isValid()) return;
    if (ours && ut.isResourceDepot()) depots.push_back(t);
    if (ours && ut == Protoss_Pylon && (done || isPylon)) pylons.push_back(t);
    if (std::abs(t.x - base.x) <= 38 && std::abs(t.y - base.y) <= 38)
      buildings.emplace_back(t.x, t.y, ut, ours);
  };
  for (auto u : BWAPI::Broodwar->getAllUnits())
  {
    if (!u || !u->exists() || u->isFlying()) continue;
    const auto ut = u->getType();
    if (ut.isBuilding() || ut.isResourceContainer())
      remember(u->getTilePosition(), ut, u->getPlayer() == self, u->isCompleted());
  }
  for (const auto& pb : rt.pendingBuilds_)
    remember(pb.tile, pb.type, true, false);
  if (needsPsi && pylons.empty()) return BWAPI::TilePositions::None;

  struct Lane { double x0, y0, x1, y1; };
  std::vector<Lane> lanes;
  for (const auto& dp : depots)
  {
    for (const auto& m : rt.bb().mineralSpots)
      if (m.tile.isValid() && tileDist(m.tile, dp) <= 14.0)
        lanes.push_back({dp.x + 2.0, dp.y + 1.5, m.tile.x + 1.0, m.tile.y + 0.5});
    for (const auto& b : buildings)
      if ((b.type.isRefinery() || b.type == Resource_Vespene_Geyser) &&
          tileDist({b.left, b.top}, dp) <= 12.0)
        lanes.push_back({dp.x + 2.0, dp.y + 1.5, b.left + 2.0, b.top + 1.0});
  }

  // A first or coverage Pylon needs free ground around it. Other supply
  // Pylons can occupy a leftover 2x2 corner beside a building or cliff.
  const bool spreadPower = isPylon && (rt.bb().supplyLeft > 10 ||
      std::none_of(pylons.begin(), pylons.end(), [&](const BWAPI::TilePosition& p) { return tileDist(p, base) <= 14.0; }));
  struct Candidate { BWAPI::TilePosition tile; double score; };
  std::vector<Candidate> candidates;
  const int radius = needsPsi ? 22 : 18;
  const int side = radius * 2 + 1;
  std::vector<bool> slots(side * side, false);
  auto index = [&](int x, int y) { return (y - base.y + radius) * side + x - base.x + radius; };
  for (int y = base.y - radius; y <= base.y + radius; ++y)
  {
    for (int x = base.x - radius; x <= base.x + radius; ++x)
    {
      if (x < 2 || y < 2 || x + w + 1 >= mw || y + h + 1 >= mh) continue;
      if (needsPsi && !BWAPI::Broodwar->hasPower(x, y, type)) continue;
      if (!BWAPI::Broodwar->isBuildable(x, y, true)) continue;
      const Plot site(x, y, type);
      const double cx = x + w * 0.5, cy = y + h * 0.5;
      double score = tileDist({x, y}, base);
      if (BWAPI::Broodwar->getGroundHeight(x, y) / 2 != baseLevel) score += 12.0;
      bool blocked = false;
      int edges = 0;
      bool techNeighbor = false;
      for (const auto& b : buildings)
      {
        const bool clearLane = b.type.isResourceDepot() || b.type.isResourceContainer() || b.type.isRefinery();
        if (site.overlaps(b, clearLane ? 1 : 0)) { blocked = true; break; }
        if (!b.ours || !site.sharesEdge(b)) continue;
        ++edges;
        if (b.research()) techNeighbor = true;
        if (production && b.type != type) score += 4.0;
      }
      if (blocked) continue;
      for (const auto& lane : lanes)
        if (pointNearSegment(cx, cy, lane.x0, lane.y0, lane.x1, lane.y1, 2.2)) { blocked = true; break; }
      if (blocked) continue;

      if (production && !productionFit(site, buildings, score)) continue;
      if (research || (isPylon && !spreadPower))
      {
        // Prefer full edges and corners to consuming a fresh production plot.
        if (!BWAPI::Broodwar->isBuildable(x - 1, y, false)) ++edges;
        if (!BWAPI::Broodwar->isBuildable(x + w, y, false)) ++edges;
        if (!BWAPI::Broodwar->isBuildable(x, y - 1, false)) ++edges;
        if (!BWAPI::Broodwar->isBuildable(x, y + h, false)) ++edges;
        score -= 4.0 * std::min(edges, 2);
        if (research && techNeighbor) score -= 8.0;
      }
      if (isPylon)
      {
        double nearest = 1e9;
        for (const auto& p : pylons) nearest = std::min(nearest, tileDist({x, y}, p));
        if (nearest < 6.0) score += (6.0 - nearest) * (spreadPower ? 4.0 : 1.2);
        if (spreadPower)
          for (int dy = -4; dy <= 4; dy += 2)
            for (int dx = -4; dx <= 4; dx += 2)
              if (x + dx > 0 && y + dy > 0 && x + dx < mw && y + dy < mh &&
                  BWAPI::Broodwar->isBuildable(x + dx, y + dy, true)) score -= 0.45;
      }
      if (!defense.score(x, y, score)) continue;
      candidates.push_back({{x, y}, score});
      if (production) slots[index(x, y)] = true;
    }
  }

  // Start a new group where the remaining three footprints also fit in power.
  // A partial row/column is still usable on narrow terrain.
  if (production)
  {
    auto available = [&](int x, int y) {
      return std::abs(x - base.x) <= radius && std::abs(y - base.y) <= radius && slots[index(x, y)];
    };
    for (auto& c : candidates)
    {
      const int x = c.tile.x, y = c.tile.y;
      int bonus = 0;
      for (int dx : {-w, w})
        for (int dy : {-h, h})
        {
          const bool across = available(x + dx, y), along = available(x, y + dy);
          if (across || along) bonus = std::max(bonus, 2);
          if (across && along && available(x + dx, y + dy)) bonus = 6;
        }
      c.score -= bonus;
    }
  }
  std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
  if (candidates.empty()) return BWAPI::TilePositions::None;
  GroundRoutes routes(base, buildings, type, mw, mh);
  for (const auto& c : candidates)
  {
    if (!placementReady(rt, c.tile, type, false)) continue;
    if (!BWAPI::Broodwar->hasPath(basePos, tileToCenter(c.tile, w, h))) continue;
    const Plot site(c.tile.x, c.tile.y, type);
    if (site.groundProducer() && !hasOutlet(site, site, buildings, mw, mh)) continue;
    bool closesExit = false;
    for (const auto& b : buildings)
    {
      if (b.ours && b.groundProducer() && site.overlaps(b, 2) && !hasOutlet(b, site, buildings, mw, mh))
      {
        closesExit = true;
        break;
      }
    }
    if (!closesExit && routes.allows(site, buildings)) return c.tile;
  }
  return BWAPI::TilePositions::None;
}

// BWAPI hasPath only checks terrain. Flood the local walk grid using the actual
// collision boxes, since Probes can pass through some gaps between flush buildings.
static bool probeBoxedIn(BWAPI::Unit probe)
{
  constexpr int r = 20, n = 2 * r + 1;
  const auto pos = probe->getPosition();
  const auto type = probe->getType();
  bool blocked[n][n] = {};
  bool nearBuilding = false;
  for (auto b : probe->getUnitsInRadius(7 * 32))
  {
    if (!b || !b->exists() || !b->getType().isBuilding() || b->isFlying()) continue;
    if (b->getPlayer() == probe->getPlayer()) nearBuilding = true;
    for (int y = 0; y < n; ++y)
    {
      const int py = pos.y + (y - r) * 8;
      if (py < b->getTop() - type.dimensionDown() || py > b->getBottom() + type.dimensionUp()) continue;
      for (int x = 0; x < n; ++x)
      {
        const int px = pos.x + (x - r) * 8;
        if (px >= b->getLeft() - type.dimensionRight() && px <= b->getRight() + type.dimensionLeft())
          blocked[y][x] = true;
      }
    }
  }
  if (!nearBuilding) return false;
  const BWAPI::WalkPosition origin(pos);
  std::vector<int> cells{r * n + r};
  blocked[r][r] = true;
  for (size_t i = 0; i < cells.size(); ++i)
  {
    const int c = cells[i];
    if (c % n == 0 || c % n == n - 1 || c / n == 0 || c / n == n - 1) return false;
    for (int next : {c - 1, c + 1, c - n, c + n})
    {
      const int x = next % n, y = next / n;
      if (blocked[y][x]) continue;
      blocked[y][x] = true;
      if (BWAPI::Broodwar->isWalkable(origin.x + x - r, origin.y + y - r)) cells.push_back(next);
    }
  }
  return true;
}

void ProtossStrategy::maintainBase(Runtime& rt)
{
  const int frame = BWAPI::Broodwar->getFrameCount();
  const auto self = BWAPI::Broodwar->self();
  if (!self || frame % 24 != 0) return;

  if (rt.rescueProbeId_ >= 0)
  {
    const auto probe = BWAPI::Broodwar->getUnit(rt.rescueProbeId_);
    const auto shuttle = BWAPI::Broodwar->getUnit(rescueShuttleId_);
    if (probe && probe->exists() && shuttle && shuttle->exists() &&
        probe->getPlayer() == self && shuttle->getPlayer() == self)
    {
      if (probe->getTransport() == shuttle)
      {
        pickedUp_ = true;
        // Prefer a proven working mineral lane, falling back to open ground near a Nexus.
        BWAPI::Position drop = BWAPI::Positions::None;
        for (auto u : self->getUnits())
        {
          if (!u || !u->exists() || u->getType() != BWAPI::UnitTypes::Protoss_Probe ||
              (u->getOrder() != BWAPI::Orders::MiningMinerals && u->getOrder() != BWAPI::Orders::ReturnMinerals)) continue;
          const auto p = u->getPosition();
          if (!drop.isValid() || shuttle->getDistance(p) < shuttle->getDistance(drop)) drop = p;
        }
        if (!drop.isValid())
        {
          for (const auto& depot : rt.bb().ownDepotPos)
            for (int dy = -3; dy <= 3 && !drop.isValid(); ++dy)
              for (int dx = -3; dx <= 3 && !drop.isValid(); ++dx)
              {
                const auto t = BWAPI::TilePosition(depot) + BWAPI::TilePosition(dx, dy);
                if (t.isValid() && BWAPI::Broodwar->isBuildable(t, true)) drop = tileToCenter(t, 1, 1);
              }
        }
        const bool timedOut = frame - rescueSince_ >= 30 * 24;
        if (!timedOut && shuttle->getOrder() == BWAPI::Orders::MoveUnload) return;
        if (!rt.allowAction(ApmPriority::Standard)) return;
        if ((timedOut && shuttle->unload(probe)) || (drop.isValid() && shuttle->unloadAll(drop))) rt.commitAction();
        // A command may fail on occupied ground. Keep the reservation until the Probe is out.
        return;
      }
      else if (!pickedUp_ && frame - rescueSince_ < 15 * 24) return;
    }
    rt.rescueProbeId_ = rescueShuttleId_ = -1;
    return;
  }

  BWAPI::Unit shuttle = nullptr;
  for (auto u : self->getUnits())
    if (u && u->exists() && u->isCompleted() && u->getType() == BWAPI::UnitTypes::Protoss_Shuttle &&
        u->getID() != rt.drops_[0].shuttle && u->getID() != rt.drops_[1].shuttle &&
        u->isIdle() && u->getLoadedUnits().empty()) { shuttle = u; break; }
  if (!shuttle) { probeWatch_.clear(); return; }

  std::map<int, ProbeWatch> previous;
  previous.swap(probeWatch_);
  for (auto u : self->getUnits())
  {
    if (!u || !u->exists() || u->getType() != BWAPI::UnitTypes::Protoss_Probe || !u->isCompleted() ||
        u->isLoaded() || u->isConstructing() || u->isCarryingMinerals() || u->isCarryingGas() ||
        isWorkerReserved(rt, u->getID())) continue;
    const auto order = u->getOrder();
    if (!u->isIdle() && order != BWAPI::Orders::Move && order != BWAPI::Orders::MoveToMinerals) continue;
    const auto pos = u->getPosition();
    const int id = u->getID();
    const auto it = previous.find(id);
    const auto sample = it != previous.end() && pos.getDistance(it->second.position) <= 16
                        ? it->second : ProbeWatch{pos, frame};
    probeWatch_[id] = sample;
    if (frame - sample.since < 5 * 24 || !probeBoxedIn(u)) continue;
    if (rt.allowAction(ApmPriority::Standard) && shuttle->load(u))
    {
      rt.commitAction();
      rt.rescueProbeId_ = id;
      rescueShuttleId_ = shuttle->getID();
      rescueSince_ = frame;
      pickedUp_ = false;
      probeWatch_.clear();
      rt.recordEvent("cmd: Shuttle rescue Probe " + std::to_string(id));
      return;
    }
  }
}

namespace
{
// Follow an actual ground fighter, including when the column bends through
// a bridge. Do not use the army centroid, which may be on the opposite bank.
void followLine(Runtime& rt, BWAPI::Unit caster, int frame)
{
  using namespace BWAPI;
  using namespace BWAPI::UnitTypes;
  const auto& b = rt.bb();
  if (frame % 12 || caster->getOrder() == Orders::CastPsionicStorm ||
      frame - caster->getLastCommandFrame() < 12) return;
  const auto lock = rt.disengageUntil_.find(caster->getID());
  if (lock != rt.disengageUntil_.end() && lock->second > frame) return;
  Unit lead = nullptr;
  double best = 1e9;
  for (auto u : b.combatUnits)
  {
    if (!u || !u->exists() || u->isLoaded() || u->isStasised() ||
        (u->getType() != Protoss_Dragoon && u->getType() != Protoss_Zealot && u->getType() != Protoss_Archon)) continue;
    double score = caster->getDistance(u) - (u->getType() == Protoss_Dragoon ? 5 * 32 : 0);
    if (b.mode == "attack" && !rt.strikeSquadIds_.count(u->getID())) score += 10000;
    if (u->isAttacking() || u->isUnderAttack()) score -= 8 * 32;
    if (score < best) { best = score; lead = u; }
  }
  Position goal = rt.homeGuardPos_.isValid() ? rt.homeGuardPos_ : baseCenter(b.selfBase);
  if (lead)
  {
    const auto anchor = lead->getPosition();
    auto facing = b.enemyBase.isValid() ? baseCenter(b.enemyBase) : anchor + (anchor - goal);
    if (lead->getOrderTargetPosition().isValid() && lead->getOrder() == Orders::AttackMove)
      facing = lead->getOrderTargetPosition();
    double nearest = 14 * 32;
    for (auto p : b.visibleEnemyPos)
      if (p.isValid() && p.getDistance(anchor) < nearest) { nearest = p.getDistance(anchor); facing = p; }
    auto dir = facing - anchor;
    if (dir.getLength() < 1) dir = anchor - goal;
    const double length = std::max(1.0, dir.getLength());
    const int depth = 4 + caster->getID() % 3, side = (caster->getID() % 5 - 2) * 24;
    goal = anchor;
    for (int d = depth; d >= 2; --d)
    {
      const Position p = anchor - Position(int((dir.x * d * 32 - dir.y * side) / length),
                                           int((dir.y * d * 32 + dir.x * side) / length));
      const TilePosition tile(p);
      if (!p.isValid() || !placement::isTileFullyWalkable(tile.x, tile.y, Broodwar->mapWidth(), Broodwar->mapHeight()) ||
          !rt.groundRoute_.direct(anchor, p)) continue;
      bool blocked = false;
      for (auto u : Broodwar->getUnitsOnTile(tile))
        if (u && u->exists() && !u->isFlying() && (u->getType().isBuilding() || u->getType().isResourceContainer()))
          blocked = true;
      if (!blocked) { goal = p; break; }
    }
    if (goal == anchor && caster->getDistance(lead) <= 6 * 32) return;
  }
  if (!goal.isValid() || caster->getDistance(goal) < 48) return;
  const auto old = caster->getOrder() == Orders::Move ? caster->getOrderTargetPosition() : Positions::None;
  if (!rt.groundRoute_.direct(caster->getPosition(), goal))
    goal = rt.groundRoute_.waypoint(caster->getPosition(), goal, {}, old, rt.groundRoute_.stalled(caster, frame));
  if (old.isValid() && old.getDistance(goal) < 48 && caster->isMoving()) return;
  if (rt.allowAction(ApmPriority::Standard) && caster->move(goal)) rt.commitAction();
}
} // namespace

void ProtossStrategy::microSpecialUnits(Runtime& rt)
{
  BWAPI::Player self = BWAPI::Broodwar->self();
  if (!self) return;
  const PlayerState& b = rt.bb();
  const int frame = BWAPI::Broodwar->getFrameCount();
  const int maxInterceptors = self->getUpgradeLevel(BWAPI::UpgradeTypes::Carrier_Capacity) > 0 ? 8 : 4;
  const int maxScarabs = self->getUpgradeLevel(BWAPI::UpgradeTypes::Reaver_Capacity) > 0 ? 10 : 5;
  merge_.tick(rt, frame);
  const bool hasStorm = self->hasResearched(BWAPI::TechTypes::Psionic_Storm);
  // Recycling spent casters costs neither a Gateway nor gas. Do not wait
  // for a third Nexus or for the ground training queue to become empty.
  if (rt.thuban_.active && hasStorm && frame % 12 == 0 &&
      b.countDone(Protoss_High_Templar) >= 2 && b.countAll(Protoss_Archon) < (b.enemyHasZerg ? 4 : 3))
    merge_.start(rt, Protoss_Archon);
  BWAPI::Unitset aircraft;
  std::vector<BWAPI::Position> stormTargets, friends;
  if (hasStorm && frame - rt.stormFrame_ >= 20 && b.countDone(BWAPI::UnitTypes::Protoss_High_Templar))
  {
    for (auto e : BWAPI::Broodwar->enemies())
      if (e && !e->isDefeated())
        for (auto u : e->getUnits())
          if (u && u->exists() && !u->getType().isBuilding() && !u->isUnderStorm() &&
              !u->isStasised() && !u->isInvincible() && u->getPosition().isValid())
            stormTargets.push_back(u->getPosition());
    auto addFriends = [&](BWAPI::Player p) {
      for (auto u : p->getUnits())
        if (u && u->exists() && !u->isLoaded() && !u->getType().isBuilding()) friends.push_back(u->getPosition());
    };
    addFriends(self);
    for (auto ally : BWAPI::Broodwar->allies())
      if (ally && ally != self && !ally->isObserver()) addFriends(ally);
  }

  // 1) Carrier Interceptors, Reaver Scarabs, and High Templar Psionic Storm.
  for (auto& u : self->getUnits())
  {
    if (!u || !u->exists() || !u->isCompleted()) continue;
    const BWAPI::UnitType t = u->getType();

    if ((t == BWAPI::UnitTypes::Protoss_Corsair && b.enemyHasZerg) || t == BWAPI::UnitTypes::Protoss_Observer)
    {
      aircraft.insert(u);
      continue;
    }
    if (t == BWAPI::UnitTypes::Protoss_Carrier)
    {
      const int total = u->getInterceptorCount() + static_cast<int>(u->getTrainingQueue().size());
      if (total < maxInterceptors && self->minerals() >= BWAPI::UnitTypes::Protoss_Interceptor.mineralPrice() &&
          rt.allowAction(ApmPriority::Critical) && u->train(BWAPI::UnitTypes::Protoss_Interceptor))
        rt.commitAction();
      continue;
    }
    if (t == BWAPI::UnitTypes::Protoss_Reaver)
    {
      const int total = u->getScarabCount() + static_cast<int>(u->getTrainingQueue().size());
      if (total < maxScarabs && self->minerals() >= BWAPI::UnitTypes::Protoss_Scarab.mineralPrice() &&
          rt.allowAction(ApmPriority::Critical) && u->train(BWAPI::UnitTypes::Protoss_Scarab))
        rt.commitAction();
      continue;
    }
    if (t != Protoss_High_Templar || merge_.busy(u) || u->isLoaded() || u->isStasised() ||
        u->isMaelstrommed() || u->getOrder() == BWAPI::Orders::CastPsionicStorm) continue;
    if (stormTargets.size() >= 3 && u->getEnergy() >= 75 && frame - rt.stormFrame_ >= 20)
    {
      // Step forward only for a screened cast. A few friendly melee units
      // should not veto a large clump, but still reject a mixed brawl.
      BWAPI::Position bestPos = BWAPI::Positions::None;
      int bestHits = 0, bestScore = 4;
      for (auto ep : stormTargets)
      {
        const bool step = ep.getDistance(u->getPosition()) > 9 * 32;
        if (ep.getDistance(u->getPosition()) > 12 * 32 ||
            (frame - rt.stormFrame_ < 72 && ep.getDistance(rt.stormPos_) < 3 * 32)) continue;
        int hits = 0, collateral = 0;
        for (auto other : stormTargets) if (other.getDistance(ep) <= 48) ++hits;
        if (hits < 3 || 2 * hits <= bestScore) continue;
        for (auto ally : friends) if (ally.getDistance(ep) <= 56) ++collateral;
        if (collateral * 3 > hits) continue;
        if (step && (u->isUnderAttack() || rt.strikePhase_ == StrikePhase::Retreat ||
            !rt.groundRoute_.direct(u->getPosition(), ep) ||
            std::none_of(b.combatUnits.begin(), b.combatUnits.end(), [&](BWAPI::Unit f) {
              return f && f->exists() && !f->isFlying() && !f->isLoaded() &&
                     f->getType().groundWeapon() != BWAPI::WeaponTypes::None && f->getDistance(ep) < 6 * 32;
            }))) continue;
        const int score = 2 * hits - 3 * collateral - (step ? 1 : 0);
        if (score > bestScore) { bestScore = score; bestHits = hits; bestPos = ep; }
      }
      if (bestPos.isValid() && rt.allowAction(ApmPriority::Critical) &&
          u->useTech(BWAPI::TechTypes::Psionic_Storm, bestPos))
      {
        rt.commitAction();
        rt.stormFrame_ = frame;
        rt.stormPos_ = bestPos;
        rt.disengageUntil_[u->getID()] = frame + 20;
        rt.recordEvent("cmd: Psionic_Storm at (" + std::to_string(bestPos.x / 32) + "," +
                       std::to_string(bestPos.y / 32) + ") hits=" + std::to_string(bestHits));
        continue;
      }
    }
    if (rt.thuban_.active) followLine(rt, u, frame);
  }

  microAir(rt, aircraft, frame);
  protossDrop::tick(rt, rescueShuttleId_);
  protossArbiter::micro(rt, arbiters_, frame);
}

namespace
{
struct AirThreat
{
  BWAPI::Position pos;
  int reach;
  bool avoid;     // Ground AA or Scourge. Do not chase targets through this zone.
  bool detector;
  BWAPI::Unit unit;
};

BWAPI::Position closestDepot(const PlayerState& b, BWAPI::Position pos)
{
  auto result = BWAPI::Positions::None;
  for (const auto& depot : b.ownDepotPos)
    if (!result.isValid() || pos.getDistance(depot) < pos.getDistance(result)) result = depot;
  return !result.isValid() && b.selfBase.isValid() ? baseCenter(b.selfBase) : result;
}

// Score the flight out as well as the destination. A straight retreat towards
// the Nexus can cross a second anti-air group or run into the edge of the map.
BWAPI::Position breakAway(BWAPI::Position pos, BWAPI::Position home, const std::vector<AirThreat>& threats)
{
  BWAPI::Position best = BWAPI::Positions::None;
  double bestScore = -1e18;
  for (int i = 0; i < 12; ++i)
  {
    const double angle = i * 3.14159265 / 6;
    BWAPI::Position p = pos + BWAPI::Position(int(224 * std::cos(angle)), int(224 * std::sin(angle)));
    p.makeValid();
    if (p.getDistance(pos) < 96) continue;
    double score = home.isValid() ? -0.22 * p.getDistance(home) : 0.0;
    for (const auto& t : threats)
    {
      score -= std::max(0.0, t.reach + 160.0 - p.getDistance(t.pos));
      score -= std::max(0.0, t.reach + 64.0 - ((p + pos) / 2).getDistance(t.pos));
    }
    if (score > bestScore) { bestScore = score; best = p; }
  }
  return best;
}

void flyTo(Runtime& rt, BWAPI::Unit unit, BWAPI::Position goal, ApmPriority priority)
{
  if (!goal.isValid()) return;
  const auto dest = unit->getOrderTargetPosition();
  if (unit->getOrder() == BWAPI::Orders::Move && dest.isValid() && dest.getDistance(goal) < 3 * 32) return;
  if (unit->isIdle() && unit->getDistance(goal) < 3 * 32) return;
  if (rt.allowAction(priority) && unit->move(goal)) rt.commitAction();
}
}  // namespace

void ProtossStrategy::microAir(Runtime& rt, const BWAPI::Unitset& aircraft, int frame)
{
  using namespace BWAPI::UnitTypes;
  if (aircraft.empty()) { flights_.clear(); return; }
  const PlayerState& b = rt.bb();
  const auto escort = b.armyCenterValid ? b.armyCenter : closestDepot(b, BWAPI::Positions::Origin);
  std::vector<AirThreat> threats;
  std::vector<BWAPI::Unit> targets, observers, corsairs;
  std::vector<BWAPI::Position> hidden;
  for (auto enemy : BWAPI::Broodwar->enemies())
  {
    if (!enemy || enemy->isDefeated()) continue;
    for (auto u : enemy->getUnits())
    {
      if (!u || !u->exists() || !u->getPosition().isValid() || u->isStasised()) continue;
      const auto type = u->getType();
      const auto pos = u->getPosition();
      if (u->isCloaked() || u->isBurrowed())
      {
        const auto depot = closestDepot(b, pos);
        if ((escort.isValid() && escort.getDistance(pos) <= 18 * 32) ||
            (depot.isValid() && depot.getDistance(pos) <= 20 * 32)) hidden.push_back(pos);
      }
      if (u->isFlying() && !type.isBuilding() && !u->isInvincible() && (!u->isCloaked() || u->isDetected()))
        targets.push_back(u);
      if (!u->isCompleted()) continue;
      const auto weapon = type.airWeapon();
      int range = weapon == BWAPI::WeaponTypes::None ? 0 : enemy->weaponMaxRange(weapon);
      if (type == Terran_Bunker) range = 6 * 32;
      if (type == Protoss_Carrier) range = 8 * 32;
      if (type == Zerg_Scourge) range = 3 * 32;
      if (range > 0)
        threats.push_back({pos, range + type.width() / 2 + 32, !u->isFlying() || type == Zerg_Scourge, type.isDetector(), u});
    }
  }

  // Keep a home wing within interception distance while the rest can hunt.
  // Assign the closest ships first so patrol duty doesn't churn every frame.
  std::map<int, BWAPI::Position> patrol;
  for (auto u : aircraft) if (u->getType() == Protoss_Corsair) corsairs.push_back(u);
  const int guards = b.recentMutalisks ? (int(corsairs.size()) + 1) / 2 : int(corsairs.size()) / 4;
  for (int i = 0; i < guards && !b.ownDepotPos.empty(); ++i)
  {
    const auto home = b.ownDepotPos[i % b.ownDepotPos.size()];
    const auto it = std::min_element(corsairs.begin(), corsairs.end(), [&](BWAPI::Unit a, BWAPI::Unit c) {
      return a->getDistance(home) < c->getDistance(home);
    });
    patrol[(*it)->getID()] = home;
    corsairs.erase(it);
  }
  std::map<BWAPI::Unit, BWAPI::Unitset> interceptors;
  for (auto u : aircraft)
  {
    const bool observer = u->getType() == Protoss_Observer;
    const auto pos = u->getPosition();
    auto& flight = flights_[u->getID()];
    flight.seen = frame;
    const int health = u->getHitPoints() + u->getShields();
    const bool attacked = u->isUnderAttack() || health < flight.health;
    flight.health = health;
    const bool fragile = observer || u->getShields() < 20;
    bool hit = u->isUnderStorm() || (attacked && fragile);
    bool canFightBack = false;
    for (const auto& t : threats)
    {
      const double d = pos.getDistance(t.pos);
      if (observer) { if (t.detector && d <= t.reach) hit = true; continue; }
      const bool scourge = t.unit->getType() == Zerg_Scourge;
      if (t.unit->isFlying() && d <= 8 * 32) canFightBack = true;
      if (scourge)
      {
        if (d <= 3 * 32 && u->getAirWeaponCooldown() > 0) hit = true;
      }
      else if ((t.avoid || fragile) && d <= t.reach) hit = true;
    }
    if (attacked && !canFightBack) hit = true;

    // Per-ship evasion every four frames. Keep healthy wingmen on their target.
    if (hit) flight.evadeUntil = frame + (fragile ? 48 : 16);
    if (hit || flight.evadePending)
    {
      flight.evadePending = frame < flight.evadeUntil;
      if (frame - flight.lastTurn >= 12)
      {
        const auto escape = breakAway(pos, closestDepot(b, pos), threats);
        if (flight.evadePending && escape.isValid() && rt.allowAction(ApmPriority::Critical) && u->move(escape))
        {
          rt.commitAction();
          flight.lastTurn = frame;
          flight.evadePending = false;
        }
      }
      continue;
    }
    if (frame < flight.evadeUntil) continue;
    if (observer) { observers.push_back(u); continue; }
    if (u->isStartingAttack() || u->isAttackFrame()) continue;

    auto crossesAA = [&](BWAPI::Position goal, BWAPI::Unit except = nullptr) {
      for (const auto& t : threats)
      {
        // A pair of approaching Scourge must not shield each other from interception.
        if (except && except->getType() == Zerg_Scourge && t.unit->getType() == Zerg_Scourge) continue;
        if (t.avoid && (goal.getDistance(t.pos) <= t.reach ||
            pointNearSegment(t.pos.x, t.pos.y, pos.x, pos.y, goal.x, goal.y, t.reach))) return true;
      }
      return false;
    };
    const auto post = patrol.find(u->getID());
    BWAPI::Unit intercept = nullptr;
    double best = 1e18;
    BWAPI::Position raidBase = BWAPI::Positions::None;
    for (auto target : targets)
    {
      const auto tp = target->getPosition();
      const auto depot = closestDepot(b, tp);
      const auto tt = target->getType();
      const bool raid = tt != Zerg_Overlord && tt != Protoss_Observer &&
                        depot.isValid() && depot.getDistance(tp) <= 26 * 32;
      if (raid) raidBase = depot;
      const double d = pos.getDistance(tp);
      const bool inRange = u->isInWeaponRange(target);
      const bool priority = tt == Zerg_Scourge || tt == Zerg_Guardian || tt == Zerg_Mutalisk;
      if (!raid && !inRange && post != patrol.end() && tp.getDistance(post->second) > 12 * 32) continue;
      if (!raid && !priority && tt != Zerg_Overlord && d > 10 * 32 &&
          (!escort.isValid() || tp.getDistance(escort) > 12 * 32)) continue;
      if (!inRange && crossesAA(tp, target)) continue;
      const bool transport = tt == Terran_Dropship || tt == Protoss_Shuttle;
      double score = d - (target == u->getOrderTarget() ? 4 * 32 : 0);
      if (raid) score += depot.getDistance(tp) - 30000 - (transport ? 256 : 0);
      if (priority) score -= 15000;
      if (tt == Zerg_Scourge && inRange) score -= 50000;
      if (tt == Zerg_Overlord || tt == Protoss_Observer) score += 12000;
      if (score < best) { best = score; intercept = target; }
    }
    if (raidBase.isValid() && intercept && intercept->getType() == Zerg_Overlord) intercept = nullptr;
    if (intercept)
    {
      if (u->getOrderTarget() != intercept) interceptors[intercept].insert(u);
    }
    else if (raidBase.isValid()) flyTo(rt, u, raidBase, ApmPriority::Critical);
    else if (frame % 12) continue;
    else if (post != patrol.end()) flyTo(rt, u, post->second, ApmPriority::Standard);
    else
    {
      const auto home = closestDepot(b, pos);
      // Sweep the edges of the enemy's approach for exposed Overlords.
      auto hunt = BWAPI::Positions::None;
      if (b.enemyBase.isValid() && home.isValid() && corsairs.size() >= 2)
      {
        const auto enemy = baseCenter(b.enemyBase);
        const double bearing = std::atan2(double(home.y - enemy.y), double(home.x - enemy.x));
        const double angle = bearing + ((frame / (24 * 12)) % 2 ? 0.95 : -0.95);
        hunt = enemy + BWAPI::Position(int(16 * 32 * std::cos(angle)), int(16 * 32 * std::sin(angle)));
        hunt.makeValid();
      }
      if (hunt.isValid() && !crossesAA(hunt)) flyTo(rt, u, hunt, ApmPriority::Micro);
      else if (escort.isValid() && !crossesAA(escort)) flyTo(rt, u, escort, ApmPriority::Micro);
      else if (home.isValid() && !crossesAA(home)) flyTo(rt, u, home, ApmPriority::Micro);
      else if ((u->isMoving() || u->getOrder() == BWAPI::Orders::AttackUnit) &&
               rt.allowAction(ApmPriority::Micro) && u->stop()) rt.commitAction();
    }
  }
  for (auto& order : interceptors)
  {
    const auto type = order.first->getType();
    const bool hunt = type == Zerg_Overlord || type == Protoss_Observer;
    if (rt.allowAction(hunt ? ApmPriority::Micro : ApmPriority::Critical) &&
        order.second.attack(order.first)) rt.commitAction();
  }
  if (frame % 24) return;
  for (auto it = flights_.begin(); it != flights_.end(); )
    if (it->second.seen != frame) it = flights_.erase(it); else ++it;
  if (observers.empty()) return;

  // Allocate one nearest detector per sector. Keep coverage even after a
  // cloaked contact becomes detected; send spare Observers to the flanks.
  std::vector<BWAPI::Position> covered;
  auto post = [&](BWAPI::Position goal, bool urgent) {
    if (observers.empty() || !goal.isValid()) return;
    for (auto p : covered)
      if (p.getDistance(goal) < (urgent ? 8 : 13) * 32) return;
    for (const auto& t : threats)
      if (t.detector && goal.getDistance(t.pos) <= t.reach) return;
    const auto next = std::min_element(observers.begin(), observers.end(), [&](BWAPI::Unit a, BWAPI::Unit c) {
      return a->getDistance(goal) < c->getDistance(goal);
    });
    flyTo(rt, *next, goal, ApmPriority::Standard);
    covered.push_back(goal);
    observers.erase(next);
  };
  for (const auto& p : hidden)
  {
    post(p, true);
    if (!covered.empty()) break;
  }
  post(escort, false);
  for (const auto& p : hidden) post(p, true);
  if (observers.empty()) return;

  const auto enemy = b.enemyBase.isValid() ? baseCenter(b.enemyBase) :
      BWAPI::Position(BWAPI::Broodwar->mapWidth() * 16, BWAPI::Broodwar->mapHeight() * 16);
  const auto anchor = closestDepot(b, enemy);
  if (!anchor.isValid()) return;
  const double bearing = std::atan2(double(enemy.y - anchor.y), double(enemy.x - anchor.x));
  // Sweep both approach lanes in depth instead of swapping sides every cycle.
  const int radius = ((frame / (20 * 24)) % 2 ? 24 : 18) * 32;
  for (double offset : {0.65, -0.65, 0.0, 1.4, -1.4, 2.2, -2.2, 3.14})
  {
    auto p = anchor + BWAPI::Position(int(radius * std::cos(bearing + offset)), int(radius * std::sin(bearing + offset)));
    p.makeValid();
    if (p.getDistance(anchor) >= 12 * 32) post(p, false);
    if (observers.empty()) break;
  }
}
}  // namespace scai
