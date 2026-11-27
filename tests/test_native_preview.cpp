#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>

#include "nai/native_preview.hpp"

namespace {
using namespace nai;
using namespace nai::native_preview_detail;
using namespace std::chrono_literals;
constexpr std::string_view kitty =
    "\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1,m=1,q=2\x1b\\"
    "\x1b_Gm=1;AAAAAA==\x1b\\\x1b_Gm=0\x1b\\";
constexpr std::string_view sixel = "\x1bP0;1;0q\"1;1;1;6#0;2;100;0;0#0~\x1b\\";
constexpr std::array<unsigned char, 68> png = {
    0x89, 0x50, 0x4e, 0x47, 0xd,  0xa,  0x1a, 0xa,  0,    0,    0,    0xd,  0x49, 0x48,
    0x44, 0x52, 0,    0,    0,    1,    0,    0,    0,    1,    8,    4,    0,    0,
    0,    0xb5, 0x1c, 0xc,  2,    0,    0,    0,    0xb,  0x49, 0x44, 0x41, 0x54, 0x78,
    0xda, 0x63, 0x64, 0xf8, 0xf,  0,    1,    5,    1,    1,    0x27, 0x18, 0xe3, 0x66,
    0,    0,    0,    0,    0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};

void check(bool ok, const char* what) {
  if (!ok) throw std::runtime_error(what);
}
void put(std::string_view bytes) {
  while (!bytes.empty()) {
    const auto n = write(STDOUT_FILENO, bytes.data(), bytes.size());
    if (n <= 0) _exit(42);
    bytes.remove_prefix(n);
  }
}
int fake(int argc, char** argv) {
  // No arbitrary environment or inherited application descriptors should cross exec.
  if (std::getenv("NAI_API_KEY") || std::getenv("NAI_CHAFA_PATH") || std::getenv("API_TOKEN") ||
      std::getenv("LD_PRELOAD") || std::getenv("HOME") || fcntl(9, F_GETFD) != -1)
    return 2;
  char b = 0;
  if (pread(3, &b, 1, 0) != 1 || static_cast<unsigned char>(b) != png.front()) return 3;
  const auto mode = std::string_view(argv[1]);
  if (mode == "--mock-descendant") {
    if (fork() != 0) return 0;
    std::this_thread::sleep_for(10s);
    return 0;
  }
  if (mode == "--mock-hung") {
    close(STDOUT_FILENO);
    std::this_thread::sleep_for(10s);
    return 0;
  }
  if (mode == "--mock-flood") {
    for (;;) put("a substantial row of input should never escape the output cap\n");
  }
  if (mode == "--mock-fail") {
    put(kitty);
    return 9;
  }
  // Confirm image is passed by fd, not its original path, and shell meta characters are not args.
  if (mode.starts_with("--format=") &&
      (argc < 5 || std::string_view(argv[argc - 1]) != "/proc/self/fd/3"))
    return 4;
  if (mode == "--format=sixels")
    put(sixel);
  else if (mode == "--format=kitty" || mode == "--mock-ok") {
    put("\x1b[3;6H");
    put(kitty);
  } else
    return 5;
  put("\r\n");
  std::cerr << "stderr (must be discarded)\n";
  return 0;
}
void validation() {
  const auto k =
      ValidateEncoding("\x1b[2C\r" + std::string(kitty) + "\x1b[7A\n", NativeMode::Kitty, 2, 2);
  check(k && k->bytes.starts_with("\x1b_Ga=T,t=d,f=32,s=1,v=1,c=1,r=1,C=1,q=2,i="),
        "Kitty sanitized");
  check(k->columns == 1 && k->rows == 1, "Kitty cell footprint");
  const auto start = k->bytes.find(",i=") + 3;
  const auto id = k->bytes.substr(start, k->bytes.find(',', start) - start);
  check(k->clear == "\x1b_Ga=d,d=I,i=" + id + ",q=2\x1b\\", "delete only the application's image");
  check(ValidateEncoding("\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1;AAAAAA==\x1b\\", NativeMode::Kitty, 1, 1)
            .has_value(),
        "unchunked Kitty");
  for (const auto& bad :
       {std::string("\x1b]52;c;") + std::string(kitty), std::string(kitty) + "\x1b[2J",
        std::string(kitty) + "TEXT", std::string(kitty) + std::string(kitty),
        std::string(kitty.substr(0, kitty.size() - 1)),
        std::string("\x1b_Ga=T,t=f,f=32,s=1,v=1,c=1,r=1;AAAAAA==\x1b\\"),
        std::string("\x1b_Ga=T,f=32,s=1,v=1,c=3,r=1;AAAAAA==\x1b\\"),
        std::string("\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1,q=2,q=0;AAAAAA==\x1b\\"),
        std::string("\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1;AAAA\x1b\\"),
        std::string("\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1;AAAAAB==\x1b\\"),
        std::string("\x1b_Ga=d,d=A\x1b\\"),
        std::string("\x1b_Ga=T,f=32,s=1,v=1,c=1,r=1;AAAA\x1b]52;c;x\x1b\\")}) {
    check(!ValidateEncoding(bad, NativeMode::Kitty, 2, 2), "reject unsafe Kitty output");
  }
  const auto s = ValidateEncoding(std::string(sixel) + "\r\n", NativeMode::Sixel, 1, 1);
  check(s && s->bytes == sixel && s->clear.empty() && s->columns == 1 && s->rows == 1,
        "Sixel grammar and no global clear");
  for (const auto& bad :
       {std::string(sixel) + "\x1b[2J", std::string(sixel) + std::string(sixel),
        std::string(sixel.substr(0, sixel.size() - 1)), std::string("\x1bP0;1;0q\"1;1;6;6~\x1b\\"),
        std::string("\x1bP0;1;0q\"1;1;1;6!4294967295~\x1b\\"),
        std::string("\x1bP0;1;0q\"1;1;1;6~-~\x1b\\"),
        std::string("\x1bP0;1;0q\"1;1;1;6#9999~\x1b\\"),
        std::string("\x1bP0;1;0q\"1;1;1;6\x1b]52;c;x\x1b\\")})
    check(!ValidateEncoding(bad, NativeMode::Sixel, 1, 1), "reject unsafe Sixel output");
}
}  // namespace

int main(int argc, char** argv) {
  if (argc > 1 && std::string_view(argv[1]).starts_with("--moc")) return fake(argc, argv);
  if (argc > 1 && std::string_view(argv[1]).starts_with("--format=")) return fake(argc, argv);
  try {
    validation();
    unsetenv("WT_SESSION");
    unsetenv("STY");
    unsetenv("TMUX");
    setenv("TERM", "xterm-kitty", 1);
    check(ResolveNativeMode(ParseNativeMode("auto")) == NativeMode::Kitty, "auto detects Kitty");
    setenv("TMUX", "test", 1);
    check(ResolveNativeMode(ParseNativeMode("auto")) == NativeMode::Blocks, "auto avoids tmux");
    unsetenv("TMUX");
    setenv("WT_SESSION", "test", 1);
    check(ResolveNativeMode(ParseNativeMode("auto")) == NativeMode::Blocks, "auto conservative WT");
    check(ResolveNativeMode(ParseNativeMode("sixel")) == NativeMode::Sixel, "explicit Sixel");
    bool invalid = false;
    try {
      ParseNativeMode("sixel;exit");
    } catch (const std::invalid_argument&) {
      invalid = true;
    }
    check(invalid, "reject unknown mode");
    char dirname[] = "/tmp/nai-native-XXXXXX";
    check(mkdtemp(dirname) != nullptr, "make fixture directory");
    struct Cleanup {
      std::filesystem::path dir;
      ~Cleanup() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
      }
    } cleanup{dirname};
    const auto path = cleanup.dir / "strange ; filename.png";
    {
      std::ofstream fixture(path, std::ios::binary);
      fixture.write(reinterpret_cast<const char*>(png.data()), png.size());
      check(fixture.good(), "write fixture");
    }
    if (argc == 2 && std::string_view(argv[1]) == "--real") {
      check(EncodeNativePng(path, NativeMode::Kitty, 10, 6, 10, 20).has_value(),
            "real Chafa Kitty");
      check(EncodeNativePng(path, NativeMode::Sixel, 10, 6, 10, 20).has_value(),
            "real Chafa Sixel");
      std::cout << "Real Chafa encodings: PASS\n";
      return 0;
    }
    setenv("NAI_API_KEY", "never-share", 1);
    setenv("API_TOKEN", "never-share", 1);
    setenv("NAI_CHAFA_PATH", "/proc/self/exe", 1);
    check(EncodeNativePng(path, NativeMode::Kitty, 10, 6).has_value(), "mock Chafa Kitty");
    check(EncodeNativePng(path, NativeMode::Sixel, 10, 6).has_value(), "mock Chafa Sixel");
    check(!EncodeNativePng(path.filename(), NativeMode::Kitty, 10, 6), "reject relative PNG");
    std::filesystem::create_symlink(path, cleanup.dir / "link.png");
    check(!EncodeNativePng(cleanup.dir / "link.png", NativeMode::Kitty, 10, 6),
          "reject symlink PNG");
    check(mkfifo((cleanup.dir / "pipe.png").c_str(), 0600) == 0, "create FIFO");
    check(!EncodeNativePng(cleanup.dir / "pipe.png", NativeMode::Kitty, 10, 6), "reject FIFO PNG");
    std::ofstream(cleanup.dir / "not.png") << "\x1b]52;c;unsafe";
    check(!EncodeNativePng(cleanup.dir / "not.png", NativeMode::Kitty, 10, 6), "reject false PNG");
    setenv("NAI_CHAFA_PATH", "relative-program", 1);
    check(!EncodeNativePng(path, NativeMode::Kitty, 10, 6), "reject relative program override");
    setenv("NAI_CHAFA_PATH", (cleanup.dir / "missing").c_str(), 1);
    check(!EncodeNativePng(path, NativeMode::Kitty, 10, 6), "missing encoder falls back");
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    check(fd >= 0, "open mock fixture");
    check(fcntl(fd, F_DUPFD, 9) == 9, "reserve a non-cloexec parent descriptor");
    const auto mock = [&](std::string arg, std::size_t cap, std::chrono::milliseconds delay) {
      return RunEncoderCommand("/proc/self/exe", std::array{arg}, fd, delay, cap);
    };
    const auto bytes = mock("--mock-ok", 4096, 1s);
    check(bytes && ValidateEncoding(*bytes, NativeMode::Kitty, 1, 1),
          "capture stdout only with clean child environment and descriptors");
    check(!mock("--mock-flood", 2048, 1s), "output cap");
    check(!mock("--mock-fail", 4096, 1s), "nonzero exit rejected");
    const auto start = std::chrono::steady_clock::now();
    check(!mock("--mock-hung", 4096, 80ms), "timeout even when pipe reaches EOF");
    check(!mock("--mock-descendant", 4096, 80ms), "timeout with a descendant holding pipe");
    check(std::chrono::steady_clock::now() - start < 2s, "wall-clock timeout bounded");
    close(9);
    close(fd);
    std::cout << "Native graphics and bounded encoder: PASS\n";
    return 0;
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
