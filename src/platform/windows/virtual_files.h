/**
 * @file src/platform/windows/virtual_files.h
 * @brief Declarations for clipboard files whose content is only transferred when they are pasted.
 */
#pragma once

// standard includes
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// local includes
#include "src/clipboard.h"

namespace platf::virtual_files {
  inline constexpr std::string_view HELPER_ARGUMENT = "--offer-clipboard-files";  ///< Makes Sunshine offer files described on its standard input.

  /**
   * @brief Put virtual files on the clipboard of the current desktop.
   *
   * @param entries Validated file list.
   * @param callbacks Receives requests for file content.
   * @return Offer, or `nullptr` when the clipboard couldn't be changed.
   */
  std::unique_ptr<clipboard::file_offer_t> offer(const std::vector<clipboard::entry_t> &entries, clipboard::offer_callbacks_t callbacks);

  /**
   * @brief Put virtual files on the clipboard from a process that runs as another user.
   * @details Applications of the desktop user can't access COM objects of a service.
   *
   * @param token Primary token (`HANDLE`) of the user.
   * @param executable Path to Sunshine.
   * @param desktop Window station and desktop that hold the clipboard.
   * @param entries Validated file list.
   * @param callbacks Receives requests for file content.
   * @return Offer, or `nullptr` on failure.
   */
  std::unique_ptr<clipboard::file_offer_t> offer_in_user_process(void *token, const std::filesystem::path &executable, std::wstring desktop, const std::vector<clipboard::entry_t> &entries, clipboard::offer_callbacks_t callbacks);

  /**
   * @brief Offer files on behalf of the process that called `offer_in_user_process()`.
   *
   * @return Exit code of the process.
   */
  int run_helper();

  /**
   * @brief Start Sunshine as another user with redirected standard handles.
   *
   * @param token Primary token (`HANDLE`) of the user.
   * @param executable Path to Sunshine.
   * @param desktop Window station and desktop of the process.
   * @param argument Command line argument.
   * @param input Inheritable standard input (`HANDLE`), or `nullptr`.
   * @param output Inheritable standard output (`HANDLE`).
   * @return Process (`HANDLE`), or `nullptr` on failure. The process inherits no other handles.
   */
  void *start_user_process(void *token, const std::filesystem::path &executable, std::wstring desktop, std::string_view argument, void *input, void *output);
}  // namespace platf::virtual_files
