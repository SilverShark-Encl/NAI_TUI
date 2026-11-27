#include "nai/preview_session.hpp"

#include <sys/ioctl.h>
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <cstdlib>
#include <ftxui/dom/node.hpp>
#include <iostream>
#include <utility>
#include <vector>

namespace nai {
namespace {
class BitmapArea : public ftxui::Node {
 public:
  BitmapArea(int columns, int rows, std::function<bool(const ftxui::Box&)> prepare)
      : columns_(columns), rows_(rows), prepare_(std::move(prepare)) {}
  void ComputeRequirement() override {
    requirement_.min_x = columns_;
    requirement_.min_y = rows_;
  }
  void Render(ftxui::Screen& screen) override {
    if (!prepare_(box_)) return;
    // Advance over retained bitmap cells without printing spaces over the image.
    // This fixed cursor command is owned by the renderer, never image/user data.
    for (int y = box_.y_min; y <= box_.y_max; ++y)
      for (int x = box_.x_min; x <= box_.x_max; ++x)
        if (screen.stencil.Contain(x, y)) screen.PixelAt(x, y).character = "\033[001C";
  }

 private:
  int columns_, rows_;
  std::function<bool(const ftxui::Box&)> prepare_;
};
bool env_set(const char* key) {
  const auto* value = std::getenv(key);
  return value && *value;
}
bool multiplexer() {
  if (env_set("TMUX") || env_set("STY")) return true;
  auto term = std::getenv("TERM");
  return term && (std::string_view(term).starts_with("screen") ||
                  std::string_view(term).starts_with("tmux"));
}
std::vector<int> parameters(std::string_view text) {
  std::vector<int> result;
  if (text.size() > 96) return result;
  while (!text.empty()) {
    const auto end = text.find(';');
    auto word = text.substr(0, end);
    if (word.empty()) return {};
    int n = 0;
    auto [at, error] = std::from_chars(word.data(), word.data() + word.size(), n);
    if (error != std::errc{} || at != word.data() + word.size() || n < 0) return {};
    result.push_back(n);
    if (end == std::string_view::npos) break;
    text.remove_prefix(end + 1);
  }
  return result;
}
}  // namespace

PreviewSession::PreviewSession(NativePreference preference, std::function<void()> redraw)
    : preference_(preference),
      initial_mode_(isatty(STDOUT_FILENO) ? ResolveNativeMode(preference) : NativeMode::Blocks),
      sixel_candidate_(isatty(STDOUT_FILENO) && (preference == NativePreference::Sixel ||
                                                 (preference == NativePreference::Auto &&
                                                  initial_mode_ == NativeMode::Blocks &&
                                                  env_set("WT_SESSION") && !multiplexer()))),
      auto_probe_sixel_(sixel_candidate_ && preference == NativePreference::Auto),
      redraw_(std::move(redraw)) {}
PreviewSession::~PreviewSession() { Stop(); }
void PreviewSession::Stop() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    queued_ = false;
  }
  cv_.notify_one();
  if (worker_.joinable()) worker_.join();
}
void PreviewSession::Invalidate() {
  invalidated_ = true;
  std::lock_guard lock(mutex_);
  ++revision_;
  wanted_.reset();
  encoded_.reset();
  queued_ = false;
  cv_.notify_one();
}
void PreviewSession::UpdateTerminalPixels(int width, int height) {
  if (width >= 4 && width <= 96 && height >= 6 && height <= 192) {
    pixel_width_ = width;
    pixel_height_ = height;
  }
}
void PreviewSession::BeginLayout(int terminal_columns, int terminal_rows) {
  layout_ready_ = true;
  layout_changed_ = terminal_columns != layout_columns_ || terminal_rows != layout_rows_;
  layout_columns_ = terminal_columns;
  layout_rows_ = terminal_rows;
  w3m_frame_ = false;
  frame_.reset();
  frame_mode_ = NativeMode::Blocks;
  if (!sixel_candidate_) return;
  if (terminal_columns_ != terminal_columns || terminal_rows_ != terminal_rows) {
    terminal_columns_ = terminal_columns;
    terminal_rows_ = terminal_rows;
    pixel_width_ = pixel_height_ = 0;
    geometry_requested_ = false;
  }
  struct winsize window{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &window) == 0 && window.ws_col && window.ws_row)
    UpdateTerminalPixels(window.ws_xpixel / window.ws_col, window.ws_ypixel / window.ws_row);
}

bool PreviewSession::HandleReply(std::string_view input) {
  if (!sixel_candidate_) return false;
  if (auto_probe_sixel_ && da_requested_ && input.starts_with("\033[?") && input.ends_with('c')) {
    auto list = parameters(input.substr(3, input.size() - 4));
    da_sixel_ = false;
    for (std::size_t i = 1; i < list.size(); ++i) da_sixel_ |= list[i] == 4;
    return true;
  }
  if (geometry_requested_ && (input.starts_with("\033[6;") || input.starts_with("\033[4;")) &&
      input.ends_with('t')) {
    auto list = parameters(input.substr(2, input.size() - 3));
    if (list.size() == 3) {
      if (list[0] == 6) UpdateTerminalPixels(list[2], list[1]);
      if (list[0] == 4 && !pixel_width_ && terminal_columns_ > 0 && terminal_rows_ > 0)
        UpdateTerminalPixels(list[2] / terminal_columns_, list[1] / terminal_rows_);
    }
    return true;
  }
  return false;
}

bool PreviewSession::UseNative(const std::filesystem::path& path, int columns, int rows) {
  if ((preference_ == NativePreference::W3m ||
       (preference_ == NativePreference::Auto && initial_mode_ == NativeMode::Blocks)) &&
      w3m_.Prepare(path, columns, rows)) {
    w3m_frame_ = true;
    return true;
  }
  auto mode = initial_mode_;
  if (sixel_candidate_ && (preference_ == NativePreference::Sixel || da_sixel_))
    mode = NativeMode::Sixel;
  if (mode == NativeMode::Blocks || columns < 3 || rows < 2 ||
      (mode == NativeMode::Sixel && (!sixel_candidate_ || !pixel_width_ || !pixel_height_)))
    return false;
  // Leave one row below a Sixel raster for emulators that advance the cursor after drawing.
  Request request{path,         mode,         columns, rows - (mode == NativeMode::Sixel),
                  pixel_width_, pixel_height_};
  std::lock_guard lock(mutex_);
  if (!wanted_ || *wanted_ != request) {
    wanted_ = std::move(request);
    ++revision_;
    encoded_.reset();
    queued_ = true;
    if (!worker_.joinable()) worker_ = std::thread([this] { Worker(); });
    cv_.notify_one();
  }
  frame_ = encoded_;
  frame_mode_ = mode;
  return static_cast<bool>(frame_);
}
void PreviewSession::Worker() {
  std::unique_lock lock(mutex_);
  for (;;) {
    cv_.wait(lock, [this] { return stopping_ || queued_; });
    if (stopping_) return;
    const auto version = revision_;
    if (cv_.wait_for(lock, std::chrono::milliseconds(45),
                     [this, version] { return stopping_ || revision_ != version; }))
      continue;
    auto request = *wanted_;
    queued_ = false;
    lock.unlock();
    std::shared_ptr<const Encoding> result;
    try {
      auto encoding = EncodeNativePng(request.path, request.mode, request.columns, request.rows,
                                      request.pixel_width, request.pixel_height);
      if (encoding) result = std::make_shared<const Encoding>(std::move(*encoding));
    } catch (...) { /* Bitmap backend is optional; keep the character-cell preview. */
    }
    lock.lock();
    if (stopping_) return;
    if (version != revision_ || !result) continue;
    encoded_ = std::move(result);
    lock.unlock();
    redraw_();
    lock.lock();
  }
}
void PreviewSession::ClearDrawn() {
  w3m_.Clear();
  if (!drawn_clear_.empty()) std::cout << drawn_clear_;
  if (drawn_sixel_) std::cout << "\033[2J";
  drawn_clear_.clear();
  drawn_sixel_ = false;
  drawn_frame_.reset();
}
void PreviewSession::BeforeFrame() {
  preserve_frame_ = false;
  // Hooks invoked without a new layout are teardown/suspend, not repaint.
  if (!layout_ready_ || layout_changed_ || invalidated_ || (!frame_ && !w3m_frame_)) ClearDrawn();
  layout_ready_ = false;
  invalidated_ = false;
}
ftxui::Element PreviewSession::Placeholder(int columns, int rows) {
  return std::make_shared<BitmapArea>(columns, rows,
                                      [this](const ftxui::Box& box) { return PrepareBox(box); });
}
bool PreviewSession::PrepareBox(const ftxui::Box& box) {
  const bool same_box = box.x_min == drawn_box_.x_min && box.x_max == drawn_box_.x_max &&
                        box.y_min == drawn_box_.y_min && box.y_max == drawn_box_.y_max;
  preserve_frame_ =
      same_box && (w3m_frame_ ? w3m_.Matches(box.x_min, box.y_min, box.x_max - box.x_min + 1,
                                             box.y_max - box.y_min + 1)
                              : frame_ && frame_ == drawn_frame_);
  if (!preserve_frame_) ClearDrawn();
  drawn_box_ = box;
  return preserve_frame_;
}
void PreviewSession::AfterFrame(int column, int row, int width, int height) {
  if (preserve_frame_) return;
  if (w3m_frame_) {
    if (!w3m_.Draw(column, row, width, height)) redraw_();
    return;
  }
  if (sixel_candidate_) {
    if (auto_probe_sixel_ && !da_requested_) {
      std::cout << "\033[c";
      da_requested_ = true;
    }
    if (!geometry_requested_ && !pixel_width_) {
      std::cout << "\033[16t\033[14t";
      geometry_requested_ = true;
    }
  }
  if (!frame_ || column < 0 || row < 0 || frame_->columns < 1 || frame_->rows < 1 ||
      width < frame_->columns || height < frame_->rows)
    return;
  column += (width - frame_->columns) / 2;
  row += (height - frame_->rows) / 2;
  std::cout << "\0337\033[" << row + 1 << ';' << column + 1 << 'H' << frame_->bytes << "\0338";
  drawn_frame_ = frame_;
  drawn_clear_ = frame_->clear;
  drawn_sixel_ = frame_mode_ == NativeMode::Sixel;
}
}  // namespace nai
