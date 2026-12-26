#pragma once
// Include after grid_entities.hpp and the host's GridMob/GridMobKind
// definitions. Bounded projection navigation, not the full vanilla
// GoalSelector/WalkNodeEvaluator.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <queue>
#include <unordered_map>
#include <vector>

namespace tuff {
struct ProjectionNavigation {
private:
  static constexpr int maxNodes = 4096;
  static Aabb box(const GridEntity &e, double x, double y, double z) {
    const double r = e.width * .5;
    return {x - r + 1e-7,        y + 1e-7,    z - r + 1e-7, x + r - 1e-7,
            y + e.height - 1e-7, z + r - 1e-7};
  }
  template <class W> static bool clear(W &w, const GridEntity &e, Pos p) {
    return w.isLoaded(p) &&
           w.isLoaded(p.offset(0, static_cast<int>(std::ceil(e.height)), 0)) &&
           w.noCollision(box(e, p.x + .5, p.y, p.z + .5));
  }
  template <class W> static bool stand(W &w, const GridEntity &e, Pos p) {
    if (!clear(w, e, p) || !w.isLoaded(p.offset(0, -1, 0)))
      return false;
    // An egg's top is below the integer node; gravity settles the real body.
    if (w.getBlock(p.offset(0, -1, 0)).is(Blocks::TURTLE_EGG))
      return true;
    const double r = std::min(e.width * .45, .45);
    return !w.noCollision(Aabb{p.x + .5 - r, p.y - .08, p.z + .5 - r,
                               p.x + .5 + r, static_cast<double>(p.y),
                               p.z + .5 + r});
  }
  template <class W> static bool edge(W &w, const GridEntity &e, Pos a, Pos b) {
    if (!stand(w, e, b))
      return false;
    const double y = std::max(a.y, b.y);
    if (b.y > a.y && !clear(w, e, {a.x, b.y, a.z}))
      return false;
    auto swept = box(e, a.x + .5, y, a.z + .5);
    const auto end = box(e, b.x + .5, y, b.z + .5);
    swept.minX = std::min(swept.minX, end.minX);
    swept.minZ = std::min(swept.minZ, end.minZ);
    swept.maxX = std::max(swept.maxX, end.maxX);
    swept.maxZ = std::max(swept.maxZ, end.maxZ);
    if (!w.noCollision(swept))
      return false;
    // Also check the whole destination descent column, not just its feet.
    if (b.y < a.y) {
      auto column = box(e, b.x + .5, b.y, b.z + .5);
      column.maxY = y + e.height - 1e-7;
      if (!w.noCollision(column))
        return false;
    }
    return true;
  }
  static int heuristic(Pos a, Pos b) {
    return (std::abs(a.x - b.x) + std::abs(a.z - b.z)) * 10 +
           std::abs(a.y - b.y) * 4;
  }
  template <class W> static bool search(W &w, GridEntity &e, Pos dest) {
    auto &m = *e.mob;
    m.path.clear();
    m.delayed = false;
    const Pos start = e.blockPosition();
    if (std::abs(dest.x - start.x) > 48 || std::abs(dest.z - start.z) > 48 ||
        std::abs(dest.y - start.y) > 8 || !stand(w, e, dest))
      return false;
    struct Node {
      Pos p;
      int cost, parent;
    };
    struct Open {
      int score, index, cost;
      bool operator<(const Open &b) const {
        return score != b.score ? score > b.score : index > b.index;
      }
    };
    std::vector<Node> nodes;
    nodes.reserve(maxNodes);
    std::unordered_map<Pos, int, PosHash> index;
    std::priority_queue<Open> open;
    nodes.push_back({start, 0, -1});
    index.emplace(start, 0);
    open.push({heuristic(start, dest), 0, 0});
    int expanded = 0;
    while (!open.empty() && expanded++ < maxNodes) {
      const auto top = open.top();
      open.pop();
      const auto current = nodes[top.index];
      if (top.cost != current.cost)
        continue;
      if (current.p == dest) {
        for (int i = top.index; nodes[i].parent != -1; i = nodes[i].parent)
          m.path.push_back(nodes[i].p);
        std::reverse(m.path.begin(), m.path.end());
        return true;
      }
      for (const Pos d : std::array{Pos{1, 0, 0}, Pos{0, 0, 1}, Pos{-1, 0, 0},
                                    Pos{0, 0, -1}}) {
        for (int dy : {0, 1, -1, -2, -3}) {
          const Pos next = current.p.offset(d.x, dy, d.z);
          if (std::abs(next.x - start.x) > 48 ||
              std::abs(next.z - start.z) > 48 ||
              std::abs(next.y - start.y) > 8 || !edge(w, e, current.p, next))
            continue;
          const int cost = current.cost + 10 + std::abs(dy) * 4;
          auto it = index.find(next);
          int ni;
          if (it == index.end()) {
            if (nodes.size() >= maxNodes)
              continue;
            ni = static_cast<int>(nodes.size());
            index.emplace(next, ni);
            nodes.push_back({next, cost, top.index});
          } else {
            ni = it->second;
            if (nodes[ni].cost <= cost)
              continue;
            nodes[ni].cost = cost;
            nodes[ni].parent = top.index;
          }
          open.push({cost + heuristic(next, dest), ni, cost});
        }
      }
    }
    return false;
  }
  template <class W> static bool validEgg(W &w, Pos p) {
    return w.isLoaded(p) && w.isLoaded(p.offset(0, 2, 0)) &&
           w.getBlock(p).is(Blocks::TURTLE_EGG) &&
           w.getBlock(p.offset(0, 1, 0)).isAir() &&
           w.getBlock(p.offset(0, 2, 0)).isAir();
  }
  static void stopEgg(GridEntity &e) {
    auto &m = *e.mob;
    m.egg.reset();
    m.target.reset();
    m.path.clear();
    m.progress = 0;
    m.tryTicks = 0;
    m.delayed = false;
    e.fallDistance = 1.;
  }

public:
  // dest is an integer FEET node (for eggs: egg.offset(0,1,0)). A failed
  // request is retained and retried at most once per 20 entity ticks.
  template <class W> static bool moveTo(W &w, GridEntity &e, Pos dest) {
    if (!e.mob || e.mob->noAi)
      return false;
    auto &m = *e.mob;
    m.egg.reset();
    m.progress = 0;
    m.tryTicks = 0;
    m.target = dest;
    const bool ok = search(w, e, dest);
    m.delayed = !ok;
    if (!ok) m.lastRepath = w.gameTime();
    return ok;
  }
  template <class W> static void changed(W &w, GridEntity &e, Pos pos) {
    auto &m = *e.mob;
    if (!m.target || m.delayed || m.path.empty())
      return;
    const auto end = m.path.back();
    const Vec3 middle{(end.x + e.position.x) * .5, (end.y + e.position.y) * .5,
                      (end.z + e.position.z) * .5};
    const Vec3 center{pos.x + .5, pos.y + .5, pos.z + .5};
    const double remaining = static_cast<double>(m.path.size());
    if ((center - middle).lengthSqr() >= remaining * remaining)
      return;
    // The search only reads blocks, so the first write can replan immediately.
    // Further writes within 20 GT share a deferred search.
    if (w.gameTime() - m.lastRepath > 20) {
      m.lastRepath = w.gameTime();
      if (!search(w, e, *m.target))
        m.delayed = true;
    } else
      m.delayed = true;
  }
  template <class W> static void tick(W &w, GridEntity &e) {
    if (!e.mob || e.removed || e.mob->noAi)
      return;
    auto &m = *e.mob;
    const bool attracts =
        m.kind == GridMobKind::Zombie || m.kind == GridMobKind::ZombifiedPiglin;
    if (m.egg &&
        (!validEgg(w, *m.egg) || m.tryTicks > 1200 || m.tryTicks < -3600))
      stopEgg(e);
    if (attracts && !m.target && !m.egg) {
      if (m.cooldown > 0)
        --m.cooldown;
      else if (w.mobGriefing) {
        const Pos origin = e.blockPosition();
        std::optional<Pos> found;
        // Exact MoveToBlockGoal search order/ranges; no chunk loading.
        for (int y = 0; y <= 3 && !found; y = y > 0 ? -y : 1 - y)
          for (int r = 0; r < 24 && !found; ++r)
            for (int x = 0; x <= r && !found; x = x > 0 ? -x : 1 - x)
              for (int z = x < r && x > -r ? r : 0; z <= r;
                   z = z > 0 ? -z : 1 - z) {
                const Pos p = origin.offset(x, y - 1, z);
                if (validEgg(w, p)) {
                  found = p;
                  break;
                }
              }
        if (found) {
          m.egg = *found;
          m.target = found->offset(0, 1, 0);
          m.progress = 0;
          m.tryTicks = 0;
          m.cooldown = 10;
          if (!search(w, e, *m.target)) {
            m.lastRepath = w.gameTime();
            m.delayed = true;
          }
        } else
          m.cooldown = (201 + w.random.nextInt(200)) / 2;
      }
    }
    if (m.target) {
      if (!m.path.empty() && !stand(w, e, m.path.front()))
        m.delayed = true;
      if (m.delayed && w.gameTime() - m.lastRepath > 20) {
        m.lastRepath = w.gameTime();
        if (!search(w, e, *m.target))
          m.delayed = true;
      }
      while (!m.path.empty()) {
        const Pos p = m.path.front();
        const double dx = p.x + .5 - e.position.x, dz = p.z + .5 - e.position.z;
        if (dx * dx + dz * dz > .04 || std::abs(e.position.y - p.y) > .65)
          break;
        m.path.erase(m.path.begin());
        // The lightweight controller writes velocity directly. Brake at
        // the final waypoint instead of coasting past the goal in mid-air.
        if (m.path.empty())
          e.deltaMovement.x = e.deltaMovement.z = 0.;
      }
      if (!m.path.empty() && (!m.delayed || stand(w,e,m.path.front()))) {
        const Pos p = m.path.front();
        const double dx = p.x + .5 - e.position.x, dz = p.z + .5 - e.position.z;
        const double length = std::hypot(dx, dz);
        const double speed = m.kind == GridMobKind::ZombifiedPiglin ? .23
                             : m.kind == GridMobKind::IronGolem     ? .25
                             : m.kind == GridMobKind::Pig           ? .25
                                                                    : .23;
        if (length > 1e-7) {
          e.deltaMovement.x = dx / length * std::min(speed, length);
          e.deltaMovement.z = dz / length * std::min(speed, length);
          e.yaw = static_cast<float>(std::atan2(-dx, dz) * 180. /
                                     3.141592653589793);
        }
        if (e.onGround && p.y > e.position.y + .5)
          e.deltaMovement.y = .42;
      }
      if (m.egg) {
        const auto egg = *m.egg;
        const Vec3 center{egg.x + .5, egg.y + 1.5, egg.z + .5};
        const bool reached = (e.position - center).lengthSqr() < 1.14 * 1.14;
        if (reached)
          --m.tryTicks;
        else
          ++m.tryTicks;
        std::optional<Pos> eat;
        const Pos p = e.blockPosition();
        for (const Pos q : std::array{p, p.offset(0, -1, 0), p.offset(-1, 0, 0),
                                      p.offset(1, 0, 0), p.offset(0, 0, -1),
                                      p.offset(0, 0, 1), p.offset(0, -2, 0)})
          if (w.getBlock(q).is(Blocks::TURTLE_EGG)) {
            eat = q;
            break;
          }
        if (reached && eat) {
          // RemoveBlockGoal only overrides Y. Keep approaching the center
          // while airborne so the mob can land on the egg itself.
          if (m.progress > 0)
            e.deltaMovement.y = .3;
          if (m.progress % 2 == 0) {
            e.deltaMovement.y = -.3;
            if (m.progress % 6 == 0) {
              if constexpr (requires { w.projectionEggProgress(e, egg); })
                w.projectionEggProgress(e, egg);
            }
          }
          if (m.progress > 60) {
            w.removeBlock(*eat, false); // entire block, no drops/BLOCK_DESTROY
            if constexpr (requires { w.projectionEggBreak(e, *eat); })
              w.projectionEggBreak(e, *eat);
            stopEgg(e);
          } else
            ++m.progress;
        }
      } else if (m.path.empty() && !m.delayed) {
        const Pos dest = *m.target;
        const double dx = e.position.x - dest.x - .5,
                     dz = e.position.z - dest.z - .5;
        if (dx * dx + dz * dz < .09 && std::abs(e.position.y - dest.y) < .65)
          m.target.reset();
      }
    }
    // Physics is independent of having a navigation request. The caller must
    // not also run another travel/gravity pass for this entity in the same
    // tick.
    e.move(w, e.deltaMovement);
    if (!e.noGravity)
      e.deltaMovement.y -= .08;
    if (e.horizontalCollision && m.target && !m.egg)
      m.delayed = true;
    e.deltaMovement.x *= e.onGround ? .546 : .91;
    e.deltaMovement.z *= e.onGround ? .546 : .91;
    e.deltaMovement.y *= .98;
    e.applyEffectsFromBlocks(w);
  }
};
} // namespace tuff
