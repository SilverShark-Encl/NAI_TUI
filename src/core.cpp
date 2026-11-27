#include "nai/core.hpp"

#include <curl/curl.h>
#include <sys/stat.h>
#include <zip.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <random>

namespace nai {
namespace {
constexpr size_t limit = 64 * 1024 * 1024;
bool v5(const Config& c) { return c.model.starts_with("nai-diffusion-5"); }
bool structured(const Config& c) { return c.model.starts_with("nai-diffusion-4") || v5(c); }

void check_url(const std::string& u) {
  if (!(u.starts_with("https://") || u.starts_with("http://")) ||
      u.find_first_of("\r\n") != std::string::npos)
    throw std::runtime_error("API URL must use http:// or https://");
  auto a = u.find("://") + 3;
  if (u.substr(a, u.find('/', a) - a).find('@') != std::string::npos)
    throw std::runtime_error("Do not put credentials in URL");
}
struct Global {
  Global() {
    if (curl_global_init(CURL_GLOBAL_DEFAULT)) throw std::runtime_error("curl init failed");
  }
  ~Global() { curl_global_cleanup(); }
};
struct Transfer {
  std::string body;
  bool oversized = false;
};
size_t receive(char* d, size_t s, size_t n, void* arg) {
  auto& t = *static_cast<Transfer*>(arg);
  auto len = s * n;
  if (len > limit - t.body.size()) {
    t.oversized = true;
    return 0;
  }
  t.body.append(d, len);
  return len;
}
int progress(void* arg, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  auto p = static_cast<std::atomic_bool*>(arg);
  return p && p->load() ? 1 : 0;
}
std::string post_generation(const Config& c, const std::string& payload, std::atomic_bool* cancel) {
  static Global global;
  check_url(c.image_url);
  if (c.token.find_first_of("\r\n") != std::string::npos) throw std::runtime_error("Invalid token");
  if (c.timeout_seconds < 1 || c.timeout_seconds > 1800)
    throw std::runtime_error("Timeout must be 1..1800 seconds");
  if (cancel && cancel->load()) throw std::runtime_error("Cancelled");
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> h(curl_easy_init(), curl_easy_cleanup);
  if (!h) throw std::runtime_error("Cannot create HTTP client");
  curl_slist* raw = nullptr;
  if (const auto* bundle = std::getenv("NAI_CA_BUNDLE"); bundle && *bundle)
    curl_easy_setopt(h.get(), CURLOPT_CAINFO, bundle);
  raw = curl_slist_append(raw, "Accept: application/json, application/zip, image/png");
  if (c.request_format == "json") raw = curl_slist_append(raw, "Content-Type: application/json");
  if (!c.token.empty()) raw = curl_slist_append(raw, ("Authorization: Bearer " + c.token).c_str());
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(raw, curl_slist_free_all);
  Transfer t;
  curl_easy_setopt(h.get(), CURLOPT_URL, c.image_url.c_str());
  curl_easy_setopt(h.get(), CURLOPT_HTTPHEADER, headers.get());
  curl_easy_setopt(h.get(), CURLOPT_PROXY, c.proxy.c_str());
  curl_easy_setopt(h.get(), CURLOPT_NOPROXY, "localhost,127.0.0.1,::1");
  curl_easy_setopt(h.get(), CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(h.get(), CURLOPT_FOLLOWLOCATION, 0L);
  curl_easy_setopt(h.get(), CURLOPT_CONNECTTIMEOUT, 15L);
  curl_easy_setopt(h.get(), CURLOPT_TIMEOUT, static_cast<long>(c.timeout_seconds));
  curl_easy_setopt(h.get(), CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h.get(), CURLOPT_WRITEFUNCTION, receive);
  curl_easy_setopt(h.get(), CURLOPT_WRITEDATA, &t);
  curl_easy_setopt(h.get(), CURLOPT_USERAGENT, "nai-tui/1.0");
  curl_easy_setopt(h.get(), CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(h.get(), CURLOPT_XFERINFOFUNCTION, progress);
  curl_easy_setopt(h.get(), CURLOPT_XFERINFODATA, cancel);
  std::unique_ptr<curl_mime, decltype(&curl_mime_free)> mime(nullptr, curl_mime_free);
  if (c.request_format == "multipart") {
    mime.reset(curl_mime_init(h.get()));
    if (!mime) throw std::runtime_error("Cannot create multipart body");
    auto part = curl_mime_addpart(mime.get());
    if (!part) throw std::runtime_error("Cannot create multipart part");
    if (curl_mime_name(part, "request") || curl_mime_filename(part, "blob") ||
        curl_mime_type(part, "application/json") ||
        curl_mime_data(part, payload.data(), payload.size()))
      throw std::runtime_error("Cannot encode multipart body");
    curl_easy_setopt(h.get(), CURLOPT_MIMEPOST, mime.get());
  } else if (c.request_format == "json") {
    curl_easy_setopt(h.get(), CURLOPT_POST, 1L);
    curl_easy_setopt(h.get(), CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(h.get(), CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
  } else
    throw std::runtime_error("Request format must be json or multipart");
  auto result = curl_easy_perform(h.get());
  if (cancel && cancel->load()) throw std::runtime_error("Cancelled");
  if (t.oversized) throw std::runtime_error("Response exceeds 64 MiB");
  if (result != CURLE_OK)
    throw std::runtime_error(std::string("Network error: ") + curl_easy_strerror(result));
  long status = 0;
  curl_easy_getinfo(h.get(), CURLINFO_RESPONSE_CODE, &status);
  if (status < 200 || status >= 300)
    throw std::runtime_error("HTTP " + std::to_string(status) +
                             " (check endpoint, token, model, quota and parameters)");
  return t.body;
}
bool png(const std::string& s) {
  return s.size() >= 8 && s.compare(0, 8, "\x89PNG\r\n\x1a\n", 8) == 0;
}
std::string decode64(std::string s) {
  if (s.starts_with("data:")) {
    auto i = s.find(',');
    if (i == std::string::npos) throw std::runtime_error("Invalid image data URI");
    s = s.substr(i + 1);
  }
  const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  unsigned value = 0;
  int bits = 0;
  bool ended = false;
  for (unsigned char c : s) {
    if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
    if (c == '=') {
      ended = true;
      continue;
    }
    auto k = alphabet.find(c);
    if (ended || k == std::string::npos) throw std::runtime_error("Invalid base64 image");
    value = (value << 6) | static_cast<unsigned>(k);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>(value >> bits));
      if (out.size() > limit) throw std::runtime_error("Image too large");
    }
  }
  return out;
}
json response_json(const std::string& body) {
  try {
    return json::parse(body);
  } catch (const json::exception&) {
    throw std::runtime_error("Malformed JSON response (body omitted to protect credentials)");
  }
}
std::vector<std::string> images(const std::string& body) {
  if (png(body)) return {body};
  std::vector<std::string> out;
  if (body.starts_with("PK")) {
    zip_error_t error;
    zip_error_init(&error);
    auto* source = zip_source_buffer_create(body.data(), body.size(), 0, &error);
    if (!source) {
      zip_error_fini(&error);
      throw std::runtime_error("Invalid ZIP source");
    }
    auto* z = zip_open_from_source(source, ZIP_RDONLY, &error);
    zip_error_fini(&error);
    if (!z) {
      zip_source_free(source);
      throw std::runtime_error("Invalid ZIP response");
    }
    std::unique_ptr<zip_t, decltype(&zip_discard)> archive(z, zip_discard);
    auto count = zip_get_num_entries(z, 0);
    if (count > 128) throw std::runtime_error("Too many ZIP entries");
    size_t total = 0;
    for (zip_int64_t i = 0; i < count; ++i) {
      zip_stat_t st{};
      if (zip_stat_index(z, i, 0, &st)) throw std::runtime_error("Invalid ZIP entry");
      std::string name = st.name ? st.name : "";
      if (!name.ends_with(".png") && !name.ends_with(".PNG")) continue;
      if (st.size > limit - total) throw std::runtime_error("ZIP expanded images exceed 64 MiB");
      total += st.size;
      std::unique_ptr<zip_file_t, decltype(&zip_fclose)> f(zip_fopen_index(z, i, 0), zip_fclose);
      if (!f) throw std::runtime_error("Cannot read ZIP image");
      std::string data(static_cast<size_t>(st.size), '\0');
      size_t offset = 0;
      while (offset < data.size()) {
        auto n = zip_fread(f.get(), data.data() + offset, data.size() - offset);
        if (n <= 0) throw std::runtime_error("Truncated ZIP image");
        offset += n;
      }
      if (!png(data)) throw std::runtime_error("ZIP entry is not PNG");
      out.push_back(std::move(data));
    }
  } else {
    auto j = response_json(body);
    json list;
    if (j.contains("images"))
      list = j["images"];
    else if (j.contains("output"))
      list = j["output"];
    else if (j.contains("data"))
      list = j["data"];
    else
      throw std::runtime_error("Expected ZIP, PNG or JSON images");
    if (list.is_string()) list = json::array({list});
    if (!list.is_array() || list.size() > 16) throw std::runtime_error("Invalid JSON images");
    for (auto& v : list) {
      std::string s;
      if (v.is_string())
        s = v.get<std::string>();
      else if (v.contains("b64_json"))
        s = v.at("b64_json").get<std::string>();
      else
        throw std::runtime_error("Expected base64 image, not URL");
      auto data = decode64(s);
      if (!png(data)) throw std::runtime_error("Decoded image is not PNG");
      out.push_back(std::move(data));
    }
  }
  if (out.empty()) throw std::runtime_error("Response contains no PNG images");
  return out;
}
}  // namespace
std::filesystem::path application_data_root() {
  if (const auto* root = std::getenv("NAI_APP_ROOT"); root && *root) {
    if (!std::filesystem::path(root).is_absolute())
      throw std::runtime_error("NAI_APP_ROOT must be absolute");
    return std::filesystem::path(root) / ".Data";
  }
  std::error_code ec;
  auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
  auto directory = ec ? std::filesystem::current_path() : exe.parent_path();
  if (directory.filename() == "build" || directory.filename() == "bin")
    directory = directory.parent_path();
  return directory / ".Data";
}
std::filesystem::path default_config_path() { return application_data_root() / "config.json"; }
Config load_config(const std::filesystem::path& path) {
  Config c;
  if (std::filesystem::exists(path)) {
    std::ifstream f(path);
    json j;
    f >> j;
    c.last_image = j.value("last_image", std::string{});
    c.seedvr2 = j.value("seedvr2", json::object());
    c.token = j.value("token", c.token);
    c.image_url = j.value("image_url", c.image_url);
    c.data_dir = j.value("data_dir", c.data_dir);
    c.proxy = j.value("proxy", c.proxy);
    c.request_format = j.value("request_format", c.request_format);
    c.preview = j.value("preview", c.preview);
    c.model = j.value("model", c.model);
    c.output_dir = j.value("output_dir", c.output_dir);
    c.timeout_seconds = j.value("timeout_seconds", c.timeout_seconds);
    if (j.contains("generation")) {
      const auto& v = j.at("generation");
      auto& g = c.generation;
      g.prompt = v.value("prompt", g.prompt);
      g.negative = v.value("negative", g.negative);
      g.width = v.value("width", g.width);
      g.height = v.value("height", g.height);
      g.steps = v.value("steps", g.steps);
      g.scale = v.value("scale", g.scale);
      g.seed = v.value("seed", g.seed);
      g.sampler = v.value("sampler", g.sampler);
      g.noise_schedule = v.value("noise_schedule", g.noise_schedule);
    }
  }
  if (auto key = std::getenv("NAI_API_KEY")) c.token = key;
  return c;
}
void save_config(const Config& c, const std::filesystem::path& path) {
  check_url(c.image_url);
  if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path());
  auto tmp = path;
  tmp += ".tmp";
  json j = {
      {"token", c.token},     {"image_url", c.image_url},   {"data_dir", c.data_dir},
      {"proxy", c.proxy},     {"model", c.model},           {"request_format", c.request_format},
      {"preview", c.preview}, {"output_dir", c.output_dir}, {"timeout_seconds", c.timeout_seconds}};
  j["seedvr2"] = c.seedvr2;
  j["last_image"] = c.last_image;
  const auto& g = c.generation;
  j["generation"] = {
      {"prompt", g.prompt}, {"negative", g.negative}, {"width", g.width},
      {"height", g.height}, {"steps", g.steps},       {"scale", g.scale},
      {"seed", g.seed},     {"sampler", g.sampler},   {"noise_schedule", g.noise_schedule}};
  {
    std::ofstream f(tmp);
    if (!f) throw std::runtime_error("Cannot write config");
    f << j.dump(2) << '\n';
    f.close();
    if (!f) throw std::runtime_error("Cannot flush config");
  }
  chmod(tmp.c_str(), 0600);
  std::filesystem::rename(tmp, path);
}
void validate(const Config& c, const Generation& g) {
  check_url(c.image_url);
  if (c.request_format != "json" && c.request_format != "multipart")
    throw std::runtime_error("Request format must be json or multipart");
  if (c.model.empty()) throw std::runtime_error("Model is empty");
  if (c.model == "nai-diffusion-5-full-medium")
    throw std::runtime_error(
        "V5 Medium Effort is not supported in v1.0; use nai-diffusion-5-full or "
        "nai-diffusion-5-curated");
  if (g.prompt.empty() || g.prompt.size() > 32000)
    throw std::runtime_error("Prompt must contain 1..32000 bytes");
  if (g.width < 64 || g.height < 64 || g.width > 4096 || g.height > 4096 || g.width % 64 ||
      g.height % 64)
    throw std::runtime_error("Dimensions must be multiples of 64 in 64..4096");
  if (static_cast<long long>(g.width) * g.height > 3145728)
    throw std::runtime_error("Image area must not exceed 3 megapixels");
  if (g.steps < 1 || g.steps > 50 || !std::isfinite(g.scale) || g.scale < 0 || g.scale > 10)
    throw std::runtime_error("Steps: 1..50; scale: 0..10");
  if (g.seed < -1 || g.seed > 4294967295LL)
    throw std::runtime_error("Seed must be -1 (random) or uint32");
  if (g.sampler.empty() || g.noise_schedule.empty())
    throw std::runtime_error("Sampler and noise schedule cannot be empty");
  if (c.output_dir.empty()) throw std::runtime_error("Output directory is empty");
}
json make_payload(const Config& c, const Generation& g, std::uint32_t seed) {
  validate(c, g);
  json p = {{"params_version", 3},
            {"width", g.width},
            {"height", g.height},
            {"scale", g.scale},
            {"sampler", g.sampler},
            {"steps", g.steps},
            {"n_samples", 1},
            {"seed", seed},
            {"negative_prompt", g.negative},
            {"noise_schedule", g.noise_schedule},
            {"ucPreset", 3},
            {"qualityToggle", false},
            {"sm", false},
            {"sm_dyn", false},
            {"dynamic_thresholding", false},
            {"cfg_rescale", 0.0},
            {"legacy", false},
            {"add_original_image", true}};
  if (structured(c)) {
    p["v4_prompt"] = {{"caption", {{"base_caption", g.prompt}, {"char_captions", json::array()}}},
                      {"use_coords", false},
                      {"use_order", true}};
    p["v4_negative_prompt"] = {
        {"caption", {{"base_caption", g.negative}, {"char_captions", json::array()}}},
        {"legacy_uc", false}};
    p["characterPrompts"] = json::array();
    p["use_coords"] = false;
    p["legacy_v3_extend"] = false;
    p["autoSmea"] = false;
  }
  if (structured(c)) {
    p.erase("sm");
    p.erase("sm_dyn");
    p["legacy_uc"] = false;
    p["normalize_reference_strength_multiple"] = false;
  }
  const std::string noise = v5(c) && g.noise_schedule == "native" ? "karras" : g.noise_schedule;
  p["noise_schedule"] = noise;
  if (g.sampler == "k_euler_ancestral" && noise != "native") {
    p["deliberate_euler_ancestral_bug"] = false;
    p["prefer_brownian"] = true;
  }
  p["image_format"] = "png";
  const bool modern = c.request_format == "multipart" || v5(c);
  if (modern) {
    p["params_version"] = 4;
    p["ucPresetId"] = "none";
    p["qualityPresetId"] = "none";
    p["tag_hint_qt"] = 0;
    p["tag_hint_uc_preset"] = 0;
    p["controlnet_strength"] = 1;
    p.erase("ucPreset");
    p.erase("qualityToggle");
    if (g.negative.empty()) {
      p.erase("negative_prompt");
      p["uc"] = "";
    }
    if (structured(c)) p["inpaintImg2ImgStrength"] = 1.0;
  }
  if (v5(c)) p["straight_alpha"] = true;
  json result = {
      {"input", g.prompt}, {"model", c.model}, {"action", "generate"}, {"parameters", p}};
  if (modern) result["use_new_shared_trial"] = true;
  return result;
}
std::vector<std::filesystem::path> Client::generate(const Generation& g,
                                                    std::atomic_bool* cancel) const {
  validate(config_, g);
  std::random_device rng;
  auto seed = g.seed < 0 ? rng() : static_cast<std::uint32_t>(g.seed);
  auto payload = make_payload(config_, g, seed);
  auto data = payload.dump();
  auto result = images(post_generation(config_, data, cancel));
  if (cancel && cancel->load()) throw std::runtime_error("Cancelled");
  std::filesystem::create_directories(config_.output_dir);
  std::filesystem::path dir;
  bool created = false;
  for (int tries = 0; tries < 20 && !created; ++tries) {
    auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    dir = std::filesystem::path(config_.output_dir) /
          ("nai-" + std::to_string(stamp) + "-" + std::to_string(rng()));
    created = std::filesystem::create_directory(dir);
  }
  if (!created) throw std::runtime_error("Cannot create unique output directory");
  std::vector<std::filesystem::path> paths;
  try {
    for (size_t i = 0; i < result.size(); ++i) {
      auto path = dir / ("image-" + std::to_string(i + 1) + ".png");
      std::ofstream f(path, std::ios::binary);
      f.write(result[i].data(), result[i].size());
      f.close();
      if (!f) throw std::runtime_error("Cannot save PNG");
      // Retain only PNG critical chunks plus transparency needed for decoding.
      // Pixel data is copied verbatim, without recompression or quality loss.
      const auto& image = result[i];
      std::string clean = image.substr(0, 8);
      std::size_t offset = 8;
      while (offset + 12 <= image.size()) {
        std::uint32_t length = 0;
        for (int n = 0; n < 4; ++n)
          length = (length << 8) | static_cast<unsigned char>(image[offset + n]);
        if (length > image.size() - offset - 12) throw std::runtime_error("Truncated PNG chunk");
        auto type = image.substr(offset + 4, 4);
        if (!(static_cast<unsigned char>(type[0]) & 32) || type == "tRNS")
          clean.append(image, offset, length + 12);
        offset += length + 12;
        if (type == "IEND") break;
      }
      std::ofstream stripped(dir / ("image-" + std::to_string(i + 1) + "-clean.png"),
                             std::ios::binary);
      stripped.write(clean.data(), clean.size());
      stripped.close();
      if (!stripped) throw std::runtime_error("Cannot save metadata-free PNG");
      paths.push_back(std::filesystem::absolute(path));
    }
    std::ofstream f(dir / "request.json");
    f << payload.dump(2) << '\n';
    f.close();
    if (!f) throw std::runtime_error("Cannot save request metadata");
  } catch (...) {
    std::filesystem::remove_all(dir);
    throw;
  }
  return paths;
}
}  // namespace nai
