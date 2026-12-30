#pragma once

#include "dda_renderer/api.hpp"

// Keep existing dda:: clients on the same API and implementation.
namespace tuff::render {
using dda::Backend;
using dda::CameraOverride;
using dda::RenderOptions;
using dda::RenderResult;
using dda::renderSchematic;
} // namespace tuff::render
