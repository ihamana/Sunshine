/**
 * @file src/clipboard.cpp
 * @brief Definitions for clipboard synchronization with streaming clients.
 */
// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <set>
#include <system_error>
#include <utility>

// lib includes
#include <nlohmann/json.hpp>
#include <openssl/rand.h>
#include <zlib.h>

#ifdef _WIN32
  // platform includes
  #include <Windows.h>
#endif

// local includes
#include "clipboard.h"
#include "logging.h"
#include "utility.h"

using namespace std::literals;

namespace clipboard {
  namespace fs = std::filesystem;

  namespace {
    constexpr std::size_t MAX_PATH_SIZE = 1024;  ///< Longest relative path accepted, in bytes.
    constexpr std::size_t MAX_COMPONENT_SIZE = 255;  ///< Longest file name accepted, in bytes.
    constexpr std::size_t KEPT_TRANSFERS = 2;  ///< Received transfers kept so that a paste in progress can finish.
    constexpr std::uint64_t RESERVED_DISK_SPACE = 256 * 1024 * 1024;  ///< Disk space left free by a transfer.
    constexpr std::size_t KEPT_LISTS = 4;  ///< Replaced lists of copied files kept so that a paste in progress can finish.
    constexpr std::size_t MAX_OFFERS = 4;  ///< Most file offers of one client, including replaced ones that are still being pasted.
    constexpr std::size_t MAX_OFFERED_PATH = 259;  ///< Longest path that Windows accepts for offered files, in UTF-16 units.
    constexpr auto STALE_AGE = 24h;  ///< Age at which files left by an earlier run are deleted.
    constexpr auto SUBSCRIBER_TIMEOUT = 60s;  ///< Time after the last poll during which host changes are still read.

    /**
     * @brief Convert UTF-8 text to a native path.
     *
     * @param path UTF-8 path.
     * @return Native path.
     */
    fs::path from_utf8(const std::string_view path) {
      return fs::path {std::u8string {path.begin(), path.end()}};
    }

    /**
     * @brief Convert a native path to UTF-8.
     *
     * @param path Native path.
     * @return UTF-8 path with forward slashes, or an empty string when it cannot be represented.
     */
    std::string to_utf8(const fs::path &path) {
      try {
        const auto text = path.generic_u8string();
        return {text.begin(), text.end()};
      } catch (const std::exception &) {
        return {};
      }
    }

    /**
     * @brief Convert ASCII letters to lowercase.
     *
     * @param text Text to convert.
     * @return Converted text.
     */
    std::string to_lower(const std::string_view text) {
      std::string result {text};
      std::ranges::transform(result, result.begin(), [](const unsigned char c) {
        return static_cast<char>(c < 0x80 ? std::tolower(c) : c);
      });
      return result;
    }

    /**
     * @brief Check for names that Windows maps to devices.
     *
     * @param component File name.
     * @return `true` for reserved names, with or without an extension.
     */
    bool is_reserved_name(const std::string_view component) {
      auto stem = to_lower(component.substr(0, component.find('.')));
      stem.erase(stem.find_last_not_of(' ') + 1);
      if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" || stem == "conin$" || stem == "conout$") {
        return true;
      }
      if (!stem.starts_with("com") && !stem.starts_with("lpt")) {
        return false;
      }
      // Windows also reserves the superscript digits one to three.
      const auto suffix = stem.substr(3);
      return (suffix.size() == 1 && suffix[0] >= '0' && suffix[0] <= '9') || suffix == "\xC2\xB9" || suffix == "\xC2\xB2" || suffix == "\xC2\xB3";
    }

    /**
     * @brief Check one path component.
     *
     * @param component File name.
     * @return `true` for an ordinary file name.
     */
    bool is_safe_component(const std::string_view component) {
      if (component.empty() || component.size() > MAX_COMPONENT_SIZE || component.back() == '.' || component.back() == ' ') {
        return false;
      }
      const auto forbidden = [](const unsigned char c) {
        return c < 0x20 || R"(<>:"/\|?*)"sv.contains(static_cast<char>(c));
      };
      return std::ranges::none_of(component, forbidden) && !is_reserved_name(component);
    }

    /**
     * @brief Check whether a path redirects to another location.
     *
     * @param path Path to check.
     * @return `true` for symbolic links and Windows junctions. Cloud placeholders are ordinary files.
     */
    bool is_link(const fs::path &path) {
#ifdef _WIN32
      WIN32_FIND_DATAW data;
      const auto find = FindFirstFileW(path.c_str(), &data);
      if (find == INVALID_HANDLE_VALUE) {
        return false;
      }
      FindClose(find);
      return (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && (data.dwReserved0 == IO_REPARSE_TAG_SYMLINK || data.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
#else
      std::error_code ec;
      return fs::is_symlink(path, ec);
#endif
    }

    /**
     * @brief Choose a top-level name that is not used yet.
     *
     * @param name Preferred name.
     * @param used Lowercase names already taken. The chosen name is added.
     * @return Preferred name, with a number when another copied file has the same name.
     */
    std::string make_unique_name(const std::string &name, std::set<std::string, std::less<>> &used) {
      if (used.insert(to_lower(name)).second) {
        return name;
      }
      const auto dot = name.rfind('.');
      const auto split = dot == std::string::npos || dot == 0 ? name.size() : dot;
      for (std::size_t number = 2;; ++number) {
        auto candidate = std::format("{} ({}){}", name.substr(0, split), number, name.substr(split));
        if (used.insert(to_lower(candidate)).second) {
          return candidate;
        }
      }
    }

    /**
     * @brief Collects entries while enforcing the transfer limits.
     */
    struct collector_t {
      std::uint64_t max_bytes;  ///< Largest accepted total size.
      const std::atomic_bool &stop;  ///< Cancels the listing.
      std::vector<entry_t> &entries;  ///< Receives the list.
      std::uint64_t total = 0;  ///< Size of all files so far.

      /**
       * @brief Add a file or directory with its content.
       *
       * @param source Local path.
       * @param relative UTF-8 path sent to the client.
       * @return `false` when a limit was exceeded or the listing was canceled.
       */
      bool add(const fs::path &source, const std::string &relative) {
        std::error_code ec;
        if (stop) {
          return false;
        }
        if (!is_safe_relative_path(relative)) {
          BOOST_LOG(warning) << "Clipboard: skipping a file whose name cannot be transferred"sv;
          return true;
        }

        const auto status = fs::status(source, ec);
        if (ec || (!fs::is_directory(status) && !fs::is_regular_file(status))) {
          // The names of copied files are private, so they are never logged.
          BOOST_LOG(warning) << "Clipboard: skipping a file that cannot be accessed: type "sv << static_cast<int>(status.type()) << ", error "sv << ec.value();
          return true;
        }
        if (entries.size() >= MAX_ENTRIES) {
          return false;
        }
        if (fs::is_regular_file(status)) {
          const auto size = fs::file_size(source, ec);
          if (ec) {
            BOOST_LOG(warning) << "Clipboard: skipping a file whose size is unknown: error "sv << ec.value();
            return true;
          }
          if (size > max_bytes - total) {
            return false;
          }
          total += size;
          entries.push_back({relative, size, false, source, fs::last_write_time(source, ec)});
          return true;
        }

        entries.push_back({relative, 0, true, source});
        fs::directory_iterator iterator {source, fs::directory_options::skip_permission_denied, ec};
        for (; !ec && iterator != fs::directory_iterator {}; iterator.increment(ec)) {
          const auto &child = iterator->path();
          if (!is_link(child) && !add(child, relative + '/' + to_utf8(child.filename()))) {
            return false;
          }
        }
        return true;
      }
    };

    /**
     * @brief Create a random transfer identifier.
     *
     * @return Hexadecimal identifier, or an empty string when no random data is available.
     */
    std::string make_id() {
      std::array<unsigned char, 8> bytes;
      if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1) {
        return {};
      }
      std::string id;
      for (const auto byte : bytes) {
        id += std::format("{:02x}", byte);
      }
      return id;
    }

    /**
     * @brief Delete transfers left by an earlier run.
     *
     * @param root Directory that holds received files.
     */
    void remove_stale_transfers(const fs::path &root) {
      std::error_code ec;
      std::vector<fs::path> stale;
      const auto now = fs::file_time_type::clock::now();
      for (fs::directory_iterator iterator {root, ec}; !ec && iterator != fs::directory_iterator {}; iterator.increment(ec)) {
        std::error_code time_error;
        const auto modified = fs::last_write_time(iterator->path(), time_error);
        if (!time_error && now - modified > STALE_AGE && !is_link(iterator->path())) {
          stale.push_back(iterator->path());
        }
      }
      for (const auto &path : stale) {
        fs::remove_all(path, ec);
      }
    }
  }  // namespace

  bool is_safe_relative_path(const std::string_view path) {
    if (path.empty() || path.size() > MAX_PATH_SIZE) {
      return false;
    }
    for (std::size_t begin = 0;;) {
      const auto end = path.find('/', begin);
      if (!is_safe_component(path.substr(begin, end == std::string_view::npos ? end : end - begin))) {
        return false;
      }
      if (end == std::string_view::npos) {
        return true;
      }
      begin = end + 1;
    }
  }

  status_e collect_entries(const std::vector<std::filesystem::path> &roots, const std::uint64_t max_bytes, const std::atomic_bool &stop, std::vector<entry_t> &entries) {
    collector_t collector {max_bytes, stop, entries};
    std::set<std::string, std::less<>> names;
    for (const auto &root : roots) {
      const auto name = to_utf8(root.filename());
      if (!name.empty() && !collector.add(root, make_unique_name(name, names))) {
        entries.clear();
        return stop ? status_e::failed : status_e::too_large;
      }
    }
    return entries.empty() ? status_e::failed : status_e::ok;
  }

  std::string to_json(const state_t &state) {
    nlohmann::json json;
    json["seq"] = state.sequence;
    switch (state.kind) {
      using enum kind_e;
      case text:
        json["kind"] = "text";
        json["text"] = state.text;
        break;
      case files:
        json["kind"] = "files";
        json["files"] = nlohmann::json::array();
        for (const auto &entry : state.entries) {
          json["files"].push_back({{"path", entry.path}, {"size", entry.size}, {"dir", entry.directory}});
        }
        break;
      case image:
        json["kind"] = "image";
        json["size"] = state.image.size();
        break;
      case too_large:
        json["kind"] = "too_large";
        break;
      default:
        json["kind"] = "none";
        break;
    }
    return json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }

  std::optional<std::vector<entry_t>> parse_offer(const std::string_view json) {
    const auto document = nlohmann::json::parse(json, nullptr, false);
    if (!document.is_object() || !document.contains("files") || !document["files"].is_array()) {
      return std::nullopt;
    }
    const auto &files = document["files"];
    if (files.empty() || files.size() > MAX_ENTRIES) {
      return std::nullopt;
    }

    std::vector<entry_t> entries;
    std::set<std::string, std::less<>> paths;
    std::set<std::string, std::less<>> directories;
    for (const auto &file : files) {
      if (!file.is_object() || !file.contains("path") || !file["path"].is_string()) {
        return std::nullopt;
      }
      entry_t entry;
      entry.path = file["path"].get<std::string>();
      const auto directory = file.find("dir");
      const auto size = file.find("size");
      if (directory != file.end()) {
        if (!directory->is_boolean()) {
          return std::nullopt;
        }
        entry.directory = directory->get<bool>();
      }
      if (size != file.end()) {
        if (!size->is_number_unsigned()) {
          return std::nullopt;
        }
        entry.size = size->get<std::uint64_t>();
      }

      // Every parent must be listed first, so that no path can pass through a file.
      const auto key = to_lower(entry.path);
      const auto slash = key.rfind('/');
      if (!is_safe_relative_path(entry.path) || (entry.directory && entry.size != 0) || !paths.insert(key).second || (slash != std::string::npos && !directories.contains(key.substr(0, slash)))) {
        return std::nullopt;
      }
      if (entry.directory) {
        directories.insert(key);
      }
      entries.push_back(std::move(entry));
    }
    return entries;
  }

  std::optional<std::uint64_t> parse_image_offer(const std::string_view json) {
    const auto document = nlohmann::json::parse(json, nullptr, false);
    if (!document.is_object() || !document.contains("image") || !document["image"].is_object()) {
      return std::nullopt;
    }
    const auto &image = document["image"];
    const auto size = image.find("size");
    if (size == image.end() || !size->is_number_unsigned() || size->get<std::uint64_t>() == 0) {
      return std::nullopt;
    }
    return size->get<std::uint64_t>();
  }

  std::string to_json(const std::optional<read_request_t> &request) {
    auto json = nlohmann::json::object();
    if (request) {
      json = {{"offer", request->offer}, {"request", request->request}, {"index", request->index}, {"offset", request->offset}, {"length", request->length}};
    }
    return json.dump();
  }

  std::optional<std::string> compress_chunk(const std::string_view data) {
    // Without enough space zlib gives up early, so this also skips data that hardly shrinks.
    std::string compressed(data.size() - data.size() / 10, '\0');
    auto size = static_cast<uLongf>(compressed.size());
    if (data.empty() || compress2(reinterpret_cast<Bytef *>(compressed.data()), &size, reinterpret_cast<const Bytef *>(data.data()), static_cast<uLong>(data.size()), Z_BEST_SPEED) != Z_OK || size == data.size()) {
      return std::nullopt;
    }
    compressed.resize(size);
    return compressed;
  }

  std::optional<std::string> decompress_chunk(const std::string_view data, const std::uint64_t size) {
    if (size == 0 || size > MAX_CHUNK_SIZE || data.size() > MAX_CHUNK_SIZE) {
      return std::nullopt;
    }
    std::string original(static_cast<std::size_t>(size), '\0');
    auto restored = static_cast<uLongf>(original.size());
    if (uncompress(reinterpret_cast<Bytef *>(original.data()), &restored, reinterpret_cast<const Bytef *>(data.data()), static_cast<uLong>(data.size())) != Z_OK || restored != size) {
      return std::nullopt;
    }
    return original;
  }

  service_t::service_t(const backend_factory_t &factory, options_t options):
      options {std::move(options)} {
    current.sequence = 1;
    backend = factory([this]() {
      post([this]() {
        change_deadline = clock_t::now() + this->options.debounce;
      });
    });
    if (backend) {
      platform_sequence = backend->sequence();
      worker = std::thread {&service_t::run, this};
    }
  }

  service_t::~service_t() {
    stop();
    // The backend reports changes to members that are destroyed before it.
    backend.reset();
  }

  std::uint32_t service_t::support() const {
    if (!backend) {
      return 0;
    }
    return SUPPORT_TEXT | SUPPORT_IMAGES | (options.max_file_bytes > 0 ? SUPPORT_FILES | SUPPORT_COMPRESSION | SUPPORT_DEFERRED_FILES : 0);
  }

  void service_t::stop() {
    {
      std::scoped_lock lock {mutex};
      stopping = true;
    }
    wake.notify_all();
    if (worker.joinable()) {
      worker.join();
    }
    std::scoped_lock lock {mutex};
    tasks.clear();
  }

  void service_t::post(std::function<void()> task) {
    {
      std::scoped_lock lock {mutex};
      if (stopping) {
        return;
      }
      tasks.push_back(std::move(task));
    }
    wake.notify_one();
  }

  void service_t::run() {
    std::unique_lock lock {mutex};
    while (!stopping) {
      if (tasks.empty()) {
        wake.wait_until(lock, next_deadline(), [this]() {
          return stopping || !tasks.empty();
        });
      }
      if (stopping) {
        break;
      }
      std::function<void()> task;
      if (!tasks.empty()) {
        task = std::move(tasks.front());
        tasks.pop_front();
      }

      lock.unlock();
      try {
        if (task) {
          task();
        }
        handle_timers();
      } catch (const std::exception &e) {
        BOOST_LOG(error) << "Clipboard: request failed: "sv << e.what();
      }
      task = nullptr;
      lock.lock();
    }
    lock.unlock();

    // Release pending HTTP responses while the server is still alive.
    waiters.clear();
    providers.clear();
    offers.clear();
    while (!transfers.empty()) {
      discard(std::string {transfers.begin()->first});
    }
  }

  service_t::clock_t::time_point service_t::next_deadline() const {
    auto deadline = clock_t::now() + 1h;
    if (change_deadline) {
      deadline = std::min(deadline, *change_deadline);
    }
    for (const auto &[client, waiter] : waiters) {
      deadline = std::min(deadline, waiter.deadline);
    }
    for (const auto &[client, transfer] : transfers) {
      deadline = std::min(deadline, transfer.deadline);
    }
    for (const auto &[client, provider] : providers) {
      deadline = std::min(deadline, provider.callback ? provider.pull_deadline : provider.deadline);
    }
    return deadline;
  }

  void service_t::handle_timers() {
    const auto now = clock_t::now();
    if (change_deadline && now >= *change_deadline) {
      change_deadline.reset();
      handle_change();
    }
    for (auto it = waiters.begin(); it != waiters.end();) {
      if (now >= it->second.deadline) {
        answer(it->first, it->second);
        it = waiters.erase(it);
      } else {
        ++it;
      }
    }
    std::vector<std::string> expired;
    for (const auto &[client, transfer] : transfers) {
      if (now >= transfer.deadline) {
        expired.push_back(client);
      }
    }
    for (const auto &client : expired) {
      BOOST_LOG(info) << "Clipboard: discarding an abandoned transfer"sv;
      discard(client);
    }

    expired.clear();
    for (auto &[client, provider] : providers) {
      if (provider.callback && now >= provider.pull_deadline) {
        std::exchange(provider.callback, nullptr)(status_e::ok, std::nullopt);
      } else if (!provider.callback && now >= provider.deadline) {
        expired.push_back(client);
      }
    }
    for (const auto &client : expired) {
      BOOST_LOG(info) << "Clipboard: withdrawing the files of a client that is gone"sv;
      remove_offers(client);
    }
  }

  void service_t::handle_change() {
    const auto sequence = backend->sequence();
    if (sequence == platform_sequence) {
      return;
    }
    platform_sequence = sequence;

    state_t state;
    // Don't touch the clipboard while no client is listening.
    if (!waiters.empty() || clock_t::now() - last_poll < SUBSCRIBER_TIMEOUT) {
      auto content = backend->read();
      BOOST_LOG(info) << "Clipboard: change on the host: kind "sv << static_cast<int>(content.kind) << ", "sv << waiters.size() << " waiting clients"sv;
      state.kind = content.kind;
      if (content.kind == kind_e::text) {
        state.text = std::move(content.text);
      } else if (content.kind == kind_e::image) {
        state.image = std::move(content.image);
      } else if (content.kind == kind_e::files) {
        auto status = status_e::failed;
        if (options.max_file_bytes > 0 && !backend->run_as_user([&]() {
              status = collect_entries(content.files, options.max_file_bytes, stopping, state.entries);
            })) {
          BOOST_LOG(warning) << "Clipboard: couldn't access copied files as the current user"sv;
        }
        BOOST_LOG(info) << "Clipboard: files copied on the host: "sv << content.files.size() << " selected, "sv << state.entries.size() << " listed, status "sv << static_cast<int>(status) << ", "sv << waiters.size() << " waiting clients"sv;
        if (status == status_e::too_large) {
          state.kind = kind_e::too_large;
        } else if (status != status_e::ok) {
          state.kind = kind_e::none;
        }
      }
    }
    publish(std::move(state));
  }

  void service_t::publish(state_t state) {
    state.sequence = current.sequence + 1;
    if (std::exchange(current_pasted, false)) {
      replaced.push_back(std::move(current));
      if (replaced.size() > KEPT_LISTS) {
        replaced.pop_front();
      }
    }
    current = std::move(state);
    for (const auto &[client, waiter] : std::exchange(waiters, {})) {
      answer(client, waiter);
    }
  }

  void service_t::answer(const std::string &client, const waiter_t &waiter) const {
    // A client that is up to date, has just subscribed, or supplied the content only needs the sequence.
    if (waiter.since == 0 || waiter.since == current.sequence || current.origin == client) {
      waiter.callback({current.sequence});
    } else {
      waiter.callback(current);
    }
  }

  void service_t::poll(std::string client, const std::uint64_t since, state_callback_t callback) {
    post([this, client = std::move(client), since, callback = std::move(callback)]() mutable {
      last_poll = clock_t::now();
      // A new poll supersedes one whose connection was probably lost.
      if (const auto it = waiters.find(client); it != waiters.end()) {
        answer(client, it->second);
        waiters.erase(it);
      }
      waiter_t waiter {since, last_poll + options.poll_timeout, std::move(callback)};
      if (since != current.sequence) {
        answer(client, waiter);
      } else {
        waiters.emplace(std::move(client), std::move(waiter));
      }
    });
  }

  void service_t::read_file(const std::uint64_t sequence, const std::size_t index, const std::uint64_t offset, const std::size_t length, const bool compress, const bool pasting, data_callback_t callback) {
    post([this, sequence, index, offset, length, compress, pasting, callback = std::move(callback)]() {
      last_poll = clock_t::now();
      std::string data;
      const auto status = load_chunk(sequence, index, offset, length, pasting, data);
      if (compress && status == status_e::ok) {
        if (auto compressed = compress_chunk(data)) {
          data = std::move(*compressed);
        }
      }
      if (index == 0 && offset == 0) {
        BOOST_LOG(info) << "Clipboard: client requested copied content: status "sv << static_cast<int>(status) << ", length "sv << length << ", sent "sv << data.size() << ", compression "sv << compress;
      }
      callback(status, data);
    });
  }

  status_e service_t::load_chunk(const std::uint64_t sequence, const std::size_t index, const std::uint64_t offset, const std::size_t length, const bool pasting, std::string &data) {
    if (sequence == current.sequence && current.kind == kind_e::image) {
      return load_image_chunk(index, offset, length, data);
    }
    const auto *state = &current;
    if (pasting && sequence != current.sequence) {
      const auto it = std::ranges::find(replaced, sequence, &state_t::sequence);
      state = it != replaced.end() ? &*it : state;
    }
    if (sequence != state->sequence || state->kind != kind_e::files) {
      return status_e::conflict;
    }
    if (index >= state->entries.size() || state->entries[index].directory) {
      return status_e::not_found;
    }
    if (pasting && state == &current) {
      current_pasted = true;
    }
    const auto &entry = state->entries[index];
    if (offset > entry.size || length > MAX_CHUNK_SIZE) {
      return status_e::bad_request;
    }

    data.resize(static_cast<std::size_t>(std::min<std::uint64_t>(length, entry.size - offset)));
    auto complete = false;
    const auto impersonated = backend->run_as_user([&]() {
      std::error_code ec;
      // Never mix the content of different versions in one pasted file.
      if (pasting && state->origin.empty() && (fs::file_size(entry.source, ec) != entry.size || ec || fs::last_write_time(entry.source, ec) != entry.modified || ec)) {
        return;
      }
      std::ifstream stream {entry.source, std::ios::binary};
      stream.seekg(static_cast<std::streamoff>(offset));
      stream.read(data.data(), static_cast<std::streamsize>(data.size()));
      complete = stream && static_cast<std::size_t>(stream.gcount()) == data.size();
    });
    if (!complete) {
      BOOST_LOG(warning) << "Clipboard: couldn't read a copied file: size "sv << entry.size << ", offset "sv << offset << ", as user "sv << impersonated;
      data.clear();
      return status_e::failed;
    }
    return status_e::ok;
  }

  status_e service_t::load_image_chunk(const std::size_t index, const std::uint64_t offset, const std::size_t length, std::string &data) const {
    if (index != 0) {
      return status_e::not_found;
    }
    if (offset > current.image.size() || length > MAX_CHUNK_SIZE) {
      return status_e::bad_request;
    }
    data = current.image.substr(static_cast<std::size_t>(offset), length);
    return status_e::ok;
  }

  void service_t::set_text(std::string client, std::string text, status_callback_t callback) {
    post([this, client = std::move(client), text = std::move(text), callback = std::move(callback)]() mutable {
      if (text.size() > MAX_TEXT_SIZE) {
        callback(status_e::too_large);
        return;
      }
      if (text.empty() || !backend->write_text(text)) {
        callback(text.empty() ? status_e::bad_request : status_e::failed);
        return;
      }
      platform_sequence = backend->sequence();
      state_t state;
      state.kind = kind_e::text;
      state.text = std::move(text);
      state.origin = std::move(client);
      publish(std::move(state));
      callback(status_e::ok);
    });
  }

  void service_t::offer(std::string client, std::vector<entry_t> entries, data_callback_t callback) {
    post([this, client = std::move(client), entries = std::move(entries), callback = std::move(callback)]() mutable {
      std::string id;
      const auto status = begin_transfer(client, std::move(entries), id);
      callback(status, id);
    });
  }

  status_e service_t::begin_transfer(const std::string &client, std::vector<entry_t> entries, std::string &id) {
    discard(client);

    std::uint64_t total = 0;
    for (const auto &entry : entries) {
      if (entry.size > options.max_file_bytes - total) {
        return status_e::too_large;
      }
      total += entry.size;
    }
    const auto root = backend->staging_root();
    id = make_id();
    if (options.max_file_bytes == 0 || root.empty() || id.empty()) {
      return status_e::failed;
    }

    auto status = status_e::failed;
    transfer_t transfer;
    transfer.id = id;
    transfer.directory = root / id;
    transfer.entries = std::move(entries);
    backend->run_as_user([&]() {
      std::error_code ec;
      fs::create_directories(root, ec);
      if (!staging_cleaned) {
        remove_stale_transfers(root);
        staging_cleaned = true;
      }
      if (const auto space = fs::space(root, ec); !ec && (space.available < RESERVED_DISK_SPACE || space.available - RESERVED_DISK_SPACE < total)) {
        status = status_e::no_space;
        return;
      }
      if (!fs::create_directory(transfer.directory, ec) || ec) {
        return;
      }
      for (auto &entry : transfer.entries) {
        entry.source = transfer.directory / from_utf8(entry.path);
        if (entry.directory) {
          fs::create_directory(entry.source, ec);
        } else if (entry.size == 0 && !std::ofstream {entry.source, std::ios::binary}) {
          ec = std::make_error_code(std::errc::io_error);
        }
        if (ec) {
          std::error_code cleanup_error;
          fs::remove_all(transfer.directory, cleanup_error);
          return;
        }
      }
      status = status_e::ok;
    });
    if (status != status_e::ok) {
      return status;
    }

    skip_empty_entries(transfer);
    transfer.platform_sequence = backend->sequence();
    transfer.deadline = clock_t::now() + options.transfer_timeout;
    transfers.emplace(client, std::move(transfer));
    return status_e::ok;
  }

  void service_t::offer_image(std::string client, const std::uint64_t size, data_callback_t callback) {
    post([this, client = std::move(client), size, callback = std::move(callback)]() {
      std::string id;
      const auto status = begin_image_transfer(client, size, id);
      callback(status, id);
    });
  }

  status_e service_t::begin_image_transfer(const std::string &client, const std::uint64_t size, std::string &id) {
    discard(client);
    if (size > MAX_IMAGE_SIZE) {
      return status_e::too_large;
    }
    id = make_id();
    if (id.empty()) {
      return status_e::failed;
    }

    transfer_t transfer;
    transfer.id = id;
    transfer.is_image = true;
    transfer.entries = {{{}, size}};
    transfer.platform_sequence = backend->sequence();
    transfer.deadline = clock_t::now() + options.transfer_timeout;
    transfers.emplace(client, std::move(transfer));
    return status_e::ok;
  }

  void service_t::skip_empty_entries(transfer_t &transfer) {
    while (transfer.index < transfer.entries.size() && transfer.entries[transfer.index].size == 0) {
      ++transfer.index;
    }
  }

  void service_t::write_chunk(std::string client, std::string id, const std::size_t index, const std::uint64_t offset, std::string data, const std::optional<std::uint64_t> uncompressed_size, status_callback_t callback) {
    post([this, client = std::move(client), id = std::move(id), index, offset, data = std::move(data), uncompressed_size, callback = std::move(callback)]() mutable {
      auto *transfer = find_transfer(client, id);
      if (!transfer) {
        callback(status_e::not_found);
        return;
      }
      auto status = status_e::bad_request;
      if (uncompressed_size) {
        if (const auto original = decompress_chunk(data, *uncompressed_size)) {
          status = store_chunk(*transfer, index, offset, *original);
        }
      } else {
        status = store_chunk(*transfer, index, offset, data);
      }
      if (status == status_e::ok) {
        transfer->deadline = clock_t::now() + options.transfer_timeout;
      } else {
        discard(client);
      }
      callback(status);
    });
  }

  status_e service_t::store_chunk(transfer_t &transfer, const std::size_t index, const std::uint64_t offset, const std::string &data) {
    if (index != transfer.index || index >= transfer.entries.size() || offset != transfer.offset || data.empty() || data.size() > MAX_CHUNK_SIZE) {
      return status_e::bad_request;
    }
    const auto &entry = transfer.entries[index];
    if (data.size() > entry.size - offset) {
      return status_e::bad_request;
    }
    if (transfer.is_image) {
      transfer.image += data;
      transfer.offset += data.size();
      transfer.index = transfer.offset == entry.size ? 1 : 0;
      return status_e::ok;
    }
    if (offset == 0) {
      // The handle keeps the user's access after the impersonation ends.
      backend->run_as_user([&]() {
        transfer.stream.open(entry.source, std::ios::binary | std::ios::trunc);
      });
    }
    if (!transfer.stream.is_open() || !transfer.stream.write(data.data(), static_cast<std::streamsize>(data.size()))) {
      return status_e::failed;
    }
    transfer.offset += data.size();
    if (transfer.offset == entry.size) {
      transfer.stream.close();
      if (!transfer.stream) {
        return status_e::failed;
      }
      transfer.offset = 0;
      ++transfer.index;
      skip_empty_entries(transfer);
    }
    return status_e::ok;
  }

  void service_t::commit(std::string client, std::string id, status_callback_t callback) {
    post([this, client = std::move(client), id = std::move(id), callback = std::move(callback)]() {
      auto *transfer = find_transfer(client, id);
      if (!transfer) {
        callback(status_e::not_found);
        return;
      }
      const auto status = finish_transfer(client, *transfer);
      if (status == status_e::ok) {
        transfers.erase(client);
      } else {
        discard(client);
      }
      callback(status);
    });
  }

  status_e service_t::finish_transfer(const std::string &client, transfer_t &transfer) {
    if (transfer.index != transfer.entries.size()) {
      return status_e::bad_request;
    }
    // The last copy wins, even when an older transfer finishes later.
    if (backend->sequence() != transfer.platform_sequence) {
      return status_e::conflict;
    }

    if (transfer.is_image) {
      if (!backend->write_image(transfer.image)) {
        return status_e::failed;
      }
      platform_sequence = backend->sequence();
      state_t state;
      state.kind = kind_e::image;
      state.image = std::move(transfer.image);
      state.origin = client;
      publish(std::move(state));
      return status_e::ok;
    }

    std::vector<fs::path> files;
    for (const auto &entry : transfer.entries) {
      if (!entry.path.contains('/')) {
        files.push_back(entry.source);
      }
    }
    if (!backend->write_files(files)) {
      return status_e::failed;
    }
    platform_sequence = backend->sequence();

    published.push_back(transfer.directory);
    while (published.size() > KEPT_TRANSFERS) {
      backend->run_as_user([this]() {
        std::error_code ec;
        fs::remove_all(published.front(), ec);
      });
      published.pop_front();
    }

    state_t state;
    state.kind = kind_e::files;
    state.entries = std::move(transfer.entries);
    state.origin = client;
    publish(std::move(state));
    return status_e::ok;
  }

  void service_t::cancel(std::string client, std::string id, status_callback_t callback) {
    post([this, client = std::move(client), id = std::move(id), callback = std::move(callback)]() {
      auto found = find_transfer(client, id) != nullptr;
      if (found) {
        discard(client);
      } else if (auto *offer = find_offer(client, id)) {
        offer->waiting.clear();
        offer->sent.clear();
        offer->files->cancel();
        found = true;
      }
      callback(found ? status_e::ok : status_e::not_found);
    });
  }

  void service_t::offer_deferred(std::string client, std::vector<entry_t> entries, data_callback_t callback) {
    post([this, client = std::move(client), entries = std::move(entries), callback = std::move(callback)]() mutable {
      std::string id;
      const auto status = begin_offer(client, std::move(entries), id);
      callback(status, id);
    });
  }

  status_e service_t::begin_offer(const std::string &client, std::vector<entry_t> entries, std::string &id) {
    // This replaces files that the client is still sending.
    discard(client);

    std::uint64_t total = 0;
    for (const auto &entry : entries) {
      if (entry.size > options.max_file_bytes - total) {
        return status_e::too_large;
      }
      total += entry.size;
      if (from_utf8(entry.path).u16string().size() > MAX_OFFERED_PATH) {
        return status_e::bad_request;
      }
    }
    id = make_id();
    if (options.max_file_bytes == 0 || id.empty()) {
      return status_e::failed;
    }

    auto oldest = offers.end();
    std::size_t count = 0;
    for (auto it = offers.begin(); it != offers.end(); ++it) {
      if (it->second.client == client) {
        ++count;
        oldest = oldest == offers.end() || it->second.number < oldest->second.number ? it : oldest;
      }
    }
    if (count >= MAX_OFFERS) {
      offers.erase(oldest);
    }

    auto files = backend->offer_files(entries, {[this, id](const std::uint32_t request, const std::size_t index, const std::uint64_t offset) {
                                                  post([this, id, request, index, offset]() {
                                                    add_request(id, request, index, offset);
                                                  });
                                                },
                                                [this, id]() {
                                                  post([this, id]() {
                                                    offers.erase(id);
                                                  });
                                                }});
    if (!files) {
      return status_e::failed;
    }
    platform_sequence = backend->sequence();
    BOOST_LOG(info) << "Clipboard: a client offers "sv << entries.size() << " files and directories"sv;
    offers.emplace(id, offer_t {client, ++last_offer, std::move(entries), std::move(files), {}, {}});
    providers[client].deadline = clock_t::now() + options.transfer_timeout;

    // Other clients can't get the files, because their content isn't on the host.
    state_t state;
    state.origin = client;
    publish(std::move(state));
    return status_e::ok;
  }

  void service_t::add_request(const std::string &id, const std::uint32_t request, const std::size_t index, const std::uint64_t offset) {
    const auto it = offers.find(id);
    if (it == offers.end()) {
      return;
    }
    auto &offer = it->second;
    if (index >= offer.entries.size() || offset >= offer.entries[index].size) {
      offer.files->supply(request, std::nullopt);
      return;
    }
    if (offset == 0) {
      BOOST_LOG(info) << "Clipboard: pasting an offered file: size "sv << offer.entries[index].size;
    }
    offer.waiting.push_back({id, request, index, offset, std::min<std::uint64_t>(MAX_CHUNK_SIZE, offer.entries[index].size - offset)});
    send_request(offer.client);
  }

  void service_t::send_request(const std::string &client) {
    const auto provider = providers.find(client);
    if (provider == providers.end() || !provider->second.callback) {
      return;
    }
    for (auto &[id, offer] : offers) {
      if (offer.client == client && !offer.waiting.empty()) {
        const auto request = offer.waiting.front();
        offer.waiting.pop_front();
        offer.sent.emplace(request.request, request);
        std::exchange(provider->second.callback, nullptr)(status_e::ok, request);
        return;
      }
    }
  }

  void service_t::pull(std::string client, request_callback_t callback) {
    post([this, client = std::move(client), callback = std::move(callback)]() mutable {
      auto found = false;
      for (auto &[id, offer] : offers) {
        if (offer.client == client) {
          found = true;
          for (const auto &[number, request] : std::exchange(offer.sent, {})) {
            offer.waiting.push_front(request);
          }
        }
      }
      const auto it = providers.find(client);
      // A new request supersedes one whose connection was probably lost.
      if (it != providers.end() && it->second.callback) {
        std::exchange(it->second.callback, nullptr)(status_e::ok, std::nullopt);
      }
      if (!found) {
        if (it != providers.end()) {
          providers.erase(it);
        }
        callback(status_e::not_found, std::nullopt);
        return;
      }
      const auto now = clock_t::now();
      providers[client] = {now + options.transfer_timeout, now + options.poll_timeout, std::move(callback)};
      send_request(client);
    });
  }

  void service_t::supply(std::string client, std::string id, const std::uint32_t request, std::optional<std::string> data, const std::optional<std::uint64_t> uncompressed_size, status_callback_t callback) {
    post([this, client = std::move(client), id = std::move(id), request, data = std::move(data), uncompressed_size, callback = std::move(callback)]() mutable {
      auto *offer = find_offer(client, id);
      if (!offer) {
        callback(status_e::not_found);
        return;
      }
      providers[client].deadline = clock_t::now() + options.transfer_timeout;
      callback(answer_request(*offer, request, std::move(data), uncompressed_size));
    });
  }

  status_e service_t::answer_request(offer_t &offer, const std::uint32_t request, std::optional<std::string> data, const std::optional<std::uint64_t> uncompressed_size) {
    const auto it = offer.sent.find(request);
    if (it == offer.sent.end()) {
      return status_e::not_found;
    }
    const auto length = it->second.length;
    offer.sent.erase(it);
    if (!data) {
      BOOST_LOG(warning) << "Clipboard: the client couldn't read an offered file"sv;
      offer.files->supply(request, std::nullopt);
      return status_e::ok;
    }
    if (uncompressed_size) {
      data = decompress_chunk(*data, *uncompressed_size);
    }
    if (!data || data->empty() || data->size() > length) {
      offer.files->supply(request, std::nullopt);
      return status_e::bad_request;
    }
    offer.files->supply(request, std::move(data));
    return status_e::ok;
  }

  void service_t::withdraw(std::string client, status_callback_t callback) {
    post([this, client = std::move(client), callback = std::move(callback)]() {
      remove_offers(client);
      callback(status_e::ok);
    });
  }

  void service_t::remove_offers(const std::string &client) {
    std::erase_if(offers, [&client](const auto &item) {
      return item.second.client == client;
    });
    if (const auto it = providers.find(client); it != providers.end()) {
      if (it->second.callback) {
        it->second.callback(status_e::not_found, std::nullopt);
      }
      providers.erase(it);
    }
  }

  service_t::offer_t *service_t::find_offer(const std::string &client, const std::string &id) {
    const auto it = offers.find(id);
    return it != offers.end() && it->second.client == client ? &it->second : nullptr;
  }

  service_t::transfer_t *service_t::find_transfer(const std::string &client, const std::string &id) {
    const auto it = transfers.find(client);
    return it != transfers.end() && it->second.id == id ? &it->second : nullptr;
  }

  void service_t::discard(const std::string &client) {
    const auto it = transfers.find(client);
    if (it == transfers.end()) {
      return;
    }
    if (!it->second.is_image) {
      it->second.stream.close();
      backend->run_as_user([&]() {
        std::error_code ec;
        fs::remove_all(it->second.directory, ec);
      });
    }
    transfers.erase(it);
  }

#ifndef _WIN32
  std::unique_ptr<backend_t> make_platform_backend(std::function<void()>) {
    return nullptr;
  }
#endif
}  // namespace clipboard
