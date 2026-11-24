/**
 * @file tests/unit/platform/macos/test_virtual_mic_installer.mm
 * @brief Tests for installing and uninstalling the macOS virtual microphone plugin.
 */
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <atomic>
  #include <chrono>
  #include <condition_variable>
  #include <cstdio>
  #include <filesystem>
  #include <fstream>
  #include <mutex>
  #include <optional>
  #include <string>
  #include <thread>
  #include <vector>

  // local includes
  #include <src/platform/macos/virtual_mic_ids.h>
  #include <src/platform/macos/virtual_mic_installer.h>

namespace {
  using namespace std::literals;
  using platf::virtual_mic_status_e;
  using platf::vmic::installer_t;
  using platf::vmic::job_e;
  using platf::vmic::privileged_result;

  /**
   * @brief Records commands and returns a scripted result. Never runs anything.
   */
  struct fake_runner_t {
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<std::string> commands;
    privileged_result result {0, false, "", std::string {platf::vmic::success_marker}};
    bool block = false;
    bool entered = false;

    platf::vmic::privileged_runner runner() {
      return [this](const std::string &cmd, std::chrono::seconds, std::stop_token stop) {
        std::unique_lock lock {mutex};
        commands.push_back(cmd);
        entered = true;
        cv.notify_all();
        while (block && !stop.stop_requested()) {
          cv.wait_for(lock, 5ms);
        }
        return result;
      };
    }

    void release() {
      std::lock_guard lock {mutex};
      block = false;
      cv.notify_all();
    }

    void wait_entered() {
      std::unique_lock lock {mutex};
      cv.wait_for(lock, 5s, [this] {
        return entered;
      });
    }

    std::size_t call_count() {
      std::lock_guard lock {mutex};
      return commands.size();
    }

    std::string last_command() {
      std::lock_guard lock {mutex};
      return commands.empty() ? std::string {} : commands.back();
    }
  };

  class VirtualMicInstaller: public testing::Test {
  protected:
    void SetUp() override {
      dir = std::filesystem::temp_directory_path() / ("sunshine_vmic_installer_" + std::to_string(::getpid()));
      std::filesystem::create_directories(dir);
      source = dir / SUNSHINE_VMIC_BUNDLE_NAME;
      std::filesystem::create_directories(source / "Contents");
    }

    void TearDown() override {
      std::error_code ec;
      std::filesystem::remove_all(dir, ec);
    }

    std::unique_ptr<installer_t> make(virtual_mic_status_e after = virtual_mic_status_e::ready, std::chrono::milliseconds ready_timeout = 300ms) {
      return make_from(source, after, ready_timeout);
    }

    std::unique_ptr<installer_t> make_from(const std::filesystem::path &src, virtual_mic_status_e after = virtual_mic_status_e::ready, std::chrono::milliseconds ready_timeout = 300ms) {
      return std::make_unique<installer_t>(
        src,
        fake.runner(),
        [this, after] {
          return fake.call_count() > 0 ? after : virtual_mic_status_e::not_installed;
        },
        std::chrono::seconds {120},
        ready_timeout
      );
    }

    static bool wait_idle(const installer_t &installer) {
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      while (installer.job() != job_e::idle) {
        if (std::chrono::steady_clock::now() > deadline) {
          return false;
        }
        std::this_thread::sleep_for(2ms);
      }
      return true;
    }

    static std::string dest() {
      return platf::vmic::installed_plugin_path().string();
    }

    /**
     * @brief Reverse applescript_quote: strip the quotes and undo \\ and \" escapes.
     */
    static std::optional<std::string> parse_applescript_literal(std::string_view literal) {
      if (literal.size() < 2 || literal.front() != '"' || literal.back() != '"') {
        return std::nullopt;
      }
      std::string out;
      for (std::size_t i = 1; i + 1 < literal.size(); ++i) {
        const char c = literal[i];
        if (c == '"') {
          return std::nullopt;  // unescaped quote would end the literal early
        }
        if (c == '\\') {
          if (i + 2 >= literal.size()) {
            return std::nullopt;
          }
          const char next = literal[++i];
          if (next != '\\' && next != '"') {
            return std::nullopt;
          }
          out += next;
          continue;
        }
        out += c;
      }
      return out;
    }

    /**
     * @brief Have the real /bin/sh print each word of a command fragment on its own line, NUL-separated.
     */
    static std::vector<std::string> shell_words(const std::string &fragment) {
      const auto script = dir_for_shell() / "words.sh";
      {
        std::ofstream out {script};
        out << "printf '%s\\0' " << fragment << "\n";
      }
      const std::string invoke = "/bin/sh " + platf::vmic::shell_quote(script.string());
      FILE *pipe = ::popen(invoke.c_str(), "r");
      std::string output;
      if (pipe != nullptr) {
        char buffer[256];
        std::size_t n;
        while ((n = std::fread(buffer, 1, sizeof(buffer), pipe)) > 0) {
          output.append(buffer, n);
        }
        ::pclose(pipe);
      }
      std::vector<std::string> words;
      std::string current;
      for (const char c : output) {
        if (c == '\0') {
          words.push_back(current);
          current.clear();
        } else {
          current += c;
        }
      }
      return words;
    }

    static std::filesystem::path dir_for_shell() {
      auto path = std::filesystem::temp_directory_path() / ("sunshine_vmic_shell_" + std::to_string(::getpid()));
      std::filesystem::create_directories(path);
      return path;
    }

    std::filesystem::path dir;
    std::filesystem::path source;
    fake_runner_t fake;
  };

  TEST_F(VirtualMicInstaller, InstallRunsCopyAndRestart) {
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));

    ASSERT_EQ(fake.call_count(), 1u);
    const auto cmd = fake.last_command();
    EXPECT_NE(cmd.find(platf::vmic::shell_quote(source.string())), std::string::npos) << cmd;
    EXPECT_NE(cmd.find(platf::vmic::shell_quote(dest() + ".tmp")), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("/bin/mv "), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("killall coreaudiod"), std::string::npos) << cmd;
    EXPECT_EQ(cmd.find("kickstart"), std::string::npos) << cmd;
    EXPECT_EQ(installer->job(), job_e::idle);
    EXPECT_EQ(installer->last_error(), std::nullopt);
  }

  TEST_F(VirtualMicInstaller, InstallNeverCopiesDirectlyOntoDestination) {
    const auto cmd = platf::vmic::install_command(source, dest()).value();
    const auto quoted_dest = platf::vmic::shell_quote(dest());
    const auto quoted_tmp = platf::vmic::shell_quote(dest() + ".tmp");
    // The copy targets the .tmp path, and the destination is only ever the target of a rename.
    const auto copy = cmd.find("/usr/bin/ditto ");
    ASSERT_NE(copy, std::string::npos) << cmd;
    EXPECT_EQ(cmd.compare(copy, ("/usr/bin/ditto " + platf::vmic::shell_quote(source.string()) + " " + quoted_tmp).size(), "/usr/bin/ditto " + platf::vmic::shell_quote(source.string()) + " " + quoted_tmp), 0) << cmd;
    EXPECT_NE(cmd.find("/bin/mv " + quoted_tmp + " " + quoted_dest), std::string::npos) << cmd;
  }

  TEST_F(VirtualMicInstaller, UninstallRemovesAndRestarts) {
    auto installer = make();
    ASSERT_TRUE(installer->begin_uninstall());
    ASSERT_TRUE(wait_idle(*installer));

    const auto cmd = fake.last_command();
    EXPECT_NE(cmd.find("/bin/rm -rf " + platf::vmic::shell_quote(dest())), std::string::npos) << cmd;
    EXPECT_NE(cmd.find("killall coreaudiod"), std::string::npos) << cmd;
    EXPECT_EQ(cmd.find("kickstart"), std::string::npos) << cmd;
    EXPECT_EQ(installer->last_error(), std::nullopt);
  }

  TEST_F(VirtualMicInstaller, SecondJobRejectedWhileRunning) {
    fake.block = true;
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    fake.wait_entered();
    EXPECT_EQ(installer->job(), job_e::installing);
    EXPECT_FALSE(installer->begin_install());
    EXPECT_FALSE(installer->begin_uninstall());
    fake.release();
    ASSERT_TRUE(wait_idle(*installer));
    EXPECT_TRUE(installer->begin_uninstall());
    ASSERT_TRUE(wait_idle(*installer));
  }

  TEST_F(VirtualMicInstaller, DestroyingWhileRunningStopsTheJob) {
    fake.block = true;
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    fake.wait_entered();
    installer.reset();  // must not hang or crash while the runner is blocked
    SUCCEED();
  }

  TEST_F(VirtualMicInstaller, CancelledPromptLeavesStateAndReportsError) {
    fake.result = {-128, false, "execution error: User canceled. (-128)"};
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));

    ASSERT_TRUE(installer->last_error().has_value());
    EXPECT_EQ(*installer->last_error(), "Installation was cancelled on the host.");
    EXPECT_NE(fake.last_command().find("/bin/rm -rf " + platf::vmic::shell_quote(dest() + ".tmp")), std::string::npos);
  }

  TEST_F(VirtualMicInstaller, LastErrorClearsWhenNewJobStarts) {
    fake.result = {-128, false, ""};
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));
    ASSERT_TRUE(installer->last_error().has_value());

    fake.result = {0, false, "", std::string {platf::vmic::success_marker}};
    fake.block = true;
    fake.entered = false;
    ASSERT_TRUE(installer->begin_install());
    EXPECT_EQ(installer->last_error(), std::nullopt);
    fake.release();
    ASSERT_TRUE(wait_idle(*installer));
    EXPECT_EQ(installer->last_error(), std::nullopt);
  }

  TEST_F(VirtualMicInstaller, TimeoutReportsError) {
    fake.result = {-1, true, ""};
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));

    ASSERT_TRUE(installer->last_error().has_value());
    EXPECT_NE(installer->last_error()->find("timed out"), std::string::npos) << *installer->last_error();
  }

  TEST_F(VirtualMicInstaller, CommandFailureReportsStderr) {
    fake.result = {1, false, "ditto: No space left on device (1)\n"};
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));

    ASSERT_TRUE(installer->last_error().has_value());
    EXPECT_NE(installer->last_error()->find("No space left on device"), std::string::npos) << *installer->last_error();
  }

  // Sunshine's global waitpid(-1) reaper can steal osascript's exit status, so a failed command may be
  // reported with exit code 0 (old ECHILD handling) or -1 (unknown). Only the success marker may count.
  TEST_F(VirtualMicInstaller, ExitStatusLostToExternalReaperIsNotSuccess) {
    for (const int lost_exit_code : {0, -1}) {
      fake.result = {lost_exit_code, false, "", ""};
      auto installer = make();  // status_fn reports ready once the runner was called
      ASSERT_TRUE(installer->begin_install());
      ASSERT_TRUE(wait_idle(*installer));
      ASSERT_TRUE(installer->last_error().has_value()) << lost_exit_code;
      EXPECT_EQ(installer->last_error()->rfind("Installation failed", 0), 0u) << *installer->last_error();

      ASSERT_TRUE(installer->begin_uninstall());
      ASSERT_TRUE(wait_idle(*installer));
      ASSERT_TRUE(installer->last_error().has_value()) << lost_exit_code;
      EXPECT_EQ(installer->last_error()->rfind("Uninstall failed", 0), 0u) << *installer->last_error();
    }
  }

  TEST_F(VirtualMicInstaller, MarkerWithUnknownExitStatusIsSuccess) {
    fake.result = {-1, false, "", std::string {platf::vmic::success_marker} + "\n"};
    auto installer = make();
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));
    EXPECT_EQ(installer->last_error(), std::nullopt);
  }

  TEST_F(VirtualMicInstaller, CommandsPrintSuccessMarkerLast) {
    const std::string tail = "; /bin/echo " + std::string {platf::vmic::success_marker};
    const auto install = platf::vmic::install_command(source, dest()).value();
    const auto uninstall = platf::vmic::uninstall_command(dest()).value();
    EXPECT_TRUE(install.ends_with(tail)) << install;
    EXPECT_TRUE(uninstall.ends_with(tail)) << uninstall;
    EXPECT_EQ(install.find(platf::vmic::success_marker), install.size() - platf::vmic::success_marker.size());
  }

  TEST_F(VirtualMicInstaller, CommandBuildersRejectUnexpectedDestination) {
    static_assert(sizeof(SUNSHINE_VMIC_BUNDLE_NAME) > 1);
    EXPECT_TRUE(platf::vmic::is_expected_install_path(dest()));
    const std::vector<std::filesystem::path> bad {
      "",
      "/",
      SUNSHINE_VMIC_INSTALL_DIR,
      std::string {SUNSHINE_VMIC_INSTALL_DIR} + "/",
      std::string {SUNSHINE_VMIC_INSTALL_DIR} + "/../HAL/" SUNSHINE_VMIC_BUNDLE_NAME,
      std::string {SUNSHINE_VMIC_INSTALL_DIR} + "/Other.driver",
      "/tmp/" SUNSHINE_VMIC_BUNDLE_NAME,
      std::string {SUNSHINE_VMIC_INSTALL_DIR} + "/" SUNSHINE_VMIC_BUNDLE_NAME "/",
    };
    for (const auto &path : bad) {
      EXPECT_FALSE(platf::vmic::is_expected_install_path(path)) << path;
      EXPECT_EQ(platf::vmic::install_command(source, path), std::nullopt) << path;
      EXPECT_EQ(platf::vmic::uninstall_command(path), std::nullopt) << path;
    }
  }

  TEST_F(VirtualMicInstaller, MissingBundledPluginFailsFast) {
    auto installer = make_from(dir / "missing" / SUNSHINE_VMIC_BUNDLE_NAME);
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));

    EXPECT_EQ(fake.call_count(), 0u);
    ASSERT_TRUE(installer->last_error().has_value());
    EXPECT_EQ(*installer->last_error(), "Virtual microphone plugin not found in the Sunshine app bundle.");
    EXPECT_FALSE(installer->plugin_bundled());
  }

  TEST_F(VirtualMicInstaller, InstalledButNotLoadedReported) {
    auto installer = make(virtual_mic_status_e::installed_not_loaded, 50ms);
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));

    ASSERT_TRUE(installer->last_error().has_value());
    EXPECT_EQ(*installer->last_error(), "Installed, but macOS has not loaded the virtual microphone. Check Console for coreaudiod errors.");
  }

  TEST_F(VirtualMicInstaller, PathsWithQuotesAreEscaped) {
    const std::string nasty = "it's a \"mic\" \\ $HOME `id` dir";
    const auto nasty_source = dir / nasty / SUNSHINE_VMIC_BUNDLE_NAME;
    std::filesystem::create_directories(nasty_source);

    auto installer = make_from(nasty_source);
    ASSERT_TRUE(installer->begin_install());
    ASSERT_TRUE(wait_idle(*installer));
    ASSERT_EQ(fake.call_count(), 1u);
    const auto cmd = fake.last_command();

    // AppleScript layer: the literal must decode back to exactly the shell command.
    const auto script = platf::vmic::privileged_applescript(cmd);
    ASSERT_FALSE(cmd.empty());
    const std::string prefix = "do shell script ";
    const std::string suffix = " with administrator privileges";
    ASSERT_EQ(script.rfind(prefix, 0), 0u) << script;
    ASSERT_GE(script.size(), prefix.size() + suffix.size());
    ASSERT_EQ(script.substr(script.size() - suffix.size()), suffix) << script;
    const auto decoded = parse_applescript_literal(std::string_view {script}.substr(prefix.size(), script.size() - prefix.size() - suffix.size()));
    ASSERT_TRUE(decoded.has_value()) << script;
    EXPECT_EQ(*decoded, cmd);

    // Shell layer: the real shell must see the source path as one intact word.
    const auto quoted = platf::vmic::shell_quote(nasty_source.string());
    ASSERT_NE(decoded->find("/usr/bin/ditto " + quoted + " "), std::string::npos) << *decoded;
    const auto words = shell_words(quoted + " " + platf::vmic::shell_quote(dest() + ".tmp"));
    ASSERT_EQ(words.size(), 2u);
    EXPECT_EQ(words[0], nasty_source.string());
    EXPECT_EQ(words[1], dest() + ".tmp");
    std::filesystem::remove_all(dir_for_shell());
  }

  TEST_F(VirtualMicInstaller, ApplescriptQuoteEscapesBackslashAndQuote) {
    EXPECT_EQ(platf::vmic::applescript_quote(R"(a\b"c)"), R"("a\\b\"c")");
    EXPECT_EQ(platf::vmic::shell_quote("it's"), R"('it'\''s')");
  }

  TEST_F(VirtualMicInstaller, NamesForWebUi) {
    EXPECT_EQ(platf::vmic::job_name(job_e::idle), "idle");
    EXPECT_EQ(platf::vmic::job_name(job_e::installing), "installing");
    EXPECT_EQ(platf::vmic::job_name(job_e::uninstalling), "uninstalling");
    EXPECT_EQ(platf::vmic::status_name(virtual_mic_status_e::not_installed), "not_installed");
    EXPECT_EQ(platf::vmic::status_name(virtual_mic_status_e::installed_not_loaded), "installed_not_loaded");
    EXPECT_EQ(platf::vmic::status_name(virtual_mic_status_e::ready), "ready");
  }
}  // namespace
#endif
