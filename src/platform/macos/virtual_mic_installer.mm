/**
 * @file src/platform/macos/virtual_mic_installer.mm
 * @brief Definitions for installing and uninstalling the macOS virtual microphone plugin.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <utility>
#include <vector>

// platform includes
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#import <Foundation/Foundation.h>

// local includes
#include "src/logging.h"
#include "src/platform/macos/virtual_mic_ids.h"
#include "src/platform/macos/virtual_mic_installer.h"

extern char **environ;

namespace platf::vmic {
  using namespace std::literals;

  namespace {
    constexpr int kUserCancelled = -128;
    constexpr std::size_t kMaxStderr = 16 * 1024;
    constexpr std::size_t kMaxErrorDetail = 512;
    constexpr auto kReadyPollInterval = 100ms;
    constexpr auto kTerminateGrace = 2s;

    std::string trimmed(std::string_view text) {
      const auto first = text.find_first_not_of(" \t\r\n");
      if (first == std::string_view::npos) {
        return {};
      }
      const auto last = text.find_last_not_of(" \t\r\n");
      auto out = std::string {text.substr(first, last - first + 1)};
      if (out.size() > kMaxErrorDetail) {
        out.resize(kMaxErrorDetail);
      }
      return out;
    }

    /**
     * @brief Close a file descriptor on scope exit.
     */
    struct fd_t {
      int fd = -1;

      ~fd_t() {
        reset();
      }

      void reset() {
        if (fd >= 0) {
          ::close(fd);
          fd = -1;
        }
      }
    };

    /**
     * @brief Non-blocking reap of the child. Returns true once it has exited.
     */
    bool try_reap(pid_t pid, int &status) {
      for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
          return true;
        }
        if (r == -1 && errno == EINTR) {
          continue;
        }
        if (r == -1) {
          // ECHILD: already reaped elsewhere; treat as gone.
          status = 0;
          return true;
        }
        return false;
      }
    }

    void drain(int fd, std::string &out) {
      std::array<char, 4096> buffer;
      for (;;) {
        const ssize_t n = ::read(fd, buffer.data(), buffer.size());
        if (n > 0) {
          if (out.size() < kMaxStderr) {
            out.append(buffer.data(), std::min<std::size_t>(static_cast<std::size_t>(n), kMaxStderr - out.size()));
          }
          continue;
        }
        if (n == -1 && errno == EINTR) {
          continue;
        }
        return;
      }
    }

    /**
     * @brief SIGTERM the osascript process group, then SIGKILL after a grace period, and always reap.
     */
    void terminate_and_reap(pid_t pid, int &status) {
      // Root-owned descendants (the privileged shell) reject our signals with EPERM; only our own processes are affected.
      ::kill(-pid, SIGTERM);
      const auto deadline = std::chrono::steady_clock::now() + kTerminateGrace;
      while (std::chrono::steady_clock::now() < deadline) {
        if (try_reap(pid, status)) {
          return;
        }
        ::poll(nullptr, 0, 20);
      }
      ::kill(-pid, SIGKILL);
      while (::waitpid(pid, &status, 0) == -1 && errno == EINTR) {}
    }

    /**
     * @brief Run AppleScript with osascript via posix_spawn, never through a shell.
     */
    privileged_result run_osascript(const std::string &shell_cmd, std::chrono::seconds timeout, std::stop_token stop) {
      const std::string script = privileged_applescript(shell_cmd);

      std::array<int, 2> pipe_fds {-1, -1};
      if (::pipe(pipe_fds.data()) != 0) {
        return {-1, false, "Failed to create a pipe for osascript."};
      }
      fd_t read_end {pipe_fds[0]};
      fd_t write_end {pipe_fds[1]};
      ::fcntl(read_end.fd, F_SETFD, FD_CLOEXEC);
      ::fcntl(write_end.fd, F_SETFD, FD_CLOEXEC);
      ::fcntl(read_end.fd, F_SETFL, ::fcntl(read_end.fd, F_GETFL) | O_NONBLOCK);

      posix_spawn_file_actions_t actions;
      posix_spawn_file_actions_init(&actions);
      posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
      posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
      posix_spawn_file_actions_adddup2(&actions, write_end.fd, STDERR_FILENO);

      posix_spawnattr_t attr;
      posix_spawnattr_init(&attr);
      // Own process group so a timeout can signal osascript and anything it spawned as us.
      posix_spawnattr_setpgroup(&attr, 0);
      sigset_t no_signals;
      sigemptyset(&no_signals);
      posix_spawnattr_setsigmask(&attr, &no_signals);
      sigset_t default_signals;
      sigemptyset(&default_signals);
      sigaddset(&default_signals, SIGPIPE);
      sigaddset(&default_signals, SIGTERM);
      sigaddset(&default_signals, SIGINT);
      sigaddset(&default_signals, SIGHUP);
      posix_spawnattr_setsigdefault(&attr, &default_signals);
      posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_CLOEXEC_DEFAULT);

      std::string arg0 = "/usr/bin/osascript";
      std::string arg1 = "-e";
      std::string arg2 = script;
      std::array<char *, 4> argv {arg0.data(), arg1.data(), arg2.data(), nullptr};

      pid_t pid = -1;
      const int spawn_error = ::posix_spawn(&pid, arg0.c_str(), &actions, &attr, argv.data(), environ);
      posix_spawn_file_actions_destroy(&actions);
      posix_spawnattr_destroy(&attr);
      write_end.reset();
      if (spawn_error != 0) {
        return {-1, false, "Failed to start osascript: "s + std::strerror(spawn_error)};
      }

      std::string stderr_text;
      int status = 0;
      bool killed = false;
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      for (;;) {
        pollfd pfd {read_end.fd, POLLIN, 0};
        const int ready = ::poll(read_end.fd >= 0 ? &pfd : nullptr, read_end.fd >= 0 ? 1 : 0, 50);
        if (ready > 0) {
          if (pfd.revents & POLLIN) {
            drain(read_end.fd, stderr_text);
          }
          if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL) && !(pfd.revents & POLLIN)) {
            read_end.reset();
          }
        }
        if (try_reap(pid, status)) {
          break;
        }
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
          terminate_and_reap(pid, status);
          killed = true;
          break;
        }
      }
      if (read_end.fd >= 0) {
        drain(read_end.fd, stderr_text);
      }

      if (killed) {
        return {-1, true, std::move(stderr_text)};
      }
      int exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      // osascript reports a dismissed authorization prompt as AppleScript error -128 and exits 1.
      if (stderr_text.find("(-128)") != std::string::npos) {
        exit_code = kUserCancelled;
      }
      return {exit_code, false, std::move(stderr_text)};
    }

    std::filesystem::path bundled_plugin_path() {
      @autoreleasepool {
        NSString *resources = [[NSBundle mainBundle] resourcePath];
        if (resources == nil) {
          return {};
        }
        return std::filesystem::path([resources fileSystemRepresentation]) / SUNSHINE_VMIC_BUNDLE_NAME;
      }
    }
  }  // namespace

  std::filesystem::path installed_plugin_path() {
    return std::filesystem::path(SUNSHINE_VMIC_INSTALL_DIR) / SUNSHINE_VMIC_BUNDLE_NAME;
  }

  std::string shell_quote(std::string_view text) {
    std::string out = "'";
    for (const char c : text) {
      if (c == '\'') {
        out += "'\\''";
      } else {
        out += c;
      }
    }
    out += '\'';
    return out;
  }

  std::string applescript_quote(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
      if (c == '\\' || c == '"') {
        out += '\\';
      }
      out += c;
    }
    out += '"';
    return out;
  }

  std::string install_command(const std::filesystem::path &source, const std::filesystem::path &dest) {
    const auto src = shell_quote(source.string());
    const auto dir = shell_quote(dest.parent_path().string());
    const auto dst = shell_quote(dest.string());
    const auto tmp = shell_quote(dest.string() + ".tmp");
    const auto old = shell_quote(dest.string() + ".old");
    const auto cleanup = "/bin/rm -rf " + tmp;

    // Copy and fix ownership on <dest>.tmp, then swap it in with renames on the same volume, so <dest> is
    // never a partial copy. A failed final rename restores the previous bundle. coreaudiod is relaunched by launchd.
    std::string cmd;
    cmd += "/bin/mkdir -p " + dir;
    cmd += " && /bin/rm -rf " + tmp + " " + old;
    cmd += " && /usr/bin/ditto " + src + " " + tmp;
    cmd += " && /usr/sbin/chown -R root:wheel " + tmp;
    cmd += " && /bin/chmod -R go-w " + tmp;
    cmd += " || { " + cleanup + "; exit 1; }; ";
    cmd += "if [ -e " + dst + " ]; then /bin/mv " + dst + " " + old + " || { " + cleanup + "; exit 1; }; fi; ";
    cmd += "/bin/mv " + tmp + " " + dst + " || { if [ -e " + old + " ]; then /bin/mv " + old + " " + dst + "; fi; " + cleanup + "; exit 1; }; ";
    cmd += "/bin/rm -rf " + old + "; ";
    cmd += "/usr/bin/killall coreaudiod; exit 0";
    return cmd;
  }

  std::string uninstall_command(const std::filesystem::path &dest) {
    const auto dst = shell_quote(dest.string());
    const auto tmp = shell_quote(dest.string() + ".tmp");
    const auto old = shell_quote(dest.string() + ".old");
    return "/bin/rm -rf " + dst + " " + tmp + " " + old + " || exit 1; /usr/bin/killall coreaudiod; exit 0";
  }

  std::string privileged_applescript(const std::string &shell_cmd) {
    return "do shell script " + applescript_quote(shell_cmd) + " with administrator privileges";
  }

  std::string_view job_name(job_e job) {
    switch (job) {
      case job_e::installing:
        return "installing";
      case job_e::uninstalling:
        return "uninstalling";
      case job_e::idle:
        break;
    }
    return "idle";
  }

  std::string_view status_name(virtual_mic_status_e status) {
    switch (status) {
      case virtual_mic_status_e::installed_not_loaded:
        return "installed_not_loaded";
      case virtual_mic_status_e::ready:
        return "ready";
      case virtual_mic_status_e::unsupported:
        return "unsupported";
      case virtual_mic_status_e::not_installed:
        break;
    }
    return "not_installed";
  }

  installer_t::installer_t(
    std::filesystem::path bundled_plugin,
    privileged_runner runner,
    std::function<virtual_mic_status_e()> status_fn,
    std::chrono::seconds privileged_timeout,
    std::chrono::milliseconds ready_timeout
  ):
      bundled_plugin_ {std::move(bundled_plugin)},
      runner_ {std::move(runner)},
      status_fn_ {std::move(status_fn)},
      privileged_timeout_ {privileged_timeout},
      ready_timeout_ {ready_timeout} {}

  installer_t::~installer_t() {
    // jthread requests stop and joins; the runner and readiness poll both honour the stop token.
    std::jthread worker;
    {
      std::lock_guard lock {mutex_};
      worker = std::move(worker_);
    }
  }

  bool installer_t::begin_install() {
    return begin(job_e::installing);
  }

  bool installer_t::begin_uninstall() {
    return begin(job_e::uninstalling);
  }

  bool installer_t::begin(job_e job) {
    std::jthread previous;
    {
      std::lock_guard lock {mutex_};
      if (job_ != job_e::idle) {
        return false;
      }
      job_ = job;
      last_error_.reset();
      previous = std::move(worker_);
    }
    // The previous worker has already published idle and is only returning; joining is immediate.
    previous = {};

    std::lock_guard lock {mutex_};
    worker_ = std::jthread([this, job](std::stop_token stop) {
      if (job == job_e::installing) {
        run_install(stop);
      } else {
        run_uninstall(stop);
      }
    });
    return true;
  }

  job_e installer_t::job() const {
    std::lock_guard lock {mutex_};
    return job_;
  }

  std::optional<std::string> installer_t::last_error() const {
    std::lock_guard lock {mutex_};
    return last_error_;
  }

  virtual_mic_status_e installer_t::status() const {
    return status_fn_();
  }

  void installer_t::finish(std::optional<std::string> error) {
    std::lock_guard lock {mutex_};
    last_error_ = std::move(error);
    job_ = job_e::idle;
  }

  void installer_t::run_install(std::stop_token stop) {
    std::error_code ec;
    if (!std::filesystem::is_directory(bundled_plugin_, ec)) {
      BOOST_LOG(error) << "Virtual microphone plugin not found at "sv << bundled_plugin_.string();
      finish("Virtual microphone plugin not found in the Sunshine app bundle.");
      return;
    }

    BOOST_LOG(info) << "Installing virtual microphone plugin to "sv << installed_plugin_path().string();
    const auto result = runner_(install_command(bundled_plugin_, installed_plugin_path()), privileged_timeout_, stop);
    if (stop.stop_requested()) {
      finish("Sunshine stopped before the installation finished.");
      return;
    }
    if (result.timed_out) {
      BOOST_LOG(warning) << "Virtual microphone install timed out"sv;
      finish("Installation timed out waiting for administrator approval on the host.");
      return;
    }
    if (result.exit_code == kUserCancelled) {
      BOOST_LOG(info) << "Virtual microphone install cancelled at the administrator prompt"sv;
      finish("Installation was cancelled on the host.");
      return;
    }
    if (result.exit_code != 0) {
      BOOST_LOG(error) << "Virtual microphone install failed ("sv << result.exit_code << "): "sv << result.stderr_text;
      const auto detail = trimmed(result.stderr_text);
      finish(detail.empty() ? "Installation failed."s : "Installation failed: "s + detail);
      return;
    }

    const auto deadline = std::chrono::steady_clock::now() + ready_timeout_;
    for (;;) {
      if (status_fn_() == virtual_mic_status_e::ready) {
        BOOST_LOG(info) << "Virtual microphone plugin installed and loaded"sv;
        finish(std::nullopt);
        return;
      }
      if (stop.stop_requested()) {
        finish("Sunshine stopped before the installation finished.");
        return;
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        break;
      }
      std::this_thread::sleep_for(std::min<std::chrono::steady_clock::duration>(kReadyPollInterval, deadline - std::chrono::steady_clock::now()));
    }
    BOOST_LOG(warning) << "Virtual microphone plugin installed but not loaded by coreaudiod"sv;
    finish("Installed, but macOS has not loaded the virtual microphone. Check Console for coreaudiod errors.");
  }

  void installer_t::run_uninstall(std::stop_token stop) {
    BOOST_LOG(info) << "Removing virtual microphone plugin from "sv << installed_plugin_path().string();
    const auto result = runner_(uninstall_command(installed_plugin_path()), privileged_timeout_, stop);
    if (stop.stop_requested()) {
      finish("Sunshine stopped before the uninstall finished.");
      return;
    }
    if (result.timed_out) {
      BOOST_LOG(warning) << "Virtual microphone uninstall timed out"sv;
      finish("Uninstall timed out waiting for administrator approval on the host.");
      return;
    }
    if (result.exit_code == kUserCancelled) {
      finish("Uninstall was cancelled on the host.");
      return;
    }
    if (result.exit_code != 0) {
      BOOST_LOG(error) << "Virtual microphone uninstall failed ("sv << result.exit_code << "): "sv << result.stderr_text;
      const auto detail = trimmed(result.stderr_text);
      finish(detail.empty() ? "Uninstall failed."s : "Uninstall failed: "s + detail);
      return;
    }
    finish(std::nullopt);
  }

  installer_t &installer() {
    static installer_t instance {bundled_plugin_path(), run_osascript, [] {
                                   return virtual_mic_status();
                                 }};
    return instance;
  }
}  // namespace platf::vmic
