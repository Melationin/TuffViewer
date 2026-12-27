#pragma once
#include <cstddef>
#include <cstdint>

// POD only across the DLL boundary. Pointers to strings belong to TuffLive.
#ifdef LIVE_IMPLEMENTATION
#define LIVE_API extern "C" __declspec(dllexport)
#else
#define LIVE_API extern "C" __declspec(dllimport)
#endif
struct Live;
struct Cell { int x, y, z; bool operator==(const Cell&) const = default; };
struct LiveInfo {
  Cell origin, size, min, max; // inclusive block bounds of loaded columns
  int64_t tick;
  int chunks, entities, regions;
};
// World coordinates here are the entity base, not a raised label position.
struct LiveEntity {
  double x,y,z;
  float yaw,pitch;
  int id,age,fuse;
  char type[32], resource[128], label[96];
  bool operator==(const LiveEntity&) const = default;
};
// Render-only snapshots, independent of simulated entities and their IDs.
struct LiveMovingBlock {
  Cell pos;
  uint32_t state;
  float dx,dy,dz;
  bool operator==(const LiveMovingBlock&) const = default;
};
// Null destination returns an upper bound (a retracting source also has a base).
LIVE_API int liveMovingBlocks(const Live* sim, LiveMovingBlock* dst, int capacity);
// Read on initial load, before ownership transfers to the simulation thread.
struct LiveDecoration { Cell pos; int side; const char *pattern, *color; };
struct LiveDisplay { int entity; uint32_t state; int offset; bool hasState, hasOffset; };
LIVE_API bool liveDecoration(const Live*, size_t index, LiveDecoration*);
LIVE_API bool liveDisplay(const Live*, size_t index, LiveDisplay*);
struct LiveError { char text[512]{}; char warning[256]{}; };
using VisitChange = void(*)(void*, Cell, uint32_t);
LIVE_API void liveDrainChanges(Live* sim,void* context,VisitChange visit);
using VisitSection = void(*)(void*, Cell, const uint32_t*);
LIVE_API Live* liveOpen(const wchar_t* path, Cell origin, bool humid, LiveError* error);
LIVE_API void liveClose(Live* sim);
LIVE_API LiveInfo liveInfo(const Live* sim);
LIVE_API bool liveStep(Live* sim, int ticks, LiveError* error);
LIVE_API void liveHumidity(Live* sim, bool humid);
LIVE_API bool liveSet(Live* sim, Cell p, const char* state, LiveError* error);
LIVE_API uint32_t liveAt(const Live* sim, Cell p);
LIVE_API const char* liveState(Live* sim, uint32_t id);
LIVE_API void liveInspect(Live* sim, Cell p, char* dst, int capacity);
LIVE_API int liveEntities(const Live* sim, LiveEntity* dst, int capacity);
LIVE_API void liveSections(const Live* sim, void* context, VisitSection visit);
struct LiveSlot {
  Cell pos;
  uint64_t owner;
  int index, count, entityId;
  bool disabled;
  char item[96];
};
struct LiveInventory {
  int size, columns;
  bool crafter;
  char block[96];
  LiveSlot slots[54];
};
enum class SlotAction { Fill, AddOne, RemoveOne, Clear, Toggle };
using VisitItem = void(*)(void*,const char* item,const char* block,int limit);
LIVE_API void liveCatalog(void* context,VisitItem visit);
LIVE_API bool liveIsContainer(uint32_t state);
LIVE_API bool liveReadCargo(Live*,int entityId,LiveInventory*);
LIVE_API bool liveFuelCart(Live*,int entityId,double x,double z,const char*,LiveError*);
LIVE_API bool liveReadInventory(Live*,Cell,LiveInventory*);
LIVE_API bool liveEditSlot(Live*,const LiveSlot*,SlotAction,const char*,LiveError*);
#undef LIVE_API
