/**
 * @file src/platform/macos/virtual_mic_installer.h
 * @brief Declarations for installing and uninstalling the macOS virtual microphone plugin.
 */
#pragma once

// standard includes
#include <chrono>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>

// local includes
#include "src/platform/common.h"

namespace platf::vmic {
  /**
   * @brief Background job currently run by the installer.
   */
  enum class job_e {
    idle,  ///< No job is running.
    installing,  ///< The plugin is being installed.
    uninstalling,  ///< The plugin is being removed.
  };

  /**
   * @brief Outcome of a shell command run with administrator privileges.
   */
  struct privileged_result {
    int exit_code;  ///< Exit code, -128 when the user cancelled the administrator prompt, or -1 when unknown.
    bool timed_out;  ///< True when the command was killed after the timeout or a stop request.
    std::string stderr_text;  ///< Diagnostic output.
    std::string stdout_text {};  ///< Command output. Success is judged only by success_marker appearing here.
  };

  /**
   * @brief Printed by the privileged command as its final action.
   *
   * The exit status cannot be trusted: Sunshine reaps all children with waitpid(-1) elsewhere, which can
   * steal osascript's status. Output read from our own pipe cannot be stolen.
   */
  inline constexpr std::string_view success_marker = "SUNSHINE_VMIC_COMMAND_SUCCEEDED";

  /**
   * @brief Runs a fixed shell command as root.
   *
   * The stop token is signalled when the installer is destroyed so a pending prompt can be abandoned.
   */
  using privileged_runner = std::function<privileged_result(const std::string &shell_cmd, std::chrono::seconds timeout, std::stop_token stop)>;

  inline constexpr std::chrono::seconds default_privileged_timeout {120};  ///< Limit for the administrator prompt and command.
  inline constexpr std::chrono::milliseconds default_ready_timeout {10000};  ///< Limit for coreaudiod to load the plugin.

  /**
   * @brief Installs and uninstalls the virtual microphone plugin on a background thread.
   */
  class installer_t {
  public:
    /**
     * @param bundled_plugin Plugin bundle shipped inside Sunshine.app.
     * @param runner Runs a shell command with administrator privileges.
     * @param status_fn Reports the current virtual microphone status.
     * @param privileged_timeout Limit passed to the runner.
     * @param ready_timeout How long to wait for coreaudiod to load the plugin after install.
     */
    installer_t(
      std::filesystem::path bundled_plugin,
      privileged_runner runner,
      std::function<virtual_mic_status_e()> status_fn,
      std::chrono::seconds privileged_timeout = default_privileged_timeout,
      std::chrono::milliseconds ready_timeout = default_ready_timeout
    );

    /**
     * @brief Stop any running job and wait for it to finish.
     */
    ~installer_t();

    installer_t(const installer_t &) = delete;
    installer_t &operator=(const installer_t &) = delete;

    /**
     * @brief Start installing the bundled plugin.
     * @return False if a job is already running.
     */
    bool begin_install();

    /**
     * @brief Start removing the installed plugin.
     * @return False if a job is already running.
     */
    bool begin_uninstall();

    /**
     * @return The running job, or idle.
     */
    job_e job() const;

    /**
     * @return The error from the most recent job, if it failed.
     */
    std::optional<std::string> last_error() const;

    /**
     * @return The current virtual microphone status.
     */
    virtual_mic_status_e status() const;

    /**
     * @return True if this build ships a plugin to install; Homebrew builds do not.
     */
    bool plugin_bundled() const;

  private:
    bool begin(job_e job);
    void run_install(std::stop_token stop);
    void run_uninstall(std::stop_token stop);
    void finish(std::optional<std::string> error);

    const std::filesystem::path bundled_plugin_;
    const privileged_runner runner_;
    const std::function<virtual_mic_status_e()> status_fn_;
    const std::chrono::seconds privileged_timeout_;
    const std::chrono::milliseconds ready_timeout_;

    mutable std::mutex mutex_;
    job_e job_ {job_e::idle};
    std::optional<std::string> last_error_;
    std::jthread worker_;
  };

  /**
   * @return The process-wide installer, which prompts for administrator rights with osascript.
   */
  installer_t &installer();

  /**
   * @return The installed plugin location.
   */
  std::filesystem::path installed_plugin_path();

  /**
   * @brief Quote a string as a single POSIX shell word.
   */
  std::string shell_quote(std::string_view text);

  /**
   * @brief Quote a string as an AppleScript string literal, including the surrounding quotes.
   */
  std::string applescript_quote(std::string_view text);

  /**
   * @return True only for SUNSHINE_VMIC_INSTALL_DIR/SUNSHINE_VMIC_BUNDLE_NAME, the one path root commands may touch.
   */
  bool is_expected_install_path(const std::filesystem::path &dest);

  /**
   * @brief Build the root shell command that installs the plugin atomically and restarts coreaudiod.
   * @return The command, or nullopt if dest is not the expected install path.
   */
  std::optional<std::string> install_command(const std::filesystem::path &source, const std::filesystem::path &dest);

  /**
   * @brief Build the root shell command that removes the plugin and restarts coreaudiod.
   * @return The command, or nullopt if dest is not the expected install path.
   */
  std::optional<std::string> uninstall_command(const std::filesystem::path &dest);

  /**
   * @brief Build the AppleScript that runs a shell command with administrator privileges.
   */
  std::string privileged_applescript(const std::string &shell_cmd);

  /**
   * @return Web UI name for a job.
   */
  std::string_view job_name(job_e job);

  /**
   * @return Web UI name for a status.
   */
  std::string_view status_name(virtual_mic_status_e status);
}  // namespace platf::vmic
