#include "model_baker.hpp"
#include "model_bounds.hpp"
#include "texture_bounds.hpp"
#include "entity_mesher.hpp"
#include "texture_decode_scope.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <charconv>
#include <iostream>
#include <sstream>

namespace tuff::vkc {

namespace {

constexpr float kDegToRad = 0.01745329251994329577f;

struct Vec3 {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
};

Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

Vec3 rotateAxisRad(Vec3 v, int axis, float rad) {
  const float c = std::cos(rad);
  const float s = std::sin(rad);
  if (axis == 0) {
    return {v.x, v.y * c - v.z * s, v.y * s + v.z * c};
  }
  if (axis == 1) {
    return {v.x * c + v.z * s, v.y, -v.x * s + v.z * c};
  }
  return {v.x * c - v.y * s, v.x * s + v.y * c, v.z};
}

constexpr Vec3 kCardNormals[6] = {
    { 1.0f,  0.0f,  0.0f}, // 0: east  (+X)
    {-1.0f,  0.0f,  0.0f}, // 1: west  (-X)
    { 0.0f,  1.0f,  0.0f}, // 2: up    (+Y)
    { 0.0f, -1.0f,  0.0f}, // 3: down  (-Y)
    { 0.0f,  0.0f,  1.0f}, // 4: south (+Z)
    { 0.0f,  0.0f, -1.0f}, // 5: north (-Z)
};

constexpr Vec3 kCardRight[6] = {
    { 0.0f,  0.0f, -1.0f}, // 0: east
    { 0.0f,  0.0f,  1.0f}, // 1: west
    { 1.0f,  0.0f,  0.0f}, // 2: up
    { 1.0f,  0.0f,  0.0f}, // 3: down
    { 1.0f,  0.0f,  0.0f}, // 4: south
    {-1.0f,  0.0f,  0.0f}, // 5: north
};

constexpr Vec3 kCardDown[6] = {
    { 0.0f, -1.0f,  0.0f}, // 0: east
    { 0.0f, -1.0f,  0.0f}, // 1: west
    { 0.0f,  0.0f,  1.0f}, // 2: up
    { 0.0f,  0.0f, -1.0f}, // 3: down
    { 0.0f, -1.0f,  0.0f}, // 4: south
    { 0.0f, -1.0f,  0.0f}, // 5: north
};

constexpr const char* kFaceNames[6] = {
    "east", "west", "up", "down", "south", "north"
};

uint8_t parseFaceDir(std::string_view name) {
  for (uint8_t d = 0; d < 6; ++d) {
    if (name == kFaceNames[d]) {
      return d;
    }
  }
  return 7u;
}

uint8_t closestCardinalDir(Vec3 n) {
  uint8_t best = 0;
  float bestDot = -1e9f;
  for (uint8_t d = 0; d < 6; ++d) {
    const float dp = dot(n, kCardNormals[d]);
    if (dp > bestDot) {
      bestDot = dp;
      best = d;
    }
  }
  return best;
}

std::string stripMinecraftNs(std::string_view s) {
  if (s.starts_with("minecraft:")) {
    s.remove_prefix(10);
  }
  return std::string(s);
}

std::string normalizeTextureRef(std::string_view s) {
  std::string out = stripMinecraftNs(s);
  if (out.find('/') == std::string::npos) {
    out = "block/" + out;
  }
  return out;
}

std::string normalizeModelRef(std::string_view s) {
  std::string out = stripMinecraftNs(s);
  if (out.starts_with("block/")) {
    out.erase(0, 6);
  }
  return out;
}

std::string shortTextureNameForProcedural(std::string_view normTex) {
  if (normTex.starts_with("block/")) {
    normTex.remove_prefix(6);
  }
  return std::string(normTex);
}

bool matchWhenClause(const json::Value& when,
                     const std::vector<std::pair<std::string, std::string>>& sortedProps) {
  if (!when.isObject()) {
    return true;
  }

  auto lookupProp = [&](std::string_view key) -> std::string_view {
    for (const auto& kv : sortedProps) {
      if (kv.first == key) {
        return kv.second;
      }
    }
    return {};
  };

  if (const json::Value* orArr = when.find("OR")) {
    if (!orArr->isArray()) {
      return false;
    }
    for (const auto& sub : orArr->asArray()) {
      if (matchWhenClause(sub, sortedProps)) {
        return true;
      }
    }
    return false;
  }

  if (const json::Value* andArr = when.find("AND")) {
    if (!andArr->isArray()) {
      return false;
    }
    for (const auto& sub : andArr->asArray()) {
      if (!matchWhenClause(sub, sortedProps)) {
        return false;
      }
    }
    return true;
  }

  for (const auto& kv : when.asObject()) {
    const std::string_view propVal = lookupProp(kv.first);
    std::string expected;
    if (kv.second.isString()) {
      expected = kv.second.asString();
    } else if (kv.second.isBool()) {
      expected = kv.second.asBool() ? "true" : "false";
    } else if (kv.second.isNumber()) {
      expected = std::to_string(kv.second.asInt());
    } else {
      return false;
    }

    bool matchedAnyPipe = false;
    size_t start = 0;
    while (start <= expected.size()) {
      const size_t bar = expected.find('|', start);
      const std::string_view token =
          (bar == std::string::npos)
              ? std::string_view(expected).substr(start)
              : std::string_view(expected).substr(start, bar - start);
      if ((propVal.empty() && token == "false") || (!propVal.empty() && propVal == token)) {
        matchedAnyPipe = true;
        break;
      }
      if (bar == std::string::npos) {
        break;
      }
      start = bar + 1;
    }
    if (!matchedAnyPipe) {
      return false;
    }
  }
  return true;
}

uint16_t redstonePowerColor565(int power) {
  // Exact vanilla Minecraft RedStoneWireBlock.COLORS formula (power 0..15)
  const float p = std::clamp(static_cast<float>(power) / 15.0f, 0.0f, 1.0f);
  const float r = (power == 0) ? 0.30f : (p * 0.60f + 0.40f);
  const float g = std::clamp(p * p * 0.70f - 0.50f, 0.0f, 1.0f);
  const float b = std::clamp(p * p * 0.60f - 0.70f, 0.0f, 1.0f);
  return BiomeColormapData::packRgb565(
      static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(r * 255.0f)), 0, 255)),
      static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(g * 255.0f)), 0, 255)),
      static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(b * 255.0f)), 0, 255)));
}

void resolveTintForBlock(std::string_view shortBlockName,
                         const std::vector<std::pair<std::string, std::string>>& sortedProps,
                         uint8_t& outTintMode, uint16_t& outFixed565) {
  outFixed565 = 0xFFFFu;
  if (shortBlockName == "spruce_leaves") {
    outTintMode = TM_FixedTint;
    outFixed565 = BiomeColormapData::packRgb565(0x61, 0x99, 0x61);
  } else if (shortBlockName == "birch_leaves") {
    outTintMode = TM_FixedTint;
    outFixed565 = BiomeColormapData::packRgb565(0x80, 0xA7, 0x55);
  } else if (shortBlockName == "lily_pad") {
    outTintMode = TM_FixedTint;
    outFixed565 = BiomeColormapData::packRgb565(0x20, 0x80, 0x30);
  } else if (shortBlockName == "redstone_wire") {
    int power = 0;
    for (const auto& kv : sortedProps) {
      if (kv.first == "power") {
        power = std::atoi(kv.second.c_str());
        break;
      }
    }
    outTintMode = TM_FixedTint;
    outFixed565 = redstonePowerColor565(power);
  } else if (shortBlockName == "water" || shortBlockName == "bubble_column") {
    outTintMode = TM_Water;
  } else if (shortBlockName == "oak_leaves" || shortBlockName == "jungle_leaves" ||
             shortBlockName == "acacia_leaves" || shortBlockName == "dark_oak_leaves" ||
             shortBlockName == "mangrove_leaves" || shortBlockName == "vine") {
    outTintMode = TM_Foliage;
  } else {
    outTintMode = TM_Grass;
  }
}

bool isLeafBlockName(std::string_view shortName) {
  return shortName.ends_with("_leaves");
}

// Material model from TuffMC dda_renderer.
inline constexpr uint32_t packBlockPbrMaterial(uint8_t emission, uint8_t roughness, uint8_t metallic,
                                               uint8_t matClass = 0u, uint8_t emissiveTint = 0u) {
  return static_cast<uint32_t>(emission) |
         (static_cast<uint32_t>(roughness) << 8) |
         (static_cast<uint32_t>(metallic) << 16) |
         ((static_cast<uint32_t>(matClass) & 0xFu) << 24) |
         ((static_cast<uint32_t>(emissiveTint) & 0xFu) << 28);
}

uint32_t classifyBlockPbrMaterial(
    std::string_view shortName,
    const std::vector<std::pair<std::string, std::string>>& sortedProps) {
  auto hasProp = [&](std::string_view k, std::string_view v) -> bool {
    for (const auto& kv : sortedProps) {
      if (kv.first == k && kv.second == v) return true;
    }
    return false;
  };
  auto getIntProp = [&](std::string_view k, int defVal) -> int {
    for (const auto& kv : sortedProps) {
      if (kv.first == k) return std::atoi(kv.second.c_str());
    }
    return defVal;
  };

  auto hasSub = [&](std::string_view sub) { return shortName.find(sub) != std::string_view::npos; };

  // Water
  if (shortName == "water" || shortName == "bubble_column") {
    return packBlockPbrMaterial(0, 12, 0, 2, 0);
  }
  // Glass & Ice (dielectric Fresnel reflection + transmission)
  if (shortName == "glass" || shortName == "glass_pane" || shortName == "tinted_glass" ||
      shortName.ends_with("_stained_glass") || shortName.ends_with("_stained_glass_pane") ||
      shortName == "ice" || shortName == "frosted_ice") {
    return packBlockPbrMaterial(0, 14, 0, 1, 0);
  }
  if (shortName == "packed_ice" || shortName == "blue_ice") {
    return packBlockPbrMaterial(0, 32, 0, 0, 0);
  }

  // Emissive light sources (emission 0..255 maps to 0..16.0 linear radiance)
  if (shortName == "sea_lantern" || shortName == "beacon" || shortName == "conduit") {
    return packBlockPbrMaterial(180, 48, 0, 4, 2); // crisp sea-cyan radiance
  }
  if (shortName == "glowstone" || shortName == "shroomlight" || shortName == "jack_o_lantern" ||
      shortName == "ochre_froglight") {
    return packBlockPbrMaterial(170, 96, 0, 4, 1); // warm golden radiance
  }
  if (shortName == "pearlescent_froglight") {
    return packBlockPbrMaterial(165, 80, 0, 4, 4); // pearlescent violet-white
  }
  if (shortName == "verdant_froglight") {
    return packBlockPbrMaterial(165, 80, 0, 4, 0); // soft green-white
  }
  if (shortName == "end_rod" || shortName == "lantern") {
    return packBlockPbrMaterial(175, 50, 40, 4, 1);
  }
  if (shortName == "soul_lantern" || shortName == "soul_torch" || shortName == "soul_wall_torch" ||
      shortName == "soul_fire" || (shortName == "soul_campfire" && !hasProp("lit", "false"))) {
    return packBlockPbrMaterial(130, 80, 0, 4, 2);
  }
  if (shortName == "lava" || shortName == "fire") {
    return packBlockPbrMaterial(220, 140, 0, 4, 5);
  }
  if (shortName == "torch" || shortName == "wall_torch" ||
      (shortName == "campfire" && !hasProp("lit", "false"))) {
    return packBlockPbrMaterial(165, 110, 0, 4, 1);
  }
  if (shortName == "redstone_lamp" && hasProp("lit", "true")) {
    return packBlockPbrMaterial(185, 64, 0, 4, 1);
  }
  if ((shortName == "redstone_torch" || shortName == "redstone_wall_torch") && !hasProp("lit", "false")) {
    return packBlockPbrMaterial(115, 100, 0, 4, 3);
  }
  if (shortName == "redstone_wire") {
    const int pw = getIntProp("power", 0);
    const uint8_t em = (pw > 0) ? static_cast<uint8_t>(20 + pw * 5) : 0u;
    return packBlockPbrMaterial(em, 180, 0, 0, 3);
  }
  if (shortName == "redstone_block") {
    return packBlockPbrMaterial(42, 70, 20, 0, 3);
  }
  if ((shortName == "furnace" || shortName == "blast_furnace" || shortName == "smoker") &&
      hasProp("lit", "true")) {
    return packBlockPbrMaterial(95, 160, 0, 0, 1);
  }
  if (shortName == "crying_obsidian" || shortName == "nether_portal" ||
      shortName == "respawn_anchor" || hasSub("amethyst")) {
    return packBlockPbrMaterial(shortName == "nether_portal" ? 160 : 75, 42, 10, 0, 4);
  }
  if (shortName == "magma_block") {
    return packBlockPbrMaterial(95, 170, 0, 0, 5);
  }
  if (shortName == "glow_lichen" || hasSub("candle") || shortName.ends_with("copper_bulb")) {
    const bool lit = (shortName == "glow_lichen") || hasProp("lit", "true");
    return packBlockPbrMaterial(lit ? 110 : 0, 90, hasSub("copper") ? 180 : 0, 0, 1);
  }

  // Foliage / leaves / plants (subsurface backlit transmission)
  if (isLeafBlockName(shortName) || shortName == "short_grass" || shortName == "tall_grass" ||
      shortName == "fern" || shortName == "vine" || shortName == "azalea" ||
      shortName == "flowering_azalea" || shortName == "moss_block" || shortName == "moss_carpet" ||
      shortName == "bamboo" || shortName == "sugar_cane" || shortName == "lily_pad") {
    return packBlockPbrMaterial(0, 215, 0, 3, 0);
  }

  // Metals (high metallic + low roughness)
  if (hasSub("gold") || hasSub("raw_gold")) {
    return packBlockPbrMaterial(0, 45, 235, 0, 0);
  }
  if (shortName == "iron_block" || shortName == "iron_bars" || shortName == "iron_door" ||
      shortName == "iron_trapdoor" || shortName == "heavy_weighted_pressure_plate" ||
      shortName == "chain" || shortName == "anvil" || shortName == "hopper" ||
      shortName == "cauldron" || hasSub("rail") || shortName == "lightning_rod") {
    return packBlockPbrMaterial(0, 65, 215, 0, 0);
  }
  if (hasSub("copper")) {
    const bool oxidized = hasSub("oxidized") || hasSub("weathered");
    return packBlockPbrMaterial(0, oxidized ? 140 : 60, oxidized ? 110 : 225, 0, 0);
  }
  if (hasSub("netherite")) {
    return packBlockPbrMaterial(0, 75, 210, 0, 0);
  }

  // Gems & polished glossy materials
  if (hasSub("diamond") || hasSub("emerald") || hasSub("lapis") || shortName == "obsidian") {
    return packBlockPbrMaterial(0, 36, 25, 0, 0);
  }
  if (hasSub("quartz") || hasSub("polished_") || hasSub("glazed_terracotta") ||
      hasSub("prismarine") || hasSub("purpur") || shortName == "smooth_stone" ||
      shortName == "smooth_stone_slab") {
    return packBlockPbrMaterial(0, 72, 0, 0, 0);
  }
  if (hasSub("concrete") && !hasSub("powder")) {
    return packBlockPbrMaterial(0, 110, 0, 0, 0);
  }
  if (hasSub("terracotta")) {
    return packBlockPbrMaterial(0, 155, 0, 0, 0);
  }
  if (hasSub("wool") || hasSub("carpet") || shortName == "snow_block" || shortName == "snow" ||
      shortName == "sand" || shortName == "red_sand" || shortName == "dirt" ||
      shortName == "grass_block" || shortName == "gravel" || shortName == "clay" ||
      shortName == "soul_sand" || shortName == "mud") {
    return packBlockPbrMaterial(0, 235, 0, 0, 0);
  }
  if (hasSub("planks") || hasSub("log") || hasSub("wood") || hasSub("chest") ||
      hasSub("barrel") || hasSub("bookshelf") || hasSub("sign") || hasSub("slab") ||
      hasSub("stairs") || hasSub("fence") || hasSub("door") || hasSub("trapdoor")) {
    return packBlockPbrMaterial(0, 175, 0, 0, 0);
  }

  // Default stone/brick matte-satin dielectric
  return packBlockPbrMaterial(0, 185, 0, 0, 0);
}



RaymarchBoxGpu buildRaymarchBoxGpu(
    Vec3 bMin, Vec3 bMax,
    const std::array<uint16_t, 6>& faceTexIn, uint16_t fallbackTex,
    uint8_t tintMode, bool isCutout, uint16_t fixedTint565,
    bool useBoxLocalUv = false, bool isTranslucent = false) {
  auto clampExpandAxis = [](float& lo, float& hi) {
    lo = std::clamp(lo, 0.0f, 1.0f);
    hi = std::clamp(hi, 0.0f, 1.0f);
    if (hi < lo) {
      std::swap(lo, hi);
    }
    if (hi - lo < 0.004f) {
      const float mid = 0.5f * (lo + hi);
      lo = std::max(0.0f, mid - 0.004f);
      hi = std::min(1.0f, lo + 0.008f);
      if (hi - lo < 0.004f) {
        lo = std::max(0.0f, hi - 0.008f);
      }
    }
  };
  clampExpandAxis(bMin.x, bMax.x);
  clampExpandAxis(bMin.y, bMax.y);
  clampExpandAxis(bMin.z, bMax.z);

  std::array<uint16_t, 6> ft = faceTexIn;
  for (uint16_t& t : ft) {
    if (t == 0xFFFFu) {
      t = fallbackTex;
    }
  }

  RaymarchBoxGpu box{};
  box.bmin[0] = bMin.x;
  box.bmin[1] = bMin.y;
  box.bmin[2] = bMin.z;
  box.bmax[0] = bMax.x;
  box.bmax[1] = bMax.y;
  box.bmax[2] = bMax.z;
  box.meta = (static_cast<uint32_t>(tintMode) & 0x7u) |
             (isCutout ? (1u << 3) : 0u) |
             (useBoxLocalUv ? (1u << 4) : 0u) |
             (isTranslucent ? (1u << 5) : 0u) |
             (static_cast<uint32_t>(fixedTint565) << 16);
  box.faceTex[0] = static_cast<uint32_t>(ft[0]) | (static_cast<uint32_t>(ft[1]) << 16);
  box.faceTex[1] = static_cast<uint32_t>(ft[2]) | (static_cast<uint32_t>(ft[3]) << 16);
  box.faceTex[2] = static_cast<uint32_t>(ft[4]) | (static_cast<uint32_t>(ft[5]) << 16);
  return box;
}

} // namespace

bool ModelBaker::init(const std::filesystem::path& clientJarPath,
                      const std::filesystem::path& fallbackAssetDir) {
  // Thumbnail workers can initialize a reusable baker before loadScene.
  TextureDecodeScope textures;
  std::lock_guard<std::mutex> lock(mutex_);
  fallbackAssetDir_ = fallbackAssetDir;
  hasJar_ = jar_.open(clientJarPath);
  if (!clientJarPath.empty() && !hasJar_) {
    std::cerr << "[model_baker] Warning: unable to open client JAR '"
              << utf8FromWide(clientJarPath.wstring()) << "', using fallbacks.\n";
  }

  loadColormapsFromJar(jar_, colormaps_);

  texCache_.clear();
  entitySheetCache_.clear();
  blockstateJsonCache_.clear();
  modelJsonCache_.clear();
  missingJsonCache_.clear();

  variants_.clear();
  variantBytes_ = 0;
  stateCache_.clear();
  bakedDetails_.clear();
  potSides_.clear();
  blockInfos_.clear();
  lodQuarterWeights_.clear();
  bakedQuads_.clear();
  raymarchBoxes_.clear();
  stateNames_.clear();
  stateDescriptions_.clear();
  texLayerMap_.clear();
  texLayerNames_.clear();

  // Reserve grass_block_side + grass_block_side_overlay adjacency & water_still first.
  getOrRegisterTexture("block/grass_block_side");
  registerFluidTextures();

  preInternSyntheticPalette();
  return true;
}

// Each fluid uses consecutive atlas layers for its still and flowing sprites.
void ModelBaker::registerFluidTextures() {
  usesWater_ = usesLava_ = false;
  waterStillLayer_ = getOrRegisterTexture("block/water_still");
  getOrRegisterTexture("block/water_flow");
  getOrRegisterTexture("block/water_overlay");
  getOrRegisterTexture("block/lava_still");
  getOrRegisterTexture("block/lava_flow");
}

void ModelBaker::resetForNewWorld() {
  std::lock_guard<std::mutex> lock(mutex_);
  variants_.clear();
  variantBytes_ = 0;
  stateCache_.clear();
  bakedDetails_.clear();
  potSides_.clear();
  blockInfos_.clear();
  lodQuarterWeights_.clear();
  bakedQuads_.clear();
  raymarchBoxes_.clear();
  stateNames_.clear();
  stateDescriptions_.clear();
  texLayerMap_.clear();
  texLayerNames_.clear();

  getOrRegisterTexture("block/grass_block_side");
  registerFluidTextures();
  preInternSyntheticPalette();
}

std::string_view ModelBaker::blockNameOf(uint16_t stateId) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stateId < stateNames_.size()) {
    return stateNames_[stateId];
  }
  return "minecraft:air";
}

std::string_view ModelBaker::stateDescriptionOf(uint16_t stateId) const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (stateId < stateDescriptions_.size()) {
    return stateDescriptions_[stateId];
  }
  return "minecraft:air";
}

const BlockRenderInfo& ModelBaker::blockInfoOf(uint16_t stateId) const {
  static const BlockRenderInfo kEmpty{};
  if (stateId < blockInfos_.size()) {
    return blockInfos_[stateId];
  }
  return kEmpty;
}

uint8_t ModelBaker::lodQuarterWeightOf(uint16_t stateId) const {
  if (stateId < lodQuarterWeights_.size()) {
    return lodQuarterWeights_[stateId];
  }
  return (stateId == 0u) ? 0u : 4u;
}

uint16_t ModelBaker::customArenaCostOf(uint16_t stateId) const {
  if (stateId >= blockInfos_.size()) {
    return 0u;
  }
  const BlockRenderInfo& bi = blockInfos_[stateId];
  if ((bi.meta & 0xFu) != RL_CustomModel || bi.bakedQuadCount == 0u) {
    return 0u;
  }
  const size_t begin = bi.bakedQuadOffset;
  const size_t end = std::min<size_t>(bakedQuads_.size(), begin + bi.bakedQuadCount);
  bool hasOpq = false;
  bool hasCut = false;
  uint32_t trnCnt = 0;
  for (size_t i = begin; i < end; ++i) {
    const uint8_t rPass = static_cast<uint8_t>((bakedQuads_[i].meta >> 6) & 0x3u);
    if (rPass == 0u) {
      hasOpq = true;
    } else if (rPass == 1u) {
      hasCut = true;
    } else if (rPass == 2u) {
      ++trnCnt;
    }
  }
  const uint32_t total = ((hasOpq || hasCut) ? 1u : 0u) + trnCnt;
  return static_cast<uint16_t>(std::min<uint32_t>(total, 0xFFFFu));
}

void ModelBaker::preInternSyntheticPalette() {
  for (uint16_t i = 0; i < static_cast<uint16_t>(RenderBlockId::Count); ++i) {
    internSyntheticFastBlock(static_cast<RenderBlockId>(i));
  }
}

uint16_t ModelBaker::internSyntheticFastBlock(RenderBlockId id) {
  const uint16_t idx = static_cast<uint16_t>(id);
  if (blockInfos_.size() <= idx) {
    blockInfos_.resize(static_cast<size_t>(idx) + 1u);
    lodQuarterWeights_.resize(static_cast<size_t>(idx) + 1u, 4u);
    stateNames_.resize(static_cast<size_t>(idx) + 1u);
    stateDescriptions_.resize(static_cast<size_t>(idx) + 1u);
  }
  BlockRenderInfo& info = blockInfos_[idx];
  uint8_t& qWeight = lodQuarterWeights_[idx];

  auto setFaces = [&](uint16_t px, uint16_t nx, uint16_t py, uint16_t ny,
                      uint16_t pz, uint16_t nz, RenderLayer layer, bool occludes,
                      bool cullSame, TintMode tint, uint16_t overlay = 0,
                      bool smartLeaf = false, uint16_t lodFixedTint = 0xFFFFu,
                      uint8_t lodTintOverride = 0xFFu) {
    info.faceTex[0] = static_cast<uint32_t>(px) | (static_cast<uint32_t>(nx) << 16);
    info.faceTex[1] = static_cast<uint32_t>(py) | (static_cast<uint32_t>(ny) << 16);
    info.faceTex[2] = static_cast<uint32_t>(pz) | (static_cast<uint32_t>(nz) << 16);
    info.meta = packBlockMeta(layer, occludes, cullSame, static_cast<uint8_t>(tint),
                              overlay, smartLeaf, false);
    info.bakedQuadOffset = 0;
    info.bakedQuadCount = 0;

    uint8_t lClass = 1u;
    uint8_t lOcc = occludes ? 0x3Fu : 0u;
    bool lCullSame = cullSame;
    bool lDoubleSided = false;
    bool lThin = false;
    qWeight = 4u;
    if (layer == RL_Air) {
      lClass = 0u;
      lOcc = 0u;
      qWeight = 0u;
    } else if (layer == RL_CutoutCube) {
      lClass = 2u;
      lOcc = 0u;
      lCullSame = true;
      lDoubleSided = smartLeaf;
      qWeight = 4u;
    } else if (layer == RL_CrossPlant) {
      lClass = 2u;
      lOcc = 0u;
      lCullSame = false;
      lDoubleSided = true;
      lThin = true;
      qWeight = 1u;
    } else if (layer == RL_Water || layer == RL_TranslucentCube) {
      lClass = 3u;
      lOcc = 0u;
      lCullSame = true;
      qWeight = 4u;
    }
    const uint8_t lTint = (lodTintOverride != 0xFFu) ? lodTintOverride : static_cast<uint8_t>(tint);
    info.lodMeta = packBlockLodMeta(lClass, lOcc, lCullSame, lDoubleSided, lTint, lThin, false, lodFixedTint);
    info.lodFaceInset = 0u;
  };

  auto setAll = [&](std::string_view tex, RenderLayer layer, bool occludes,
                    bool cullSame, TintMode tint, bool smartLeaf = false,
                    uint16_t lodFixedTint = 0xFFFFu, uint8_t lodTintOverride = 0xFFu) {
    const uint16_t t = getOrRegisterTexture(tex);
    setFaces(t, t, t, t, t, t, layer, occludes, cullSame, tint, 0, smartLeaf, lodFixedTint, lodTintOverride);
  };

  std::string key;
  switch (id) {
  case RenderBlockId::Air:
    key = "minecraft:air";
    setFaces(0, 0, 0, 0, 0, 0, RL_Air, false, false, TM_None);
    break;
  case RenderBlockId::Stone:
    key = "minecraft:stone";
    setAll("block/stone", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::Dirt:
    key = "minecraft:dirt";
    setAll("block/dirt", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::GrassBlock: {
    key = "minecraft:grass_block|snowy=false";
    const uint16_t side = getOrRegisterTexture("block/grass_block_side");
    const uint16_t overlay = getOrRegisterTexture("block/grass_block_side_overlay");
    const uint16_t top = getOrRegisterTexture("block/grass_block_top");
    const uint16_t bot = getOrRegisterTexture("block/dirt");
    setFaces(side, side, top, bot, side, side, RL_Opaque, true, false,
             TM_GrassTopAndOverlay, overlay);
    stateCache_.emplace("minecraft:grass_block", idx);
    break;
  }
  case RenderBlockId::Cobblestone:
    key = "minecraft:cobblestone";
    setAll("block/cobblestone", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::Bedrock:
    key = "minecraft:bedrock";
    setAll("block/bedrock", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::Sand:
    key = "minecraft:sand";
    setAll("block/sand", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::Gravel:
    key = "minecraft:gravel";
    setAll("block/gravel", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::OakLog: {
    key = "minecraft:oak_log|axis=y";
    const uint16_t s = getOrRegisterTexture("block/oak_log");
    const uint16_t tb = getOrRegisterTexture("block/oak_log_top");
    setFaces(s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
    stateCache_.emplace("minecraft:oak_log", idx);
    break;
  }
  case RenderBlockId::OakLeaves:
    key = "minecraft:oak_leaves";
    setAll("block/oak_leaves", RL_CutoutCube, false, false, TM_Foliage, true);
    break;
  case RenderBlockId::BirchLog: {
    key = "minecraft:birch_log|axis=y";
    const uint16_t s = getOrRegisterTexture("block/birch_log");
    const uint16_t tb = getOrRegisterTexture("block/birch_log_top");
    setFaces(s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
    stateCache_.emplace("minecraft:birch_log", idx);
    break;
  }
  case RenderBlockId::BirchLeaves:
    key = "minecraft:birch_leaves";
    setAll("block/birch_leaves", RL_CutoutCube, false, false, TM_Foliage, true,
           BiomeColormapData::packRgb565(0x80, 0xA7, 0x55), TM_FixedTint);
    break;
  case RenderBlockId::SpruceLog: {
    key = "minecraft:spruce_log|axis=y";
    const uint16_t s = getOrRegisterTexture("block/spruce_log");
    const uint16_t tb = getOrRegisterTexture("block/spruce_log_top");
    setFaces(s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
    stateCache_.emplace("minecraft:spruce_log", idx);
    break;
  }
  case RenderBlockId::SpruceLeaves:
    key = "minecraft:spruce_leaves";
    setAll("block/spruce_leaves", RL_CutoutCube, false, false, TM_Foliage, true,
           BiomeColormapData::packRgb565(0x61, 0x99, 0x61), TM_FixedTint);
    break;
  case RenderBlockId::Water:
    key = "minecraft:water|level=0";
    setAll("block/water_still", RL_Water, false, true, TM_Water);
    stateCache_.emplace("minecraft:water", idx);
    break;
  case RenderBlockId::TallGrass:
    key = "minecraft:short_grass";
    setAll("block/short_grass", RL_CrossPlant, false, false, TM_Grass);
    break;
  case RenderBlockId::Poppy:
    key = "minecraft:poppy";
    setAll("block/poppy", RL_CrossPlant, false, false, TM_None);
    break;
  case RenderBlockId::Dandelion:
    key = "minecraft:dandelion";
    setAll("block/dandelion", RL_CrossPlant, false, false, TM_None);
    break;
  case RenderBlockId::Glass:
    key = "minecraft:glass";
    setAll("block/glass", RL_CutoutCube, false, true, TM_None);
    break;
  case RenderBlockId::Ice:
    key = "minecraft:ice";
    setAll("block/ice", RL_TranslucentCube, false, true, TM_None);
    break;
  case RenderBlockId::SnowBlock:
    key = "minecraft:snow_block";
    setAll("block/snow", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::Deepslate: {
    key = "minecraft:deepslate|axis=y";
    const uint16_t s = getOrRegisterTexture("block/deepslate");
    const uint16_t tb = getOrRegisterTexture("block/deepslate_top");
    setFaces(s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
    stateCache_.emplace("minecraft:deepslate", idx);
    break;
  }
  case RenderBlockId::CoalOre:
    key = "minecraft:coal_ore";
    setAll("block/coal_ore", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::IronOre:
    key = "minecraft:iron_ore";
    setAll("block/iron_ore", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::DiamondOre:
    key = "minecraft:diamond_ore";
    setAll("block/diamond_ore", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::OakPlanks:
    key = "minecraft:oak_planks";
    setAll("block/oak_planks", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::Clay:
    key = "minecraft:clay";
    setAll("block/clay", RL_Opaque, true, false, TM_None);
    break;
  case RenderBlockId::SandStone: {
    key = "minecraft:sandstone";
    const uint16_t s = getOrRegisterTexture("block/sandstone");
    const uint16_t t = getOrRegisterTexture("block/sandstone_top");
    const uint16_t b = getOrRegisterTexture("block/sandstone_bottom");
    setFaces(s, s, t, b, s, s, RL_Opaque, true, false, TM_None);
    break;
  }
  case RenderBlockId::Count:
    break;
  }
  if (id == RenderBlockId::Water) info.fluidData = waterStillLayer_ | (8u << 12);
  if (!key.empty()) {
    auto baseName = std::string_view(key).substr(0,key.find('|'));
    baseName.remove_prefix(baseName.find(':')+1);
    info.pad[2] = classifyBlockPbrMaterial(baseName, {});
    stateCache_.emplace(key, idx);
    const size_t bar = key.find('|');
    if (bar == std::string::npos) {
      stateNames_[idx] = key;
      stateDescriptions_[idx] = key;
    } else {
      stateNames_[idx] = key.substr(0, bar);
      stateDescriptions_[idx] = key.substr(0, bar) + "[" + key.substr(bar + 1) + "]";
    }
  }
  return idx;
}

const ModelBaker::LoadedTexture& ModelBaker::loadTextureCached(const std::string& normTexPath) {
  if (auto it = texCache_.find(normTexPath); it != texCache_.end()) {
    return it->second;
  }

  LoadedTexture tex;
  std::vector<uint8_t> pngBytes;

  auto decodePreserveNative = [&](const std::vector<uint8_t>& bytes, bool& flag) -> bool {
    uint32_t nw = 0, nh = 0;
    std::vector<uint8_t> raw;
    if (!decodePngNative(bytes.data(), bytes.size(), true, nw, nh, raw)) {
      return false;
    }
    if (nw == 16u && nh == 16u) {
      tex.rgba16 = std::move(raw);
      tex.width = 16u;
      tex.height = 16u;
    } else if (nw == 32u && nh == 32u) {
      // Preserve crisp native 32x32 sign/hanging-sign/resource-pack textures
      tex.rgba16 = std::move(raw);
      tex.width = 32u;
      tex.height = 32u;
    } else {
      const uint32_t target = (nw >= 32u && nh >= 32u) ? 32u : 16u;
      if (!decodePngToRgba(bytes.data(), bytes.size(), true, target, target, tex.rgba16)) {
        return false;
      }
      tex.width = target;
      tex.height = target;
    }
    flag = true;
    return true;
  };

  auto tryDecode = [&](const std::string& jarRel, const std::string& shortName) -> bool {
    if (hasJar_ && jar_.readEntry("assets/minecraft/textures/" + jarRel + ".png", pngBytes) &&
        decodePreserveNative(pngBytes, tex.fromJar)) {
      return true;
    }
    if (!fallbackAssetDir_.empty()) {
      const std::filesystem::path p1 = fallbackAssetDir_ / "textures" / (jarRel + ".png");
      const std::filesystem::path p2 = fallbackAssetDir_ / "textures" / "block" / (shortName + ".png");
      if ((readBinaryFile(p1, pngBytes) || readBinaryFile(p2, pngBytes)) &&
          decodePreserveNative(pngBytes, tex.fromDir)) {
        return true;
      }
    }
    return false;
  };

  const std::string shortName = shortTextureNameForProcedural(normTexPath);
  if (!tryDecode(normTexPath, shortName)) {
    if (shortName == "short_grass") {
      tryDecode("block/grass", "grass");
    }
  }
  if (tex.rgba16.empty()) {
    tex.rgba16 = makeProceduralBlockTexture(shortName);
    tex.width = 16u;
    tex.height = 16u;
    tex.fromProcedural = true;
  }

  tex.alphaKind = classifyTextureAlpha(tex.rgba16);
  auto [insIt, ok] = texCache_.emplace(normTexPath, std::move(tex));
  (void)ok;
  return insIt->second;
}

const ModelBaker::EntitySheet& ModelBaker::loadEntitySheetCached(const std::string& sheetRelPath) {
  if (auto it = entitySheetCache_.find(sheetRelPath); it != entitySheetCache_.end()) {
    return it->second;
  }
  EntitySheet sheet;
  std::vector<uint8_t> pngBytes;
  if (hasJar_ && jar_.readEntry("assets/minecraft/textures/" + sheetRelPath + ".png", pngBytes)) {
    uint32_t w = 0, h = 0;
    if (decodePngNative(pngBytes.data(), pngBytes.size(), false, w, h, sheet.rgba)) {
      sheet.width = w;
      sheet.height = h;
      sheet.fromJar = true;
    }
  } else if (!fallbackAssetDir_.empty()) {
    const std::filesystem::path p = fallbackAssetDir_ / "textures" / (sheetRelPath + ".png");
    if (readBinaryFile(p, pngBytes)) {
      uint32_t w = 0, h = 0;
      if (decodePngNative(pngBytes.data(), pngBytes.size(), false, w, h, sheet.rgba)) {
        sheet.width = w;
        sheet.height = h;
        sheet.fromDir = true;
      }
    }
  }
  auto [it, ok] = entitySheetCache_.emplace(sheetRelPath, std::move(sheet));
  (void)ok;
  return it->second;
}

uint16_t ModelBaker::getOrRegisterEntitySubTile(std::string_view sheetRelPath,
                                                int rx, int ry, int rw, int rh, bool flipV,
                                                std::string_view fallbackStyle) {
  const std::string key = "__sub:" + std::string(sheetRelPath) + ":" +
                          std::to_string(rx) + "," + std::to_string(ry) + "," +
                          std::to_string(rw) + "," + std::to_string(rh) +
                          (flipV ? "f" : "");
  if (auto it = texLayerMap_.find(key); it != texLayerMap_.end()) {
    return it->second;
  }

  LoadedTexture tex;
  tex.width = 16u;
  tex.height = 16u;
  tex.rgba16.assign(16u * 16u * 4u, 255u);

  const EntitySheet& sheet = loadEntitySheetCached(std::string(sheetRelPath));
  const int safeW = std::clamp(rw, 1, 16);
  const int safeH = std::clamp(rh, 1, 16);

  if (sheet.width >= 64u && sheet.height >= 64u && !sheet.rgba.empty()) {
    // Support 64x64 standard and higher-res HD entity sheets (integer scale factor)
    const int scaleX = std::max(1, static_cast<int>(sheet.width / 64u));
    const int scaleY = std::max(1, static_cast<int>(sheet.height / 64u));
    for (int y = 0; y < 16; ++y) {
      const int cy = std::clamp(y, 0, safeH - 1);
      const int srcBaseY = flipV ? (ry + safeH - 1 - cy) : (ry + cy);
      for (int x = 0; x < 16; ++x) {
        const int cx = std::clamp(x, 0, safeW - 1);
        const int srcBaseX = rx + cx;
        uint32_t r = 0, g = 0, b = 0, a = 0, cnt = 0;
        for (int sy = 0; sy < scaleY; ++sy) {
          const int py = std::clamp(srcBaseY * scaleY + sy, 0, static_cast<int>(sheet.height) - 1);
          for (int sx = 0; sx < scaleX; ++sx) {
            const int px = std::clamp(srcBaseX * scaleX + sx, 0, static_cast<int>(sheet.width) - 1);
            const size_t si = (static_cast<size_t>(py) * sheet.width + static_cast<size_t>(px)) * 4u;
            r += sheet.rgba[si + 0];
            g += sheet.rgba[si + 1];
            b += sheet.rgba[si + 2];
            a += sheet.rgba[si + 3];
            ++cnt;
          }
        }
        const size_t di = (static_cast<size_t>(y) * 16u + static_cast<size_t>(x)) * 4u;
        tex.rgba16[di + 0] = static_cast<uint8_t>(r / cnt);
        tex.rgba16[di + 1] = static_cast<uint8_t>(g / cnt);
        tex.rgba16[di + 2] = static_cast<uint8_t>(b / cnt);
        tex.rgba16[di + 3] = static_cast<uint8_t>(a / cnt);
      }
    }
    tex.fromJar = sheet.fromJar;
    tex.fromDir = sheet.fromDir;
  } else {
    // Crisp procedural chest/latch fallback when client JAR is unavailable
    uint8_t baseR = 160, baseG = 112, baseB = 46;
    uint8_t trimR = 54, trimG = 46, trimB = 34;
    if (fallbackStyle == "ender") {
      baseR = 30; baseG = 42; baseB = 44; trimR = 16; trimG = 22; trimB = 26;
    } else if (fallbackStyle == "trapped") {
      baseR = 160; baseG = 104; baseB = 46; trimR = 128; trimG = 42; trimB = 34;
    } else if (fallbackStyle == "copper") {
      baseR = 188; baseG = 108; baseB = 78; trimR = 96; trimG = 58; trimB = 42;
    } else if (fallbackStyle == "latch") {
      baseR = 198; baseG = 198; baseB = 204; trimR = 110; trimG = 110; trimB = 116;
    }
    for (int y = 0; y < 16; ++y) {
      const int cy = std::clamp(y, 0, safeH - 1);
      for (int x = 0; x < 16; ++x) {
        const int cx = std::clamp(x, 0, safeW - 1);
        const bool border = (cx == 0 || cy == 0 || cx == safeW - 1 || cy == safeH - 1);
        const size_t di = (static_cast<size_t>(y) * 16u + static_cast<size_t>(x)) * 4u;
        tex.rgba16[di + 0] = border ? trimR : baseR;
        tex.rgba16[di + 1] = border ? trimG : baseG;
        tex.rgba16[di + 2] = border ? trimB : baseB;
        tex.rgba16[di + 3] = 255u;
      }
    }
    tex.fromProcedural = true;
  }

  tex.alphaKind = TextureAlphaKind::Opaque;
  texCache_.emplace(key, std::move(tex));
  const uint16_t layerIdx = static_cast<uint16_t>(texLayerNames_.size());
  texLayerMap_.emplace(key, layerIdx);
  texLayerNames_.push_back(key);
  return layerIdx;
}

// A closed shulker box fills one voxel. Flatten the overlapping lid and
// base into opaque sides so all rendering paths can use the cube fast path.
std::array<uint16_t, 6> ModelBaker::shulkerBoxFaces(std::string_view name, uint8_t lid) {
  std::string path = "entity/shulker/shulker";
  if (name.ends_with("_shulker_box")) {
    path += "_";
    path += name.substr(0, name.size() - std::string_view("_shulker_box").size());
  }
  std::array<uint16_t, 6> faces{};
  const auto& sheet = loadEntitySheetCached(path);
  if (sheet.width < 64 || sheet.height < 64 || sheet.rgba.empty()) {
    faces.fill(getOrRegisterTexture("block/" + std::string(name)));
    return faces;
  }
  faces[lid] = getOrRegisterEntitySubTile(path, 16, 0, 16, 16, false, "");
  faces[lid ^ 1] = getOrRegisterEntitySubTile(path, 32, 28, 16, 16, false, "");
  const auto upper = getOrRegisterEntitySubTile(path, 16, 16, 16, 12, false, "");
  const auto lower = getOrRegisterEntitySubTile(path, 16, 44, 16, 8, false, "");
  const auto& top = texCache_.at(texLayerNames_[upper]);
  const auto& bottom = texCache_.at(texLayerNames_[lower]);
  for (uint8_t dir = 0; dir < 6; ++dir) {
    if (dir == lid || dir == (lid ^ 1)) continue;
    // Orient the seam toward the lid in the shader's per-face UV basis.
    const int right = int(dot(kCardNormals[lid], kCardRight[dir]));
    const int down = int(dot(kCardNormals[lid], kCardDown[dir]));
    const std::string key = path + "/side_" + std::to_string(right) + "_" + std::to_string(down);
    if (!texCache_.contains(key)) {
      LoadedTexture side = top;
      for (int y = 0; y < 16; ++y) for (int x = 0; x < 16; ++x) {
        const int u = down < 0 ? x : down > 0 ? 15 - x : right > 0 ? y : 15 - y;
        const int v = down < 0 ? y : down > 0 ? 15 - y : right > 0 ? 15 - x : x;
        const auto* pixel = top.rgba16.data() + 4 * (16 * v + u);
        if (v >= 12 || (v >= 8 && pixel[3] < 128))
          pixel = bottom.rgba16.data() + 4 * (16 * (v - 8) + u);
        std::copy_n(pixel, 4, side.rgba16.data() + 4 * (16 * y + x));
      }
      texCache_.emplace(key, std::move(side));
    }
    faces[dir] = getOrRegisterTexture(key);
  }
  return faces;
}

bool ModelBaker::tryBakeBlockEntityFallback(
    std::string_view shortName,
    const std::vector<std::pair<std::string, std::string>>& sortedProps,
    std::vector<BakedQuadGpu>& outQuads,
    std::vector<RaymarchBoxGpu>* outBoxes) {
  auto getProp = [&](std::string_view key, std::string_view defVal) -> std::string_view {
    for (const auto& kv : sortedProps) {
      if (kv.first == key) return kv.second;
    }
    return defVal;
  };

  auto facingToRotY = [](std::string_view facing) -> int {
    if (facing == "west") return 90;
    if (facing == "north") return 180;
    if (facing == "east") return 270;
    return 0; // south (+Z)
  };

  auto emitRotatedBox = [&](float fx16, float fy16, float fz16,
                            float tx16, float ty16, float tz16,
                            int rotYDeg,
                            const std::array<uint16_t, 6>& faceTex,
                            const std::array<std::array<float, 4>, 6>& faceUv16,
                            uint32_t faceMask,
                            uint8_t tintMode = TM_None,
                            uint16_t fixedTint565 = 0xFFFFu) {
    const float fx = fx16 / 16.0f, fy = fy16 / 16.0f, fz = fz16 / 16.0f;
    const float tx = tx16 / 16.0f, ty = ty16 / 16.0f, tz = tz16 / 16.0f;
    auto rotPos = [&](Vec3 p) -> Vec3 {
      if (rotYDeg == 0) return p;
      Vec3 q = p - Vec3{0.5f, 0.5f, 0.5f};
      q = rotateAxisRad(q, 1, -static_cast<float>(rotYDeg) * kDegToRad);
      return q + Vec3{0.5f, 0.5f, 0.5f};
    };
    auto rotNormal = [&](Vec3 n) -> Vec3 {
      if (rotYDeg == 0) return n;
      return rotateAxisRad(n, 1, -static_cast<float>(rotYDeg) * kDegToRad);
    };

    std::array<uint16_t, 6> boxTex{};
    boxTex.fill(0xFFFFu);
    uint16_t boxFirstTex = 0xFFFFu;
    Vec3 boxMin{1e9f, 1e9f, 1e9f};
    Vec3 boxMax{-1e9f, -1e9f, -1e9f};
    bool hasBoxVert = false;

    for (uint8_t dir = 0; dir < 6; ++dir) {
      if ((faceMask & (1u << dir)) == 0u) continue;
      Vec3 c[4];
      switch (dir) {
        case 0: c[0] = {tx, ty, tz}; c[1] = {tx, fy, tz}; c[2] = {tx, fy, fz}; c[3] = {tx, ty, fz}; break;
        case 1: c[0] = {fx, ty, fz}; c[1] = {fx, fy, fz}; c[2] = {fx, fy, tz}; c[3] = {fx, ty, tz}; break;
        case 2: c[0] = {fx, ty, fz}; c[1] = {fx, ty, tz}; c[2] = {tx, ty, tz}; c[3] = {tx, ty, fz}; break;
        case 3: c[0] = {fx, fy, tz}; c[1] = {fx, fy, fz}; c[2] = {tx, fy, fz}; c[3] = {tx, fy, tz}; break;
        case 4: c[0] = {fx, ty, tz}; c[1] = {fx, fy, tz}; c[2] = {tx, fy, tz}; c[3] = {tx, ty, tz}; break;
        default: c[0] = {tx, ty, fz}; c[1] = {tx, fy, fz}; c[2] = {fx, fy, fz}; c[3] = {fx, ty, fz}; break;
      }
      const float u0 = faceUv16[dir][0] / 16.0f;
      const float v0 = faceUv16[dir][1] / 16.0f;
      const float u1 = faceUv16[dir][2] / 16.0f;
      const float v1 = faceUv16[dir][3] / 16.0f;
      const std::array<std::array<float, 2>, 4> uv = {{{{u0, v0}}, {{u0, v1}}, {{u1, v1}}, {{u1, v0}}}};

      const uint8_t rotDir = closestCardinalDir(rotNormal(kCardNormals[dir]));
      BakedQuadGpu bq{};
      for (int i = 0; i < 4; ++i) {
        const Vec3 rp = rotPos(c[i]);
        bq.pos[i][0] = rp.x;
        bq.pos[i][1] = rp.y;
        bq.pos[i][2] = rp.z;
        bq.uv[i][0] = uv[static_cast<size_t>(i)][0];
        bq.uv[i][1] = uv[static_cast<size_t>(i)][1];
        boxMin.x = std::min(boxMin.x, rp.x);
        boxMin.y = std::min(boxMin.y, rp.y);
        boxMin.z = std::min(boxMin.z, rp.z);
        boxMax.x = std::max(boxMax.x, rp.x);
        boxMax.y = std::max(boxMax.y, rp.y);
        boxMax.z = std::max(boxMax.z, rp.z);
        hasBoxVert = true;
      }
      bq.texLayer = faceTex[dir];
      bq.meta = packBakedQuadMeta(7u, rotDir, 0u, tintMode, true, fixedTint565);
      outQuads.push_back(bq);

      if (boxFirstTex == 0xFFFFu) {
        boxFirstTex = faceTex[dir];
      }
      if (boxTex[rotDir] == 0xFFFFu) {
        boxTex[rotDir] = faceTex[dir];
      }
    }
    if (outBoxes && hasBoxVert && boxFirstTex != 0xFFFFu) {
      outBoxes->push_back(buildRaymarchBoxGpu(
          boxMin, boxMax, boxTex, boxFirstTex, tintMode, false, fixedTint565, true));
    }
  };

  // 1. Chests (single, left, right)
  std::string_view chestBase = shortName;
  if (chestBase.starts_with("waxed_")) {
    chestBase.remove_prefix(6);
  }
  std::string chestPrefix;
  std::string fallbackStyle = "wood";
  if (chestBase == "chest") {
    chestPrefix = "entity/chest/normal";
  } else if (chestBase == "trapped_chest") {
    chestPrefix = "entity/chest/trapped";
    fallbackStyle = "trapped";
  } else if (chestBase == "ender_chest") {
    chestPrefix = "entity/chest/ender";
    fallbackStyle = "ender";
  } else if (chestBase == "copper_chest") {
    chestPrefix = "entity/chest/copper";
    fallbackStyle = "copper";
  } else if (chestBase == "exposed_copper_chest") {
    chestPrefix = "entity/chest/copper_exposed";
    fallbackStyle = "copper";
  } else if (chestBase == "weathered_copper_chest") {
    chestPrefix = "entity/chest/copper_weathered";
    fallbackStyle = "copper";
  } else if (chestBase == "oxidized_copper_chest") {
    chestPrefix = "entity/chest/copper_oxidized";
    fallbackStyle = "copper";
  }

  if (!chestPrefix.empty()) {
    const int rotY = facingToRotY(getProp("facing", "north"));
    std::string_view chestType = (chestBase == "ender_chest") ? std::string_view("single") : getProp("type", "single");
    const std::string sheetPath = (chestType == "left")
                                      ? (chestPrefix + "_left")
                                      : ((chestType == "right") ? (chestPrefix + "_right") : chestPrefix);

    // ChestModel uses ModelPart.Cube UVs, with Y increasing upwards.
    // The +Z face is the front (including the red trapped-chest trim).
    const bool left = chestType == "left", right = chestType == "right";
    const uint32_t seam = left ? 2u : right ? 1u : 0u;
    auto part = [&](int x, int y, int z, int w, int h, int d, int v, uint32_t faces,
                    std::string_view style) {
      const int u0[] = {d+w, 0, d+w, d, 2*d+w, d};
      const int v0[] = {v+d, v+d, v, v, v+d, v+d};
      std::array<uint16_t, 6> tex{};
      std::array<std::array<float,4>,6> uv{};
      faces &= ~seam;
      for (int i=0; i<6; ++i) {
        if (!(faces & (1u<<i))) continue;
        const bool side = i!=2 && i!=3;
        const int width = i<2 ? d : w, height = side ? h : d;
        tex[i] = getOrRegisterEntitySubTile(sheetPath,u0[i],v0[i],width,height,i!=3,style);
        uv[i] = {side ? float(width) : 0.f, 0.f, side ? 0.f : float(width), float(height)};
      }
      emitRotatedBox(x,y,z,x+w,y+h,z+d,rotY,tex,uv,faces);
    };
    const int x = left ? 0 : 1, width = left || right ? 15 : 14;
    // The closed lid covers the last row of the 10-pixel base. Drop that
    // row rather than stretching either texture or emitting coplanar faces.
    part(x,0,1,width,9,14,19,0x3b,fallbackStyle);
    part(x,9,1,width,5,14,0,0x37,fallbackStyle);
    part(left ? 0 : right ? 15 : 7,7,15,left || right ? 1 : 2,4,1,0,0x1f,"latch");
    return true;
  }

  // 2. Classic JAR fallback for Beds (*_bed when JAR lacks JSON elements)
  if (shortName.ends_with("_bed")) {
    const std::string color(shortName.substr(0, shortName.size() - 4));
    const uint16_t woolTex = getOrRegisterTexture("block/" + color + "_wool");
    const uint16_t whiteWoolTex = getOrRegisterTexture("block/white_wool");
    const uint16_t plankTex = getOrRegisterTexture("block/oak_planks");
    const int rotY = facingToRotY(getProp("facing", "north"));
    const bool isHead = (getProp("part", "head") == "head");

    auto fullUv = [](float u0, float v0, float u1, float v1) -> std::array<std::array<float, 4>, 6> {
      return {{{u0, v0, u1, v1}, {u0, v0, u1, v1}, {u0, v0, u1, v1},
               {u0, v0, u1, v1}, {u0, v0, u1, v1}, {u0, v0, u1, v1}}};
    };

    if (isHead) {
      std::array<uint16_t, 6> hTex{woolTex, woolTex, whiteWoolTex, plankTex, woolTex, woolTex};
      emitRotatedBox(0.0f, 3.0f, 0.0f, 16.0f, 9.0f, 16.0f, rotY, hTex, fullUv(0, 0, 16, 16), 0x3Fu);
      std::array<uint16_t, 6> legTex{plankTex, plankTex, plankTex, plankTex, plankTex, plankTex};
      emitRotatedBox(0.0f, 0.0f, 13.0f, 3.0f, 3.0f, 16.0f, rotY, legTex, fullUv(0, 0, 3, 3), 0x3Fu);
      emitRotatedBox(13.0f, 0.0f, 13.0f, 16.0f, 3.0f, 16.0f, rotY, legTex, fullUv(0, 0, 3, 3), 0x3Fu);
    } else {
      std::array<uint16_t, 6> fTex{woolTex, woolTex, woolTex, plankTex, woolTex, woolTex};
      emitRotatedBox(0.0f, 3.0f, 0.0f, 16.0f, 9.0f, 16.0f, rotY, fTex, fullUv(0, 0, 16, 16), 0x3Fu);
      std::array<uint16_t, 6> legTex{plankTex, plankTex, plankTex, plankTex, plankTex, plankTex};
      emitRotatedBox(0.0f, 0.0f, 0.0f, 3.0f, 3.0f, 3.0f, rotY, legTex, fullUv(0, 0, 3, 3), 0x3Fu);
      emitRotatedBox(13.0f, 0.0f, 0.0f, 16.0f, 3.0f, 3.0f, rotY, legTex, fullUv(0, 0, 3, 3), 0x3Fu);
    }
    return true;
  }

  // 3. Classic JAR fallback for Signs (*_sign, *_wall_sign, *_hanging_sign, *_wall_hanging_sign)
  auto extractWood = [](std::string_view name, std::string_view suffix) -> std::string {
    std::string w(name.substr(0, name.size() - suffix.size()));
    if (w == "crimson" || w == "warped") return w + "_planks";
    return w + "_planks";
  };

  if (shortName.ends_with("_wall_hanging_sign") || shortName.ends_with("_hanging_sign") ||
      shortName.ends_with("_wall_sign") || shortName.ends_with("_sign")) {
    std::string plankTexName = "block/oak_planks";
    if (shortName.ends_with("_wall_hanging_sign")) plankTexName = "block/" + extractWood(shortName, "_wall_hanging_sign");
    else if (shortName.ends_with("_hanging_sign")) plankTexName = "block/" + extractWood(shortName, "_hanging_sign");
    else if (shortName.ends_with("_wall_sign")) plankTexName = "block/" + extractWood(shortName, "_wall_sign");
    else if (shortName.ends_with("_sign")) plankTexName = "block/" + extractWood(shortName, "_sign");

    const uint16_t woodTex = getOrRegisterTexture(plankTexName);
    const uint16_t chainTex = getOrRegisterTexture("block/iron_block");
    std::array<uint16_t, 6> wTex{woodTex, woodTex, woodTex, woodTex, woodTex, woodTex};
    std::array<uint16_t, 6> cTex{chainTex, chainTex, chainTex, chainTex, chainTex, chainTex};
    auto boxUv = [](float w, float h) -> std::array<std::array<float, 4>, 6> {
      return {{{0, 0, w, h}, {0, 0, w, h}, {0, 0, w, w}, {0, 0, w, w}, {0, 0, w, h}, {0, 0, w, h}}};
    };

    if (shortName.ends_with("_wall_sign")) {
      const int rotY = facingToRotY(getProp("facing", "south"));
      emitRotatedBox(0.0f, 4.33f, 0.33f, 16.0f, 12.33f, 1.67f, rotY, wTex, boxUv(16, 8), 0x3Fu);
    } else if (shortName.ends_with("_wall_hanging_sign")) {
      const int rotY = facingToRotY(getProp("facing", "south"));
      emitRotatedBox(1.0f, 0.0f, 7.0f, 15.0f, 10.0f, 9.0f, rotY, wTex, boxUv(14, 10), 0x3Fu);
      emitRotatedBox(0.0f, 14.0f, 6.0f, 16.0f, 16.0f, 10.0f, rotY, wTex, boxUv(16, 2), 0x3Fu);
      emitRotatedBox(2.5f, 10.0f, 7.5f, 3.5f, 14.0f, 8.5f, rotY, cTex, boxUv(1, 4), 0x3Fu);
      emitRotatedBox(12.5f, 10.0f, 7.5f, 13.5f, 14.0f, 8.5f, rotY, cTex, boxUv(1, 4), 0x3Fu);
    } else if (shortName.ends_with("_hanging_sign")) {
      const int rotIdx = std::atoi(std::string(getProp("rotation", "0")).c_str()) & 15;
      const int rotY = ((rotIdx * 90 + 2) / 4) % 360;
      emitRotatedBox(1.0f, 0.0f, 7.0f, 15.0f, 10.0f, 9.0f, rotY, wTex, boxUv(14, 10), 0x3Fu);
      emitRotatedBox(2.5f, 10.0f, 7.5f, 3.5f, 16.0f, 8.5f, rotY, cTex, boxUv(1, 6), 0x3Fu);
      emitRotatedBox(12.5f, 10.0f, 7.5f, 13.5f, 16.0f, 8.5f, rotY, cTex, boxUv(1, 6), 0x3Fu);
    } else {
      const int rotIdx = std::atoi(std::string(getProp("rotation", "0")).c_str()) & 15;
      const int rotY = ((rotIdx * 90 + 2) / 4) % 360;
      emitRotatedBox(7.33f, 0.0f, 7.33f, 8.67f, 9.33f, 8.67f, rotY, wTex, boxUv(2, 9), 0x3Fu);
      emitRotatedBox(0.0f, 9.33f, 7.33f, 16.0f, 17.33f, 8.67f, rotY, wTex, boxUv(16, 8), 0x3Fu);
    }
    return true;
  }

  return false;
}

uint16_t ModelBaker::getOrRegisterTexture(std::string_view texRef, TextureAlphaKind* outAlpha) {
  const std::string norm = normalizeTextureRef(texRef);
  if (auto it = texLayerMap_.find(norm); it != texLayerMap_.end()) {
    if (outAlpha) {
      *outAlpha = loadTextureCached(norm).alphaKind;
    }
    return it->second;
  }

  const LoadedTexture& tex = loadTextureCached(norm);
  if (outAlpha) {
    *outAlpha = tex.alphaKind;
  }

  const uint16_t layerIdx = static_cast<uint16_t>(texLayerNames_.size());
  texLayerMap_.emplace(norm, layerIdx);
  texLayerNames_.push_back(norm);

  // Guarantee grass_block_side (L) is immediately followed by grass_block_side_overlay (L+1).
  if (norm == "block/grass_block_side") {
    const std::string ovNorm = "block/grass_block_side_overlay";
    if (texLayerMap_.find(ovNorm) == texLayerMap_.end()) {
      loadTextureCached(ovNorm);
      const uint16_t ovLayer = static_cast<uint16_t>(texLayerNames_.size());
      texLayerMap_.emplace(ovNorm, ovLayer);
      texLayerNames_.push_back(ovNorm);
    }
  }

  return layerIdx;
}

const json::Value* ModelBaker::loadBlockstateJson(const std::string& shortBlockName) {
  if (auto it = blockstateJsonCache_.find(shortBlockName); it != blockstateJsonCache_.end()) {
    return &it->second;
  }
  const std::string key = "bs:" + shortBlockName;
  if (missingJsonCache_.find(key) != missingJsonCache_.end()) {
    return nullptr;
  }
  std::string text;
  if (!hasJar_ || !jar_.readEntryText("assets/minecraft/blockstates/" + shortBlockName + ".json", text)) {
    missingJsonCache_.emplace(key, true);
    return nullptr;
  }
  json::Value parsed;
  if (!json::parse(text, parsed)) {
    missingJsonCache_.emplace(key, true);
    return nullptr;
  }
  auto [insIt, ok] = blockstateJsonCache_.emplace(shortBlockName, std::move(parsed));
  (void)ok;
  return &insIt->second;
}

const json::Value* ModelBaker::loadModelJson(const std::string& normModelPath) {
  if (auto it = modelJsonCache_.find(normModelPath); it != modelJsonCache_.end()) {
    return &it->second;
  }
  const std::string key = "md:" + normModelPath;
  if (missingJsonCache_.find(key) != missingJsonCache_.end()) {
    return nullptr;
  }
  std::string text;
  if (!hasJar_ || !jar_.readEntryText("assets/minecraft/models/block/" + normModelPath + ".json", text)) {
    missingJsonCache_.emplace(key, true);
    return nullptr;
  }
  json::Value parsed;
  if (!json::parse(text, parsed)) {
    missingJsonCache_.emplace(key, true);
    return nullptr;
  }
  auto [insIt, ok] = modelJsonCache_.emplace(normModelPath, std::move(parsed));
  (void)ok;
  return &insIt->second;
}

bool ModelBaker::resolveModel(const std::string& modelRef, ResolvedModel& out) {
  std::vector<const json::Value*> chain;
  std::string cur = normalizeModelRef(modelRef);
  for (int depth = 0; depth < 16 && !cur.empty(); ++depth) {
    const json::Value* mj = loadModelJson(cur);
    if (!mj) {
      break;
    }
    chain.push_back(mj);
    const std::string_view parent = mj->getString("parent");
    if (parent.empty()) {
      break;
    }
    cur = normalizeModelRef(parent);
  }
  if (chain.empty()) {
    return false;
  }

  out.found = true;
  out.ambientOcclusion = true;
  out.elements = nullptr;
  out.textures.clear();

  // Merge textures parent-to-child so child overrides parent.
  for (size_t i = chain.size(); i-- > 0;) {
    const json::Value* m = chain[i];
    if (const json::Value* texObj = m->find("textures"); texObj && texObj->isObject()) {
      for (const auto& kv : texObj->asObject()) {
        if (kv.second.isString()) {
          out.textures[kv.first] = TextureBinding{kv.second.asString(), false};
        } else if (kv.second.isObject()) {
          const std::string_view sp = kv.second.getString("sprite");
          if (!sp.empty()) {
            out.textures[kv.first] = TextureBinding{
                std::string(sp), kv.second.getBool("force_translucent", false)};
          }
        }
      }
    }
    if (const json::Value* aoVal = m->find("ambientocclusion"); aoVal && aoVal->isBool()) {
      out.ambientOcclusion = aoVal->asBool();
    }
    if (const json::Value* elemVal = m->find("elements"); elemVal && elemVal->isArray()) {
      out.elements = elemVal;
    }
  }
  return true;
}

void ModelBaker::bakeModelVariant(
    std::string_view shortBlockName,
    const std::vector<std::pair<std::string, std::string>>& sortedProps,
    const json::Value& variantObj,
    std::vector<BakedQuadGpu>& outQuads,
    bool& outSimpleCube,
    std::array<uint16_t, 6>& outSimpleCubeTex,
    bool& outSimpleCubeOccludes,
    bool& outHasAnyFace,
    std::vector<RaymarchBoxGpu>& outBoxes) {
  const auto modelRef = variantObj.getString("model");
  if (modelRef.empty()) return;
  auto rotation = [&](const char* axis) { return ((variantObj.getInt(axis, 0) % 360) + 360) % 360; };
  VariantKey key{std::string(shortBlockName), std::string(modelRef), rotation("x"), rotation("y"),
                 variantObj.getBool("uvlock", false), TM_None, 0xFFFFu};
  resolveTintForBlock(shortBlockName, sortedProps, key.tint, key.fixedTint);

  // Reuse each selected component, never the whole state. The caller still
  // evaluates multipart rules in order, waterlogging, PBR, LOD and fallbacks.
  auto append = [&](const VariantMesh& m) {
    outQuads.insert(outQuads.end(), m.quads.begin(), m.quads.end());
    outBoxes.insert(outBoxes.end(), m.boxes.begin(), m.boxes.end());
    outSimpleCube = m.simple;
    outSimpleCubeTex = m.tex;
    outSimpleCubeOccludes = m.occludes;
    outHasAnyFace = m.hasFace;
  };
  if (auto it = variants_.find(key); it != variants_.end()) {
    append(it->second);
    return;
  }
  VariantMesh mesh;
  buildVariant(key, mesh);
  append(mesh);
  // A pack with many unique models must not retain a second unbounded mesh.
  constexpr size_t budget = 16u * 1024u * 1024u;
  const size_t bytes = sizeof(VariantKey) + key.block.capacity() + key.model.capacity() +
                       sizeof(VariantMesh) + mesh.quads.capacity() * sizeof(BakedQuadGpu) +
                       mesh.boxes.capacity() * sizeof(RaymarchBoxGpu);
  if (bytes <= budget - variantBytes_) {
    variants_.emplace(std::move(key), std::move(mesh));
    variantBytes_ += bytes;
  }
}

void ModelBaker::buildVariant(const VariantKey& key, VariantMesh& mesh) {
  ResolvedModel model;
  if (!resolveModel(key.model, model) || !model.elements) return;
  const int rotX = key.rotX, rotY = key.rotY;
  const bool uvlock = key.uvlock;

  auto resolveTexAlias = [&](std::string ref, bool& outForceTranslucent) -> std::string {
    for (int hop = 0; hop < 16 && !ref.empty() && ref[0] == '#'; ++hop) {
      auto it = model.textures.find(ref.substr(1));
      if (it == model.textures.end()) {
        return {};
      }
      outForceTranslucent = outForceTranslucent || it->second.forceTranslucent;
      ref = it->second.sprite;
    }
    if (ref.empty() || ref[0] == '#' || ref == "missingno" || ref == "minecraft:missingno") {
      return {};
    }
    return ref;
  };

  auto applyBlockstateRot = [&](Vec3 p) -> Vec3 {
    Vec3 q = p - Vec3{0.5f, 0.5f, 0.5f};
    if (rotX != 0) {
      q = rotateAxisRad(q, 0, -static_cast<float>(rotX) * kDegToRad);
    }
    if (rotY != 0) {
      q = rotateAxisRad(q, 1, -static_cast<float>(rotY) * kDegToRad);
    }
    return q + Vec3{0.5f, 0.5f, 0.5f};
  };

  auto applyBlockstateRotDir = [&](Vec3 v) -> Vec3 {
    if (rotX != 0) {
      v = rotateAxisRad(v, 0, -static_cast<float>(rotX) * kDegToRad);
    }
    if (rotY != 0) {
      v = rotateAxisRad(v, 1, -static_cast<float>(rotY) * kDegToRad);
    }
    return v;
  };

  const auto& elems = model.elements->asArray();
  const bool candidateSimpleCube = (elems.size() == 1 && rotX == 0 && rotY == 0);
  uint32_t seenSimpleFaceMask = 0;
  bool simpleCubeFailed = !candidateSimpleCube;
  const bool stainedGlass = key.block.ends_with("_stained_glass");
  mesh.occludes = true;

  for (const auto& elem : elems) {
    if (!elem.isObject()) {
      continue;
    }
    const json::Value* fromArr = elem.find("from");
    const json::Value* toArr = elem.find("to");
    const json::Value* facesObj = elem.find("faces");
    if (!fromArr || !toArr || !facesObj ||
        fromArr->asArray().size() < 3 || toArr->asArray().size() < 3 || !facesObj->isObject()) {
      simpleCubeFailed = true;
      continue;
    }

    float fx16 = fromArr->asArray()[0].asFloat();
    float fy16 = fromArr->asArray()[1].asFloat();
    float fz16 = fromArr->asArray()[2].asFloat();
    float tx16 = toArr->asArray()[0].asFloat();
    float ty16 = toArr->asArray()[1].asFloat();
    float tz16 = toArr->asArray()[2].asFloat();

    // Anti-Z-fighting nudge for zero-thickness wall/floor plates (glow_lichen, sculk_vein, etc.)
    auto nudgeThinPlate = [](float& a16, float& b16) {
      if (std::abs(b16 - a16) < 1e-4f) {
        if (a16 <= 0.5f) {
          a16 = b16 = 0.25f;
        } else if (a16 >= 15.5f) {
          a16 = b16 = 15.75f;
        }
      }
    };
    nudgeThinPlate(fx16, tx16);
    nudgeThinPlate(fy16, ty16);
    nudgeThinPlate(fz16, tz16);

    const bool isFullBounds =
        (std::abs(fx16) < 1e-3f && std::abs(fy16) < 1e-3f && std::abs(fz16) < 1e-3f &&
         std::abs(tx16 - 16.0f) < 1e-3f && std::abs(ty16 - 16.0f) < 1e-3f && std::abs(tz16 - 16.0f) < 1e-3f);
    if (!isFullBounds) {
      simpleCubeFailed = true;
    }

    const json::Value* rotObj = elem.find("rotation");
    const bool hasElemRot = (rotObj && rotObj->isObject());
    if (hasElemRot) {
      simpleCubeFailed = true;
    }

    Vec3 elemOrigin{0.5f, 0.5f, 0.5f};
    int elemAxis = 1;
    float elemAngle = 0.0f;
    bool elemRescale = false;
    if (hasElemRot) {
      if (const json::Value* orig = rotObj->find("origin"); orig && orig->asArray().size() >= 3) {
        elemOrigin = {orig->asArray()[0].asFloat() / 16.0f,
                      orig->asArray()[1].asFloat() / 16.0f,
                      orig->asArray()[2].asFloat() / 16.0f};
      }
      const std::string_view axisStr = rotObj->getString("axis", "y");
      elemAxis = (axisStr == "x") ? 0 : ((axisStr == "z") ? 2 : 1);
      elemAngle = rotObj->getFloat("angle", 0.0f);
      elemRescale = rotObj->getBool("rescale", false);
    }

    const bool elemShade = elem.getBool("shade", true);

    const float fx = fx16 / 16.0f, fy = fy16 / 16.0f, fz = fz16 / 16.0f;
    const float tx = tx16 / 16.0f, ty = ty16 / 16.0f, tz = tz16 / 16.0f;

    bool elemHasFace = false;
    Vec3 elemBMin{1e9f, 1e9f, 1e9f};
    Vec3 elemBMax{-1e9f, -1e9f, -1e9f};
    std::array<uint16_t, 6> elemTex{};
    elemTex.fill(0xFFFFu);
    uint16_t elemFirstTex = 0xFFFFu;
    uint8_t elemTintMode = TM_None;
    uint16_t elemFixedTint565 = 0xFFFFu;
    bool elemHasCutout = false;
    bool elemHasTranslucent = false;

    for (uint8_t dir = 0; dir < 6; ++dir) {
      const json::Value* faceVal = facesObj->find(kFaceNames[dir]);
      if (!faceVal || !faceVal->isObject()) {
        continue;
      }

      bool forceTranslucent = false;
      std::string rawTex;
      if (const json::Value* texField = faceVal->find("texture")) {
        if (texField->isString()) {
          rawTex = texField->asString();
        } else if (texField->isObject()) {
          rawTex = std::string(texField->getString("sprite"));
          forceTranslucent = texField->getBool("force_translucent", false);
        }
      }
      const std::string texRef = resolveTexAlias(std::move(rawTex), forceTranslucent);
      if (texRef.empty()) {
        continue;
      }

      TextureAlphaKind alphaKind = TextureAlphaKind::Opaque;
      const uint16_t texLayer = getOrRegisterTexture(texRef, &alphaKind);
      mesh.hasFace = true;

      if (alphaKind != TextureAlphaKind::Opaque || forceTranslucent) {
        mesh.occludes = false;
      }

      // Base 4 corners matching terrain.vert CCW winding
      Vec3 c[4];
      float defUv16[4]{};
      switch (dir) {
      case 0: // east (+X)
        c[0] = {tx, ty, tz}; c[1] = {tx, fy, tz}; c[2] = {tx, fy, fz}; c[3] = {tx, ty, fz};
        defUv16[0] = 16.0f - tz16; defUv16[1] = 16.0f - ty16;
        defUv16[2] = 16.0f - fz16; defUv16[3] = 16.0f - fy16;
        break;
      case 1: // west (-X)
        c[0] = {fx, ty, fz}; c[1] = {fx, fy, fz}; c[2] = {fx, fy, tz}; c[3] = {fx, ty, tz};
        defUv16[0] = fz16; defUv16[1] = 16.0f - ty16;
        defUv16[2] = tz16; defUv16[3] = 16.0f - fy16;
        break;
      case 2: // up (+Y)
        c[0] = {fx, ty, fz}; c[1] = {fx, ty, tz}; c[2] = {tx, ty, tz}; c[3] = {tx, ty, fz};
        defUv16[0] = fx16; defUv16[1] = fz16;
        defUv16[2] = tx16; defUv16[3] = tz16;
        break;
      case 3: // down (-Y)
        c[0] = {fx, fy, tz}; c[1] = {fx, fy, fz}; c[2] = {tx, fy, fz}; c[3] = {tx, fy, tz};
        defUv16[0] = fx16; defUv16[1] = 16.0f - tz16;
        defUv16[2] = tx16; defUv16[3] = 16.0f - fz16;
        break;
      case 4: // south (+Z)
        c[0] = {fx, ty, tz}; c[1] = {fx, fy, tz}; c[2] = {tx, fy, tz}; c[3] = {tx, ty, tz};
        defUv16[0] = fx16; defUv16[1] = 16.0f - ty16;
        defUv16[2] = tx16; defUv16[3] = 16.0f - fy16;
        break;
      case 5: // north (-Z)
      default:
        c[0] = {tx, ty, fz}; c[1] = {tx, fy, fz}; c[2] = {fx, fy, fz}; c[3] = {fx, ty, fz};
        defUv16[0] = 16.0f - tx16; defUv16[1] = 16.0f - ty16;
        defUv16[2] = 16.0f - fx16; defUv16[3] = 16.0f - fy16;
        break;
      }

      float u0 = defUv16[0] / 16.0f;
      float v0 = defUv16[1] / 16.0f;
      float u1 = defUv16[2] / 16.0f;
      float v1 = defUv16[3] / 16.0f;
      bool customUv = false;
      if (const json::Value* uvArr = faceVal->find("uv"); uvArr && uvArr->asArray().size() >= 4) {
        u0 = uvArr->asArray()[0].asFloat() / 16.0f;
        v0 = uvArr->asArray()[1].asFloat() / 16.0f;
        u1 = uvArr->asArray()[2].asFloat() / 16.0f;
        v1 = uvArr->asArray()[3].asFloat() / 16.0f;
        if (std::abs(u0) > 1e-3f || std::abs(v0) > 1e-3f ||
            std::abs(u1 - 1.0f) > 1e-3f || std::abs(v1 - 1.0f) > 1e-3f) {
          customUv = true;
        }
      }

      const int faceRot = faceVal->getInt("rotation", 0);
      if (faceRot != 0 || customUv) {
        simpleCubeFailed = true;
      }

      const std::array<std::array<float, 2>, 4> baseUv = {{
          {{u0, v0}}, {{u0, v1}}, {{u1, v1}}, {{u1, v0}}
      }};
      const int rotSteps = ((faceRot / 90) % 4 + 4) % 4;
      std::array<std::array<float, 2>, 4> quadUv;
      for (int i = 0; i < 4; ++i) {
        quadUv[static_cast<size_t>(i)] = baseUv[static_cast<size_t>((i + rotSteps) % 4)];
      }

      // Element rotation + rescale
      if (hasElemRot && std::abs(elemAngle) > 1e-4f) {
        const float rad = elemAngle * kDegToRad;
        const float rescaleFactor = elemRescale ? (1.0f / std::max(0.1f, std::cos(std::abs(rad)))) : 1.0f;
        for (int i = 0; i < 4; ++i) {
          Vec3 q = c[i] - elemOrigin;
          if (elemRescale) {
            if (elemAxis != 0) q.x *= rescaleFactor;
            if (elemAxis != 1) q.y *= rescaleFactor;
            if (elemAxis != 2) q.z *= rescaleFactor;
          }
          c[i] = rotateAxisRad(q, elemAxis, rad) + elemOrigin;
        }
      }

      // Blockstate rotation
      if (rotX != 0 || rotY != 0) {
        for (int i = 0; i < 4; ++i) {
          c[i] = applyBlockstateRot(c[i]);
        }
      }

      const Vec3 rotNorm = applyBlockstateRotDir(kCardNormals[dir]);
      const uint8_t rotDir = closestCardinalDir(rotNorm);

      // UV lock compensation for blockstate x/y rotations
      if (uvlock && (rotX != 0 || rotY != 0)) {
        const Vec3 rRight = applyBlockstateRotDir(kCardRight[dir]);
        const Vec3 rDown = applyBlockstateRotDir(kCardDown[dir]);
        const Vec3 tRight = kCardRight[rotDir];
        const Vec3 tDown = kCardDown[rotDir];
        const float m00 = dot(rRight, tRight);
        const float m01 = dot(rDown, tRight);
        const float m10 = dot(rRight, tDown);
        const float m11 = dot(rDown, tDown);
        for (int i = 0; i < 4; ++i) {
          const float du = quadUv[static_cast<size_t>(i)][0] - 0.5f;
          const float dv = quadUv[static_cast<size_t>(i)][1] - 0.5f;
          quadUv[static_cast<size_t>(i)][0] = 0.5f + m00 * du + m01 * dv;
          quadUv[static_cast<size_t>(i)][1] = 0.5f + m10 * du + m11 * dv;
        }
      }

      // Cullface
      uint8_t cullDir = 7u;
      const std::string_view cullStr = faceVal->getString("cullface");
      if (!cullStr.empty() && !hasElemRot) {
        const uint8_t rawCull = parseFaceDir(cullStr);
        if (rawCull < 6u) {
          cullDir = closestCardinalDir(applyBlockstateRotDir(kCardNormals[rawCull]));
        }
      }

      // Tint
      uint8_t tintMode = TM_None;
      uint16_t fixedTint565 = 0xFFFFu;
      if (const json::Value* tintVal = faceVal->find("tintindex"); tintVal && tintVal->asInt(-1) >= 0) {
        tintMode = key.tint;
        fixedTint565 = key.fixedTint;
        simpleCubeFailed = true;
      }

      // Render pass from PNG alpha or 26.2 force_translucent flag
      const uint8_t renderPass =
          (forceTranslucent || alphaKind == TextureAlphaKind::Translucent)
              ? 2u
              : ((alphaKind == TextureAlphaKind::Cutout) ? 1u : 0u);
      // A stained glass cube uses the implicit six faces only when their
      // mappings and cull directions match the ordinary cube. Keep custom
      // geometry, panes, rotated UVs and mixed render passes on the quad path.
      if (stainedGlass ? (renderPass != 2u || cullDir != dir || !elemShade) : (renderPass != 0u)) {
        simpleCubeFailed = true;
      }

      const uint8_t shadeDir = elemShade ? rotDir : 6u;
      const bool useAo = model.ambientOcclusion && elemShade;

      BakedQuadGpu bq{};
      for (int i = 0; i < 4; ++i) {
        bq.pos[i][0] = c[i].x;
        bq.pos[i][1] = c[i].y;
        bq.pos[i][2] = c[i].z;
        bq.uv[i][0] = quadUv[static_cast<size_t>(i)][0];
        bq.uv[i][1] = quadUv[static_cast<size_t>(i)][1];
      }
      bq.texLayer = texLayer;
      bq.meta = packBakedQuadMeta(cullDir, shadeDir, renderPass, tintMode, useAo, fixedTint565);
      mesh.quads.push_back(bq);

      if (!simpleCubeFailed) {
        seenSimpleFaceMask |= (1u << dir);
        mesh.tex[dir] = texLayer;
      }

      elemHasFace = true;
      for (int i = 0; i < 4; ++i) {
        elemBMin.x = std::min(elemBMin.x, c[i].x);
        elemBMin.y = std::min(elemBMin.y, c[i].y);
        elemBMin.z = std::min(elemBMin.z, c[i].z);
        elemBMax.x = std::max(elemBMax.x, c[i].x);
        elemBMax.y = std::max(elemBMax.y, c[i].y);
        elemBMax.z = std::max(elemBMax.z, c[i].z);
      }
      Vec3 boxFaceNorm = kCardNormals[dir];
      if (hasElemRot && std::abs(elemAngle) > 1e-4f) {
        boxFaceNorm = rotateAxisRad(boxFaceNorm, elemAxis, elemAngle * kDegToRad);
      }
      boxFaceNorm = applyBlockstateRotDir(boxFaceNorm);
      const uint8_t boxDir = closestCardinalDir(boxFaceNorm);
      if (elemFirstTex == 0xFFFFu) {
        elemFirstTex = texLayer;
      }
      if (elemTex[boxDir] == 0xFFFFu) {
        elemTex[boxDir] = texLayer;
      }
      if (tintMode != TM_None && elemTintMode == TM_None) {
        elemTintMode = tintMode;
        elemFixedTint565 = fixedTint565;
      }
      if (renderPass == 1u) {
        elemHasCutout = true;
      } else if (renderPass == 2u) {
        elemHasTranslucent = true;
      }
    }
    if (elemHasFace && elemFirstTex != 0xFFFFu) {
      mesh.boxes.push_back(buildRaymarchBoxGpu(
          elemBMin, elemBMax, elemTex, elemFirstTex,
          elemTintMode, elemHasCutout, elemFixedTint565,
          false, elemHasTranslucent));
    }
  }

  mesh.simple = (!simpleCubeFailed && seenSimpleFaceMask == 0x3Fu);
}

// Pottery sherds are position data. Only call after reading the block entities,
// when we know that all pots can share four plain sides. The rim and its caps
// remain a single overhanging raster template.
void ModelBaker::bakePlainPotSides() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<BakedQuadGpu> sides;
  for (size_t sid = 0; sid < stateNames_.size(); ++sid) {
    if (stateNames_[sid] != "minecraft:decorated_pot") continue;
    auto& info = blockInfos_[sid];
    const uint32_t layer = info.meta & 15u;
    if (layer != RL_Air && layer != RL_Water) continue;
    if (sides.empty() && !bakeStaticDetail("decorated_pot",{},sides)) return;
    if (sides.size()!=4 || bakedQuads_.size()+4 > (1u<<20)) return;
    const bool wet = (info.meta & kBlockFlagWaterlogged) != 0;
    info.meta = packBlockMeta(RL_CustomModel, false, false, TM_None, 0, false, wet);
    info.bakedQuadOffset = uint32_t(bakedQuads_.size());
    info.bakedQuadCount = 4;
    const uint32_t tile = sides.front().texLayer;
    for (auto& pair : info.faceTex) pair = tile | (tile<<16);
    bakedQuads_.insert(bakedQuads_.end(),sides.begin(),sides.end());
    potSides_.insert(uint16_t(sid));
  }
}

// Reuse the raster model, but isolate each face in a block texture layer. This
// keeps unrelated parts of the skin out of its mip chain and avoids increasing
// every block layer to the size of a full entity skin.
bool ModelBaker::bakeStaticDetail(const std::string& name, std::string_view state,
                                  std::vector<BakedQuadGpu>& baked) {
  std::vector<BakedQuadGpu> faces;
  std::string skin;
  if (!buildStaticDetailMesh(name, state, skin, faces)) return false;
  const auto& sheet = loadEntitySheetCached(skin);
  if (sheet.rgba.empty()) return false;

  size_t count = 0;
  for (auto& q : faces) {
    const auto x0 = int(std::lround(std::min(q.uv[0][0], q.uv[2][0]) * sheet.width));
    const auto y0 = int(std::lround(std::min(q.uv[0][1], q.uv[2][1]) * sheet.height));
    const auto w = int(std::lround(std::abs(q.uv[0][0]-q.uv[2][0]) * sheet.width));
    const auto h = int(std::lround(std::abs(q.uv[0][1]-q.uv[2][1]) * sheet.height));
    if (x0 < 0 || y0 < 0 || w < 1 || h < 1 || x0+w > int(sheet.width) || y0+h > int(sheet.height))
      return false;
    const std::string key = "__face:" + skin + ":" + std::to_string(x0) + "," +
                            std::to_string(y0) + "," + std::to_string(w) + "," + std::to_string(h);
    if (!texLayerMap_.contains(key)) {
      LoadedTexture tile;
      uint32_t size = 16;
      while (size < uint32_t(std::max(w,h))) size *= 2;
      tile.width = tile.height = size;
      tile.fromJar = sheet.fromJar;
      tile.fromDir = sheet.fromDir;
      tile.rgba16.resize(size_t(size)*size*4);
      bool visible = false;
      for (uint32_t y = 0; y < size; ++y) {
        for (uint32_t x = 0; x < size; ++x) {
          const auto px = x0 + std::min(int(x), w-1);
          const auto py = y0 + std::min(int(y), h-1);
          auto src = sheet.rgba.data() + (size_t(py)*sheet.width+px)*4;
          visible |= src[3] != 0;
          std::copy_n(src, 4, tile.rgba16.data() + (size_t(y)*size+x)*4);
        }
      }
      if (!visible) continue; // e.g. an entirely empty second skin layer
      tile.alphaKind = classifyTextureAlpha(tile.rgba16);
      texCache_.emplace(key, std::move(tile));
      texLayerMap_.emplace(key, static_cast<uint16_t>(texLayerNames_.size()));
      texLayerNames_.push_back(key);
    }
    const auto& tile = texCache_.at(key);
    for (auto& pos : q.pos) {
      for (float& coord : pos) {
        if (coord < -1e-6f || coord > 1.000001f) return false;
        coord = std::clamp(coord, 0.f, 1.f);
      }
    }
    for (auto& uv : q.uv) {
      uv[0] = (uv[0]*sheet.width-x0)/tile.width;
      uv[1] = (uv[1]*sheet.height-y0)/tile.height;
    }
    Vec3 a{q.pos[0][0],q.pos[0][1],q.pos[0][2]};
    Vec3 b{q.pos[1][0],q.pos[1][1],q.pos[1][2]};
    Vec3 d{q.pos[3][0],q.pos[3][1],q.pos[3][2]};
    const auto u = b-a, v = d-a;
    const auto dir = closestCardinalDir({u.y*v.z-u.z*v.y,u.z*v.x-u.x*v.z,u.x*v.y-u.y*v.x});
    const auto pass = tile.alphaKind == TextureAlphaKind::Opaque ? 0u :
                      tile.alphaKind == TextureAlphaKind::Cutout ? 1u : 2u;
    q.meta = packBakedQuadMeta(7,dir,pass,TM_None,true);
    q.texLayer = texLayerMap_.at(key);
    faces[count++] = q;
  }
  if (!count || bakedQuads_.size()+baked.size()+count > (1u << 20)) return false;
  baked.insert(baked.end(),faces.begin(),faces.begin()+count);
  return true;
}

uint16_t ModelBaker::internBlockState(
    std::string_view blockName,
    const std::vector<std::pair<std::string, std::string>>& props) {

  std::string normName(blockName);
  if (normName.find(':') == std::string::npos) {
    normName = "minecraft:" + normName;
  }

  std::vector<std::pair<std::string, std::string>> sorted = props;
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
    return a.first < b.first;
  });

  uint32_t level = 0;
  bool isWaterlogged = false;
  std::string key = normName;
  if (!sorted.empty()) {
    key.push_back('|');
    for (size_t i = 0; i < sorted.size(); ++i) {
      if (i > 0) {
        key.push_back(',');
      }
      key.append(sorted[i].first);
      key.push_back('=');
      key.append(sorted[i].second);
      if (sorted[i].first == "waterlogged" && sorted[i].second == "true") {
        isWaterlogged = true;
      } else if (sorted[i].first == "level") {
        const auto& v = sorted[i].second;
        uint32_t value = 0;
        auto parsed = std::from_chars(v.data(), v.data() + v.size(), value);
        if (parsed.ec == std::errc{} && parsed.ptr == v.data() + v.size() && value <= 15)
          level = value;
      }
    }
  }

  std::lock_guard<std::mutex> lock(mutex_);
  if (auto it = stateCache_.find(key); it != stateCache_.end()) {
    if (it->second == uint16_t(RenderBlockId::Water)) usesWater_ = true;
    return it->second;
  }

  const std::string shortName = stripMinecraftNs(normName);

  // Fast-path aliases for common vanilla states
  if (shortName == "air" || shortName == "cave_air" || shortName == "void_air") {
    stateCache_.emplace(key, uint16_t{0});
    return 0u;
  }
  const bool lava = shortName == "lava";
  const bool pureFluid = lava || shortName == "water" || shortName == "bubble_column";
  // These plants implicitly contain source water without a waterlogged property.
  isWaterlogged |= shortName == "kelp" || shortName == "kelp_plant" ||
                   shortName == "seagrass" || shortName == "tall_seagrass";
  usesWater_ |= isWaterlogged || (pureFluid && !lava);
  usesLava_ |= lava;
  if (shortName == "grass_block") {
    bool snowy = false;
    for (const auto& kv : sorted) {
      if (kv.first == "snowy" && kv.second == "true") {
        snowy = true;
        break;
      }
    }
    if (!snowy) {
      const uint16_t id = static_cast<uint16_t>(RenderBlockId::GrassBlock);
      stateCache_.emplace(key, id);
      return id;
    }
  }

  if (blockInfos_.size() >= kMaxRenderBlocks) {
    return static_cast<uint16_t>(RenderBlockId::Stone);
  }

  // Fast-path leaf blocks when non-waterlogged
  if (!isWaterlogged && isLeafBlockName(shortName)) {
    if (shortName == "oak_leaves") {
      const uint16_t id = static_cast<uint16_t>(RenderBlockId::OakLeaves);
      stateCache_.emplace(key, id);
      return id;
    }
    if (shortName == "birch_leaves") {
      const uint16_t id = static_cast<uint16_t>(RenderBlockId::BirchLeaves);
      stateCache_.emplace(key, id);
      return id;
    }
    if (shortName == "spruce_leaves") {
      const uint16_t id = static_cast<uint16_t>(RenderBlockId::SpruceLeaves);
      stateCache_.emplace(key, id);
      return id;
    }
  }

  std::vector<BakedQuadGpu> baked;
  std::vector<RaymarchBoxGpu> stateBoxes;
  bool simpleCube = false;
  std::array<uint16_t, 6> simpleTex{};
  bool simpleOccludes = false;
  bool hasAnyFace = false;

  const json::Value* bsJson = pureFluid ? nullptr : loadBlockstateJson(shortName);
  if (bsJson) {
    if (const json::Value* variants = bsJson->find("variants"); variants && variants->isObject()) {
      const json::Value* bestVar = nullptr;
      int bestScore = -1;
      for (const auto& kv : variants->asObject()) {
        if (kv.first.empty()) {
          if (bestScore < 0) {
            bestScore = 0;
            bestVar = &kv.second;
          }
          continue;
        }
        bool allMatch = true;
        int condCount = 0;
        size_t pos = 0;
        while (pos <= kv.first.size()) {
          const size_t comma = kv.first.find(',', pos);
          const std::string_view part =
              (comma == std::string::npos)
                  ? std::string_view(kv.first).substr(pos)
                  : std::string_view(kv.first).substr(pos, comma - pos);
          const size_t eq = part.find('=');
          if (eq != std::string_view::npos) {
            const std::string_view k = part.substr(0, eq);
            const std::string_view v = part.substr(eq + 1);
            bool foundProp = false;
            for (const auto& p : sorted) {
              if (p.first == k && p.second == v) {
                foundProp = true;
                break;
              }
            }
            if (!foundProp) {
              allMatch = false;
              break;
            }
            ++condCount;
          }
          if (comma == std::string::npos) {
            break;
          }
          pos = comma + 1;
        }
        if (allMatch && condCount > bestScore) {
          bestScore = condCount;
          bestVar = &kv.second;
        }
      }

      if (bestVar) {
        const json::Value* chosen = bestVar->isArray()
                                        ? (!bestVar->asArray().empty() ? &bestVar->asArray()[0] : nullptr)
                                        : bestVar;
        if (chosen && chosen->isObject()) {
          bakeModelVariant(shortName, sorted, *chosen, baked, simpleCube,
                           simpleTex, simpleOccludes, hasAnyFace, stateBoxes);
        }
      }
    } else if (const json::Value* multipart = bsJson->find("multipart"); multipart && multipart->isArray()) {
      bool anyPart = false;
      for (const auto& rule : multipart->asArray()) {
        if (!rule.isObject()) {
          continue;
        }
        const json::Value* when = rule.find("when");
        if (when && !matchWhenClause(*when, sorted)) {
          continue;
        }
        const json::Value* apply = rule.find("apply");
        if (!apply) {
          continue;
        }
        const json::Value* chosen = apply->isArray()
                                        ? (!apply->asArray().empty() ? &apply->asArray()[0] : nullptr)
                                        : apply;
        if (chosen && chosen->isObject()) {
          bool partSimple = false;
          std::array<uint16_t, 6> partTex{};
          bool partOccludes = false;
          bool partHasFace = false;
          bakeModelVariant(shortName, sorted, *chosen, baked, partSimple,
                           partTex, partOccludes, partHasFace, stateBoxes);
          hasAnyFace = hasAnyFace || partHasFace;
          anyPart = true;
        }
      }
      (void)anyPart;
      simpleCube = false;
    }
  }

  // Preserve existing JSON faces, in particular the bell support.
  if (shortName != "decorated_pot" && bakeStaticDetail(shortName, key, baked)) {
    bakedDetails_.insert(static_cast<uint16_t>(blockInfos_.size()));
    hasAnyFace = true;
    simpleCube = false;
  }

  // Fallback if JAR is unavailable or blockstate/model lacked elements (e.g. chests, classic beds/signs)
  if (!pureFluid && !hasAnyFace) {
    if (shortName == "shulker_box" || shortName.ends_with("_shulker_box")) {
      uint8_t lid = 2; // up
      for (const auto& [prop, value] : sorted) {
        if (prop == "facing") lid = parseFaceDir(value);
      }
      simpleTex = shulkerBoxFaces(shortName, lid < 6 ? lid : 2);
      simpleCube = simpleOccludes = true;
    } else if (tryBakeBlockEntityFallback(shortName, sorted, baked, &stateBoxes)) {
      hasAnyFace = !baked.empty();
      simpleCube = false;
    } else if (!bsJson) {
      const uint16_t fallbackTex = getOrRegisterTexture("block/" + shortName);
      simpleCube = true;
      simpleTex.fill(fallbackTex);
      simpleOccludes = true;
    }
  }

  const uint16_t newId = static_cast<uint16_t>(blockInfos_.size());
  BlockRenderInfo info{};


  uint8_t newQuarterWeight = 4u;
  if (pureFluid) {
    // 0 = source, 1..7 = horizontal levels, 8..15 = falling (full amount).
    if (shortName == "bubble_column") level = 0;
    const uint32_t amount = level >= 8 ? 8 : 8 - level;
    const uint32_t still = lava ? getOrRegisterTexture("block/lava_still") : waterStillLayer_;
    info.fluidData = still | (amount << 12) | (uint32_t(lava) << 16) | (level << 25);
    for (auto& pair : info.faceTex) pair = still | (still << 16);
    const auto tint = lava ? TM_None : TM_Water;
    info.meta = packBlockMeta(RL_Water, false, true, tint);
    info.lodMeta = packBlockLodMeta(lava ? 1 : 3, 0, true, false, tint, false, false, 0xffff);
  } else if (!isWaterlogged && simpleCube &&
             std::all_of(baked.begin(), baked.end(), [](const auto& face) {
               // The implicit cube path has no per-face AO flag.
               return (face.meta & (1u << 11)) != 0;
             })) {
    info.faceTex[0] = static_cast<uint32_t>(simpleTex[0]) | (static_cast<uint32_t>(simpleTex[1]) << 16);
    info.faceTex[1] = static_cast<uint32_t>(simpleTex[2]) | (static_cast<uint32_t>(simpleTex[3]) << 16);
    info.faceTex[2] = static_cast<uint32_t>(simpleTex[4]) | (static_cast<uint32_t>(simpleTex[5]) << 16);
    const bool stainedGlass = shortName.ends_with("_stained_glass") && !baked.empty();
    info.meta = stainedGlass
        ? packBlockMeta(RL_TranslucentCube, false, true, TM_None) | kBlockFlagStainedGlass
        : packBlockMeta(RL_Opaque, simpleOccludes, false, TM_None);
    info.bakedQuadOffset = 0;
    info.bakedQuadCount = 0;
    const uint8_t lOcc = simpleOccludes && !stainedGlass ? 0x3Fu : 0u;
    info.lodMeta = packBlockLodMeta(stainedGlass ? 3u : 1u, lOcc, stainedGlass, false, TM_None, false, false, 0xFFFFu);
    info.lodFaceInset = 0u;
    newQuarterWeight = 4u;
  } else if (!baked.empty()) {
    const uint32_t offset = static_cast<uint32_t>(bakedQuads_.size());
    const uint32_t count = static_cast<uint32_t>(baked.size());
    if (offset + count <= (1u << 20)) {
      bakedQuads_.insert(bakedQuads_.end(), baked.begin(), baked.end());
      info.bakedQuadOffset = offset;
      info.bakedQuadCount = count;
    } else {
      info.bakedQuadOffset = 0;
      info.bakedQuadCount = 0;
    }

    float areaPass[3] = {0.0f, 0.0f, 0.0f};
    float totalArea = 0.0f;
    float bestDirArea[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    std::array<uint16_t, 6> lodTex{};
    lodTex.fill(static_cast<uint16_t>(baked[0].texLayer));
    float bestGlobalArea = -1.0f;
    uint16_t bestGlobalTex = static_cast<uint16_t>(baked[0].texLayer);
    float boundaryArea[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};

    float tintArea[6] = {};
    uint16_t bestFixedTint = 0xFFFFu;
    float bestFixedArea = -1.0f;

    float bMinX = 1.0f, bMinY = 1.0f, bMinZ = 1.0f;
    float bMaxX = 0.0f, bMaxY = 0.0f, bMaxZ = 0.0f;

    for (const BakedQuadGpu& bq : baked) {
      float qMinX = bq.pos[0][0], qMaxX = bq.pos[0][0];
      float qMinY = bq.pos[0][1], qMaxY = bq.pos[0][1];
      float qMinZ = bq.pos[0][2], qMaxZ = bq.pos[0][2];
      for (int vi = 1; vi < 4; ++vi) {
        qMinX = std::min(qMinX, bq.pos[vi][0]); qMaxX = std::max(qMaxX, bq.pos[vi][0]);
        qMinY = std::min(qMinY, bq.pos[vi][1]); qMaxY = std::max(qMaxY, bq.pos[vi][1]);
        qMinZ = std::min(qMinZ, bq.pos[vi][2]); qMaxZ = std::max(qMaxZ, bq.pos[vi][2]);
      }
      bMinX = std::min(bMinX, std::clamp(qMinX, 0.0f, 1.0f));
      bMinY = std::min(bMinY, std::clamp(qMinY, 0.0f, 1.0f));
      bMinZ = std::min(bMinZ, std::clamp(qMinZ, 0.0f, 1.0f));
      bMaxX = std::max(bMaxX, std::clamp(qMaxX, 0.0f, 1.0f));
      bMaxY = std::max(bMaxY, std::clamp(qMaxY, 0.0f, 1.0f));
      bMaxZ = std::max(bMaxZ, std::clamp(qMaxZ, 0.0f, 1.0f));

      const Vec3 d1{bq.pos[2][0] - bq.pos[0][0], bq.pos[2][1] - bq.pos[0][1], bq.pos[2][2] - bq.pos[0][2]};
      const Vec3 d2{bq.pos[3][0] - bq.pos[1][0], bq.pos[3][1] - bq.pos[1][1], bq.pos[3][2] - bq.pos[1][2]};
      const Vec3 c{d1.y * d2.z - d1.z * d2.y, d1.z * d2.x - d1.x * d2.z, d1.x * d2.y - d1.y * d2.x};
      const float len = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z);
      const float area = 0.5f * len;
      if (area <= 1e-6f) continue;

      const Vec3 norm = {c.x / len, c.y / len, c.z / len};
      const uint8_t cullDir = static_cast<uint8_t>(bq.meta & 0x7u);
      const uint8_t dir = (cullDir < 6u) ? cullDir : closestCardinalDir(norm);
      const uint8_t rPass = std::min<uint8_t>(2u, static_cast<uint8_t>((bq.meta >> 6) & 0x3u));
      const uint8_t qTint = static_cast<uint8_t>((bq.meta >> 8) & 0x7u);
      const uint16_t qFixed = static_cast<uint16_t>(bq.meta >> 16);

      areaPass[rPass] += area;
      totalArea += area;

      if (area > bestGlobalArea) {
        bestGlobalArea = area;
        bestGlobalTex = static_cast<uint16_t>(bq.texLayer);
      }
      if (area > bestDirArea[dir]) {
        bestDirArea[dir] = area;
        lodTex[dir] = static_cast<uint16_t>(bq.texLayer);
      }
      if (rPass == 0u) {
        if (dir == 0u && qMinX >= 0.90f) boundaryArea[0] += area;
        else if (dir == 1u && qMaxX <= 0.10f) boundaryArea[1] += area;
        else if (dir == 2u && qMinY >= 0.90f) boundaryArea[2] += area;
        else if (dir == 3u && qMaxY <= 0.10f) boundaryArea[3] += area;
        else if (dir == 4u && qMinZ >= 0.90f) boundaryArea[4] += area;
        else if (dir == 5u && qMaxZ <= 0.10f) boundaryArea[5] += area;
      }
      if (qTint < 6u) {
        tintArea[qTint] += area;
      }
      if (qTint == TM_FixedTint && area > bestFixedArea) {
        bestFixedArea = area;
        bestFixedTint = qFixed;
      }
    }

    for (size_t d = 0; d < 6; ++d) {
      if (bestDirArea[d] <= 0.0f) {
        lodTex[d] = bestGlobalTex;
      }
    }

    uint8_t domTint = TM_None;
    float domTintArea = 0.0f;
    for (uint8_t tm = 1u; tm < 6u; ++tm) {
      if (tintArea[tm] > domTintArea) {
        domTintArea = tintArea[tm];
        domTint = tm;
      }
    }
    if (totalArea <= 0.0f || domTintArea < totalArea * 0.25f) {
      domTint = TM_None;
    }
    const uint16_t lodFixedTint = (domTint == TM_FixedTint) ? bestFixedTint : 0xFFFFu;

    const bool isStair = shortName.ends_with("_stairs");
    const bool isLeaf = isLeafBlockName(shortName);
    uint8_t lodClass = 1u;
    if (totalArea > 0.0f && areaPass[2] > 0.35f * totalArea) {
      lodClass = 3u;
    } else if (isStair) {
      lodClass = 1u;
    } else if (isLeaf || (totalArea > 0.0f && areaPass[1] > 0.35f * totalArea)) {
      lodClass = 2u;
    } else {
      lodClass = 1u;
    }

    uint8_t lodFaceOccludes = 0u;
    if (lodClass == 1u) {
      if (isStair) {
        lodFaceOccludes = 0x3Fu;
      } else {
        for (uint8_t d = 0u; d < 6u; ++d) {
          if (boundaryArea[d] > 0.80f) {
            lodFaceOccludes |= static_cast<uint8_t>(1u << d);
          }
        }
      }
    }

    // Unlike the LOD mask, a stair only blocks its actual full faces.
    for (uint32_t d = 0; d < 6; ++d)
      if (boundaryArea[d] >= 0.999f) info.fluidData |= 1u << (19 + d);
    const float bxSpan = std::max(0.0f, bMaxX - bMinX);
    const float bySpan = std::max(0.0f, bMaxY - bMinY);
    const float bzSpan = std::max(0.0f, bMaxZ - bMinZ);
    const float bboxVol = bxSpan * bySpan * bzSpan;
    const bool isFullThinTall = (bySpan >= 0.85f && (bxSpan >= 0.45f || bzSpan >= 0.45f) && bboxVol < 0.35f);
    const bool isTinyPointDecor = !isStair && !isLeaf && !isFullThinTall && (bboxVol < 0.14f || totalArea < 1.35f);
    const bool lodIsThin = isTinyPointDecor || isFullThinTall;
    if (isStair || isLeaf || lodFaceOccludes == 0x3Fu || bboxVol >= 0.85f) {
      newQuarterWeight = 4u;
    } else if (isTinyPointDecor) {
      newQuarterWeight = 1u;
    } else if (isFullThinTall) {
      newQuarterWeight = 2u;
    } else {
      newQuarterWeight = 3u;
    }

    uint32_t lodInset = 0u;
    if (!isStair && lodFaceOccludes != 0x3Fu && bMaxX >= bMinX && bMaxY >= bMinY && bMaxZ >= bMinZ) {
      auto packInset = [](float dist) -> uint32_t {
        const int v = static_cast<int>(std::lround(std::clamp(dist, 0.0f, 1.0f) * 16.0f));
        return static_cast<uint32_t>(std::clamp(v, 0, 15));
      };
      lodInset = (packInset(1.0f - bMaxX)) |
                 (packInset(bMinX) << 5) |
                 (packInset(1.0f - bMaxY) << 10) |
                 (packInset(bMinY) << 15) |
                 (packInset(1.0f - bMaxZ) << 20) |
                 (packInset(bMinZ) << 25);
    }

    info.faceTex[0] = static_cast<uint32_t>(lodTex[0]) | (static_cast<uint32_t>(lodTex[1]) << 16);
    info.faceTex[1] = static_cast<uint32_t>(lodTex[2]) | (static_cast<uint32_t>(lodTex[3]) << 16);
    info.faceTex[2] = static_cast<uint32_t>(lodTex[4]) | (static_cast<uint32_t>(lodTex[5]) << 16);
    const bool occludes = !isWaterlogged && simpleCube && simpleOccludes;
    const bool cullSame =
        shortName.ends_with("_stained_glass") ||
        shortName.ends_with("_stained_glass_pane") ||
        shortName == "glass_pane" ||
        shortName == "tinted_glass" ||
        shortName == "slime_block" ||
        shortName == "honey_block" ||
        shortName == "ice" ||
        shortName == "glass";
    const uint8_t metaTintMode = (domTint == TM_FixedTint) ? TM_None : domTint;
    info.meta = packBlockMeta(RL_CustomModel, occludes, cullSame, metaTintMode, 0, isLeaf, isWaterlogged);

    const bool lodCullSame = cullSame || isLeaf || (shortName == "iron_bars") || isStair;
    const bool lodDoubleSided = (lodClass == 2u);
    info.lodMeta = packBlockLodMeta(lodClass, lodFaceOccludes, lodCullSame, lodDoubleSided,
                                    domTint, lodIsThin, isStair, lodFixedTint);
    info.lodFaceInset = lodInset;
    if (!stateBoxes.empty()) {
      const uint32_t boxOffset = static_cast<uint32_t>(raymarchBoxes_.size());
      const uint32_t boxCount = static_cast<uint32_t>(std::min<size_t>(stateBoxes.size(), 24u));
      raymarchBoxes_.insert(raymarchBoxes_.end(), stateBoxes.begin(),
                            stateBoxes.begin() + static_cast<ptrdiff_t>(boxCount));
      info.pad[0] = boxOffset;
      info.pad[1] = boxCount;
      info.pad[2] = 0u;
    }
  } else if (isWaterlogged) {
    info.meta = packBlockMeta(RL_Water, false, true, TM_Water, 0, false, true);
    info.lodMeta = packBlockLodMeta(3u, 0u, true, false, TM_Water, false, false, 0xFFFFu);
    info.lodFaceInset = 0u;
    newQuarterWeight = 4u;
  } else {
    info.meta = packBlockMeta(RL_Air, false, false, TM_None, 0, false, false);
    info.lodMeta = packBlockLodMeta(0u, 0u, false, false, TM_None, false, false, 0xFFFFu);
    info.lodFaceInset = 0u;
    newQuarterWeight = 0u;
  }

  if (isWaterlogged && !pureFluid) info.fluidData |= waterStillLayer_ | (8u << 12);
  info.pad[2] = classifyBlockPbrMaterial(shortName, sorted);
  blockInfos_.push_back(info);
  lodQuarterWeights_.push_back(newQuarterWeight);
  stateNames_.push_back(normName);
  if (sorted.empty()) {
    stateDescriptions_.push_back(normName);
  } else {
    std::string desc = normName;
    desc.push_back('[');
    for (size_t i = 0; i < sorted.size(); ++i) {
      if (i > 0) {
        desc.push_back(',');
      }
      desc.append(sorted[i].first);
      desc.push_back('=');
      desc.append(sorted[i].second);
    }
    desc.push_back(']');
    stateDescriptions_.push_back(std::move(desc));
  }
  stateCache_.emplace(key, newId);
  return newId;
}

AssetPack ModelBaker::finalizeAssetPack() {
  std::lock_guard<std::mutex> lock(mutex_);

  AssetPack pack;
  pack.colormaps = colormaps_;
  pack.hasFluids = usesWater_ || usesLava_;
  pack.blockInfos = blockInfos_;
  for (size_t i = 0; i < pack.blockInfos.size(); ++i) {
    auto& info = pack.blockInfos[i];
    const auto& name = stateNames_[i];
    const bool overlay = name.ends_with("glass") || name.ends_with("glass_pane") ||
                         name.ends_with("_leaves") || name.ends_with(":ice") ||
                         name.ends_with(":frosted_ice") || name.ends_with(":slime_block") ||
                         name.ends_with(":honey_block");
    if (overlay) info.fluidData |= 1u << 18;
    if (info.meta & (1u << 4)) info.fluidData |= 0x3fu << 19;
    if (overlay || (info.fluidData & (0x3fu << 19)) || name.ends_with("_stairs") ||
        name.ends_with("_slab") || name.ends_with("_wall") || name.ends_with("_fence") ||
        name.ends_with("chest")) info.fluidData |= 1u << 17;
  }
  pack.bakedQuads = bakedQuads_;
  // Include late-bound block entities. Leave cached source geometry and UVs intact.
  for (auto& block : pack.blockInfos) {
    if (!block.bakedQuadCount) continue;
    auto* faces = pack.bakedQuads.data() + block.bakedQuadOffset;
    bakeModelBounds(faces, block.bakedQuadCount);
    if (bakeAxisPlanes(faces, block.bakedQuadCount)) block.meta |= kBlockFlagAxisModel;
  }
  pack.raymarchBoxes = raymarchBoxes_;

  const uint32_t layerCount = static_cast<uint32_t>(texLayerNames_.size());
  std::vector<std::vector<uint8_t>> baseRgba(layerCount);
  std::vector<bool> isCutout(layerCount, false);
  uint32_t maxTileSize = 16u;

  for (uint32_t i = 0; i < layerCount; ++i) {
    const LoadedTexture& tex = loadTextureCached(texLayerNames_[i]);
    baseRgba[i] = tex.rgba16;
    isCutout[i] = (tex.alphaKind == TextureAlphaKind::Cutout);
    // Unused 32px flow sheets must not double the tile size of dry scenes.
    if (usesWater_ || usesLava_ || i < waterStillLayer_ || i >= waterStillLayer_ + 5u)
      maxTileSize = std::max(maxTileSize, tex.width);
    if (tex.fromJar) {
      ++pack.loadedFromJar;
    } else if (tex.fromDir) {
      ++pack.loadedFromDir;
    } else {
      ++pack.generatedFallback;
    }
  }

  trimBlockTextures(baseRgba, pack.bakedQuads, pack.blockInfos, waterStillLayer_);
  buildAtlasFromLayers(baseRgba, isCutout, pack.blockTextures, maxTileSize);
  return pack;
}

void ModelBaker::releaseTransientCaches() {
  std::lock_guard<std::mutex> lock(mutex_);
  variants_.clear();
  variantBytes_ = 0;
  std::unordered_map<std::string, LoadedTexture>{}.swap(texCache_);
  std::unordered_map<std::string, EntitySheet>{}.swap(entitySheetCache_);
  std::unordered_map<std::string, json::Value>{}.swap(blockstateJsonCache_);
  std::unordered_map<std::string, json::Value>{}.swap(modelJsonCache_);
  std::unordered_map<std::string, bool>{}.swap(missingJsonCache_);
}

} // namespace tuff::vkc
