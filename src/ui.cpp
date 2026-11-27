#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <fstream>
#include <ftxui/component/component.hpp>
#include <ftxui/component/component_options.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/string.hpp>
#include <ftxui/screen/terminal.hpp>
#include <iterator>
#include <mutex>
#include <optional>
#include <regex>
#include <stdexcept>
#include <thread>
#include <utility>

#include "nai/core.hpp"
#include "nai/preview.hpp"
#include "nai/preview_session.hpp"
#include "nai/prompt_edit.hpp"
#include "nai/prompt_wrap.hpp"
#include "nai/seedvr2.hpp"
#include "nai/tags.hpp"

namespace nai {
namespace {
using namespace ftxui;
// FTXUI Event::Custom is NUL, which is also the usual Ctrl+Space encoding.
// Worker notifications must not shadow that real key.
const Event worker_event = Event::Special("nai-tui:worker-complete");
class Application {
 public:
  Application(Config config, std::filesystem::path path)
      : config_(std::move(config)),
        config_path_(std::move(path)),
        image_url_(config_.image_url),
        data_dir_(config_.data_dir),
        proxy_(config_.proxy),
        token_(config_.token),
        model_(config_.model),
        output_dir_(config_.output_dir),
        request_format_(config_.request_format),
        timeout_(std::to_string(config_.timeout_seconds)),
        native_(ParseNativeMode(config_.preview), [this] { screen_.PostEvent(worker_event); }) {
    config_contents_ = ReadConfig();
    const auto& g = config_.generation;
    tags_[0].text = g.prompt;
    tags_[1].text = g.negative;
    width_ = std::to_string(g.width);
    height_ = std::to_string(g.height);
    steps_ = std::to_string(g.steps);
    scale_ = std::to_string(g.scale);
    seed_ = std::to_string(g.seed);
    sampler_ = g.sampler;
    noise_ = g.noise_schedule;
    const auto& sr = config_.seedvr2;
    sr_backend_ = sr.value("backend", "xpu");
    sr_device_ = sr.value("device", "Vulkan0");
    sr_scale_ = sr.value("scale", "2");
    sr_seed_ = sr.value("seed", "42");
    sr_model_ = sr.value("model", "seedvr2_7b_int8_convrot.safetensors");
    sr_vae_ = sr.value("vae", "seedvr2_ema_vae_fp16.safetensors");
    const auto app = application_data_root().parent_path();
    sr_models_ = sr.value("models", (app / ".Data/Models/Seedvr2").string());
    if (std::filesystem::path(sr_models_).lexically_normal() == app / "Data/Models/Seedvr2")
      sr_models_ = (application_data_root() / "Models/Seedvr2").string();
    std::filesystem::create_directories(sr_models_);
    sr_input_ = sr.value("input", config_.last_image);
    if (!config_.last_image.empty() && std::filesystem::is_regular_file(config_.last_image)) {
      paths_.push_back(config_.last_image);
      result_labels_.push_back("Image 1");
      LoadPreview();
    }
    LoadSeedPreview();
    Build();
  }
  ~Application() { Stop(); }
  int Run() {
    tag_worker_ = std::thread([this] { TagWorker(); });
    screen_.Loop(root_);
    Stop();
    return 0;
  }

 private:
  using Clock = std::chrono::steady_clock;
  struct TagRequest {
    std::uint64_t ticket;
    int target, cursor;
    std::string text;
    TagSpan span;
    std::string data_dir;
    bool related, manual;
    Clock::time_point deadline;
  };
  struct TagResult {
    TagRequest request;
    std::vector<Suggestion> suggestions;
    std::string error;
  };
  struct TagPage {
    std::string text;
    int cursor = 0;
    bool normal = false;
    bool delete_pending = false;
    int preferred_column = -1;
    std::size_t revision = 0;
    std::optional<TagResult> menu;
    std::size_t selected = 0;
    std::string notice;
  };
  struct Result {
    bool cancelled = false;
    std::vector<std::filesystem::path> paths;
    std::string error;
  };
  void Stop() {
    native_.Stop();
    cancel_.store(true);
    {
      std::lock_guard lock(tag_mutex_);
      tag_stopping_ = true;
      tag_cancel_.store(true);
      pending_tag_.reset();
    }
    tag_cv_.notify_one();
    if (tag_worker_.joinable()) tag_worker_.join();
    if (worker_.joinable()) worker_.join();
  }
  void InvalidateTags() {
    {
      std::lock_guard lock(tag_mutex_);
      ++tag_ticket_;
      tag_cancel_.store(true);
      pending_tag_.reset();
      completed_tag_.reset();
    }
    tag_cv_.notify_one();
    for (auto& page : tags_) {
      page.menu.reset();
      page.selected = 0;
      page.notice.clear();
    }
  }
  void SwitchPage(int next) {
    if (next == page_) return;
    InvalidateTags();
    page_ = next;
  }
  void QueueTags(int target, bool related = false, bool manual = false) {
    InvalidateTags();
    auto& page = tags_[target];
    const auto cursor =
        std::min(page.text.size(), static_cast<std::size_t>(std::max(0, page.cursor)));
    auto span = PromptTagAt(page.text, cursor);
    if (related) {
      auto source = span;
      if (source.query.empty()) {
        auto previous = cursor;
        while (previous && (page.text[previous - 1] == ' ' || page.text[previous - 1] == '\t'))
          --previous;
        if (previous && page.text[previous - 1] == ',')
          source = PromptTagAt(page.text, previous - 1);
        else if (previous >= 3 && page.text.compare(previous - 3, 3, "，") == 0)
          source = PromptTagAt(page.text, previous - 3);
      }
      span.query = page.text.substr(source.begin, source.end - source.begin);
    }
    if (span.query.empty() || span.query.size() > 1024) {
      if (manual) page.notice = "No tag at cursor / 光标处没有可查询标签";
      return;
    }
    if (manual) page.notice = "Searching local tags... / 正在查询本地标签";
    {
      std::lock_guard lock(tag_mutex_);
      pending_tag_ = TagRequest{
          tag_ticket_, target,          page.cursor,
          page.text,   std::move(span), data_dir_,
          related,     manual,          Clock::now() + std::chrono::milliseconds(manual ? 0 : 120)};
    }
    tag_cv_.notify_one();
  }
  void TagWorker() {
    std::unique_lock lock(tag_mutex_);
    for (;;) {
      tag_cv_.wait(lock, [this] { return tag_stopping_ || pending_tag_.has_value(); });
      if (tag_stopping_) return;
      const auto ticket = pending_tag_->ticket;
      const auto deadline = pending_tag_->deadline;
      if (tag_cv_.wait_until(lock, deadline, [this, ticket] {
            return tag_stopping_ || !pending_tag_ || pending_tag_->ticket != ticket;
          }))
        continue;
      TagResult result{std::move(*pending_tag_), {}, {}};
      pending_tag_.reset();
      tag_cancel_.store(false);
      lock.unlock();
      try {
        OfflineTags database(result.request.data_dir);
        result.suggestions = result.request.related
                                 ? database.related(result.request.span.query, 20, &tag_cancel_)
                                 : database.search(result.request.span.query, 20, &tag_cancel_);
      } catch (const std::exception& e) {
        result.error = e.what();
      } catch (...) {
        result.error = "Unknown offline lookup error / 本地查询出错";
      }
      lock.lock();
      if (tag_stopping_) return;
      if (tag_ticket_ != ticket || tag_cancel_.load()) continue;
      completed_tag_ = std::move(result);
      lock.unlock();
      screen_.PostEvent(worker_event);
      lock.lock();
    }
  }
  bool TagRequestIsCurrent(const TagRequest& request) const {
    const auto& page = tags_[request.target];
    // Only the UI thread advances tag_ticket_ or reads editor state.
    return page_ == request.target + 1 && request.ticket == tag_ticket_ &&
           page.cursor == request.cursor && page.text == request.text;
  }
  void CompleteTags() {
    std::optional<TagResult> result;
    {
      std::lock_guard lock(tag_mutex_);
      result.swap(completed_tag_);
    }
    if (!result || !TagRequestIsCurrent(result->request)) return;
    auto& page = tags_[result->request.target];
    if (!result->error.empty()) {
      // The actual error may include a long data path; put the actionable hint first.
      page.notice = "Lookup error: run python3 tools/download_data.py | " + result->error;
    } else if (result->suggestions.empty()) {
      page.notice = result->request.manual ? "No matching tags / 没有匹配标签" : "";
    } else {
      page.notice.clear();
      page.selected = 0;
      page.menu = std::move(result);
    }
  }
  static int Integer(const std::string& value, const char* label) {
    try {
      std::size_t end = 0;
      int n = std::stoi(value, &end);
      if (end != value.size()) throw std::invalid_argument("integer");
      return n;
    } catch (...) {
      throw std::runtime_error(std::string(label) + ": invalid integer / 无效整数");
    }
  }
  std::string ReadConfig() const {
    std::ifstream file(config_path_, std::ios::binary);
    if (!file && std::filesystem::exists(config_path_))
      throw std::runtime_error("Cannot read config");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  }
  void PersistConfig(const Config& config) {
    if (ReadConfig() != config_contents_)
      throw std::runtime_error(
          "Config changed externally; restart to reload / 配置已被外部修改，未覆盖，请重启加载");
    save_config(config, config_path_);
    config_contents_ = ReadConfig();
  }
  Config SnapshotConfig() const {
    Config c = config_;
    c.image_url = image_url_;
    c.data_dir = data_dir_;
    c.proxy = proxy_;
    c.token = token_;
    c.model = model_;
    c.output_dir = output_dir_;
    c.request_format = request_format_;
    if (result_selected_ >= 0 && static_cast<std::size_t>(result_selected_) < paths_.size())
      c.last_image = paths_[result_selected_].string();
    c.seedvr2 = {{"input", sr_input_}, {"backend", sr_backend_}, {"device", sr_device_},
                 {"scale", sr_scale_}, {"seed", sr_seed_},       {"model", sr_model_},
                 {"vae", sr_vae_},     {"models", sr_models_}};
    if (c.request_format != "json" && c.request_format != "multipart")
      throw std::runtime_error(
          "Request format must be json or multipart / 请求格式须为 json 或 multipart");
    c.timeout_seconds = Integer(timeout_, "Timeout");
    if (c.timeout_seconds <= 0)
      throw std::runtime_error("Timeout must be positive / 超时必须大于零");
    return c;
  }
  Generation SnapshotGeneration() const {
    Generation g;
    g.prompt = tags_[0].text;
    g.negative = tags_[1].text;
    g.width = Integer(width_, "Width");
    g.height = Integer(height_, "Height");
    g.steps = Integer(steps_, "Steps");
    g.sampler = sampler_;
    g.noise_schedule = noise_;
    try {
      std::size_t end = 0;
      g.scale = std::stod(scale_, &end);
      if (end != scale_.size() || !std::isfinite(g.scale)) throw std::invalid_argument("scale");
    } catch (...) {
      throw std::runtime_error("Scale: invalid number / 无效数值");
    }
    try {
      std::size_t end = 0;
      g.seed = std::stoll(seed_, &end);
      if (end != seed_.size()) throw std::invalid_argument("seed");
    } catch (...) {
      throw std::runtime_error("Seed: invalid integer / 无效整数");
    }
    return g;
  }
  void Start() {
    if (busy_) {
      status_ = "Busy / 请求进行中，请先等待或取消";
      return;
    }
    try {
      auto config = SnapshotConfig();
      auto generation = SnapshotGeneration();
      validate(config, generation);
      config.generation = generation;
      PersistConfig(config);
      if (worker_.joinable()) worker_.join();
      cancel_.store(false);
      worker_ = std::thread([this, config = std::move(config), generation = std::move(generation)] {
        Result result;
        try {
          result.paths = Client(config).generate(generation, &cancel_);
        } catch (const std::exception& e) {
          result.error = e.what();
        } catch (...) {
          result.error = "Unknown worker error / 未知后台错误";
        }
        result.cancelled = cancel_.load();
        {
          std::lock_guard lock(result_mutex_);
          result_ = std::move(result);
        }
        screen_.PostEvent(worker_event);
      });
      busy_ = true;
      status_ = "Generating... / 正在生成";
    } catch (const std::exception& e) {
      status_ = std::string("Error / 错误: ") + e.what();
    }
  }
  void SendToSeedvr2() {
    if (result_selected_ < 0 || static_cast<std::size_t>(result_selected_) >= paths_.size()) {
      status_ = "SeedVR2: no selected image / 请先生成或填写图片路径";
      return;
    }
    sr_input_ = paths_[result_selected_].string();
    LoadSeedPreview();
    SwitchPage(4);
    status_ = "Image sent to SeedVR2 / 已发送图片，调整倍率后开始放大";
  }
  void StartSeedvr2() {
    if (busy_) {
      status_ = "Busy / 请等待或取消当前任务";
      return;
    }
    try {
      Seedvr2Options options;
      options.backend = sr_backend_;
      options.device = sr_device_;
      options.scale = Integer(sr_scale_, "SeedVR2 scale");
      std::size_t seed_end = 0;
      options.seed = std::stoll(sr_seed_, &seed_end);
      if (seed_end != sr_seed_.size()) throw std::runtime_error("SeedVR2 seed must be an integer");
      options.models = sr_models_;
      options.model = sr_model_;
      options.vae = sr_vae_;
      if (sr_input_.empty()) throw std::runtime_error("Select an input PNG / 请填写图片路径");
      if (options.backend != "xpu" && options.backend != "vulkan")
        throw std::runtime_error("SeedVR2 backend must be xpu or vulkan");
      if (options.scale < 1 || options.scale > 8)
        throw std::runtime_error("SeedVR2 scale must be 1..8 integer");
      auto config = SnapshotConfig();
      config.generation = SnapshotGeneration();
      PersistConfig(config);
      if (worker_.joinable()) worker_.join();
      const auto stamp = Clock::now().time_since_epoch().count();
      auto output = std::filesystem::path(output_dir_) / ("seedvr2-" + std::to_string(stamp)) /
                    "upscaled.png";
      const auto input = std::filesystem::path(sr_input_);
      cancel_.store(false);
      worker_ = std::thread([this, options, input, output] {
        Result result;
        try {
          seedvr2_.Upscale(options, input, output, cancel_, [this](std::string stage) {
            {
              std::lock_guard lock(stage_mutex_);
              stage_ = "SeedVR2: " + stage;
            }
            screen_.PostEvent(worker_event);
          });
          result.paths.push_back(std::filesystem::absolute(output));
        } catch (const std::exception& error) {
          result.error = error.what();
          result.cancelled = cancel_.load();
        }
        {
          std::lock_guard lock(result_mutex_);
          result_ = std::move(result);
        }
        screen_.PostEvent(worker_event);
      });
      busy_ = true;
      status_ = "SeedVR2: starting / 正在启动放大";
    } catch (const std::exception& error) {
      status_ = std::string("SeedVR2: ") + error.what();
    }
  }
  void LoadSeedPreview() {
    if (sr_loaded_ == sr_input_) return;
    sr_loaded_ = sr_input_;
    sr_preview_error_.clear();
    sr_preview_ = PreviewImage{};
    native_.Invalidate();
    if (sr_input_.empty()) return;
    try {
      sr_preview_.load(sr_input_);
    } catch (const std::exception& error) {
      sr_preview_error_ = error.what();
    }
  }
  Element SeedPreview(int columns, int rows) {
    const bool ready = !sr_preview_.empty();
    const bool bitmap = ready && native_.UseNative(sr_input_, columns, rows);
    Element content = bitmap  ? native_.Placeholder(columns, rows)
                      : ready ? sr_preview_.render(columns, rows)
                      : sr_input_.empty()
                          ? paragraph("Select a PNG / 请选择输入图片")
                          : paragraph("Preview error / 预览失败: " + sr_preview_error_);
    return vbox({text("INPUT PREVIEW / 输入图预览") | bold | color(Color::Cyan),
                 content | center | size(WIDTH, EQUAL, columns) | size(HEIGHT, EQUAL, rows) |
                     reflect(native_box_)}) |
           border;
  }
  Component Seedvr2Workspace() {
    InputOption input_option;
    input_option.multiline = false;
    input_option.on_change = [this] { LoadSeedPreview(); };
    auto input = Input(&sr_input_, "PNG path / 输入图片路径", input_option);
    auto scale = Input(&sr_scale_, "1..8");
    auto backend = Input(&sr_backend_, "xpu / vulkan");
    auto device = Input(&sr_device_, "Vulkan0");
    auto seed = Input(&sr_seed_, "42");
    auto models = Input(&sr_models_, ".Data/Models/Seedvr2");
    auto model = Input(&sr_model_, "INT8 safetensors model filename");
    auto vae = Input(&sr_vae_, "SeedVR2 VAE filename");
    auto run = Button("Upscale / 开始放大", [this] { StartSeedvr2(); });
    auto cancel = Button("Cancel / 取消", [this] { Cancel(); });
    auto release = Button("Release models / 释放模型", [this] {
      if (busy_) {
        status_ = "Busy / 请先取消或等待";
        return;
      }
      seedvr2_.Release();
      status_ = "SeedVR2 models released / 已释放模型";
    });
    auto fields = Container::Vertical(
        {input, scale, backend, device, seed, models, model, vae, run, cancel, release});
    return Renderer(fields, [=, this] {
      const auto dim = Terminal::Size();
      auto controls =
          vbox({text("[4] SEEDVR2 / 图片放大") | bold | color(Color::Cyan), Row("Input PNG", input),
                Row("Upscale factor / 放大倍率 (integer 1..8)", scale),
                Row("Backend / 推理后端: xpu or vulkan", backend), Row("Vulkan device", device),
                Row("Seed", seed), Row("Model directory", models),
                Row("DiT model (INT8 supported)", model), Row("VAE", vae),

                paragraph("XPU: 独立本地环境，常驻复用模型；Vulkan: sd.cpp "
                          "PR2300。首次加载较慢。"),
                run->Render(), cancel->Render(), release->Render()}) |
          vscroll_indicator | yframe | flex;
      if (dim.dimx >= 100) {
        const int controls_width = std::clamp(dim.dimx / 2, 44, 60);
        return hbox(
            {SeedPreview(std::max(1, dim.dimx - controls_width - 3), std::max(1, dim.dimy - 8)) |
                 flex,
             controls | size(WIDTH, EQUAL, controls_width)});
      }
      return vbox({SeedPreview(std::max(1, dim.dimx - 2), std::max(2, (dim.dimy - 8) / 3)),
                   controls | flex});
    });
  }
  void LoadPreview() {
    native_.Invalidate();
    if (result_selected_ < 0 || static_cast<std::size_t>(result_selected_) >= paths_.size()) return;
    try {
      preview_.load(paths_[result_selected_]);
      preview_error_.clear();
    } catch (const std::exception& e) {
      preview_error_ = e.what();
    }
  }
  void Complete() {
    std::optional<Result> result;
    {
      std::lock_guard<std::mutex> lock(result_mutex_);
      result.swap(result_);
    }
    if (!result) {
      std::lock_guard lock(stage_mutex_);
      if (busy_ && !stage_.empty()) {
        status_ = stage_;
        stage_.clear();
      }
      return;
    }
    if (worker_.joinable()) worker_.join();
    busy_ = false;
    {
      std::lock_guard lock(stage_mutex_);
      stage_.clear();
    }
    if (!result->paths.empty()) {
      paths_ = std::move(result->paths);
      result_labels_.clear();
      for (std::size_t i = 0; i < paths_.size(); ++i)
        result_labels_.push_back("Image " + std::to_string(i + 1));
      result_selected_ = 0;
      LoadPreview();
    }
    if (result->cancelled) {
      status_ = "Cancelled / 已取消";
      if (!result->error.empty()) status_ += ": " + result->error;
    } else if (!result->error.empty())
      status_ = "Error / 错误: " + result->error;
    else {
      status_ = "Completed / 已完成: " + std::to_string(paths_.size()) + " image(s)";
      SwitchPage(0);
    }
  }
  void AcceptTag(int target) {
    auto& page = tags_[target];
    if (!page.menu || !TagRequestIsCurrent(page.menu->request)) return;
    const auto& request = page.menu->request;
    const auto& tag = page.menu->suggestions[page.selected].tag;
    const bool related = request.related;
    page.cursor = static_cast<int>(related ? AppendRelatedPromptTag(page.text, request.cursor, tag)
                                           : ApplyPromptTag(page.text, request.span, tag));
    InvalidateTags();
    page.notice = related ? "Related tag inserted / 已插入相关标签" : "Tag accepted / 已接受标签";
  }
  void Cancel() {
    if (busy_) {
      cancel_.store(true);
      status_ = "Cancelling... / 正在取消";
    } else
      status_ = "Idle / 当前无请求";
  }
  void Quit() {
    Save();
    cancel_.store(true);
    screen_.Exit();
  }
  void Save() {
    try {
      Config c = SnapshotConfig();
      c.generation = SnapshotGeneration();
      PersistConfig(c);
      status_ = "Saved (plaintext key) / 已保存，API Key 为明文: " + config_path_.string();
    } catch (const std::exception& e) {
      status_ = std::string("Save error / 保存失败: ") + e.what();
    }
  }
  static Element Row(const std::string& label, const Component& input) {
    return vbox({text(label) | bold, input->Render() | bgcolor(Color::RGB(32, 35, 40))});
  }
  int MenuRows() const {
    // The popup header plus candidate rows takes at most about one-third of the workspace.
    return std::clamp((Terminal::Size().dimy - 5) / 3 - 1, 0, 5);
  }
  static std::size_t PrevChar(std::string_view text, std::size_t cursor) {
    if (!cursor) return 0;
    do {
      --cursor;
    } while (cursor && (static_cast<unsigned char>(text[cursor]) & 0xc0) == 0x80);
    return cursor;
  }
  static std::size_t NextChar(std::string_view text, std::size_t cursor) {
    if (cursor >= text.size()) return text.size();
    do {
      ++cursor;
    } while (cursor < text.size() && (static_cast<unsigned char>(text[cursor]) & 0xc0) == 0x80);
    return cursor;
  }
  static std::size_t LineStart(std::string_view text, std::size_t cursor) {
    if (!cursor) return 0;
    const auto newline = text.rfind('\n', cursor - 1);
    return newline == text.npos ? 0 : newline + 1;
  }
  static std::size_t LineEnd(std::string_view text, std::size_t cursor) {
    const auto newline = text.find('\n', cursor);
    return newline == text.npos ? text.size() : newline;
  }
  // Shared by cursor keys and Normal-mode vertical moves. Keep the desired visual
  // column across short lines, without ever landing inside a UTF-8 character.
  static void MoveVertical(TagPage& page, bool down) {
    const std::string_view text = page.text;
    const auto cursor = static_cast<std::size_t>(page.cursor);
    const auto rows = WrapPrompt(text, std::max(1, Terminal::Size().dimx - 3));
    std::size_t row = 0;
    while (row + 1 < rows.size() && cursor >= rows[row + 1].first) ++row;
    if ((down && row + 1 == rows.size()) || (!down && row == 0)) return;
    if (page.preferred_column < 0)
      page.preferred_column =
          string_width(std::string(text.substr(rows[row].first, cursor - rows[row].first)));
    const auto target = down ? row + 1 : row - 1;
    auto next = rows[target].first;
    const auto last = rows[target].second;
    int column = 0;
    while (next < last) {
      const auto after = NextChar(text, next);
      const auto w = string_width(std::string(text.substr(next, after - next)));
      if (column + w > page.preferred_column) break;
      next = after;
      column += w;
    }
    if (next == last && next > rows[target].first &&
        (page.normal || (target + 1 < rows.size() && rows[target + 1].first == last)))
      next = PrevChar(text, next);
    page.cursor = static_cast<int>(next);
  }
  static void NormalKey(TagPage& page, char key) {
    if (key == 'd') {
      if (!page.delete_pending) {
        page.delete_pending = true;
        return;
      }
      page.delete_pending = false;
      auto start = LineStart(page.text, page.cursor);
      const auto end = LineEnd(page.text, page.cursor);
      if (end < page.text.size())
        page.text.erase(start, end - start + 1);
      else if (start > 0) {
        page.text.erase(start - 1);
        start = LineStart(page.text, start - 1);
      } else
        page.text.clear();
      page.cursor = static_cast<int>(std::min(start, page.text.size()));
      page.preferred_column = -1;
      ++page.revision;
      return;
    }
    page.delete_pending = false;
    const std::string_view text = page.text;
    const auto cursor = static_cast<std::size_t>(page.cursor);
    const auto start = LineStart(text, cursor), end = LineEnd(text, cursor);
    if (key == 'j' || key == 'k') {
      MoveVertical(page, key == 'j');
      return;
    }
    page.preferred_column = -1;
    auto next = cursor;
    switch (key) {
      case 'h':
        if (cursor > start) next = PrevChar(text, cursor);
        break;
      case 'l':
        if (cursor < end && NextChar(text, cursor) < end) next = NextChar(text, cursor);
        break;
      case '0':
        next = start;
        break;
      case '^':
        next = start;
        while (next < end && (text[next] == ' ' || text[next] == '\t')) ++next;
        if (next == end && end > start) next = PrevChar(text, end);
        break;
      case '$':
        next = end == start ? end : PrevChar(text, end);
        break;
      case 'i':
        page.normal = false;
        break;
      case 'a':
        page.normal = false;
        if (cursor < end) next = NextChar(text, cursor);
        break;
      case 'I':
        page.normal = false;
        next = start;
        while (next < end && (text[next] == ' ' || text[next] == '\t')) ++next;
        break;
      case 'A':
        page.normal = false;
        next = end;
        break;
      default:
        break;
    }
    page.cursor = static_cast<int>(next);
  }
  Component TagWorkspace(int target) {
    auto& page = tags_[target];
    InputOption option;
    option.multiline = true;
    option.wrap_rows = WrapPrompt;
    option.wrap_width = [] { return std::max(1, Terminal::Size().dimx - 3); };
    option.render_text = [&page](const std::string& fragment, int offset) {
      struct Span {
        std::size_t begin, end;
        double weight;
      };
      std::vector<Span> spans;
      static const std::regex token(R"(([+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+))?::)");
      std::optional<std::pair<std::size_t, double>> open;
      for (auto it = std::sregex_iterator(page.text.begin(), page.text.end(), token);
           it != std::sregex_iterator(); ++it) {
        const auto& match = *it;
        const auto begin = static_cast<std::size_t>(match.position());
        if (match[1].matched) {
          if (open) spans.push_back({open->first, begin, open->second});
          try {
            open = {{begin, std::stod(match[1].str())}};
          } catch (...) {
            open.reset();
          }
        } else if (open) {
          spans.push_back({open->first, begin + 2, open->second});
          open.reset();
        }
      }
      if (open) spans.push_back({open->first, page.text.size(), open->second});
      Elements pieces;
      for (std::size_t n = 0; n < fragment.size();) {
        const auto end = NextChar(fragment, n);
        auto element = text(fragment.substr(n, end - n));
        for (const auto& span : spans) {
          const auto position = static_cast<std::size_t>(offset) + n;
          if (position >= span.begin && position < span.end) {
            const auto strength = std::clamp(
                (span.weight < 1.0 ? (1.0 - span.weight) / 2.0 : span.weight - 1.0), 0.0, 1.0);
            const int pale = static_cast<int>(235 - 95 * strength);
            const int bright = static_cast<int>(235 + 20 * strength);
            element = element | color(span.weight < 1.0 ? Color::RGB(pale, pale, bright)
                                                        : Color::RGB(bright, pale, pale));
            break;
          }
        }
        pieces.push_back(element);
        n = end;
      }
      return hbox(std::move(pieces));
    };
    option.cursor_position = &page.cursor;
    option.on_change = [&page] { ++page.revision; };
    auto prompt = Input(&page.text, "Type tags here / 在此输入标签", option);
    auto editor = CatchEvent(prompt, [this, target, prompt](Event event) {
      auto& page = tags_[target];
      if (!prompt->Focused() && !event.is_mouse()) return false;
      if (event == Event::Escape) {
        InvalidateTags();
        const bool leaving_insert = !page.normal;
        page.normal = true;
        page.delete_pending = false;
        page.preferred_column = -1;
        if (leaving_insert && page.cursor > 0)
          page.cursor = static_cast<int>(
              std::max(LineStart(page.text, page.cursor), PrevChar(page.text, page.cursor)));
        return true;
      }
      const bool home = event == Event::Home || event.input() == "\x1bOH" ||
                        event.input() == "\x1b[1~" || event.input() == "\x1b[7~";
      const bool end = event == Event::End || event.input() == "\x1bOF" ||
                       event.input() == "\x1b[4~" || event.input() == "\x1b[8~";
      if (home || end) {
        InvalidateTags();
        page.delete_pending = false;
        page.preferred_column = -1;
        auto next = home ? LineStart(page.text, page.cursor) : LineEnd(page.text, page.cursor);
        if (end && page.normal && next > LineStart(page.text, page.cursor))
          next = PrevChar(page.text, next);
        page.cursor = static_cast<int>(next);
        return true;
      }
      if (page.normal && !event.is_mouse()) {
        InvalidateTags();
        if (event == Event::ArrowLeft || event == Event::ArrowRight || event == Event::ArrowUp ||
            event == Event::ArrowDown) {
          NormalKey(page, event == Event::ArrowLeft    ? 'h'
                          : event == Event::ArrowRight ? 'l'
                          : event == Event::ArrowDown  ? 'j'
                                                       : 'k');
        } else if (event.is_character() && event.character().size() == 1) {
          NormalKey(page, event.character().front());
        }
        return true;
      }
      if (!page.normal && event == Event::CtrlR) {
        QueueTags(target, true, true);
        return true;
      }
      if (!page.normal &&
          (event == Event::F2 || event == Event::Custom || event.input() == "\x1b[32;5u")) {
        QueueTags(target, false, true);
        return true;
      }
      if (page.menu && MenuRows() > 0 && TagRequestIsCurrent(page.menu->request)) {
        if (event == Event::Tab) {
          AcceptTag(target);
          return true;
        }
        const bool next = event == Event::CtrlN;
        const bool previous = event == Event::CtrlP;
        if (next || previous) {
          const auto count = page.menu->suggestions.size();
          page.selected = (page.selected + (next ? 1 : count - 1)) % count;
          return true;
        }
      }
      if (event == Event::Insert) return true;
      const auto revision = page.revision;
      const auto cursor = page.cursor;
      if (event == Event::ArrowUp || event == Event::ArrowDown) {
        MoveVertical(page, event == Event::ArrowDown);
      } else {
        page.preferred_column = -1;
        prompt->OnEvent(event);
      }
      if (!event.is_mouse() && page.revision != revision)
        QueueTags(target);
      else if (page.cursor != cursor)
        InvalidateTags();
      // This workspace has one focusable editor. Don't dispatch to Input twice.
      return true;
    });
    return Renderer(editor, [this, target, prompt] {
      const auto& page = tags_[target];
      Elements panel = {
          text(target == 0 ? "[1] POSITIVE TAGS / 正面 tag" : "[2] NEGATIVE TAGS / 负面 tag") |
              bold | color(Color::Cyan),
          prompt->Render() | flex};
      if (page.menu && MenuRows() > 0 && prompt->Focused() &&
          TagRequestIsCurrent(page.menu->request)) {
        const auto& menu = *page.menu;
        Elements candidates = {
            text(menu.request.related ? "Related / 相关标签" : "Completion / 补全") | bold |
            color(Color::Cyan)};
        const auto rows = std::min(static_cast<std::size_t>(MenuRows()), menu.suggestions.size());
        const auto first = std::min(page.selected, menu.suggestions.size() - rows);
        for (std::size_t i = first; i < first + rows; ++i) {
          const auto& candidate = menu.suggestions[i];
          std::string label = (i == page.selected ? "> " : "  ") + candidate.tag;
          if (!candidate.translation.empty()) label += " | " + candidate.translation;
          if (!candidate.matched_alias.empty()) label += " | alias: " + candidate.matched_alias;
          auto row = text(std::move(label));
          if (i == page.selected) row = row | inverted;
          candidates.push_back(std::move(row));
        }
        panel.push_back(vbox(std::move(candidates)) | bgcolor(Color::RGB(40, 43, 48)));
      }
      const auto position =
          std::min(page.text.size(), static_cast<std::size_t>(std::max(0, page.cursor)));
      const auto line = 1 + std::count(page.text.begin(), page.text.begin() + position, '\n');
      panel.push_back(text(page.normal ? "NORMAL | Ln " + std::to_string(line) +
                                             " | h/j/k/l move  dd delete line  i/a insert"
                           : page.notice.empty()
                               ? "INSERT | Ln " + std::to_string(line) +
                                     " | Tab accept  ^N/^P pick  F2 search  ^R related  Esc normal"
                               : page.notice) |
                      dim);
      return vbox(std::move(panel)) | border | flex;
    });
  }
  Component ParameterWorkspace() {
    auto width = Input(&width_, "width");
    auto height = Input(&height_, "height");
    auto steps = Input(&steps_, "steps");
    auto scale = Input(&scale_, "scale");
    auto seed = Input(&seed_, "-1=random");
    auto model = Input(&model_, "model");
    auto sampler = Input(&sampler_, "sampler");
    auto noise = Input(&noise_, "noise schedule");
    auto image_url = Input(&image_url_, "image_url");
    auto data_dir = Input(&data_dir_, "offline data directory");
    auto proxy = Input(&proxy_, "empty=direct");
    InputOption secret;
    secret.password = true;
    secret.multiline = false;
    auto token = Input(&token_, "API token", secret);
    auto format = Input(&request_format_, "multipart / json");
    auto output = Input(&output_dir_, "output directory");
    auto timeout = Input(&timeout_, "timeout seconds");
    auto save = Button("Save config / 保存配置", [this] { Save(); });
    auto generate = Button("Generate / 生成", [this] { Start(); });
    auto cancel = Button("Cancel / 取消", [this] { Cancel(); });
    auto quit = Button("Quit / 退出", [this] { Quit(); });
    auto fields = Container::Vertical({width, height, steps, scale, seed, model, sampler, noise,
                                       image_url, data_dir, proxy, token, format, output, timeout,
                                       save, generate, cancel, quit});
    return Renderer(fields, [=, this] {
      return vbox({text("[3] PARAMETERS / 参数") | bold | color(Color::Cyan),
                   Row("Width / 宽度", width),
                   Row("Height / 高度", height),
                   Row("Steps / 步数", steps),
                   Row("Scale / CFG", scale),
                   Row("Seed (-1=random)", seed),
                   Row("Model / 模型 (V5 Full / Curated)", model),
                   Row("Sampler / 采样器", sampler),
                   Row("Noise schedule / 噪声调度", noise),
                   separator(),
                   text("API settings / 生图接口设置") | bold,
                   Row("Image URL", image_url),
                   Row("Offline data directory / 离线数据库目录", data_dir),
                   Row("Proxy / 代理", proxy),
                   Row("Token / 密钥（明文保存，请勿分享 .Data）", token),
                   Row("Request format / 请求格式", format),
                   Row("Output directory / 输出目录", output),
                   Row("Timeout seconds / 超时秒数", timeout),
                   save->Render(),
                   generate->Render(),
                   cancel->Render(),
                   quit->Render()}) |
             vscroll_indicator | yframe | flex;
    });
  }
  static Elements WrapPath(const std::string& path, int columns) {
    Elements lines;
    std::string line;
    int used = 0;
    for (const auto& glyph : Utf8ToGlyphs(path)) {
      if (glyph.empty()) continue;
      const int width = string_width(glyph);
      if (used + width > columns && !line.empty()) {
        lines.push_back(text(std::move(line)));
        line.clear();
        used = 0;
      }
      line += glyph;
      used += width;
    }
    if (!line.empty()) lines.push_back(text(std::move(line)));
    return lines;
  }
  static std::pair<int, int> PreviewLayout(int terminal_rows) {
    // Workspace bar, shortcut hint, two separators and a single status line.
    const int workspace_rows = std::max(2, terminal_rows - 5);
    const int action_rows = std::max(1, (workspace_rows + 5) / 10);
    return {workspace_rows - action_rows, action_rows};
  }
  bool ShowImageSelector(int preview_rows) const { return paths_.size() > 1 && preview_rows >= 7; }
  Component PreviewWorkspace() {
    auto option = MenuOption::Horizontal();
    option.on_change = [this] { LoadPreview(); };
    auto images = Menu(&result_labels_, &result_selected_, option);
    auto button_style = ButtonOption::Ascii();
    button_style.transform = [](const EntryState& state) {
      return text(" " + state.label + " ") | bold |
             color(state.focused ? Color::Black : Color::GrayLight) |
             bgcolor(state.focused ? Color::Cyan : Color::RGB(40, 43, 48));
    };
    auto refresh = Button("Refresh", [this] { LoadPreview(); }, button_style);
    auto cancel = Button("Cancel", [this] { Cancel(); }, button_style);
    auto generate = Button("Generate", [this] { Start(); }, button_style);
    auto quit = Button("Quit", [this] { Quit(); }, button_style);
    auto seedvr = Button("SeedVR2", [this] { SendToSeedvr2(); }, button_style);
    auto controls = Container::Horizontal({refresh, cancel, generate, quit, seedvr});
    auto visible_images = Maybe(
        images, [this] { return ShowImageSelector(PreviewLayout(Terminal::Size().dimy).first); });
    auto fields = Container::Vertical({visible_images, controls});
    return Renderer(fields, [=, this] {
      const auto dim = Terminal::Size();
      const auto [preview_rows, action_rows] = PreviewLayout(dim.dimy);
      const int cols = std::max(1, dim.dimx - 2);
      const bool has_path =
          result_selected_ >= 0 && static_cast<std::size_t>(result_selected_) < paths_.size();
      const auto path = has_path ? paths_[result_selected_] : std::filesystem::path{};
      auto path_lines = WrapPath(path.string(), cols);
      const int inner_rows = std::max(1, preview_rows - 2);
      // Keep short terminals useful: reserve at least half the interior for the image.
      const int metadata_budget = (inner_rows - 1) / 2;
      const bool show_selector = ShowImageSelector(preview_rows);
      const int shown_lines =
          std::min(static_cast<int>(path_lines.size()), metadata_budget - (show_selector ? 1 : 0));
      const bool show_title = inner_rows >= 2;
      const int image_rows =
          std::max(1, inner_rows - (show_title ? 1 : 0) - shown_lines - (show_selector ? 1 : 0));
      const bool bitmap =
          has_path && preview_error_.empty() && native_.UseNative(path, cols, image_rows);
      Element image = bitmap           ? native_.Placeholder(cols, image_rows)
                      : paths_.empty() ? paragraph("No generated image / 暂无生成图像")
                      : !preview_error_.empty()
                          ? paragraph("Preview error / 预览失败: " + preview_error_)
                          : preview_.render(cols, image_rows);
      Elements contents;
      if (show_title) {
        contents.push_back(hbox({text("[0] IMAGE PREVIEW") | bold | color(Color::Cyan), filler(),
                                 text(path.filename().string()) | bold}));
      }
      contents.push_back(image | center | size(HEIGHT, EQUAL, image_rows) |
                         size(WIDTH, EQUAL, cols) | reflect(native_box_));
      if (show_selector)
        contents.push_back(visible_images->Render() | xframe | size(HEIGHT, EQUAL, 1));
      for (int i = 0; i < shown_lines; ++i) contents.push_back(std::move(path_lines[i]));
      if (static_cast<int>(path_lines.size()) > shown_lines && shown_lines > 0) {
        // Show the full path on wide terminals; a wrapped path may outgrow a short viewport.
        contents.back() = hbox({contents.back() | flex, text("…")});
      }
      auto action = [](const Component& button) { return button->Render() | center | flex; };
      return vbox(
          {vbox(std::move(contents)) | border | size(HEIGHT, EQUAL, preview_rows),
           hbox({action(refresh), action(cancel), action(generate), action(quit), action(seedvr)}) |
               vcenter | size(HEIGHT, EQUAL, action_rows)});
    });
  }
  void Build() {
    screen_.TrackMouse(false);
    screen_.SetFrameHooks([this] { native_.BeforeFrame(); },
                          [this] {
                            native_.AfterFrame(native_box_.x_min, native_box_.y_min,
                                               native_box_.x_max - native_box_.x_min + 1,
                                               native_box_.y_max - native_box_.y_min + 1);
                          });
    auto preview = PreviewWorkspace();
    auto positive = TagWorkspace(0);
    auto negative = TagWorkspace(1);
    auto parameters = ParameterWorkspace();
    auto sr = Seedvr2Workspace();
    auto tabs = Container::Tab({preview, positive, negative, parameters, sr}, &page_);
    auto renderer = Renderer(tabs, [this, tabs] {
      last_render_size_ = Terminal::Size();
      native_.BeginLayout(last_render_size_.dimx, last_render_size_.dimy);
      static const std::array<std::string, 5> labels = {"0 image", "1 positive", "2 negative",
                                                        "3 params", "4 seedvr2"};
      Elements workspaces;
      for (int n = 0; n < 5; ++n)
        workspaces.push_back(text(" " + labels[n] + " ") |
                             color(n == page_ ? Color::Black : Color::GrayLight) |
                             bgcolor(n == page_ ? Color::Cyan : Color::RGB(40, 43, 48)) | bold |
                             reflect(workspace_boxes_[n]));
      auto status = (busy_ ? "[BUSY] " : "[IDLE] ") + status_;
      auto status_line = page_ == 0 ? text(status) : paragraph(status);
      return vbox({hbox(std::move(workspaces)),
                   text("Alt+0..4 workspace | Alt+Shift+Enter / F12 generate | Ctrl-Q quit") | dim,
                   separator(), tabs->Render() | flex, separator(),
                   status_line | color(busy_ ? Color::Yellow : Color::Cyan)}) |
             bgcolor(Color::RGB(20, 22, 26));
    });
    root_ = CatchEvent(renderer, [this](Event event) {
      // FTXUI also uses NUL for resize notifications. Do not open a popup
      // while adapting to new dimensions, but preserve legacy Ctrl+Space.
      if (event == Event::Custom) {
        const auto size = Terminal::Size();
        if (size.dimx != last_render_size_.dimx || size.dimy != last_render_size_.dimy) return true;
      }
      if (event.is_mouse()) return true;
      const auto& input = event.input();
      if (native_.HandleReply(input)) return true;
      if (input.size() == 2 && input[0] == '\x1b' && input[1] >= '0' && input[1] <= '4') {
        SwitchPage(input[1] - '0');
        return true;
      }
      // CSI-u enhanced keys: Alt digit uses modifier 3 (Alt + base offset).
      for (int n = 0; n < 5; ++n)
        if (input == "\x1b[" + std::to_string(48 + n) + ";3u") {
          SwitchPage(n);
          return true;
        }
      if (input == "\x1b[13;4u" || input == "\x1b[27;4;13~" || event == Event::F12) {
        if (page_ == 4)
          StartSeedvr2();
        else
          Start();
        return true;
      }
      if (event == Event::CtrlQ) {
        Quit();
        return true;
      }
      if (event == worker_event) {
        Complete();
        CompleteTags();
        return true;
      }
      return false;
    });
  }
  Config config_;
  std::filesystem::path config_path_;
  std::string config_contents_;
  std::array<TagPage, 2> tags_;
  std::string width_ = "832", height_ = "1216", steps_ = "28", scale_ = "4.0", seed_ = "-1";
  std::string sampler_ = "k_euler_ancestral", noise_ = "karras";
  std::string image_url_, data_dir_, proxy_, token_, model_, output_dir_, request_format_, timeout_;
  std::string status_ = "注意：API Key 将明文保存于配置，请勿分享 .Data。生成可能消耗额度。";
  std::vector<std::filesystem::path> paths_;
  std::vector<std::string> result_labels_;
  int result_selected_ = 0, page_ = 1;
  std::array<Box, 5> workspace_boxes_;
  Dimensions last_render_size_{};
  PreviewImage preview_;
  std::string preview_error_;
  bool busy_ = false;
  std::atomic_bool cancel_{false};
  std::mutex result_mutex_;
  std::optional<Result> result_;
  ScreenInteractive screen_ = ScreenInteractive::Fullscreen();
  Component root_;
  std::thread worker_;
  std::mutex tag_mutex_;
  std::condition_variable tag_cv_;
  std::uint64_t tag_ticket_ = 0;
  bool tag_stopping_ = false;
  std::atomic_bool tag_cancel_{false};
  std::optional<TagRequest> pending_tag_;
  std::optional<TagResult> completed_tag_;
  std::thread tag_worker_;
  Box native_box_{};
  PreviewSession native_;
  Seedvr2 seedvr2_;
  PreviewImage sr_preview_;
  std::string sr_loaded_, sr_preview_error_;
  std::string sr_input_, sr_scale_, sr_backend_, sr_device_, sr_seed_;
  std::string sr_models_, sr_model_, sr_vae_;
  std::mutex stage_mutex_;
  std::string stage_;
};
}  // namespace
int run_ui(Config config, const std::filesystem::path& path) {
  return Application(std::move(config), path).Run();
}
}  // namespace nai
