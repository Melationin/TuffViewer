#pragma once

#include <memory>

struct IWICImagingFactory;

namespace tuff::vkc {

struct WicSession;

// Stack scope on the loading thread. Nested decodes borrow the outer factory.
// The outermost scope releases COM before returning to the caller or thread pool.
class TextureDecodeScope {
public:
  TextureDecodeScope();
  ~TextureDecodeScope();
  TextureDecodeScope(const TextureDecodeScope&) = delete;
  TextureDecodeScope& operator=(const TextureDecodeScope&) = delete;

  IWICImagingFactory* factory() const;

private:
  std::unique_ptr<WicSession> owner_;
};

} // namespace tuff::vkc
