/**
 * @file tests/unit/platform/windows/test_clipboard.cpp
 * @brief Test src/platform/windows/clipboard.cpp.
 */
#ifdef _WIN32

  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <array>
  #include <chrono>
  #include <cstring>
  #include <filesystem>
  #include <functional>
  #include <future>
  #include <optional>
  #include <string>
  #include <thread>

  // platform includes
  #include <ShlObj.h>
  #include <Windows.h>

  // local includes
  #include <src/clipboard.h>
  #include <src/platform/windows/virtual_files.h>

namespace {
  using namespace std::literals;
  using clipboard::kind_e;

  /**
   * @brief Uses the clipboard of a private window station, leaving the user's clipboard alone.
   */
  struct WindowsClipboardTest: BaseTest {
    void SetUp() override {
      BaseTest::SetUp();
      original = GetProcessWindowStation();
      station = CreateWindowStationW(nullptr, 0, WINSTA_ALL_ACCESS, nullptr);
      ASSERT_NE(station, nullptr) << GetLastError();
      ASSERT_TRUE(SetProcessWindowStation(station));
      desktop = CreateDesktopW(L"clipboard", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
      ASSERT_NE(desktop, nullptr) << GetLastError();
      // New threads start on the desktop that their creator uses.
      run([this]() {
        backend = clipboard::make_platform_backend([this]() {
          ++changes;
        });
      });
      ASSERT_NE(backend, nullptr);
    }

    void TearDown() override {
      backend.reset();
      SetProcessWindowStation(original);
      if (desktop) {
        CloseDesktop(desktop);
      }
      if (station) {
        CloseWindowStation(station);
      }
      BaseTest::TearDown();
    }

    /**
     * @brief Run an operation on a thread attached to the private desktop.
     * @param operation Operation to run.
     */
    void run(const std::function<void()> &operation) const {
      std::thread {[&]() {
        EXPECT_TRUE(SetThreadDesktop(desktop)) << GetLastError();
        operation();
      }}.join();
    }

    /**
     * @brief Copy data as another application would.
     * @param items Clipboard formats and their data.
     */
    void copy(const std::vector<std::pair<UINT, std::string>> &items) const {
      run([&]() {
        const auto window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        ASSERT_TRUE(OpenClipboard(window));
        EmptyClipboard();
        for (const auto &[format, data] : items) {
          const auto memory = GlobalAlloc(GMEM_MOVEABLE, data.size());
          std::memcpy(GlobalLock(memory), data.data(), data.size());
          GlobalUnlock(memory);
          EXPECT_NE(SetClipboardData(format, memory), nullptr);
        }
        CloseClipboard();
        DestroyWindow(window);
      });
    }

    /**
     * @brief Encode text for `CF_UNICODETEXT`.
     * @param text Text to encode.
     * @return Bytes including the terminator.
     */
    static std::string encode(const std::wstring &text) {
      return {reinterpret_cast<const char *>(text.c_str()), (text.size() + 1) * sizeof(wchar_t)};
    }

    /**
     * @brief Create a small bitmap.
     * @param pixels Pixels from left to right, stored as blue, green, red and an unused byte.
     * @return Content for `CF_DIB`.
     */
    static std::string make_dib(const std::vector<DWORD> &pixels) {
      BITMAPINFOHEADER info {};
      info.biSize = sizeof(info);
      info.biWidth = static_cast<LONG>(pixels.size());
      info.biHeight = 1;
      info.biPlanes = 1;
      info.biBitCount = 32;
      std::string dib {reinterpret_cast<const char *>(&info), sizeof(info)};
      dib.append(reinterpret_cast<const char *>(pixels.data()), pixels.size() * sizeof(DWORD));
      return dib;
    }

    /**
     * @brief Read raw data as another application would.
     * @param format Clipboard format.
     * @return Data, or an empty string when the format is missing.
     */
    std::string paste(const UINT format) const {
      std::string data;
      run([&]() {
        ASSERT_TRUE(OpenClipboard(nullptr));
        if (const auto memory = GetClipboardData(format)) {
          data.assign(static_cast<const char *>(GlobalLock(memory)), GlobalSize(memory));
          GlobalUnlock(memory);
        }
        CloseClipboard();
      });
      return data;
    }

    /**
     * @brief Get the path to the running test executable.
     * @return Absolute path.
     */
    static std::filesystem::path get_test_path() {
      std::wstring test_path(32768, L'\0');
      test_path.resize(GetModuleFileNameW(nullptr, test_path.data(), static_cast<DWORD>(test_path.size())));
      return test_path;
    }

    /**
     * @brief Get the path to the Sunshine executable next to the tests.
     * @return Path, which may not exist.
     */
    static std::filesystem::path get_sunshine() {
      return get_test_path().parent_path().parent_path() / "sunshine.exe";
    }

    /**
     * @brief Get the name of the private desktop.
     * @return Window station and desktop.
     */
    std::wstring get_desktop_name() const {
      std::array<wchar_t, 256> station_name {};
      EXPECT_TRUE(GetUserObjectInformationW(station, UOI_NAME, station_name.data(), sizeof(station_name), nullptr));
      return std::wstring {station_name.data()} + L"\\clipboard";
    }

    /**
     * @brief Answers requests for offered files like a client.
     */
    struct provider_t {
      /**
       * @brief Get the functions that receive the requests.
       * @return Callbacks for an offer.
       */
      clipboard::offer_callbacks_t callbacks() {
        return {[this](const std::uint32_t request, const std::size_t index, const std::uint64_t offset) {
                  ++requests;
                  std::scoped_lock lock {mutex};
                  answers.push_back(std::async(std::launch::async, [this, request, index, offset]() {
                    started.wait();
                    const auto &content = contents.at(index);
                    offer->supply(request, fail || offset >= content.size() ? std::nullopt : std::optional {content.substr(offset, 100'000)});
                  }));
                },
                [this]() {
                  finished = true;
                }};
      }

      /**
       * @brief Start answering.
       * @param created Offer that receives the answers.
       */
      void start(std::unique_ptr<clipboard::file_offer_t> created) {
        offer = std::move(created);
        start_promise.set_value();
      }

      std::vector<std::string> contents;
      std::atomic_int requests {0};
      std::atomic_bool fail {false};
      std::atomic_bool finished {false};
      std::unique_ptr<clipboard::file_offer_t> offer;
      std::promise<void> start_promise;
      std::shared_future<void> started = start_promise.get_future().share();
      std::mutex mutex;
      std::vector<std::future<void>> answers;
    };

    /**
     * @brief Use the clipboard's data object as Explorer does.
     * @param operation Receives the object.
     */
    void use_data_object(const std::function<void(IDataObject *)> &operation) const {
      run([&]() {
        ASSERT_TRUE(SUCCEEDED(OleInitialize(nullptr)));
        IDataObject *object = nullptr;
        EXPECT_EQ(OleGetClipboard(&object), S_OK);
        if (object) {
          operation(object);
          object->Release();
        }
        OleUninitialize();
      });
    }

    /**
     * @brief Open a virtual file.
     * @param object Data object.
     * @param index Index of the file.
     * @param status Receives the result.
     * @return Stream, or `nullptr` on failure.
     */
    static IStream *open_file(IDataObject *object, const LONG index, HRESULT &status) {
      FORMATETC format {static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"FileContents")), nullptr, DVASPECT_CONTENT, index, TYMED_ISTREAM};
      STGMEDIUM medium {};
      status = object->GetData(&format, &medium);
      return SUCCEEDED(status) ? medium.pstm : nullptr;
    }

    /**
     * @brief Read the names of the virtual files, which starts a paste.
     * @param object Data object.
     * @return Relative paths.
     */
    static std::vector<std::wstring> read_names(IDataObject *object) {
      FORMATETC format {static_cast<CLIPFORMAT>(RegisterClipboardFormatW(L"FileGroupDescriptorW")), nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
      STGMEDIUM medium {};
      std::vector<std::wstring> names;
      if (SUCCEEDED(object->GetData(&format, &medium))) {
        const auto *group = static_cast<const FILEGROUPDESCRIPTORW *>(GlobalLock(medium.hGlobal));
        for (UINT i = 0; i < group->cItems; ++i) {
          names.emplace_back(group->fgd[i].cFileName);
        }
        GlobalUnlock(medium.hGlobal);
        ReleaseStgMedium(&medium);
      }
      return names;
    }

    /**
     * @brief Read a virtual file to its end.
     * @param stream Stream to read.
     * @param status Receives the last result.
     * @return Content.
     */
    static std::string read_stream(IStream *stream, HRESULT &status) {
      std::string content;
      std::vector<char> buffer(70'000);
      for (;;) {
        ULONG count = 0;
        status = stream->Read(buffer.data(), static_cast<ULONG>(buffer.size()), &count);
        if (FAILED(status) || count == 0) {
          return content;
        }
        content.append(buffer.data(), count);
      }
    }

    /**
     * @brief Paste offered files in every relevant way.
     * @param provider Provides the content.
     */
    void check_offer(provider_t &provider) {
      // Clipboard synchronization must never read the files itself.
      EXPECT_EQ(backend->read().kind, kind_e::none);
      EXPECT_EQ(provider.requests, 0);
      use_data_object([&](IDataObject *object) {
        EXPECT_EQ(read_names(object), (std::vector<std::wstring> {L"\u6A94", L"\u6A94\\big", L"empty"}));
        EXPECT_EQ(provider.requests, 0);
        auto status = S_OK;
        EXPECT_EQ(open_file(object, 0, status), nullptr);
        EXPECT_EQ(open_file(object, 3, status), nullptr);
        auto *empty = open_file(object, 2, status);
        ASSERT_NE(empty, nullptr) << std::hex << status;
        EXPECT_EQ(read_stream(empty, status), "");
        EXPECT_TRUE(SUCCEEDED(status));
        empty->Release();

        auto *big = open_file(object, 1, status);
        ASSERT_NE(big, nullptr) << status;
        STATSTG stat;
        EXPECT_EQ(big->Stat(&stat, STATFLAG_NONAME), S_OK);
        EXPECT_EQ(stat.cbSize.QuadPart, provider.contents[1].size());
        EXPECT_EQ(read_stream(big, status), provider.contents[1]);
        LARGE_INTEGER distance;
        distance.QuadPart = -5;
        EXPECT_EQ(big->Seek(distance, STREAM_SEEK_END, nullptr), S_OK);
        EXPECT_EQ(read_stream(big, status), provider.contents[1].substr(provider.contents[1].size() - 5));

        provider.fail = true;
        EXPECT_EQ(big->Seek({}, STREAM_SEEK_SET, nullptr), S_OK);
        EXPECT_EQ(read_stream(big, status), "");
        EXPECT_EQ(status, STG_E_READFAULT);
        provider.fail = false;
        big->Release();

        provider.offer->cancel();
        for (auto i = 0; i < 100 && SUCCEEDED(status = S_OK); ++i) {
          auto *stream = open_file(object, 1, status);
          if (!stream) {
            break;
          }
          stream->Release();
          std::this_thread::sleep_for(10ms);
        }
        EXPECT_TRUE(FAILED(status));
        // The files can be pasted again.
        EXPECT_EQ(read_names(object).size(), 3);
        big = open_file(object, 1, status);
        ASSERT_NE(big, nullptr);
        EXPECT_EQ(read_stream(big, status), provider.contents[1]);
        big->Release();

        // Something else is copied during the paste.
        big = open_file(object, 1, status);
        ASSERT_NE(big, nullptr);
        copy({{CF_UNICODETEXT, encode(L"new")}});
        std::this_thread::sleep_for(700ms);
        EXPECT_FALSE(provider.finished);
        EXPECT_EQ(read_stream(big, status), provider.contents[1]);
        big->Release();
      });
      for (auto i = 0; i < 300 && !provider.finished; ++i) {
        std::this_thread::sleep_for(10ms);
      }
      EXPECT_TRUE(provider.finished);
      EXPECT_EQ(backend->read().text, "new");
    }

    /**
     * @brief Create the content for `check_offer()`.
     * @param provider Receives the content.
     * @return Matching file list.
     */
    static std::vector<clipboard::entry_t> make_files(provider_t &provider) {
      std::string big;
      for (auto i = 0; big.size() < 1'000'000; ++i) {
        big += std::to_string(i) + ' ';
      }
      provider.contents = {"", big, ""};
      return {{"\xE6\xAA\x94", 0, true}, {"\xE6\xAA\x94/big", big.size()}, {"empty", 0}};
    }

    HWINSTA original = nullptr;
    HWINSTA station = nullptr;
    HDESK desktop = nullptr;
    std::atomic_int changes {0};
    std::unique_ptr<clipboard::backend_t> backend;
  };

  TEST_F(WindowsClipboardTest, ReadsTextAndReportsChanges) {
    const auto sequence = backend->sequence();
    copy({{CF_UNICODETEXT, encode(L"\u4E2D\u6587 \U0001F600")}});
    EXPECT_NE(backend->sequence(), sequence);
    const auto content = backend->read();
    EXPECT_EQ(content.kind, kind_e::text);
    EXPECT_EQ(content.text, "\xE4\xB8\xAD\xE6\x96\x87 \xF0\x9F\x98\x80");
    for (auto i = 0; i < 100 && changes == 0; ++i) {
      std::this_thread::sleep_for(10ms);
    }
    EXPECT_GT(changes, 0);
  }

  TEST_F(WindowsClipboardTest, IgnoresPrivateAndEmptyContent) {
    const auto text = encode(L"secret");
    const auto disabled = std::string(sizeof(DWORD), '\0');
    for (const auto &[name, data] : {std::pair {L"ExcludeClipboardContentFromMonitorProcessing", "1"s}, {L"Clipboard Viewer Ignore", "1"s}, {L"CanIncludeInClipboardHistory", disabled}, {L"CanUploadToCloudClipboard", disabled}}) {
      copy({{CF_UNICODETEXT, text}, {RegisterClipboardFormatW(name), data}});
      EXPECT_EQ(backend->read().kind, kind_e::none);
    }
    copy({});
    EXPECT_EQ(backend->read().kind, kind_e::none);
    copy({{RegisterClipboardFormatW(L"CanIncludeInClipboardHistory"), "\1\0\0\0"s}, {CF_UNICODETEXT, text}});
    EXPECT_EQ(backend->read().kind, kind_e::text);
  }

  TEST_F(WindowsClipboardTest, RejectsOversizedText) {
    copy({{CF_UNICODETEXT, encode(std::wstring(clipboard::MAX_TEXT_SIZE + 1, L'a'))}});
    EXPECT_EQ(backend->read().kind, kind_e::too_large);
    copy({{CF_UNICODETEXT, encode(std::wstring(clipboard::MAX_TEXT_SIZE / 2, L'\u4E2D'))}});
    EXPECT_EQ(backend->read().kind, kind_e::too_large);
  }

  TEST_F(WindowsClipboardTest, WritesText) {
    ASSERT_TRUE(backend->write_text("a\nb\r\nc"));
    // Content written by synchronization is never sent back.
    EXPECT_EQ(backend->read().kind, kind_e::none);
    run([]() {
      ASSERT_TRUE(OpenClipboard(nullptr));
      EXPECT_STREQ(static_cast<const wchar_t *>(GlobalLock(GetClipboardData(CF_UNICODETEXT))), L"a\r\nb\r\nc");
      CloseClipboard();
    });
    EXPECT_FALSE(backend->write_text(""));
    EXPECT_FALSE(backend->write_text("\xFF"));
  }

  TEST_F(WindowsClipboardTest, WritesAndReadsFiles) {
    const std::filesystem::path first {L"C:/data/\u6A94\u6848.txt"};
    const std::filesystem::path second {L"C:/data/folder"};
    ASSERT_TRUE(backend->write_files({first, second}));
    std::string drop;
    run([&]() {
      ASSERT_TRUE(OpenClipboard(nullptr));
      const auto memory = GetClipboardData(CF_HDROP);
      ASSERT_NE(memory, nullptr);
      EXPECT_EQ(DragQueryFileW(static_cast<HDROP>(memory), 0xFFFFFFFF, nullptr, 0), 2);
      drop.assign(static_cast<const char *>(GlobalLock(memory)), GlobalSize(memory));
      GlobalUnlock(memory);
      const auto effect = GetClipboardData(RegisterClipboardFormatW(L"Preferred DropEffect"));
      ASSERT_NE(effect, nullptr);
      EXPECT_EQ(*static_cast<const DWORD *>(GlobalLock(effect)), DROPEFFECT_COPY);
      GlobalUnlock(effect);
      CloseClipboard();
    });

    copy({{CF_HDROP, drop}, {CF_UNICODETEXT, encode(L"ignored")}});
    const auto content = backend->read();
    ASSERT_EQ(content.kind, kind_e::files);
    ASSERT_EQ(content.files.size(), 2);
    EXPECT_EQ(content.files[0].wstring(), L"C:\\data\\\u6A94\u6848.txt");
    EXPECT_FALSE(backend->write_files({}));
  }

  TEST_F(WindowsClipboardTest, ReadsAndWritesImages) {
    const std::vector<DWORD> pixels {0x00FF0000, 0x0000FF00, 0x00123456};
    copy({{CF_DIB, make_dib(pixels)}});
    const auto content = backend->read();
    ASSERT_EQ(content.kind, kind_e::image);
    EXPECT_TRUE(content.image.starts_with("\x89PNG"));

    ASSERT_TRUE(backend->write_image(content.image));
    EXPECT_EQ(backend->read().kind, kind_e::none);
    EXPECT_TRUE(paste(RegisterClipboardFormatW(L"PNG")).starts_with(content.image));
    const auto dib = paste(CF_DIB);
    ASSERT_GE(dib.size(), sizeof(BITMAPINFOHEADER) + pixels.size() * sizeof(DWORD));
    for (std::size_t i = 0; i < pixels.size(); ++i) {
      DWORD pixel;
      std::memcpy(&pixel, dib.data() + sizeof(BITMAPINFOHEADER) + i * sizeof(pixel), sizeof(pixel));
      EXPECT_EQ(pixel, pixels[i] | 0xFF000000);
    }

    // PNG data is preferred and passed on unchanged.
    copy({{CF_DIB, make_dib({0})}, {RegisterClipboardFormatW(L"PNG"), content.image}});
    EXPECT_TRUE(backend->read().image.starts_with(content.image));
    copy({{CF_DIB, make_dib(pixels)}, {CF_UNICODETEXT, encode(L"cell")}});
    EXPECT_EQ(backend->read().kind, kind_e::text);
  }

  TEST_F(WindowsClipboardTest, ReadsBitmapVariants) {
    // Color masks after the header
    auto masks = make_dib({0x00FF0000, 0x0000FF00, 0x00123456, 0x00FFFFFF});
    reinterpret_cast<BITMAPINFOHEADER *>(masks.data())->biCompression = BI_BITFIELDS;
    reinterpret_cast<BITMAPINFOHEADER *>(masks.data())->biWidth = 1;
    copy({{CF_DIB, masks}});
    EXPECT_EQ(backend->read().kind, kind_e::image);

    // Palette
    BITMAPINFOHEADER info {};
    info.biSize = sizeof(info);
    info.biWidth = 1;
    info.biHeight = 1;
    info.biPlanes = 1;
    info.biBitCount = 8;
    copy({{CF_DIB, std::string {reinterpret_cast<const char *>(&info), sizeof(info)} + std::string(256 * sizeof(RGBQUAD) + 4, '\x7F')}});
    EXPECT_EQ(backend->read().kind, kind_e::image);
  }

  TEST_F(WindowsClipboardTest, RejectsInvalidImages) {
    EXPECT_FALSE(backend->write_image(""));
    EXPECT_FALSE(backend->write_image("not an image"));

    copy({{CF_DIB, "short"}});
    EXPECT_EQ(backend->read().kind, kind_e::none);
    copy({{CF_DIB, make_dib({})}});
    EXPECT_EQ(backend->read().kind, kind_e::none);
    auto huge = make_dib({0});
    reinterpret_cast<BITMAPINFOHEADER *>(huge.data())->biWidth = 20000;
    reinterpret_cast<BITMAPINFOHEADER *>(huge.data())->biHeight = 20000;
    copy({{CF_DIB, huge}});
    EXPECT_EQ(backend->read().kind, kind_e::none);
    copy({{RegisterClipboardFormatW(L"PNG"), std::string(clipboard::MAX_IMAGE_SIZE + 1, 'a')}});
    EXPECT_EQ(backend->read().kind, kind_e::too_large);
  }

  TEST_F(WindowsClipboardTest, RunsFileOperationsForTheUser) {
    EXPECT_FALSE(backend->staging_root().empty());
    auto ran = false;
    EXPECT_TRUE(backend->run_as_user([&]() {
      ran = true;
    }));
    EXPECT_TRUE(ran);
  }

  TEST_F(WindowsClipboardTest, OffersFiles) {
    provider_t provider;
    const auto entries = make_files(provider);
    run([&]() {
      provider.start(backend->offer_files(entries, provider.callbacks()));
    });
    ASSERT_NE(provider.offer, nullptr);
    check_offer(provider);
    provider.answers.clear();
  }

  TEST_F(WindowsClipboardTest, WithdrawsOfferedFiles) {
    provider_t provider;
    const auto entries = make_files(provider);
    run([&]() {
      provider.start(backend->offer_files(entries, provider.callbacks()));
    });
    ASSERT_NE(provider.offer, nullptr);
    provider.offer.reset();
    run([]() {
      ASSERT_TRUE(OpenClipboard(nullptr));
      EXPECT_EQ(CountClipboardFormats(), 0);
      CloseClipboard();
    });
  }

  TEST_F(WindowsClipboardTest, OffersFilesInUserProcess) {
    const auto sunshine = get_sunshine();
    if (!std::filesystem::exists(sunshine)) {
      GTEST_SKIP() << "Sunshine hasn't been built";
    }
    // COM can't reach other processes when it was used before the window station changed, as earlier tests did.
    constexpr auto child_variable = L"SUNSHINE_CLIPBOARD_TEST_CHILD";
    if (GetEnvironmentVariableW(child_variable, nullptr, 0) == 0) {
      std::wstring command = L"\"" + get_test_path().wstring() + L"\" --gtest_filter=WindowsClipboardTest.OffersFilesInUserProcess";
      STARTUPINFOW startup {};
      startup.cb = sizeof(startup);
      PROCESS_INFORMATION process {};
      SetEnvironmentVariableW(child_variable, L"1");
      const auto created = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
      SetEnvironmentVariableW(child_variable, nullptr);
      ASSERT_TRUE(created) << GetLastError();
      EXPECT_EQ(WaitForSingleObject(process.hProcess, 60000), WAIT_OBJECT_0);
      DWORD exit_code = 1;
      EXPECT_TRUE(GetExitCodeProcess(process.hProcess, &exit_code));
      EXPECT_EQ(exit_code, 0);
      TerminateProcess(process.hProcess, 1);
      CloseHandle(process.hThread);
      CloseHandle(process.hProcess);
      return;
    }
    HANDLE token = nullptr;
    ASSERT_TRUE(OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token)) << GetLastError();
    provider_t provider;
    const auto entries = make_files(provider);
    provider.start(platf::virtual_files::offer_in_user_process(token, sunshine, get_desktop_name(), entries, provider.callbacks()));
    ASSERT_NE(provider.offer, nullptr);
    check_offer(provider);
    provider.answers.clear();

    provider_t withdrawn;
    withdrawn.start(platf::virtual_files::offer_in_user_process(token, sunshine, get_desktop_name(), make_files(withdrawn), withdrawn.callbacks()));
    ASSERT_NE(withdrawn.offer, nullptr);
    withdrawn.offer.reset();
    EXPECT_TRUE(withdrawn.finished);
    EXPECT_EQ(platf::virtual_files::offer_in_user_process(token, "C:\\missing\\sunshine.exe", get_desktop_name(), entries, withdrawn.callbacks()), nullptr);
    EXPECT_EQ(platf::virtual_files::offer_in_user_process(token, sunshine, get_desktop_name(), {{"../bad", 1}}, withdrawn.callbacks()), nullptr);
    CloseHandle(token);
  }

  TEST_F(WindowsClipboardTest, ReadsInUserProcess) {
    const auto sunshine = get_sunshine();
    if (!std::filesystem::exists(sunshine)) {
      GTEST_SKIP() << "Sunshine hasn't been built";
    }
    HANDLE token = nullptr;
    ASSERT_TRUE(OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token)) << GetLastError();

    const auto desktop_name = get_desktop_name();

    const auto read = [&]() {
      std::optional<clipboard::content_t> content;
      run([&]() {
        content = clipboard::read_in_user_process(token, sunshine, desktop_name);
      });
      return content;
    };

    copy({{CF_UNICODETEXT, encode(L"text \u6587\u5B57")}});
    auto content = read();
    ASSERT_TRUE(content);
    EXPECT_EQ(content->kind, kind_e::text);
    EXPECT_EQ(content->text, "text \xE6\x96\x87\xE5\xAD\x97");

    const std::vector<std::filesystem::path> files {L"C:\\a\\\u6587\u5B57.txt", L"C:\\b.json"};
    DROPFILES header {};
    header.pFiles = sizeof(header);
    header.fWide = TRUE;
    std::string drop {reinterpret_cast<const char *>(&header), sizeof(header)};
    for (const auto &file : files) {
      drop += encode(file.native());
    }
    drop += encode(L"");
    copy({{CF_HDROP, drop}});
    content = read();
    ASSERT_TRUE(content);
    EXPECT_EQ(content->kind, kind_e::files);
    EXPECT_EQ(content->files, files);

    copy({{CF_DIB, make_dib(std::vector<DWORD>(3000, 0x00123456))}});
    content = read();
    ASSERT_TRUE(content);
    EXPECT_EQ(content->kind, kind_e::image);
    EXPECT_TRUE(content->image.starts_with("\x89PNG"));

    copy({{CF_UNICODETEXT, encode(L"secret")}, {RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing"), "x"}});
    content = read();
    ASSERT_TRUE(content);
    EXPECT_EQ(content->kind, kind_e::none);

    EXPECT_FALSE(clipboard::read_in_user_process(token, "C:\\missing\\sunshine.exe", desktop_name));
    CloseHandle(token);
  }

  TEST(WindowsClipboardReaderTest, RejectsInvalidOutput) {
    const auto output = [](const kind_e kind, const std::string &data) {
      return std::string(1, static_cast<char>(kind)) + data;
    };
    EXPECT_FALSE(clipboard::parse_reader_output(""));
    EXPECT_FALSE(clipboard::parse_reader_output("\x7F"));
    EXPECT_FALSE(clipboard::parse_reader_output(output(kind_e::text, "")));
    EXPECT_FALSE(clipboard::parse_reader_output(output(kind_e::text, std::string(clipboard::MAX_TEXT_SIZE + 1, 'a'))));
    EXPECT_FALSE(clipboard::parse_reader_output(output(kind_e::image, "")));
    EXPECT_FALSE(clipboard::parse_reader_output(output(kind_e::files, "")));
    EXPECT_FALSE(clipboard::parse_reader_output(output(kind_e::files, "abc")));
    EXPECT_FALSE(clipboard::parse_reader_output(output(kind_e::files, "ab")));
    EXPECT_EQ(clipboard::parse_reader_output(output(kind_e::none, ""))->kind, kind_e::none);
    EXPECT_EQ(clipboard::parse_reader_output(output(kind_e::too_large, ""))->kind, kind_e::too_large);
  }
}  // namespace

#endif
