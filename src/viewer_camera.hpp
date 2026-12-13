#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>

#include "headless_snapshot.hpp"
#include "scene.hpp"

namespace viewer {

struct Camera {
  static constexpr float pi = std::numbers::pi_v<float>;
  tuff::vkc::CameraPose pose{0, 0, 0, -0.75f * pi, -0.15f * pi};
  double speed = 12.0;
  float fov = 45;
  float sensitivity = 1;
  double orbitDistance = 1., zoomLimit = 64.;

  void wheel(double ticks) {
    speed = std::clamp(speed * std::pow(1.25, ticks), 0.01, 100000.0);
  }

  void turn(float dx, float dy) {
    pose.yaw = std::remainder(pose.yaw + dx * 0.0015f * sensitivity, 2 * pi);
    constexpr float limit = pi / 2 - 0.01f;
    pose.pitch = std::clamp(pose.pitch - dy * 0.0015f * sensitivity, -limit, limit);
  }

  void move(int forward, int right, int up, double seconds) {
    const double length = std::sqrt(double(forward*forward + right*right + up*up));
    if (!length) return;
    const double step = speed * std::clamp(seconds, 0.0, 0.1) / length;
    const double c = std::cos(double(pose.yaw)), s = std::sin(double(pose.yaw));
    pose.x += (c * forward - s * right) * step;
    pose.z += (s * forward + c * right) * step;
    pose.y += up * step;
  }

  // Local axes follow the DDA view, including pitch. The orbit pivot lies on
  // the centre ray at the depth selected by the silhouette fit.
  void translateView(double right, double up, double forward) {
    const double c = std::cos(double(pose.yaw)), s = std::sin(double(pose.yaw));
    const double cp = std::cos(double(pose.pitch)), sp = std::sin(double(pose.pitch));
    pose.x += c*(forward*cp-up*sp) - s*right;
    pose.y += forward*sp + up*cp;
    pose.z += s*(forward*cp-up*sp) + c*right;
  }

  void orbit(double dx, double dy, double height) {
    translateView(0, 0, orbitDistance);
    const double radians = pi / height;
    pose.yaw = float(std::remainder(pose.yaw + dx*radians, 2.*pi));
    constexpr double limit = pi/2 - .01;
    pose.pitch = float(std::clamp(pose.pitch - dy*radians, -limit, limit));
    translateView(0, 0, -orbitDistance);
  }

  void zoom(double ticks) {
    const double next = std::clamp(orbitDistance*std::exp2(-ticks/5.), .08, zoomLimit);
    translateView(0, 0, orbitDistance-next);
    orbitDistance = next;
  }

  // The DDA camera measures yaw from +X and positive pitch looks up.
  // Fit all corners at the current orientation, including for portrait windows.
  double fit(const dda::SceneBounds& b, double aspect) {
    const double hx = (double(b.maxX) + 1 - b.minX) / 2;
    const double hy = (double(b.maxY) + 1 - b.minY) / 2;
    const double hz = (double(b.maxZ) + 1 - b.minZ) / 2;
    const double c = std::cos(double(pose.yaw)), s = std::sin(double(pose.yaw));
    const double cp = std::cos(double(pose.pitch)), sp = std::sin(double(pose.pitch));
    const double tanHalf = std::tan(fov * pi / 360);
    double distance = 0.1;
    for (double x : {-hx, hx}) for (double y : {-hy, hy}) for (double z : {-hz, hz}) {
      const double flat = c*x + s*z;
      const double depth = cp*flat + sp*y;
      const double right = c*z - s*x, up = cp*y - sp*flat;
      distance = std::max(distance, std::max(0.1, std::max(std::abs(right)/aspect,
                          std::abs(up)) / tanHalf) - depth);
    }
    distance *= 1.08;
    pose.x = b.minX + hx - distance * c*cp;
    pose.y = b.minY + hy - distance * sp;
    pose.z = b.minZ + hz - distance * s*cp;
    orbitDistance = distance;
    zoomLimit = std::max(64., distance*32.);
    return distance;
  }

  // Start wide, then frame the actual visible silhouette. Move the camera
  // along its local axes without changing the user's FOV or viewing direction.
  template<class Probe>
  void fitVisible(const dda::SceneBounds& bounds, double aspect, Probe probe) {
    double distance = fit(bounds, aspect);
    auto best = pose;
    double bestError = 10., bestDistance = distance;
    const double c = std::cos(double(pose.yaw)), s = std::sin(double(pose.yaw));
    const double cp = std::cos(double(pose.pitch)), sp = std::sin(double(pose.pitch));
    const int w = std::max(1, int(std::round(160*std::min(1., aspect))));
    const int h = std::max(1, int(std::round(160*std::min(1., 1./aspect))));
    constexpr double target = .93;
    for (int pass = 0; pass < 5; ++pass) {
      const uint8_t* pixels = probe(view(bounds), w, h);
      int left = w, right = 0, top = h, bottom = 0;
      for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
        if (!pixels[(y*w+x)*4+3]) continue;
        left = std::min(left,x); right = std::max(right,x+1);
        top = std::min(top,y); bottom = std::max(bottom,y+1);
      }
      if (left >= right || top >= bottom) break;
      if (left == 0 || right == w || top == 0 || bottom == h) {
        // Perspective can make the near end of a long projection grow faster.
        // Back off toward the last unclipped frame and measure again.
        if (bestError == 10.) {
          pose.x -= .2*distance*c*cp;
          pose.y -= .2*distance*sp;
          pose.z -= .2*distance*s*cp;
          distance *= 1.2;
        } else {
          pose.x = (pose.x+best.x)/2; pose.y = (pose.y+best.y)/2; pose.z = (pose.z+best.z)/2;
          distance = (distance+bestDistance)/2;
        }
        continue;
      }
      const double dx = double(left+right)/w-1., dy = 1.-double(top+bottom)/h;
      const double coverage = std::max(double(right-left)/w, double(bottom-top)/h);
      const double error = std::abs(coverage-target) + std::max(std::abs(dx), std::abs(dy));
      if (error < bestError) {
        best = pose;
        bestDistance = distance;
        bestError = error;
      }
      if (error <= .018) break;
      const double half = distance*std::tan(fov*pi/360.);
      const double pan = dx*half*aspect*.8, lift = dy*half*.8;
      const double forward = distance*(1.-coverage/target)*.8;
      translateView(pan, lift, forward);
      distance -= forward;
    }
    pose = best;
    orbitDistance = bestDistance;
  }

  tuff::vkc::SnapshotView view(const dda::SceneBounds& b) const {
    tuff::vkc::SnapshotView result;
    result.camera = pose;
    result.fovDeg = fov;
    auto farthest = [](double p, int lo, int hi) {
      return std::max(std::abs(p - lo), std::abs(p - hi - 1));
    };
    const auto distance = std::hypot(farthest(pose.x, b.minX, b.maxX), farthest(pose.y, b.minY, b.maxY),
                                farthest(pose.z, b.minZ, b.maxZ));
    result.renderDistanceBlocks = float(std::max(2048.0, distance * 1.6));
    return result;
  }
};

} // namespace viewer
