#pragma once

#include <BWAPI.h>
#include <algorithm>
#include <array>
#include <functional>
#include <queue>
#include <vector>

namespace scai
{
// Local worker travel to an expansion. Flood from the usable edges of
// each resource once, then look up the closest edge of each candidate
// Nexus. Mobile units do not change the long-term value of a mining lane.
class NexusMining
{
  using Tile = BWAPI::TilePosition;
  enum { Side = 37, Cells = Side * Side, Limit = 90 };
  struct Lane
  {
    Tile tile;
    bool gas;
    std::array<unsigned char, Cells> cost;
  };
  int ox_, oy_;
  std::array<bool, Cells> open_{};
  std::vector<Lane> lanes_;

  int index(int x, int y) const { return (y - oy_) * Side + x - ox_; }
  bool inside(int x, int y) const
  {
    return x > ox_ && x < ox_ + Side - 1 && y > oy_ && y < oy_ + Side - 1;
  }

  void block(Tile tile, int w, int h)
  {
    for (int y = tile.y; y < tile.y + h; ++y)
      for (int x = tile.x; x < tile.x + w; ++x)
        if (inside(x, y)) open_[index(x, y)] = false;
  }

  void trace(Tile tile, bool gas)
  {
    const int w = gas ? 4 : 2, h = gas ? 2 : 1;
    lanes_.emplace_back();
    auto& lane = lanes_.back();
    lane.tile = tile;
    lane.gas = gas;
    lane.cost.fill(255);
    using Step = std::pair<int, int>;
    std::priority_queue<Step, std::vector<Step>, std::greater<Step>> pending;
    auto seed = [&](int x, int y) {
      if (!inside(x, y)) return;
      const int i = index(x, y);
      if (open_[i]) { lane.cost[i] = 0; pending.emplace(0, i); }
    };
    for (int x = tile.x; x < tile.x + w; ++x) { seed(x, tile.y - 1); seed(x, tile.y + h); }
    for (int y = tile.y; y < tile.y + h; ++y) { seed(tile.x - 1, y); seed(tile.x + w, y); }

    // Closed border keeps all eight neighbour lookups in bounds.
    while (!pending.empty())
    {
      const auto step = pending.top();
      pending.pop();
      const int i = step.second;
      if (lane.cost[i] != step.first) continue;
      for (int dy = -1; dy <= 1; ++dy)
        for (int dx = -1; dx <= 1; ++dx)
        {
          const int j = i + dx + dy * Side;
          if (!open_[j] || j == i) continue;
          if (dx && dy && (!open_[i + dx] || !open_[i + dy * Side])) continue;
          const int cost = step.first + (dx && dy ? 14 : 10);
          if (cost > Limit || cost >= lane.cost[j]) continue;
          lane.cost[j] = static_cast<unsigned char>(cost);
          pending.emplace(cost, j);
        }
    }
  }

public:
  NexusMining(int cx, int cy, int level, const std::vector<Tile>& minerals, const std::vector<Tile>& gas)
    : ox_(cx - Side / 2), oy_(cy - Side / 2)
  {
    auto game = BWAPI::BroodwarPtr;
    for (int y = oy_ + 1; y < oy_ + Side - 1; ++y)
      for (int x = ox_ + 1; x < ox_ + Side - 1; ++x)
      {
        if (x < 0 || x >= game->mapWidth() || y < 0 || y >= game->mapHeight() ||
            game->getGroundHeight(x, y) / 2 != level) continue;
        open_[index(x, y)] = game->isWalkable(x*4+1, y*4+1) && game->isWalkable(x*4+2, y*4+1) &&
                             game->isWalkable(x*4+1, y*4+2) && game->isWalkable(x*4+2, y*4+2);
      }
    for (auto u : game->getAllUnits())
      if (u && u->exists() && !u->isFlying() && u->getType().isBuilding())
        block(u->getTilePosition(), u->getType().tileWidth(), u->getType().tileHeight());
    for (auto t : minerals) block(t, 2, 1);
    for (auto t : gas) block(t, 4, 2);
    lanes_.reserve(minerals.size() + gas.size());
    for (auto t : minerals) trace(t, false);
    for (auto t : gas) trace(t, true);
  }

  double score(Tile depot, int& minerals, int& gas) const
  {
    minerals = gas = 0;
    if (!inside(depot.x, depot.y) || !inside(depot.x + 3, depot.y + 2)) return -1e9;
    int total = 0, longest = 0;
    for (const auto& lane : lanes_)
    {
      // Keep the depot's three-tile resource clearance even in the fog.
      const int w = lane.gas ? 4 : 2, h = lane.gas ? 2 : 1;
      if (lane.tile.x < depot.x + 4 + 3 && depot.x < lane.tile.x + w + 3 &&
          lane.tile.y < depot.y + 3 + 3 && depot.y < lane.tile.y + h + 3)
      {
        minerals = gas = 0;
        return -1e9;
      }
      int trip = 255;
      for (int y = depot.y; y < depot.y + 3; ++y)
        for (int x = depot.x; x < depot.x + 4; ++x)
          trip = std::min(trip, int(lane.cost[index(x, y)]));
      if (trip > Limit) continue;
      if (lane.gas) ++gas;
      else { ++minerals; longest = std::max(longest, trip); }
      // A gas route carries three Probes. Also penalise the longest mineral
      // trip so the depot does not drift to one end of a crescent.
      total += trip * (lane.gas ? 3 : 1);
    }
    return 25.0 * minerals + 45.0 * gas - (total + longest) / 10.0;
  }
};
} // namespace scai
