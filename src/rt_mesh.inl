struct RtMesh {
  std::vector<std::array<uint16_t,2>> spans;
  std::vector<float> vertices;
  std::vector<uint32_t> indices;
  std::vector<std::array<uint32_t, 4>> faces;
  uint32_t opaqueFaces = 0, uniqueEnd=0;
  uint64_t totalFaces=0;
  std::vector<RtRepeat> groups;
};

bool buildRtMesh(const RaymarchWorldData& world, const std::vector<BlockRenderInfo>& blocks,
                 const std::vector<BakedQuadGpu>& quads, size_t maxFaces,
                 RtMesh& mesh, std::string& error) {
  mesh = {};
  error.clear();
  auto fail = [&](const char* reason) {
    mesh = {};
    error = reason;
    return false;
  };
  try {
    const uint32_t dim[] = {world.dimSecX, world.dimSecY, world.dimSecZ};
    if (!dim[0] || !dim[1] || !dim[2]) return true;
    size_t sectionCount = 1;
    for (uint32_t n : dim) {
      if (n > (1u << 20) || n > world.sectionGrid.size() / sectionCount)
        return fail("RT mesh: invalid grid dimensions or truncated section grid");
      sectionCount *= n;
    }
    // Both grids are X-fastest, then Z, then Y. Coordinates are relative to minSec.
    const size_t stride[] = {1, size_t(dim[0]) * dim[2], dim[0]};
    constexpr uint32_t local[] = {1, 256, 16};
    auto adjacent = [&](size_t s, uint32_t a, uint32_t depth, bool positive) {
      if (positive) return depth + 1 < dim[a] ? world.sectionGrid[s + stride[a]] : 0;
      return depth ? world.sectionGrid[s - stride[a]] : 0;
    };
    auto voxel = [&](int32_t entry, uint32_t i) -> uint16_t {
      if (entry > 0) return world.readBrickVoxel(uint32_t(entry - 1), i);
      return entry ? uint16_t(-(entry + 1)) : 0;
    };
    for (size_t s = 0; s < sectionCount; ++s) {
      const int32_t e = world.sectionGrid[s];
      if (e < -65536) return fail("RT mesh: uniform state exceeds 16 bits");
      if (e < -1 && size_t(-(e + 1)) >= blocks.size()) return fail("RT mesh: unknown uniform state");
      if (e <= 0) continue;
      if (size_t(e) > world.brickMeta.size()) return fail("RT mesh: invalid brick index");
      const auto& m = world.brickMeta[e - 1];
      const uint32_t logBits = m.packInfo & 7u, palette = m.packInfo >> 3;
      if (logBits > 4 || (logBits == 4 ? palette != 0 : palette == 0 || palette > 128) ||
          uint64_t(m.dataOffset) + palette + (128u << logBits) > world.brickVoxels.size())
        return fail("RT mesh: invalid brick packing or truncated voxel data");
    }

    // Occupancy bits are indexed by subX + 4*subZ + 16*subY. A missing mask
    // falls back to scanning the whole brick. Include all neighbors at the bounds.
    struct Bounds {
      uint32_t lo[3]{}, hi[3]{16, 16, 16};
    };
    auto bounds = [&](int32_t e) {
      Bounds box;
      if (e <= 0) return box;
      const auto& m = world.brickMeta[e - 1];
      const uint64_t mask = (uint64_t(m.maskHi) << 32) | m.maskLo;
      if (!mask) return box;
      constexpr uint64_t first[] = {0x1111111111111111ull, 0xffffull, 0x000f000f000f000full};
      constexpr uint32_t step[] = {1, 16, 4};
      for (uint32_t a = 0; a < 3; ++a) {
        for (uint64_t plane = first[a]; !(mask & plane); plane <<= step[a]) box.lo[a] += 4;
        for (uint64_t plane = first[a] << (3 * step[a]); !(mask & plane); plane >>= step[a]) box.hi[a] -= 4;
      }
      return box;
    };

    // Exact axis-aligned boundary rectangles in sixteenths. Use the actual
    // model, not the LOD occluder (which treats stairs as full cubes).
    struct Rect {
      uint16_t columns = 0;
      uint8_t lo = 0, hi = 0, dir = 7;
    };
    auto boundary = [](const BakedQuadGpu& q) -> Rect {
      int p[4][3];
      for (int k = 0; k < 4; ++k)
      for (int a = 0; a < 3; ++a) {
        const float t = 16.f * q.pos[k][a];
        if (!(t >= -0.0001f && t <= 16.0001f) || std::abs(t - std::round(t)) > 0.0001f) return {};
        p[k][a] = int(std::round(t));
      }
      for (int a = 0; a < 3; ++a) {
        int u = (a + 1) % 3, v = (a + 2) % 3;
        const int side = p[0][a];
        if ((side && side != 16) || p[1][a] != side || p[2][a] != side || p[3][a] != side) continue;
        int x = p[0][u], y = p[0][v], X = p[2][u], Y = p[2][v];
        if (x == X || y == Y) continue;
        const bool uv = p[1][u] == X && p[1][v] == y && p[3][u] == x && p[3][v] == Y;
        const bool vu = p[1][u] == x && p[1][v] == Y && p[3][u] == X && p[3][v] == y;
        if ((!uv && !vu) || (((X-x)*(Y-y) > 0) == uv) != (side == 16)) continue;
        return {uint16_t((1u << std::max(x,X)) - (1u << std::min(x,X))),
                uint8_t(std::min(y,Y)), uint8_t(std::max(y,Y)), uint8_t(2*a + !side)};
      }
      return {};
    };
    // A baked cube may use the ordinary shader path only if computeFaceUv,
    // faceTex and tint reproduce the template, including orientation.
    auto standardFace = [](const BlockRenderInfo& b, const BakedQuadGpu& q, uint32_t dir) {
      if (((b.faceTex[dir/2] >> (16*(dir&1))) & 4095u) != q.texLayer ||
          ((q.meta >> 8) & 7u) != ((b.meta >> 6) & 7u) || ((b.meta >> 6) & 7u) >= 4) return false;
      for (int k = 0; k < 4; ++k) {
        const auto& p = q.pos[k];
        float u = dir < 2 ? p[2] : p[0];
        if (dir == 0 || dir == 5) u = 1.f - u;
        const float v = dir == 2 ? p[2] : dir == 3 ? 1.f - p[2] : 1.f - p[1];
        if (std::abs(q.uv[k][0]-u) > 1e-5f || std::abs(q.uv[k][1]-v) > 1e-5f) return false;
      }
      return true;
    };
    struct State {
      uint8_t layer = 0, full = 0;
      bool solid = false, merge = false;
    };
    std::vector<State> states(65536);
    struct Coverage { uint16_t rows[6][16]{}; };
    std::vector<Coverage> covered(std::min(blocks.size(), states.size()));
    std::vector<Rect> rects(quads.size());
    for (size_t i = 1; i < std::min(blocks.size(), states.size()); ++i) {
      const auto& b = blocks[i];
      State& st = states[i];
      st.layer = b.meta & 15u;
      if (!st.layer) continue;
      const bool glass = ((b.pad[2] >> 24) & 15u) == 1u;
      if ((b.meta & 16u) && !glass) st.full = 63;
      if (b.bakedQuadCount) {
        if (b.bakedQuadCount > 4096 || uint64_t(b.bakedQuadOffset) + b.bakedQuadCount > quads.size())
          continue; // Report invalid ranges only for referenced states.
        uint32_t standard = 0;
        for (uint32_t k = 0; k < b.bakedQuadCount; ++k) {
          const size_t index = size_t(b.bakedQuadOffset) + k;
          const auto& q = quads[index];
          const Rect r = rects[index] = boundary(q);
          if (r.dir >= 6) continue;
          const bool opaque = !glass && ((q.meta >> 6) & 3u) == 0;
          if (opaque)
            for (int y = r.lo; y < r.hi; ++y) covered[i].rows[r.dir][y] |= r.columns;
          if ((opaque || glass) && r.columns == 65535 && r.lo == 0 && r.hi == 16 &&
              standardFace(b, q, r.dir)) standard |= 1u << r.dir;
        }
        for (uint32_t dir = 0; dir < 6; ++dir) {
          uint16_t all = 65535;
          for (auto row : covered[i].rows[dir]) all &= row;
          if (all == 65535) st.full |= uint8_t(1u << dir);
        }
        st.merge = b.bakedQuadCount == 6 && standard == 63;
        st.solid = st.merge && !glass;
        continue;
      }
      if (st.layer == RL_CrossPlant) continue;
      if (st.layer == RL_Water && (b.fluidData & 0x10000u)) st.layer = RL_Opaque;
      if (glass) st.layer = RL_TranslucentCube;
      st.solid = st.layer == RL_Opaque;
      st.merge = st.solid || glass || (st.layer == RL_TranslucentCube && (b.meta & 32u));
      if (st.solid) st.full = 63;
    }
    auto hidden = [&](uint16_t nb, uint32_t dir) { return (states[nb].full & (1u << (dir ^ 1))) != 0; };

    // Only grow compact descriptors until the final face count is known.
    const size_t limit = std::min({maxFaces, size_t(std::numeric_limits<uint32_t>::max()) / 4,
                                   mesh.vertices.max_size() / 12, mesh.indices.max_size() / 6,
                                   mesh.faces.max_size()});
    auto& spans=mesh.spans;
    auto add = [&](uint32_t x, uint32_t y, uint32_t z, uint32_t packed) {
      if (mesh.faces.size() >= limit) return false;
      if (mesh.faces.size() == mesh.faces.capacity())
        mesh.faces.reserve(std::min(limit, std::max<size_t>(256, 2 * mesh.faces.size())));
      mesh.faces.push_back({x, y, z, packed});
      return true;
    };
    constexpr const char* tooMany = "RT mesh: face budget or index capacity exceeded";

    // Sweep columns through one section of depth. Each of the 16 planes has
    // two masks (+/-). Bound scratch to 4 MiB and skip untouched rows.
    constexpr uint32_t tile = 256;
    std::vector<uint16_t> masks(32 * tile * tile);
    uint32_t rowEnd[32][tile]{};
    for (uint32_t a = 0; a < 3; ++a) {
      const uint32_t u = (a + 1) % 3, v = (a + 2) % 3;
      for (uint32_t d = 0; d < dim[a]; ++d)
      for (uint32_t sv = 0; sv < dim[v]; sv += tile / 16)
      for (uint32_t su = 0; su < dim[u]; su += tile / 16) {
        const uint32_t w = std::min(tile / 16, dim[u] - su);
        const uint32_t h = std::min(tile / 16, dim[v] - sv);
        uint32_t used = 0;
        for (uint32_t j = 0; j < h; ++j)
        for (uint32_t i = 0; i < w; ++i) {
          const size_t s = d * stride[a] + (su + i) * stride[u] + (sv + j) * stride[v];
          const int32_t e = world.sectionGrid[s];
          if (!e || (e < 0 && !states[voxel(e, 0)].merge)) continue;
          const int32_t prev = adjacent(s, a, d, false), next = adjacent(s, a, d, true);
          if (e < 0 && prev < 0 && next < 0 &&
              (prev == e || hidden(voxel(prev, 0), 2*a+1)) &&
              (next == e || hidden(voxel(next, 0), 2*a))) continue;
          const auto box = bounds(e);
          for (uint32_t y = box.lo[v]; y < box.hi[v]; ++y)
          for (uint32_t x = box.lo[u]; x < box.hi[u]; ++x) {
            const uint32_t base = x * local[u] + y * local[v];
            const uint32_t col = i * 16 + x, row = j * 16 + y;
            auto mark = [&](uint32_t plane, uint16_t sid, uint16_t nb) {
              if (sid != nb && !hidden(nb, 2*a + (plane & 1))) {
                used |= 1u << plane;
                rowEnd[plane][row] = col + 1;
                masks[(plane * tile + row) * tile + col] = sid;
              }
            };
            uint16_t left = box.lo[a] ? 0 : voxel(prev, base + 15 * local[a]);
            uint16_t sid = voxel(e, base + box.lo[a] * local[a]);
            if (e < 0) {
              mark(1, sid, left);
              mark(30, sid, voxel(next, base));
              continue;
            }
            for (uint32_t k = box.lo[a]; k < box.hi[a]; ++k) {
              const uint16_t right = k == 15 ? voxel(next, base) : voxel(e, base + (k + 1) * local[a]);
              if (sid >= blocks.size() && sid) return fail("RT mesh: unknown voxel state");
              if (states[sid].merge) {
                mark(2 * k, sid, right);
                mark(2 * k + 1, sid, left);
              }
              left = sid;
              sid = right;
            }
          }
        }
        for (uint32_t p = 0; p < 32; ++p) {
          if (!(used & (1u << p))) continue;
          uint16_t* mask = masks.data() + p * tile * tile;
          for (uint32_t y = 0; y < h * 16; ++y) {
            for (uint32_t x = 0; x < rowEnd[p][y];) {
              uint16_t* start = mask + y * tile + x;
              const uint16_t sid = *start;
              if (!sid) { ++x; continue; }
              uint32_t width = 1, height = 1;
              while (x + width < rowEnd[p][y] && start[width] == sid) ++width;
              while (y + height < h * 16) {
                const uint16_t* line = start + height * tile;
                uint32_t n = 0;
                while (n < width && line[n] == sid) ++n;
                if (n != width) break;
                ++height;
              }
              for (uint32_t r = 0; r < height; ++r) std::fill_n(start + r * tile, width, 0);
              uint32_t pos[3];
              pos[a] = d * 16 + p / 2;
              pos[u] = su * 16 + x;
              pos[v] = sv * 16 + y;
              if (!add(pos[0], pos[1], pos[2], sid | ((2 * a + (p & 1)) << 16))) return fail(tooMany);
              spans.push_back({uint16_t(width), uint16_t(height)});
              // Partition in place; both solid and glass rectangles carry spans.
              if (states[sid].solid) {
                const size_t dst = mesh.opaqueFaces++;
                if (dst != spans.size() - 1) {
                  std::swap(mesh.faces[dst], mesh.faces.back());
                  std::swap(spans[dst], spans.back());
                }
              }
              x += width;
            }
            rowEnd[p][y] = 0;
          }
        }
      }
    }
    std::vector<uint16_t>().swap(masks);

    auto neighbor = [&](uint32_t x, uint32_t y, uint32_t z, uint32_t dir) -> uint16_t {
      uint32_t pos[] = {x, y, z};
      const uint32_t a = dir / 2;
      pos[a] += (dir & 1) ? -1u : 1u;
      if (pos[a] >= dim[a] * 16) return 0;
      const size_t s = (pos[0] >> 4) + (pos[1] >> 4) * stride[1] + (pos[2] >> 4) * stride[2];
      return voxel(world.sectionGrid[s], (pos[0] & 15) + 256 * (pos[1] & 15) + 16 * (pos[2] & 15));
    };
    auto fluid = [&](uint16_t sid) {
      return sid && sid < blocks.size() && states[sid].layer == RL_Water;
    };
    for (uint32_t sy = 0; sy < dim[1]; ++sy)
    for (uint32_t sz = 0; sz < dim[2]; ++sz)
    for (uint32_t sx = 0; sx < dim[0]; ++sx) {
      const int32_t e = world.sectionGrid[sx + sy * stride[1] + sz * stride[2]];
      if (!e || (e < 0 && states[voxel(e, 0)].merge)) continue;
      const auto box = bounds(e);
      for (uint32_t by=box.lo[1];by<box.hi[1];by+=4)
      for (uint32_t bz=box.lo[2];bz<box.hi[2];bz+=4)
      for (uint32_t bx=box.lo[0];bx<box.hi[0];bx+=4)
      for (uint32_t ly=by;ly<by+4;++ly)
      for (uint32_t lz=bz;lz<bz+4;++lz)
      for (uint32_t lx=bx;lx<bx+4;++lx) {
        const uint16_t sid = voxel(e, lx + lz * 16 + ly * 256);
        const auto& st = states[sid];
        if (!st.layer || st.merge) continue;
        const auto& b = blocks[sid];
        const uint32_t x = sx * 16 + lx, y = sy * 16 + ly, z = sz * 16 + lz;
        const bool same = (b.meta & 32u) != 0;
        if (b.bakedQuadCount) {
          if (b.bakedQuadCount > 4096 || uint64_t(b.bakedQuadOffset) + b.bakedQuadCount > quads.size())
            return fail("RT mesh: invalid baked quad range or local index exceeds 12 bits");
          uint16_t neighbors[6]{};
          uint32_t checked = 0;
          for (uint32_t q = 0; q < b.bakedQuadCount; ++q) {
            const size_t index = size_t(b.bakedQuadOffset) + q;
            const Rect& r = rects[index];
            uint32_t dir = quads[index].meta & 7u;
            if (dir >= 6) dir = r.dir;
            if (dir < 6) {
              if (!(checked & (1u << dir))) {
                neighbors[dir] = neighbor(x,y,z,dir);
                checked |= 1u << dir;
              }
              const uint16_t nb = neighbors[dir];
              if (hidden(nb, dir) || (same && nb == sid && (quads[index].meta & 7u) < 6)) continue;
              if (nb && nb < covered.size() && r.dir == dir && blocks[nb].bakedQuadCount) {
                const auto& rows = covered[nb].rows[dir ^ 1];
                int row = r.lo;
                while (row < r.hi && (rows[row] & r.columns) == r.columns) ++row;
                if (row == r.hi) continue;
              }
            }
            if (!add(x, y, z, sid | (6u << 16) | (q << 20))) return fail(tooMany);
          }
        } else if (st.layer == RL_CrossPlant) {
          if (!add(x, y, z, sid | (7u << 16)) || !add(x, y, z, sid | (8u << 16))) return fail(tooMany);
        } else {
          const bool water = st.layer == RL_Water;
          const uint32_t amount = water && !fluid(neighbor(x,y,z,2)) ?
              std::clamp((b.fluidData>>12)&15u,1u,9u) : 9u;
          for (uint32_t dir = 0; dir < 6; ++dir) {
            const uint16_t nb = neighbor(x,y,z,dir);
            uint32_t bottom = 0;
            if (water && fluid(nb)) {
              if (dir / 2 == 1) continue;
              // Expose only the height difference, including at section boundaries.
              const uint32_t nx = x + (dir==0) - (dir==1);
              const uint32_t nz = z + (dir==4) - (dir==5);
              if (fluid(neighbor(nx,y,nz,2))) continue;
              bottom = std::clamp((blocks[nb].fluidData>>12)&15u,1u,9u);
              if (bottom >= amount) continue;
            } else if ((same && nb == sid) || (hidden(nb,dir) && !(dir==2 && amount<9))) continue;
            const uint32_t heights = water ? (amount<<20) | (bottom<<24) : 0;
            if (!add(x,y,z,sid | (dir<<16) | heights)) return fail(tooMany);
          }
        }
      }
    }

    mesh.totalFaces=mesh.faces.size();
    if(mesh.faces.size()>2000000 && mesh.faces.size()>spans.size()+500000) {
      collectRepeats(mesh.faces,spans.size(),~3u,2048,mesh.groups);
      collectRepeats(mesh.faces,spans.size(),~0u,1024,mesh.groups);
    }
    mesh.uniqueEnd=uint32_t(mesh.faces.size());
    for(auto& group:mesh.groups) {
      while(mesh.faces.size()%4) mesh.faces.push_back({});
      group.first=uint32_t(mesh.faces.size());
      mesh.faces.insert(mesh.faces.end(),group.prototype.begin(),group.prototype.end());
      group.prototype.clear();
    }
    if(mesh.faces.size()>(1u<<26)) return fail(tooMany);
    return true;
  } catch (const std::bad_alloc&) {
    return fail("RT mesh: out of memory");
  }
}

// Expand only the current BLAS, keeping peak host memory bounded.
void expandRtBatch(RtMesh& mesh,const std::vector<BlockRenderInfo>& blocks,
                   const std::vector<BakedQuadGpu>& quads,size_t firstFace,size_t count) {
    const auto& spans=mesh.spans;
    mesh.vertices.resize(count * 12);
    mesh.indices.resize(count * 6);
    for (size_t j=0; j<count; ++j) {
      size_t i=firstFace+j;
      const auto& f = mesh.faces[i];
      const uint32_t sid = f[3] & 65535u, kind = (f[3] >> 16) & 15u;
      float* dst = mesh.vertices.data() + j * 12;
      auto put = [&](float x, float y, float z) {
        *dst++ = float(f[0]) + x;
        *dst++ = float(f[1]) + y;
        *dst++ = float(f[2]) + z;
      };
      if (kind == 6) {
        const auto& q = quads[blocks[sid].bakedQuadOffset + (f[3] >> 20)];
        for (const auto& p : q.pos) put(p[0], p[1], p[2]);
      } else if (kind >= 7) {
        // x=z, then x+z=1. Both use UV corners (0,0), (1,0), (1,1), (0,1).
        constexpr float lo = 0.1464466f, hi = 0.8535534f;
        const float left = kind == 7 ? lo : hi, right = kind == 7 ? hi : lo;
        put(lo, 1, left); put(hi, 1, right); put(hi, 0, right); put(lo, 0, left);
      } else {
        const uint32_t a = kind / 2, u = (a + 1) % 3, v = (a + 2) % 3;
        float extent[] = {1, 1, 1};
        if (i < spans.size()) {
          extent[u] = spans[i][0];
          extent[v] = spans[i][1];
        } else if ((f[3]>>20)!=0u) {
          const uint32_t amount = (f[3]>>20)&15u;
          extent[1] = float(std::clamp(amount, 1u, 9u)) / 9.f;
        }
        // Cyclic axes give U x V = +A. Swap U and V for the negative face.
        const bool negative = (kind & 1) != 0;
        float p[3]{0, float((f[3]>>24)&15u)/9.f, 0};
        if (!negative) p[a] = extent[a];
        auto corner = [&]() { put(p[0], p[1], p[2]); };
        const uint32_t first = negative ? v : u, second = negative ? u : v;
        corner();
        p[first] = extent[first]; corner();
        p[second] = extent[second]; corner();
        p[first] = first==1 ? float((f[3]>>24)&15u)/9.f : 0.f; corner();
      }
      constexpr uint32_t order[] = {0, 1, 2, 0, 2, 3};
      for (size_t k = 0; k < 6; ++k) mesh.indices[6 * j + k] = uint32_t(4 * j) + order[k];
    }
}
