#include <csignal>
#include <iostream>

#include "nai/core.hpp"
#include "nai/seedvr2.hpp"
namespace {
std::atomic_bool cancelled{false};
void stop(int) { cancelled.store(true); }
}  // namespace
int main(int argc, char** argv) {
  try {
    nai::Seedvr2Options options;
    const auto app = nai::application_data_root().parent_path();
    options.models = app / ".Data/Models/Seedvr2";
    std::filesystem::path input, output;
    for (int n = 1; n < argc; ++n) {
      std::string key = argv[n];
      if (key == "--help") {
        std::cout << "nai-seedvr2 --input PNG --output PNG [--backend xpu|vulkan] [--scale 1..8] "
                     "[--seed N] [--models DIR] [--model FILE] [--vae FILE] "
                     "[--device Vulkan0]\n";
        return 0;
      }
      if (++n >= argc) throw std::runtime_error("Missing option value");
      std::string value = argv[n];
      if (key == "--input")
        input = value;
      else if (key == "--output")
        output = value;
      else if (key == "--backend")
        options.backend = value;
      else if (key == "--scale")
        options.scale = std::stoi(value);
      else if (key == "--seed")
        options.seed = std::stoll(value);
      else if (key == "--models")
        options.models = value;
      else if (key == "--model")
        options.model = value;
      else if (key == "--vae")
        options.vae = value;
      else if (key == "--device")
        options.device = value;
      else
        throw std::runtime_error("Unknown option: " + key);
    }
    if (input.empty() || output.empty()) throw std::runtime_error("--input and --output required");
    std::signal(SIGINT, stop);
    std::signal(SIGTERM, stop);
    nai::Seedvr2 engine;
    std::cout << engine
                     .Upscale(options, input, output, cancelled,
                              [](std::string stage) { std::cerr << stage << '\n'; })
                     .dump(2)
              << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
