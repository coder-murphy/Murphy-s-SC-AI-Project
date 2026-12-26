#pragma once

#include <BWAPI.h>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <vector>

namespace scai
{
// Terrain only. BW still handles moving units, buildings and the final approach.
// Each node is the centre of a 32px footprint on a 16px grid. A bridge need
// not line up with build tiles, and a single walk cell isn't a Dragoon lane.
class GroundRoute
{
  using Position = BWAPI::Position;
  int width_ = 0, height_ = 0;
  std::vector<unsigned char> open_;
  struct Field
  {
    int goal = -1, used = -1;
    std::vector<int> distance;
  };
  Field fields_[3];  // Front, home and reinforcement destinations.
  int tick_ = 0;
  struct Progress { Position pos; int since = -1, seen = -1; };
  std::map<int, Progress> progress_;
  int nextCleanup_ = 0;

  void init()
  {
    if (!open_.empty()) return;
    width_ = BWAPI::Broodwar->mapWidth() * 2;
    height_ = BWAPI::Broodwar->mapHeight() * 2;
    open_.resize(width_ * height_);
    std::vector<unsigned char> clear(open_.size());
    for (int y = 0; y < height_; ++y)
      for (int x = 0; x < width_; ++x)
      {
        const int i = y * width_ + x;
        clear[i] = BWAPI::Broodwar->isWalkable(2*x, 2*y) &&
                   BWAPI::Broodwar->isWalkable(2*x+1, 2*y) &&
                   BWAPI::Broodwar->isWalkable(2*x, 2*y+1) &&
                   BWAPI::Broodwar->isWalkable(2*x+1, 2*y+1);
        if (x && y) open_[i] = clear[i] && clear[i-1] && clear[i-width_] && clear[i-width_-1];
      }
  }

  Position point(int i) const { return Position((i % width_) * 16, (i / width_) * 16); }

  int node(Position p) const
  {
    if (!p.isValid()) return -1;
    const int x = (p.x + 8) / 16, y = (p.y + 8) / 16;
    if (x < width_ && y < height_ && open_[y*width_+x]) return y*width_+x;
    int best = -1, cost = 65 * 65;
    for (int j = std::max(1, y-4); j <= std::min(height_-1, y+4); ++j)
      for (int k = std::max(1, x-4); k <= std::min(width_-1, x+4); ++k)
      {
        const int i = j * width_ + k;
        if (!open_[i]) continue;
        const int dx = k*16 - p.x, dy = j*16 - p.y;
        const int d = dx*dx + dy*dy;
        if (d < cost) { best = i; cost = d; }
      }
    return best;
  }

  // Check the segment itself, including both sides of diagonal corners.
  bool straight(int a, int b) const
  {
    if (a < 0 || b < 0) return false;
    int x = a % width_, y = a / width_;
    const int bx = b % width_, by = b / width_;
    const int dx = std::abs(bx-x), dy = std::abs(by-y);
    const int sx = x < bx ? 1 : -1, sy = y < by ? 1 : -1;
    int err = dx - dy;
    while (x != bx || y != by)
    {
      const int twice = err * 2, prev = y * width_ + x;
      if (twice > -dy) { if (!open_[prev+sx]) return false; x += sx; err -= dy; }
      if (twice < dx) { if (!open_[prev+sy*width_]) return false; y += sy; err += dx; }
      if (!open_[y*width_+x]) return false;
    }
    return true;
  }

  // Reverse flood from the actual objective, shared by every squad member.
  const std::vector<int>& distances(int goal)
  {
    Field* slot = &fields_[0];
    for (auto& f : fields_)
    {
      if (f.goal == goal) { f.used = ++tick_; return f.distance; }
      if (f.used < slot->used) slot = &f;
    }
    slot->goal = goal;
    slot->used = ++tick_;
    auto& d = slot->distance;
    d.assign(open_.size(), -1);
    std::vector<int> queue;
    queue.reserve(d.size());
    queue.push_back(goal);
    d[goal] = 0;
    for (size_t head = 0; head < queue.size(); ++head)
    {
      const int i = queue[head];
      for (int n : {i-1, i+1, i-width_, i+width_})
      {
        if (n < 0 || n >= static_cast<int>(d.size()) || !open_[n] || d[n] >= 0) continue;
        d[n] = d[i] + 1;
        queue.push_back(n);
      }
    }
    return d;
  }

public:
  bool stalled(BWAPI::Unit unit, int frame)
  {
    if (frame >= nextCleanup_)
    {
      for (auto it = progress_.begin(); it != progress_.end(); )
        if (frame - it->second.seen > 24) it = progress_.erase(it); else ++it;
      nextCleanup_ = frame + 240;
    }
    auto& progress = progress_[unit->getID()];
    const auto pos = unit->getPosition();
    if (progress.since < 0 || frame - progress.seen > 24 || progress.pos.getDistance(pos) >= 24)
      progress = {pos, frame, frame};
    progress.seen = frame;
    if (frame - progress.since < 48) return false;
    progress.since = frame;
    return true;
  }

  bool direct(Position from, Position to)
  {
    init();
    return straight(node(from), node(to));
  }

  // Reuse a nearby squad's turn only if this unit can reach it directly
  // and it advances along the route. Reinforcements can be on the other bank.
  Position waypoint(Position from, Position to, const std::vector<Position>& turns, Position previous, bool shortStep)
  {
    init();
    const int start = node(from), goal = node(to);
    if (start < 0 || goal < 0 || straight(start, goal)) return to;
    const auto& d = distances(goal);
    if (d[start] < 0) return to;  // Leave narrower paths to the game's pathfinder.
    if (!shortStep)
    {
      auto advances = [&](Position p)
      {
        if (!p.isValid() || p.getDistance(from) > 18*32) return false;
        const int turn = node(p);
        return turn >= 0 && point(turn) == p && d[turn] >= 0 && d[turn]+8 <= d[start] && straight(start, turn);
      };
      if (advances(previous)) return previous;
      for (Position p : turns) if (advances(p)) return p;
    }
    int i = start;
    const int limit = shortStep ? 8 : 32;
    for (int step = 0; step < limit && i != goal; ++step)
    {
      int next = -1, score = 0;
      for (int n : {i-1, i+1, i-width_, i+width_})
      {
        if (n < 0 || n >= static_cast<int>(d.size()) || d[n] != d[i]-1) continue;
        const Position v = point(n) - point(goal);
        const int cost = v.x*v.x + v.y*v.y;
        if (next < 0 || cost < score) { next = n; score = cost; }
      }
      if (next < 0 || !straight(start, next)) break;
      i = next;
    }
    return i == start ? to : point(i);
  }
};
} // namespace scai
