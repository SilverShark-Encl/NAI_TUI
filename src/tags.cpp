#include "nai/tags.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <stdexcept>
#include <unordered_map>
namespace nai {
namespace {
using Clock = std::chrono::steady_clock;
constexpr auto query_timeout = std::chrono::seconds(3);
struct Budget {
  std::atomic_bool* cancel;
  Clock::time_point end = Clock::now() + query_timeout;
  void check() const {
    if (cancel && cancel->load()) throw std::runtime_error("Offline tag query cancelled");
    if (Clock::now() > end) throw std::runtime_error("Offline tag query timed out");
  }
  static int progress(void* p) {
    auto& b = *static_cast<Budget*>(p);
    return (b.cancel && b.cancel->load()) || Clock::now() > b.end;
  }
};
std::runtime_error db_error(const std::filesystem::path& path, const std::string& reason) {
  return std::runtime_error(
      "Offline tag database " + path.string() + ": " + reason +
      ". Run python3 tools/download_data.py to install/repair all three databases.");
}
class Database {
 public:
  Database(const std::filesystem::path& p, Budget& b) : path(p), budget(b) {
    budget.check();
    if (!std::filesystem::is_regular_file(path)) throw db_error(path, "missing database");
    sqlite3* raw = nullptr;
    int rc =
        sqlite3_open_v2(path.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr);
    handle.reset(raw);
    if (rc != SQLITE_OK) fail("cannot open read-only database");
    sqlite3_extended_result_codes(raw, 1);
    sqlite3_busy_timeout(raw, 100);
    sqlite3_progress_handler(raw, 500, Budget::progress, &budget);
  }
  void fail(const std::string& operation) const {
    budget.check();
    throw db_error(path, operation + ": " +
                             (handle ? sqlite3_errmsg(handle.get()) : "SQLite allocation failed"));
  }
  sqlite3* get() const { return handle.get(); }
  std::filesystem::path path;
  Budget& budget;

 private:
  struct Close {
    void operator()(sqlite3* p) const { sqlite3_close_v2(p); }
  };
  std::unique_ptr<sqlite3, Close> handle;
};
class Statement {
 public:
  Statement(Database& d, const char* sql) : db(d) {
    sqlite3_stmt* p = nullptr;
    if (sqlite3_prepare_v2(d.get(), sql, -1, &p, nullptr) != SQLITE_OK) {
      sqlite3_finalize(p);
      db.fail("unsupported/corrupt schema or SQL preparation failed");
    }
    handle.reset(p);
  }
  void bind(int i, const std::string& value) {
    if (sqlite3_bind_text(handle.get(), i, value.c_str(), static_cast<int>(value.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK)
      db.fail("text binding failed");
  }
  void bind(int i, int value) {
    if (sqlite3_bind_int(handle.get(), i, value) != SQLITE_OK) db.fail("integer binding failed");
  }
  bool step() {
    db.budget.check();
    int rc = sqlite3_step(handle.get());
    if (rc == SQLITE_ROW) return true;
    if (rc == SQLITE_DONE) return false;
    db.fail("query failed");
    return false;
  }
  std::string text(int col) const {
    auto p = sqlite3_column_text(handle.get(), col);
    return p ? std::string(reinterpret_cast<const char*>(p),
                           sqlite3_column_bytes(handle.get(), col))
             : std::string{};
  }
  double number(int col) const { return sqlite3_column_double(handle.get(), col); }
  std::int64_t integer(int col) const { return sqlite3_column_int64(handle.get(), col); }

 private:
  Database& db;
  struct Finalize {
    void operator()(sqlite3_stmt* s) const { sqlite3_finalize(s); }
  };
  std::unique_ptr<sqlite3_stmt, Finalize> handle;
};
int bounded(int limit) {
  if (limit < 1 || limit > 100) throw std::runtime_error("Offline tag result limit must be 1..100");
  return limit;
}
std::string normalize(const std::string& s) {
  if (s.size() > 1024) throw std::runtime_error("Tag query exceeds 1024 bytes");
  if (s.find('\0') != std::string::npos) throw std::runtime_error("Tag query contains NUL");
  auto first = s.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  auto last = s.find_last_not_of(" \t\r\n");
  std::string out;
  bool space = false;
  for (unsigned char c : s.substr(first, last - first + 1)) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      space = true;
      continue;
    }
    if (space) {
      out.push_back('_');
      space = false;
    }
    out.push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : static_cast<char>(c));
  }
  return out;
}
bool non_ascii(const std::string& s) {
  return std::any_of(s.begin(), s.end(), [](unsigned char c) { return c >= 128; });
}
std::string escaped_like(const std::string& s) {
  std::string out;
  for (char c : s) {
    if (c == '%' || c == '_' || c == '\\') out += '\\';
    out += c;
  }
  return out;
}
std::string upper_bound(std::string s) {
  for (auto i = s.size(); i > 0; --i) {
    auto c = static_cast<unsigned char>(s[i - 1]);
    if (c < 255) {
      s[i - 1] = static_cast<char>(c + 1);
      s.resize(i);
      return s;
    }
  }
  return s + '\x7f';
}
std::string fts_expression(const std::string& s) {
  // Only generated, quoted ASCII alphanumeric tokens are allowed into MATCH.
  // Punctuation with literal meaning (% and backslash especially) never broadens a query.
  for (unsigned char c : s)
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return {};
  std::string out, word;
  auto flush = [&] {
    if (word.empty()) return;
    if (!out.empty()) out += " AND ";
    out += '"' + word + '"' + "*";
    word.clear();
  };
  for (char c : s) {
    if (c == '_' || c == '-')
      flush();
    else
      word += c;
  }
  flush();
  return out;
}
void schemas(Database& catalog, Database& dict) {
  Statement a(
      catalog,
      "SELECT t.id,t.name,t.category,t.post_count,a.alias,z.zh_cn,z.mode FROM tags t LEFT JOIN "
      "aliases a ON a.tag_id=t.id LEFT JOIN zh_translations z ON z.tag=t.name LIMIT 0");
  a.step();
  Statement b(catalog, "SELECT term,search_key,tag_id,kind FROM tag_search LIMIT 0");
  b.step();
  Statement c(dict, "SELECT name,category,cn_name,post_count FROM tags LIMIT 0");
  c.step();
}
struct Match {
  Suggestion item;
  int rank;
};
using Matches = std::unordered_map<std::string, Match>;
void add(Matches& map, Suggestion item, int rank) {
  auto key = normalize(item.tag);
  if (key.empty()) return;
  item.tag = key;
  auto found = map.find(key);
  if (found == map.end()) {
    map.emplace(key, Match{std::move(item), rank});
    return;
  }
  auto& old = found->second;
  if (rank < old.rank || (rank == old.rank && item.count > old.item.count)) {
    if (item.matched_alias.empty()) item.matched_alias = old.item.matched_alias;
    old = Match{std::move(item), rank};
  } else if (old.item.matched_alias.empty())
    old.item.matched_alias = item.matched_alias;
}
std::string translation(Database& catalog, Database& dict, const std::string& tag) {
  std::string fallback;
  Statement compact(catalog,
                    "SELECT zh_cn,mode FROM zh_translations WHERE tag=? COLLATE NOCASE LIMIT 1");
  compact.bind(1, tag);
  if (compact.step()) {
    auto value = compact.text(0);
    if (compact.integer(1) == 1 && !value.empty()) return value;
    fallback = value;
  }
  Statement full(dict, "SELECT cn_name FROM tags WHERE name=? LIMIT 1");
  full.bind(1, tag);
  if (full.step()) {
    auto value = full.text(0);
    if (!value.empty()) return value;
  }
  return fallback;
}
void enrich(Database& catalog, Database& dict, Suggestion& item) {
  Statement meta(catalog,
                 "SELECT category,post_count FROM tags WHERE name=? COLLATE NOCASE LIMIT 1");
  meta.bind(1, item.tag);
  if (meta.step()) {
    item.category = static_cast<int>(meta.integer(0));
    if (item.source != "cooccurrence") item.count = meta.number(1);
  } else {
    Statement m(dict, "SELECT category,post_count FROM tags WHERE name=? LIMIT 1");
    m.bind(1, item.tag);
    if (m.step()) {
      item.category = static_cast<int>(m.integer(0));
      if (item.source != "cooccurrence") item.count = m.number(1);
    }
  }
  item.translation = translation(catalog, dict, item.tag);
}
std::vector<Suggestion> sorted(Matches& matches, Database& catalog, Database& dict, int limit) {
  std::vector<Match> rows;
  rows.reserve(matches.size());
  for (auto& [_, v] : matches) {
    enrich(catalog, dict, v.item);
    rows.push_back(std::move(v));
  }
  std::sort(rows.begin(), rows.end(), [](const Match& a, const Match& b) {
    if (a.rank != b.rank) return a.rank < b.rank;
    if (a.item.count != b.item.count) return a.item.count > b.item.count;
    return a.item.tag < b.item.tag;
  });
  std::vector<Suggestion> out;
  for (auto& row : rows) {
    row.item.score = 1000000.0 - row.rank * 100000.0;
    out.push_back(std::move(row.item));
    if (static_cast<int>(out.size()) == limit) break;
  }
  return out;
}
std::string canonical(Database& catalog, const std::string& term) {
  Statement own(catalog, "SELECT name FROM tags WHERE name=? COLLATE NOCASE LIMIT 1");
  own.bind(1, term);
  if (own.step()) return own.text(0);
  Statement alias(catalog,
                  "SELECT t.name FROM aliases a JOIN tags t ON t.id=a.tag_id WHERE a.alias=? "
                  "COLLATE NOCASE ORDER BY t.post_count DESC,t.name LIMIT 1");
  alias.bind(1, term);
  if (alias.step()) return alias.text(0);
  return term;
}
}  // namespace
std::filesystem::path default_data_directory() {
  if (auto x = std::getenv("NAI_DATA_DIR"); x && *x) return x;
  return application_data_root() / "data";
}
std::vector<Suggestion> OfflineTags::search(const std::string& input, int limit,
                                            std::atomic_bool* cancel) const {
  bounded(limit);
  Budget budget{cancel};
  budget.check();
  auto term = normalize(input);
  Database catalog(directory_ / "tag_catalog.db", budget),
      dict(directory_ / "zh_dictionary.sqlite", budget);
  schemas(catalog, dict);
  if (term.empty()) return {};
  Matches matches;
  int fetch = std::min(500, limit * 5);
  if (!non_ascii(term)) {
    Statement names(catalog,
                    "SELECT name,category,post_count FROM tags WHERE name>=? COLLATE NOCASE AND "
                    "name<? COLLATE NOCASE ORDER BY post_count DESC,name LIMIT ?");
    names.bind(1, term);
    names.bind(2, upper_bound(term));
    names.bind(3, fetch);
    while (names.step()) {
      Suggestion s;
      s.tag = names.text(0);
      s.category = static_cast<int>(names.integer(1));
      s.count = names.number(2);
      s.source = "catalog";
      int rank = s.tag == term ? 0 : 1;
      add(matches, std::move(s), rank);
    }
    // Fetch exact separately: popular prefix rows must never push exact matches out.
    Statement exact(catalog,
                    "SELECT name,category,post_count FROM tags WHERE name=? COLLATE NOCASE");
    exact.bind(1, term);
    while (exact.step()) {
      Suggestion s;
      s.tag = exact.text(0);
      s.category = static_cast<int>(exact.integer(1));
      s.count = exact.number(2);
      s.source = "catalog";
      add(matches, std::move(s), 0);
    }
    Statement aliases(catalog,
                      "SELECT t.name,t.category,t.post_count,a.alias FROM aliases a JOIN tags t ON "
                      "t.id=a.tag_id WHERE a.alias>=? COLLATE NOCASE AND a.alias<? COLLATE NOCASE "
                      "ORDER BY (a.alias=? COLLATE NOCASE) DESC,t.post_count DESC,t.name LIMIT ?");
    aliases.bind(1, term);
    aliases.bind(2, upper_bound(term));
    aliases.bind(3, term);
    aliases.bind(4, fetch);
    while (aliases.step()) {
      Suggestion s;
      s.tag = aliases.text(0);
      s.category = static_cast<int>(aliases.integer(1));
      s.count = aliases.number(2);
      s.matched_alias = aliases.text(3);
      s.source = "catalog";
      int rank = normalize(s.matched_alias) == term ? 2 : 3;
      add(matches, std::move(s), rank);
    }
    auto expression = fts_expression(term);
    if (!expression.empty()) {
      Statement fts(catalog,
                    "SELECT t.name,t.category,t.post_count,f.term,f.kind FROM tag_search f JOIN "
                    "tags t ON t.id=f.tag_id WHERE tag_search MATCH ? ORDER BY "
                    "bm25(tag_search),t.post_count DESC LIMIT ?");
      fts.bind(1, expression);
      fts.bind(2, fetch);
      while (fts.step()) {
        Suggestion s;
        s.tag = fts.text(0);
        s.category = static_cast<int>(fts.integer(1));
        s.count = fts.number(2);
        if (fts.integer(4) == 1) s.matched_alias = fts.text(3);
        s.source = "catalog";
        add(matches, std::move(s), 7);
      }
    }
    Statement extra(dict,
                    "SELECT name,category,post_count FROM tags WHERE name>=? AND name<? ORDER BY "
                    "(name=?) DESC,post_count DESC,name LIMIT ?");
    extra.bind(1, term);
    extra.bind(2, upper_bound(term));
    extra.bind(3, term);
    extra.bind(4, fetch);
    while (extra.step()) {
      Suggestion s;
      s.tag = extra.text(0);
      s.category = static_cast<int>(extra.integer(1));
      s.count = extra.number(2);
      s.source = "dictionary";
      int rank = s.tag == term ? 0 : 1;
      add(matches, std::move(s), rank);
    }
  } else {
    const auto escaped = escaped_like(
        input.substr(input.find_first_not_of(" \t\r\n"),
                     input.find_last_not_of(" \t\r\n") - input.find_first_not_of(" \t\r\n") + 1));
    // Chinese data has no native FTS index. Bounded indexed-prefix/LIKE scans stay on
    // SQLite and are interruptible; never materialize the complete 316k-row dictionary.
    for (int tier = 0; tier < 3; ++tier) {
      const char* comparator = tier == 0   ? "= ?"
                               : tier == 1 ? "LIKE ? ESCAPE '\\'"
                                           : "LIKE ? ESCAPE '\\'";
      std::string value = tier == 0   ? input.substr(input.find_first_not_of(" \t\r\n"),
                                                     input.find_last_not_of(" \t\r\n") -
                                                         input.find_first_not_of(" \t\r\n") + 1)
                          : tier == 1 ? escaped + "%"
                                      : "%" + escaped + "%";
      std::string sql = "SELECT tag,zh_cn FROM zh_translations WHERE zh_cn " +
                        std::string(comparator) + " ORDER BY tag LIMIT ?";
      Statement compact(catalog, sql.c_str());
      compact.bind(1, value);
      compact.bind(2, fetch);
      while (compact.step()) {
        Suggestion s;
        s.tag = compact.text(0);
        s.translation = compact.text(1);
        s.source = "catalog";
        add(matches, std::move(s), 4 + tier);
      }
      sql = "SELECT name,category,cn_name,post_count FROM tags WHERE cn_name " +
            std::string(comparator) + " ORDER BY post_count DESC,name LIMIT ?";
      Statement full(dict, sql.c_str());
      full.bind(1, value);
      full.bind(2, fetch);
      while (full.step()) {
        Suggestion s;
        s.tag = full.text(0);
        s.category = static_cast<int>(full.integer(1));
        s.translation = full.text(2);
        s.count = full.number(3);
        s.source = "dictionary";
        add(matches, std::move(s), 4 + tier);
      }
    }
  }
  return sorted(matches, catalog, dict, limit);
}
std::vector<Suggestion> OfflineTags::related(const std::string& input, int limit,
                                             std::atomic_bool* cancel) const {
  bounded(limit);
  Budget budget{cancel};
  budget.check();
  auto term = normalize(input);
  Database catalog(directory_ / "tag_catalog.db", budget),
      dict(directory_ / "zh_dictionary.sqlite", budget),
      graph(directory_ / "cooccurrence.db", budget);
  schemas(catalog, dict);
  if (term.empty()) return {};
  auto tag = canonical(catalog, term);
  Statement edges(
      graph,
      "SELECT target.name,e.count FROM tags source JOIN edges e ON e.source_tag_id=source.id JOIN "
      "tags target ON target.id=e.target_tag_id WHERE source.name=? COLLATE NOCASE AND "
      "target.name<>? COLLATE NOCASE ORDER BY e.count DESC,e.target_tag_id LIMIT ?");
  edges.bind(1, tag);
  edges.bind(2, tag);
  edges.bind(3, limit);
  std::vector<Suggestion> out;
  double maximum = 0;
  while (edges.step()) {
    Suggestion s;
    s.tag = edges.text(0);
    s.count = edges.number(1);
    s.source = "cooccurrence";
    if (maximum == 0) maximum = s.count;
    s.score = maximum > 0 ? s.count / maximum : 0;
    enrich(catalog, dict, s);
    out.push_back(std::move(s));
  }
  return out;
}
json OfflineTags::stats() const {
  json result = {{"directory", std::filesystem::absolute(directory_).string()},
                 {"fts5", false},
                 {"databases", json::object()}};
  // module_list checks actual registered modules, not a compile-time flag only.
  sqlite3* memory = nullptr;
  if (sqlite3_open(":memory:", &memory) == SQLITE_OK) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(memory, "SELECT 1 FROM pragma_module_list WHERE name='fts5'", -1, &stmt,
                           nullptr) == SQLITE_OK)
      result["fts5"] = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
  }
  sqlite3_close(memory);
  const std::vector<std::pair<std::string, std::vector<std::string>>> specs = {
      {"tag_catalog.db", {"tags", "aliases", "tag_search", "zh_translations"}},
      {"zh_dictionary.sqlite", {"tags"}},
      {"cooccurrence.db", {"tags", "edges", "metadata"}}};
  for (const auto& [file, tables] : specs) {
    auto path = directory_ / file;
    json info = {{"path", std::filesystem::absolute(path).string()},
                 {"exists", std::filesystem::is_regular_file(path)},
                 {"valid", false},
                 {"counts", json::object()}};
    try {
      Budget budget{nullptr};
      Database db(path, budget);
      if (file == "tag_catalog.db") {
        Statement structure(
            db,
            "SELECT t.id,t.name,t.category,t.post_count,a.alias,z.zh_cn,z.mode FROM tags t LEFT "
            "JOIN aliases a ON a.tag_id=t.id LEFT JOIN zh_translations z ON z.tag=t.name LIMIT 0");
        structure.step();
        Statement fts(db, "SELECT term,search_key,tag_id,kind FROM tag_search LIMIT 0");
        fts.step();
      } else if (file == "zh_dictionary.sqlite") {
        Statement structure(db, "SELECT name,category,cn_name,post_count FROM tags LIMIT 0");
        structure.step();
      } else {
        Statement structure(
            db,
            "SELECT t.id,t.name,e.source_tag_id,e.target_tag_id,e.count,m.key,m.value FROM tags "
            "t,edges e,metadata m LIMIT 0");
        structure.step();
      }
      Statement check(db, "PRAGMA quick_check(1)");
      if (!check.step() || check.text(0) != "ok") throw db_error(path, "integrity check failed");
      for (const auto& table : tables) {
        auto sql = "SELECT COUNT(*) FROM " + table;
        Statement count(db, sql.c_str());
        if (count.step()) info["counts"][table] = count.integer(0);
      }
      info["valid"] = true;
    } catch (const std::exception& e) {
      info["error"] = e.what();
    }
    result["databases"][file] = std::move(info);
  }
  result["all_databases_ready"] = result["fts5"].get<bool>();
  for (const auto& [_, info] : result["databases"].items())
    if (!info["valid"].get<bool>()) result["all_databases_ready"] = false;
  return result;
}
}  // namespace nai
