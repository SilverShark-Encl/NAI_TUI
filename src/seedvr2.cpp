#include "nai/seedvr2.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <vector>

#include "nai/core.hpp"
extern char** environ;
namespace nai {
struct Seedvr2::Process {
  pid_t pid = -1;
  int input = -1, output = -1;
  std::string key, pending;
  std::filesystem::path log;
  ~Process() {
    if (input >= 0) close(input);
    if (output >= 0) close(output);
    if (pid > 0) {
      kill(-pid, SIGKILL);
      kill(pid, SIGKILL);
      while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
      }
    }
  }
};
Seedvr2::Seedvr2() = default;
Seedvr2::~Seedvr2() = default;
void Seedvr2::Release() { process_.reset(); }
nlohmann::json Seedvr2::Upscale(const Seedvr2Options& options, const std::filesystem::path& input,
                                const std::filesystem::path& output, std::atomic_bool& cancel,
                                const std::function<void(std::string)>& progress) {
  if (options.backend != "xpu" && options.backend != "vulkan")
    throw std::runtime_error("SeedVR2 backend must be xpu or vulkan");
  if (options.scale < 1 || options.scale > 8 || options.seed < 0 || options.seed > 4294967295LL)
    throw std::runtime_error("SeedVR2 scale: 1..8 integer; seed: 0..4294967295");
  const auto source = std::filesystem::absolute(input);
  const auto target = std::filesystem::absolute(output);
  if (source == target || std::filesystem::exists(target))
    throw std::runtime_error("SeedVR2 output must be a new file");
  std::ifstream png(source, std::ios::binary);
  unsigned char header[24]{};
  if (!png.read(reinterpret_cast<char*>(header), sizeof(header)) ||
      std::string(reinterpret_cast<char*>(header), 8) != std::string("\x89PNG\r\n\x1a\n", 8))
    throw std::runtime_error("SeedVR2 input must be PNG");
  auto number = [&](int at) {
    unsigned n = 0;
    for (int i = 0; i < 4; ++i) n = (n << 8) | header[at + i];
    return n;
  };
  const auto width = number(16), height = number(20);
  if (!width || !height ||
      static_cast<std::uint64_t>(width) * height * options.scale * options.scale > 16777216)
    throw std::runtime_error("SeedVR2 output area must be at most 16 megapixels");
  const auto model = std::filesystem::absolute(options.models / options.model);
  const auto vae = std::filesystem::absolute(options.models / options.vae);
  if (!std::filesystem::is_regular_file(model) || !std::filesystem::is_regular_file(vae))
    throw std::runtime_error("SeedVR2 model or VAE missing in " + options.models.string());
  const auto system = application_data_root() / "System";
  const auto environment = system / "Seedvr2";
  const auto script = environment / "worker.py";
  auto python = environment / "python/bin/python3.13";
  if (options.backend == "vulkan") python = "/usr/bin/python3";
  if (!std::filesystem::is_regular_file(script) || access(python.c_str(), X_OK) != 0)
    throw std::runtime_error("SeedVR2 local Python/worker missing in .Data/System/Seedvr2");
  auto cli = environment / "bin/sd-cli";
  if (options.backend == "vulkan" && access(cli.c_str(), X_OK) != 0)
    throw std::runtime_error("Vulkan sd-cli missing; run tools/build_seedvr2.sh");
  const auto key = options.backend;
  std::filesystem::create_directories(target.parent_path());
  if (!process_ || process_->key != key) {
    Release();
    auto child = std::make_unique<Process>();
    child->key = key;
    int request[2], response[2];
    if (pipe2(request, O_CLOEXEC)) throw std::runtime_error("SeedVR2 pipe failed");
    if (pipe2(response, O_CLOEXEC)) {
      close(request[0]);
      close(request[1]);
      throw std::runtime_error("SeedVR2 pipe failed");
    }
    posix_spawn_file_actions_t files;
    posix_spawn_file_actions_init(&files);
    posix_spawn_file_actions_adddup2(&files, request[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&files, response[1], STDOUT_FILENO);
    auto log = target.parent_path() / "seedvr2.log";
    child->log = log;
    posix_spawn_file_actions_addopen(&files, STDERR_FILENO, log.c_str(),
                                     O_WRONLY | O_CREAT | O_APPEND, 0600);
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setpgroup(&attributes, 0);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    std::vector<std::string> args = {python.string(),      script.string(), "--environment",
                                     environment.string(), "--backend",     options.backend,
                                     "--vulkan-cli",       cli.string()};
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    std::vector<std::string> environment;
    for (char** entry = environ; *entry; ++entry)
      if (!std::string_view(*entry).starts_with("NAI_API_KEY=")) environment.emplace_back(*entry);
    std::vector<char*> env;
    for (auto& entry : environment) env.push_back(entry.data());
    env.push_back(nullptr);
    const auto error =
        posix_spawn(&child->pid, python.c_str(), &files, &attributes, argv.data(), env.data());
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attributes);
    close(request[0]);
    close(response[1]);
    child->input = request[1];
    child->output = response[0];
    if (error) {
      child->pid = -1;
      throw std::runtime_error("Cannot start SeedVR2 worker");
    }
    process_ = std::move(child);
  }
  nlohmann::json job = {{"input", source.string()}, {"output", target.string()},
                        {"model", model.string()},  {"vae", vae.string()},
                        {"scale", options.scale},   {"seed", options.seed},
                        {"device", options.device}};
  auto command = job.dump() + "\n";
  sigset_t mask, old;
  sigemptyset(&mask);
  sigaddset(&mask, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &mask, &old);
  const bool sent = write(process_->input, command.data(), command.size()) ==
                    static_cast<ssize_t>(command.size());
  timespec zero{};
  if (!sigismember(&old, SIGPIPE)) sigtimedwait(&mask, nullptr, &zero);
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  try {
    if (!sent) throw std::runtime_error("SeedVR2 worker disconnected");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::hours(1);
    for (;;) {
      if (cancel.load()) throw std::runtime_error("SeedVR2 cancelled");
      if (std::chrono::steady_clock::now() > deadline)
        throw std::runtime_error("SeedVR2 timed out");
      const auto newline = process_->pending.find('\n');
      if (newline != std::string::npos) {
        auto value = nlohmann::json::parse(process_->pending.substr(0, newline));
        process_->pending.erase(0, newline + 1);
        if (value.contains("stage")) {
          if (progress) progress(value.at("stage"));
          continue;
        }
        if (!value.value("ok", false))
          throw std::runtime_error(value.value("error", "SeedVR2 failed"));
        if (!std::filesystem::is_regular_file(target))
          throw std::runtime_error("SeedVR2 returned no image");
        std::ifstream generated(target, std::ios::binary);
        unsigned char result_header[24]{};
        if (!generated.read(reinterpret_cast<char*>(result_header), sizeof(result_header)) ||
            std::string(reinterpret_cast<char*>(result_header), 8) !=
                std::string("\x89PNG\r\n\x1a\n", 8))
          throw std::runtime_error("SeedVR2 output is not PNG");
        auto dimension = [&](int at) {
          unsigned n = 0;
          for (int i = 0; i < 4; ++i) n = (n << 8) | result_header[at + i];
          return n;
        };
        if (dimension(16) != width * options.scale || dimension(20) != height * options.scale)
          throw std::runtime_error("SeedVR2 returned unexpected output dimensions");
        value["log"] = process_->log.string();
        std::ofstream metadata(target.parent_path() / "seedvr2.json");
        value["request"] = job;
        metadata << value.dump(2) << '\n';
        metadata.close();
        if (!metadata) throw std::runtime_error("Cannot save SeedVR2 metadata");
        return value;
      }
      pollfd fd{process_->output, POLLIN, 0};
      if (poll(&fd, 1, 100) < 0) {
        if (errno == EINTR) continue;
        throw std::runtime_error("SeedVR2 poll failed");
      }
      if (fd.revents & (POLLIN | POLLHUP)) {
        char bytes[4096];
        const auto count = read(process_->output, bytes, sizeof(bytes));
        if (count <= 0) throw std::runtime_error("SeedVR2 worker exited; see seedvr2.log");
        process_->pending.append(bytes, count);
        if (process_->pending.size() > 65536)
          throw std::runtime_error("Invalid SeedVR2 worker reply");
      }
    }
  } catch (...) {
    Release();
    std::error_code ignored;
    std::filesystem::remove(target, ignored);
    std::filesystem::remove(target.parent_path() / (target.stem().string() + "-clean.png"),
                            ignored);
    throw;
  }
}
}  // namespace nai
