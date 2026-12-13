#pragma once
#include <OpenImageDenoise/oidn.h>

// Loaded only for denoised path tracing. Keep the network and device buffers
// alive across progressive frames, even when sampling is temporarily paused.
class NeuralFilter {
  HMODULE module = nullptr;
  OIDNDevice device = nullptr;
  OIDNBuffer images = nullptr;
  OIDNFilter filter = nullptr;
  unsigned width = 0, height = 0;
  bool cpu = false;
#define OIDN_FUNCTIONS(F) F(oidnNewDevice) F(oidnCommitDevice) F(oidnGetDeviceError) \
  F(oidnNewBuffer) F(oidnNewFilter) F(oidnSetFilterImage) F(oidnSetFilterBool) \
  F(oidnSetFilterFloat) F(oidnCommitFilter) F(oidnWriteBuffer) F(oidnExecuteFilter) \
  F(oidnReadBuffer) F(oidnReleaseBuffer) F(oidnReleaseFilter) F(oidnReleaseDevice)
#define DECLARE(fn) decltype(&::fn) fn = nullptr;
  OIDN_FUNCTIONS(DECLARE)
#undef DECLARE
  bool load(std::string& error) {
    if (module) return true;
    auto path = resolveExeDir() / "oidn" / "OpenImageDenoise.dll";
    module = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!module) { error = "Cannot load oidn/OpenImageDenoise.dll"; return false; }
#define LOAD(fn) if (!(fn = reinterpret_cast<decltype(fn)>(GetProcAddress(module,#fn)))) { \
    error = "Missing OIDN function " #fn; FreeLibrary(module); module=nullptr; return false; }
    OIDN_FUNCTIONS(LOAD)
#undef LOAD
#undef OIDN_FUNCTIONS
    return true;
  }
  void releaseImages() {
    if (filter) oidnReleaseFilter(filter);
    if (images) oidnReleaseBuffer(images);
    filter = nullptr;
    images = nullptr;
    width = height = 0;
  }
  void reset() {
    releaseImages();
    if (device) oidnReleaseDevice(device);
    device = nullptr;
  }
  bool ok(std::string& error) {
    const char* msg = nullptr;
    if (oidnGetDeviceError(device,&msg)==OIDN_ERROR_NONE) return true;
    error = std::string("OIDN ") + backend() + ": " + (msg ? msg : "unknown error");
    return false;
  }
  bool run(unsigned w, unsigned h, void* data, bool reuseGuides, std::string& error) {
    if (!device) {
      device = oidnNewDevice(cpu ? OIDN_DEVICE_TYPE_CPU : OIDN_DEVICE_TYPE_CUDA);
      if (!ok(error) || !device) return false;
      oidnCommitDevice(device);
      if (!ok(error)) return false;
    }
    // Three planes, half3 padded to eight bytes. Output reuses color.
    const size_t plane = size_t(w)*h*8;
    if (w!=width || h!=height) {
      releaseImages();
      reuseGuides=false;
      images = oidnNewBuffer(device,3*plane);
      if (!ok(error) || !images) return false;
      filter = oidnNewFilter(device,"RT");
      if (!ok(error) || !filter) return false;
      auto bind = [&](const char* name, size_t offset) {
        oidnSetFilterImage(filter,name,images,OIDN_FORMAT_HALF3,w,h,offset,8,w*8);
      };
      bind("color",0);
      bind("albedo",plane);
      bind("normal",2*plane);
      bind("output",0);
      oidnSetFilterBool(filter,"hdr",true);
      oidnSetFilterBool(filter,"cleanAux",true);
      // A single HDR scale across export tiles prevents local auto-exposure seams.
      oidnSetFilterFloat(filter,"inputScale",1.f);
      oidnCommitFilter(filter);
      if (!ok(error)) return false;
      width=w;
      height=h;
    }
    oidnWriteBuffer(images,0,reuseGuides ? plane : 3*plane,data);
    if (!ok(error)) return false;
    oidnExecuteFilter(filter);
    if (!ok(error)) return false;
    oidnReadBuffer(images,0,plane,data);
    return ok(error);
  }
public:
  NeuralFilter() = default;
  NeuralFilter(const NeuralFilter&) = delete;
  NeuralFilter& operator=(const NeuralFilter&) = delete;
  ~NeuralFilter() { reset(); if (module) FreeLibrary(module); }
  const char* backend() const { return cpu ? "CPU" : "CUDA"; }
  bool apply(unsigned w, unsigned h, void* data, bool reuseGuides, std::string& error) {
    if (!load(error)) return false;
    if (run(w,h,data,reuseGuides,error)) return true;
    reset();
    if (cpu) return false;
    cpu = true;
    error.clear();
    return run(w,h,data,false,error);
  }
};
