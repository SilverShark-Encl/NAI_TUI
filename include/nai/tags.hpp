#pragma once
#include "nai/core.hpp"
namespace nai {
// Read-only SQLite catalog + complete Chinese dictionary + cooccurrence graph.
// No HTTP, fallback network requests or API credentials are used by this class.
class OfflineTags {
 public:
  explicit OfflineTags(std::filesystem::path directory = {})
      : directory_(directory.empty() ? default_data_directory() : std::move(directory)) {}
  std::vector<Suggestion> search(const std::string& term, int limit = 30,
                                 std::atomic_bool* cancel = nullptr) const;
  std::vector<Suggestion> related(const std::string& tag, int limit = 30,
                                  std::atomic_bool* cancel = nullptr) const;
  json stats() const;

 private:
  std::filesystem::path directory_;
};
}  // namespace nai
