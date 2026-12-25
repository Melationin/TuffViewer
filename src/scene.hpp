#pragma once

#include "entity_types.hpp"

#include "dda_renderer/api.hpp"
#include "assets.hpp"
#include "load_progress.hpp"

namespace tuff::vkc { class ModelBaker; struct LoadedSchematic; }

namespace dda {

struct SceneBounds {
  int32_t minX, minY, minZ, maxX, maxY, maxZ;
};

struct Scene {
  SceneBounds bounds{};
  tuff::vkc::EntityRenderScene details;
  tuff::vkc::RaymarchWorldData world;
  tuff::vkc::AssetPack assets;
};

// Consume the block sections using the same sparse DDA packer as file import.
bool packLiveScene(tuff::vkc::LoadedSchematic&, tuff::vkc::RaymarchWorldData&, std::string&);

bool loadScene(const RenderOptions& opts, Scene& scene, RenderResult& result, std::string& error,
               bool withDetails = false, tuff::vkc::ModelBaker* preparedBaker = nullptr,
               uint32_t maxDecodeWorkers = 0, tuff::vkc::LoadProgress progress = {});

} // namespace dda
