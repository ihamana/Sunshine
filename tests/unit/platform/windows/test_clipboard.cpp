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
  #include <optional>
  #include <string>
  #include <thread>

  // platform includes
  #include <ShlObj.h>
  #include <Windows.h>

  // local includes
  #include <src/clipboard.h>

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

  TEST_F(WindowsClipboardTest, ReadsInUserProcess) {
    std::wstring test_path(32768, L'\0');
    test_path.resize(GetModuleFileNameW(nullptr, test_path.data(), static_cast<DWORD>(test_path.size())));
    const auto sunshine = std::filesystem::path {test_path}.parent_path().parent_path() / "sunshine.exe";
    if (!std::filesystem::exists(sunshine)) {
      GTEST_SKIP() << "Sunshine hasn't been built";
    }
    HANDLE token = nullptr;
    ASSERT_TRUE(OpenProcessToken(GetCurrentProcess(), TOKEN_ALL_ACCESS, &token)) << GetLastError();

    std::array<wchar_t, 256> station_name {};
    ASSERT_TRUE(GetUserObjectInformationW(station, UOI_NAME, station_name.data(), sizeof(station_name), nullptr));
    const auto desktop_name = std::wstring {station_name.data()} + L"\\clipboard";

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
