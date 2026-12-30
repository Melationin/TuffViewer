#pragma once

#include "entity_types.hpp"
#include <glm/gtc/matrix_transform.hpp>

namespace tuff::vkc {

// Local block coordinates run from zero to one, not from -0.5 to +0.5.
inline glm::mat4 displayTransform(const SchematicEntity& e) {
  glm::mat4 tr(1.f);
  if (e.hasDisplayTransform)
    for (int r=0;r<4;++r)
      for (int c=0;c<4;++c) tr[c][r]=e.displayTransform[4*r+c];
  auto yaw=glm::rotate(glm::mat4(1.f),glm::radians(-e.yaw),glm::vec3(0,1,0));
  return glm::rotate(yaw,glm::radians(e.pitch),glm::vec3(1,0,0))*tr;
}

inline glm::vec3 displayExtent(const glm::mat4& tr) {
  return (glm::abs(glm::vec3(tr[0]))+glm::abs(glm::vec3(tr[1]))+glm::abs(glm::vec3(tr[2])))*.5f;
}

} // namespace tuff::vkc
