#pragma once
#include "live_api.hpp"
#include <algorithm>
#include <chrono>
#include <atomic>
#include <semaphore>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#include <utility>

namespace viewer {
inline constexpr int maxLiveTps=5000;

struct BlockDelta {Cell pos; uint32_t id;};
struct LiveFrame {
  LiveInfo info{};
  std::vector<BlockDelta> changes;
  std::vector<LiveEntity> entities;
  std::vector<LiveMovingBlock> moving;
  std::vector<std::pair<uint32_t,std::string>> names;
  Cell inspected{};
  char description[1024]{};
  std::unique_ptr<LiveInventory> inventory;
  std::string error,slotMessage;
  uint64_t ack=0;
  double mspt=0;
};
struct LiveCapture {
  bool showPistons=true;
  std::unordered_set<uint32_t> known;
  LiveFrame capture(Live* world,Cell selected,bool initial) {
    LiveFrame frame;
    frame.info=liveInfo(world);
    frame.inspected=selected;
    liveInspect(world,selected,frame.description,sizeof frame.description);
    frame.entities.resize(frame.info.entities);
    frame.entities.resize(liveEntities(world,frame.entities.data(),frame.info.entities));
    if(showPistons) {
      const int capacity=liveMovingBlocks(world,nullptr,0);
      if(capacity) {
        frame.moving.resize(capacity);
        frame.moving.resize(liveMovingBlocks(world,frame.moving.data(),capacity));
        for(const auto& b:frame.moving)
          if(known.insert(b.state).second) frame.names.emplace_back(b.state,liveState(world,b.state));
      }
    }
    struct Sink {
      LiveFrame& frame;
      std::exception_ptr failure;
      void add(Cell p,uint32_t id) noexcept {
        if(failure) return;
        try {frame.changes.push_back({p,id});}
        catch(...) {failure=std::current_exception();}
      }
    } sink{frame};
    if(initial) {
      liveSections(world,&sink,[](void* out,Cell p,const uint32_t* ids){
        for(int i=0;i<4096;++i) if(ids[i])
          static_cast<Sink*>(out)->add({p.x+(i&15),p.y+(i>>8),p.z+((i>>4)&15)},ids[i]);
      });
    }
    liveDrainChanges(world,&sink,[](void* out,Cell p,uint32_t id){
      static_cast<Sink*>(out)->add(p,id);
    });
    if(sink.failure) std::rethrow_exception(sink.failure);
    for(const auto& edit:frame.changes)
      if(known.insert(edit.id).second) frame.names.emplace_back(edit.id,liveState(world,edit.id));
    return frame;
  }
};

// A single outstanding delta plus the world's dirty masks bound the backlog.
// When the renderer falls behind, leave all subsequent edits in those masks.
// Acknowledging a frame wakes the publisher even if the world is paused.
class LiveWorker {
  using Clock=std::chrono::steady_clock;
  enum class Op { Rate, Step, Write, Use, Biome, Pistons, Inspect, Slot, Fuel };
  struct Command {Op op; int value; Cell pos; std::string state; uint64_t serial; LiveSlot slot{}; double x=0,z=0;};
  Live* world;
  LiveCapture capture;
  // One UI producer, one simulation consumer. The consumer retires the
  // previous sentinel only after the producer has linked its successor.
  struct Node {Command cmd{}; std::atomic<Node*> next{nullptr};};
  std::unique_ptr<Node> head=std::make_unique<Node>();
  Node* tail=head.get();
  std::counting_semaphore<> wake{0};
  std::atomic<bool> stopping=false, failed=false, published=false;
  // The UI samples this independently of frame delivery. Manual steps do
  // not contribute to automatic throughput.
  std::atomic<uint64_t> completed{0};
  LiveFrame output;
  uint64_t submitted=0;
  std::exception_ptr failure;
  std::thread thread;

  uint64_t push(Op op,int value=0,Cell pos={},std::string state={},LiveSlot slot={},double x=0,double z=0) {
    if(failed.load()) return submitted;
    auto* node=new Node{{op,value,pos,std::move(state),++submitted,slot,x,z}};
    tail->next.store(node,std::memory_order_release);
    tail=node;
    wake.release();
    return submitted;
  }
  bool advance() {
    auto* next=head->next.load(std::memory_order_acquire);
    if(!next) return false;
    head.reset(next);
    return true;
  }
  void run(Cell cursor) try {
    int rate=0;
    auto due=Clock::now();
    bool changed=false,watching=false;
    int cart=0;
    uint64_t serial=0;
    double cost=0;
    std::string error,slotMessage;
    for(;;) {
      if(stopping.load()) return;
      if(changed && !published.load(std::memory_order_acquire)) {
        output=capture.capture(world,cursor,false);
        if(watching) {
          auto snapshot=std::make_unique<LiveInventory>();
          if(cart?liveReadCargo(world,cart,snapshot.get()):liveReadInventory(world,cursor,snapshot.get()))
            output.inventory=std::move(snapshot);
        }
        output.ack=serial;
        output.mspt=cost;
        output.error=std::move(error);
        output.slotMessage=std::exchange(slotMessage,{});
        error.clear();
        published.store(true,std::memory_order_release);
        changed=false;
        continue;
      }
      LiveError e;
      if(advance()) {
        const auto& cmd=head->cmd;
        serial=cmd.serial;
        changed=true;
        switch(cmd.op) {
          case Op::Rate:
            if(!rate && cmd.value) due=Clock::now();
            else if(cmd.value>rate)
              due=std::min(due,Clock::now()+std::chrono::nanoseconds(1000000000/cmd.value));
            rate=cmd.value;
            break;
          case Op::Step:
            rate=0;
            liveStep(world,cmd.value,&e);
            break;
          case Op::Use: case Op::Write:
            liveSet(world,cmd.pos,cmd.op==Op::Use?nullptr:cmd.state.c_str(),&e);
            break;
          case Op::Pistons: capture.showPistons=cmd.value!=0; break;
          case Op::Biome: liveHumidity(world,cmd.value); break;
          case Op::Inspect: cursor=cmd.pos; watching=cmd.value!=0; cart=cmd.slot.entityId; break;
          case Op::Fuel: liveFuelCart(world,cmd.value,cmd.x,cmd.z,cmd.state.c_str(),&e); break;
          case Op::Slot:
            if(!liveEditSlot(world,&cmd.slot,SlotAction(cmd.value),cmd.state.c_str(),&e)) {
              slotMessage=e.text;
              e.text[0]=0;
            }
            break;
        }
      } else if(!rate) {
        wake.acquire();
        continue;
      } else if(Clock::now()<due) {
        // A pending frame never gates the next tick. Only sleep for the
        // target rate, and wake early for edits or a free snapshot slot.
        wake.try_acquire_until(due);
        continue;
      } else {
        const auto start=Clock::now();
        if(liveStep(world,1,&e)) completed.fetch_add(1,std::memory_order_relaxed);
        const auto dt=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        cost=cost==0?dt:cost*.9+dt*.1;
        const auto interval=std::chrono::nanoseconds(1000000000/rate);
        // Windows waits can oversleep several sub-millisecond intervals.
        // Preserve a short catch-up window without building unbounded debt.
        due=std::max(due+interval,start-std::chrono::milliseconds(16));
        changed=true;
      }
      if(e.text[0]) {rate=0;error=e.text;}
    }
  } catch(...) {
    failure=std::current_exception();
    failed.store(true);
  }
public:
  LiveWorker(Live* sim,LiveCapture state,Cell cursor):world(sim),capture(std::move(state)),
    thread([this,cursor]{run(cursor);}) {}
  ~LiveWorker() {
    stopping.store(true);
    wake.release();
    thread.join();
    while(advance()) {}
  }
  uint64_t automaticTicks() const {return completed.load(std::memory_order_relaxed);}
  uint64_t rate(int n){return push(Op::Rate,std::clamp(n,0,maxLiveTps));}
  uint64_t step(int n){return push(Op::Step,n);}
  uint64_t set(Cell p,const char* s){return push(s?Op::Write:Op::Use,0,p,s?s:"");}
  uint64_t pistons(bool enabled){return push(Op::Pistons,enabled);}
  uint64_t humidity(bool humid){return push(Op::Biome,humid);}
  uint64_t inspect(Cell p,bool watch=false,int cart=0) {
    LiveSlot target{};target.entityId=cart;
    return push(Op::Inspect,watch,p,{},target);
  }
  uint64_t fuel(int cart,double x,double z,const std::string& item) {
    return push(Op::Fuel,cart,{},item,{},x,z);
  }
  uint64_t edit(const LiveSlot& slot,SlotAction action,const std::string& id) {
    return push(Op::Slot,int(action),slot.pos,id,slot);
  }
  std::optional<LiveFrame> take() {
    if(failed.load()) std::rethrow_exception(failure);
    if(!published.load(std::memory_order_acquire)) return {};
    auto ready=std::move(output);
    published.store(false,std::memory_order_release);
    wake.release();
    return ready;
  }
};
} // namespace viewer
