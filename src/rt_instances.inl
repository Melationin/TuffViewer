// A repeated group uses one BLAS and translated TLAS instances. Matching uses
// the actual culled faces, including quad IDs, so different neighbours are safe.
using RtFace=std::array<uint32_t,4>;
using RtPos=std::array<uint32_t,3>;
struct RtRepeat {
  uint32_t first=0,count=0;
  std::vector<RtPos> positions;
  std::vector<RtFace> prototype;
};

void collectRepeats(std::vector<RtFace>& faces,size_t start,uint32_t mask,
                    size_t maxTypes,std::vector<RtRepeat>& groups) {
  struct Pattern {size_t first=0,count=0,repeats=0; int group=-1;};
  std::unordered_map<uint64_t,Pattern> patterns;
  struct Run {size_t begin,end;Pattern* pattern;};
  std::vector<Run> runs;
  auto origin=[&](const RtFace& f) {return RtPos{f[0]&mask,f[1]&mask,f[2]&mask};};
  auto local=[](const RtFace& f,const RtPos& pos) {
    return RtFace{f[0]-pos[0],f[1]-pos[1],f[2]-pos[2],f[3]};
  };
  for(size_t i=start;i<faces.size();) {
    auto pos=origin(faces[i]);
    uint64_t hash=1469598103934665603ull;
    size_t end=i;
    while(end<faces.size() && origin(faces[end])==pos && ((faces[end][3]>>16)&15u)==6) {
      for(auto x:local(faces[end],pos)) hash=(hash^x)*1099511628211ull;
      ++end;
    }
    if(end==i){ ++i; continue; }
    auto& p=patterns[hash];
    if(!p.count) { p.first=i; p.count=end-i; }
    bool same=p.count==end-i;
    auto ref=origin(faces[p.first]);
    for(size_t j=0;same && j<p.count;j++)
      same=local(faces[i+j],pos)==local(faces[p.first+j],ref);
    if(same) {++p.repeats;runs.push_back({i,end,&p});}
    i=end;
  }
  std::vector<Pattern*> best;
  for(auto& [key,p]:patterns) if(p.repeats>=16 && p.count<=262144) best.push_back(&p);
  std::sort(best.begin(),best.end(),[](auto a,auto b){return a->count*a->repeats>b->count*b->repeats;});
  if(best.size()>maxTypes) best.resize(maxTypes);
  for(auto p:best) {
    p->group=int(groups.size());
    auto& g=groups.emplace_back();
    g.positions.reserve(p->repeats);
    auto pos=origin(faces[p->first]);
    for(size_t j=0;j<p->count;j++) g.prototype.push_back(local(faces[p->first+j],pos));
    g.count=uint32_t(p->count);
  }
  size_t dst=start,src=start;
  for(auto& r:runs) if(r.pattern->group>=0) {
    while(src<r.begin) faces[dst++]=faces[src++];
    groups[r.pattern->group].positions.push_back(origin(faces[r.begin]));
    src=r.end;
  }
  while(src<faces.size()) faces[dst++]=faces[src++];
  faces.resize(dst);
}

