#include "nai/prompt_edit.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace nai {
namespace {
constexpr std::string_view wide_comma = "，";
bool continuation(char c) { return (static_cast<unsigned char>(c) & 0xc0) == 0x80; }
bool whitespace(char c) { return c == ' ' || c == '\t'; }
std::size_t boundary(std::string_view text, std::size_t cursor) {
  cursor = std::min(cursor, text.size());
  while (cursor > 0 && cursor < text.size() && continuation(text[cursor])) --cursor;
  return cursor;
}
std::size_t separator_length(std::string_view text, std::size_t pos) {
  if (text[pos] == ',' || text[pos] == '\n' || text[pos] == '\r') return 1;
  return text.substr(pos).starts_with(wide_comma) ? wide_comma.size() : 0;
}
std::pair<std::size_t, std::size_t> segment(std::string_view text, std::size_t cursor) {
  std::size_t first = 0, last = text.size();
  for (std::size_t i = 0; i < text.size();) {
    auto length = separator_length(text, i);
    if (length == 0) {
      ++i;
      continue;
    }
    if (i + length <= cursor)
      first = i + length;
    else {
      last = i;
      break;
    }
    i += length;
  }
  return {first, last};
}
void trim_left(std::string_view text, std::size_t& start, std::size_t end) {
  while (start < end && whitespace(text[start])) ++start;
}
void trim_right(std::string_view text, std::size_t start, std::size_t& end) {
  while (end > start && whitespace(text[end - 1])) --end;
}
bool is_number(std::string_view s) {
  if (!s.empty() && (s.front() == '-' || s.front() == '+')) s.remove_prefix(1);
  bool digit = false, dot = false;
  for (char c : s) {
    if (c >= '0' && c <= '9')
      digit = true;
    else if (c == '.' && !dot)
      dot = true;
    else
      return false;
  }
  return digit;
}
// Keep closing weight syntax next to the tag. Reuse existing delimiters and
// leave the caret before a comma when there is already a tag to its right.
std::size_t finish_tag(std::string& text, std::size_t cursor) {
  auto end = segment(text, cursor).second;
  auto insertion = end;
  trim_right(text, cursor, insertion);
  const std::string_view suffix = std::string_view(text).substr(end);
  const auto comma_bytes = suffix.starts_with(',')          ? 1u
                           : suffix.starts_with(wide_comma) ? wide_comma.size()
                                                            : 0u;
  if (comma_bytes) {
    auto next = end + comma_bytes;
    trim_left(text, next, text.size());
    if (next < text.size() && !separator_length(text, next)) return insertion;
    if (next == text.size() && next == end + comma_bytes) {
      text.push_back(' ');
      ++next;
    }
    return next;
  }
  const bool at_end = end == text.size();
  const bool has_padding = insertion != end;
  text.insert(insertion, at_end && !has_padding ? ", " : ",");
  return at_end ? text.size() : insertion + 1;
}
}  // namespace

TagSpan PromptTagAt(std::string_view text, std::size_t cursor) {
  cursor = boundary(text, cursor);
  auto [start, end] = segment(text, cursor);
  trim_left(text, start, end);
  trim_right(text, start, end);
  std::size_t parens = 0;
  bool numeric = false;
  // Preserve NovelAI's {upweight}, [downweight] and numeric :: fences.
  while (start < end) {
    const char c = text[start];
    if (c == '{' || c == '[' || c == '(') {
      parens += c == '(';
      ++start;
    } else if (!numeric) {
      const auto tail = text.substr(start, end - start);
      const auto marker = tail.find("::");
      if (marker == std::string_view::npos || !is_number(tail.substr(0, marker))) break;
      start += marker + 2;
      numeric = true;
    } else
      break;
    trim_left(text, start, end);
  }
  while (end > start) {
    const char c = text[end - 1];
    if (c == '}' || c == ']')
      --end;
    else if (c == ')' && parens > 0) {
      --end;
      --parens;
    } else if (text.substr(start, end - start).ends_with("::")) {
      // The opener can be in an earlier comma-delimited tag of the same weight group.
      end -= 2;
    } else
      break;
    trim_right(text, start, end);
  }
  if (cursor <= start) return {start, end, {}};
  // Space after a partially typed tag is allowed, but typing through closing syntax
  // dismisses the popup rather than offering to rewrite what was already closed.
  if (cursor > end && !std::all_of(text.begin() + end, text.begin() + cursor, whitespace))
    return {start, end, {}};
  auto query_end = std::min(cursor, end);
  trim_right(text, start, query_end);
  return {start, end, std::string(text.substr(start, query_end - start))};
}

std::size_t ApplyPromptTag(std::string& text, TagSpan range, std::string_view tag) {
  if (range.begin > range.end || range.end > text.size() ||
      boundary(text, range.begin) != range.begin || boundary(text, range.end) != range.end)
    throw std::invalid_argument("Invalid UTF-8 tag replacement range");
  text.replace(range.begin, range.end - range.begin, tag);
  return finish_tag(text, range.begin + tag.size());
}

std::size_t AppendRelatedPromptTag(std::string& text, std::size_t cursor, std::string_view tag) {
  cursor = boundary(text, cursor);
  auto [start, end] = segment(text, cursor);
  trim_right(text, start, end);
  std::string addition;
  if (end > start)
    addition = ", ";
  else
    end = cursor;
  addition += tag;
  text.insert(end, addition);
  return finish_tag(text, end + addition.size());
}
}  // namespace nai
