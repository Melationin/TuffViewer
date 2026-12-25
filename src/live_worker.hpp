#pragma once
#include "live_api.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace viewer {
struct BlockDelta {Cell pos; uint32_t id;};
struct LiveFrame {
  LiveInfo info{};
  std::vector<BlockDelta> changes;
  std::vector<LiveEntity> entities;
  std::vector<std::pair<uint32_t,std::string>> names;
  Cell inspected{};
  char description[1024]{};
  std::string error;
  uint64_t ack=0;
  double mspt=0;
};
struct LiveCapture {
  std::unordered_set<uint32_t> known;
  LiveFrame capture(Live* world,Cell selected,bool initial) {
    LiveFrame frame;
    frame.info=liveInfo(world);
    frame.inspected=selected;
    liveInspect(world,selected,frame.description,sizeof frame.description);
    frame.entities.resize(frame.info.entities);
    frame.entities.resize(liveEntities(world,frame.entities.data(),frame.info.entities));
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
  enum class Op { Rate, Step, Write, Use, Biome, Inspect };
  struct Command {Op op; int value; Cell pos; std::string state; uint64_t serial;};
  Live* world;
  LiveCapture capture;
  std::mutex mutex;
  std::condition_variable wake;
  std::deque<Command> commands;
  std::optional<LiveFrame> output;
  bool stopping=false;
  uint64_t submitted=0;
  std::exception_ptr failure;
  std::thread thread;

  uint64_t push(Op op,int value=0,Cell pos={},std::string state={}) {
    std::lock_guard lock(mutex);
    if(failure) return submitted;
    const auto seq=++submitted;
    if(!commands.empty() && commands.back().op==op && (op==Op::Inspect || op==Op::Rate))
      commands.pop_back();
    commands.push_back({op,value,pos,std::move(state),seq});
    wake.notify_one();
    return seq;
  }
  void run(Cell cursor) try {
    int rate=0;
    auto due=Clock::now();
    bool changed=false;
    uint64_t serial=0;
    double cost=0;
    std::string error;
    for(;;) {
      std::unique_lock lock(mutex);
      auto ready=[&]{return stopping || !commands.empty() || (changed && !output);};
      if(rate) wake.wait_until(lock,due,ready);
      else wake.wait(lock,ready);
      if(stopping) return;
      if(changed && !output) {
        lock.unlock();
        auto frame=capture.capture(world,cursor,false);
        frame.ack=serial;
        frame.mspt=cost;
        frame.error=std::move(error);
        error.clear();
        lock.lock();
        output.emplace(std::move(frame));
        changed=false;
        continue;
      }
      LiveError e;
      if(!commands.empty()) {
        auto cmd=std::move(commands.front());
        commands.pop_front();
        lock.unlock();
        serial=cmd.serial;
        changed=true;
        switch(cmd.op) {
          case Op::Rate:
            if(!rate && cmd.value) due=Clock::now();
            rate=cmd.value;
            break;
          case Op::Step:
            rate=0;
            liveStep(world,cmd.value,&e);
            break;
          case Op::Use: case Op::Write:
            liveSet(world,cmd.pos,cmd.op==Op::Use?nullptr:cmd.state.c_str(),&e);
            break;
          case Op::Biome: liveHumidity(world,cmd.value); break;
          case Op::Inspect: cursor=cmd.pos; break;
        }
      } else {
        lock.unlock();
        const auto start=Clock::now();
        liveStep(world,1,&e);
        const auto dt=std::chrono::duration<double,std::milli>(Clock::now()-start).count();
        cost=cost==0?dt:cost*.9+dt*.1;
        const auto interval=std::chrono::nanoseconds(1000000000/rate);
        due=std::max(due+interval,Clock::now()-interval*2);
        changed=true;
      }
      if(e.text[0]) {rate=0;error=e.text;}
    }
  } catch(...) {
    std::lock_guard lock(mutex);
    failure=std::current_exception();
  }
public:
  LiveWorker(Live* sim,LiveCapture state,Cell cursor):world(sim),capture(std::move(state)),
    thread([this,cursor]{run(cursor);}) {}
  ~LiveWorker() {
    {std::lock_guard lock(mutex);stopping=true;}
    wake.notify_one();
    thread.join();
  }
  uint64_t rate(int n){return push(Op::Rate,std::clamp(n,0,40));}
  uint64_t step(int n){return push(Op::Step,n);}
  uint64_t set(Cell p,const char* s){return push(s?Op::Write:Op::Use,0,p,s?s:"");}
  uint64_t humidity(bool humid){return push(Op::Biome,humid);}
  uint64_t inspect(Cell p){return push(Op::Inspect,0,p);}
  std::optional<LiveFrame> take() {
    std::lock_guard lock(mutex);
    if(failure) std::rethrow_exception(failure);
    if(!output) return {};
    auto ready=std::move(output);
    output.reset();
    wake.notify_one();
    return ready;
  }
};
} // namespace viewer
