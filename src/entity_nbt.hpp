#pragma once

#include <bit>
#include <cmath>
#include <glm/gtc/quaternion.hpp>
#include "entity_types.hpp"
#include "nbt_stream.hpp"
#include "json_lite.hpp"

namespace tuff::vkc {

inline double readNbtNumber(auto& s, uint8_t type) {
  if (type == 6) return std::bit_cast<double>(s.readI64());
  if (type == 5) return std::bit_cast<float>(s.readI32());
  return static_cast<double>(s.readIntByType(type));
}

inline std::string readItemCompoundId(auto& s, std::string& keyBuf, std::string& valBuf) {
  std::string itemId;
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (keyBuf == "id" && t == 8u) {
      s.readString(valBuf);
      itemId = valBuf;
    } else {
      s.skipPayload(t, 4);
    }
  }
  return itemId;
}

void readFloat3List(auto& s, uint8_t tagType, std::array<float, 3>& out) {
  if (tagType != 9u) {
    s.skipPayload(tagType, 4);
    return;
  }
  const uint8_t et = s.readU8();
  const int32_t count = s.readI32();
  if (count < 0) throw NbtStreamError("Negative float list length");
  for (int32_t i = 0; i < count; ++i) {
    if (et >= 1u && et <= 6u) {
      const double v = readNbtNumber(s, et);
      if (i < 3) out[static_cast<size_t>(i)] = static_cast<float>(v);
    } else {
      s.skipPayload(et, 5);
    }
  }
}

// Display transformation codec accepts either a row-major matrix or
// translation * left rotation * scale * right rotation (quaternions XYZW).
template<size_t N>
bool readDisplayList(auto& s, uint8_t type, std::array<float,N>& values) {
  if (type!=9) { s.skipPayload(type,5); return false; }
  const auto elem=s.readU8();
  const auto count=s.readI32();
  if (count<0) throw NbtStreamError("Negative transformation length");
  bool valid=count==int32_t(N) && elem>=1 && elem<=6;
  for (int32_t i=0;i<count;++i) {
    if (!valid) { s.skipPayload(elem,6); continue; }
    values[i]=float(readNbtNumber(s,elem));
    valid=std::isfinite(values[i]);
  }
  return valid;
}

inline bool readDisplayRotation(auto& s, uint8_t type, glm::quat& q) {
  if (type==10) {
    std::array<float,3> axis{};
    float angle=0;
    bool hasAngle=false, hasAxis=false;
    std::string key;
    while (auto t=s.readU8()) {
      s.readString(key);
      if (key=="axis") hasAxis=readDisplayList(s,t,axis);
      else if (key=="angle" && t<=6) { angle=float(readNbtNumber(s,t)); hasAngle=true; }
      else s.skipPayload(t,6);
    }
    glm::vec3 v(axis[0],axis[1],axis[2]);
    if (!hasAxis || !hasAngle || !std::isfinite(angle) || !(glm::length(v)>0)) return false;
    q=glm::angleAxis(angle,glm::normalize(v));
  } else {
    std::array<float,4> a{};
    if (!readDisplayList(s,type,a)) return false;
    q=glm::quat(a[3],a[0],a[1],a[2]);
  }
  const float len=glm::length(q);
  if (!(len>0) || !std::isfinite(len)) return false;
  q/=len;
  return true;
}

inline bool readDisplayTransform(auto& s, uint8_t type, std::array<float,16>& m) {
  if (type!=10) return readDisplayList(s,type,m);
  std::array<float,3> translation{}, scale{1,1,1};
  glm::quat left(1,0,0,0), right(1,0,0,0);
  std::string key;
  bool valid=true;
  while (auto t=s.readU8()) {
    s.readString(key);
    if (key=="translation") valid &= readDisplayList(s,t,translation);
    else if (key=="scale") valid &= readDisplayList(s,t,scale);
    else if (key=="left_rotation") valid &= readDisplayRotation(s,t,left);
    else if (key=="right_rotation") valid &= readDisplayRotation(s,t,right);
    else s.skipPayload(t,5);
  }
  if (!valid) return false;
  auto linear=glm::mat3_cast(left);
  for (int i=0;i<3;++i) linear[i]*=scale[i];
  linear*=glm::mat3_cast(right);
  for (int r=0;r<3;++r) {
    for (int c=0;c<3;++c) m[4*r+c]=linear[c][r];
    m[4*r+3]=translation[r];
  }
  m[12]=m[13]=m[14]=0; m[15]=1;
  return true;
}

template<class Reader>
bool parseEntityCompound(Reader& s,
                         SchematicEntity& out,
                         std::string& keyBuf,
                         std::string& valBuf, bool nested = false) {
  bool hasPos = false;
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (!nested && (keyBuf == "nbt" || keyBuf == "Data") && t == 10u) {
      hasPos |= parseEntityCompound(s, out, keyBuf, valBuf, true);
    } else if ((keyBuf == "id" || keyBuf == "Id") && t == 8u) {
      s.readString(out.id);
    } else if ((keyBuf == "Pos" || keyBuf == "pos") && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw NbtStreamError("Negative Pos list length");
      double xyz[3]{0.0, 0.0, 0.0};
      for (int32_t i = 0; i < cnt; ++i) {
        if (et >= 1u && et <= 6u) {
          const double v = readNbtNumber(s, et);
          if (i < 3) xyz[i] = v;
        } else {
          s.skipPayload(et, 4);
        }
      }
      if (cnt >= 3) {
        out.x = xyz[0];
        out.y = xyz[1];
        out.z = xyz[2];
        hasPos = true;
      }
    } else if (keyBuf == "Rotation" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw NbtStreamError("Negative Rotation list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et >= 1u && et <= 6u) {
          const double v = readNbtNumber(s, et);
          if (i == 0) out.yaw = static_cast<float>(v);
          else if (i == 1) out.pitch = static_cast<float>(v);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else if ((keyBuf == "Facing" || keyBuf == "facing") && StreamNbt::isIntType(t)) {
      out.facing = static_cast<int32_t>(s.readIntByType(t));
    } else if (keyBuf == "TileX" && StreamNbt::isIntType(t)) {
      out.tileX = static_cast<int32_t>(s.readIntByType(t));
      out.hasTilePos = true;
    } else if (keyBuf == "TileY" && StreamNbt::isIntType(t)) {
      out.tileY = static_cast<int32_t>(s.readIntByType(t));
      out.hasTilePos = true;
    } else if (keyBuf == "TileZ" && StreamNbt::isIntType(t)) {
      out.tileZ = static_cast<int32_t>(s.readIntByType(t));
      out.hasTilePos = true;
    } else if (keyBuf == "Invisible" && StreamNbt::isIntType(t)) {
      out.invisible = (s.readIntByType(t) != 0);
    } else if (keyBuf == "IsBaby" && StreamNbt::isIntType(t)) {
      if (s.readIntByType(t) != 0) out.isBaby = true;
    } else if (keyBuf == "Age" && StreamNbt::isIntType(t)) {
      if (s.readIntByType(t) < 0) out.isBaby = true;
    } else if (keyBuf == "Sitting" && StreamNbt::isIntType(t)) {
      out.sitting = (s.readIntByType(t) != 0);
    } else if (keyBuf == "Sleeping" && StreamNbt::isIntType(t)) {
      out.sleeping = (s.readIntByType(t) != 0);
    } else if (keyBuf == "NoBasePlate" && StreamNbt::isIntType(t)) {
      out.noBasePlate = (s.readIntByType(t) != 0);
    } else if (keyBuf == "ShowArms" && StreamNbt::isIntType(t)) {
      out.showArms = (s.readIntByType(t) != 0);
    } else if (keyBuf == "Small" && StreamNbt::isIntType(t)) {
      out.smallArmorStand = (s.readIntByType(t) != 0);
    } else if (keyBuf == "ChestedHorse" && StreamNbt::isIntType(t)) {
      out.chestedHorse = s.readIntByType(t) != 0;
    } else if (keyBuf == "Sheared" && StreamNbt::isIntType(t)) {
      out.sheared = (s.readIntByType(t) != 0);
    } else if (keyBuf == "Size" && StreamNbt::isIntType(t)) {
      out.size = static_cast<int32_t>(s.readIntByType(t));
    } else if (keyBuf == "Variant" && StreamNbt::isIntType(t)) {
      out.variantInt = static_cast<int32_t>(s.readIntByType(t));
    } else if ((keyBuf == "CollarColor" || keyBuf == "Color") && StreamNbt::isIntType(t)) {
      out.collarColor = static_cast<int32_t>(s.readIntByType(t));
    } else if ((keyBuf == "Type" || keyBuf == "MainGene" || keyBuf == "variant") && t == 8u) {
      s.readString(out.variantStr);
    } else if (keyBuf == "ItemRotation" && StreamNbt::isIntType(t)) {
      out.itemRotation = static_cast<int32_t>(s.readIntByType(t));
    } else if ((keyBuf == "Item" || keyBuf == "item") && t == 10u) {
      out.itemId = readItemCompoundId(s, keyBuf, valBuf);
    } else if (keyBuf == "ArmorItems" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw NbtStreamError("Negative ArmorItems list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et == 10u) {
          std::string id = readItemCompoundId(s, keyBuf, valBuf);
          if (i < 4) out.armorItems[static_cast<size_t>(i)] = std::move(id);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else if (keyBuf == "HandItems" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw NbtStreamError("Negative HandItems list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et == 10u) {
          std::string id = readItemCompoundId(s, keyBuf, valBuf);
          if (i < 2) out.handItems[static_cast<size_t>(i)] = std::move(id);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else if (keyBuf == "equipment" && t == 10u) {
      // MC 1.21.5+ / 26.x unified equipment compound: {feet, legs, chest, head, mainhand, offhand}
      while (true) {
        const uint8_t eqT = s.readU8();
        if (eqT == 0u) break;
        s.readString(keyBuf);
        if (eqT == 10u) {
          const std::string slot = keyBuf;
          std::string id = readItemCompoundId(s, keyBuf, valBuf);
          if (slot == "feet") out.armorItems[0] = std::move(id);
          else if (slot == "legs") out.armorItems[1] = std::move(id);
          else if (slot == "chest") out.armorItems[2] = std::move(id);
          else if (slot == "head") out.armorItems[3] = std::move(id);
          else if (slot == "mainhand") out.handItems[0] = std::move(id);
          else if (slot == "offhand") out.handItems[1] = std::move(id);
        } else {
          s.skipPayload(eqT, 4);
        }
      }
    } else if (keyBuf == "VillagerData" && t == 10u) {
      while (true) {
        const uint8_t vt = s.readU8();
        if (vt == 0u) break;
        s.readString(keyBuf);
        if (keyBuf == "type" && vt == 8u) {
          s.readString(out.variantStr);
        } else if (keyBuf == "profession" && vt == 8u) {
          s.readString(out.professionStr);
        } else {
          s.skipPayload(vt, 4);
        }
      }
    } else if (keyBuf == "Pose" && t == 10u) {
      while (true) {
        const uint8_t pt = s.readU8();
        if (pt == 0u) break;
        s.readString(keyBuf);
        if (keyBuf == "Head") { readFloat3List(s, pt, out.poseHead); out.hasCustomPose = true; }
        else if (keyBuf == "Body") { readFloat3List(s, pt, out.poseBody); out.hasCustomPose = true; }
        else if (keyBuf == "LeftArm") { readFloat3List(s, pt, out.poseLeftArm); out.hasCustomPose = true; }
        else if (keyBuf == "RightArm") { readFloat3List(s, pt, out.poseRightArm); out.hasCustomPose = true; }
        else if (keyBuf == "LeftLeg") { readFloat3List(s, pt, out.poseLeftLeg); out.hasCustomPose = true; }
        else if (keyBuf == "RightLeg") { readFloat3List(s, pt, out.poseRightLeg); out.hasCustomPose = true; }
        else s.skipPayload(pt, 4);
      }
    } else if (keyBuf == "DisplayOffset" && StreamNbt::isIntType(t)) {
      out.cartDisplayOffset = int32_t(s.readIntByType(t));
    } else if (keyBuf == "Fuel" && StreamNbt::isIntType(t)) {
      out.cartHasFuel = s.readIntByType(t)>0;
    } else if ((keyBuf == "block_state" || keyBuf == "BlockState" || keyBuf == "DisplayState") && t == 10u) {
      while (true) {
        const uint8_t bt = s.readU8();
        if (bt == 0u) break;
        s.readString(keyBuf);
        if (keyBuf == "Name" && bt == 8u) {
          s.readString(out.blockStateName);
        } else if (keyBuf == "Properties" && bt == 10u) {
          while (auto pt=s.readU8()) {
            s.readString(keyBuf);
            if (pt!=8u) { s.skipPayload(pt,5); continue; }
            s.readString(valBuf);
            out.blockStateProperties.emplace_back(keyBuf,valBuf);
          }
        } else {
          s.skipPayload(bt, 4);
        }
      }
    } else if (keyBuf == "transformation" && (t == 9u || t == 10u)) {
      out.hasDisplayTransform=readDisplayTransform(s,t,out.displayTransform);
    } else {
      s.skipPayload(t, 3);
    }
  }
  return (nested || !out.id.empty()) && hasPos;
}

inline void collectPlainTextFromJson(const json::Value& v, std::string& out) {
  if (v.isString()) {
    out += v.asString();
    return;
  }
  if (v.isArray()) {
    for (const auto& elem : v.asArray()) {
      collectPlainTextFromJson(elem, out);
    }
    return;
  }
  if (v.isObject()) {
    if (const json::Value* txt = v.find("text"); txt && txt->isString()) {
      out += txt->asString();
    }
    if (const json::Value* extra = v.find("extra"); extra) {
      collectPlainTextFromJson(*extra, out);
    }
  }
}

inline std::string extractSignLinePlainText(const std::string& raw) {
  if (raw.empty()) return {};
  // Fast check: plain non-JSON string (MC 1.21.5+ SNBT/plain text lines)
  size_t first = 0;
  while (first < raw.size() && (raw[first] == ' ' || raw[first] == '\t' || raw[first] == '\r' || raw[first] == '\n')) {
    ++first;
  }
  if (first >= raw.size()) return {};
  const char c0 = raw[first];
  if (c0 != '{' && c0 != '[' && c0 != '"') {
    return raw;
  }
  json::Value parsed;
  if (!json::parse(raw, parsed)) {
    return raw;
  }
  std::string out;
  collectPlainTextFromJson(parsed, out);
  return out;
}

void parseSignTextCompound(auto& s, SignFaceText& out, std::string& keyBuf, std::string& valBuf) {
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (keyBuf == "color" && t == 8u) {
      s.readString(out.color);
    } else if (keyBuf == "has_glowing_text" && StreamNbt::isIntType(t)) {
      out.glowing = (s.readIntByType(t) != 0);
    } else if (keyBuf == "messages" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw NbtStreamError("Negative sign messages list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et == 8u) {
          s.readString(valBuf);
          if (i < 4) out.lines[static_cast<size_t>(i)] = extractSignLinePlainText(valBuf);
        } else if (et == 10u) {
          // MC 1.21.5+ structured NBT text component compound {text:"..."}
          std::string lineTxt;
          while (true) {
            const uint8_t ct = s.readU8();
            if (ct == 0u) break;
            s.readString(keyBuf);
            if (keyBuf == "text" && ct == 8u) {
              s.readString(valBuf);
              lineTxt += valBuf;
            } else {
              s.skipPayload(ct, 5);
            }
          }
          if (i < 4) out.lines[static_cast<size_t>(i)] = std::move(lineTxt);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else {
      s.skipPayload(t, 4);
    }
  }
}


inline void parseEntities(auto& r, std::vector<SchematicEntity>& dest) {
  const auto type = r.readU8();
  const auto count = r.readI32();
  if (count < 0) throw NbtStreamError("Invalid entity count");
  std::string key, value;
  for (int32_t i = 0; i < count; ++i) {
    if (type != 10) { r.skipPayload(type, 2); continue; }
    SchematicEntity e;
    if (parseEntityCompound(r, e, key, value) && std::isfinite(e.x) &&
        std::isfinite(e.y) && std::isfinite(e.z)) dest.push_back(std::move(e));
  }
}

inline void translateEntity(SchematicEntity& e, int x, int y, int z) {
  e.x += x; e.y += y; e.z += z;
  if (e.hasTilePos) { e.tileX += x; e.tileY += y; e.tileZ += z; }
}

// Vanilla structures put the position outside the block entity. Sponge v3
// puts the front/back compounds inside Data. Accept either field order.
template<class Reader>
bool readBlockDetail(Reader& r, SchematicBlockDetail& sign, bool externalPos=false, bool nested=false) {
  bool pos[3]{}, valid = true;
  std::string k, v;
  while (auto t = r.readU8()) {
    r.readString(k);
    if ((k=="id" || k=="Id") && t==8) {
      r.readString(v);
      valid = v.find("sign") != std::string::npos || v=="Sign" ||
              v.ends_with("banner") || v.ends_with("decorated_pot");
    } else if (!nested && k=="Data" && t==10) {
      readBlockDetail(r,sign,true,true);
    } else if ((k=="Pos" || k=="pos") && (t==11 || t==9)) {
      const auto elem = t==11 ? uint8_t(3) : r.readU8();
      const int n = r.readI32();
      if (n<0) throw NbtStreamError("Invalid sign position");
      for (int i=0; i<n; ++i) {
        if (i>=3 || !StreamNbt::isIntType(elem)) { r.skipPayload(elem,3); continue; }
        (i==0 ? sign.x : i==1 ? sign.y : sign.z) = int32_t(r.readIntByType(elem));
        pos[i]=true;
      }
    } else if ((k=="x" || k=="y" || k=="z") && StreamNbt::isIntType(t)) {
      (k=="x" ? sign.x : k=="y" ? sign.y : sign.z) = int32_t(r.readIntByType(t));
      pos[k[0]-'x']=true;
    } else if (k=="sherds" && t==9) {
      const auto type=r.readU8();
      const int count=r.readI32();
      if(count<0) throw NbtStreamError("Invalid pot decorations");
      for(int i=0;i<count;++i) {
        if(type==8 && i<4) r.readString(sign.sherds[i]);
        else r.skipPayload(type,4);
      }
    } else if (k=="patterns" && t==9) {
      const auto type=r.readU8();
      const int count=r.readI32();
      if(count<0) throw NbtStreamError("Invalid banner patterns");
      for(int i=0;i<count;++i) {
        if(type!=10 || i>=16) {r.skipPayload(type,4);continue;}
        std::string pattern,color;
        while(auto field=r.readU8()) {
          r.readString(k);
          if(field==8 && k=="pattern") r.readString(pattern);
          else if(field==8 && k=="color") r.readString(color);
          else r.skipPayload(field,5);
        }
        if(!pattern.empty()) sign.patterns.emplace_back(std::move(pattern),std::move(color));
      }
    } else if ((k=="front_text" || k=="back_text") && t==10) {
      auto& face = k=="front_text" ? sign.front : sign.back;
      parseSignTextCompound(r,face,k,v);
    } else if (k.size()==5 && k.starts_with("Text") && k[4]>='1' && k[4]<='4' && t==8) {
      r.readString(v);
      sign.front.lines[k[4]-'1']=extractSignLinePlainText(v);
    } else if (k=="Color" && t==8) r.readString(sign.front.color);
    else if (k=="GlowingText" && StreamNbt::isIntType(t)) sign.front.glowing=r.readIntByType(t)!=0;
    else r.skipPayload(t,3);
  }
  return valid && (externalPos || (pos[0] && pos[1] && pos[2])) &&
         (sign.front.hasAnyText() || sign.back.hasAnyText() || !sign.patterns.empty() ||
          std::any_of(sign.sherds.begin(),sign.sherds.end(),[](const auto& id){return !id.empty();}));
}

inline void parseBlockDetails(auto& r, std::vector<SchematicBlockDetail>& dest) {
  const auto type = r.readU8();
  const auto count = r.readI32();
  if (count < 0) throw NbtStreamError("Invalid block entity count");
  for (int i=0; i<count; ++i) {
    if (type!=10) { r.skipPayload(type,2); continue; }
    SchematicBlockDetail sign;
    if (readBlockDetail(r,sign)) dest.push_back(std::move(sign));
  }
}

} // namespace tuff::vkc
