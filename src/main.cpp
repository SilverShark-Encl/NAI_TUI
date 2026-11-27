#include <charconv>
#include <cstdlib>
#include <iostream>
#include <unordered_set>

#include "nai/core.hpp"
#include "nai/tags.hpp"
namespace {
const char* help = R"(nai-tui 1.0.0 - FTXUI NovelAI client
Usage: nai-tui [ui|suggest|related|data-info|generate|dump-request] [options]
  --config PATH         Config file (default: application .Data/config.json)
  --image-url URL        Full NovelAI generate endpoint
  --data-dir PATH        Offline databases directory (auto-discovered by default)
  --limit N              Offline results 1..100 (default 30)
  --request-format MODE json (third-party) or multipart (official default)
  --proxy URL           HTTP/SOCKS proxy
  --no-proxy            Disable all proxies
  --model MODEL         Default nai-diffusion-5-full; V3/V4/V4.5/V5 Full+Curated
  --preview MODE        auto, kitty, sixel, w3m, or blocks (default auto)
  --output DIR          Output directory
  --prompt TEXT         Positive prompt / offline tag query (English or Chinese)
  --negative TEXT       Negative prompt
  --width N --height N  Multiples of 64, 64..4096
  --steps N --scale N   Steps 1..50, guidance 0..10 (default 4)
  --seed N              -1=random, or uint32 seed
  --sampler NAME        Default k_euler_ancestral
  --noise-schedule NAME Default karras
  --timeout N           Request timeout seconds, 1..1800
  --help --version
WARNING: API Key is saved in PLAINTEXT in the config file. Keep .Data private.
'suggest', 'related' and 'data-info' are strictly offline, no API key required.
Download data once: python3 tools/download_data.py
'dump-request' is offline; 'generate' may spend credits. No automatic retries.
UI: Tab/Shift-Tab focus, Enter activate, Ctrl-Q exit; Cancel stops transfer.
)";
long long integer(const std::string& s) {
  long long n;
  auto [p, e] = std::from_chars(s.data(), s.data() + s.size(), n);
  if (e != std::errc{} || p != s.data() + s.size())
    throw std::runtime_error("Invalid integer: " + s);
  return n;
}
int smallint(const std::string& s) {
  auto n = integer(s);
  if (n < -2147483647LL || n > 2147483647LL) throw std::runtime_error("Integer out of range");
  return static_cast<int>(n);
}
}  // namespace
extern "C" int nai_module_abi() { return 1; }
extern "C" int nai_module_main(int argc, char** argv) {
  try {
    std::filesystem::path config_path = nai::default_config_path();
    const std::unordered_set<std::string> value_options = {
        "--image-url", "--data-dir",       "--limit",  "--request-format", "--proxy",
        "--model",     "--preview",        "--output", "--prompt",         "--negative",
        "--width",     "--height",         "--steps",  "--seed",           "--scale",
        "--sampler",   "--noise-schedule", "--timeout"};
    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "--help" || a == "-h") {
        std::cout << help;
        return 0;
      }
      if (a == "--version") {
        std::cout << "nai-tui 1.0.0\n";
        return 0;
      }
      if (a == "--config") {
        if (++i >= argc) throw std::runtime_error("Missing --config value");
        config_path = argv[i];
      } else if (a == "ui" || a == "suggest" || a == "related" || a == "data-info" ||
                 a == "generate" || a == "dump-request" || a == "--no-proxy") {
        continue;
      } else if (value_options.contains(a)) {
        if (++i >= argc) throw std::runtime_error("Missing option value: " + a);
      } else
        throw std::runtime_error("Unknown option: " + a);
    }
    const auto storage = nai::application_data_root();
    std::filesystem::create_directories(storage / "data");
    std::filesystem::create_directories(storage / "outputs");
    auto c = nai::load_config(config_path);
    if (!std::filesystem::exists(config_path)) nai::save_config(c, config_path);
    nai::Generation g = c.generation;
    std::string mode = "ui";
    int limit = 30;
    for (int i = 1; i < argc; ++i) {
      std::string a = argv[i];
      if (a == "ui" || a == "suggest" || a == "related" || a == "data-info" || a == "generate" ||
          a == "dump-request") {
        mode = a;
        continue;
      }
      if (a == "--no-proxy") {
        c.proxy.clear();
        continue;
      }
      if (i + 1 >= argc) throw std::runtime_error("Missing option value: " + a);
      std::string v = argv[++i];
      if (a == "--config")
        continue;
      else if (a == "--image-url")
        c.image_url = v;
      else if (a == "--data-dir")
        c.data_dir = v;
      else if (a == "--limit")
        limit = smallint(v);
      else if (a == "--request-format")
        c.request_format = v;
      else if (a == "--proxy")
        c.proxy = v;
      else if (a == "--model")
        c.model = v;
      else if (a == "--preview")
        c.preview = v;
      else if (a == "--output")
        c.output_dir = v;
      else if (a == "--prompt")
        g.prompt = v;
      else if (a == "--negative")
        g.negative = v;
      else if (a == "--width")
        g.width = smallint(v);
      else if (a == "--height")
        g.height = smallint(v);
      else if (a == "--steps")
        g.steps = smallint(v);
      else if (a == "--seed")
        g.seed = integer(v);
      else if (a == "--scale") {
        size_t used = 0;
        g.scale = std::stod(v, &used);
        if (used != v.size()) throw std::runtime_error("Invalid scale");
      } else if (a == "--sampler")
        g.sampler = v;
      else if (a == "--noise-schedule")
        g.noise_schedule = v;
      else if (a == "--timeout")
        c.timeout_seconds = smallint(v);
      else
        throw std::runtime_error("Unknown option: " + a);
    }
    if (mode == "ui") {
      c.generation = g;
      return nai::run_ui(c, config_path);
    }
    if (mode == "dump-request") {
      std::cout
          << nai::make_payload(c, g, g.seed < 0 ? 0 : static_cast<std::uint32_t>(g.seed)).dump(2)
          << '\n';
      return 0;
    }
    if (mode == "data-info") {
      std::cout << nai::OfflineTags(c.data_dir).stats().dump(2) << '\n';
      return 0;
    }
    if (mode == "suggest" || mode == "related") {
      nai::OfflineTags tags(c.data_dir);
      auto suggestions =
          mode == "suggest" ? tags.search(g.prompt, limit) : tags.related(g.prompt, limit);
      nai::json result = nai::json::array();
      for (auto& s : suggestions)
        result.push_back({{"tag", s.tag},
                          {"count", s.count},
                          {"translation", s.translation},
                          {"category", s.category},
                          {"matched_alias", s.matched_alias},
                          {"source", s.source},
                          {"score", s.score}});
      std::cout << result.dump(2) << '\n';
    } else {
      c.generation = g;
      nai::validate(c, g);
      nai::save_config(c, config_path);
      for (auto& p : nai::Client(c).generate(g)) std::cout << p.string() << '\n';
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "Error: " << e.what() << '\n';
    return 1;
  }
}
