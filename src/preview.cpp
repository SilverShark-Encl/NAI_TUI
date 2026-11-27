#include "nai/preview.hpp"

#include <png.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
namespace nai {
namespace {
constexpr std::uintmax_t max_bytes = 256ULL * 1024 * 1024;
constexpr unsigned max_dimension = 32768;
constexpr std::uint64_t max_pixels = 64ULL * 1024 * 1024;
constexpr unsigned thumbnail_edge = 2048;
struct Png {
  FILE* file = nullptr;
  png_structp decoder = nullptr;
  png_infop info = nullptr;
  std::vector<std::uint8_t> row, pixels;
  std::vector<unsigned> sample_x, sample_y;
  char error[160]{};
  ~Png() {
    if (decoder) png_destroy_read_struct(&decoder, info ? &info : nullptr, nullptr);
    if (file) std::fclose(file);
  }
};
void decode_error(png_structp decoder, png_const_charp message) {
  auto* state = static_cast<Png*>(png_get_error_ptr(decoder));
  std::strncpy(state->error, message, sizeof(state->error) - 1);
  png_longjmp(decoder, 1);
}
}  // namespace
void PreviewImage::load(const std::filesystem::path& path) {
  std::vector<std::uint8_t>().swap(rgba_);
  width_ = height_ = sample_width_ = sample_height_ = 0;
  cached_.reset();
  cached_columns_ = cached_rows_ = -1;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec))
    throw std::runtime_error("Preview: PNG file is missing or not regular");
  const auto bytes = std::filesystem::file_size(path, ec);
  if (ec || bytes > max_bytes) throw std::runtime_error("Preview: compressed PNG exceeds 256 MiB");
  // State lives on the heap so libpng longjmp cannot invalidate modified C++ locals.
  const auto state = std::make_unique<Png>();
  state->file = std::fopen(path.c_str(), "rb");
  if (!state->file) throw std::runtime_error("Preview: cannot open PNG");
  state->decoder = png_create_read_struct(PNG_LIBPNG_VER_STRING, state.get(), decode_error,
                                          [](png_structp, png_const_charp) {});
  if (!state->decoder) throw std::runtime_error("Preview: cannot allocate PNG decoder");
  state->info = png_create_info_struct(state->decoder);
  if (!state->info) throw std::runtime_error("Preview: cannot allocate PNG header");
  if (setjmp(png_jmpbuf(state->decoder)))
    throw std::runtime_error(std::string("Preview: corrupt or unsupported PNG: ") + state->error);
  png_set_user_limits(state->decoder, max_dimension, max_dimension);
  png_set_chunk_malloc_max(state->decoder, 8 * 1024 * 1024);
  png_init_io(state->decoder, state->file);
  png_read_info(state->decoder, state->info);
  const auto w = png_get_image_width(state->decoder, state->info);
  const auto h = png_get_image_height(state->decoder, state->info);
  if (!w || !h || static_cast<std::uint64_t>(w) * h > max_pixels)
    throw std::runtime_error("Preview: image exceeds 64 megapixels");
  const int color = png_get_color_type(state->decoder, state->info);
  const int depth = png_get_bit_depth(state->decoder, state->info);
  const bool transparent = png_get_valid(state->decoder, state->info, PNG_INFO_tRNS);
  if (depth == 16) png_set_strip_16(state->decoder);
  if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(state->decoder);
  if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(state->decoder);
  if (transparent) png_set_tRNS_to_alpha(state->decoder);
  if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA)
    png_set_gray_to_rgb(state->decoder);
  if (!(color & PNG_COLOR_MASK_ALPHA) && !transparent)
    png_set_add_alpha(state->decoder, 255, PNG_FILLER_AFTER);
  const int passes = png_set_interlace_handling(state->decoder);
  png_read_update_info(state->decoder, state->info);
  const auto stride = png_get_rowbytes(state->decoder, state->info);
  if (stride != static_cast<std::size_t>(w) * 4)
    throw std::runtime_error("Preview: unsupported pixel layout");
  const double ratio = std::min(1.0, static_cast<double>(thumbnail_edge) / std::max(w, h));
  const unsigned sw = std::max(1U, static_cast<unsigned>(w * ratio));
  const unsigned sh = std::max(1U, static_cast<unsigned>(h * ratio));
  state->pixels.resize(static_cast<std::size_t>(sw) * sh * 4);
  state->row.resize(stride);
  for (unsigned x = 0; x < sw; ++x)
    state->sample_x.push_back(static_cast<unsigned>((2ULL * x + 1) * w / (2ULL * sw)));
  for (unsigned y = 0; y < sh; ++y)
    state->sample_y.push_back(static_cast<unsigned>((2ULL * y + 1) * h / (2ULL * sh)));
  constexpr unsigned start_x[] = {0, 4, 0, 2, 0, 1, 0};
  constexpr unsigned start_y[] = {0, 0, 4, 0, 2, 0, 1};
  constexpr unsigned step_x[] = {8, 8, 4, 4, 2, 2, 1};
  constexpr unsigned step_y[] = {8, 8, 8, 4, 4, 2, 2};
  for (int pass = 0; pass < passes; ++pass) {
    unsigned output_y = 0;
    for (unsigned y = 0; y < h; ++y) {
      png_read_row(state->decoder, state->row.data(), nullptr);
      if (output_y >= sh || state->sample_y[output_y] != y) continue;
      if (passes == 1 || (y >= start_y[pass] && (y - start_y[pass]) % step_y[pass] == 0)) {
        for (unsigned x = 0; x < sw; ++x) {
          const auto source_x = state->sample_x[x];
          if (passes > 1 &&
              (source_x < start_x[pass] || (source_x - start_x[pass]) % step_x[pass] != 0))
            continue;
          std::memcpy(state->pixels.data() + (static_cast<std::size_t>(output_y) * sw + x) * 4,
                      state->row.data() + static_cast<std::size_t>(source_x) * 4, 4);
        }
      }
      ++output_y;
    }
  }
  png_read_end(state->decoder, nullptr);
  rgba_ = std::move(state->pixels);
  width_ = static_cast<int>(w);
  height_ = static_cast<int>(h);
  sample_width_ = static_cast<int>(sw);
  sample_height_ = static_cast<int>(sh);
}
ftxui::Element PreviewImage::render(int columns, int rows) const {
  using namespace ftxui;
  if (columns <= 0 || rows <= 0) return text("");
  if (empty()) return text("No generated image / 尚无生成图像");
  // Bound DOM size even if a buggy terminal reports unreasonable dimensions.
  columns = std::min(columns, 512);
  rows = std::min(rows, 256);
  if (cached_ && columns == cached_columns_ && rows == cached_rows_) return cached_;
  // One terminal cell is approximately twice as tall as wide. Each half-block is square.
  const double scale =
      std::min(static_cast<double>(columns) / width_, static_cast<double>(rows) * 2 / height_);
  const int out_width = std::clamp(static_cast<int>(std::floor(width_ * scale)), 1, columns);
  const int out_height = std::clamp(static_cast<int>(std::floor(height_ * scale)), 1, rows * 2);
  auto pixel = [&](int x, int y) {
    const double sx = std::clamp((x + 0.5) * sample_width_ / out_width - 0.5, 0.0,
                                 static_cast<double>(sample_width_ - 1));
    const double sy = std::clamp((y + 0.5) * sample_height_ / out_height - 0.5, 0.0,
                                 static_cast<double>(sample_height_ - 1));
    const int ix = static_cast<int>(sx), iy = static_cast<int>(sy);
    const double dx = sx - ix, dy = sy - iy;
    const int background = ((x / 4 + y / 4) % 2) ? 38 : 24;
    double channels[3] = {};
    // Bilinear samples are alpha-composited before interpolation to avoid transparent halos.
    for (int oy = 0; oy < 2; ++oy)
      for (int ox = 0; ox < 2; ++ox) {
        const auto sample =
            (static_cast<std::size_t>(std::min(sample_height_ - 1, iy + oy)) * sample_width_ +
             std::min(sample_width_ - 1, ix + ox)) *
            4;
        const double weight = (ox ? dx : 1 - dx) * (oy ? dy : 1 - dy);
        const double alpha = rgba_[sample + 3] / 255.0;
        for (int channel = 0; channel < 3; ++channel)
          channels[channel] +=
              weight * (rgba_[sample + channel] * alpha + background * (1 - alpha));
      }
    return Color::RGB(static_cast<int>(std::lround(channels[0])),
                      static_cast<int>(std::lround(channels[1])),
                      static_cast<int>(std::lround(channels[2])));
  };
  Elements lines;
  for (int y = 0; y < out_height; y += 2) {
    Elements cells;
    cells.reserve(out_width);
    for (int x = 0; x < out_width; ++x) {
      auto top = pixel(x, y);
      auto bottom = y + 1 < out_height ? pixel(x, y + 1) : Color::RGB(24, 24, 24);
      cells.push_back(text("▀") | color(top) | bgcolor(bottom));
    }
    lines.push_back(hbox(std::move(cells)));
  }
  cached_ = vbox(std::move(lines));
  cached_columns_ = columns;
  cached_rows_ = rows;
  return cached_;
}
}  // namespace nai
