#pragma once

#include <condition_variable>
#include <filesystem>
#include <ftxui/dom/elements.hpp>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>

#include "nai/native_preview.hpp"
#include "nai/w3m_preview.hpp"

namespace nai {
// All terminal output and layout decisions run on the FTXUI thread. Only encoding runs off-thread.
class PreviewSession {
 public:
  PreviewSession(NativePreference preference, std::function<void()> redraw);
  ~PreviewSession();
  void Stop();
  void Invalidate();
  void BeginLayout(int terminal_columns, int terminal_rows);
  bool UseNative(const std::filesystem::path& path, int columns, int rows);
  bool HandleReply(std::string_view input);
  void BeforeFrame();
  ftxui::Element Placeholder(int columns, int rows);
  void AfterFrame(int column, int row, int width, int height);

 private:
  W3mPreview w3m_;
  bool w3m_frame_ = false;
  struct Request {
    std::filesystem::path path;
    NativeMode mode;
    int columns, rows, pixel_width, pixel_height;
    bool operator==(const Request&) const = default;
  };
  void Worker();
  void ClearDrawn();
  bool PrepareBox(const ftxui::Box& box);
  bool layout_ready_ = false, layout_changed_ = false, invalidated_ = false;
  bool preserve_frame_ = false;
  int layout_columns_ = 0, layout_rows_ = 0;
  ftxui::Box drawn_box_{};
  std::shared_ptr<const Encoding> drawn_frame_;
  void UpdateTerminalPixels(int width, int height);
  const NativePreference preference_;
  const NativeMode initial_mode_;
  const bool sixel_candidate_;
  const bool auto_probe_sixel_;
  std::function<void()> redraw_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::thread worker_;
  bool stopping_ = false;
  unsigned long revision_ = 0;
  std::optional<Request> wanted_;
  bool queued_ = false;
  std::shared_ptr<const Encoding> encoded_;
  std::shared_ptr<const Encoding> frame_;
  NativeMode frame_mode_ = NativeMode::Blocks;
  std::string drawn_clear_;
  bool drawn_sixel_ = false;
  bool da_requested_ = false, da_sixel_ = false, geometry_requested_ = false;
  int terminal_columns_ = 0, terminal_rows_ = 0, pixel_width_ = 0, pixel_height_ = 0;
};
}  // namespace nai
