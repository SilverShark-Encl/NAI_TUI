#pragma once
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
namespace nai {
struct Seedvr2Options {
  std::string backend = "xpu";
  std::string device = "Vulkan0";
  std::filesystem::path models;
  std::string model = "seedvr2_7b_int8_convrot.safetensors";
  std::string vae = "seedvr2_ema_vae_fp16.safetensors";
  int scale = 2;
  std::int64_t seed = 42;
};
class Seedvr2 {
 public:
  Seedvr2();
  ~Seedvr2();
  nlohmann::json Upscale(const Seedvr2Options&, const std::filesystem::path& input,
                         const std::filesystem::path& output, std::atomic_bool& cancel,
                         const std::function<void(std::string)>& progress = {});
  void Release();

 private:
  struct Process;
  std::unique_ptr<Process> process_;
};
}  // namespace nai
