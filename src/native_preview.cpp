#include "nai/native_preview.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace nai {
namespace {
constexpr std::string_view kitty_start = "\x1b_G", sixel_start = "\x1bP", st = "\x1b\\";
constexpr auto timeout = std::chrono::seconds(4);
constexpr std::size_t max_input = 256 * 1024 * 1024, max_output = 24 * 1024 * 1024;
constexpr int raster_edge = 4096;
constexpr int chafa_cell_width = 10, chafa_cell_height = 20;

class Fd {
 public:
  explicit Fd(int fd = -1) : fd_(fd) {}
  ~Fd() { Reset(); }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;
  int Get() const { return fd_; }
  explicit operator bool() const { return fd_ >= 0; }
  void Reset() {
    if (*this) close(std::exchange(fd_, -1));
  }

 private:
  int fd_;
};

class Child {
 public:
  explicit Child(pid_t pid) : pid_(pid) {}
  ~Child() {
    if (pid_ <= 0) return;
    // Kill the group too: a descendant could keep stdout open past the deadline.
    kill(-pid_, SIGKILL);
    kill(pid_, SIGKILL);
    while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
    }
  }
  // 1 = success, 0 = still running, -1 = failed.
  int Check() {
    int status = 0;
    const auto result = waitpid(pid_, &status, WNOHANG);
    if (result == 0 || (result < 0 && errno == EINTR)) return 0;
    if (result < 0 && errno != ECHILD) return -1;
    pid_ = -1;
    return result > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 1 : -1;
  }

 private:
  pid_t pid_;
};

class FileActions {
 public:
  FileActions() : ok(posix_spawn_file_actions_init(&value) == 0) {}
  ~FileActions() {
    if (ok) posix_spawn_file_actions_destroy(&value);
  }
  posix_spawn_file_actions_t value{};
  const bool ok;
};
class SpawnAttributes {
 public:
  SpawnAttributes() : ok(posix_spawnattr_init(&value) == 0) {}
  ~SpawnAttributes() {
    if (ok) posix_spawnattr_destroy(&value);
  }
  posix_spawnattr_t value{};
  const bool ok;
};

std::string_view env(const char* name) {
  const char* value = std::getenv(name);
  return value ? value : "";
}

bool absolute_path(const std::filesystem::path& path) {
  return path.is_absolute() && path.native().find('\0') == std::string::npos;
}

std::filesystem::path executable() {
  // Do not search PATH, which may include the working directory. The override is an
  // explicit opt-in to executing a locally chosen program (also used by PTY tests).
  if (!env("NAI_CHAFA_PATH").empty()) return env("NAI_CHAFA_PATH");
  for (auto system_path : {"/usr/bin/chafa", "/usr/local/bin/chafa"}) {
    if (access(system_path, X_OK) == 0) return system_path;
  }
  std::filesystem::path home(env("HOME"));
  if (absolute_path(home)) return home / ".local/bin/chafa";
  return {};
}

bool dimensions_ok(int cols, int rows) {
  return cols > 0 && cols <= 512 && rows > 0 && rows <= 256;
}

bool is_png(int fd) {
  struct stat stat{};
  if (fstat(fd, &stat) != 0 || !S_ISREG(stat.st_mode) || stat.st_size < 33 ||
      static_cast<std::uint64_t>(stat.st_size) > max_input)
    return false;
  std::array<unsigned char, 24> prefix{};
  static constexpr std::array<unsigned char, 16> expected = {137, 80, 78, 71, 13,  10,  26,  10,
                                                             0,   0,  0,  13, 'I', 'H', 'D', 'R'};
  if (pread(fd, prefix.data(), prefix.size(), 0) != static_cast<ssize_t>(prefix.size()) ||
      !std::equal(expected.begin(), expected.end(), prefix.begin()))
    return false;
  auto u32 = [&](int offset) {
    std::uint32_t value = 0;
    for (int i = offset; i < offset + 4; ++i) value = (value << 8) | prefix[i];
    return value;
  };
  const auto w = u32(16), h = u32(20);
  return w > 0 && w <= 32768 && h > 0 && h <= 32768 &&
         static_cast<std::uint64_t>(w) * h <= 64ULL * 1024 * 1024;
}

std::optional<unsigned> decimal(std::string_view value, unsigned max) {
  if (value.empty() || value.size() > 10) return {};
  unsigned out = 0;
  auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
  if (ec != std::errc{} || end != value.data() + value.size() || out > max) return {};
  return out;
}

std::optional<unsigned> take_decimal(std::string_view& data, unsigned max) {
  const auto end = data.find_first_not_of("0123456789");
  auto out = decimal(data.substr(0, end), max);
  if (out) data.remove_prefix(std::min(end, data.size()));
  return out;
}

bool take(std::string_view& data, std::string_view prefix) {
  if (!data.starts_with(prefix)) return false;
  data.remove_prefix(prefix.size());
  return true;
}

// Strip only CR/LF and strictly recognized cursor navigation outside image frames.
// Reject other controls rather than finding/forwarding an apparent APC inside an OSC/DCS.
void discard_layout(std::string_view& input) {
  for (;;) {
    if (!input.empty() && (input.front() == '\r' || input.front() == '\n')) {
      input.remove_prefix(1);
      continue;
    }
    if (!input.starts_with("\x1b[")) return;
    auto cursor = input.substr(2);
    const auto end = cursor.find_first_not_of("0123456789;");
    if (end == std::string_view::npos || end > 16 ||
        std::string_view("ABCDEFGHf").find(cursor[end]) == std::string_view::npos)
      return;
    input.remove_prefix(end + 3);
  }
}

struct KittyHead {
  std::array<std::string_view, 128> keys{};
  bool Read(std::string_view input) {
    while (!input.empty()) {
      const auto comma = input.find(',');
      const auto field = input.substr(0, comma);
      if (field.size() < 3 || field[1] != '=' ||
          std::string_view("aftsvcrmqCi").find(field[0]) == std::string_view::npos)
        return false;
      const auto k = static_cast<unsigned char>(field[0]);
      if (!keys[k].empty()) return false;
      keys[k] = field.substr(2);
      if (comma == std::string_view::npos) return true;
      input.remove_prefix(comma + 1);
      if (input.empty()) return false;
    }
    return false;
  }
  std::string_view operator[](char c) const { return keys[static_cast<unsigned char>(c)]; }
};

int base64_index(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  return c == '+' ? 62 : c == '/' ? 63 : -1;
}

std::optional<unsigned> payload_size(std::string_view payload) {
  if (payload.size() > 4096 || payload.size() % 4 != 0) return {};
  unsigned padding = 0;
  if (payload.ends_with("=="))
    padding = 2;
  else if (payload.ends_with('='))
    padding = 1;
  const auto bare = payload.substr(0, payload.size() - padding);
  for (const auto c : bare)
    if (base64_index(c) < 0) return {};
  if (padding && (base64_index(bare.back()) & (padding == 2 ? 15 : 3))) return {};
  return payload.size() / 4 * 3 - padding;
}

std::uint32_t image_id() {
  // IDs are private to this application process; use a high-entropy nonzero value
  // rather than deleting the terminal's other applications' images or placements.
  static const auto value = [] {
    std::uint32_t n = 0;
    if (getrandom(&n, sizeof(n), GRND_NONBLOCK) != sizeof(n))
      n = static_cast<std::uint32_t>(getpid()) ^
          static_cast<std::uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return n | 0x80000000U;
  }();
  return value;
}

std::optional<Encoding> validate_kitty(std::string_view input, int cols, int rows) {
  Encoding result;
  const auto id = std::to_string(image_id());
  result.clear = std::string(kitty_start) + "a=d,d=I,i=" + id + ",q=2" + std::string(st);
  bool first = true, padded = false, finished = false;
  std::uint64_t received = 0, expected = 0;
  for (;;) {
    discard_layout(input);
    if (input.empty()) break;
    if (finished || !take(input, kitty_start)) return {};
    const auto end = input.find(st);
    if (end == std::string_view::npos || end > 4224) return {};
    const auto body = input.substr(0, end);
    input.remove_prefix(end + st.size());
    const auto sep = body.find(';');
    const auto head = body.substr(0, sep);
    const auto payload = sep == std::string_view::npos ? std::string_view{} : body.substr(sep + 1);
    KittyHead fields;
    if (!fields.Read(head)) return {};
    const auto more = fields['m'].empty() && first ? std::string_view("0") : fields['m'];
    if (more != "0" && more != "1") return {};
    if (first) {
      if (fields['a'] != "T" || (!fields['t'].empty() && fields['t'] != "d") ||
          (fields['f'] != "24" && fields['f'] != "32") ||
          (!fields['q'].empty() && !decimal(fields['q'], 2)) || !fields['i'].empty() ||
          (!fields['C'].empty() && !decimal(fields['C'], 1)))
        return {};
      const auto s = decimal(fields['s'], raster_edge), v = decimal(fields['v'], raster_edge),
                 c = decimal(fields['c'], cols), r = decimal(fields['r'], rows);
      if (!s || !*s || !v || !*v || !c || !*c || !r || !*r) return {};
      result.columns = static_cast<int>(*c);
      result.rows = static_cast<int>(*r);
      expected = static_cast<std::uint64_t>(*s) * *v * (fields['f'] == "32" ? 4 : 3);
      if (expected > max_output * 3 / 4) return {};
      result.bytes = std::string(kitty_start) + "a=T,t=d,f=" + std::string(fields['f']) +
                     ",s=" + std::to_string(*s) + ",v=" + std::to_string(*v) +
                     ",c=" + std::to_string(*c) + ",r=" + std::to_string(*r) + ",C=1,q=2,i=" + id +
                     ",m=";
    } else {
      if (head != "m=0" && head != "m=1") return {};
      if (more == "1" && payload.empty()) return {};
      result.bytes += kitty_start;
      result.bytes += "m=";
    }
    const auto decoded = payload_size(payload);
    if (!decoded || (padded && *decoded != 0)) return {};
    padded = padded || payload.ends_with('=');
    received += *decoded;
    if (received > expected) return {};
    result.bytes += more;
    if (!payload.empty()) {
      result.bytes += ';';
      result.bytes += payload;
    }
    result.bytes += st;
    finished = more == "0";
    first = false;
  }
  if (!finished || received != expected || expected == 0) return {};
  return result;
}

std::optional<std::pair<unsigned, unsigned>> validate_sixels(std::string_view body,
                                                             unsigned max_width,
                                                             unsigned max_height) {
  // Only square-pixel raster attributes, RGB color definitions, literal pixels,
  // bounded runs, intra-raster CR and sixel (6 pixel) row breaks are allowed.
  if (!take(body, "\"1;1;")) return {};
  const auto w = take_decimal(body, max_width);
  if (!w || !*w || !take(body, ";")) return {};
  const auto h = take_decimal(body, max_height);
  if (!h || !*h) return {};
  unsigned x = 0, y = 0;
  bool pixels = false;
  while (!body.empty()) {
    unsigned run = 1;
    if (take(body, "!")) {
      const auto n = take_decimal(body, *w);
      if (!n || !*n || body.empty() || body.front() < '?' || body.front() > '~') return {};
      run = *n;
    }
    if (body.front() >= '?' && body.front() <= '~') {
      const auto mask = body.front() - '?';
      if (x + run > *w || y >= *h || (y + 6 > *h && mask >= (1 << (*h - y)))) return {};
      x += run;
      pixels = true;
      body.remove_prefix(1);
    } else if (take(body, "$")) {
      x = 0;
    } else if (take(body, "-")) {
      x = 0;
      y += 6;
      if (y > (*h + 5) / 6 * 6) return {};
    } else if (take(body, "#")) {
      if (!take_decimal(body, 255)) return {};
      if (body.starts_with(';')) {
        if (!take(body, ";2;")) return {};
        for (int i = 0; i < 3; ++i) {
          if (!take_decimal(body, 100) || (i < 2 && !take(body, ";"))) return {};
        }
      }
    } else
      return {};
  }
  if (!pixels) return {};
  return std::pair{*w, *h};
}

std::optional<Encoding> validate_sixel(std::string_view input, unsigned width, unsigned height,
                                       unsigned cell_width, unsigned cell_height) {
  discard_layout(input);
  if (!take(input, sixel_start)) return {};
  // Transparent background, square-pixel / default aspect, zero horizontal grid.
  if (!take(input, "0;1;0q") && !take(input, "0;0;0q")) return {};
  const auto end = input.find(st);
  if (end == std::string_view::npos) return {};
  const auto dimensions = validate_sixels(input.substr(0, end), width, height);
  if (!dimensions) return {};
  auto rest = input.substr(end + st.size());
  discard_layout(rest);
  if (!rest.empty()) return {};
  return Encoding{
      std::string(sixel_start) + "0;1;0q" + std::string(input.substr(0, end)) + std::string(st),
      {},
      static_cast<int>((dimensions->first + cell_width - 1) / cell_width),
      static_cast<int>((dimensions->second + cell_height - 1) / cell_height)};
}

std::pair<int, int> cell_size(int cell_width, int cell_height) {
  if (cell_width > 0 && cell_height > 0) return {cell_width, cell_height};
  for (int fd : {STDOUT_FILENO, STDIN_FILENO}) {
    struct winsize size{};
    if (ioctl(fd, TIOCGWINSZ, &size) == 0 && size.ws_col && size.ws_row &&
        size.ws_xpixel >= size.ws_col && size.ws_ypixel >= size.ws_row)
      return {size.ws_xpixel / size.ws_col, size.ws_ypixel / size.ws_row};
  }
  // Some host terminals export zero pixel geometry. Explicit Sixel can still
  // use this conservative budget; automatic WT selection must be conservative.
  return {5, 10};
}
}  // namespace

NativePreference ParseNativeMode(std::string_view value) {
  if (value == "w3m") return NativePreference::W3m;
  if (value == "auto") return NativePreference::Auto;
  if (value == "blocks") return NativePreference::Blocks;
  if (value == "kitty") return NativePreference::Kitty;
  if (value == "sixel" || value == "sixels") return NativePreference::Sixel;
  throw std::invalid_argument("preview backend must be auto, blocks, kitty, sixel or w3m");
}

NativeMode ResolveNativeMode(NativePreference preference) {
  switch (preference) {
    case NativePreference::W3m:
    case NativePreference::Blocks:
      return NativeMode::Blocks;
    case NativePreference::Kitty:
      return NativeMode::Kitty;
    case NativePreference::Sixel:
      return NativeMode::Sixel;
    case NativePreference::Auto:
      break;
  }
  const auto term = env("TERM");
  if (!env("TMUX").empty() || !env("STY").empty() || term.starts_with("tmux") ||
      term.starts_with("screen") || !env("WT_SESSION").empty())
    return NativeMode::Blocks;
  if (term == "xterm-kitty" || !env("KITTY_WINDOW_ID").empty() || !env("KITTY_PID").empty())
    return NativeMode::Kitty;
  return NativeMode::Blocks;
}

std::optional<std::string> native_preview_detail::RunEncoderCommand(
    const std::filesystem::path& executable_path, std::span<const std::string> arguments,
    int image_fd, std::chrono::milliseconds deadline_time, std::size_t output_limit) {
  if (!absolute_path(executable_path) || deadline_time.count() <= 0 || output_limit == 0) return {};
  const Fd image(fcntl(image_fd, F_DUPFD_CLOEXEC, 4));
  if (!image) return {};
  int pipes[2];
  if (pipe2(pipes, O_CLOEXEC) != 0) return {};
  const Fd reader(pipes[0]);
  Fd writer(pipes[1]);
  Fd child_stdout(fcntl(writer.Get(), F_DUPFD_CLOEXEC, 4));
  if (!child_stdout || fcntl(reader.Get(), F_SETFL, O_NONBLOCK) != 0) return {};
  FileActions files;
  SpawnAttributes attributes;
  if (!files.ok || !attributes.ok ||
      posix_spawn_file_actions_addopen(&files.value, STDIN_FILENO, "/dev/null", O_RDONLY, 0) ||
      posix_spawn_file_actions_addopen(&files.value, STDERR_FILENO, "/dev/null", O_WRONLY, 0) ||
      posix_spawn_file_actions_adddup2(&files.value, child_stdout.Get(), STDOUT_FILENO) ||
      posix_spawn_file_actions_adddup2(&files.value, image.Get(), 3) ||
      posix_spawn_file_actions_addclosefrom_np(&files.value, 4))
    return {};
  sigset_t mask;
  sigemptyset(&mask);
  if (posix_spawnattr_setsigmask(&attributes.value, &mask) ||
      posix_spawnattr_setpgroup(&attributes.value, 0) ||
      posix_spawnattr_setflags(&attributes.value, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP))
    return {};
  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(executable_path.c_str()));
  for (const auto& arg : arguments) {
    if (arg.find('\0') != std::string::npos) return {};
    argv.push_back(const_cast<char*>(arg.c_str()));
  }
  argv.push_back(nullptr);
  char path[] = "PATH=/usr/bin:/bin", locale[] = "LC_ALL=C", term[] = "TERM=xterm-256color";
  char* envp[] = {path, locale, term, nullptr};
  const auto deadline = std::chrono::steady_clock::now() + deadline_time;
  pid_t pid = -1;
  if (posix_spawn(&pid, executable_path.c_str(), &files.value, &attributes.value, argv.data(),
                  envp))
    return {};
  Child child(pid);
  // Close both parent-side write descriptors to allow EOF when the child closes output.
  writer.Reset();
  child_stdout.Reset();
  bool eof = false;
  std::array<char, 8192> buffer{};
  std::string output;
  for (;;) {
    const auto remaining =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())
            .count();
    if (remaining <= 0) return {};
    if (eof) {
      const auto done = child.Check();
      if (done == 1) return output;
      if (done < 0) return {};
      poll(nullptr, 0, static_cast<int>(std::min<std::int64_t>(remaining, 10)));
      continue;
    }
    const auto sent = read(reader.Get(), buffer.data(), buffer.size());
    if (sent > 0) {
      if (static_cast<std::size_t>(sent) > output_limit - output.size()) return {};
      output.append(buffer.data(), static_cast<std::size_t>(sent));
    } else if (sent == 0)
      eof = true;
    else if (errno == EAGAIN || errno == EWOULDBLOCK) {
      pollfd poll_fd{reader.Get(), POLLIN, 0};
      const auto wait = poll(&poll_fd, 1, static_cast<int>(std::min<std::int64_t>(remaining, 50)));
      if ((wait < 0 && errno != EINTR) || (wait > 0 && (poll_fd.revents & POLLNVAL))) return {};
    } else if (errno != EINTR)
      return {};
  }
}

std::optional<Encoding> native_preview_detail::ValidateEncoding(std::string_view output,
                                                                NativeMode mode, int cols, int rows,
                                                                int cell_width, int cell_height) {
  if (output.empty() || output.size() > max_output || !dimensions_ok(cols, rows)) return {};
  if (mode == NativeMode::Kitty) return validate_kitty(output, cols, rows);
  if (mode == NativeMode::Sixel && cell_width > 0 && cell_width <= 256 && cell_height > 0 &&
      cell_height <= 256)
    return validate_sixel(output, std::min(raster_edge, cols * cell_width),
                          std::min(raster_edge, rows * cell_height), cell_width, cell_height);
  return {};
}

std::optional<Encoding> EncodeNativePng(const std::filesystem::path& path, NativeMode mode,
                                        int cols, int rows, int cell_width_px, int cell_height_px) {
  if (mode == NativeMode::Blocks || !dimensions_ok(cols, rows) || !absolute_path(path) ||
      (path.extension() != ".png" && path.extension() != ".PNG"))
    return {};
  const auto program = executable();
  if (!absolute_path(program)) return {};
  // Open first, then validate and share the already-open fd. No path re-open by child.
  // O_NONBLOCK makes a malicious FIFO at this name cheap to reject before spawning.
  const Fd image(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
  if (!image || !is_png(image.Get())) return {};
  const auto [cell_width, cell_height] = cell_size(cell_width_px, cell_height_px);
  int encoder_cols = cols, encoder_rows = rows;
  if (mode == NativeMode::Sixel) {
    if (cell_width > 256 || cell_height > 256) return {};
    // With probing off Chafa 1.18.x assumes 10x20 pixels/cell. Fit the real rectangle
    // inside this synthetic grid, then separately validate the returned pixel raster.
    encoder_cols = std::min(raster_edge, cols * cell_width) / chafa_cell_width;
    encoder_rows = std::min(raster_edge, rows * cell_height) / chafa_cell_height;
    if (encoder_cols == 0 || encoder_rows == 0) return {};
  }
  const std::vector<std::string> args{
      mode == NativeMode::Kitty ? "--format=kitty" : "--format=sixels",
      "--size=" + std::to_string(encoder_cols) + "x" + std::to_string(encoder_rows),
      "--animate=off",
      "--probe=off",
      "--passthrough=none",
      "--relative=off",
      "--exact-size=off",
      "--threads=2",
      "--polite=on",
      "--scale=max",
      "--",
      "/proc/self/fd/3"};
  auto output =
      native_preview_detail::RunEncoderCommand(program, args, image.Get(), timeout, max_output);
  if (!output) return {};
  return native_preview_detail::ValidateEncoding(*output, mode, cols, rows, cell_width,
                                                 cell_height);
}
}  // namespace nai
