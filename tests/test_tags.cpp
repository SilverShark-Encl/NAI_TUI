#include <sqlite3.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

#include "nai/tags.hpp"
namespace {
void require(bool v, const char* m) {
  if (!v) throw std::runtime_error(m);
}
template <class F>
void rejects(F f, const std::string& needle) {
  bool yes = false;
  try {
    f();
  } catch (const std::exception& e) {
    yes = std::string(e.what()).find(needle) != std::string::npos;
  }
  require(yes, ("Expected exception containing " + needle).c_str());
}
void db(const std::filesystem::path& path, const char* sql) {
  sqlite3* p = nullptr;
  require(sqlite3_open(path.c_str(), &p) == SQLITE_OK, "fixture open");
  char* error = nullptr;
  int rc = sqlite3_exec(p, sql, nullptr, nullptr, &error);
  std::string message = error ? error : "fixture SQL";
  sqlite3_free(error);
  sqlite3_close(p);
  if (rc != SQLITE_OK) throw std::runtime_error(message);
}
struct Fixture {
  std::filesystem::path root =
      std::filesystem::temp_directory_path() / ("nai-tags-中文 path-" + std::to_string(getpid()));
  Fixture() {
    require(!std::filesystem::exists(root), "fixture directory collision");
    std::filesystem::create_directory(root);
    db(root / "tag_catalog.db", R"SQL(
 CREATE TABLE tags(id INTEGER PRIMARY KEY,name TEXT NOT NULL COLLATE NOCASE UNIQUE,category INTEGER NOT NULL,post_count INTEGER NOT NULL DEFAULT 0);
 CREATE TABLE aliases(id INTEGER PRIMARY KEY,tag_id INTEGER NOT NULL,alias TEXT NOT NULL COLLATE NOCASE,UNIQUE(tag_id,alias));
 CREATE INDEX idx_aliases_alias ON aliases(alias COLLATE NOCASE);
 CREATE VIRTUAL TABLE tag_search USING fts5(term,search_key,tag_id UNINDEXED,kind UNINDEXED,tokenize='unicode61 remove_diacritics 2');
 CREATE TABLE zh_translations(tag TEXT PRIMARY KEY COLLATE NOCASE,zh_cn TEXT NOT NULL,mode INTEGER NOT NULL CHECK(mode IN(0,1))) WITHOUT ROWID;
 INSERT INTO tags VALUES(1,'blue_hair',0,900),(2,'blue_eyes',0,1000),(3,'blue',0,1),(4,'azure',0,1500),(5,'red_hair',0,500),(6,'literal%_tag',5,12),(7,'fallback_tag',0,2),(8,'only_compact',0,3),(9,'a\tag',0,4);
 INSERT INTO aliases VALUES(1,1,'azure'),(2,2,'azure_eyes'),(3,1,'cyan_hair');
 INSERT INTO tag_search(term,search_key,tag_id,kind) SELECT name,name,id,0 FROM tags;
 INSERT INTO tag_search(term,search_key,tag_id,kind) SELECT alias,alias,tag_id,1 FROM aliases;
 INSERT INTO zh_translations VALUES('blue_hair','蓝发',1),('blue_eyes','内置旧翻译',0),('fallback_tag','补缺词',0),('only_compact','仅内置',0);
 )SQL");
    db(root / "zh_dictionary.sqlite", R"SQL(
 CREATE TABLE tags(name TEXT PRIMARY KEY,category INTEGER,cn_name TEXT,post_count INTEGER);
 INSERT INTO tags VALUES('blue_hair',0,'错误旧翻译',900),('blue_eyes',0,'蓝眼',1000),('azure',0,'蓝色',1500),('red_hair',0,'红发',500),('literal%_tag',5,'百分%_号',12),('dictionary_only',4,'蓝发角色',750),('a\tag',0,'反斜\线',4);
 )SQL");
    db(root / "cooccurrence.db", R"SQL(
 CREATE TABLE tags(id INTEGER PRIMARY KEY,name TEXT NOT NULL COLLATE NOCASE UNIQUE);
 CREATE TABLE edges(source_tag_id INTEGER NOT NULL,target_tag_id INTEGER NOT NULL,count INTEGER NOT NULL CHECK(count>0),PRIMARY KEY(source_tag_id,count DESC,target_tag_id)) WITHOUT ROWID;
 CREATE TABLE metadata(key TEXT PRIMARY KEY NOT NULL,value TEXT NOT NULL);
 INSERT INTO tags VALUES(1,'blue_hair'),(2,'blue_eyes'),(3,'red_hair');
 INSERT INTO edges VALUES(1,1,500),(1,2,80),(1,3,20),(2,1,80);
 )SQL");
  }
  ~Fixture() {
    std::error_code e;
    std::filesystem::remove_all(root, e);
  }
};
const nai::Suggestion& find(const std::vector<nai::Suggestion>& rows, const std::string& name) {
  for (const auto& r : rows)
    if (r.tag == name) return r;
  throw std::runtime_error("Missing result " + name);
}
}  // namespace
int main() {
  try {
    Fixture f;
    nai::OfflineTags engine(f.root);
    auto blue = engine.search("BLUE", 10);
    require(blue.front().tag == "blue", "exact outranks popular prefix");
    require(blue[1].tag == "blue_eyes", "prefix by popularity");
    auto hair = engine.search("  BLUE HAIR  ", 10);
    require(hair.front().tag == "blue_hair", "normalize case/space");
    require(hair.front().translation == "蓝发", "compact correction wins");
    require(hair.front().category == 0, "category retained");
    require(hair.front().source == "catalog", "catalog source");
    auto azure = engine.search("azure", 10);
    require(azure[0].tag == "azure", "English exact before alias");
    require(azure[1].tag == "azure_eyes" || azure[1].tag == "blue_hair", "alias candidates exist");
    require(find(azure, "blue_hair").matched_alias == "azure", "matched alias retained");
    auto cyan = engine.search("cyan hair", 10);
    require(cyan.front().tag == "blue_hair", "alias normalized");
    auto chinese = engine.search("蓝", 10);
    require(find(chinese, "blue_hair").translation == "蓝发", "Chinese compact");
    require(find(chinese, "dictionary_only").category == 4, "dictionary category");
    auto exactzh = engine.search("蓝发", 10);
    require(exactzh.front().tag == "blue_hair", "Chinese exact before prefix");
    require(find(blue, "blue_eyes").translation == "蓝眼", "dictionary before bundled fallback");
    require(engine.search("fallback_tag", 10).front().translation == "补缺词", "bundled fallback");
    require(engine.search("literal%_", 10).size() == 1, "literal percent underscore English");
    require(engine.search("百分%_", 10).size() == 1, "literal percent underscore Chinese");
    require(engine.search("a\\", 10).size() == 1, "literal backslash");
    require(engine.search("反斜\\", 10).size() == 1, "Chinese literal backslash");
    require(engine.search("\" OR *", 10).empty(), "FTS syntax cannot inject");
    require(engine.search("blue_hair\" OR red", 10).empty(), "FTS injection stays literal");
    auto dup = engine.search("hair", 100);
    int count = 0;
    for (const auto& s : dup)
      if (s.tag == "blue_hair") ++count;
    require(count == 1, "canonical dedup");
    auto related = engine.related("cyan hair", 10);
    require(related.size() == 2, "related excludes self");
    require(related[0].tag == "blue_eyes" && related[0].count == 80, "related order/count");
    require(related[0].score == 1 && related[1].score == .25, "related normalized score");
    require(related[0].translation == "蓝眼" && related[0].category == 0, "related enrich");
    require(related[0].source == "cooccurrence", "related source");
    require(engine.related("unknown", 5).empty(), "unknown related");
    require(engine.search("blue", 1).size() == 1, "limit");
    rejects([&] { engine.search("blue", 0); }, "1..100");
    rejects([&] { engine.related("blue", 101); }, "1..100");
    rejects([&] { engine.search(std::string(1025, 'a')); }, "1024");
    rejects([&] { engine.search(std::string("a\0b", 3)); }, "NUL");
    std::atomic_bool cancel = true;
    rejects([&] { engine.search("blue", 10, &cancel); }, "cancelled");
    rejects([&] { engine.related("blue", 10, &cancel); }, "cancelled");
    auto stats = engine.stats();
    require(stats["fts5"] == true, "FTS5 actual support");
    require(stats["databases"]["tag_catalog.db"]["counts"]["tags"] == 9, "real catalog count");
    require(stats["databases"]["zh_dictionary.sqlite"]["counts"]["tags"] == 7,
            "real dictionary count");
    require(stats["databases"]["cooccurrence.db"]["counts"]["edges"] == 4, "real graph count");
    auto missing = f.root / "missing";
    nai::OfflineTags absent(missing);
    rejects([&] { absent.search("a"); }, "tools/download_data.py");
    require(absent.stats()["databases"]["tag_catalog.db"]["exists"] == false, "missing status");
    auto broken = f.root / "broken";
    std::filesystem::create_directory(broken);
    {
      std::ofstream out(broken / "tag_catalog.db");
      out << "not sqlite";
    }
    nai::OfflineTags corrupt(broken);
    rejects([&] { corrupt.search("a"); }, "tools/download_data.py");
    require(corrupt.stats()["databases"]["tag_catalog.db"]["valid"] == false, "corruption status");
    require(stats["all_databases_ready"] == true, "all database readiness");
    require(absent.stats()["all_databases_ready"] == false, "missing overall readiness");
    // Cancellation during sqlite3_step, not only an already-cancelled operation.
    db(f.root / "zh_dictionary.sqlite", R"SQL(
      WITH RECURSIVE n(i) AS (VALUES(1) UNION ALL SELECT i+1 FROM n WHERE i<100000)
      INSERT INTO tags SELECT 'bulk_'||i,0,'长中文标签'||i,i FROM n;
    )SQL");
    std::atomic_bool in_flight = false;
    std::jthread interrupt([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      in_flight = true;
    });
    rejects([&] { engine.search("永不匹配中文", 30, &in_flight); }, "cancelled");
    interrupt.join();
    auto old = std::getenv("NAI_DATA_DIR");
    std::string previous = old ? old : "";
    bool existed = old;
    setenv("NAI_DATA_DIR", f.root.c_str(), 1);
    require(nai::default_data_directory() == f.root, "NAI_DATA_DIR priority");
    if (existed)
      setenv("NAI_DATA_DIR", previous.c_str(), 1);
    else
      unsetenv("NAI_DATA_DIR");
    std::cout << "Offline tags fixture tests PASS\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
