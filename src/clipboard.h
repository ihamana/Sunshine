/**
 * @file src/clipboard.h
 * @brief Declarations for clipboard synchronization with streaming clients.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace clipboard {
  constexpr std::size_t MAX_TEXT_SIZE = 8 * 1024 * 1024;  ///< Largest UTF-8 text synchronized, in bytes.
  constexpr std::size_t MAX_IMAGE_SIZE = 64 * 1024 * 1024;  ///< Largest PNG image synchronized, in bytes.
  constexpr std::uint64_t MAX_IMAGE_PIXELS = 100'000'000;  ///< Most pixels in a synchronized image.
  constexpr std::size_t MAX_CHUNK_SIZE = 4 * 1024 * 1024;  ///< Largest file chunk moved by one request, in bytes.
  constexpr std::size_t MAX_ENTRIES = 20000;  ///< Most files and directories accepted in one copy.
  constexpr std::size_t MAX_REQUEST_SIZE = 32 * 1024 * 1024;  ///< Largest HTTPS request body, sized for a full file list.

  constexpr std::uint32_t SUPPORT_TEXT = 0x1;  ///< Capability bit advertised when text can be synchronized.
  constexpr std::uint32_t SUPPORT_FILES = 0x2;  ///< Capability bit advertised when files can be synchronized.
  constexpr std::uint32_t SUPPORT_IMAGES = 0x4;  ///< Capability bit advertised when images can be synchronized.
  constexpr std::uint32_t SUPPORT_COMPRESSION = 0x8;  ///< Capability bit advertised when file chunks can be compressed.
  constexpr std::uint32_t SUPPORT_DEFERRED_FILES = 0x10;  ///< Capability bit advertised when files can be transferred while they are pasted.

  /**
   * @brief Kinds of clipboard content offered to clients.
   */
  enum class kind_e {
    none,  ///< Nothing that may be synchronized
    text,  ///< Unicode text
    files,  ///< Files and directories
    image,  ///< PNG image
    too_large  ///< Content exceeding a configured limit
  };

  /**
   * @brief Outcomes of clipboard requests.
   */
  enum class status_e {
    ok,  ///< The request succeeded
    bad_request,  ///< The request was malformed
    not_found,  ///< The transfer or file does not exist
    conflict,  ///< Something else was copied in the meantime
    too_large,  ///< The content exceeds a limit
    no_space,  ///< The disk cannot hold the transfer
    failed  ///< A platform or file operation failed
  };

  /**
   * @brief One file or directory in a clipboard transfer.
   */
  struct entry_t {
    std::string path;  ///< UTF-8 relative path separated by forward slashes.
    std::uint64_t size = 0;  ///< File size in bytes, or zero for a directory.
    bool directory = false;  ///< Whether this entry is a directory.
    std::filesystem::path source;  ///< Local path of the entry. Never sent to clients.
    std::filesystem::file_time_type modified {};  ///< Time of the last change when the entry was listed.
  };

  /**
   * @brief Content read from the platform clipboard.
   */
  struct content_t {
    kind_e kind = kind_e::none;  ///< Type of content.
    std::string text;  ///< UTF-8 text when `kind` is `text`.
    std::vector<std::filesystem::path> files;  ///< Copied files when `kind` is `files`.
    std::string image;  ///< PNG data when `kind` is `image`.
  };

  /**
   * @brief Clipboard state observed by one client.
   */
  struct state_t {
    std::uint64_t sequence = 0;  ///< Identifier of this state.
    kind_e kind = kind_e::none;  ///< Type of content.
    std::string text;  ///< UTF-8 text when `kind` is `text`.
    std::vector<entry_t> entries;  ///< File list when `kind` is `files`.
    std::string origin;  ///< Certificate of the client that supplied the content, or empty for the host.
    std::string image;  ///< PNG data when `kind` is `image`.
  };

  /**
   * @brief Part of an offered file that is wanted by an application on the host.
   */
  struct read_request_t {
    std::string offer;  ///< Identifier of the offer.
    std::uint32_t request = 0;  ///< Identifier of the request within that offer.
    std::size_t index = 0;  ///< Index of the file in the offered list.
    std::uint64_t offset = 0;  ///< Offset of the first byte.
    std::uint64_t length = 0;  ///< Most bytes accepted. The client decides how much it sends.
  };

  /**
   * @brief Receives events of files offered on the platform clipboard. The functions are called from any thread.
   */
  struct offer_callbacks_t {
    std::function<void(std::uint32_t, std::size_t, std::uint64_t)> on_request;  ///< Receives a request identifier, the index of a file and an offset.
    std::function<void()> on_finished;  ///< Called when no application can use the files anymore.
  };

  /**
   * @brief Files on the platform clipboard whose content is requested when they are pasted.
   * @details Destroying the offer removes the files from the clipboard and fails a paste in progress.
   */
  class file_offer_t {
  public:
    virtual ~file_offer_t() = default;

    /**
     * @brief Answer a request.
     *
     * @param request Identifier of the request.
     * @param data Any number of bytes from the requested offset, or `std::nullopt` when the file can't be read.
     */
    virtual void supply(std::uint32_t request, std::optional<std::string> data) = 0;

    /**
     * @brief Fail the paste in progress. The files can be pasted again.
     */
    virtual void cancel() = 0;
  };

  /**
   * @brief Access to the platform clipboard and the desktop user's files.
   */
  class backend_t {
  public:
    virtual ~backend_t() = default;

    /**
     * @brief Get the platform's clipboard change counter.
     *
     * @return Number that changes whenever the clipboard content changes.
     */
    virtual std::uint64_t sequence() = 0;

    /**
     * @brief Read the clipboard.
     *
     * @return Current content, or `none` when it is unsupported, private or was written by clipboard synchronization.
     */
    virtual content_t read() = 0;

    /**
     * @brief Replace the clipboard with text.
     *
     * @param text UTF-8 text.
     * @return `true` on success.
     */
    virtual bool write_text(const std::string &text) = 0;

    /**
     * @brief Replace the clipboard with files.
     *
     * @param files Absolute paths of the files and directories.
     * @return `true` on success.
     */
    virtual bool write_files(const std::vector<std::filesystem::path> &files) = 0;

    /**
     * @brief Replace the clipboard with an image.
     *
     * @param png PNG data, which may be invalid.
     * @return `true` on success.
     */
    virtual bool write_image(const std::string &png) = 0;

    /**
     * @brief Replace the clipboard with files whose content is requested when they are pasted.
     *
     * @param entries Validated file list.
     * @param callbacks Receives requests for file content.
     * @return Offer, or `nullptr` on failure.
     */
    virtual std::unique_ptr<file_offer_t> offer_files(const std::vector<entry_t> &entries, offer_callbacks_t callbacks) = 0;

    /**
     * @brief Get the directory that holds received files.
     *
     * @return Directory owned by the desktop user, or an empty path when no user is logged in.
     */
    virtual std::filesystem::path staging_root() = 0;

    /**
     * @brief Run file operations with the desktop user's permissions.
     *
     * @param operation Operation to run synchronously. It must not throw.
     * @return `false` when no user is available and the operation did not run.
     */
    virtual bool run_as_user(const std::function<void()> &operation) = 0;
  };

  /**
   * @brief Creates a backend that reports clipboard changes through the supplied callback.
   */
  using backend_factory_t = std::function<std::unique_ptr<backend_t>(std::function<void()>)>;

  /**
   * @brief Limits and timing used by the clipboard service.
   */
  struct options_t {
    std::uint64_t max_file_bytes = 0;  ///< Largest total size of one file transfer. Zero disables files.
    std::chrono::milliseconds debounce {100};  ///< Delay that lets an application finish writing the clipboard.
    std::chrono::milliseconds poll_timeout {20000};  ///< Longest time a poll waits for a change.
    std::chrono::milliseconds transfer_timeout {60000};  ///< Idle time after which an incomplete transfer is discarded.
  };

  /**
   * @brief Check that a client-supplied path stays inside its transfer directory on every platform.
   *
   * @param path UTF-8 relative path separated by forward slashes.
   * @return `true` when every component is an ordinary file name.
   */
  bool is_safe_relative_path(std::string_view path);

  /**
   * @brief List copied files and directories recursively.
   *
   * @param roots Copied files and directories.
   * @param max_bytes Largest accepted total size.
   * @param stop Cancels the listing when set.
   * @param entries Receives the list, with every directory before its content.
   * @return `ok`, `too_large` when a limit is exceeded, or `failed` when nothing could be listed.
   */
  status_e collect_entries(const std::vector<std::filesystem::path> &roots, std::uint64_t max_bytes, const std::atomic_bool &stop, std::vector<entry_t> &entries);

  /**
   * @brief Serialize a clipboard state for a client.
   *
   * @param state State to serialize.
   * @return JSON document without local paths or client certificates.
   */
  std::string to_json(const state_t &state);

  /**
   * @brief Parse and validate the file list of an upload.
   *
   * @param json JSON document sent by the client.
   * @return Validated entries, or `std::nullopt` when the list is malformed or unsafe.
   */
  std::optional<std::vector<entry_t>> parse_offer(std::string_view json);

  /**
   * @brief Parse the size of an uploaded image.
   *
   * @param json JSON document sent by the client.
   * @return Size of the PNG data in bytes, or `std::nullopt` when the document doesn't describe an image.
   */
  std::optional<std::uint64_t> parse_image_offer(std::string_view json);

  /**
   * @brief Serialize a request for the content of an offered file.
   *
   * @param request Request to serialize, or `std::nullopt` when nothing is wanted yet.
   * @return JSON document.
   */
  std::string to_json(const std::optional<read_request_t> &request);

  /**
   * @brief Compress a chunk with zlib, favoring speed over size.
   *
   * @param data Data to compress.
   * @return Compressed data, or `std::nullopt` when it would not be at least 10% smaller.
   */
  std::optional<std::string> compress_chunk(std::string_view data);

  /**
   * @brief Restore a chunk compressed with zlib.
   *
   * @param data Compressed data sent by the client.
   * @param size Exact size of the original data, limited to `MAX_CHUNK_SIZE`.
   * @return Original data, or `std::nullopt` when the data is damaged or has a different size.
   */
  std::optional<std::string> decompress_chunk(std::string_view data, std::uint64_t size);

  /**
   * @brief Synchronizes the host clipboard with streaming clients.
   * @details All state is owned by one worker thread, which also runs every callback.
   */
  class service_t {
  public:
    using state_callback_t = std::function<void(const state_t &)>;  ///< Receives the result of a poll.
    using status_callback_t = std::function<void(status_e)>;  ///< Receives the result of a simple request.
    using request_callback_t = std::function<void(status_e, const std::optional<read_request_t> &)>;  ///< Receives a request for file content, if there is one.
    using data_callback_t = std::function<void(status_e, const std::string &)>;  ///< Receives a status with file data or a transfer identifier.

    /**
     * @brief Start the service.
     *
     * @param factory Creates the platform backend.
     * @param options Limits and timing.
     */
    service_t(const backend_factory_t &factory, options_t options);

    /**
     * @brief Stop the service.
     */
    ~service_t();

    service_t(const service_t &) = delete;
    service_t &operator=(const service_t &) = delete;

    /**
     * @brief Get the available features.
     *
     * @return Bitmask of the `SUPPORT_` constants, or zero when the platform has no clipboard support.
     */
    std::uint32_t support() const;

    /**
     * @brief Stop the worker and drop all pending callbacks without running them.
     */
    void stop();

    /**
     * @brief Wait for a clipboard state that differs from the one the client knows.
     *
     * @param client Certificate of the client.
     * @param since Last sequence known to the client. Zero returns the current sequence at once, without content.
     * @param callback Receives the new state, or the unchanged sequence after the poll timeout.
     */
    void poll(std::string client, std::uint64_t since, state_callback_t callback);

    /**
     * @brief Read part of a file or image on the host clipboard.
     *
     * @param sequence Sequence of the state that listed the file.
     * @param index Index of the file in that state. Zero for an image.
     * @param offset Offset of the first byte.
     * @param length Number of bytes wanted, limited to `MAX_CHUNK_SIZE`.
     * @param compress Whether the client accepts compressed data.
     * @param pasting Whether the client pastes the files right now. The paste can continue after something else was
     * copied, but fails when the file has changed since it was copied.
     * @param callback Receives the data. It is compressed when it is smaller than the part of the file.
     */
    void read_file(std::uint64_t sequence, std::size_t index, std::uint64_t offset, std::size_t length, bool compress, bool pasting, data_callback_t callback);

    /**
     * @brief Put a client's text on the host clipboard.
     *
     * @param client Certificate of the client.
     * @param text UTF-8 text.
     * @param callback Receives the result.
     */
    void set_text(std::string client, std::string text, status_callback_t callback);

    /**
     * @brief Begin receiving files from a client, replacing its previous incomplete transfer.
     *
     * @param client Certificate of the client.
     * @param entries Validated file list.
     * @param callback Receives the transfer identifier.
     */
    void offer(std::string client, std::vector<entry_t> entries, data_callback_t callback);

    /**
     * @brief Begin receiving an image from a client, replacing its previous incomplete transfer.
     *
     * @param client Certificate of the client.
     * @param size Size of the PNG data in bytes.
     * @param callback Receives the transfer identifier. The image is sent like a file with index zero.
     */
    void offer_image(std::string client, std::uint64_t size, data_callback_t callback);

    /**
     * @brief Store the next part of an incoming file.
     *
     * @param client Certificate of the client.
     * @param id Transfer identifier.
     * @param index Index of the file in the offered list.
     * @param offset Offset of the data. Files and their parts must arrive in order.
     * @param data File data.
     * @param uncompressed_size Original size of compressed data, or `std::nullopt` when the data is not compressed.
     * @param callback Receives the result.
     */
    void write_chunk(std::string client, std::string id, std::size_t index, std::uint64_t offset, std::string data, std::optional<std::uint64_t> uncompressed_size, status_callback_t callback);

    /**
     * @brief Put a complete transfer on the host clipboard.
     *
     * @param client Certificate of the client.
     * @param id Transfer identifier.
     * @param callback Receives the result. `conflict` means that something else was copied on the host meanwhile.
     */
    void commit(std::string client, std::string id, status_callback_t callback);

    /**
     * @brief Put a client's files on the host clipboard without their content.
     * @details The client must call `pull()` to learn which content is wanted.
     *
     * @param client Certificate of the client.
     * @param entries Validated file list.
     * @param callback Receives the identifier of the offer.
     */
    void offer_deferred(std::string client, std::vector<entry_t> entries, data_callback_t callback);

    /**
     * @brief Wait until an application on the host reads a file offered by the client.
     * @details A client answers one request before it waits for the next one. Requests that are still unanswered are
     * repeated, because the response was probably lost.
     *
     * @param client Certificate of the client.
     * @param callback Receives the request, nothing after the poll timeout, or `not_found` when the client has no offers.
     */
    void pull(std::string client, request_callback_t callback);

    /**
     * @brief Answer a request for the content of an offered file.
     *
     * @param client Certificate of the client.
     * @param id Identifier of the offer.
     * @param request Identifier of the request.
     * @param data File data, or `std::nullopt` when the file can't be read.
     * @param uncompressed_size Original size of compressed data, or `std::nullopt` when the data is not compressed.
     * @param callback Receives the result. `not_found` means that the data isn't wanted anymore.
     */
    void supply(std::string client, std::string id, std::uint32_t request, std::optional<std::string> data, std::optional<std::uint64_t> uncompressed_size, status_callback_t callback);

    /**
     * @brief Remove all files offered by a client from the host clipboard.
     *
     * @param client Certificate of the client.
     * @param callback Receives the result.
     */
    void withdraw(std::string client, status_callback_t callback);

    /**
     * @brief Discard an incomplete transfer, or fail the paste of offered files.
     *
     * @param client Certificate of the client.
     * @param id Identifier of the transfer or offer.
     * @param callback Receives the result.
     */
    void cancel(std::string client, std::string id, status_callback_t callback);

  private:
    using clock_t = std::chrono::steady_clock;

    /**
     * @brief A poll waiting for a clipboard change.
     */
    struct waiter_t {
      std::uint64_t since;  ///< Last sequence known to the client.
      clock_t::time_point deadline;  ///< Time to answer without a change.
      state_callback_t callback;  ///< Receives the state.
    };

    /**
     * @brief An incomplete upload.
     */
    struct transfer_t {
      std::string id;  ///< Transfer identifier.
      std::filesystem::path directory;  ///< Private directory of the transfer. Empty for an image.
      std::vector<entry_t> entries;  ///< Offered files.
      std::size_t index = 0;  ///< Next file to receive.
      std::uint64_t offset = 0;  ///< Next offset within that file.
      std::ofstream stream;  ///< Open output file.
      bool is_image = false;  ///< Whether an image is received instead of files.
      std::string image;  ///< Received part of the image.
      std::uint64_t platform_sequence = 0;  ///< Host clipboard counter when the transfer began.
      clock_t::time_point deadline;  ///< Time at which an idle transfer is discarded.
    };

    /**
     * @brief Files offered by a client whose content is transferred when they are pasted.
     */
    struct offer_t {
      std::string client;  ///< Certificate of the client.
      std::uint64_t number;  ///< Position in the order of all offers.
      std::vector<entry_t> entries;  ///< Offered files.
      std::unique_ptr<file_offer_t> files;  ///< Files on the platform clipboard.
      std::deque<read_request_t> waiting;  ///< Requests that the client hasn't received.
      std::map<std::uint32_t, read_request_t> sent;  ///< Requests that the client hasn't answered.
    };

    /**
     * @brief A client that offers files.
     */
    struct provider_t {
      clock_t::time_point deadline;  ///< Time at which the offers of an absent client are withdrawn.
      clock_t::time_point pull_deadline;  ///< Time to answer the pull without a request.
      request_callback_t callback;  ///< Receives the next request. Empty while the client isn't waiting.
    };

    void post(std::function<void()> task);
    void run();
    clock_t::time_point next_deadline() const;
    void handle_timers();
    void handle_change();
    void publish(state_t state);
    void answer(const std::string &client, const waiter_t &waiter) const;
    void discard(const std::string &client);
    status_e begin_offer(const std::string &client, std::vector<entry_t> entries, std::string &id);
    void add_request(const std::string &id, std::uint32_t request, std::size_t index, std::uint64_t offset);
    void send_request(const std::string &client);
    void remove_offers(const std::string &client);
    offer_t *find_offer(const std::string &client, const std::string &id);
    status_e answer_request(offer_t &offer, std::uint32_t request, std::optional<std::string> data, std::optional<std::uint64_t> uncompressed_size);
    transfer_t *find_transfer(const std::string &client, const std::string &id);
    status_e begin_transfer(const std::string &client, std::vector<entry_t> entries, std::string &id);
    status_e begin_image_transfer(const std::string &client, std::uint64_t size, std::string &id);
    status_e store_chunk(transfer_t &transfer, std::size_t index, std::uint64_t offset, const std::string &data);
    status_e finish_transfer(const std::string &client, transfer_t &transfer);
    status_e load_chunk(std::uint64_t sequence, std::size_t index, std::uint64_t offset, std::size_t length, bool pasting, std::string &data);
    status_e load_image_chunk(std::size_t index, std::uint64_t offset, std::size_t length, std::string &data) const;
    static void skip_empty_entries(transfer_t &transfer);

    options_t options;
    std::unique_ptr<backend_t> backend;

    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> tasks;
    std::atomic_bool stopping {false};

    // Everything below is only accessed by the worker.
    state_t current;
    std::uint64_t platform_sequence = 0;
    std::optional<clock_t::time_point> change_deadline;
    clock_t::time_point last_poll;
    std::map<std::string, waiter_t, std::less<>> waiters;
    std::map<std::string, transfer_t, std::less<>> transfers;
    bool current_pasted = false;
    std::deque<state_t> replaced;
    std::map<std::string, offer_t, std::less<>> offers;
    std::map<std::string, provider_t, std::less<>> providers;
    std::uint64_t last_offer = 0;
    std::deque<std::filesystem::path> published;
    bool staging_cleaned = false;

    std::thread worker;
  };

  /**
   * @brief Create the clipboard backend of the current platform.
   *
   * @param on_change Called from any thread when the clipboard changes.
   * @return Backend, or `nullptr` when the platform is unsupported.
   */
  std::unique_ptr<backend_t> make_platform_backend(std::function<void()> on_change);

#ifdef _WIN32
  inline constexpr std::string_view READER_ARGUMENT = "--read-clipboard";  ///< Makes Sunshine print the clipboard content and exit.

  /**
   * @brief Write the clipboard content to the standard output for `read_in_user_process()`.
   *
   * @return Exit code of the process.
   */
  int run_reader();

  /**
   * @brief Parse the output of `run_reader()`, which is not trusted.
   *
   * @param output Complete output.
   * @return Clipboard content, or `std::nullopt` when the output is malformed.
   */
  std::optional<content_t> parse_reader_output(std::string_view output);

  /**
   * @brief Read the clipboard in a process that runs as another user.
   *
   * @param token Primary token (`HANDLE`) of the user.
   * @param executable Path to Sunshine.
   * @param desktop Window station and desktop that hold the clipboard.
   * @return Clipboard content that may be synchronized, or `std::nullopt` on failure.
   */
  std::optional<content_t> read_in_user_process(void *token, const std::filesystem::path &executable, std::wstring desktop);
#endif
}  // namespace clipboard
