#pragma once
#include <filesystem>
#include <string>
namespace nai {
class W3mPreview {
 public:
  ~W3mPreview();
  bool Prepare(const std::filesystem::path&, int columns, int rows);
  void Clear();
  bool Matches(int column, int row, int width, int height) const;
  bool Draw(int column, int row, int width, int height);

 private:
  bool Start();
  bool Send(const std::string&);
  void Stop();
  int pid_ = -1, fd_ = -1, reply_fd_ = -1;
  bool failed_ = false, drawn_ = false;
  int cell_width_ = 0, cell_height_ = 0, width_ = 0, height_ = 0;
  int x_ = 0, y_ = 0, drawn_width_ = 0, drawn_height_ = 0;
  std::string path_, drawn_path_;
};
}  // namespace nai
