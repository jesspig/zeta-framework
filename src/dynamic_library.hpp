#pragma once

// Internal platform dynamic-library wrapper (LoadLibrary / dlopen).
// Not part of the public surface.

#include <string>

namespace zeta::framework::detail {

class DynamicLibrary {
 public:
  DynamicLibrary() = default;
  ~DynamicLibrary() { close(); }
  DynamicLibrary(const DynamicLibrary&) = delete;
  DynamicLibrary& operator=(const DynamicLibrary&) = delete;

  bool open(const std::string& path);
  void* symbol(const std::string& name) const;
  void close();
  bool is_open() const { return handle_ != nullptr; }
  // Transfers ownership without closing; caller closes the handle
  // with close_library_handle.
  void* release_handle() {
    void* handle = handle_;
    handle_ = nullptr;
    return handle;
  }
  const std::string& error() const { return error_; }

 private:
  void* handle_ = nullptr;
  std::string error_;
};

void close_library_handle(void* handle);

}  // namespace zeta::framework::detail