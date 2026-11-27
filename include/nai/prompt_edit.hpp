#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace nai {
struct TagSpan {
  std::size_t begin = 0;
  std::size_t end = 0;
  std::string query;  // Only the tag body before the caret, with surrounding spaces removed.
};

// Cursors and indices are UTF-8 byte offsets, matching FTXUI InputOption::cursor_position.
TagSpan PromptTagAt(std::string_view text, std::size_t cursor);
// Acceptance adds a comma when missing and returns the new UTF-8 caret offset.
std::size_t ApplyPromptTag(std::string& text, TagSpan range, std::string_view tag);
std::size_t AppendRelatedPromptTag(std::string& text, std::size_t cursor, std::string_view tag);
}  // namespace nai
