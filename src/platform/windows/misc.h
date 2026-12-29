/**
 * @file src/platform/windows/misc.h
 * @brief Miscellaneous declarations for Windows.
 */
#pragma once

// standard includes
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// platform includes
#include <Windows.h>
#include <winnt.h>

namespace platf {
  /**
   * @brief Write status details to the log.
   *
   * @param prefix Text prefix used when formatting the message.
   * @param status Native status code returned by the platform API.
   */
  void print_status(const std::string_view &prefix, HRESULT status);
  /**
   * @brief Synchronize thread desktop.
   *
   * @return true when the thread desktop was synchronized successfully.
   */
  HDESK syncThreadDesktop();

  /**
   * @brief Check if the current process is running with system-level privileges.
   *
   * @return `true` if the current process has system-level privileges, `false` otherwise.
   */
  bool is_running_as_system();

  /**
   * @brief Obtain the current sessions user's primary token.
   *
   * @param elevated Whether the token should have elevated privileges if the user has admin capability.
   * @return The user's token, which the caller must close. On error, `nullptr`.
   */
  HANDLE retrieve_users_token(bool elevated);

  /**
   * @brief Impersonate the current user and invoke the callback function.
   *
   * @param user_token A handle to the user's token that was obtained from the shell.
   * @param callback A function that will be executed while impersonating the user.
   * @return Object that will store any error that occurred during the impersonation.
   */
  std::error_code impersonate_current_user(HANDLE user_token, std::function<void()> callback);

  /**
   * @brief Build a command that delegates URL activation to the Windows shell.
   *
   * @param command_processor Absolute path to the system command processor.
   * @param url URL to pass unchanged to the shell's default protocol handler.
   * @return Command line suitable for CreateProcessW().
   */
  std::wstring make_url_launch_command(const std::wstring &command_processor, const std::wstring &url);

  /**
   * @brief Expand Windows shell placeholders once, leaving argument contents untouched.
   * @param cmd_string Registered command template.
   * @param raw_cmd_parts Split command line with the target as the first element.
   * @param working_dir Search directory for the target.
   * @param needs_cmd_escaping Whether cmd.exe will parse the arguments.
   * @return Expanded command line for CreateProcess().
   */
  std::wstring expand_shell_command(std::wstring cmd_string, const std::vector<std::wstring> &raw_cmd_parts, const std::wstring &working_dir, bool needs_cmd_escaping);

  /**
   * @brief Read the current Windows high-resolution performance counter.
   *
   * @return Raw QPC tick value from `QueryPerformanceCounter`.
   */
  int64_t qpc_counter();

  /**
   * @brief Convert the difference between two QPC readings to nanoseconds.
   *
   * @param performance_counter1 Newer performance-counter reading.
   * @param performance_counter2 Older performance-counter reading.
   * @return Duration represented by the difference between two QPC values.
   */
  std::chrono::nanoseconds qpc_time_difference(int64_t performance_counter1, int64_t performance_counter2);

  /**
   * @brief Get file version information from a Windows executable or driver file.
   * @param file_path Path to the file to query.
   * @param version_str Output parameter for version string in format "major.minor.build.revision".
   * @return true if version info was successfully extracted, false otherwise.
   */
  bool getFileVersionInfo(const std::filesystem::path &file_path, std::string &version_str);
}  // namespace platf
