#pragma once
#include <optional>
#include <utility>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace tuff::vkc {

// Parsed entity from .litematic / .schem / .nbt (world-space coordinates).
struct SchematicEntity {
  std::string id; // e.g. "minecraft:creeper", "minecraft:item_frame"
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
  float yaw = 0.0f;   // Minecraft yaw in degrees (0 = +Z South, 90 = -X West)
  float pitch = 0.0f; // Minecraft pitch in degrees

  // Hanging / attachment data (item_frame, glow_item_frame, painting)
  int32_t facing = -1; // Frames: down/up/north/south/west/east. Paintings: south/west/north/east.
  int32_t tileX = 0;
  int32_t tileY = 0;
  int32_t tileZ = 0;
  bool hasTilePos = false;

  // Common state flags
  bool invisible = false;
  bool isBaby = false;
  bool sitting = false;
  bool sleeping = false;
  bool noBasePlate = false;
  bool showArms = false;
  bool smallArmorStand = false;
  bool sheared = false;
  bool chestedHorse = false;

  // Variant / sizing fields
  int32_t size = 0;         // slime / magma_cube / phantom size
  int32_t variantInt = -1;  // llama / horse / rabbit / tropical_fish / etc.
  int32_t collarColor = -1; // wolf / cat / sheep dye color (0..15)
  std::string variantStr;   // fox.Type, panda.MainGene, boat.Type, painting.variant, villager.type
  std::string professionStr;// villager / zombie_villager profession

  // Held / framed / dropped item & armor
  std::string itemId;       // Item.id (dropped item, item_frame, item_display)
  int32_t itemRotation = 0; // item_frame ItemRotation (0..7, 45 deg increments)
  std::array<std::string, 4> armorItems{}; // [0]=boots, [1]=leggings, [2]=chestplate, [3]=helmet
  std::array<std::string, 2> handItems{};  // [0]=mainHand, [1]=offHand

  // Block display / falling block / minecart custom display
  std::string blockStateName;
  std::optional<int32_t> cartDisplayOffset;
  std::vector<std::pair<std::string,std::string>> blockStateProperties;
  bool cartHasFuel = false;
  std::array<float, 16> displayTransform{};
  bool hasDisplayTransform = false;

  // Armor stand pose angles in degrees (X, Y, Z Euler)
  std::array<float, 3> poseHead{0.0f, 0.0f, 0.0f};
  std::array<float, 3> poseBody{0.0f, 0.0f, 0.0f};
  std::array<float, 3> poseLeftArm{-10.0f, 0.0f, -10.0f};
  std::array<float, 3> poseRightArm{-15.0f, 0.0f, 10.0f};
  std::array<float, 3> poseLeftLeg{-1.0f, 0.0f, -1.0f};
  std::array<float, 3> poseRightLeg{1.0f, 0.0f, 1.0f};
  bool hasCustomPose = false;
};

// Parsed sign face text (MC 1.20+ front_text/back_text and legacy Text1..Text4).
struct SignFaceText {
  std::array<std::string, 4> lines{};
  std::string color = "black";
  bool glowing = false;

  bool hasAnyText() const noexcept {
    for (const auto& s : lines) {
      if (!s.empty()) return true;
    }
    return false;
  }
};

// Sparse per-position rendering data. Geometry comes from the final block state.
struct SchematicBlockDetail {
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
  SignFaceText front{};
  SignFaceText back{};
  std::vector<std::pair<std::string,std::string>> patterns;
  std::array<std::string,4> sherds{}; // back, left, right, front
};

// Vertex format for shared entity mesh templates (32 bytes).
struct EntityVertex {
  float pos[3];    // Local template-space position in blocks
  float normal[3]; // Local template-space unit normal
  float uv[2];     // Normalized [0..1] UV within the texture's active region
};
static_assert(sizeof(EntityVertex) == 32, "EntityVertex must be 32 bytes");

// Shared indexed triangle mesh template (one per entity/item archetype).
struct EntityMeshTemplate {
  uint32_t vertexOffset = 0;
  uint32_t indexOffset = 0;
  uint32_t indexCount = 0;
  std::string debugName;
};

// One std430 uvec4 per placement, followed by a shared table of five
// uvec4s per style. Keep all floats at their original precision.
struct EntityPlacement {
  float x, y, z;
  uint32_t style; // palette index on CPU, absolute uvec4 offset after packing
};
struct EntityStyle {
  float columns[12]; // first three columns of the model matrix
  float uvRect[4];
  uint32_t texLayer, tintRgba, flags;
  float w; // fourth component of the translation column
};
static_assert(sizeof(EntityPlacement) == 16 && offsetof(EntityPlacement, style) == 12);
static_assert(sizeof(EntityStyle) == 80 && offsetof(EntityStyle, uvRect) == 48 &&
              offsetof(EntityStyle, texLayer) == 64 && offsetof(EntityStyle, w) == 76);

class EntityInstanceStream {
  std::vector<std::byte> bytes_;
  size_t count_ = 0;
  static constexpr size_t styleStride = sizeof(EntityStyle) / sizeof(EntityPlacement);

 public:
  size_t size() const noexcept { return count_; }
  bool empty() const noexcept { return !count_; }
  size_t byteSize() const noexcept { return bytes_.size(); }
  const void* data() const noexcept { return bytes_.data(); }

  void prepare(size_t count, const std::vector<EntityStyle>& styles) {
    constexpr size_t maxWords = UINT32_MAX / sizeof(EntityPlacement);
    if (count > maxWords || styles.size() > (maxWords - count) / styleStride)
      throw std::length_error("Entity instance buffer exceeds 4 GiB");
    const size_t header = count * sizeof(EntityPlacement);
    const size_t palette = styles.size() * sizeof(EntityStyle);
    bytes_.resize(header + palette);
    count_ = count;
    if (palette) std::memcpy(bytes_.data() + header, styles.data(), palette);
  }

  void write(size_t index, EntityPlacement p) {
    p.style = uint32_t(count_ + p.style * styleStride);
    std::memcpy(bytes_.data() + index * sizeof(p), &p, sizeof(p));
  }
};

// Contiguous range of instances sharing one EntityMeshTemplate (1 vkCmdDrawIndexed call).
struct EntityDrawBatch {
  uint32_t templateId = 0;
  uint32_t firstInstance = 0;
  uint32_t instanceCount = 0;
};

// Crisp 2D texture array holding all referenced entity & item textures (1:1 texels, top-left aligned).
struct EntityTextureAtlas {
  uint32_t width = 128;
  uint32_t height = 128;
  uint32_t layerCount = 0;
  std::vector<uint8_t> rgbaLayers; // layerCount * width * height * 4
};

// Grid-local affine box. Keeping the centre separate from the inverse
// avoids subtracting large scaled translations for very thin displays.
struct TranslucentDisplay {
  std::array<float,3> lo, hi, center;
  std::array<float,9> inverse;
  uint32_t state;
};

// Complete GPU-ready instanced entity scene.
struct EntityRenderScene {
  // Double-precision world origin subtracted from each placement
  // so float32 mat4 stays razor-precise even at huge coordinates.
  double originX = 0.0;
  double originY = 0.0;
  double originZ = 0.0;

  std::vector<EntityVertex> vertices;
  std::vector<uint32_t> indices;
  std::vector<EntityMeshTemplate> templates;
  std::vector<TranslucentDisplay> displays;
  // The tail of the same instance stream contains translucent entity parts.
  // Keep their centres on the CPU to sort without duplicating GPU styles.
  struct AlphaPart {
    float x,y,z;
    uint32_t templateId;
  };
  std::vector<AlphaPart> alphaParts;
  uint32_t firstAlpha = 0;
  uint32_t stencilLayers = 0; // Safe sample cutoff, or zero for general alpha blending.
  // For a stack of parallel sheets, centre depth along the camera's view
  // direction is not a valid ordering if the sheets are laterally offset.
  std::array<double,3> alphaPlaneNormal{};
  EntityInstanceStream instances;
  std::vector<EntityDrawBatch> batches;
  EntityTextureAtlas texAtlas;

  // Entities | fixed block details | signs. The middle range stays visible
  // regardless of the two independent UI toggles.
  bool useEntityBvh = false;
  bool entityHardwareRT = false;
  uint32_t blockBatchCount = 0;
  uint32_t entityBatchCount = 0;
  uint32_t signCount = 0;
  uint32_t parsedEntityCount = 0;
  double buildMs = 0.0;

  bool empty() const noexcept { return instances.empty() || (batches.empty() && alphaParts.empty()); }

  void clearCpuData() {
    std::vector<EntityVertex>().swap(vertices);
    std::vector<uint32_t>().swap(indices);
    instances = {};
    std::vector<uint8_t>().swap(texAtlas.rgbaLayers);
  }
};

} // namespace tuff::vkc
