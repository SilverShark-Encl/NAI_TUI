#include <unistd.h>

#include <fstream>
#include <iostream>
#include <limits>

#include "nai/core.hpp"
void require(bool v, const char* message) {
  if (!v) throw std::runtime_error(message);
}
template <class F>
void rejects(F f) {
  bool failed = false;
  try {
    f();
  } catch (const std::exception&) {
    failed = true;
  }
  require(failed, "Expected validation failure");
}
int main() {
  try {
    nai::Config c;
    c.model = "nai-diffusion-4-5-full";
    nai::Generation g;
    g.prompt = "1girl, blue hair";
    g.negative = "lowres";
    g.seed = 123;
    auto p = nai::make_payload(c, g, 123);
    require(p["model"] == c.model, "model");
    require(p["action"] == "generate", "action");
    require(p["parameters"]["seed"] == 123, "seed");
    require(p["parameters"]["n_samples"] == 1, "samples");
    require(p["parameters"]["v4_prompt"]["caption"]["base_caption"] == g.prompt, "v4 prompt");
    require(p["parameters"]["v4_negative_prompt"]["caption"]["base_caption"] == g.negative,
            "v4 negative");
    require(p["parameters"]["params_version"] == 4, "modern version");
    require(p["use_new_shared_trial"] == true, "trial marker");
    require(!p["parameters"].contains("sm"), "v4 no smea");
    c.request_format = "json";
    require(nai::make_payload(c, g, 0)["parameters"]["params_version"] == 3, "legacy version");
    c.model = "nai-diffusion-3";
    require(!nai::make_payload(c, g, 0)["parameters"].contains("v4_prompt"), "v3 no v4");
    for (auto model : {"nai-diffusion-5-full", "nai-diffusion-5-curated"}) {
      auto v = c;
      v.model = model;
      for (auto format : {"json", "multipart"}) {
        v.request_format = format;
        auto vp = nai::make_payload(v, g, 42);
        require(vp["parameters"]["params_version"] == 4, "V5 version");
        require(vp["parameters"]["v4_prompt"]["caption"]["base_caption"] == g.prompt,
                "V5 structured prompt");
        require(vp["parameters"]["ucPresetId"] == "none", "V5 preset");
        require(vp["parameters"]["straight_alpha"] == true, "V5 straight alpha");
        require(!vp["parameters"].contains("sm"), "V5 no SMEA");
        require(vp["use_new_shared_trial"] == true, "V5 trial");
      }
    }
    auto v5config = c;
    v5config.model = "nai-diffusion-5-full";
    auto native = g;
    native.noise_schedule = "native";
    require(nai::make_payload(v5config, native, 0)["parameters"]["noise_schedule"] == "karras",
            "V5 native normalization");
    v5config.model = "nai-diffusion-5-full-medium";
    rejects([&] { nai::validate(v5config, g); });
    auto wide = g;
    wide.width = 4096;
    wide.height = 768;
    nai::validate(c, wide);
    auto bad = g;
    bad.width = 777;
    rejects([&] { nai::validate(c, bad); });
    bad = g;
    bad.steps = 0;
    rejects([&] { nai::validate(c, bad); });
    bad = g;
    bad.scale = std::numeric_limits<double>::quiet_NaN();
    rejects([&] { nai::validate(c, bad); });
    bad = g;
    bad.seed = 4294967296LL;
    rejects([&] { nai::validate(c, bad); });
    bad = g;
    bad.prompt = "";
    rejects([&] { nai::validate(c, bad); });
    auto invalid = c;
    invalid.image_url = "file:///etc/passwd";
    rejects([&] { nai::validate(invalid, g); });
    auto dir = std::filesystem::temp_directory_path() / ("nai-test-" + std::to_string(getpid()));
    std::filesystem::create_directories(dir);
    auto path = dir / "config.json";
    c.token = "PLAINTEXT_TEST_KEY";
    c.data_dir = "/tmp/offline-data-test";
    c.generation = g;
    c.last_image = "/tmp/last-image.png";
    c.seedvr2 = {{"backend", "vulkan"}, {"scale", "2"}};
    nai::save_config(c, path);
    std::ifstream f(path);
    nai::json saved;
    f >> saved;
    require(nai::load_config(path).last_image == c.last_image, "last image restored");
    require(saved["seedvr2"] == c.seedvr2, "SeedVR2 settings saved");
    require(nai::load_config(path).seedvr2 == c.seedvr2, "SeedVR2 settings restored");
    require(saved["token"] == c.token, "plaintext key saved");
    require(nai::load_config(path).token == c.token, "key restored");
    require(!saved.contains("suggest_url"), "online config retained");
    require(nai::load_config(path).data_dir == c.data_dir, "data dir roundtrip");
    require(nai::load_config(path).model == c.model, "config roundtrip");
    auto restored = nai::load_config(path).generation;
    require(restored.prompt == g.prompt && restored.negative == g.negative &&
                restored.seed == g.seed && restored.width == g.width &&
                restored.height == g.height && restored.steps == g.steps &&
                restored.scale == g.scale && restored.sampler == g.sampler &&
                restored.noise_schedule == g.noise_schedule,
            "generation roundtrip");
    std::filesystem::remove_all(dir);
    std::cout << "All core tests passed\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
