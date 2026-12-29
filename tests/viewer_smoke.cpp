#include "viewer_export.hpp"
#include "viewer_stats.hpp"
#include "entity_mesher.hpp"
#include "schematic_loader.hpp"
#include "streaming_litematic.hpp"
#include "texture_decode_scope.hpp"

#include <objbase.h>
#include <future>

#include <cstdio>
#include <iostream>

using namespace viewer;

static void check(bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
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
    auto image = thumb::lookup(opts.schematicPath, opts.clientJarPath);
    check(image.hit && image.rgba.size()==thumb::size*thumb::size*4, "no thumbnail after opening");
    auto before = std::filesystem::last_write_time(image.png);
    session.scene->cacheThumbnail(image);
    check(before == std::filesystem::last_write_time(image.png), "cache hit rewrote PNG");
    auto& projection = *session.scene;
    Quality quality;
    projection.fitVisible(cam, 16./9, quality);
    check(projection.draw(cam, 640, 360, false, quality) != nullptr, "first frame after thumbnail");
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
    std::printf("Size %dx%dx%d, triangles %llu, largest batch %llu, animated layers %zu %zu %zu %zu\n",
      result.sizeX,result.sizeY,result.sizeZ,triangles,largest,parsed.assets.fluidFrames[0].size(),
      parsed.assets.fluidFrames[1].size(),parsed.assets.fluidFrames[2].size(),parsed.assets.fluidFrames[3].size());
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
    auto assets = baker.finalizeAssetPack(true);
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
  if (argc > 3 && std::wstring_view(argv[3]) == L"--block-entities") {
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
        if (!scene.gpu.draw(frame, view, stats, error, &pixels)) renderFailure(error);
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
    std::puts("PASS chest UV, minecart block and offset, fixed models, patterns and visibility");
    return 0;
  }
  if (argc > 3 && std::wstring_view(argv[3]) == L"--occlusion") {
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
          if (!scene.gpu.draw(frame,view,stats,error,&pixels)) renderFailure(error);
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
  Projection scene(opts);
  cam = {};
  cam.fit(scene.bounds, 16.0/9);
  Quality quality;
  quality.adaptiveDdaBatch=quality.adaptivePathBatch=false; // fixed samples per draw for reference tests
  check(quality.samples == 64 && !quality.animateFluids, "Unexpected viewer defaults");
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
    if (scene.hasAnimation) {
      quality = {};
      quality.animateFluids = true;
      for (int frame=0; frame<20; ++frame) {
        quality.fluidLayers = scene.animationAt(frame);
        quality.shadows = frame >= 10;
        scene.draw(cam,1424,761,false,quality,true);
        check(scene.passCount==1 && scene.cfg.ssaa==2, "Animation accumulated stale DDA history");
      }
      quality.animateFluids = false;
      scene.draw(cam,1424,761,false,quality,false);
      scene.draw(cam,1424,761,false,quality,true);
      check(scene.stats.reusedEntities && scene.passCount==2,"Paused animation did not reuse entities");
      std::puts("PASS animated 2x2, shadow toggle, pause and DDA refinement");
    }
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
    check(scene.hasAnimation, "Missing animated fluid textures");
    quality.animateFluids = true;
    quality.samples = 1;
    quality.fluidLayers = scene.animationAt(0);
    auto first = snapshot(L"flow-start.png",false);
    check(first == initial, "Unexpected first fluid frame");
    quality.fluidLayers = scene.animationAt(13);
    auto next = snapshot(L"flow-next.png",true);
    check(scene.passCount == 1 && next != first, "Fluid animation frozen");
    ExportProgress progress;
    check(exportPng(scene,cam,quality,{1280,720,0,1},L"flow-export.png",progress), "Fluid export");
    quality.animateFluids = false;
    check(snapshot(L"flow-paused.png",false)==next, "Paused frame changed");
    quality.samples = 16;
    scene.draw(cam,1280,720,false,quality,true);
    check(scene.passCount==2, "Paused fluids failed to refine");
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
