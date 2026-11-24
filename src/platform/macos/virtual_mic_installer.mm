/**
 * @file src/platform/macos/virtual_mic_installer.mm
 * @brief Definitions for installing and uninstalling the macOS virtual microphone plugin.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <string_view>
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

// An empty bundle name would turn "rm -rf <dir>/<name>" into removing the whole HAL directory as root.
static_assert(sizeof(SUNSHINE_VMIC_BUNDLE_NAME) > 1, "SUNSHINE_VMIC_BUNDLE_NAME must not be empty");
static_assert(
  std::string_view {SUNSHINE_VMIC_BUNDLE_NAME}.ends_with(".driver") && sizeof(SUNSHINE_VMIC_BUNDLE_NAME) > sizeof(".driver"),
  "SUNSHINE_VMIC_BUNDLE_NAME must be a non-empty name ending in .driver"
);
static_assert(sizeof(SUNSHINE_VMIC_INSTALL_DIR) > 1, "SUNSHINE_VMIC_INSTALL_DIR must not be empty");

namespace platf::vmic {
  using namespace std::literals;

  namespace {
    constexpr int kUserCancelled = -128;
    constexpr std::size_t kMaxOutput = 16 * 1024;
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

    enum class reap_e {
      running,  ///< Still our unreaped child, so its pid and process group cannot have been reused.
      exited,  ///< Reaped by us; status is valid.
      gone,  ///< Reaped by someone else (ECHILD); status is unknown.
    };

    reap_e try_reap(pid_t pid, int &status) {
      for (;;) {
        const pid_t r = ::waitpid(pid, &status, WNOHANG);
        if (r == pid) {
          return reap_e::exited;
        }
        if (r == 0) {
          return reap_e::running;
        }
        if (errno == EINTR) {
          continue;
        }
        return reap_e::gone;
      }
    }

    void drain(int fd, std::string &out) {
      std::array<char, 4096> buffer;
      for (;;) {
        const ssize_t n = ::read(fd, buffer.data(), buffer.size());
        if (n > 0) {
          if (out.size() < kMaxOutput) {
            out.append(buffer.data(), std::min<std::size_t>(static_cast<std::size_t>(n), kMaxOutput - out.size()));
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
     * @brief Signal the osascript process group, but only right after confirming it is still our unreaped child.
     */
    reap_e signal_if_running(pid_t pid, int sig, int &status) {
      const auto state = try_reap(pid, status);
      if (state == reap_e::running) {
        // Root-owned descendants (the privileged shell) reject our signals with EPERM; only our own processes are affected.
        ::kill(-pid, sig);
      }
      return state;
    }

    /**
     * @brief SIGTERM the osascript process group, then SIGKILL after a grace period, and reap unless already reaped elsewhere.
     */
    reap_e terminate_and_reap(pid_t pid, int &status) {
      if (const auto state = signal_if_running(pid, SIGTERM, status); state != reap_e::running) {
        return state;
      }
      const auto deadline = std::chrono::steady_clock::now() + kTerminateGrace;
      while (std::chrono::steady_clock::now() < deadline) {
        if (const auto state = try_reap(pid, status); state != reap_e::running) {
          return state;
        }
        ::poll(nullptr, 0, 20);
      }
      if (const auto state = signal_if_running(pid, SIGKILL, status); state != reap_e::running) {
        return state;
      }
      for (;;) {
        if (::waitpid(pid, &status, 0) == pid) {
          return reap_e::exited;
        }
        if (errno != EINTR) {
          return reap_e::gone;
        }
      }
    }

    /**
     * @brief Create a pipe whose read end is non-blocking. Both ends are close-on-exec in Sunshine.
     */
    bool make_pipe(fd_t &read_end, fd_t &write_end) {
      std::array<int, 2> fds {-1, -1};
      if (::pipe(fds.data()) != 0) {
        return false;
      }
      read_end.fd = fds[0];
      write_end.fd = fds[1];
      ::fcntl(read_end.fd, F_SETFD, FD_CLOEXEC);
      ::fcntl(write_end.fd, F_SETFD, FD_CLOEXEC);
      ::fcntl(read_end.fd, F_SETFL, ::fcntl(read_end.fd, F_GETFL) | O_NONBLOCK);
      return true;
    }

    /**
     * @brief Run AppleScript with osascript via posix_spawn, never through a shell.
     */
    privileged_result run_osascript(const std::string &shell_cmd, std::chrono::seconds timeout, std::stop_token stop) {
      const std::string script = privileged_applescript(shell_cmd);

      fd_t out_read;
      fd_t out_write;
      fd_t err_read;
      fd_t err_write;
      if (!make_pipe(out_read, out_write) || !make_pipe(err_read, err_write)) {
        return {-1, false, "Failed to create a pipe for osascript."};
      }

      posix_spawn_file_actions_t actions;
      posix_spawn_file_actions_init(&actions);
      posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
      // osascript prints the result of do shell script, which is the privileged command's stdout.
      posix_spawn_file_actions_adddup2(&actions, out_write.fd, STDOUT_FILENO);
      posix_spawn_file_actions_adddup2(&actions, err_write.fd, STDERR_FILENO);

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
      out_write.reset();
      err_write.reset();
      if (spawn_error != 0) {
        return {-1, false, "Failed to start osascript: "s + std::strerror(spawn_error)};
      }

      std::string stdout_text;
      std::string stderr_text;
      auto read_pipes = [&](int timeout_ms) {
        std::array<pollfd, 2> pfds {pollfd {out_read.fd, POLLIN, 0}, pollfd {err_read.fd, POLLIN, 0}};
        std::array<std::string *, 2> sinks {&stdout_text, &stderr_text};
        std::array<fd_t *, 2> owners {&out_read, &err_read};
        if (::poll(pfds.data(), pfds.size(), timeout_ms) <= 0) {
          return;
        }
        for (std::size_t i = 0; i < pfds.size(); ++i) {
          if (pfds[i].fd < 0) {
            continue;
          }
          if (pfds[i].revents & POLLIN) {
            drain(pfds[i].fd, *sinks[i]);
          } else if (pfds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
            owners[i]->reset();
          }
        }
      };

      int status = 0;
      reap_e state;
      bool killed = false;
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      for (;;) {
        // poll() ignores negative fds, so closed pipes are skipped.
        read_pipes(50);
        state = try_reap(pid, status);
        if (state != reap_e::running) {
          break;
        }
        if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
          state = terminate_and_reap(pid, status);
          killed = true;
          break;
        }
      }
      for (auto *fd : {&out_read, &err_read}) {
        if (fd->fd >= 0) {
          drain(fd->fd, fd == &out_read ? stdout_text : stderr_text);
        }
      }

      if (killed) {
        return {-1, true, std::move(stderr_text), std::move(stdout_text)};
      }
      int exit_code = state == reap_e::exited && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      // osascript reports a dismissed authorization prompt as AppleScript error -128 and exits 1.
      if (stderr_text.find("(-128)") != std::string::npos) {
        exit_code = kUserCancelled;
      }
      return {exit_code, false, std::move(stderr_text), std::move(stdout_text)};
    }

    /**
     * @brief The command ran to completion only if it printed the marker; the exit code may be unknown or stolen.
     */
    bool succeeded(const privileged_result &result) {
      return result.stdout_text.find(success_marker) != std::string::npos;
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

  bool is_expected_install_path(const std::filesystem::path &dest) {
    return dest.filename() == SUNSHINE_VMIC_BUNDLE_NAME && dest.parent_path() == SUNSHINE_VMIC_INSTALL_DIR;
  }

  std::optional<std::string> install_command(const std::filesystem::path &source, const std::filesystem::path &dest) {
    if (!is_expected_install_path(dest)) {
      return std::nullopt;
    }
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
    cmd += "/usr/bin/killall coreaudiod; /bin/echo "s + std::string {success_marker};
    return cmd;
  }

  std::optional<std::string> uninstall_command(const std::filesystem::path &dest) {
    if (!is_expected_install_path(dest)) {
      return std::nullopt;
    }
    const auto dst = shell_quote(dest.string());
    const auto tmp = shell_quote(dest.string() + ".tmp");
    const auto old = shell_quote(dest.string() + ".old");
    return "/bin/rm -rf " + dst + " " + tmp + " " + old + " || exit 1; /usr/bin/killall coreaudiod; /bin/echo "s + std::string {success_marker};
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

  bool installer_t::plugin_bundled() const {
    std::error_code ec;
    return std::filesystem::is_directory(bundled_plugin_, ec);
  }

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
    if (!plugin_bundled()) {
      BOOST_LOG(error) << "Virtual microphone plugin not found at "sv << bundled_plugin_.string();
      finish("Virtual microphone plugin not found in the Sunshine app bundle.");
      return;
    }

    const auto cmd = install_command(bundled_plugin_, installed_plugin_path());
    if (!cmd) {
      BOOST_LOG(error) << "Refusing to install virtual microphone to unexpected path "sv << installed_plugin_path().string();
      finish("Installation failed: unexpected install location.");
      return;
    }
    BOOST_LOG(info) << "Installing virtual microphone plugin to "sv << installed_plugin_path().string();
    const auto result = runner_(*cmd, privileged_timeout_, stop);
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
    if (!succeeded(result)) {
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
    const auto cmd = uninstall_command(installed_plugin_path());
    if (!cmd) {
      BOOST_LOG(error) << "Refusing to remove virtual microphone from unexpected path "sv << installed_plugin_path().string();
      finish("Uninstall failed: unexpected install location.");
      return;
    }
    BOOST_LOG(info) << "Removing virtual microphone plugin from "sv << installed_plugin_path().string();
    const auto result = runner_(*cmd, privileged_timeout_, stop);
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
    if (!succeeded(result)) {
      BOOST_LOG(error) << "Virtual microphone uninstall failed ("sv << result.exit_code << "): "sv << result.stderr_text;
      const auto detail = trimmed(result.stderr_text);
      finish(detail.empty() ? "Uninstall failed."s : "Uninstall failed: "s + detail);
      return;
    }
    BOOST_LOG(info) << "Virtual microphone plugin uninstalled"sv;
    finish(std::nullopt);
  }

  installer_t &installer() {
    static installer_t instance {bundled_plugin_path(), run_osascript, [] {
                                   return virtual_mic_status();
                                 }};
    return instance;
  }
}  // namespace platf::vmic
