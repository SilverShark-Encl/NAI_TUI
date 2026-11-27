#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace nai {

enum class NativeMode { Blocks, Kitty, Sixel };
enum class NativePreference { Auto, Blocks, Kitty, Sixel, W3m };

struct Encoding {
  std::string bytes;  // A single image; contains no cursor movement or arbitrary terminal commands.
  std::string clear;  // App-owned Kitty image deletion; empty for Sixel (repaint the rectangle).
  int columns = 0, rows = 0;  // Validated image footprint in terminal cells.
};

// Throws std::invalid_argument for unrecognized configuration values.
NativePreference ParseNativeMode(std::string_view value);
NativeMode ResolveNativeMode(NativePreference preference);
// Returns nullopt on missing Chafa, invalid data, subprocess failure or unsupported output.
std::optional<Encoding> EncodeNativePng(const std::filesystem::path& path, NativeMode mode,
                                        int cols, int rows, int cell_width_px = 0,
                                        int cell_height_px = 0);

namespace native_preview_detail {
// Internal boundaries shared by tests; do not send raw child output to a terminal.
std::optional<std::string> RunEncoderCommand(const std::filesystem::path& executable,
                                             std::span<const std::string> arguments, int image_fd,
                                             std::chrono::milliseconds timeout,
                                             std::size_t max_output);
std::optional<Encoding> ValidateEncoding(std::string_view output, NativeMode mode, int cols,
                                         int rows, int cell_width_px = 5, int cell_height_px = 10);
}  // namespace native_preview_detail
}  // namespace nai
