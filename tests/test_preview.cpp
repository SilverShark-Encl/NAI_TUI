#include <png.h>
#include <unistd.h>

#include <fstream>
#include <ftxui/screen/screen.hpp>
#include <iostream>
#include <stdexcept>

#include "nai/preview.hpp"
#include "nai/prompt_wrap.hpp"
namespace {
void require(bool value, const char* why) {
  if (!value) throw std::runtime_error(why);
}
template <class F>
void rejects(F fn) {
  try {
    fn();
  } catch (const std::exception&) {
    return;
  }
  throw std::runtime_error("Expected preview rejection");
}
void write_png(const std::filesystem::path& path, int w, int h,
               const std::vector<unsigned char>& pixels) {
  png_image p{};
  p.version = PNG_IMAGE_VERSION;
  p.width = w;
  p.height = h;
  p.format = PNG_FORMAT_RGBA;
  if (!png_image_write_to_file(&p, path.c_str(), 0, pixels.data(), 0, nullptr))
    throw std::runtime_error("PNG fixture write failed");
  png_image_free(&p);
}
void write_interlaced(const std::filesystem::path& path) {
  auto* file = std::fopen(path.c_str(), "wb");
  auto* png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  auto* info = png_create_info_struct(png);
  png_init_io(png, file);
  png_set_IHDR(png, info, 8, 8, 8, PNG_COLOR_TYPE_RGBA, PNG_INTERLACE_ADAM7,
               PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
  png_write_info(png, info);
  unsigned char pixels[8][32];
  png_bytep rows[8];
  for (int y = 0; y < 8; ++y) {
    rows[y] = pixels[y];
    for (int x = 0; x < 8; ++x) {
      pixels[y][x * 4] = x * 30;
      pixels[y][x * 4 + 1] = y * 30;
      pixels[y][x * 4 + 2] = 90;
      pixels[y][x * 4 + 3] = 255;
    }
  }
  png_write_image(png, rows);
  png_write_end(png, info);
  png_destroy_write_struct(&png, &info);
  std::fclose(file);
}
}  // namespace
int main() {
  auto dir = std::filesystem::temp_directory_path() / ("nai-preview-" + std::to_string(getpid()));
  try {
    const std::string wrapped = "blue_hair, green_eyes, indoors";
    const auto rows = nai::WrapPrompt(wrapped, 18);
    require(rows.size() == 3, "wrap at word boundaries");
    std::string rebuilt;
    for (const auto& [begin, end] : rows) rebuilt += wrapped.substr(begin, end - begin);
    require(rebuilt == wrapped, "soft wrapping preserves all source bytes");
    for (const auto& word : {"blue_hair", "green_eyes", "indoors"}) {
      bool whole = false;
      for (const auto& [begin, end] : rows)
        whole |= wrapped.substr(begin, end - begin).find(word) != std::string::npos;
      require(whole, "English tag must not be split");
    }
    require(nai::WrapPrompt("uninterrupted_word", 4).size() == 1, "overlong words stay whole");
    require(nai::WrapPrompt("中文测试", 4).size() == 2, "CJK display widths");
    const auto multiline = nai::WrapPrompt("a\n\nb\n", 4);
    require(multiline.size() == 4 && multiline[1].first == multiline[1].second &&
                multiline.back().first == 5,
            "explicit empty and trailing lines");
    std::filesystem::create_directories(dir);
    nai::PreviewImage p;
    require(p.empty(), "initial empty");
    require(p.render(0, 0) != nullptr, "zero viewport");
    auto path = dir / "图像 test.png";
    write_png(path, 2, 2, {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 0});
    p.load(path);
    require(p.width() == 2 && p.height() == 2 && !p.empty(), "loaded size");
    auto element = p.render(2, 1);
    require(p.render(2, 1) == element, "render cache");
    auto screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(2), ftxui::Dimension::Fixed(1));
    ftxui::Render(screen, element);
    require(screen.ToString().find("▀") != std::string::npos, "half blocks rendered");
    require(screen.PixelAt(0, 0).foreground_color == ftxui::Color::RGB(255, 0, 0),
            "upper pixel red");
    require(screen.PixelAt(0, 0).background_color == ftxui::Color::RGB(0, 0, 255),
            "lower pixel blue");
    require(screen.PixelAt(1, 0).foreground_color == ftxui::Color::RGB(0, 255, 0),
            "upper pixel green");
    require(screen.PixelAt(1, 0).background_color == ftxui::Color::RGB(24, 24, 24),
            "transparent pixel background");
    auto shape = p.render(80, 24);
    shape->ComputeRequirement();
    require(shape->requirement().min_x == 48 && shape->requirement().min_y == 24,
            "square image preserves cell aspect");
    auto bounded = p.render(100000, 100000);
    bounded->ComputeRequirement();
    require(bounded->requirement().min_x <= 512 && bounded->requirement().min_y <= 256,
            "bounded DOM");
    for (auto [w, h] : {std::pair{1, 1}, std::pair{40, 15}, std::pair{80, 24}, std::pair{0, 2},
                        std::pair{2, 0}}) {
      auto e = p.render(w, h);
      require(e != nullptr, "viewport element");
    }
    auto invalid = dir / "invalid.png";
    {
      std::ofstream f(invalid);
      f << "not a png";
    }
    rejects([&] { p.load(invalid); });
    require(p.width() == 0 && p.height() == 0 && p.empty(), "failed load clears stale image");
    rejects([&] { p.load(dir / "missing.png"); });
    auto maximum = dir / "maximum.png";
    write_png(maximum, 4096, 1, std::vector<unsigned char>(4096 * 4, 255));
    p.load(maximum);
    require(p.width() == 4096 && p.height() == 1, "inclusive dimension limit");
    auto wide = dir / "wide.png";
    write_png(wide, 4097, 1, std::vector<unsigned char>(4097 * 4, 255));
    p.load(wide);
    require(p.width() == 4097 && p.height() == 1, "images wider than 4096 supported");
    auto tall = dir / "tall.png";
    write_png(tall, 1, 8192, std::vector<unsigned char>(8192 * 4, 255));
    p.load(tall);
    require(p.width() == 1 && p.height() == 8192,
            "original dimensions retained after thumbnailing");
    require(p.render(80, 24) != nullptr, "large image renders from bounded thumbnail");
    auto large = dir / "large.png";
    write_png(large, 4097, 4097, std::vector<unsigned char>(4097ULL * 4097 * 4, 255));
    p.load(large);
    require(p.width() == 4097 && p.height() == 4097, "decoded images above 64 MiB supported");
    auto big_screen = ftxui::Screen::Create(ftxui::Dimension::Fixed(4), ftxui::Dimension::Fixed(2));
    ftxui::Render(big_screen, p.render(4, 2));
    require(big_screen.PixelAt(0, 0).foreground_color == ftxui::Color::RGB(255, 255, 255),
            "large image thumbnail colors");
    auto oversized = dir / "oversized.png";
    write_png(oversized, 32769, 1, std::vector<unsigned char>(32769 * 4, 255));
    rejects([&] { p.load(oversized); });
    auto interlaced = dir / "interlaced.png";
    write_interlaced(interlaced);
    p.load(interlaced);
    auto interlaced_screen =
        ftxui::Screen::Create(ftxui::Dimension::Fixed(8), ftxui::Dimension::Fixed(4));
    ftxui::Render(interlaced_screen, p.render(8, 4));
    for (int y = 0; y < 4; ++y)
      for (int x = 0; x < 8; ++x)
        require(interlaced_screen.PixelAt(x, y).foreground_color ==
                    ftxui::Color::RGB(x * 30, y * 60, 90),
                "Adam7 passes preserve sampled pixels");
    auto truncated = dir / "truncated.png";
    {
      std::ifstream in(path, std::ios::binary);
      std::string bytes(30, '\0');
      in.read(bytes.data(), bytes.size());
      std::ofstream out(truncated, std::ios::binary);
      out.write(bytes.data(), bytes.size());
    }
    rejects([&] { p.load(truncated); });
    std::filesystem::remove_all(dir);
    std::cout << "Preview tests: PNG, Unicode path, alpha, cache, tiny viewports, "
                 "corrupt/oversize: PASS\n";
    return 0;
  } catch (const std::exception& e) {
    std::filesystem::remove_all(dir);
    std::cerr << e.what() << '\n';
    return 1;
  }
}
