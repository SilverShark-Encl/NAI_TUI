#include "nai/w3m_preview.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>

#include "nai/preview.hpp"
#ifdef NAI_HAVE_X11
#include <X11/Xlib.h>
#endif
extern char** environ;
namespace nai {
namespace {
std::string Helper() {
  if (const auto* configured = std::getenv("NAI_W3MIMGDISPLAY")) {
    if (access(configured, X_OK) == 0) return std::filesystem::absolute(configured).string();
    return {};
  }
  for (const auto* candidate :
       {"/usr/lib/w3m/w3mimgdisplay", "/usr/libexec/w3m/w3mimgdisplay", "/usr/lib/w3mimgdisplay"})
    if (access(candidate, X_OK) == 0) return candidate;
#ifndef NAI_PORTABLE_RELEASE
  std::error_code error;
  auto executable = std::filesystem::read_symlink("/proc/self/exe", error);
  if (!error) {
    auto local = (executable.parent_path() / "../../.build-tools/root/usr/lib/w3m/w3mimgdisplay")
                     .lexically_normal();
    if (access(local.c_str(), X_OK) == 0) return local.string();
  }
#endif
  return {};
}
#ifdef NAI_HAVE_X11
int IgnoreXError(Display*, XErrorEvent*) { return 0; }
#endif
}  // namespace

W3mPreview::~W3mPreview() {
  Clear();
  Stop();
}
void W3mPreview::Stop() {
  if (fd_ >= 0) close(fd_);
  fd_ = -1;
  if (reply_fd_ >= 0) close(reply_fd_);
  reply_fd_ = -1;
  if (pid_ > 0) {
    kill(pid_, SIGKILL);
    while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
    }
  }
  pid_ = -1;
}
bool W3mPreview::Start() {
  if (failed_) return false;
  if (pid_ > 0) {
    if (waitpid(pid_, nullptr, WNOHANG) == 0) return true;
    pid_ = -1;
    failed_ = true;
    return false;
  }
  const auto* display = std::getenv("DISPLAY");
  if (!display || !*display || !isatty(STDOUT_FILENO)) return false;
  auto helper = Helper();
  if (helper.empty()) return false;
  int pipefd[2];
  if (pipe2(pipefd, O_CLOEXEC) != 0) return false;
  int replies[2];
  if (pipe2(replies, O_CLOEXEC) != 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return false;
  }
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, pipefd[0], STDIN_FILENO);
  posix_spawn_file_actions_adddup2(&actions, replies[1], STDOUT_FILENO);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  char* argv[] = {helper.data(), nullptr};
  pid_t child;
  const int error = posix_spawn(&child, helper.c_str(), &actions, nullptr, argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  close(pipefd[0]);
  close(replies[1]);
  if (error) {
    close(pipefd[1]);
    close(replies[0]);
    failed_ = true;
    return false;
  }
  pid_ = child;
  fd_ = pipefd[1];
  reply_fd_ = replies[0];
  fcntl(fd_, F_SETFL, O_NONBLOCK);
  return true;
}
bool W3mPreview::Send(const std::string& command) {
  if (fd_ < 0) return false;
  // Block SIGPIPE for this write; a disappearing helper must not terminate the UI.
  sigset_t set, old;
  sigemptyset(&set);
  sigaddset(&set, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &set, &old);
  bool success = write(fd_, command.data(), command.size()) == static_cast<ssize_t>(command.size());
  timespec zero{};
  if (!sigismember(&old, SIGPIPE)) sigtimedwait(&set, nullptr, &zero);
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  if (success) {
    pollfd reply{reply_fd_, POLLIN, 0};
    char buffer[128];
    success = poll(&reply, 1, 250) > 0 && (reply.revents & POLLIN) &&
              read(reply_fd_, buffer, sizeof(buffer)) > 0;
  }
  if (!success) {
    failed_ = true;
    Stop();
  }
  return success;
}
bool W3mPreview::Prepare(const std::filesystem::path& path, int columns, int rows) {
  if (columns < 1 || rows < 1 || !std::getenv("DISPLAY") || Helper().empty() ||
      std::getenv("TMUX") || std::getenv("STY"))
    return false;
  winsize win{};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &win) != 0 || !win.ws_col || !win.ws_row) return false;
  int pixel_width = win.ws_xpixel, pixel_height = win.ws_ypixel;
#ifdef NAI_HAVE_X11
  if ((!pixel_width || !pixel_height) && std::getenv("WINDOWID")) {
    if (auto* display = XOpenDisplay(nullptr)) {
      auto previous_handler = XSetErrorHandler(IgnoreXError);
      XWindowAttributes attr{};
      char* end = nullptr;
      const auto window = std::strtoul(std::getenv("WINDOWID"), &end, 0);
      if (window && end && !*end && XGetWindowAttributes(display, window, &attr)) {
        pixel_width = attr.width;
        pixel_height = attr.height;
      }
      XSync(display, False);
      XSetErrorHandler(previous_handler);
      XCloseDisplay(display);
    }
  }
#endif
  cell_width_ = pixel_width / win.ws_col;
  cell_height_ = pixel_height / win.ws_row;
  if (cell_width_ < 1 || cell_height_ < 1) return false;
  path_ = std::filesystem::absolute(path).string();
  if (path_.find_first_of("\r\n") != std::string::npos) return false;
  // Read only the PNG header for aspect ratio; w3m loads the original pixels.
  std::ifstream input(path, std::ios::binary);
  unsigned char header[24]{};
  if (!input.read(reinterpret_cast<char*>(header), sizeof(header))) return false;
  auto number = [&](int at) {
    unsigned n = 0;
    for (int i = 0; i < 4; ++i) n = (n << 8) | header[at + i];
    return n;
  };
  const auto w = number(16), h = number(20);
  if (!w || !h || w > 32768 || h > 32768) return false;
  const double ratio =
      std::min({1.0, double(columns * cell_width_) / w, double(rows * cell_height_) / h});
  width_ = std::max(1, static_cast<int>(w * ratio));
  height_ = std::max(1, static_cast<int>(h * ratio));
  return Start();
}
void W3mPreview::Clear() {
  if (drawn_)
    Send("6;" + std::to_string(x_) + ";" + std::to_string(y_) + ";" + std::to_string(drawn_width_) +
         ";" + std::to_string(drawn_height_) + "\n3;\n4;\n");
  drawn_ = false;
}
bool W3mPreview::Matches(int column, int row, int width, int height) const {
  const int x = column * cell_width_ + std::max(0, (width * cell_width_ - width_) / 2);
  const int y = row * cell_height_ + std::max(0, (height * cell_height_ - height_) / 2);
  return drawn_ && drawn_path_ == path_ && x == x_ && y == y_ && width_ == drawn_width_ &&
         height_ == drawn_height_;
}
bool W3mPreview::Draw(int column, int row, int width, int height) {
  if (pid_ < 0 || column < 0 || row < 0) return false;
  x_ = column * cell_width_ + std::max(0, (width * cell_width_ - width_) / 2);
  y_ = row * cell_height_ + std::max(0, (height * cell_height_ - height_) / 2);
  drawn_path_ = path_;
  drawn_width_ = width_;
  drawn_height_ = height_;
  drawn_ =
      Send("0;1;" + std::to_string(x_) + ";" + std::to_string(y_) + ";" + std::to_string(width_) +
           ";" + std::to_string(height_) + ";0;0;0;0;" + path_ + "\n3;\n4;\n");
  return drawn_;
}
}  // namespace nai
