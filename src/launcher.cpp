#include <dlfcn.h>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv) {
  try {
    auto executable = std::filesystem::read_symlink("/proc/self/exe");
    auto directory = executable.parent_path();
    if (directory.filename() == "build" || directory.filename() == "bin")
      directory = directory.parent_path();
    if (const auto* root = std::getenv("NAI_APP_ROOT"); root && *root) {
      if (!std::filesystem::path(root).is_absolute())
        throw std::runtime_error("NAI_APP_ROOT must be absolute");
      directory = root;
    }
    const auto system = directory / ".Data/System";
    std::filesystem::create_directories(system);
    const auto library = system / "libnai_app.so";
    void* module = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!module) {
      const char* error = dlerror();
      throw std::runtime_error("Cannot load " + library.string() + ": " +
                               (error ? error : "unknown error") +
                               "\n请确认 .Data/System 内的共享库完整，或重新构建项目。");
    }
    // Keep modules resident until process termination: UI and dependency statics
    // may still own objects when the entry point returns.
    const auto abi = reinterpret_cast<int (*)()>(dlsym(module, "nai_module_abi"));
    const auto entry = reinterpret_cast<int (*)(int, char**)>(dlsym(module, "nai_module_main"));
    if (!abi || !entry || abi() != 1)
      throw std::runtime_error("Incompatible application module ABI (expected 1): " +
                               library.string());
    return entry(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "Startup error: " << error.what() << '\n';
    return 1;
  }
}
