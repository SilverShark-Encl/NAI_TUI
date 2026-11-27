#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
namespace nai {
using json = nlohmann::json;
std::filesystem::path application_data_root();
std::filesystem::path default_data_directory();
struct Generation {
  std::string prompt, negative;
  int width = 832, height = 1216, steps = 28;
  double scale = 4.0;
  std::int64_t seed = -1;
  std::string sampler = "k_euler_ancestral";
  std::string noise_schedule = "karras";
};
struct Config {
  std::string image_url = "https://image.novelai.net/ai/generate-image";
  std::string data_dir = default_data_directory().string();
#ifdef NAI_PORTABLE_RELEASE
  std::string proxy;
#else
  std::string proxy = "http://127.0.0.1:7890";
#endif
  std::string token;                         // Saved as plaintext in config; UI warns the user.
  std::string request_format = "multipart";  // "json" for legacy/third-party gateways.
  std::string model = "nai-diffusion-5-full";
  std::string output_dir = (application_data_root() / "outputs").string();
  std::string preview = "auto";
  int timeout_seconds = 180;
  Generation generation;
  json seedvr2 = json::object();
  std::string last_image;
};
struct Suggestion {
  std::string tag;
  double count = 0;
  std::string translation;
  int category = -1;
  std::string matched_alias;
  std::string source;
  double score = 0;
};
std::filesystem::path default_config_path();
Config load_config(const std::filesystem::path&);
void save_config(const Config&, const std::filesystem::path&);
void validate(const Config&, const Generation&);
json make_payload(const Config&, const Generation&, std::uint32_t seed);
class Client {
 public:
  explicit Client(Config config) : config_(std::move(config)) {}
  std::vector<std::filesystem::path> generate(const Generation&,
                                              std::atomic_bool* cancel = nullptr) const;

 private:
  Config config_;
};
int run_ui(Config, const std::filesystem::path&);
}  // namespace nai
