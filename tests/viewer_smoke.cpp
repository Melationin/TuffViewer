#include "viewer_export.hpp"
#include "display_bvh.hpp"
#include "viewer_stats.hpp"
#include "entity_mesher.hpp"
#include "schematic_loader.hpp"
#include "streaming_litematic.hpp"
#include "texture_decode_scope.hpp"
#include "medium_masks.hpp"
#include "cpu_entities.hpp"
#include "model_bounds.hpp"
#include "texture_bounds.hpp"
#include "section_skips.hpp"

#include <objbase.h>
#include <future>

#include <cstdio>
#include <iostream>

using namespace viewer;

static void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

static void checkCpuDetailGrid() {
  using namespace tuff::vkc;
  // Each combination of X/Y/Z crossings, including exact negative boundaries.
  std::vector<EntityBvh::Prim> items;
  for (uint32_t i=0;i<4096;++i) {
    const glm::vec3 p=4.f*(glm::vec3(i%16,i/256,(i/16)%16)-8.f);
    const glm::vec3 cross(i&1,(i>>1)&1,(i>>2)&1);
    items.push_back({{p+0.5f,p+1.f+3.f*cross},i+31,10000-i});
  }
  auto visit=[&](auto emit) {
    for (const auto& o:items) if (!emit(o)) return false;
    return true;
  };
  CpuDetailGrid grid;
  check(grid.build(items.size(),visit),"Dense details should select the grid");
  check(grid.lower==glm::vec3(-32.f) && grid.dims==glm::ivec3(17),"Padded grid bounds");
  std::vector<std::vector<CpuDetailGrid::Ref>> expected(17*17*17);
  for (const auto& o:items) {
    auto cell=[](glm::vec3 p){return glm::ivec3(glm::floor(p/4.f))+8;};
    const auto lo=cell(o.bounds.lo-.001f),hi=cell(o.bounds.hi+.001f);
    for (int y=lo.y;y<=hi.y;++y) for (int z=lo.z;z<=hi.z;++z) for (int x=lo.x;x<=hi.x;++x)
      expected[x+17*(z+17*y)].push_back({o.id,o.ref});
  }
  size_t j=0;
  for (size_t i=0;i<expected.size();++i) {
    check(grid.starts.at(i)==j,"Incorrect grid offset");
    for (auto it=expected[i].rbegin();it!=expected[i].rend();++it) {
      const auto r=grid.refs.at(j++);
      check(r.placement==it->placement && r.transform==it->transform,"Grid reference or order mismatch");
    }
  }
  check(j==grid.refs.size() && grid.starts.back()==j,"Extra grid references");
  auto fallback=[&] {
    CpuDetailGrid rejected;
    return !rejected.build(items.size(),visit) && rejected.starts.empty() && rejected.refs.empty();
  };
  items.back().bounds.hi.x+=8.f;
  check(fallback(),"Wide bounds require BVH");
  items.back().bounds.hi.x=50000.f;
  check(fallback(),"Sparse scene requires BVH");
  items.back().bounds=items.front().bounds;
  for (size_t i=1;i<=512;++i) items[i].bounds=items.front().bounds;
  check(fallback(),"Overfull cells require BVH");
}

static void checkCpuGridRays() {
  using namespace tuff::vkc;
  // A tilted board with a mirrored, non-uniform transform crosses grid cells.
  EntityRenderScene scene;
  scene.vertices={{{0,0,0},{0,0,1},{0,0}},{{1,0,0},{0,0,1},{1,0}},
                  {{1,1,0},{0,0,1},{1,1}},{{0,1,0},{0,0,1},{0,1}}};
  scene.indices={0,1,2,0,2,3};
  scene.templates.push_back({0,0,6,"test board"});
  scene.texAtlas={1,1,1,{255,255,255,255}};
  EntityStyle style{};
  style.columns[0]=-1.5f; style.columns[2]=.5f;
  style.columns[5]=.75f; style.columns[10]=1;
  style.w=1; style.tintRgba=0xffffffffu;
  scene.instances.prepare(4096,{style});
  for (uint32_t i=0;i<4096;++i)
    scene.instances.write(i,{float(i%16)*4,float(i/256)*4,float(i/16%16)*4,0});
  scene.batches.push_back({0,0,4096});
  RaymarchWorldData world;
  AssetPack assets;
  CpuEntities entities(scene,world,assets);
  check(!entities.fixed.signs.starts.empty(),"Expected grid for tilted boards");
  HeadlessSnapshotConfig cfg;
  auto shoot=[&](float u,glm::vec3 dir,float limit,bool hit) {
    const glm::vec3 target(-1.5f*u,.375f,.5f*u);
    std::vector<CpuEntities::Hit> hits;
    entities.trace(target-dir,dir,cfg,{0,1,0},hits,limit);
    check(hit ? hits.size()==1 && hits[0].instance==0 && std::abs(hits[0].t-1)<1e-5f :
                hits.empty(),"World bounds changed a grid ray hit");
  };
  for (float u:{0.f,.5f,1.f}) shoot(u,{.25f,.125f,-1},2,true);
  shoot(.5f,{0,0,-1},2,true);
  shoot(.5f,{.25f,.125f,-1},.5f,false);
  shoot(1.25f,{.25f,.125f,-1},2,false);
}

static void checkDisplayFaces() {
  using namespace tuff::vkc;
  // Nested cubes, a reflection, an axis permutation and a sheared display.
  // Exceed the parallel build threshold and validate relocated child links.
  std::vector<TranslucentDisplay> boxes(12288);
  for(unsigned i=0;i<boxes.size();++i) {
    auto& b=boxes[i];
    b.center={0,0,float(i)};
    b.lo={-64,-64,float(i)-64};
    b.hi={64,64,float(i)+64};
    b.inverse={1,0,0,0,1,0,0,0,1};
  }
  boxes[0].inverse={0,-1,0,1,0,0,0,0,1};
  boxes[1].inverse[0]=-1;
  boxes.back().inverse[1]=.5f;
  const auto tree=buildDisplayBvh(boxes);
  std::vector<unsigned> seen(boxes.size());
  auto visit=[&](auto&& self,uint32_t node,unsigned depth)->void {
    check(depth<=32,"Display BVH stack overflow");
    const auto right=tree.at(node+3);
    const auto meta=tree.at(node+7);
    if(right) {
      check(meta<3 && right>node+8,"Invalid face split");
      self(self,node+8,depth+1);
      self(self,right,depth+1);
      return;
    }
    check(meta>=1 && meta<=4,"Invalid face leaf");
    for(unsigned i=0;i<meta;++i) {
      const auto key=tree.at(node+8+i);
      unsigned id=key>>3,side=key&7u;
      check(id<seen.size() && side<6 && !(seen[id]&(1u<<side)),"Invalid or duplicate face");
      seen[id]|=1u<<side;
    }
  };
  visit(visit,tree.at(4),0);
  for(auto mask:seen) check(mask==63,"Missing display face");
}

static void checkTextureBounds() {
  using namespace tuff::vkc;
  for (int side : {16, 32}) {
    std::vector<uint8_t> tile(side * side * 4);
    check(visibleBounds(tile, side).empty(), "Empty layer");
    auto index = [side](int x, int y) { return (y * side + x) * 4 + 3; };
    tile[index(0, 1)] = 1;
    tile[index(2, 4)] = 255;
    auto b = visibleBounds(tile, side);
    check(b.left == 0 && b.top == 1 && b.right == 3 && b.bottom == 5,
          "Disconnected and translucent texels");
    BakedQuadGpu q{};
    q.uv[0][0] = q.uv[3][0] = 3.f / side;
    q.uv[0][1] = q.uv[1][1] = 1.f / side;
    q.uv[2][1] = q.uv[3][1] = 5.f / side;
    std::vector<BakedQuadGpu> quads{q};
    std::vector<std::vector<uint8_t>> layers{tile};
    trimBlockTextures(layers, quads, {}, 1);
    int x = (side - 3) / 2, y = (side - 4) / 2;
    check(quads[0].uv[0][0] * side == x + 3 && quads[0].uv[2][0] * side == x &&
          quads[0].uv[0][1] * side == y && quads[0].uv[2][1] * side == y + 4,
          "Preserve reversed UVs and texel scale");
    check(layers[0][index(0, 0)] == 1 && layers[0][index(side-1, side-1)] == 255 &&
          layers[0][index(x+1, y+1)] == 0, "Edge padding and transparent hole");
    layers[0] = tile;
    quads = {q, q};
    quads[1].uv[0][0] = quads[1].uv[0][1] = 1;
    trimBlockTextures(layers, quads, {}, 1);
    check(layers[0] == tile && quads[0].uv[0][0] == q.uv[0][0], "Shared silhouette");
    quads = {q};
    trimBlockTextures(layers, quads, {BlockRenderInfo{}}, 1);
    check(layers[0] == tile, "Shared cube layer");
    trimBlockTextures(layers, quads, {}, 0);
    check(layers[0] == tile, "Fluid layer");
  }
}

static void checkSectionSkips() {
  using namespace tuff::vkc;
  RaymarchWorldData w;
  w.dimSecX=35; w.dimSecY=19; w.dimSecZ=17;
  w.sectionGrid.resize(35*19*17);
  w.sectionGrid[0]=-2; // Uniform sections also block both skip levels.
  w.sectionGrid.back()=1;
  const auto masks=buildSectionSkips(w);
  check(masks.size()==9*5*5 && useSectionSkips(masks), "Partial macro grid");
  for (int y=0;y<5;++y) for (int z=0;z<5;++z) for (int x=0;x<9;++x) {
    const bool first=x==0 && y==0 && z==0;
    const bool last=x==8 && y==4 && z==4;
    const int expected=(first || last) ? 0 : (x<4 && y<4 && z<4 ? 3 : 15);
    check(masks[x+9*(z+5*y)]==expected, "Incorrect 64/256 occupancy");
  }
  check(!useSectionSkips({0,0,3}) && useSectionSkips({0,3}) &&
        useSectionSkips({0,0,15}), "DDA sparse scene selection");
}

static void checkModelBounds() {
  using namespace tuff::vkc;
  BakedQuadGpu planes[65]{};
  check(!bakeAxisPlanes(nullptr,0) && !bakeAxisPlanes(planes,1), "Empty or degenerate axis model");
  for (int i=0; i<65; ++i) {
    const int axis = i%3;
    auto& f = planes[i];
    f.meta = 0xabcd0807u;
    f.pos[1][(axis+1)%3] = f.pos[2][(axis+1)%3] = 1.f;
    f.pos[3][(axis+2)%3] = f.pos[2][(axis+2)%3] = axis==1 ? -.5f : .5f;
  }
  for (uint32_t count : {1u,3u,4u,32u,33u,64u,65u}) {
    bakeModelBounds(planes,count);
    const auto lo = planes[0].boundsMin, hi = planes[0].boundsMax;
    check(bakeAxisPlanes(planes,count), "Axis-aligned model rejected");
    check(planes[0].boundsMin==lo && planes[0].boundsMax==hi,"Overwritten model bounds");
    for (uint32_t i=0; i<count; ++i) {
      check(planes[i].meta==(0xabcd0807u | ((i%3)<<12)), "Wrong plane axis or overwritten material");
      auto upload = planes[i];
      packAxisPlane(upload);
      for (unsigned n=0; n<3; ++n)
        check(upload.pos[2][n]==(n==i%3 ? (n==1 ? -.5f : .5f) : 0.f), "Signed plane area");
    }
    if (count<4 || count>64) continue;
    for (unsigned i=0;i<((count+31)/32)*32;++i) {
      for (unsigned axis=0;axis<3;++axis) {
        const auto& f = planes[1+3*(i/32)+axis];
        const auto bit = 1u << (i%32);
        const bool present = i<count && (i%3)==axis;
        check(bool(f.boundsMin & bit)==(present && axis!=1) &&
              bool(f.boundsMax & bit)==(present && axis==1),
              "Incorrect axis face mask or overwritten material");
      }
    }
  }
  planes[2].pos[1][2] = planes[2].pos[2][2] = .000001f;
  check(!bakeAxisPlanes(planes,3), "Mixed model must use general intersection");
  BakedQuadGpu rotated{};
  rotated.pos[1][0]=.5f; rotated.pos[1][1]=.5f;
  rotated.pos[2][1]=1.f;
  rotated.pos[3][0]=-.5f; rotated.pos[3][1]=.5f;
  check(bakeAxisPlanes(&rotated,1) && ((rotated.meta>>12)&3u)==2,
        "In-plane rotation must keep the geometric plane");
  packAxisPlane(rotated);
  check(rotated.pos[2][2]==.5f, "In-plane rotation changed area");
  BakedQuadGpu faces[2]{};
  faces[0].pos[0][1] = -.03f;
  faces[0].pos[1][1] = .31f;
  faces[0].pos[3][1] = .38f;
  bakeModelBounds(faces, 1);
  check(((faces[0].boundsMin >> 10) & 1023u) == 508 &&
        ((faces[0].boundsMax >> 10) & 1023u) == 605,
        "DDA bounds must include the implied corner and round outwards");
  faces[1].pos[1][2] = 1.5f;
  bakeModelBounds(faces, 2);
  check((faces[0].boundsMax >> 20) == 704, "DDA bounds must include every face");
  faces[1].pos[1][0] = 5.f;
  bakeModelBounds(faces, 2);
  check(!(faces[0].boundsMin | faces[0].boundsMax), "Out-of-range models must bypass bounds");
  faces[1].pos[1][0] = std::numeric_limits<float>::quiet_NaN();
  bakeModelBounds(faces, 2);
  check(!(faces[0].boundsMin | faces[0].boundsMax), "Invalid bound must bypass early rejection");
  bakeModelBounds(nullptr, 0);
}

static void checkMediumMasks() {
  using namespace tuff::vkc;
  RaymarchWorldData world;
  world.dimSecX = 2; world.dimSecY = world.dimSecZ = 1;
  world.sectionGrid = {1, -2}; // Packed water against a uniform section.
  world.brickMeta = {{~0u, ~0u, 0, 4}};
  world.brickVoxels.resize(2048, 0x00010001);
  std::vector<BlockRenderInfo> blocks(6);
  blocks[1].meta = blocks[2].meta = RL_Water;
  blocks[1].fluidData = 8u << 12;
  blocks[2].fluidData = 2u << 12;
  blocks[3] = blocks[1];
  blocks[3].fluidData |= 1u << 16;
  blocks[4].meta = blocks[5].meta = packBlockMeta(RL_TranslucentCube,false,true,TM_None)
                                    | kBlockFlagStainedGlass;
  auto masks = buildMediumMasks(world,blocks);
  const uint64_t core = uint64_t(1) << 23; // (3,1,1) touches +X.
  check(masks.size()==2 && (masks[0].water & core) && (masks[1].water & (core>>3))
        && !(masks[0].water & 1), "Water halo across section boundary");
  world.sectionGrid[1] = -3;
  check(buildMediumMasks(world,blocks)[0].water & core, "Covered flowing water");
  for (int entry : {0,-4}) {
    world.sectionGrid[1] = entry;
    check(!(buildMediumMasks(world,blocks)[0].water & core), "Water surface or lava boundary skipped");
  }
  world.brickVoxels.assign(2048, 0x00040004);
  world.brickVoxels.back() = 0x00050004;
  masks = buildMediumMasks(world,blocks);
  check(masks[0].glass == (~uint64_t(0) >> 1) && !masks[0].water, "Mixed glass colors skipped");
}

// Inspect the actual SSBO layout, including the offset consumed by the vertex shader.
static auto unpack(const tuff::vkc::EntityInstanceStream& stream, size_t index) {
  using namespace tuff::vkc;
  check(index < stream.size(), "Placement out of range");
  const auto* data = static_cast<const std::byte*>(stream.data());
  EntityPlacement p;
  std::memcpy(&p, data + index * 16, sizeof(p));
  check(p.style >= stream.size() && (p.style-stream.size()) % 5 == 0 &&
        size_t(p.style) * 16 + 80 <= stream.byteSize(), "Invalid style offset");
  EntityStyle style;
  std::memcpy(&style, data + size_t(p.style) * 16, sizeof(style));
  return std::pair{p, style};
}

static void testInstanceStream() {
  using namespace tuff::vkc;
  EntityInstanceStream stream;
  stream.prepare(0, {});
  check(stream.empty() && !stream.byteSize(), "Nonempty instance stream");
  std::vector<EntityStyle> styles(2);
  styles[0].flags = 8;
  styles[1].columns[8] = -0.25f;
  styles[1].uvRect[1] = 0.75f;
  styles[1].tintRgba = 0x01020304;
  styles[1].texLayer = 123;
  styles[1].flags = 3;
  styles[1].w = 1;
  // Both unique styles and a heavily reused palette must use 16-byte placements.
  for (size_t count : {2u, 33u}) {
    stream.prepare(count, styles);
    check(stream.byteSize() == 16 * count + 160, "Unexpected instance layout");
    for (size_t i = count; i-- > 0;)
      stream.write(i, {float(i), -12.75f, 0.125f, uint32_t(i%2)});
    for (size_t i = 0; i < count; ++i) {
      const auto [p, style] = unpack(stream, i);
      check(p.x == float(i) && p.y == -12.75f && p.z == 0.125f &&
            std::memcmp(&style, &styles[i%2], sizeof(style)) == 0, "Placement or style changed");
    }
  }
  bool rejected = false;
  try { stream.prepare(UINT32_MAX / 16, styles); }
  catch (const std::length_error&) { rejected = true; }
  check(rejected, "Overflowing style table accepted");
}

static void testAssetCache(const std::filesystem::path& dir) {
  using namespace tuff::vkc;
  const auto first = dir / "variant_4.zip";
  const auto second = dir / "variant_12.zip";
  JarArchive jar;
  const std::string state = "assets/minecraft/blockstates/redstone_wire.json";
  const std::string model = "assets/minecraft/models/block/cache_wire.json";
  std::string text;
  check(!jar.open(dir / "variant_invalid.zip") || !jar.readEntryText(state, text),
        "Out-of-bounds local ZIP header accepted");
  check(jar.open(first), "Missing asset cache fixtures");
  auto read = [&](const std::string& key) {
    std::string data;
    for (int i=0; i<64; ++i)
      check(jar.readEntryText(key, data) && data.find("cache_wire")!=std::string::npos,
            "Concurrent mapped ZIP reads");
  };
  auto reader = std::async(std::launch::async, read, model);
  read(state);
  reader.get();
  check(!jar.open({}) && !jar.isOpen() && !jar.readEntryText(model, text),
        "Failed reopen exposed the old mapping");

  ModelBaker baker;
  auto sample = [&] {
    auto wire = [&](const char* power, const char* arm) {
      return baker.internBlockState("redstone_wire", {{"power",power},{"east",arm}});
    };
    const auto a=wire("0","none"), b=wire("15","none"), c=wire("0","side");
    check(a!=c, "Shared mesh collapsed distinct states");
    auto pack=baker.finalizeAssetPack();
    auto face = [&](uint16_t id) {
      const auto& info=pack.blockInfos.at(id);
      check(info.bakedQuadCount==1, "Missing wire geometry");
      return pack.bakedQuads.at(info.bakedQuadOffset);
    };
    const auto qa=face(a), qb=face(b), qc=face(c);
    check((qa.meta>>16)!=(qb.meta>>16), "Variant cache ignored redstone tint");
    check(!std::memcmp(&qa,&qc,sizeof(qa)), "Repeated variant changed the baked face");
    check(qa.texLayer<pack.blockTextures.layerCount, "Stale texture layer");
    return qa;
  };
  check(baker.init(first,{}), "First ZIP");
  const auto original=sample();
  baker.resetForNewWorld();
  baker.internBlockState("extra_cache_layer");
  check(sample().texLayer!=original.texLayer, "Variant survived an atlas reset");
  check(baker.init(second,{}), "Second ZIP");
  check(sample().pos[0][1]!=original.pos[0][1], "Variant survived a pack change");
}

static void testTextureScope(const std::filesystem::path& jarPath) {
  using namespace tuff::vkc;
  JarArchive jar;
  std::vector<uint8_t> png;
  check(jar.open(jarPath) && jar.readEntry("assets/minecraft/textures/block/stone.png", png),
        "Missing stone texture");
  auto decode = [&] {
    std::vector<uint8_t> pixels, scaled;
    uint32_t w = 0, h = 0;
    check(!decodePngNative(png.data(), 4, false, w, h, pixels), "Accepted a truncated PNG");
    check(decodePngNative(png.data(), png.size(), false, w, h, pixels) && w && h, "Native decode");
    check(decodePngToRgba(png.data(), png.size(), false, 8, 8, scaled) && scaled.size() == 256,
          "Scaled decode");
    return pixels;
  };
  // A new worker must release its MTA before the same thread can enter an STA.
  std::async(std::launch::async, [&] {
    const auto reference = decode();
    {
      TextureDecodeScope outer;
      check(outer.factory(), "Missing WIC factory");
      {
        TextureDecodeScope inner;
        check(inner.factory() == outer.factory(), "Nested load recreated WIC factory");
        check(decode() == reference, "Batched decode changed pixels");
      }
      check(decode() == reference, "Inner scope invalidated outer decode");
    }
    check(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED) == S_OK, "Load leaked COM state");
    struct Uninit { ~Uninit() { CoUninitialize(); } } cleanup;
    {
      TextureDecodeScope shell;
      check(decode() == reference, "STA decode changed pixels");
      auto worker = std::async(std::launch::async, decode);
      check(worker.get() == reference, "Concurrent worker decode changed pixels");
    }
    check(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED) == S_FALSE, "Caller lost its STA");
    CoUninitialize();
  }).get();
}

int wmain(int argc, wchar_t** argv) try {
  checkCpuDetailGrid();
  checkCpuGridRays();
  checkTextureBounds();
  checkModelBounds();
  checkSectionSkips();
  Camera cam;
  cam.pose.yaw = -Camera::pi / 2;
  cam.pose.pitch = 1;
  cam.move(1, 0, 0, 1);
  check(std::abs(cam.pose.z + 1.2) < 1e-6 && cam.pose.y == 0, "Horizontal travel / dt limit");
  cam.turn(100, -200);
  check(std::abs(cam.pose.z + 1.2) < 1e-6 && std::abs(cam.pose.pitch - 1.3f) < 1e-6 &&
        std::abs(cam.pose.yaw + Camera::pi / 2 - .15f) < 1e-6, "Mouse look");
  cam.wheel(1);
  check(cam.speed == 15, "Wheel speed");
  cam.move(1, 1, 1, .1);
  check(std::abs(cam.pose.y - 1.5/std::sqrt(3.0)) < 1e-6, "Diagonal speed");
  cam.wheel(-1);
  check(cam.speed == 12, "Reverse wheel");
  {
    Camera orbit;
    orbit.fit({-64,-10,0,133,200,350}, 1.5);
    auto pivot = [](Camera c) {
      c.translateView(0, 0, c.orbitDistance);
      return c.pose;
    };
    const auto center = pivot(orbit);
    const double radius = orbit.orbitDistance;
    orbit.orbit(225,100,600);
    orbit.zoom(5);
    check(std::abs(orbit.orbitDistance-radius*.5)<1e-6 && orbit.speed==12 && orbit.fov==45,
          "Orbit zoom");
    for (int i=0; i<240; ++i) orbit.orbit(17,(i%3 ? -7 : 16),600);
    orbit.zoom(-5);
    const auto after = pivot(orbit);
    check(std::hypot(after.x-center.x,after.y-center.y,after.z-center.z)<1e-6 &&
          std::abs(orbit.orbitDistance-radius)<1e-6, "Orbit pivot drift");
    orbit.zoom(1.e4);
    orbit.orbit(0,1.e6,600);
    check(orbit.orbitDistance>0 && std::abs(orbit.pose.pitch)<Camera::pi/2, "Orbit limits");
  }
  testInstanceStream();
  if (argc == 1) return 0;
  dda::RenderOptions opts;
  opts.schematicPath = argv[1];
  if (argc > 2) opts.clientJarPath = argv[2];
  if (argc > 3 && std::wstring_view(argv[3]) == L"--asset-cache") {
    testAssetCache(opts.schematicPath.parent_path());
    std::puts("PASS mapped ZIP, variant tint, atlas reset and resource reload");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--texture-scope") {
    testTextureScope(opts.clientJarPath);
    std::puts("PASS standalone, nested, STA and concurrent texture decoding");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--open-thumbnail") {
    opts.clientJarPath = std::filesystem::absolute(opts.clientJarPath);
    bool hit = thumb::lookup(opts.schematicPath, opts.clientJarPath).hit;
    ProjectionSession session;
    session.startLoad(opts);
    int last = 0;
    while (session.pending.wait_for(std::chrono::milliseconds(2)) != std::future_status::ready) {
      int percent = session.loadPercent.load();
      check(percent >= last && percent <= 100, "Invalid loading progress");
      last = percent;
    }
    session.finishLoad();
    check(session.loadPercent.load() == 100, "Incomplete loading progress");
    auto& projection=*session.scene;
    check(!session.afterPresent(),"Loading screen scheduled a thumbnail");
    Quality quality;
    projection.fitVisible(cam,16./9,quality);
    const auto* shown=projection.draw(cam,640,360,false,quality);
    check(shown && !projection.firstFrame.empty(),"Missing first preview");
    std::vector<uint8_t> reference(projection.firstFrame.size());
    tuff::vkc::composeBackground(projection.cfg,cam.view(projection.bounds),
                                 projection.firstFrame.data(),reference.data());
    for (size_t i=0;i<reference.size();++i)
      check(std::abs(int(reference[i])-int(shown[i]))<=1,"GPU background differs from captured foreground + CPU sky");
    bool clear=false,solid=false;
    for (size_t i=3;i<projection.firstFrame.size();i+=4) {
      check(shown[i]==255,"Uncomposited sky");
      clear |= projection.firstFrame[i]==0;
      solid |= projection.firstFrame[i]!=0;
    }
    check(clear && solid,"Invalid transparent foreground");
    check(thumb::lookup(opts.schematicPath,opts.clientJarPath).hit==hit,"Thumbnail before present");
    projection.previewUploaded=true;
    check(session.afterPresent(),"Cannot schedule background thumbnail");
    check(!session.afterPresent(),"Duplicate thumbnail worker");
    session.thumbnails.front().get();
    auto image=thumb::lookup(opts.schematicPath,opts.clientJarPath);
    check(image.hit && image.rgba.size()==thumb::size*thumb::size*4,"Missing background thumbnail");
    std::cout << (hit ? "cache hit  " : "generated  ") << tuff::vkc::utf8FromWide(image.png.wstring()) << "\n";
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--inspect") {
    dda::Scene parsed;
    dda::RenderResult result;
    std::string error;
    if (!dda::loadScene(opts,parsed,result,error,true)) throw std::runtime_error(error);
    auto& details = parsed.details;
    uint64_t triangles=0, largest=0;
    const size_t signsBegin = size_t(details.entityBatchCount) + details.blockBatchCount;
    check(signsBegin <= details.batches.size(), "Invalid visibility ranges");
    for (size_t n = 0; n < details.batches.size(); ++n) {
      const auto& batch = details.batches[n];
      if (n && n != details.entityBatchCount && n != signsBegin)
        check(details.batches[n-1].templateId < batch.templateId, "Template order or duplicate batch");
      const auto& tpl=details.templates.at(batch.templateId);
      if (n >= details.entityBatchCount && n < signsBegin)
        std::cout << "Raster block " << tpl.debugName << " " << batch.instanceCount << "\n";
      auto count = uint64_t(tpl.indexCount/3)*batch.instanceCount;
      triangles += count;
      largest = std::max(largest,count);
      check(uint64_t(batch.firstInstance)+batch.instanceCount <= details.instances.size(),"Invalid instance range");
      uint32_t lastLayer = 0;
      for (size_t i = 0; i < batch.instanceCount; ++i) {
        const auto [pos, style] = unpack(details.instances, batch.firstInstance + i);
        check(bool(style.flags & 8u) == (n >= signsBegin), "Instance in wrong visibility range");
        check(style.texLayer >= lastLayer, "Texture layer order");
        lastLayer = style.texLayer;
      }
      check(uint64_t(tpl.indexOffset)+tpl.indexCount <= details.indices.size(),"Invalid index range");
      for (uint32_t i=0; i<tpl.indexCount; ++i)
        check(uint64_t(tpl.vertexOffset)+details.indices[tpl.indexOffset+i] < details.vertices.size(),"Invalid vertex");
    }
    for (size_t i = 0; i < details.instances.size(); ++i) {
      const auto [pos, inst] = unpack(details.instances, i);
      for (float v : {pos.x,pos.y,pos.z,inst.w}) check(std::isfinite(v),"Invalid entity placement");
      for (float v : inst.columns) check(std::isfinite(v),"Invalid entity transform");
      check(inst.texLayer < ((inst.flags&4u) ? parsed.assets.blockTextures.layerCount : details.texAtlas.layerCount),
            "Invalid instance texture");
    }
    std::printf("Size %dx%dx%d, triangles %llu, largest batch %llu, atlas layers %u\n",
      result.sizeX,result.sizeY,result.sizeZ,triangles,largest,parsed.assets.blockTextures.layerCount);
    return 0;
  }
  if (argc > 4 && std::wstring_view(argv[3]) == L"--switch-scenes") {
    ProjectionSession session;
    Quality quality;
    quality.motionPercent=100;
    auto draw = [&]() {
      Camera camera;
      camera.fit(session.scene->bounds,16.0/9);
      auto* pixels=session.scene->draw(camera,960,540,true,quality);
      return std::vector<uint8_t>(pixels,pixels+960*540*4);
    };
    auto other=opts;
    other.schematicPath=argv[4];
    session.startLoad(opts);
    session.finishLoad();
    auto first=draw();
    session.startLoad(other);
    check(first==draw(),"Active scene changed during upload");
    session.finishLoad();
    auto second=draw();
    check(first!=second,"Scene switch retained previous image");
    session.startLoad(opts);
    check(second==draw(),"Overlapping load changed second image");
    session.finishLoad();
    check(first==draw(),"Returning to the original scene changed pixels");
    std::puts("PASS concurrent projection switch and pixel identity");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--lazy-device") {
    Projection plain(opts);
    check(!plain.gpu.rayQueryEnabled(),"Ordinary scene enabled RT extensions");
    check(plain.stats.rayQueryAvailable,"Test requires a ray-query capable GPU");
    Camera camera;
    camera.fit(plain.bounds,16.0/9);
    Quality q;
    q.denoise=false;
    q.motionPercent=q.pathMotionPercent=100;
    auto draw=[&] {
      auto* pixels=plain.draw(camera,320,180,true,q);
      return std::vector<uint8_t>(pixels,pixels+size_t(plain.cfg.width)*plain.cfg.height*4);
    };
    const auto first=draw();
    q.rayTracing=true;
    draw();
    check(!plain.gpu.rayQueryEnabled(),"Software tracing enabled RT extensions");
    q.hardwareRT=true;
    draw();
    check(plain.gpu.rayQueryEnabled() && plain.gpu.rayTracingReady(true),"Missing lazy hardware path");
    q.hardwareRT=q.rayTracing=false;
    check(first==draw(),"Device switch changed ordinary DDA image");
    Projection next(opts);
    check(!next.gpu.rayQueryEnabled(),"RT leaked into a new ordinary scene");
    std::puts("PASS lazy RT device, software path, hardware path, preview restoration");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--recover") {
    ProjectionSession session;
    session.startLoad(opts);
    session.finishLoad();
    cam = {};
    cam.fit(session.scene->bounds,16.0/9);
    cam.turn(42,-22);
    Quality quality;
    auto render = [&]() {
      auto* data = session.scene->draw(cam,960,540,false,quality);
      return std::vector<uint8_t>(data,data+960*540*4);
    };
    const auto before = render();
    const auto original = session.scene->filename;
    // Exercise the same error handler without hanging or resetting the physical adapter.
    try {
      renderFailure("DDA vkWaitForFences failed: VK_ERROR_DEVICE_LOST (-4)");
    } catch (const DeviceLost&) {
      check(session.recover(), "Automatic recovery did not start");
    }
    check(session.paused && session.pending.valid() && session.scene->filename==original,
          "Lost scene while reloading");
    session.finishLoad();
    check(!session.paused && session.scene->cfg.smallerSubmissions, "Recovery workload");
    const auto after = render();
    check(before==after,"Changed view after recovery");
    check(!session.recover() && session.paused && !session.pending.valid(), "Repeated automatic reset");
    check(session.recover(true), "Manual retry failed");
    session.finishLoad();
    check(render()==before, "Manual retry changed pixels");
    std::puts("PASS synthetic device loss, actual device rebuild, pixel match, retry limit and manual retry");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--region-entities") {
    using namespace tuff::vkc;
    ModelBaker baker;
    check(baker.init(opts.clientJarPath, {}), "Cannot open test assets");
    RaymarchWorldData world;
    StreamingLitematicMeta meta;
    const auto dir = opts.schematicPath.parent_path();
    std::string error;
    for (auto name : {"region_forward.litematic", "region_reverse.litematic"}) {
      LoadedSchematic full;
      if (!loadSchematicFile(dir / name, baker, full, error) ||
          !loadLitematicStreamingToRaymarch(dir / name, baker, 0, world, meta, error, true, 2))
        throw std::runtime_error(error);
      auto verify = [](const auto& data) {
        check(data.entities.size() == 4 && data.signs.size() == 1, "Missing region details");
        const auto& sign = data.signs.front();
        check(sign.x == 1 && sign.y == 0 && sign.z == 0, "Block entity must use minimum corner");
        for (int i = 0; i < 4; ++i) {
          const auto& e = data.entities[i];
          check(e.facing == i && e.x == 2 + i * 4 && e.y == 2.5 && e.z == 3.03125,
                "Entity must use selection origin");
        }
      };
      verify(full);
      verify(meta);
    }
    auto assets = baker.finalizeAssetPack();
    const auto mesh = buildEntityRenderScene(meta.entities, {}, RaymarchWorldData{}, baker, assets, 0, 0, 0);
    unsigned seen = 0;
    for (size_t n = 0; n < mesh.instances.size(); ++n) {
      const auto [pos, style] = unpack(mesh.instances, n);
      const auto* m = style.columns;
      if (std::abs(m[5] - 1) < 1e-5) continue; // The tiled backs use unit transforms.
      constexpr int nx[] = {0,-1,0,1}, nz[] = {1,0,-1,0};
      const int i = (int(pos.x) - 2) / 4;
      check(i >= 0 && i < 4 && pos.x == 2 + 4*i && pos.y == 2.5 && pos.z == 3.03125,
            "Painting center");
      check(std::abs(m[8]-nx[i]) < 1e-5 && std::abs(m[10]-nz[i]) < 1e-5 &&
            std::abs(m[0]-4*nz[i]) < 1e-5 && std::abs(m[2]+4*nx[i]) < 1e-5 && std::abs(m[5] - 3) < 1e-5,
            "Painting orientation and 4x3 dimensions");
      seen |= 1u << i;
    }
    check(seen == 15 && mesh.instances.size() == 8, "Painting front and back count");
    std::puts("PASS both region loaders, reversed axes, sign anchor and four painting directions");
    return 0;
  }
  if (argc > 3 && (std::wstring_view(argv[3]) == L"--block-entities" ||
                   std::wstring_view(argv[3]) == L"--block-entities-cpu")) {
    if (std::wstring_view(argv[3]) == L"--block-entities-cpu") opts.backend=dda::Backend::Cpu;
    using namespace tuff::vkc;
    ModelBaker baker;
    check(baker.init(opts.clientJarPath, {}), "Cannot open test assets");
    const auto bell = baker.internBlockState("bell", {{"attachment","floor"},{"facing","south"},{"powered","false"}});
    const auto wet = baker.internBlockState("conduit", {{"waterlogged","true"}});
    check(baker.detailBaked(bell) && baker.blockInfoOf(bell).bakedQuadCount > 12, "Bell body or support missing");
    check(baker.detailBaked(wet) && (baker.blockInfoOf(wet).meta & kBlockFlagWaterlogged) &&
          baker.blockInfoOf(wet).bakedQuadCount == 6, "Waterlogged conduit missing");
    for (int r=0; r<16; ++r) {
      for (const auto* id : {"skeleton_skull","wither_skeleton_skull","creeper_head","player_head","zombie_head"}) {
        const auto sid = baker.internBlockState(id, {{"rotation",std::to_string(r)}});
        check(baker.detailBaked(sid) && baker.blockInfoOf(sid).bakedQuadCount >= 6, "Missing rotated DDA head");
      }
    }
    for (auto facing : {"east","west","south","north"}) {
      const auto sid = baker.internBlockState("skeleton_wall_skull", {{"facing",facing}});
      check(baker.detailBaked(sid), "Wall skull not baked");
    }
    check(!hasAnyInstancedBlock(baker), "Duplicate raster geometry for baked models");
    for (auto id : {"oak_sign","oak_hanging_sign","red_banner","dragon_head","decorated_pot","end_gateway","end_portal"})
      check(!baker.detailBaked(baker.internBlockState(id)), "Unexpected DDA model");
    const auto pot = baker.internBlockState("decorated_pot", {{"waterlogged","true"}});
    baker.bakePlainPotSides();
    check(baker.potSidesBaked(pot) && baker.blockInfoOf(pot).bakedQuadCount==4 &&
          (baker.blockInfoOf(pot).meta & kBlockFlagWaterlogged), "Missing plain pot sides or water");
    const auto pack = baker.finalizeAssetPack();
    check(pack.blockInfos[wet].meta & kBlockFlagAxisModel, "Waterlogged conduit missed axis path");
    check(pack.blockInfos[wet].meta & kBlockFlagWaterlogged, "Axis tag overwrote water");
    check(pack.bakedQuads[pack.blockInfos[wet].bakedQuadOffset].boundsMin != 0,
          "Missing bounds for late-bound detail model");
    const auto repeated = baker.finalizeAssetPack();
    check(pack.bakedQuads.size() == repeated.bakedQuads.size() &&
          std::memcmp(pack.bakedQuads.data(), repeated.bakedQuads.data(),
                      pack.bakedQuads.size()*sizeof(BakedQuadGpu)) == 0 &&
          pack.blockTextures.mips == repeated.blockTextures.mips, "Cumulative texture repack");
    for (uint32_t sid=0; sid<pack.blockInfos.size(); ++sid) {
      if (!baker.detailBaked(sid) && !baker.potSidesBaked(sid)) continue;
      const auto& info = pack.blockInfos[sid];
      for (uint32_t j=0; j<info.bakedQuadCount; ++j) {
        const auto& q = pack.bakedQuads.at(info.bakedQuadOffset+j);
        check(q.texLayer < pack.blockTextures.layerCount, "Invalid detail texture");
        for (const auto& point : q.pos)
          for (float coord : point) check(coord>=0 && coord<=1, "Detail escaped voxel");
        for (const auto& uv : q.uv)
          for (float coord : uv) check(coord>=0 && coord<=1, "Detail escaped tile");
      }
    }
    baker.resetForNewWorld();
    check(!baker.detailBaked(bell), "Stale baked model after reset");
    const auto dir = opts.schematicPath.parent_path();
    cam.pose = {4., 4.5, 11.5, -Camera::pi / 2, -.245f};
    using Image = std::vector<uint8_t>;
    auto render = [&](const std::string& name, bool fixed = false) {
      opts.schematicPath = dir / ("be_" + name + ".nbt");
      Projection scene(opts);
      auto frame = scene.cfg;
      Quality{}.apply(frame);
      frame.width = 640; frame.height = 360; frame.ssaa = 1;
      auto view = cam.view(scene.bounds);
      view.orthographic = true;
      view.orthoHalfHeight = 2.25f;
      auto draw = [&] {
        tuff::vkc::HeadlessSnapshotStats stats;
        const uint8_t* pixels = nullptr;
        std::string error;
        if (!scene.drawFrame(frame, view, stats, error, &pixels)) renderFailure(error);
        return Image(pixels, pixels + 640 * 360 * 4);
      };
      auto image = draw();
      if (fixed) {
        frame.showEntities = frame.showSigns = false;
        check(image == draw(), "entity or sign switch hid a fixed block");
      }
      return image;
    };
    check(render("chestsouth") != render("trapped_chestsouth"), "trap missing from front");
    check(render("chestnorth") == render("trapped_chestnorth"), "trap on rear face");
    check(render("glass_cart")!=render("cart"),"Missing translucent minecart load");
    const auto hopper = render("hopper");
    check(hopper == render("custom"), "hopper cart must display the default block at offset 1");
    check(hopper != render("cart") && hopper != render("raised"), "missing cart load or offset");
    const auto empty = render("empty"), plain = render("plain", true), decorated = render("decorated", true);
    auto changed = [](const Image& a, const Image& b, int x) {
      int count = 0;
      for (int row = 0; row < 360; ++row)
        for (int col = x * 80 + 1; col < x * 80 + 79; ++col) {
          auto p = (row * 640 + col) * 4;
          if (!std::equal(a.begin() + p, a.begin() + p + 3, b.begin() + p)) ++count;
        }
      return count;
    };
    for (int x = 0; x < 7; ++x) check(changed(empty, plain, x) > 100, "missing block model");
    check(changed(plain, decorated, 1) > 100, "missing banner pattern");
    check(changed(plain, decorated, 2) > 100, "missing pot sherd");
    const auto signA = render("sign_AAAA"), signB = render("sign_BBBB");
    check(changed(signA, signB, 2) == 0 && changed(signA, signB, 5) > 0,
          "Signs sharing a block state must retain their own text");
    if (opts.backend==dda::Backend::Cpu) {
      const auto few=render("sign_few");
      check(few!=signB, "Missing rotated sign in CPU grid fixture");
      check(few==render("sign_spaced"), "CPU detail grid differs from the sign BVH");
      check(few==render("sign_many"), "Packed sign fallback changed visible geometry");
    }
    std::puts("PASS chest UV, minecart block and offset, fixed models, patterns and visibility");
    return 0;
  }
  if (argc > 3 && (std::wstring_view(argv[3]) == L"--displays" ||
                   std::wstring_view(argv[3]) == L"--displays-rt")) {
    checkDisplayFaces();
    const bool hardware=std::wstring_view(argv[3]) == L"--displays-rt";
    const auto dir=opts.schematicPath.parent_path();
    cam.fov=34;
    Quality q;
    q.background=Quality::Transparent;
    auto sample=[&](const std::string& name) {
      opts.schematicPath=dir/("display_"+name+".nbt");
      Projection scene(opts);
      auto center=[&](bool visible) {
        q.entities=visible;
        auto pixel=scene.draw(cam,321,181,false,q,false)+(90*321+160)*4;
        return std::array<int,4>{pixel[0],pixel[1],pixel[2],pixel[3]};
      };
      auto pixel=center(true);
      if (opts.entityHardwareRT) check(scene.stats.entityHardwareRT,"Display bypassed Ray Query");
      if (opts.rasterDisplays && name=="matrix")
        check(scene.stats.entityTriangles==12,"Raster test bypassed instanced draw");
      auto off=center(false);
      if (name=="wall" || name=="stack_wall") check(pixel==off && off[3]==255,"Display should be behind opaque wall");
      else check(off[3]==0,"Display ignored visibility toggle");
      return pixel;
    };
    for (bool raster : {false,true}) {
      if (hardware && raster) continue;
      cam.pose={-4,2.46,3.07,0,0};
      opts.rasterDisplays=raster;
      opts.entityHardwareRT=hardware;
      auto single=sample("matrix");
      check(single[0]>single[1] && single[3]>0 && single[3]<255,"Missing translucent display");
      check(single==sample("compound"),"Display quaternion order or scale");
      auto pair=sample("pair");
      check(std::abs(pair[3]-(255-(255-single[3])*(255-single[3])/255.))<1.5,"Display alpha composition");
      check(pair==sample("overlap"),"Overlapping display traversal");
      sample("wall");
      auto checkLocal=[&](const char* reference) {
        const auto expected=sample(reference);
        check(sample("local")==expected && sample("local_shuffled")==expected,
              "Overlapping subtree changed colour order or lost pending siblings");
      };
      if (!raster) {
        checkLocal("local_reference");
        if (!hardware) {
          auto ordered=sample("batch_order");
          check(ordered==sample("batch_ties"),"Equal-depth hits lost or reordered across batches");
          check(ordered!=sample("batch_eight"),"Missing second batch of transparent faces");
          auto nested=sample("nested");
          check(nested[3]>=250 && nested==sample("nested_reverse"),"Nested face order or opacity");
          auto shear=sample("shear_pair");
          check(std::abs(int(shear[3])-int(pair[3]))<=1,"Sheared faces lost or double counted");
        }
      }
      auto stack=sample("stack");
      check(stack[3]>=253 && stack[0]>stack[1],"Missing near layers in glass stack");
      sample("stack_wall");
      auto sparse=sample("sparse");
      for (int i=0;i<4;++i) check(std::abs(sparse[i]-single[i])<=3,"Sparse glass alpha or colour");
      auto colors=sample("colors");
      check(colors==sample("colors_reverse"),"Glass sorted in file order");
      auto opaque=sample("opaque");
      check(opaque==sample("stack_hidden"),"Glass stack visible behind opaque entity");
      check(opaque==sample("hidden"),"Glass visible behind opaque entity");
      auto mixed=sample("mixed");
      check(mixed[3]==255 && mixed!=opaque,"Glass missing in front of opaque entity");
      cam.pose={8,2.46,3.07,Camera::pi,0};
      if (!raster) checkLocal("local_back");
      auto back=sample("stack");
      check(back[3]>=253 && back[0]<stack[0] && back[2]>stack[2],"Reversed glass stack order");
      auto reverse=sample("colors");
      check(reverse==sample("colors_reverse") && reverse[0]<colors[0] && reverse[2]>colors[2],
            "Glass order did not follow camera");
      // The second sheet is farther along X but nearer when sorting by
      // projected centre alone. Both centre rays sample flat interior texels.
      cam.pose={-4,2.46,-.5,float(std::atan(.5)),0};
      auto shifted=sample("shifted");
      auto aligned=sample("aligned");
      check(shifted==aligned,"Lateral shift changed parallel glass order");
    }
    std::puts("PASS display transforms, raster and accelerated alpha, order and depth");
    return 0;
  }
  if (argc > 3 && (std::wstring_view(argv[3]) == L"--entity-rays" ||
                   std::wstring_view(argv[3]) == L"--entity-rt")) {
    const bool hardware=std::wstring_view(argv[3]) == L"--entity-rt";
    const auto dir=opts.schematicPath.parent_path();
    check(opts.rasterDisplays,"Entity rasterization is the default");
    using Image=std::vector<uint8_t>;
    Quality q;
    q.background=Quality::Transparent;
    auto compare=[&](const char* file, auto pose, bool tagged) {
      opts.schematicPath=dir/file;
      cam.pose=pose;
      Image reference;
      for (bool raster : {true,false}) {
        opts.rasterDisplays=raster;
        opts.entityHardwareRT=hardware && !raster;
        Projection scene(opts);
        check(!scene.entityRasterFallback,"Unexpected software BVH fallback");
        auto draw=[&](bool visible) {
          q.entities=visible;
          auto* p=scene.draw(cam,800,500,false,q,false);
          return Image(p,p+800*500*4);
        };
        auto frame=draw(true);
        check(scene.stats.entityHardwareRT==opts.entityHardwareRT,"Unexpected entity hardware mode");
        check((scene.stats.entityBvhInstances!=0)==!raster,"Entity BVH was bypassed");
        if (!tagged) check((scene.stats.entityTriangles>0)==raster,"Duplicate raster draw");
        check(!scene.stats.reusedEntities && frame!=draw(false),"Visibility or stale cache");
        check(scene.stats.entityBvhInstances==0,"Hidden entity BVH still active");
        check(draw(true)==frame,"Visibility toggle changed image");
        if (raster) { reference=std::move(frame); continue; }
        size_t coverage=0, different=0;
        for (size_t i=0;i<frame.size();i+=4) {
          if (reference[i+3]) ++coverage;
          if (std::abs(int(frame[i+3])-reference[i+3])>48 ||
              (frame[i+3] && reference[i+3] &&
               std::max({std::abs(int(frame[i])-reference[i]),std::abs(int(frame[i+1])-reference[i+1]),
                         std::abs(int(frame[i+2])-reference[i+2])})>40)) ++different;
        }
        std::printf("BVH %s: %zu of %zu covered pixels differ beyond tolerance\n",file,different,coverage);
        check(coverage>500 && different<coverage/40+30,"Entity silhouette or material mismatch");
      }
    };
    using Pose=decltype(cam.pose);
    compare("ray_mobs.nbt",Pose{10.7696,3.1428,5.07655,-2.35619f,-.471239f},false);
    compare("be_glass_cart.nbt",Pose{10.5228,4.19768,9.76681,-2.35619f,-.471239f},false);
    compare("mixed.nbt",Pose{5.35186,2.59232,3.95848,-2.35619f,-.471239f},true);
    std::puts("PASS ordinary and translucent entity BVH, materials, signs and visibility");
    return 0;
  }
  if (argc > 3 && (std::wstring_view(argv[3]) == L"--occlusion" ||
                   std::wstring_view(argv[3]) == L"--occlusion-cpu" ||
                   std::wstring_view(argv[3]) == L"--occlusion-bvh" ||
                   std::wstring_view(argv[3]) == L"--occlusion-rt")) {
    if (std::wstring_view(argv[3])==L"--occlusion-cpu") opts.backend=dda::Backend::Cpu;
    opts.entityHardwareRT=std::wstring_view(argv[3])==L"--occlusion-rt";
    opts.rasterDisplays=std::wstring_view(argv[3])==L"--occlusion";
    // Use 26.1 assets. The fallback pack may not include both glass colors.
    const auto dir=opts.schematicPath.parent_path();
    cam.pose={-4,1.52,3.5,0,0};
    cam.fov=34;
    using Image=std::vector<uint8_t>;
    auto render=[&](const std::string& name) {
      opts.schematicPath=dir/("occlusion_"+name+".nbt");
      Projection scene(opts);
      std::vector<Image> frames;
      for (bool ortho : {false,true}) for (unsigned aa : {1u,2u,4u}) {
        auto frame=scene.cfg;
        Quality{}.apply(frame);
        frame.width=640;frame.height=360;frame.ssaa=aa;
        auto view=cam.view(scene.bounds);
        view.orthographic=ortho;
        view.orthoHalfHeight=2.3f;
        auto draw=[&]() {
          tuff::vkc::HeadlessSnapshotStats stats;
          const uint8_t* pixels=nullptr;
          std::string error;
          if (!scene.drawFrame(frame,view,stats,error,&pixels)) renderFailure(error);
          check(stats.entityHardwareRT==(opts.entityHardwareRT && frame.showEntities),"Wrong occlusion RT mode");
          if (!scene.onCpu() && !opts.rasterDisplays && frame.showEntities)
            check(stats.entityBvhInstances>0,"Occlusion test bypassed the BVH");
          return Image(pixels,pixels+640*360*4);
        };
        frames.push_back(draw());
        frame.showEntities=false;
        const bool hidden=name=="wall";
        check((draw()==frames.back())==hidden,"wall visibility or hidden entity changed sampling");
      }
      return frames;
    };
    auto sameTorso=[](const Image& a,const Image& b) {
      for (int y=160;y<183;++y) {
        int offset=(y*640+300)*4;
        if (!std::equal(a.begin()+offset,a.begin()+offset+38*4,b.begin()+offset)) return false;
      }
      return true;
    };
    const auto plain=render("plain");
    for (std::string name : {"plain","red","water"}) {
      auto front=name=="plain" ? plain : render(name);
      auto rear=render(name+"_rear");
      for (size_t i=0;i<front.size();++i) {
        check(front[i]!=rear[i],"rear pane missing from background");
        check(sameTorso(front[i],rear[i]),"rear pane leaked onto entity");
        if (name!="plain") check(!sameTorso(front[i],plain[i]),"front medium missing on entity");
      }
    }
    render("wall");
    std::puts("PASS glass, water and opaque wall, perspective/ortho, 1/4/16 spp");
    return 0;
  }
  if (argc>3 && std::wstring_view(argv[3])==L"--display-groups") {
    const auto dir=opts.schematicPath.parent_path();
    opts.rasterDisplays=false;
    Quality q;
    q.background=Quality::Transparent;
    q.denoise=false;
    cam.fov=34;
    for (bool opaque : {false,true}) {
      opts.schematicPath=dir/(opaque ? "display_groups_opaque.nbt" : "display_groups.nbt");
      opts.entityHardwareRT=false;
      Projection reference(opts);
      opts.entityHardwareRT=true;
      Projection query(opts);
      check(query.stats.displayRayGroups==2,"Did not build two disjoint groups");
      q.motionAA=true;
      std::array<int,3> forward{};
      for (int mode=0;mode<6;++mode) {
        cam.pose={-4,2.46,3.07,0,0};
        if (mode==1) cam.pose={8,2.46,3.07,Camera::pi,0};
        q.rayTracing=mode==3 || mode==4;
        q.hardwareRT=mode==4;
        q.entities=mode!=5;
        auto render=[&](Projection& p) {
          auto* rgba=p.draw(cam,321,181,mode==2,q,false);
          if (mode!=2 && !q.rayTracing && q.entities && !opaque) {
            auto* pixel=rgba+(90*321+160)*4;
            check(pixel[3]>140 && pixel[3]<200,"Missing contribution from second group");
            // Pink also contains blue. Compare each channel against the
            // reversed view rather than assuming which channel dominates.
            std::printf("group view %d RGBA %d %d %d %d\n",mode,pixel[0],pixel[1],pixel[2],pixel[3]);
            if (mode==0) forward={pixel[0],pixel[1],pixel[2]};
            else check(pixel[0]<forward[0] && pixel[2]>forward[2],"Wrong display group order");
          }
          return std::vector<uint8_t>(rgba,rgba+size_t(p.cfg.width)*p.cfg.height*4);
        };
        auto sw=render(reference);
        auto rt=render(query);
        check(query.stats.displayRayGroups==(q.entities ? 2u : 0u),"Wrong display RT state");
        check(sw==rt,"Display group colour, depth or visibility mismatch");
      }
    }
    std::puts("PASS grouped displays, reverse view, visibility, opaque entities, DDA and path tracing");
    return 0;
  }
  if (argc>3 && std::wstring_view(argv[3])==L"--rt-both") {
    opts.rasterDisplays=false;
    opts.entityHardwareRT=true;
    Projection both(opts);
    cam.fit(both.bounds,16.0/9);
    Quality q;
    q.denoise=false;
    bool prepared=false;
    for (bool blocks : {false,true,false}) {
      prepared |= blocks;
      q.rayTracing=q.hardwareRT=blocks;
      both.draw(cam,640,360,false,q,false);
      check(both.stats.entityHardwareRT && both.gpu.rayTracingReady(true)==prepared,
            "Entity and block hardware acceleration conflict");
    }
    std::puts("PASS entity Ray Query with and without hardware block tracing");
    return 0;
  }
  if (argc>3 && std::wstring_view(argv[3])==L"--cpu-render") {
    opts.backend=dda::Backend::Cpu;
    Projection cpu(opts);
    Quality q;
    q.background=Quality::Transparent;
    cam.fitVisible(cpu.bounds,1.5,[&](const auto& view,int w,int h) {
      auto frame=cpu.cfg;
      q.apply(frame);
      frame.width=w; frame.height=h;
      const uint8_t* pixels=nullptr;
      std::string error;
      if (!cpu.drawFrame(frame,view,cpu.stats,error,&pixels)) renderFailure(error);
      return pixels;
    });
    auto render=[&] {
      auto p=cpu.draw(cam,480,320,false,q);
      return std::vector<uint8_t>(p,p+480*320*4);
    };
    const auto first=render();
    check(cpu.cpuThreads && !cpu.stats.vramUsedMB,"Expected CPU-only frame");
    q.entities=false;
    check(render()!=first,"Missing entity geometry");
    q.entities=true;
    q.signs=false;
    check(render()!=first,"Missing sign geometry");
    q.signs=true;
    ExportProgress progress;
    check(exportPng(cpu,cam,q,{481,321,1},L"cpu-export.png",progress),"CPU export");
    check(first==render(),"CPU preview changed after export");
    progress.cancel=true;
    check(!exportPng(cpu,cam,q,{481,321,1},L"cpu-export.png",progress),"CPU cancellation");
    std::puts("PASS CPU preview, details, export, restore and cancellation");
    return 0;
  }
  Projection scene(opts);
  cam = {};
  cam.fit(scene.bounds, 16.0/9);
  Quality quality;
  quality.adaptiveDdaBatch=quality.adaptivePathBatch=false; // fixed samples per draw for reference tests
  check(quality.samples == 64, "Unexpected viewer defaults");
  if (argc > 3 && std::wstring_view(argv[3]) == L"--submissions") {
    using namespace tuff::vkc;
    auto frame = scene.cfg;
    quality.apply(frame);
    frame.width = 1919; frame.height = 1079; frame.ssaa = 2;
    const auto view = cam.view(scene.bounds);
    const uint8_t* pixels = nullptr;
    std::string error;
    HeadlessSnapshotStats small, normal;
    frame.smallerSubmissions = true;
    if (!scene.gpu.draw(frame,view,small,error,&pixels)) renderFailure(error);
    std::vector<uint8_t> expected(pixels, pixels + size_t(frame.width) * frame.height * 4);
    frame.smallerSubmissions = false;
    if (!scene.gpu.draw(frame,view,normal,error,&pixels)) renderFailure(error);
    check(normal.entityTriangles == small.entityTriangles &&
          normal.entitySubmits <= small.entitySubmits && normal.computeSubmits < small.computeSubmits,
          "Submission batching changed geometry or increased work");
    check(std::equal(expected.begin(),expected.end(),pixels), "Submission boundaries changed coverage");
    std::printf("PASS GPU submissions (geometry %u -> %u, DDA %u -> %u), %llu triangles\n",
                small.entitySubmits, normal.entitySubmits, small.computeSubmits,
                normal.computeSubmits, normal.entityTriangles);
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--framing") {
    quality.background = Quality::Transparent;
    for (auto [w,h] : {std::pair{640,360}, {360,640}, {512,512}}) {
      scene.fitVisible(cam, double(w)/h, quality);
      auto p = scene.draw(cam,w,h,false,quality);
      int l=w,r=0,t=h,b=0;
      for(int y=0; y<h; ++y) for(int x=0; x<w; ++x) {
        if (!p[(y*w+x)*4+3]) continue;
        l=std::min(l,x); r=std::max(r,x+1);
        t=std::min(t,y); b=std::max(b,y+1);
      }
      double cover=std::max(double(r-l)/w,double(b-t)/h);
      std::printf("%dx%d  coverage %.1f%%  margins %d %d %d %d\n",w,h,100*cover,l,t,w-r,h-b);
      check(cover>=.85 && l>0 && t>0 && r<w && b<h, "framing too far or clipped");
    }
    return 0;
  }
  auto snapshot = [&](const wchar_t* output, bool accumulate) {
    const auto* pixels = scene.draw(cam, 1280, 720, false, quality, accumulate);
    const auto w = scene.cfg.width, h = scene.cfg.height;
    tuff::vkc::StreamingImageWriter image;
    check(image.begin(output, w, h) && image.writeBandRgba(pixels, h) && image.finish(), "Save PNG");
    return std::vector<uint8_t>(pixels, pixels + size_t(w)*h*4);
  };
  if (argc>3 && (std::wstring_view(argv[3])==L"--stained-glass" ||
                 std::wstring_view(argv[3])==L"--water-transmission")) {
    using namespace tuff::vkc;
    ModelBaker baker;
    check(baker.init(opts.clientJarPath, {}), "Cannot open test assets");
    for (auto color : {"white","orange","magenta","light_blue","yellow","lime","pink","gray",
                       "light_gray","cyan","purple","blue","brown","green","red","black"}) {
      const auto sid = baker.internBlockState(std::string(color)+"_stained_glass");
      const auto& info = baker.blockInfoOf(sid);
      check(info.meta == (packBlockMeta(RL_TranslucentCube,false,true,TM_None) | kBlockFlagStainedGlass)
            && !info.bakedQuadCount, "Stained glass cube classification");
    }
    const auto pane = baker.internBlockState("yellow_stained_glass_pane",
        {{"east","true"},{"west","true"},{"north","false"},{"south","false"},{"waterlogged","true"}});
    for (auto sid : {pane, baker.internBlockState("glass"), baker.internBlockState("ice")})
      check(!(baker.blockInfoOf(sid).meta & kBlockFlagStainedGlass), "Unrelated glass absorption");
    checkMediumMasks();
    // stained_box.nbt and water_box.nbt: a horizontal center ray travels 12 blocks.
    cam.pose = {6.,6.,24.,-Camera::pi/2,0.f};
    quality.background = Quality::Transparent;
    quality.volumetricTranslucent = true;
    auto transmitted = [&](float percent) {
      quality.mediumTransmissionPercent = percent;
      const auto* pixels = scene.draw(cam,129,129,false,quality,true);
      check(scene.passCount==1, "Stale volume accumulation");
      return 255-pixels[(64*129+64)*4+3];
    };
    const int clear = transmitted(100), normal = transmitted(98), opaque = transmitted(0);
    std::printf("Through 12 blocks at 100/98/0 percent: %d %d %d / 255\n",clear,normal,opaque);
    check(clear>0 && clear<255 && opaque==0 && std::abs(clear*std::pow(.98,12)-normal)<2.,
          "Wrong medium attenuation");
    if (std::wstring_view(argv[3])==L"--water-transmission") {
      // A descending ray enters each covered cell at y=1, exactly on its upper face.
      cam.pose = {6.5,10.5,6.5,0.f,-1.5698f};
      const int inside = transmitted(100), down = transmitted(90);
      std::printf("Descending through 10.5 blocks at 100/90 percent: %d %d / 255\n",inside,down);
      check(inside>0 && std::abs(inside*std::pow(.90,10.5)-down)<2.,
            "Covered water omitted when entering from above");
    }
    return 0;
  }
  if (argc>3 && std::wstring_view(argv[3])==L"--volumetric") {
    check(!quality.volumetricTranslucent, "Volumetric absorption must be opt-in");
    scene.fitVisible(cam,16./9,quality);
    const auto surface = snapshot(L"surface.png",false);
    quality.volumetricTranslucent = true;
    const auto volume = snapshot(L"volume.png",true);
    check(scene.passCount==1 && scene.cfg.volumetricTranslucent && volume!=surface,
          "Expected new volume history and changed translucent pixels");
    ExportProgress progress;
    check(exportPng(scene,cam,quality,{1280,720,0,1},L"volume-export.png",progress), "Volume export");
    auto frame = scene.cfg;
    quality.rayTracing = true;
    quality.apply(frame);
    check(!frame.volumetricTranslucent, "DDA absorption leaked into path tracing");
    quality.rayTracing = false;
    quality.apply(frame);
    check(frame.volumetricTranslucent, "DDA absorption lost on return");
    quality.volumetricTranslucent = false;
    check(snapshot(L"surface-restored.png",true)==surface && scene.passCount==1,
          "Surface pixels not restored after volume toggle");
    std::puts("PASS volume, accumulation reset, PT isolation and restoration");
    return 0;
  }
  if(argc>3 && std::wstring_view(argv[3])==L"--motion") {
    for(int frame=0;frame<80;++frame) {
      cam.turn(1.,0.);
      scene.draw(cam,1920,1080,true,quality);
      std::cout<<frame<<" "<<scene.gpuMs<<std::endl;
    }
    return 0;
  }
  if(argc>3 && std::wstring_view(argv[3])==L"--dda-aa") {
    quality.background=Quality::Transparent;
    tuff::vkc::HeadlessSnapshotConfig frame;
    quality.apply(frame);
    frame.width=959;frame.height=537;
    frame.canvasWidth=960;frame.canvasHeight=540;
    frame.tileX=1;frame.tileY=3;
    for(int round=-2;round<6;++round) for(unsigned aa:{1u,2u,4u}){
      tuff::vkc::HeadlessSnapshotStats stats;
      const uint8_t* pixels=nullptr;
      frame.ssaa=aa;
      std::string error;
      const auto start=std::chrono::steady_clock::now();
      if(!scene.gpu.draw(frame,cam.view(scene.bounds),stats,error,&pixels))renderFailure(error);
      double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
      std::cout<<round<<" "<<aa<<" "<<stats.totalGpuRenderMs<<" "<<ms<<std::endl;
      if(!round){
        tuff::vkc::StreamingImageWriter png;
        check(png.begin(std::to_wstring(aa)+L".png",frame.width,frame.height)&&
              png.writeBandRgba(pixels,frame.height)&&png.finish(),"AA save");
      }
    }
    return 0;
  }
  if(argc>3 && std::wstring_view(argv[3])==L"--preview-ab") {
    quality.rayTracing=argc>4 && std::wstring_view(argv[4])!=L"normal";
    quality.hardwareRT=argc>4 && std::wstring_view(argv[4])==L"rt";
    if (quality.hardwareRT) {
      std::string reason;
      if (!scene.prepareRayTracing(reason,true)) renderFailure(reason);
    }
    quality.denoise=argc<6;
    if (!quality.rayTracing) quality.background=Quality::Transparent;
    constexpr unsigned w=768,h=432;
    std::vector<uint8_t> reference;
    for(int round=-1;round<4;++round) for(int mode=0;mode<2;++mode) {
      quality.adaptiveDdaBatch=quality.adaptivePathBatch=mode;
      auto start=std::chrono::steady_clock::now();
      const uint8_t* pixels=nullptr;
      int frames=0;
      for(int i=0;i<32;) {
        // Stop exactly at the target even if the controller changed its mind.
        if(i+4>32)quality.adaptiveDdaBatch=quality.adaptivePathBatch=false;
        pixels=scene.draw(cam,w,h,false,quality,i>0);
        i+=scene.cfg.ssaa*scene.cfg.ssaa;
        check(scene.passCount==i,"Incorrect accumulated sample count");
        if(i<=4)check(scene.cfg.ssaa==1,"Batched the centre ray");
        if (i>1 && (scene.entityCount || scene.signCount))
          check(scene.stats.reusedEntities && !scene.stats.entitySubmits,"Rebuilt entity geometry");
        ++frames;
      }
      double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
      int diff=0;
      if(!mode)reference.assign(pixels,pixels+4*w*h);
      else for(size_t j=0;j<reference.size();++j)diff=std::max(diff,std::abs(int(pixels[j])-int(reference[j])));
      std::cout<<round<<" "<<mode<<" "<<frames<<" "<<ms<<" "<<diff<<std::endl;
      check(diff<=2,"Batched preview changed image");
      scene.draw(cam,w,h,true,quality,true);
      check(scene.passCount==1 && scene.cfg.ssaa==1,"Motion retained batch");
    }
    return 0;
  }
  if(argc>3 && std::wstring_view(argv[3])==L"--batch-ab") {
    quality.rayTracing=true;
    quality.denoise=false;
    quality.hardwareRT=argc>4 && std::wstring_view(argv[4])==L"rt";
    if (quality.hardwareRT) {
      std::string reason;
      if (!scene.prepareRayTracing(reason,true)) renderFailure(reason);
    }
    cam.pose.yaw=-.63f*Camera::pi;
    cam.pose.pitch=-.17f*Camera::pi;
    cam.fit(scene.bounds,16./9);
    constexpr unsigned w=1024,h=576;
    for(int round=-1;round<4;++round) for(unsigned aa:{2u,1u}){
      tuff::vkc::HeadlessSnapshotConfig frame;
      quality.apply(frame);
      frame.width=frame.canvasWidth=w;frame.height=frame.canvasHeight=h;frame.ssaa=aa;
      tuff::vkc::HeadlessSnapshotStats stats;
      const uint8_t* pixels=nullptr;
      const auto start=std::chrono::steady_clock::now();
      for(unsigned i=0;i<16;i+=aa*aa){
        frame.historySamples=i;
        frame.accumulateOnly=i+aa*aa<16;
        std::string error;
        if(!scene.gpu.draw(frame,cam.view(scene.bounds),stats,error,&pixels))renderFailure(error);
      }
      double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
      std::cout<<round<<" "<<aa<<" "<<stats.totalGpuRenderMs<<" "<<ms<<std::endl;
      if(!round){
        tuff::vkc::StreamingImageWriter png;
        check(png.begin(aa==1?L"single.png":L"multi.png",w,h)&&png.writeBandRgba(pixels,h)&&png.finish(),"save");
      }
    }
    return 0;
  }
  if (argc>3 && std::wstring_view(argv[3])==L"--accumulate-ab") {
    quality.rayTracing=true;
    quality.background=Quality::Transparent;
    quality.denoise=false;
    quality.hardwareRT=argc>4 && std::wstring_view(argv[4])==L"rt";
    if (quality.hardwareRT) {
      std::string reason;
      if (!scene.prepareRayTracing(reason,true)) renderFailure(reason);
    }
    constexpr unsigned w=768,h=432;
    for (unsigned step : {1u,4u}) {
      std::vector<uint8_t> reference;
      for(int round=-1;round<4;++round) for(int mode=0;mode<2;++mode) {
        tuff::vkc::HeadlessSnapshotConfig frame;
        quality.apply(frame);
        frame.width=w; frame.height=h; frame.ssaa=step==1?1:2;
        frame.canvasWidth=w+32; frame.tileX=16; frame.canvasHeight=h;
        const auto start=std::chrono::steady_clock::now();
        tuff::vkc::HeadlessSnapshotStats stats;
        const uint8_t* pixels=nullptr;
        for(unsigned i=0;i<8;++i) {
          frame.historySamples=i*step;
          frame.accumulateOnly=mode && i!=7;
          frame.denoiseStrength=round==-1 && i==7 ? .85f : 0.f;
          std::string error;
          if(!scene.gpu.draw(frame,cam.view(scene.bounds),stats,error,&pixels))renderFailure(error);
          check(frame.accumulateOnly==(pixels==nullptr),"Unexpected intermediate pixels");
        }
        double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
        if(!mode)reference.assign(pixels,pixels+4*w*h);
        else check(std::equal(reference.begin(),reference.end(),pixels),"Deferred output changed RGBA");
        std::cout<<"step "<<step<<" round "<<round<<" deferred "<<mode<<" gpu "<<stats.totalGpuRenderMs<<" wall "<<ms<<std::endl;
      }
    }
    return 0;
  }
  if (argc>3 && std::wstring_view(argv[3])==L"--bvh") {
    check(scene.stats.rayQueryAvailable,"Ray Query unsupported");
    const bool night=argc>4;
    cam.pose.yaw=Camera::pi*(night ? .37f : -.63f);
    cam.pose.pitch=-Camera::pi*.17f;
    cam.fit(scene.bounds,16./9);
    quality.rayTracing=true;
    quality.denoise=false;
    quality.entities=quality.signs=false;
    if(night) {quality.pathTime=.75f;quality.ggxVndf=quality.areaMis=true;}
    scene.cfg.benchmarkPathBudget=196608;
    for(int round=-4;round<7;round++) for(int mode=0;mode<2;mode++) {
      quality.hardwareRT=mode!=0;
      double gpu=0;
      const uint8_t* data=nullptr;
      auto start=std::chrono::steady_clock::now();
      for(int j=0;j<4;++j) {
        data=scene.draw(cam,1280,720,false,quality,j>0);
        gpu+=scene.gpuMs;
      }
      double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
      if(round==-1 && mode==1) std::cout<<"BVH triangles "<<"mesh_ms build_ms resident_MiB peak_MiB "
           <<scene.stats.rtTriangles<<" "<<scene.stats.rtMeshMs<<" "<<scene.stats.rtBuildMs<<" "
           <<scene.stats.rtResident<<" "<<scene.stats.rtPeak<<std::endl;
      if(round==0) {
        tuff::vkc::StreamingImageWriter png;
        const char* names[]={"dda.png","bvh.png"};
        check(png.begin(std::filesystem::path(names[mode]),1280,720) && png.writeBandRgba(data,720) && png.finish(),"BVH comparison");
      }
      std::cout<<round<<" "<<mode<<" "<<gpu/4<<" "<<ms/4<<std::endl;
    }
    for(bool hardware : {false,true}) {
      quality.hardwareRT=hardware;
      scene.cfg.countPathRays=true;
      uint64_t shadows=0,secondary=0;
      for(int j=0;j<4;++j) {
        auto data=scene.draw(cam,1280,720,false,quality,j>0);
        for(size_t i=0;i<1280*720;++i) {
          shadows+=data[4*i]+256u*data[4*i+1];
          secondary+=data[4*i+2]+256u*data[4*i+3];
        }
      }
      std::cout<<"rays "<<hardware<<" "<<1280*720*4<<" "<<secondary<<" "<<shadows<<std::endl;
    }
    return 0;
  }
  const bool misTest=argc>3 && std::wstring_view(argv[3])==L"--mis-ab";
  if (misTest || (argc > 3 && std::wstring_view(argv[3]) == L"--path-ab")) {
    if (misTest && argc>5) quality.pathTime=.75f;
    cam.pose.yaw=Camera::pi*(misTest && argc>5 ? .37f : -.63f);
    cam.pose.pitch=-Camera::pi*.17f;
    cam.fit(scene.bounds,16./9);
    quality.rayTracing=true;
    quality.denoise=false;
    quality.entities=quality.signs=false;
    constexpr int w=640,h=360;
    auto run=[&](int mode,int samples,const char* name) {
      quality.owenSobol=misTest ? samples<256 : mode!=0;
      quality.ggxVndf=misTest && bool(mode&1);
      quality.areaMis=misTest && bool(mode&2);
      double ms=0;
      const uint8_t* data=nullptr;
      for(int i=0;i<samples;++i) {
        data=scene.draw(cam,w,h,false,quality,i!=0);
        ms+=scene.gpuMs;
      }
      if(name) {
        tuff::vkc::StreamingImageWriter png;
        check(png.begin(std::filesystem::path(name),w,h) && png.writeBandRgba(data,h) && png.finish(),"AB PNG");
      }
      return ms/samples;
    };
    int modes=misTest ? 4 : 2;
    for(int mode=0;mode<modes;++mode) run(mode,3,nullptr);
    const char* names[]={"base.png",misTest ? "vndf.png" : "sobol.png","mis.png","both.png"};
    for(int round=0;round<5;++round) {
      for(int mode=0;mode<modes;++mode) {
        double ms=run(mode,8,round==0 ? names[mode] : nullptr);
        std::cout<<round<<" "<<mode<<" "<<ms<<std::endl;
      }
    }
    if(argc>4) {
      run(0,256,"reference.png");
      if(misTest) run(2,256,"reference-mis.png");
    }
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--edition") {
    check(quality.denoise == Quality::hasOidn, "Unexpected filter default");
    check(scene.draw(cam,480,270,false,quality,false), "DDA preview");
    check(!scene.gpu.lightGridReady(), "Eager PT grid");
    quality.rayTracing = true;
    quality.adaptivePathBatch = false;
    for (int i=0;i<4;++i) {
      check(scene.draw(cam,480,270,false,quality,i>0), "PT preview");
      check(scene.gpu.lightGridReady(), "PT draw did not prepare the light grid");
      check(scene.passCount==i+1 && scene.cfg.rayTracing, "PT accumulation");
      check(!scene.stats.oidnBackend.empty()==Quality::hasOidn, "Unexpected OIDN state");
    }
    std::cout<<"PT "<<scene.passCount<<" spp, filter: "
             <<(Quality::hasOidn ? scene.stats.oidnBackend : "none")<<std::endl;
    ExportProgress progress;
    check(exportPng(scene,cam,quality,{513,273,0,4},L"edition.png",progress),"PT export");
    check(exportPng(scene,cam,quality,{1921,1081,0,8},L"edition-large.png",progress),"Full-frame PT resize");
    check(scene.draw(cam,480,270,false,quality,false), "PT preview after resize");
    std::cout<<"Export OK"<<std::endl;
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--oidn") {
    quality.rayTracing=true;
    for (int i=0;i<3;++i) {
      scene.draw(cam,640,360,false,quality,i>0);
      check(!scene.stats.oidnBackend.empty(),"Missing neural filter");
      std::cout<<"OIDN "<<scene.stats.oidnBackend<<" "<<scene.stats.oidnMs<<" ms"<<std::endl;
    }
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--night") {
    cam.pose.yaw = -Camera::pi * .63f;
    cam.pose.pitch = -.17f * Camera::pi;
    cam.fit(scene.bounds,16./9);
    quality.rayTracing=true;
    quality.pathTime=.75f;
    quality.maxBounces=8;
    quality.exposure=.75f;
    ExportProgress progress;
    auto path=opts.schematicPath.stem();
    path += L".png";
    quality.denoise=false;
    check(exportPng(scene,cam,quality,{640,360,0,16},L"noisy.png",progress),"Unfiltered");
    quality.denoise=true;
    check(exportPng(scene,cam,quality,{640,360,0,16},L"filtered.png",progress),"Filtered");
    quality.denoise=false;
    check(exportPng(scene,cam,quality,{640,360,0,512},path,progress),"Night PT export");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--rt") {
    check(!quality.rayTracing, "RT should be opt-in");
    quality.background = Quality::Transparent;
    auto base = snapshot(L"standard.png",false);
    check(!scene.gpu.rayTracingReady(), "Compiled RT when disabled");
    check(!scene.gpu.lightGridReady(), "DDA built the PT light grid");
    auto prepare = std::async(std::launch::async, [&scene] {
      std::string reason;
      if (!scene.gpu.prepareRayTracing(reason)) renderFailure(reason);
    });
    prepare.get();
    check(scene.gpu.rayTracingReady(), "RT pipeline not prepared");
    check(scene.gpu.lightGridReady(), "Missing PT light grid");
    quality.rayTracing = true;
    quality.hardwareRT=argc>4 && std::wstring_view(argv[4])==L"hardware";
    quality.ggxVndf=quality.areaMis=true;
    quality.owenSobol=true;
    auto first = snapshot(L"bounce.png",true);
    check(scene.passCount == 1 && first != base, "RT toggle or shading");
    if constexpr (Quality::hasOidn) {
      check(!scene.stats.oidnBackend.empty(),"OIDN was not executed");
      std::cout<<"OIDN "<<scene.stats.oidnBackend<<" "<<scene.stats.oidnMs<<" ms"<<std::endl;
      quality.denoise=false;
      auto raw=snapshot(L"original.png",false);
      check(first!=raw,"Filter had no effect");
      for(size_t i=3;i<raw.size();i+=4) check(first[i]==raw[i],"Filter changed alpha");
      auto two=snapshot(L"raw2.png",true);
      quality.denoise=true;
      snapshot(L"filter1.png",false);
      quality.denoise=false;
      check(snapshot(L"unfiltered2.png",true)==two && scene.passCount==2,"Filter contaminated history");
      quality.denoise=true;
      snapshot(L"filter-reset.png",false);
    } else check(scene.stats.oidnBackend.empty() && scene.cfg.denoiseStrength==0,"Filter enabled");
    check(first[3]==0 && first[base.size()-1]==0,"Missing transparent backdrop");
    for (int i=1; i<15; ++i) scene.draw(cam,1280,720,false,quality,true);
    snapshot(L"bounce16.png",true);
    if (Quality::hasOidn)
      std::cout<<"Warm OIDN "<<scene.stats.oidnBackend<<" "<<scene.stats.oidnMs<<" ms"<<std::endl;
    check(scene.passCount==16 && !scene.stats.entitySubmits,"RT refinement");
    quality.ggxVndf=false;
    scene.draw(cam,1280,720,false,quality,true);
    check(scene.passCount==1,"VNDF switch did not reset accumulation");
    quality.areaMis=false;
    scene.draw(cam,1280,720,false,quality,true);
    check(scene.passCount==1,"MIS switch did not reset accumulation");
    quality.ggxVndf=quality.areaMis=true;
    scene.draw(cam,1280,720,false,quality,true);
    scene.draw(cam,1280,720,false,quality,true);
    scene.draw(cam,1280,720,false,quality,true);
    if(quality.hardwareRT) {
      quality.hardwareRT=false;
      scene.draw(cam,1280,720,false,quality,true);
      check(scene.passCount==1,"BVH to DDA retained old history");
      quality.hardwareRT=true;
      scene.draw(cam,1280,720,false,quality,true);
      check(scene.passCount==1,"DDA to BVH retained old history");
    }
    quality.owenSobol=false;
    scene.draw(cam,1280,720,false,quality,true);
    check(scene.passCount==1,"Sobol switch did not reset accumulation");
    quality.owenSobol=true;
    scene.draw(cam,1280,720,false,quality,true);
    scene.draw(cam,1280,720,false,quality,true);
    quality.maxBounces = 1;
    auto zero = snapshot(L"zero.png",true);
    check(scene.passCount==1, "Bounce limit failed to reset history");
    quality.maxBounces = 4;
    ExportProgress progress;
    check(exportPng(scene,cam,quality,{1280,720,0,1},L"tiles.png",progress),"RT export");
    snapshot(L"full.png",false);
    quality.rayTracing = false;
    check(snapshot(L"restored.png",true)==base, "RT off changed standard output");
    for (bool enable : {false,true}) {
      quality.rayTracing = enable;
      quality.bounceRange = 96;
      quality.background = Quality::Sky;
      for (int i=0; i<63; ++i) scene.draw(cam,1280,720,false,quality,i!=0);
      snapshot(enable ? L"rt64.png" : L"standard64.png",true);
      check(scene.passCount==64, "Sample count");
      if (enable) {
        auto pixels=scene.draw(cam,1280,720,false,quality,true);
        std::vector<uint8_t> last(pixels,pixels+1280*720*4);
        for(int k=0;k<6;++k) scene.draw(cam,1280,720,false,quality,true);
        auto next=snapshot(L"rt72.png",true);
        check(scene.passCount==72 && last!=next,"RT stopped accumulating");
        check(exportPng(scene,cam,quality,{1027,773,0,8},L"tile8.png",progress),"Odd-sized export");
        check(exportPng(scene,cam,quality,{1280,720,0,64},L"export64.png",progress),"Multi-pass tiles");
      }
    }
    std::puts("PASS RT switch, alpha, accumulation, export and restoration");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--closeup") {
    check(scene.entityCount == 1 && !scene.info.nonAirBlocks, "Expected one isolated entity");
    cam.fov = 22;
    auto first = snapshot(L"fit.png", false);
    check(scene.stats.entityTriangles > 0, "Missing entity geometry");
    auto second = snapshot(L"cached.png", true);
    check(scene.stats.reusedEntities && !scene.stats.entityTriangles && first == second,
          "Cached model changed during DDA refinement");
    quality.entities = false;
    check(snapshot(L"empty.png", false) != first, "Invisible model");
    std::printf("PASS isolated entity %s\n", scene.filename.c_str());
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--refine") {
    const auto& stats = scene.stats;
    double slowest = 0;
    auto run = [&](int w,int h,int passes,const wchar_t* path) {
      cam.fit(scene.bounds,double(w)/h);
      quality.samples = passes;
      auto* rgba = scene.draw(cam,w,h,false,quality,false);
      check(stats.entityTriangles && !stats.reusedEntities,"Initial geometry missing");
      const size_t byteCount = size_t(scene.cfg.width)*scene.cfg.height*4;
      const std::vector<uint8_t> firstFrame(rgba,rgba+byteCount);
      const auto triangles = stats.entityTriangles;
      const auto batches = stats.entitySubmits;
      check(triangles <= 1048576ull || batches>1,"Unsliced entity submission");
      slowest = std::max(slowest,stats.peakSubmitMs);
      const double initialMs = scene.gpuMs;
      const double start = stats.totalGpuRenderMs;
      for (int n=2;n<=passes;++n) {
        rgba = scene.draw(cam,w,h,false,quality,true);
        check(scene.passCount == n && stats.reusedEntities && !stats.entityTriangles && !stats.entitySubmits,
              "Entity geometry drawn during DDA refinement");
        slowest = std::max(slowest,stats.peakSubmitMs);
      }
      std::printf("%dx%d, %llu tris in %u batches, DDA %u stripes, initial %.2fms, %d DDA-only passes %.2fms/pass, longest submission %.2fms\n",
                  w,h,triangles,batches,stats.computeSubmits,initialMs,passes-1,
                  (stats.totalGpuRenderMs-start)/(passes-1),slowest);
      std::fflush(stdout);
      tuff::vkc::StreamingImageWriter image;
      check(image.begin(path,scene.cfg.width,scene.cfg.height) && image.writeBandRgba(rgba,scene.cfg.height) &&
            image.finish(),"Save refined image");
      rgba = scene.draw(cam,w,h,false,quality,false);
      check(std::equal(firstFrame.begin(),firstFrame.end(),rgba),"Entity color or coverage changed after refinement");
      check(stats.reusedEntities && !stats.entityTriangles,"Redrew entities on sample reset");
    };
    run(1279,713,16,L"odd.png");
    quality.shadows = true;
    run(1920,1080,64,L"refine64.png");
    quality.shadows = false;
    quality.stillPercent = 75;
    run(1424,760,32,L"resized.png");
    cam.turn(28,-35);
    scene.draw(cam,1424,760,true,quality,false);
    check(!stats.reusedEntities && stats.entityTriangles,"Stale cache after motion");
    scene.draw(cam,1424,760,false,quality,false);
    check(!stats.reusedEntities && stats.entityTriangles,"Stale cache after resolution switch");
    quality.entities = quality.signs = false;
    scene.draw(cam,1424,760,false,quality,true);
    check(!stats.entityTriangles && !stats.reusedEntities,"Entities still visible");
    quality.entities = quality.signs = true;
    auto initial = snapshot(L"refit.png",false);
    check(stats.entityTriangles && !stats.reusedEntities,"Expected visibility reset");
    ExportProgress progress;
    check(exportPng(scene,cam,quality,{1280,720,0,1},L"entity-export.png",progress),"Export");
    check(snapshot(L"restored.png",false)==initial && stats.entityTriangles,"Export corrupted view");
    scene.draw(cam,1424,761,false,quality,false);
    scene.draw(cam,1424,761,false,quality,true);
    check(scene.stats.reusedEntities && scene.passCount==2,"Static frame did not reuse entities");
    std::puts("PASS resolution, shadows, camera, visibility, export, cache invalidation");
    return 0;
  }
  auto initial = snapshot(L"fit.png", false);
  ViewerStats metrics;
  metrics.bind(scene.stats, 0);
  metrics.renders = 1;
  metrics.tick(.25);
  metrics.tick(.5);
  check(metrics.renderFps == 2 && metrics.uiFps == 4 && metrics.ram > 0, "Telemetry");
  metrics.tick(1.0);
  check(metrics.renderFps == 0, "Cached idle rate");
  std::printf("DXGI available=%d, usage=%.1f MiB budget=%.1f MiB, RAM=%.1f MiB\n",
              metrics.hasBudget,metrics.localUsage,metrics.localBudget,metrics.ram);
  std::printf("Entities %u, signs %u\n", scene.entityCount, scene.signCount);
  if (argc > 3 && std::wstring_view(argv[3]) == L"--fluid") {
    check(snapshot(L"flow-static.png",false)==initial, "Static fluid changed between draws");
    ExportProgress progress;
    check(exportPng(scene,cam,quality,{1280,720,0,1},L"flow-export.png",progress), "Fluid export");
    check(snapshot(L"flow-restored.png",false)==initial, "Fluid changed after export");
    scene.draw(cam,1280,720,false,quality,true);
    check(scene.passCount==2, "Static fluids failed to refine");
    quality = {};
  } else if (argc > 3 && std::wstring_view(argv[3]) == L"--export") {
    ExportProgress progress;
    const auto render = [&](const wchar_t* path, ExportOptions options) {
      check(exportPng(scene,cam,quality,options,path,progress) && progress.fraction == 1, "Export failed");
    };
    render(L"tiled.png",{1280,720,0});
    quality.background = Quality::Transparent;
    snapshot(L"preview-alpha.png",false);
    render(L"alpha.png",{1280,720,0});
    render(L"alpha-large.png",{2345,1237,1});
    quality.background = Quality::Black;
    render(L"black.png",{2345,1237,1});
    quality.background = Quality::Custom;
    quality.color[0]=1; quality.color[1]=0; quality.color[2]=0;
    render(L"red.png",{499,763,2});
    progress.cancel = true;
    check(!exportPng(scene,cam,quality,{},L"red.png",progress), "Cancel failed");
    quality = {};
    auto oversize = scene.cfg;
    oversize.width = oversize.height = 65536;
    tuff::vkc::HeadlessSnapshotStats stats;
    const uint8_t* pixels = nullptr;
    std::string error;
    check(!scene.gpu.draw(oversize,cam.view(scene.bounds),stats,error,&pixels) &&
          error.find("limits") != std::string::npos, "Unsupported frame accepted");
    check(snapshot(L"restore.png",false) == initial, "Preview damaged after export");
  } else if (argc > 3 && std::wstring_view(argv[3]) == L"--details") {
    check(scene.entityCount || scene.signCount, "No details parsed");
    quality.entities = false;
    auto signsOnly = snapshot(L"signs.png", false);
    quality.signs = false;
    auto blocks = snapshot(L"blocks.png", false);
    quality.entities = true;
    auto entitiesOnly = snapshot(L"entities.png", false);
    if (scene.signCount) check(initial != entitiesOnly, "No visible signs");
    if (scene.entityCount) check(initial != signsOnly, "No visible entities");
    if (!scene.signCount) check(signsOnly == blocks, "Residual sign geometry");
    if (!scene.entityCount) check(entitiesOnly == blocks, "Residual entity geometry");
    quality.signs = true;
    check(snapshot(L"both.png", false) == initial, "Failed to restore details");
    scene.draw(cam,1280,720,false,quality,true);
    check(scene.passCount==2 && scene.stats.reusedEntities && scene.stats.entityTriangles==0,
          "Failed to refine voxel layer independently");
    quality.signs = false;
    scene.draw(cam,1280,720,false,quality,true);
    check(scene.passCount==1, "Details change retained stale history");
    quality.signs = true;
  } else if (argc > 3) {
    for (int i = 1; i < quality.samples-1; ++i)
      scene.draw(cam, 1280, 720, false, quality, true);
    auto refined = snapshot(L"refined.png", true);
    check(scene.passCount == quality.samples && refined != initial, "Accumulation failed");
    std::printf("Vulkan allocations %.2f MiB, GPU %.3f ms/pass, %d samples\n",
                scene.stats.vramUsedMB,scene.gpuMs,scene.passCount);
    quality.filterGlass = false;
    snapshot(L"unfiltered.png", false);
    quality.filterGlass = true;
    check(snapshot(L"reset.png", false) == initial, "Stale frame after settings change");
    quality.motionAA = true;
    scene.draw(cam,1280,720,true,quality);
    check(scene.cfg.ssaa == 2 && scene.cfg.width == 768 && !scene.cfg.historySamples,
          "Motion quality");
  }
  cam.turn(70, 25);
  cam.move(1, 0, 1, .1);
  auto moved = snapshot(L"moved.png", false);
  check(initial != moved, "Camera did not change output");
  for (int i = 0; i < 12; ++i) {
    cam.turn(-3, 0);
    scene.draw(cam, 1280, 720, true);
  }
  cam.fit(scene.bounds, .6);
  scene.draw(cam, 600, 1000, false);
  std::printf("PASS %s, %llu blocks, %s, %.2f total GPU ms, fallback=%d\n",
              scene.filename.c_str(), scene.info.nonAirBlocks, scene.stats.gpuName.c_str(),
              scene.stats.totalGpuRenderMs, scene.fallback);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
