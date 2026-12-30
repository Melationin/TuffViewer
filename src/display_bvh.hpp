#pragma once
#include "entity_types.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <glm/glm.hpp>
#include <numeric>
#include <future>
#include <thread>
namespace tuff::vkc {
// Offsets are in words. Header: optional RT group table, global lo.xyz,
// tree root, global hi.xyz. Each display owns one 13-word transform record.
// Internal nodes contain lo.xyz, right offset, hi.xyz, split axis. Leaves
// replace the axis with a count followed by up to four instance/face keys.
inline std::vector<uint32_t> buildDisplayBvh(const std::vector<TranslucentDisplay> &boxes,
                                             bool hardware = false) {
  if (boxes.empty())
    return {};
  // At most 12 nodes and six keys per display, plus transform and group IDs.
  if (boxes.size() > (UINT32_MAX - 8u) / 128u)
    throw std::length_error("Display BVH too large");
  struct Bounds {
    glm::vec3 lo{INFINITY}, hi{-INFINITY};
    void add(const Bounds &b) {
      lo = glm::min(lo, b.lo);
      hi = glm::max(hi, b.hi);
    }
    float area() const {
      auto e = hi - lo;
      return e.x * e.y + e.x * e.z + e.y * e.z;
    }
  };
  struct Face {
    Bounds b;
    glm::vec3 c;
    uint32_t key;
  };
  struct Bin {
    Bounds b;
    unsigned n = 0;
  };
  std::vector<Face> faces;
  faces.reserve(6 * boxes.size());
  std::vector<uint32_t> data(8);
  data.reserve(56 * boxes.size() + 16);
  auto put = [](auto &out, size_t i, glm::vec3 v) {
    for (int j = 0; j < 3; j++)
      out[i + j] = std::bit_cast<uint32_t>(v[j]);
  };
  auto vec = [](const auto &v) { return glm::vec3(v[0], v[1], v[2]); };
  Bounds all;
  for (unsigned k = 0; k < boxes.size(); k++) {
    const auto &b = boxes[k];
    all.add({vec(b.lo), vec(b.hi)});
    data.push_back(b.state);
    for (auto x : b.center)
      data.push_back(std::bit_cast<uint32_t>(x));
    glm::dmat3 inv;
    for (int i = 0; i < 9; i++) {
      inv[i % 3][i / 3] = b.inverse[i];
      data.push_back(std::bit_cast<uint32_t>(b.inverse[i]));
    }
    auto m = glm::inverse(inv);
    if (!std::isfinite(glm::determinant(m)))
      throw std::runtime_error("Singular display transform");
    for (unsigned s = 0; s < 6; s++) {
      int a = s / 2;
      auto c = glm::dvec3(vec(b.center)) + m[a] * (s & 1 ? -.5 : .5);
      auto h = (glm::abs(m[(a + 1) % 3]) + glm::abs(m[(a + 2) % 3])) * .5;
      const glm::vec3 lo(c - h), hi(c + h);
      for (int j = 0; j < 3; ++j)
        if (!std::isfinite(hi[j] - lo[j]))
          throw std::runtime_error("Invalid display face bounds");
      faces.push_back({{lo, hi}, glm::vec3(c), (k << 3) | s});
    }
  }
  put(data, 1, all.lo);
  put(data, 5, all.hi);
  // Eight-bin surface area heuristic. The median fallback bounds shader stack usage.
  std::vector<uint32_t> groups;
  using Words = std::vector<uint32_t>;
  auto build = [&](auto &&self, Words &out, auto first, auto last, unsigned depth,
                   bool query, unsigned workers) -> uint32_t {
    const unsigned n = last - first;
    Bounds bounds, centers;
    for (auto i = first; i != last; ++i) {
      bounds.add(i->b);
      centers.add({i->c, i->c});
    }
    uint32_t node = out.size();
    out.resize(node + 8);
    auto pad = glm::max(glm::vec3(1.f), glm::max(glm::abs(bounds.lo), glm::abs(bounds.hi))) * 1e-6f;
    put(out, node, bounds.lo - pad);
    put(out, node + 4, bounds.hi + pad);
    // Hardware may skip a whole subtree only if the child bounds are
    // strictly disjoint. Prefer a balanced spatial gap at the top, then
    // continue with the same face SAH inside each group.
    if (query && n > 6u * 4096u) {
      for (int d = 0; d < 3; ++d) {
        const float plane = std::midpoint(centers.lo[d], centers.hi[d]);
        unsigned lower = 0;
        bool gap = true;
        for (auto i = first; i != last; ++i) {
          if (i->b.hi[d] + pad[d] < plane)
            ++lower;
          else if (i->b.lo[d] - pad[d] <= plane) {
            gap = false;
            break;
          }
        }
        if (!gap || lower != n / 2)
          continue;
        auto mid = std::partition(first, last, [&](const Face &f) { return f.c[d] < plane; });
        self(self, out, first, mid, depth + 1, true, workers);
        auto right = self(self, out, mid, last, depth + 1, true, workers);
        out[node + 3] = right;
        out[node + 7] = d;
        return node;
      }
    }
    if (query)
      groups.push_back(node);
    if (n <= 4) {
      out[node + 7] = n;
      for (auto i = first; i != last; ++i)
        out.push_back(i->key);
      return node;
    }
    auto span = centers.hi - centers.lo;
    int axis = 0, split = -1;
    float best = INFINITY;
    const glm::vec3 scale = 8.f / glm::max(span, glm::vec3(1e-25f));
    auto bin = [&](const Face &f, int d) {
      return int(std::clamp((f.c[d] - centers.lo[d]) * scale[d], 0.f, 7.f));
    };
    if (depth + std::bit_width(n - 1u) < 32) {
      for (int d = 0; d < 3; ++d)
        if (span[d] > 0 && std::isfinite(span[d])) {
          Bin bins[8]{};
          for (auto i = first; i != last; ++i) {
            auto &t = bins[bin(*i, d)];
            t.b.add(i->b);
            ++t.n;
          }
          Bounds right, left;
          float cost[8]{};
          unsigned r = 0, l = 0;
          for (int j = 7; j > 0; --j) {
            right.add(bins[j].b);
            r += bins[j].n;
            cost[j] = r * right.area();
          }
          for (int j = 0; j < 7; ++j) {
            left.add(bins[j].b);
            l += bins[j].n;
            float v = l * left.area() + cost[j + 1];
            if (l && l < n && v < best) {
              axis = d;
              split = j;
              best = v;
            }
          }
        }
    }
    auto mid = first + n / 2;
    if (split >= 0)
      mid = std::partition(first, last, [&](auto &f) { return bin(f, axis) <= split; });
    else {
      axis = span.x > span.y ? 0 : 1;
      if (span.z > span[axis])
        axis = 2;
      std::nth_element(first, mid, last, [axis](auto &a, auto &b) { return a.c[axis] < b.c[axis]; });
    }
    uint32_t right;
    if (workers > 1 && n >= 32768 && std::min(mid - first, last - mid) >= 4096) {
      // Partitioning is complete. The right subtree owns its face range and
      // writes local offsets; the left keeps the parent's preorder stream.
      const unsigned rw = std::clamp(unsigned(uint64_t(workers) * (last - mid) / n), 1u, workers - 1);
      auto pending = std::async([&self, mid, last, depth, rw] {
        Words tail;
        tail.reserve(8 * (last - mid));
        self(self, tail, mid, last, depth + 1, false, rw);
        return tail;
      });
      self(self, out, first, mid, depth + 1, false, workers - rw);
      auto tail = pending.get();
      right = uint32_t(out.size());
      // Only internal right-child links are relative to the temporary stream.
      for (size_t i = 0; i < tail.size();) {
        if (tail[i + 3]) {
          tail[i + 3] += right;
          i += 8;
        } else {
          i += 8 + tail[i + 7];
        }
      }
      out.insert(out.end(), tail.begin(), tail.end());
    } else {
      self(self, out, first, mid, depth + 1, false, workers);
      right = self(self, out, mid, last, depth + 1, false, workers);
    }
    out[node + 3] = right;
    out[node + 7] = axis;
    return node;
  };
  const unsigned workers = faces.size() < 32768 ? 1u :
      std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
  auto tree = build(build, data, faces.begin(), faces.end(), 0, hardware, workers);
  data[4] = tree;
  if (hardware) {
    // Ray Query references disjoint subtrees of this same tree. Keep
    // overlapping siblings together to preserve global blending order.
    data[0] = uint32_t(data.size());
    data.insert(data.end(), groups.begin(), groups.end());
  }
  return data;
}
} // namespace tuff::vkc
