#pragma once
#include <cstdint>
#include <filesystem>
#include <ftxui/dom/elements.hpp>
#include <vector>
namespace nai {
// Portable truecolor Unicode preview: no terminal-specific bitmap protocol.
// UI-thread owned. PNG is decoded once in load(); same-size renders are cached.
class PreviewImage {
 public:
  // Failure clears the preview; no stale image is shown for a newly selected path.
  void load(const std::filesystem::path& path);
  ftxui::Element render(int columns, int rows) const;
  bool empty() const noexcept { return rgba_.empty(); }
  int width() const noexcept { return width_; }
  int height() const noexcept { return height_; }

 private:
  int width_ = 0, height_ = 0;
  int sample_width_ = 0, sample_height_ = 0;
  std::vector<std::uint8_t> rgba_;
  mutable int cached_columns_ = -1, cached_rows_ = -1;
  mutable ftxui::Element cached_;
};
}  // namespace nai
