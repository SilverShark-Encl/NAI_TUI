# Extend the build-side FTXUI copy; leave bundled upstream sources pristine.
set(_header "${ftxui_SOURCE_DIR}/include/ftxui/component/component_options.hpp")
set(_source "${ftxui_SOURCE_DIR}/src/ftxui/component/input.cpp")
file(READ "${_header}" h)
if(NOT h MATCHES "render_text")
  string(REPLACE "  std::function<Element(InputState)> transform;" "  std::function<Element(InputState)> transform;\n  std::function<Element(const std::string&, int)> render_text;" h "${h}")
  file(WRITE "${_header}" "${h}")
  file(READ "${_source}" s)
  string(REPLACE "    for (size_t i = 0; i < lines.size(); ++i) {" "    int line_offset = 0;\n    for (size_t i = 0; i < lines.size(); ++i) {" s "${s}")
  string(REPLACE "      const std::string& line = lines[i];" "      const std::string& line = lines[i];\n      const int offset = line_offset;\n      line_offset += static_cast<int>(line.size()) + 1;" s "${s}")
  string(REPLACE "Text(line)" "Text(line, offset)" s "${s}")
  string(REPLACE "Text(part_before_cursor)" "Text(part_before_cursor, offset)" s "${s}")
  string(REPLACE "Text(part_at_cursor)" "Text(part_at_cursor, offset + glyph_start)" s "${s}")
  string(REPLACE "Text(part_after_cursor)" "Text(part_after_cursor, offset + glyph_end)" s "${s}")
  string(REPLACE "  Element Text(const std::string& input) {" "  Element Text(const std::string& input, int offset) {\n    if (!password() && render_text) return render_text(input, offset);" s "${s}")
  file(WRITE "${_source}" "${s}")
endif()

file(READ "${_header}" h)
if(NOT h MATCHES "wrap_rows")
  string(REPLACE "  std::function<Element(InputState)> transform;" "  std::function<Element(InputState)> transform;\n  std::function<int()> wrap_width;\n  std::function<std::vector<std::pair<std::size_t, std::size_t>>(std::string_view, int)> wrap_rows;" h "${h}")
  string(PREPEND h "#include <string_view>\n#include <utility>\n#include <vector>\n")
  file(WRITE "${_header}" "${h}")
  file(READ "${_source}" s)
  string(REPLACE [=[    const std::vector<std::string> lines = Split(*content);]=] [=[    std::vector<std::string> lines;
    std::vector<int> line_offsets;
    const int columns = wrap_width ? std::max(1, wrap_width()) : 0;
    if (wrap_rows) {
      for (const auto& [begin, end] : wrap_rows(*content, columns)) {
        lines.push_back(content->substr(begin, end - begin));
        line_offsets.push_back(static_cast<int>(begin));
      }
    } else {
      int offset = 0;
      for (const auto& line : Split(*content)) {
        lines.push_back(line);
        line_offsets.push_back(offset);
        offset += static_cast<int>(line.size()) + 1;
      }
    }]=] s "${s}")
  string(REPLACE [=[    int cursor_char_index = cursor_position();
    for (const auto& line : lines) {
      if (cursor_char_index <= (int)line.size()) {
        break;
      }

      cursor_char_index -= static_cast<int>(line.size() + 1);
      cursor_line++;
    }]=] [=[    while (cursor_line + 1 < static_cast<int>(line_offsets.size()) &&
           cursor_position() >= line_offsets[cursor_line + 1]) ++cursor_line;
    const int cursor_char_index = cursor_position() - line_offsets[cursor_line];]=] s "${s}")
  string(REPLACE "    int line_offset = 0;\n" "" s "${s}")
  string(REPLACE [=[      const int offset = line_offset;
      line_offset += static_cast<int>(line.size()) + 1;]=] [=[      const int offset = line_offsets[i];]=] s "${s}")
  # Mouse navigation remains upstream; only OnRender uses the visual row offsets.
  string(REPLACE [=[    std::vector<std::string> lines = Split(*content);
    int cursor_line = 0;
    while (cursor_line + 1 < static_cast<int>(line_offsets.size()) &&
           cursor_position() >= line_offsets[cursor_line + 1]) ++cursor_line;
    const int cursor_char_index = cursor_position() - line_offsets[cursor_line];]=] [=[    std::vector<std::string> lines = Split(*content);
    int cursor_line = 0;
    int cursor_char_index = cursor_position();
    for (const auto& line : lines) {
      if (cursor_char_index <= (int)line.size()) break;
      cursor_char_index -= static_cast<int>(line.size() + 1);
      cursor_line++;
    }]=] s "${s}")
  file(WRITE "${_source}" "${s}")
endif()
