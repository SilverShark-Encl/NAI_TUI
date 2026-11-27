#include <iostream>
#include <stdexcept>

#include "nai/prompt_edit.hpp"

void require(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(why);
}
int main() {
  using namespace nai;
  try {
    std::string prompt = "1girl, blue_ezz, stars\n髮型, outside";
    auto span = PromptTagAt(prompt, prompt.find("blue_ezz") + 6);
    require(span.query == "blue_e", "match prefix only up to cursor");
    auto cursor = ApplyPromptTag(prompt, span, "blue_eyes");
    require(prompt == "1girl, blue_eyes, stars\n髮型, outside", "replace full current tag only");
    require(prompt[cursor] == ',', "cursor is at end of replacement");
    auto chinese = PromptTagAt(prompt, prompt.find("髮型") + std::string("髮").size());
    require(chinese.query == "髮", "UTF-8 query prefix");
    require(PromptTagAt(prompt, chinese.begin + 1).query.empty(), "clamp inside glyph");
    ApplyPromptTag(prompt, chinese, "ponytail");
    require(prompt == "1girl, blue_eyes, stars\nponytail, outside", "replace multilingual tag");
    std::string weighted = "{{ 1.2::blue h:: }}, red_hair";
    auto inner = PromptTagAt(weighted, weighted.find(":: }}"));
    require(inner.query == "blue h", "preserve numeric syntax");
    ApplyPromptTag(weighted, inner, "blue_hair");
    require(weighted == "{{ 1.2::blue_hair:: }}, red_hair", "weight syntax retained");
    require(PromptTagAt(weighted, weighted.find(",")).query.empty(), "closed weight not queried");
    auto out = AppendRelatedPromptTag(weighted, weighted.find("blue"), "hair_ornament");
    require(weighted == "{{ 1.2::blue_hair:: }}, hair_ornament, red_hair",
            "insert related beyond fence");
    require(weighted[out] == ',', "related caret");
    std::string qualifier = "anime_(series)，red_eyes, ";
    const auto divider = qualifier.find("，");
    require(PromptTagAt(qualifier, divider).query == "anime_(series)",
            "keep qualifier parentheses");
    require(PromptTagAt(qualifier, divider + std::string("，red").size()).query == "red",
            "wide comma");
    require(PromptTagAt(qualifier, qualifier.size()).query.empty(), "empty segment");
    require(PromptTagAt("{cat, pup}", 9).end == 9, "close multi-segment weight");
    std::string group = "1.2::blue_hair, red_h::, sky";
    auto last_weighted = PromptTagAt(group, group.rfind("::"));
    require(last_weighted.query == "red_h", "recognize weight group spanning commas");
    ApplyPromptTag(group, last_weighted, "red_hair");
    require(group == "1.2::blue_hair, red_hair::, sky", "group fence retained");
    std::string trailing = "蓝发";
    auto next = ApplyPromptTag(trailing, PromptTagAt(trailing, trailing.size()), "blue_hair");
    require(trailing == "blue_hair, " && next == trailing.size(), "add comma and space at end");
    std::string before_newline = "{blue h}\n1girl";
    next = ApplyPromptTag(before_newline, PromptTagAt(before_newline, 6), "blue_hair");
    require(before_newline == "{blue_hair},\n1girl" && before_newline[next] == '\n',
            "add comma outside weight, without moving or padding newline");
    std::string already_delimited = "blue h，";
    next = ApplyPromptTag(already_delimited, PromptTagAt(already_delimited, 6), "blue_hair");
    require(already_delimited == "blue_hair， " && next == already_delimited.size(),
            "reuse fullwidth comma and put caret after it");
    std::string related = "blue_hair";
    next = AppendRelatedPromptTag(related, related.size(), "red_eyes");
    require(related == "blue_hair, red_eyes, " && next == related.size(),
            "also terminate an accepted related tag");
    bool invalid = false;
    try {
      ApplyPromptTag(qualifier, {divider + 1, divider + 2, {}}, "bad");
    } catch (const std::invalid_argument&) {
      invalid = true;
    }
    require(invalid, "reject byte range splitting UTF-8");
    std::cout << "UTF-8 prompt replacement: PASS\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
