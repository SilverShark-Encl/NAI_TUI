#pragma once
#include <algorithm>
#include <cstdint>
#include <ftxui/screen/string.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
namespace nai {
// Byte spans of visual rows. Never insert or discard source characters.
inline std::vector<std::pair<std::size_t, std::size_t>> WrapPrompt(std::string_view text,
                                                                   int columns) {
  auto next_char = [&](std::size_t at) {
    ++at;
    while (at < text.size() && (static_cast<unsigned char>(text[at]) & 0xc0) == 0x80) ++at;
    return at;
  };
  auto cjk = [&](std::size_t at) {
    const auto first = static_cast<unsigned char>(text[at]);
    std::uint32_t cp = first;
    if (first >= 0xc0) {
      cp = first & (first < 0xe0 ? 31 : first < 0xf0 ? 15 : 7);
      for (auto i = at + 1; i < next_char(at); ++i)
        cp = (cp << 6) | (static_cast<unsigned char>(text[i]) & 63);
    }
    return (cp >= 0x2e80 && cp <= 0xa4cf) || (cp >= 0xac00 && cp <= 0xd7af) ||
           (cp >= 0xf900 && cp <= 0xfaff) || (cp >= 0x20000 && cp <= 0x323af);
  };
  auto delimiter = [&](std::size_t at) {
    return text[at] == ' ' || text[at] == '\t' || text[at] == ',' || text[at] == '\n' ||
           text.substr(at, 3) == "，";
  };
  columns = std::max(1, columns);
  std::vector<std::pair<std::size_t, std::size_t>> rows;
  std::size_t begin = 0, at = 0;
  int used = 0;
  while (at < text.size()) {
    if (text[at] == '\n') {
      rows.emplace_back(begin, at);
      begin = ++at;
      used = 0;
      continue;
    }
    auto end = next_char(at);
    if (!delimiter(at) && !cjk(at)) {
      while (end < text.size() && !delimiter(end) && !cjk(end)) end = next_char(end);
      // Keep the tag separator with the preceding word when possible.
      if (end < text.size() && text[end] == ',')
        ++end;
      else if (text.substr(end, 3) == "，")
        end += 3;
    }
    const int width = ftxui::string_width(std::string(text.substr(at, end - at)));
    if (used + width > columns && at > begin) {
      rows.emplace_back(begin, at);
      begin = at;
      used = 0;
    }
    used += width;
    at = end;
  }
  rows.emplace_back(begin, text.size());
  return rows;
}
}  // namespace nai
