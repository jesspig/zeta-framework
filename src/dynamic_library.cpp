#include "dynamic_library.hpp"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace zeta::framework::detail {

bool DynamicLibrary::open(const std::string& path) {
  close();
  error_.clear();
#if defined(_WIN32)
  HMODULE module = LoadLibraryExA(path.c_str(), nullptr, 0);
  if (module == nullptr) {
    error_ = "LoadLibraryEx failed for " + path + " (GetLastError=" +
             std::to_string(static_cast<unsigned long>(GetLastError())) + ")";
    return false;
  }
  handle_ = module;
#else
  void* module = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (module == nullptr) {
    const char* message = dlerror();
    error_ = "dlopen failed for " + path + ": " +
             (message != nullptr ? message : "unknown error");
    return false;
  }
  handle_ = module;
#endif
  return true;
}

void* DynamicLibrary::symbol(const std::string& name) const {
  if (handle_ == nullptr) return nullptr;
#if defined(_WIN32)
  return reinterpret_cast<void*>(
      GetProcAddress(static_cast<HMODULE>(handle_), name.c_str()));
#else
  return dlsym(handle_, name.c_str());
#endif
}

void DynamicLibrary::close() {
  if (handle_ == nullptr) return;
#if defined(_WIN32)
  FreeLibrary(static_cast<HMODULE>(handle_));
#else
  dlclose(handle_);
#endif
  handle_ = nullptr;
}

void close_library_handle(void* handle) {
  if (handle == nullptr) return;
#if defined(_WIN32)
  FreeLibrary(static_cast<HMODULE>(handle));
#else
  dlclose(handle);
#endif
}

}  // namespace zeta::framework::detail