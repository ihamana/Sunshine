/**
 * @file tests/unit/test_clipboard.cpp
 * @brief Test src/clipboard.* and its HTTPS endpoints.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <atomic>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>
#include <Simple-Web-Server/client_https.hpp>

// local includes
#include <src/clipboard.h>
#include <src/crypto.h>
#include <src/nvhttp.h>
#include <src/uuid.h>

#ifdef _WIN32
  // platform includes
  #include <Windows.h>
#endif

namespace {
  using namespace std::chrono_literals;
  using namespace std::literals;
  namespace fs = std::filesystem;
  using clipboard::kind_e;
  using clipboard::status_e;

  /**
   * @brief Files offered on the fake clipboard.
   */
  struct fake_offer_state_t {
    std::vector<clipboard::entry_t> entries;  ///< Offered files.
    clipboard::offer_callbacks_t callbacks;  ///< Reports events to the service.
    std::vector<std::pair<std::uint32_t, std::optional<std::string>>> answers;  ///< Answered requests.
    int cancellations = 0;  ///< Number of canceled pastes.
    bool withdrawn = false;  ///< Whether the service removed the files.
  };

  /**
   * @brief Clipboard content shared between a test and its fake backend.
   */
  struct fake_clipboard_t {
    std::mutex mutex;  ///< Protects the content.
    std::uint64_t sequence = 1;  ///< Change counter.
    clipboard::content_t content;  ///< Current content.
    fs::path staging;  ///< Directory for received files.
    std::atomic_bool user_available {true};  ///< Whether a user is logged in.
    std::atomic_bool writable {true};  ///< Whether writes succeed.
    std::atomic_int reads {0};  ///< Number of times the content was read.
    std::function<void()> on_change;  ///< Notifies the service.
    std::vector<fake_offer_state_t> offers;  ///< Files offered so far.

    /**
     * @brief Simulate an application copying content.
     * @param copied New content.
     */
    void copy(clipboard::content_t copied) {
      {
        std::scoped_lock lock {mutex};
        content = std::move(copied);
        ++sequence;
      }
      on_change();
    }
  };

  /**
   * @brief Records what the service does with offered files.
   */
  class fake_offer_t: public clipboard::file_offer_t {
  public:
    fake_offer_t(std::shared_ptr<fake_clipboard_t> clipboard, const std::size_t number):
        clipboard {std::move(clipboard)},
        number {number} {
    }

    ~fake_offer_t() override {
      std::scoped_lock lock {clipboard->mutex};
      clipboard->offers[number].withdrawn = true;
    }

    void supply(const std::uint32_t request, std::optional<std::string> data) override {
      std::scoped_lock lock {clipboard->mutex};
      clipboard->offers[number].answers.emplace_back(request, std::move(data));
    }

    void cancel() override {
      std::scoped_lock lock {clipboard->mutex};
      ++clipboard->offers[number].cancellations;
    }

  private:
    std::shared_ptr<fake_clipboard_t> clipboard;
    std::size_t number;
  };

  /**
   * @brief Backend operating on a fake clipboard.
   */
  class fake_backend_t: public clipboard::backend_t {
  public:
    explicit fake_backend_t(std::shared_ptr<fake_clipboard_t> clipboard):
        clipboard {std::move(clipboard)} {
    }

    std::uint64_t sequence() override {
      std::scoped_lock lock {clipboard->mutex};
      return clipboard->sequence;
    }

    clipboard::content_t read() override {
      std::scoped_lock lock {clipboard->mutex};
      ++clipboard->reads;
      return clipboard->content;
    }

    bool write_text(const std::string &text) override {
      return write({kind_e::text, text, {}});
    }

    bool write_files(const std::vector<fs::path> &files) override {
      return write({kind_e::files, {}, files});
    }

    bool write_image(const std::string &png) override {
      return write({kind_e::image, {}, {}, png});
    }

    std::unique_ptr<clipboard::file_offer_t> offer_files(const std::vector<clipboard::entry_t> &entries, clipboard::offer_callbacks_t callbacks) override {
      if (!write({})) {
        return nullptr;
      }
      std::scoped_lock lock {clipboard->mutex};
      clipboard->offers.push_back({entries, std::move(callbacks), {}, 0, false});
      return std::make_unique<fake_offer_t>(clipboard, clipboard->offers.size() - 1);
    }

    fs::path staging_root() override {
      return clipboard->user_available ? clipboard->staging : fs::path {};
    }

    bool run_as_user(const std::function<void()> &operation) override {
      if (!clipboard->user_available) {
        return false;
      }
      operation();
      return true;
    }

  private:
    bool write(clipboard::content_t content) {
      if (!clipboard->writable) {
        return false;
      }
      std::scoped_lock lock {clipboard->mutex};
      clipboard->content = std::move(content);
      ++clipboard->sequence;
      return true;
    }

    std::shared_ptr<fake_clipboard_t> clipboard;
  };

  /**
   * @brief Read a whole file.
   * @param path File to read.
   * @return File content.
   */
  std::string read_all(const fs::path &path) {
    std::ifstream stream {path, std::ios::binary};
    return {std::istreambuf_iterator<char> {stream}, {}};
  }

  /**
   * @brief Runs the service with a fake clipboard and a private directory.
   */
  struct ClipboardServiceTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      scratch = fs::path {SUNSHINE_TEST_BIN_DIR} / ("clipboard-" + uuid_util::uuid_t::generate().string());
      fs::create_directories(scratch / "source");
      fake->staging = scratch / "staging";
      options.max_file_bytes = 1000;
      options.debounce = 1ms;
      options.poll_timeout = 10s;
    }

    void TearDown() override {
      service.reset();
      std::error_code ec;
      fs::remove_all(scratch, ec);
      BaseTest::TearDown();
    }

    /**
     * @brief Start the service with the configured options.
     */
    void start() {
      service = std::make_unique<clipboard::service_t>([this](std::function<void()> on_change) {
        fake->on_change = std::move(on_change);
        return std::make_unique<fake_backend_t>(fake);
      },
                                                       options);
    }

    /**
     * @brief Start waiting for a state.
     * @param client Client certificate.
     * @param since Last known sequence.
     * @return Future state.
     */
    std::future<clipboard::state_t> poll_async(const std::string &client, std::uint64_t since) {
      auto promise = std::make_shared<std::promise<clipboard::state_t>>();
      service->poll(client, since, [promise](const auto &state) {
        promise->set_value(state);
      });
      return promise->get_future();
    }

    clipboard::state_t poll(const std::string &client, std::uint64_t since) {
      return poll_async(client, since).get();
    }

    /**
     * @brief Run a request that reports only a status.
     * @param request Receives the callback.
     * @return Reported status.
     */
    static status_e wait(const std::function<void(clipboard::service_t::status_callback_t)> &request) {
      auto promise = std::make_shared<std::promise<status_e>>();
      request([promise](const status_e status) {
        promise->set_value(status);
      });
      return promise->get_future().get();
    }

    std::pair<status_e, std::string> offer(const std::string &client, std::vector<clipboard::entry_t> entries) {
      auto promise = std::make_shared<std::promise<std::pair<status_e, std::string>>>();
      service->offer(client, std::move(entries), [promise](const status_e status, const std::string &id) {
        promise->set_value({status, id});
      });
      return promise->get_future().get();
    }

    std::pair<status_e, std::string> offer_image(const std::string &client, std::uint64_t size) {
      auto promise = std::make_shared<std::promise<std::pair<status_e, std::string>>>();
      service->offer_image(client, size, [promise](const status_e status, const std::string &id) {
        promise->set_value({status, id});
      });
      return promise->get_future().get();
    }

    std::pair<status_e, std::string> read(std::uint64_t sequence, std::size_t index, std::uint64_t offset, std::size_t length, bool compress = false, bool pasting = false) {
      auto promise = std::make_shared<std::promise<std::pair<status_e, std::string>>>();
      service->read_file(sequence, index, offset, length, compress, pasting, [promise](const status_e status, const std::string &data) {
        promise->set_value({status, data});
      });
      return promise->get_future().get();
    }

    status_e chunk(const std::string &client, const std::string &id, std::size_t index, std::uint64_t offset, const std::string &data, std::optional<std::uint64_t> uncompressed_size = std::nullopt) {
      return wait([&](auto callback) {
        service->write_chunk(client, id, index, offset, data, uncompressed_size, std::move(callback));
      });
    }

    std::pair<status_e, std::string> offer_deferred(const std::string &client, std::vector<clipboard::entry_t> entries) {
      auto promise = std::make_shared<std::promise<std::pair<status_e, std::string>>>();
      service->offer_deferred(client, std::move(entries), [promise](const status_e status, const std::string &id) {
        promise->set_value({status, id});
      });
      return promise->get_future().get();
    }

    using pull_result_t = std::pair<status_e, std::optional<clipboard::read_request_t>>;

    std::future<pull_result_t> pull(const std::string &client) {
      auto promise = std::make_shared<std::promise<pull_result_t>>();
      service->pull(client, [promise](const status_e status, const auto &request) {
        promise->set_value({status, request});
      });
      return promise->get_future();
    }

    status_e supply(const std::string &client, const clipboard::read_request_t &request, std::optional<std::string> data, std::optional<std::uint64_t> uncompressed_size = std::nullopt) {
      return wait([&](auto callback) {
        service->supply(client, request.offer, request.request, std::move(data), uncompressed_size, std::move(callback));
      });
    }

    /**
     * @brief Get a copy of the state of an offer.
     * @param number Position in the order of all offers.
     * @return State of the offer.
     */
    fake_offer_state_t offered(const std::size_t number) const {
      std::scoped_lock lock {fake->mutex};
      return fake->offers.at(number);
    }

    status_e commit(const std::string &client, const std::string &id) {
      return wait([&](auto callback) {
        service->commit(client, id, std::move(callback));
      });
    }

    status_e set_text(const std::string &client, const std::string &text) {
      return wait([&](auto callback) {
        service->set_text(client, text, std::move(callback));
      });
    }

    std::shared_ptr<fake_clipboard_t> fake = std::make_shared<fake_clipboard_t>();
    clipboard::options_t options;
    fs::path scratch;
    std::unique_ptr<clipboard::service_t> service;
  };

  TEST(ClipboardPathTest, AcceptsOrdinaryNames) {
    for (const auto *path : {"a.txt", "folder/file", "\xE6\xAA\x94\xE6\xA1\x88 \xF0\x9F\x98\x80.txt", ".hidden", "com10", "console", "a..b"}) {
      EXPECT_TRUE(clipboard::is_safe_relative_path(path)) << path;
    }
  }

  TEST(ClipboardPathTest, RejectsUnsafeNames) {
    for (const auto &path : {""s, "/a"s, "a/"s, "a//b"s, ".."s, "a/../b"s, "."s, "C:/a"s, "a\\b"s, "a:stream"s, "a."s, "a "s, "a\nb"s, "a\0b"s, "CON"s, "nul.txt"s, "x/Com1.log"s, "LPT\xC2\xB9"s, "aux .c"s, "a*"s, std::string(256, 'a')}) {
      EXPECT_FALSE(clipboard::is_safe_relative_path(path)) << path;
    }
    std::string deep = "a";
    while (deep.size() <= 1024) {
      deep += "/a";
    }
    EXPECT_FALSE(clipboard::is_safe_relative_path(deep));
  }

  TEST(ClipboardOfferTest, ParsesValidLists) {
    const auto entries = clipboard::parse_offer(R"({"files":[{"path":"d","dir":true},{"path":"d/a","size":5},{"path":"b","size":0,"dir":false}]})");
    ASSERT_TRUE(entries);
    ASSERT_EQ(entries->size(), 3);
    EXPECT_TRUE((*entries)[0].directory);
    EXPECT_EQ((*entries)[1].path, "d/a");
    EXPECT_EQ((*entries)[1].size, 5);
  }

  TEST(ClipboardOfferTest, RejectsInvalidLists) {
    for (const auto *json : {
           "",
           "[]",
           "{}",
           R"({"files":1})",
           R"({"files":[]})",
           R"({"files":[1]})",
           R"({"files":[{"size":1}]})",
           R"({"files":[{"path":1}]})",
           R"({"files":[{"path":"../a"}]})",
           R"({"files":[{"path":"a","size":-1}]})",
           R"({"files":[{"path":"a","dir":1}]})",
           R"({"files":[{"path":"a","dir":true,"size":1}]})",
           R"({"files":[{"path":"a"},{"path":"A"}]})",
           R"({"files":[{"path":"d/a"}]})",
           R"({"files":[{"path":"d"},{"path":"d/a"}]})",
         }) {
      EXPECT_FALSE(clipboard::parse_offer(json)) << json;
    }
  }

  TEST(ClipboardOfferTest, ParsesImages) {
    EXPECT_EQ(clipboard::parse_image_offer(R"({"image":{"size":5}})"), 5);
    for (const auto *json : {"", "[]", "{}", R"({"files":[]})", R"({"image":1})", R"({"image":{}})", R"({"image":{"size":0}})", R"({"image":{"size":-1}})", R"({"image":{"size":"1"}})"}) {
      EXPECT_FALSE(clipboard::parse_image_offer(json)) << json;
    }
  }

  TEST(ClipboardJsonTest, OmitsPrivateFields) {
    clipboard::state_t state;
    state.sequence = 7;
    state.kind = kind_e::files;
    state.origin = "certificate";
    state.entries = {{"a", 3, false, "secret-location"}};
    EXPECT_EQ(nlohmann::json::parse(clipboard::to_json(state)), nlohmann::json::parse(R"({"seq":7,"kind":"files","files":[{"path":"a","size":3,"dir":false}]})"));

    state.kind = kind_e::text;
    state.text = "invalid \xFF";
    EXPECT_EQ(nlohmann::json::parse(clipboard::to_json(state))["kind"], "text");
    state.kind = kind_e::image;
    state.image = "png";
    state.text.clear();
    EXPECT_EQ(nlohmann::json::parse(clipboard::to_json(state)), nlohmann::json::parse(R"({"seq":7,"kind":"image","size":3})"));
    state.kind = kind_e::too_large;
    EXPECT_EQ(nlohmann::json::parse(clipboard::to_json(state))["kind"], "too_large");
    state.kind = kind_e::none;
    EXPECT_EQ(nlohmann::json::parse(clipboard::to_json(state))["kind"], "none");
  }

  /**
   * @brief Create data that can't be compressed.
   * @param size Number of bytes.
   * @return Pseudo-random data.
   */
  std::string make_noise(const std::size_t size) {
    std::mt19937 generator {42};
    std::string data(size, '\0');
    for (auto &byte : data) {
      byte = static_cast<char>(generator());
    }
    return data;
  }

  TEST(ClipboardCompressionTest, RestoresCompressedData) {
    for (const auto &data : {std::string(clipboard::MAX_CHUNK_SIZE, '\0'), std::string(100, 'a'), make_noise(1000) + std::string(1000, 'b')}) {
      const auto compressed = clipboard::compress_chunk(data);
      ASSERT_TRUE(compressed);
      EXPECT_LE(compressed->size(), data.size() - data.size() / 10);
      EXPECT_TRUE(clipboard::decompress_chunk(*compressed, data.size()) == data);
    }
  }

  TEST(ClipboardCompressionTest, KeepsDataThatHardlyShrinks) {
    for (const auto &data : {""s, "a"s, "0123456789"s, make_noise(100'000), make_noise(95'000) + std::string(5000, 'a')}) {
      EXPECT_FALSE(clipboard::compress_chunk(data)) << data.size();
    }
  }

  TEST(ClipboardCompressionTest, RejectsInvalidData) {
    const std::string data(10'000, 'a');
    const auto compressed = clipboard::compress_chunk(data).value();
    EXPECT_FALSE(clipboard::decompress_chunk(compressed, data.size() - 1));
    EXPECT_FALSE(clipboard::decompress_chunk(compressed, data.size() + 1));
    EXPECT_FALSE(clipboard::decompress_chunk(compressed, 0));
    EXPECT_FALSE(clipboard::decompress_chunk(compressed, clipboard::MAX_CHUNK_SIZE + 1));
    EXPECT_FALSE(clipboard::decompress_chunk(compressed.substr(0, compressed.size() - 1), data.size()));
    EXPECT_FALSE(clipboard::decompress_chunk("", 1));
    EXPECT_FALSE(clipboard::decompress_chunk("not compressed", 14));
    auto damaged = compressed;
    damaged.back() ^= 1;
    EXPECT_FALSE(clipboard::decompress_chunk(damaged, data.size()));
  }

  TEST_F(ClipboardServiceTest, ReportsSupport) {
    start();
    EXPECT_EQ(service->support(), clipboard::SUPPORT_TEXT | clipboard::SUPPORT_IMAGES | clipboard::SUPPORT_FILES | clipboard::SUPPORT_COMPRESSION | clipboard::SUPPORT_DEFERRED_FILES);
    options.max_file_bytes = 0;
    start();
    EXPECT_EQ(service->support(), clipboard::SUPPORT_TEXT | clipboard::SUPPORT_IMAGES);
    const clipboard::service_t unsupported {[](const auto &) {
                                              return nullptr;
                                            },
                                            options};
    EXPECT_EQ(unsupported.support(), 0);
  }

  TEST_F(ClipboardServiceTest, FirstPollOmitsExistingContent) {
    start();
    const auto base = poll("a", 0);
    fake->copy({kind_e::text, "copied", {}});
    ASSERT_EQ(poll("a", base.sequence).text, "copied");
    const auto state = poll("b", 0);
    EXPECT_GT(state.sequence, base.sequence);
    EXPECT_EQ(state.kind, kind_e::none);
  }

  TEST_F(ClipboardServiceTest, IgnoresChangesWithoutListeners) {
    start();
    fake->copy({kind_e::text, "private", {}});
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(poll("a", 0).kind, kind_e::none);
    EXPECT_EQ(fake->reads, 0);
  }

  TEST_F(ClipboardServiceTest, PollTimesOutWithoutChange) {
    options.poll_timeout = 20ms;
    start();
    const auto base = poll("a", 0);
    const auto state = poll("a", base.sequence);
    EXPECT_EQ(state.sequence, base.sequence);
    EXPECT_EQ(state.kind, kind_e::none);
  }

  TEST_F(ClipboardServiceTest, NewPollSupersedesOldPoll) {
    start();
    const auto base = poll("a", 0);
    auto first = poll_async("a", base.sequence);
    auto second = poll_async("a", base.sequence);
    EXPECT_EQ(first.get().sequence, base.sequence);
    fake->copy({kind_e::text, "text", {}});
    EXPECT_EQ(second.get().text, "text");
  }

  TEST_F(ClipboardServiceTest, ClientTextIsNotEchoedButReachesOthers) {
    start();
    const auto base = poll("a", 0);
    auto own = poll_async("a", base.sequence);
    auto other = poll_async("b", base.sequence);
    EXPECT_EQ(set_text("a", "hello"), status_e::ok);
    EXPECT_EQ(fake->content.text, "hello");
    const auto state = own.get();
    EXPECT_EQ(state.kind, kind_e::none);
    EXPECT_GT(state.sequence, base.sequence);
    EXPECT_EQ(other.get().text, "hello");

    // The platform notification for this write must not publish it again.
    fake->on_change();
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(poll("c", 0).sequence, state.sequence);
  }

  TEST_F(ClipboardServiceTest, ReportsTextFailures) {
    start();
    EXPECT_EQ(set_text("a", ""), status_e::bad_request);
    EXPECT_EQ(set_text("a", std::string(clipboard::MAX_TEXT_SIZE + 1, 'a')), status_e::too_large);
    fake->writable = false;
    EXPECT_EQ(set_text("a", "text"), status_e::failed);
  }

  TEST_F(ClipboardServiceTest, ServesCopiedFiles) {
    const auto source = scratch / "source";
    fs::create_directories(source / "dir" / "sub");
    fs::create_directories(source / "other");
    std::ofstream {source / "dir" / "sub" / "a.bin", std::ios::binary} << "0123456789";
    std::ofstream {source / "same.txt"} << "one";
    std::ofstream {source / "other" / "same.txt"} << "two";
    start();
    const auto base = poll("a", 0);
    fake->copy({kind_e::files, {}, {source / "dir", source / "same.txt", source / "other" / "same.txt"}});
    const auto state = poll("a", base.sequence);
    ASSERT_EQ(state.kind, kind_e::files);
    ASSERT_EQ(state.entries.size(), 5);
    EXPECT_EQ(state.entries[0].path, "dir");
    EXPECT_EQ(state.entries[1].path, "dir/sub");
    EXPECT_EQ(state.entries[2].path, "dir/sub/a.bin");
    EXPECT_EQ(state.entries[3].path, "same.txt");
    EXPECT_EQ(state.entries[4].path, "same (2).txt");

    EXPECT_EQ(read(state.sequence, 2, 4, 3), std::pair(status_e::ok, "456"s));
    EXPECT_EQ(read(state.sequence, 2, 8, 100), std::pair(status_e::ok, "89"s));
    EXPECT_EQ(read(state.sequence, 0, 0, 1).first, status_e::not_found);
    EXPECT_EQ(read(state.sequence, 9, 0, 1).first, status_e::not_found);
    EXPECT_EQ(read(state.sequence, 2, 11, 1).first, status_e::bad_request);
    EXPECT_EQ(read(state.sequence, 2, 0, clipboard::MAX_CHUNK_SIZE + 1).first, status_e::bad_request);
    EXPECT_EQ(read(state.sequence - 1, 2, 0, 1).first, status_e::conflict);
    fs::resize_file(source / "dir" / "sub" / "a.bin", 5);
    EXPECT_EQ(read(state.sequence, 2, 0, 10).first, status_e::failed);
    fake->user_available = false;
    EXPECT_EQ(read(state.sequence, 3, 0, 1).first, status_e::failed);
  }

  TEST_F(ClipboardServiceTest, ServesCopiedImages) {
    start();
    const auto base = poll("a", 0);
    fake->copy({kind_e::image, {}, {}, "0123456789"});
    const auto state = poll("a", base.sequence);
    ASSERT_EQ(state.kind, kind_e::image);
    EXPECT_EQ(read(state.sequence, 0, 4, 3), std::pair(status_e::ok, "456"s));
    EXPECT_EQ(read(state.sequence, 0, 8, 100), std::pair(status_e::ok, "89"s));
    EXPECT_EQ(read(state.sequence, 1, 0, 1).first, status_e::not_found);
    EXPECT_EQ(read(state.sequence, 0, 11, 1).first, status_e::bad_request);
    EXPECT_EQ(read(state.sequence, 0, 0, clipboard::MAX_CHUNK_SIZE + 1).first, status_e::bad_request);
    EXPECT_EQ(read(state.sequence - 1, 0, 0, 1).first, status_e::conflict);
  }

  TEST_F(ClipboardServiceTest, ReceivesImages) {
    // Images don't depend on the file limit or a user directory.
    options.max_file_bytes = 0;
    fake->user_available = false;
    start();
    const auto base = poll("b", 0);
    EXPECT_EQ(offer_image("a", clipboard::MAX_IMAGE_SIZE + 1).first, status_e::too_large);
    auto [status, id] = offer_image("a", 5);
    ASSERT_EQ(status, status_e::ok);
    EXPECT_EQ(chunk("a", id, 0, 0, "abc"), status_e::ok);
    EXPECT_EQ(chunk("a", id, 0, 3, "de"), status_e::ok);
    ASSERT_EQ(commit("a", id), status_e::ok);
    EXPECT_EQ(fake->content.image, "abcde");
    const auto state = poll("b", base.sequence);
    ASSERT_EQ(state.kind, kind_e::image);
    EXPECT_EQ(read(state.sequence, 0, 0, 5).second, "abcde");
    EXPECT_EQ(poll("a", base.sequence).kind, kind_e::none);

    id = offer_image("a", 5).second;
    EXPECT_EQ(chunk("a", id, 0, 0, "abcdef"), status_e::bad_request);
    id = offer_image("a", 5).second;
    EXPECT_EQ(commit("a", id), status_e::bad_request);
    id = offer_image("a", 1).second;
    EXPECT_EQ(chunk("a", id, 0, 0, "a"), status_e::ok);
    fake->writable = false;
    EXPECT_EQ(commit("a", id), status_e::failed);
    fake->writable = true;
    id = offer_image("a", 1).second;
    EXPECT_EQ(chunk("a", id, 0, 0, "a"), status_e::ok);
    fake->copy({kind_e::text, "newer", {}});
    EXPECT_EQ(commit("a", id), status_e::conflict);
    EXPECT_EQ(fake->content.text, "newer");
  }

  TEST_F(ClipboardServiceTest, LimitsCopiedFiles) {
    std::ofstream {scratch / "source" / "big"} << std::string(1001, 'x');
    start();
    auto state = poll("a", 0);
    fake->copy({kind_e::files, {}, {scratch / "source" / "big"}});
    state = poll("a", state.sequence);
    EXPECT_EQ(state.kind, kind_e::too_large);
    EXPECT_TRUE(state.entries.empty());
    fake->copy({kind_e::files, {}, {scratch / "source" / "missing"}});
    EXPECT_EQ(poll("a", state.sequence).kind, kind_e::none);
  }

  TEST_F(ClipboardServiceTest, ReceivesFiles) {
    start();
    const auto base = poll("b", 0);
    const auto [status, id] = offer("a", {{"empty", 0}, {"dir", 0, true}, {"dir/a", 5}, {"b", 2}, {"tail", 0}});
    ASSERT_EQ(status, status_e::ok);
    EXPECT_EQ(commit("a", "wrong"), status_e::not_found);
    EXPECT_EQ(commit("b", id), status_e::not_found);
    EXPECT_EQ(chunk("a", id, 2, 0, "abc"), status_e::ok);
    EXPECT_EQ(chunk("a", id, 2, 3, "de"), status_e::ok);
    EXPECT_EQ(chunk("a", id, 3, 0, "xy"), status_e::ok);
    ASSERT_EQ(commit("a", id), status_e::ok);

    const auto directory = fake->staging / id;
    EXPECT_EQ(fake->content.files, (std::vector {directory / "empty", directory / "dir", directory / "b", directory / "tail"}));
    EXPECT_EQ(read_all(directory / "dir" / "a"), "abcde");
    EXPECT_EQ(read_all(directory / "b"), "xy");
    EXPECT_EQ(fs::file_size(directory / "empty"), 0);

    // Another client can fetch what this client supplied.
    const auto state = poll("b", base.sequence);
    ASSERT_EQ(state.kind, kind_e::files);
    EXPECT_EQ(read(state.sequence, 2, 0, 5).second, "abcde");
  }

  TEST_F(ClipboardServiceTest, TransfersCompressedChunks) {
    start();
    const auto base = poll("b", 0);
    const std::string text(400, 'a');
    const auto compressed = clipboard::compress_chunk(text).value();
    auto id = offer("a", {{"a", 410}}).second;
    EXPECT_EQ(chunk("a", id, 0, 0, compressed, text.size()), status_e::ok);
    EXPECT_EQ(chunk("a", id, 0, 400, "0123456789"), status_e::ok);
    ASSERT_EQ(commit("a", id), status_e::ok);
    EXPECT_EQ(read_all(fake->staging / id / "a"), text + "0123456789");

    const auto state = poll("b", base.sequence);
    EXPECT_EQ(read(state.sequence, 0, 0, 400, true), std::pair(status_e::ok, compressed));
    EXPECT_EQ(read(state.sequence, 0, 0, 400), std::pair(status_e::ok, text));
    EXPECT_EQ(read(state.sequence, 0, 400, 10, true), std::pair(status_e::ok, "0123456789"s));
    EXPECT_EQ(read(state.sequence, 1, 0, 1, true), std::pair(status_e::not_found, ""s));

    // A damaged chunk ends the transfer and leaves nothing behind.
    id = offer("a", {{"a", 400}}).second;
    EXPECT_EQ(chunk("a", id, 0, 0, "damaged", 400), status_e::bad_request);
    EXPECT_EQ(chunk("a", id, 0, 0, compressed, 400), status_e::not_found);
    EXPECT_FALSE(fs::exists(fake->staging / id));
    // The original size counts against the size of the file.
    id = offer("a", {{"a", 399}}).second;
    EXPECT_EQ(chunk("a", id, 0, 0, compressed, 400), status_e::bad_request);
  }

  TEST_F(ClipboardServiceTest, RejectsMisplacedChunks) {
    start();
    const std::vector<std::tuple<std::size_t, std::uint64_t, std::string>> chunks {{1, 0, "a"}, {0, 1, "a"}, {0, 0, ""}, {0, 0, "abcd"}, {5, 0, "a"}};
    for (const auto &[index, offset, data] : chunks) {
      const auto [status, id] = offer("a", {{"a", 3}, {"b", 3}});
      ASSERT_EQ(status, status_e::ok);
      EXPECT_EQ(chunk("a", id, index, offset, data), status_e::bad_request);
      EXPECT_FALSE(fs::exists(fake->staging / id));
      EXPECT_EQ(chunk("a", id, 0, 0, "a"), status_e::not_found);
    }
  }

  TEST_F(ClipboardServiceTest, RejectsIncompleteCommit) {
    start();
    const auto id = offer("a", {{"a", 3}}).second;
    EXPECT_EQ(chunk("a", id, 0, 0, "ab"), status_e::ok);
    EXPECT_EQ(commit("a", id), status_e::bad_request);
    EXPECT_FALSE(fs::exists(fake->staging / id));
  }

  TEST_F(ClipboardServiceTest, HostCopyDuringTransferWins) {
    start();
    const auto id = offer("a", {{"a", 1}}).second;
    EXPECT_EQ(chunk("a", id, 0, 0, "a"), status_e::ok);
    fake->copy({kind_e::text, "newer", {}});
    EXPECT_EQ(commit("a", id), status_e::conflict);
    EXPECT_EQ(fake->content.text, "newer");
  }

  TEST_F(ClipboardServiceTest, ReportsOfferFailures) {
    start();
    EXPECT_EQ(offer("a", {{"a", 600}, {"b", 401}}).first, status_e::too_large);
    EXPECT_EQ(offer("a", {{"a", UINT64_MAX}, {"b", 2}}).first, status_e::too_large);
    fake->user_available = false;
    EXPECT_EQ(offer("a", {{"a", 1}}).first, status_e::failed);
    fake->user_available = true;
    fake->writable = false;
    const auto id = offer("a", {{"a", 0}}).second;
    EXPECT_EQ(commit("a", id), status_e::failed);

    options.max_file_bytes = UINT64_MAX;
    start();
    EXPECT_EQ(offer("a", {{"a", UINT64_MAX / 2}}).first, status_e::no_space);
  }

  TEST_F(ClipboardServiceTest, DiscardsReplacedCanceledAndIdleTransfers) {
    options.transfer_timeout = 300ms;
    start();
    const auto first = offer("a", {{"a", 1}}).second;
    const auto second = offer("a", {{"a", 1}}).second;
    EXPECT_FALSE(fs::exists(fake->staging / first));
    const auto cancel = [&](const std::string &id) {
      return wait([&](auto callback) {
        service->cancel("a", id, std::move(callback));
      });
    };
    EXPECT_EQ(cancel(second), status_e::ok);
    EXPECT_EQ(cancel(second), status_e::not_found);
    EXPECT_FALSE(fs::exists(fake->staging / second));

    const auto third = offer("a", {{"a", 1}}).second;
    EXPECT_TRUE(fs::exists(fake->staging / third));
    std::this_thread::sleep_for(600ms);
    EXPECT_FALSE(fs::exists(fake->staging / third));
  }

  /**
   * @brief Make a directory look like it was last used two days ago.
   *
   * @param path Directory to change.
   * @return True on success.
   */
  bool make_stale(const fs::path &path) {
#ifdef _WIN32
    // std::filesystem can't change the time of directories on Windows
    const auto handle = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
      return false;
    }
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER time {.LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime};
    time.QuadPart -= 48ULL * 60 * 60 * 10'000'000;
    const FILETIME stale {time.LowPart, time.HighPart};
    const auto changed = SetFileTime(handle, nullptr, nullptr, &stale);
    CloseHandle(handle);
    return changed;
#else
    std::error_code ec;
    fs::last_write_time(path, fs::file_time_type::clock::now() - 48h, ec);
    return !ec;
#endif
  }

  TEST_F(ClipboardServiceTest, KeepsOnlyRecentTransfers) {
    const auto stale = fake->staging / "stale";
    const auto recent = fake->staging / "recent";
    fs::create_directories(stale);
    fs::create_directories(recent);
    ASSERT_TRUE(make_stale(stale));
    start();
    std::vector<std::string> ids;
    for (auto i = 0; i < 3; ++i) {
      ids.push_back(offer("a", {{"a", 0}}).second);
      ASSERT_EQ(commit("a", ids.back()), status_e::ok);
    }
    EXPECT_FALSE(fs::exists(stale));
    EXPECT_TRUE(fs::exists(recent));
    EXPECT_FALSE(fs::exists(fake->staging / ids[0]));
    EXPECT_TRUE(fs::exists(fake->staging / ids[1]));
    EXPECT_TRUE(fs::exists(fake->staging / ids[2]));
  }

  TEST_F(ClipboardServiceTest, TransfersOfferedFilesWhenPasted) {
    start();
    const auto [status, id] = offer_deferred("a", {{"folder", 0, true}, {"folder/file", 10}});
    ASSERT_EQ(status, status_e::ok);
    EXPECT_EQ(offered(0).entries.size(), 2);
    EXPECT_FALSE(fs::exists(fake->staging));

    auto pending = pull("a");
    EXPECT_EQ(pending.wait_for(50ms), std::future_status::timeout);
    offered(0).callbacks.on_request(7, 1, 0);
    const auto [pull_status, request] = pending.get();
    EXPECT_EQ(pull_status, status_e::ok);
    ASSERT_TRUE(request);
    EXPECT_EQ(request->offer, id);
    EXPECT_EQ(request->index, 1);
    EXPECT_EQ(request->length, 10);

    // Only the client that offered the files may answer.
    EXPECT_EQ(supply("b", *request, "12345"), status_e::not_found);
    EXPECT_EQ(supply("a", *request, "12345"), status_e::ok);
    EXPECT_EQ(supply("a", *request, "12345"), status_e::not_found);
    offered(0).callbacks.on_request(8, 1, 5);
    const auto next = pull("a").get().second;
    ASSERT_TRUE(next);
    EXPECT_EQ(next->offset, 5);
    EXPECT_EQ(next->length, 5);
    EXPECT_EQ(supply("a", *next, std::nullopt), status_e::ok);
    const auto answers = offered(0).answers;
    ASSERT_EQ(answers.size(), 2);
    EXPECT_EQ(answers[0], std::pair(7U, std::optional("12345"s)));
    EXPECT_EQ(answers[1], std::pair(8U, std::optional<std::string>()));

    EXPECT_EQ(wait([&](auto callback) {
                service->cancel("a", id, std::move(callback));
              }),
              status_e::ok);
    EXPECT_EQ(offered(0).cancellations, 1);
    EXPECT_FALSE(offered(0).withdrawn);
    pending = pull("a");
    EXPECT_EQ(wait([&](auto callback) {
                service->withdraw("a", std::move(callback));
              }),
              status_e::ok);
    EXPECT_TRUE(offered(0).withdrawn);
    EXPECT_EQ(pending.get().first, status_e::not_found);
    EXPECT_EQ(pull("a").get().first, status_e::not_found);
  }

  TEST_F(ClipboardServiceTest, OtherClientsDoNotSeeOfferedFiles) {
    start();
    const auto sequence = poll("b", 0).sequence;
    ASSERT_EQ(offer_deferred("a", {{"file", 1}}).first, status_e::ok);
    const auto state = poll("b", sequence);
    EXPECT_NE(state.sequence, sequence);
    EXPECT_EQ(state.kind, kind_e::none);
  }

  TEST_F(ClipboardServiceTest, RejectsInvalidRequestsAndAnswersForOfferedFiles) {
    start();
    ASSERT_EQ(offer_deferred("a", {{"folder", 0, true}, {"file", 10}}).first, status_e::ok);
    const auto callbacks = offered(0).callbacks;
    callbacks.on_request(1, 0, 0);
    callbacks.on_request(2, 1, 10);
    callbacks.on_request(3, 2, 0);
    callbacks.on_request(4, 1, 0);
    auto request = pull("a").get().second;
    ASSERT_TRUE(request);
    EXPECT_EQ(request->request, 4);
    EXPECT_EQ(supply("a", *request, "12345678901"), status_e::bad_request);
    callbacks.on_request(5, 1, 0);
    request = pull("a").get().second;
    ASSERT_TRUE(request);
    EXPECT_EQ(supply("a", *request, "damaged", 10), status_e::bad_request);
    callbacks.on_request(6, 1, 0);
    request = pull("a").get().second;
    ASSERT_TRUE(request);
    EXPECT_EQ(supply("a", *request, ""), status_e::bad_request);
    const auto answers = offered(0).answers;
    ASSERT_EQ(answers.size(), 6);
    EXPECT_TRUE(std::ranges::none_of(answers, [](const auto &answer) {
      return answer.second.has_value();
    }));
  }

  TEST_F(ClipboardServiceTest, RepeatsLostRequests) {
    start();
    ASSERT_EQ(offer_deferred("a", {{"file", 10}}).first, status_e::ok);
    offered(0).callbacks.on_request(1, 0, 0);
    ASSERT_TRUE(pull("a").get().second);
    const auto repeated = pull("a").get().second;
    ASSERT_TRUE(repeated);
    EXPECT_EQ(repeated->request, 1);
    EXPECT_EQ(supply("a", *repeated, "1234567890"), status_e::ok);

    auto old = pull("a");
    auto superseding = pull("a");
    EXPECT_FALSE(old.get().second);
    offered(0).callbacks.on_request(2, 0, 5);
    EXPECT_TRUE(superseding.get().second);
  }

  TEST_F(ClipboardServiceTest, WithdrawsFilesOfAbsentClients) {
    options.poll_timeout = 20ms;
    options.transfer_timeout = 100ms;
    start();
    ASSERT_EQ(offer_deferred("a", {{"file", 10}}).first, status_e::ok);
    const auto [status, request] = pull("a").get();
    EXPECT_EQ(status, status_e::ok);
    EXPECT_FALSE(request);
    EXPECT_FALSE(offered(0).withdrawn);
    for (auto i = 0; i < 200 && !offered(0).withdrawn; ++i) {
      std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(offered(0).withdrawn);
  }

  TEST_F(ClipboardServiceTest, LimitsOfferedFiles) {
    start();
    EXPECT_EQ(offer_deferred("a", {{"file", 1001}}).first, status_e::too_large);
    EXPECT_EQ(offer_deferred("a", {{std::string(200, 'a') + '/' + std::string(59, 'b'), 1}}).first, status_e::bad_request);
    fake->writable = false;
    EXPECT_EQ(offer_deferred("a", {{"file", 1}}).first, status_e::failed);
    fake->writable = true;
    for (auto i = 0; i < 5; ++i) {
      ASSERT_EQ(offer_deferred("a", {{"file", 1}}).first, status_e::ok);
    }
    EXPECT_TRUE(offered(0).withdrawn);
    EXPECT_FALSE(offered(1).withdrawn);
    offered(1).callbacks.on_finished();
    EXPECT_EQ(pull("a").wait_for(50ms), std::future_status::timeout);
    EXPECT_TRUE(offered(1).withdrawn);
  }

  TEST_F(ClipboardServiceTest, PastesCopiedFilesAfterAnotherCopy) {
    start();
    const auto file = scratch / "source" / "file";
    std::ofstream {file, std::ios::binary} << "content";
    const auto sequence = poll("a", 0).sequence;
    auto change = poll_async("a", sequence);
    fake->copy({kind_e::files, {}, {file}});
    const auto files = change.get();
    ASSERT_EQ(files.kind, kind_e::files);
    EXPECT_EQ(read(files.sequence, 0, 0, 3, false, true), std::pair(status_e::ok, "con"s));

    change = poll_async("a", files.sequence);
    fake->copy({kind_e::text, "text", {}});
    EXPECT_EQ(change.get().kind, kind_e::text);
    EXPECT_EQ(read(files.sequence, 0, 3, 4, false, true), std::pair(status_e::ok, "tent"s));
    EXPECT_EQ(read(files.sequence, 0, 3, 4).first, status_e::conflict);

    // The file keeps its size but not its content.
    std::ofstream {file, std::ios::binary} << "CHANGED";
    fs::last_write_time(file, fs::last_write_time(file) + 5s);
    EXPECT_EQ(read(files.sequence, 0, 3, 4, false, true).first, status_e::failed);
  }

  TEST_F(ClipboardServiceTest, StopDropsPendingCallbacks) {
    start();
    const auto base = poll("a", 0);
    auto pending = poll_async("a", base.sequence);
    const auto id = offer("a", {{"a", 1}}).second;
    service->stop();
    EXPECT_THROW(pending.get(), std::future_error);
    EXPECT_FALSE(fs::exists(fake->staging / id));
    auto late = poll_async("a", 0);
    EXPECT_THROW(late.get(), std::future_error);
  }

  /**
   * @brief Exercises the clipboard endpoints with real client certificates.
   */
  struct ClipboardHttpsTest: ClipboardServiceTest {
    using client_t = SimpleWeb::Client<SimpleWeb::HTTPS>;

    void SetUp() override {
      ClipboardServiceTest::SetUp();
      start();
      const auto server_creds = write_credentials("server");
      first = write_credentials("first");
      second = write_credentials("second");
      nvhttp::test_support::reset_client_state();
      nvhttp::test_support::add_client("first", first, true);
      nvhttp::test_support::add_client("second", second, true);

      server = nvhttp::test_support::make_clipboard_server((scratch / "server.pem").string(), (scratch / "server.key").string(), *service, [this](const std::string_view cert) {
        std::scoped_lock lock {streaming_mutex};
        return cert == streaming;
      });
      set_streaming(first);
      server->config.address = "127.0.0.1";
      server->config.port = 0;
      std::promise<unsigned short> assigned;
      thread = std::thread {[&]() {
        server->start([&](const unsigned short assigned_port) {
          assigned.set_value(assigned_port);
        });
      }};
      port = assigned.get_future().get();
    }

    void TearDown() override {
      service->stop();
      server->stop();
      thread.join();
      server.reset();
      nvhttp::test_support::reset_client_state();
      ClipboardServiceTest::TearDown();
    }

    std::string write_credentials(const std::string &name) const {
      const auto credentials = crypto::gen_creds(name, 2048);
      std::ofstream {scratch / (name + ".pem")} << credentials.x509;
      std::ofstream {scratch / (name + ".key")} << credentials.pkey;
      auto certificate = crypto::x509(credentials.x509);
      return crypto::pem(certificate);
    }

    void set_streaming(const std::string &cert) {
      std::scoped_lock lock {streaming_mutex};
      streaming = cert;
    }

    std::unique_ptr<client_t> connect(const std::string &name) const {
      auto client = std::make_unique<client_t>(std::format("127.0.0.1:{}", port), false, (scratch / (name + ".pem")).string(), (scratch / (name + ".key")).string());
      client->config.timeout = 5;
      return client;
    }

    static std::pair<std::string, std::string> request(client_t &client, const std::string &method, const std::string &path, const std::string &body = {}) {
      const auto response = client.request(method, path, body);
      return {response->status_code.substr(0, 3), response->content.string()};
    }

    std::string first;
    std::string second;
    std::mutex streaming_mutex;
    std::string streaming;
    std::unique_ptr<SimpleWeb::ServerBase<nvhttp::SunshineHTTPS>> server;
    std::thread thread;
    unsigned short port = 0;
  };

  TEST_F(ClipboardHttpsTest, OnlyServesTheStreamingClient) {
    const auto streaming_client = connect("first");
    const auto other_client = connect("second");
    // Interleaved keep-alive connections must keep their own identity.
    for (auto i = 0; i < 2; ++i) {
      EXPECT_EQ(request(*streaming_client, "GET", "/clipboard/state?since=0").first, "200");
      EXPECT_EQ(request(*other_client, "GET", "/clipboard/state?since=0").first, "403");
      EXPECT_EQ(request(*other_client, "POST", "/clipboard/text", "stolen").first, "403");
    }
    set_streaming(second);
    EXPECT_EQ(request(*streaming_client, "GET", "/clipboard/state?since=0").first, "403");
    EXPECT_EQ(request(*other_client, "GET", "/clipboard/state?since=0").first, "200");
    EXPECT_TRUE(fake->content.text.empty());
  }

  TEST_F(ClipboardHttpsTest, RejectsUnpairedClients) {
    write_credentials("stranger");
    EXPECT_EQ(request(*connect("stranger"), "GET", "/clipboard/state?since=0").first, "401");
  }

  TEST_F(ClipboardHttpsTest, EndedStreamCancelsWaitingPoll) {
    const auto client = connect("first");
    const auto base = nlohmann::json::parse(request(*client, "GET", "/clipboard/state?since=0").second)["seq"].get<std::uint64_t>();
    auto waiting = std::async(std::launch::async, [&]() {
      return request(*client, "GET", std::format("/clipboard/state?since={}", base));
    });
    std::this_thread::sleep_for(100ms);
    set_streaming("");
    fake->copy({kind_e::text, "secret", {}});
    const auto [status, body] = waiting.get();
    EXPECT_EQ(status, "403");
    EXPECT_FALSE(body.contains("secret"));
  }

  TEST_F(ClipboardHttpsTest, TransfersTextAndFiles) {
    const auto client = connect("first");
    auto [status, body] = request(*client, "GET", "/clipboard/state");
    ASSERT_EQ(status, "200");
    auto sequence = nlohmann::json::parse(body)["seq"].get<std::uint64_t>();

    EXPECT_EQ(request(*client, "POST", "/clipboard/text", "\xE4\xB8\xAD\xE6\x96\x87").first, "200");
    EXPECT_EQ(fake->content.text, "\xE4\xB8\xAD\xE6\x96\x87");
    sequence = nlohmann::json::parse(request(*client, "GET", "/clipboard/state?since=0").second)["seq"].get<std::uint64_t>();

    std::tie(status, body) = request(*client, "POST", "/clipboard/offer", R"({"files":[{"path":"\u6a94.bin","size":4}]})");
    ASSERT_EQ(status, "200");
    const auto id = body;
    EXPECT_EQ(request(*client, "POST", "/clipboard/chunk?transfer=" + id + "&index=0&offset=0", "\x01\0\r\n"s).first, "200");
    EXPECT_EQ(request(*client, "POST", "/clipboard/commit?transfer=" + id).first, "200");
    ASSERT_EQ(fake->content.files.size(), 1);
    EXPECT_EQ(read_all(fake->content.files[0]), "\x01\0\r\n"s);
    sequence = nlohmann::json::parse(request(*client, "GET", "/clipboard/state?since=0").second)["seq"].get<std::uint64_t>();

    std::ofstream {scratch / "source" / "host.bin", std::ios::binary} << "\0\x02host"s;
    fake->copy({kind_e::files, {}, {scratch / "source" / "host.bin"}});
    const auto state = nlohmann::json::parse(request(*client, "GET", std::format("/clipboard/state?since={}", sequence)).second);
    ASSERT_EQ(state["kind"], "files");
    EXPECT_EQ(state["files"][0]["path"], "host.bin");
    sequence = state["seq"].get<std::uint64_t>();
    EXPECT_EQ(request(*client, "GET", std::format("/clipboard/file?seq={}&index=0&offset=1&length=100", sequence)), std::pair("200"s, "\x02host"s));
  }

  TEST_F(ClipboardHttpsTest, TransfersFilesWhenPasted) {
    const auto client = connect("first");
    EXPECT_EQ(request(*client, "GET", "/clipboard/pull").first, "404");
    const auto [status, id] = request(*client, "POST", "/clipboard/offer?paste=1", R"({"files":[{"path":"a.bin","size":4}]})");
    ASSERT_EQ(status, "200");
    const auto callbacks = offered(0).callbacks;
    callbacks.on_request(1, 0, 0);
    const auto wanted = nlohmann::json::parse(request(*client, "GET", "/clipboard/pull").second);
    EXPECT_EQ(wanted["offer"], id);
    EXPECT_EQ(wanted["request"], 1);
    EXPECT_EQ(wanted["index"], 0);
    EXPECT_EQ(wanted["offset"], 0);
    EXPECT_EQ(wanted["length"], 4);
    EXPECT_EQ(request(*client, "POST", "/clipboard/supply?offer=" + id, "abcd").first, "400");
    EXPECT_EQ(request(*client, "POST", "/clipboard/supply?request=1&offer=" + id, "abcd").first, "200");
    callbacks.on_request(2, 0, 0);
    request(*client, "GET", "/clipboard/pull");
    EXPECT_EQ(request(*client, "POST", "/clipboard/supply?failed=1&request=2&offer=" + id).first, "200");
    const auto answers = offered(0).answers;
    ASSERT_EQ(answers.size(), 2);
    EXPECT_EQ(answers[0].second, "abcd");
    EXPECT_FALSE(answers[1].second);
    EXPECT_EQ(request(*client, "POST", "/clipboard/withdraw").first, "200");
    EXPECT_TRUE(offered(0).withdrawn);
  }

  TEST_F(ClipboardHttpsTest, TransfersCompressedFiles) {
    const auto client = connect("first");
    const std::string text(400, 'a');
    const auto compressed = clipboard::compress_chunk(text).value();
    const auto id = request(*client, "POST", "/clipboard/offer", R"({"files":[{"path":"a","size":400}]})").second;
    EXPECT_EQ(request(*client, "POST", "/clipboard/chunk?transfer=" + id + "&index=0&offset=0&size=400", compressed).first, "200");
    EXPECT_EQ(request(*client, "POST", "/clipboard/commit?transfer=" + id).first, "200");
    ASSERT_EQ(fake->content.files.size(), 1);
    EXPECT_EQ(read_all(fake->content.files[0]), text);

    const auto sequence = nlohmann::json::parse(request(*client, "GET", "/clipboard/state?since=0").second)["seq"].get<std::uint64_t>();
    const auto path = std::format("/clipboard/file?seq={}&index=0&offset=0&length=400", sequence);
    EXPECT_EQ(request(*client, "GET", path + "&compress=1"), std::pair("200"s, compressed));
    EXPECT_EQ(request(*client, "GET", path + "&compress=0"), std::pair("200"s, text));
    EXPECT_EQ(request(*client, "GET", path), std::pair("200"s, text));
    EXPECT_EQ(request(*client, "POST", "/clipboard/chunk?transfer=x&index=0&offset=0&size=-1", "a").first, "400");
  }

  TEST_F(ClipboardHttpsTest, TransfersImages) {
    const auto client = connect("first");
    const auto [status, id] = request(*client, "POST", "/clipboard/offer", R"({"image":{"size":4}})");
    ASSERT_EQ(status, "200");
    EXPECT_EQ(request(*client, "POST", "/clipboard/chunk?transfer=" + id + "&index=0&offset=0", "\x01\0\r\n"s).first, "200");
    EXPECT_EQ(request(*client, "POST", "/clipboard/commit?transfer=" + id).first, "200");
    EXPECT_EQ(fake->content.image, "\x01\0\r\n"s);

    auto sequence = nlohmann::json::parse(request(*client, "GET", "/clipboard/state?since=0").second)["seq"].get<std::uint64_t>();
    fake->copy({kind_e::image, {}, {}, "\0png"s});
    const auto state = nlohmann::json::parse(request(*client, "GET", std::format("/clipboard/state?since={}", sequence)).second);
    ASSERT_EQ(state["kind"], "image");
    EXPECT_EQ(state["size"], 4);
    sequence = state["seq"].get<std::uint64_t>();
    EXPECT_EQ(request(*client, "GET", std::format("/clipboard/file?seq={}&index=0&offset=0&length=100", sequence)), std::pair("200"s, "\0png"s));
  }

  TEST_F(ClipboardHttpsTest, ReportsErrors) {
    const auto client = connect("first");
    EXPECT_EQ(request(*client, "POST", "/clipboard/offer", R"({"image":{"size":67108865}})").first, "413");
    EXPECT_EQ(request(*client, "POST", "/clipboard/offer", R"({"image":{"size":0}})").first, "400");
    EXPECT_EQ(request(*client, "GET", "/clipboard/file?seq=1&index=0&offset=0").first, "400");
    EXPECT_EQ(request(*client, "GET", "/clipboard/file?seq=1&index=-1&offset=0&length=1").first, "400");
    EXPECT_EQ(request(*client, "GET", "/clipboard/file?seq=99&index=0&offset=0&length=1").first, "409");
    EXPECT_EQ(request(*client, "POST", "/clipboard/offer", R"({"files":[{"path":"../a","size":1}]})").first, "400");
    EXPECT_EQ(request(*client, "POST", "/clipboard/offer", R"({"files":[{"path":"a","size":1001}]})").first, "413");
    EXPECT_EQ(request(*client, "POST", "/clipboard/chunk?transfer=x&index=0", "a").first, "400");
    EXPECT_EQ(request(*client, "POST", "/clipboard/chunk?transfer=x&index=0&offset=0", "a").first, "404");
    EXPECT_EQ(request(*client, "POST", "/clipboard/commit").first, "404");
    EXPECT_EQ(request(*client, "POST", "/clipboard/cancel?transfer=x").first, "404");
    fake->writable = false;
    EXPECT_EQ(request(*client, "POST", "/clipboard/text", "a").first, "500");
  }
}  // namespace
