/**
 * @file src/platform/windows/clipboard.cpp
 * @brief Definitions for the Windows clipboard backend.
 */
// standard includes
#include <algorithm>
#include <chrono>
#include <cstring>
#include <future>
#include <thread>
#include <utility>

// platform includes
// clang-format off
// Windows.h needs to be included first
#include <Windows.h>
#include <KnownFolders.h>
#include <ShlObj.h>
#include <wincodec.h>
#include <wrl/client.h>
// clang-format on

// lib includes
#include <boost/log/core.hpp>

// local includes
#include "misc.h"
#include "src/clipboard.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "utf_utils.h"

using namespace std::literals;

namespace platf {
  namespace fs = std::filesystem;

  namespace {
    constexpr UINT INVOKE_MESSAGE = WM_APP + 1;  ///< Asks the window thread to run the pending operation.
    constexpr auto OPEN_ATTEMPTS = 20;  ///< Attempts to open a clipboard that another application is using.
    constexpr auto OPEN_RETRY_DELAY = 25ms;  ///< Delay between those attempts.
    constexpr auto READER_TIMEOUT = 15s;  ///< Longest time that reading the clipboard in another process may take.
    constexpr std::size_t MAX_READER_OUTPUT = clipboard::MAX_IMAGE_SIZE + 1024;  ///< Largest output accepted from that process.

    /**
     * @brief Keeps the clipboard open for the current scope.
     */
    class clipboard_lock_t {
    public:
      /**
       * @brief Open the clipboard.
       *
       * @param window Window that owns data written to the clipboard.
       */
      explicit clipboard_lock_t(const HWND window) {
        for (auto attempt = 0; attempt < OPEN_ATTEMPTS && !opened; ++attempt) {
          if (attempt > 0) {
            std::this_thread::sleep_for(OPEN_RETRY_DELAY);
          }
          opened = OpenClipboard(window);
        }
        if (!opened) {
          BOOST_LOG(warning) << "Clipboard: couldn't open the clipboard: "sv << GetLastError();
        }
      }

      ~clipboard_lock_t() {
        if (opened) {
          CloseClipboard();
        }
      }

      clipboard_lock_t(const clipboard_lock_t &) = delete;
      clipboard_lock_t &operator=(const clipboard_lock_t &) = delete;

      /**
       * @brief Check whether the clipboard was opened.
       */
      explicit operator bool() const {
        return opened;
      }

    private:
      bool opened = false;
    };

    /**
     * @brief Put a block of memory on the open clipboard.
     *
     * @param format Clipboard format.
     * @param data Data to copy.
     * @param size Size of the data in bytes.
     * @return `true` on success.
     */
    bool set_data(const UINT format, const void *data, const std::size_t size) {
      const auto memory = GlobalAlloc(GMEM_MOVEABLE, size);
      if (!memory) {
        return false;
      }
      if (auto *target = GlobalLock(memory)) {
        std::memcpy(target, data, size);
        GlobalUnlock(memory);
        // The clipboard owns the memory after a successful call.
        if (SetClipboardData(format, memory)) {
          return true;
        }
      }
      GlobalFree(memory);
      return false;
    }

    /**
     * @brief Check whether an application set a clipboard flag to zero.
     *
     * @param format Format holding a `DWORD` flag.
     * @return `true` when the flag is present and zero.
     */
    bool is_flag_cleared(const UINT format) {
      const auto memory = IsClipboardFormatAvailable(format) ? GetClipboardData(format) : nullptr;
      if (!memory || GlobalSize(memory) < sizeof(DWORD)) {
        return false;
      }
      DWORD value = 1;
      if (const auto *data = GlobalLock(memory)) {
        std::memcpy(&value, data, sizeof(value));
        GlobalUnlock(memory);
      }
      return value == 0;
    }

    /**
     * @brief Convert line endings to the Windows convention.
     *
     * @param text Text with any mix of LF and CRLF line endings.
     * @return Text with CRLF line endings.
     */
    std::wstring to_crlf(const std::wstring &text) {
      std::wstring result;
      result.reserve(text.size());
      for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\n' && (i == 0 || text[i - 1] != L'\r')) {
          result += L'\r';
        }
        result += text[i];
      }
      return result;
    }

    /**
     * @brief Copy a block of memory from the open clipboard.
     *
     * @param format Clipboard format.
     * @param limit Largest accepted size in bytes.
     * @param data Receives the data.
     * @return `false` when the data exceeds the limit.
     */
    bool get_data(const UINT format, const std::size_t limit, std::string &data) {
      const auto memory = IsClipboardFormatAvailable(format) ? GetClipboardData(format) : nullptr;
      if (!memory) {
        return true;
      }
      const auto size = GlobalSize(memory);
      if (size > limit) {
        return false;
      }
      if (const auto *source = static_cast<const char *>(GlobalLock(memory))) {
        data.assign(source, size);
        GlobalUnlock(memory);
      }
      return true;
    }

    /**
     * @brief Converts between PNG images and device-independent bitmaps.
     * @details Must not be used on the window thread, because converting large images takes a while.
     */
    class image_converter_t {
    public:
      image_converter_t():
          com_status {CoInitializeEx(nullptr, COINIT_MULTITHREADED)} {
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
      }

      ~image_converter_t() {
        factory.Reset();
        if (SUCCEEDED(com_status)) {
          CoUninitialize();
        }
      }

      image_converter_t(const image_converter_t &) = delete;
      image_converter_t &operator=(const image_converter_t &) = delete;

      /**
       * @brief Encode a bitmap.
       *
       * @param dib Content of `CF_DIB`.
       * @return PNG data, or an empty string when the bitmap is invalid.
       */
      std::string to_png(const std::string &dib) const {
        // A bitmap file is a small header followed by the content of CF_DIB.
        BITMAPINFOHEADER info;
        if (dib.size() < sizeof(info)) {
          return {};
        }
        std::memcpy(&info, dib.data(), sizeof(info));
        std::uint64_t colors = info.biClrUsed;
        if (colors == 0 && info.biBitCount <= 8) {
          colors = 1ULL << info.biBitCount;
        }
        std::uint64_t pixels = info.biSize + colors * sizeof(RGBQUAD);
        if (info.biSize == sizeof(info) && info.biCompression == BI_BITFIELDS) {
          pixels += 3 * sizeof(DWORD);
        }
        if (info.biSize < sizeof(info) || pixels >= dib.size()) {
          return {};
        }
        BITMAPFILEHEADER header {};
        header.bfType = 0x4D42;
        header.bfSize = static_cast<DWORD>(sizeof(header) + dib.size());
        header.bfOffBits = static_cast<DWORD>(sizeof(header) + pixels);
        std::string file(reinterpret_cast<const char *>(&header), sizeof(header));
        file += dib;

        // Most applications leave the alpha channel of bitmaps uninitialized, so it has to be dropped.
        UINT width;
        UINT height;
        const auto source = decode(file, GUID_WICPixelFormat24bppBGR, width, height);
        Microsoft::WRL::ComPtr<IStream> stream;
        Microsoft::WRL::ComPtr<IWICBitmapEncoder> encoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameEncode> frame;
        if (!source || FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) || FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) || FAILED(encoder->CreateNewFrame(&frame, nullptr)) || FAILED(frame->Initialize(nullptr)) || FAILED(frame->WriteSource(source.Get(), nullptr)) || FAILED(frame->Commit()) || FAILED(encoder->Commit())) {
          return {};
        }

        STATSTG stat;
        if (FAILED(stream->Stat(&stat, STATFLAG_NONAME)) || FAILED(stream->Seek({}, STREAM_SEEK_SET, nullptr))) {
          return {};
        }
        std::string png(static_cast<std::size_t>(stat.cbSize.QuadPart), '\0');
        ULONG read = 0;
        if (FAILED(stream->Read(png.data(), static_cast<ULONG>(png.size()), &read)) || read != png.size()) {
          return {};
        }
        return png;
      }

      /**
       * @brief Decode a PNG image.
       *
       * @param png PNG data.
       * @return Content for `CF_DIB`, or an empty string when the image is invalid.
       */
      std::string to_dib(const std::string &png) const {
        UINT width;
        UINT height;
        const auto source = decode(png, GUID_WICPixelFormat32bppPBGRA, width, height);
        if (!source) {
          return {};
        }
        BITMAPINFOHEADER info {};
        info.biSize = sizeof(info);
        info.biWidth = static_cast<LONG>(width);
        info.biHeight = static_cast<LONG>(height);
        info.biPlanes = 1;
        info.biBitCount = 32;
        info.biCompression = BI_RGB;
        const auto stride = static_cast<std::size_t>(width) * 4;
        info.biSizeImage = static_cast<DWORD>(stride * height);
        std::string dib(sizeof(info) + info.biSizeImage, '\0');
        std::memcpy(dib.data(), &info, sizeof(info));

        // The rows of bitmaps are stored from bottom to top.
        for (UINT y = 0; y < height; ++y) {
          auto *row = reinterpret_cast<BYTE *>(dib.data() + sizeof(info) + stride * (height - 1 - y));
          const WICRect rect {0, static_cast<INT>(y), static_cast<INT>(width), 1};
          if (FAILED(source->CopyPixels(&rect, static_cast<UINT>(stride), static_cast<UINT>(stride), row))) {
            return {};
          }
          // Show transparent areas in white, because bitmaps don't reliably support transparency.
          for (std::size_t x = 0; x < stride; x += 4) {
            const auto missing = static_cast<BYTE>(255 - row[x + 3]);
            for (std::size_t channel = 0; channel < 4; ++channel) {
              row[x + channel] = static_cast<BYTE>(row[x + channel] + missing);
            }
          }
        }
        return dib;
      }

    private:
      /**
       * @brief Open the first frame of an image.
       *
       * @param data Image file, which must outlive the result.
       * @param format Wanted pixel format.
       * @param width Receives the width in pixels.
       * @param height Receives the height in pixels.
       * @return Image, or `nullptr` when the file is invalid or has too many pixels.
       */
      Microsoft::WRL::ComPtr<IWICBitmapSource> decode(const std::string &data, const GUID &format, UINT &width, UINT &height) const {
        Microsoft::WRL::ComPtr<IWICStream> stream;
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        auto *bytes = reinterpret_cast<BYTE *>(const_cast<char *>(data.data()));
        if (!factory || FAILED(factory->CreateStream(&stream)) || FAILED(stream->InitializeFromMemory(bytes, static_cast<DWORD>(data.size()))) || FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) || FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&width, &height))) {
          return nullptr;
        }
        if (width == 0 || height == 0 || static_cast<std::uint64_t>(width) * height > clipboard::MAX_IMAGE_PIXELS) {
          return nullptr;
        }
        if (FAILED(factory->CreateFormatConverter(&converter)) || FAILED(converter->Initialize(frame.Get(), format, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
          return nullptr;
        }
        return converter;
      }

      HRESULT com_status;  ///< Result of initializing COM on this thread.
      Microsoft::WRL::ComPtr<IWICImagingFactory> factory;  ///< Creates codecs.
    };

    /**
     * @brief Clipboard backend running on a message-only window.
     */
    class clipboard_backend_t: public clipboard::backend_t {
    public:
      /**
       * @brief Start the window thread.
       *
       * @param on_change Called when the clipboard changes.
       */
      explicit clipboard_backend_t(std::function<void()> on_change):
          on_change {std::move(on_change)} {
        std::promise<HWND> created;
        auto window_future = created.get_future();
        thread = std::thread {[this, created = std::move(created)]() mutable {
          run(created);
        }};
        window = window_future.get();
      }

      ~clipboard_backend_t() override {
        if (window) {
          PostMessageW(window, WM_CLOSE, 0, 0);
        }
        thread.join();
      }

      /**
       * @brief Check whether the clipboard is being monitored.
       */
      explicit operator bool() const {
        return window != nullptr;
      }

      std::uint64_t sequence() override {
        return GetClipboardSequenceNumber();
      }

      clipboard::content_t read() override {
        if (is_running_as_system()) {
          return read_as_user();
        }
        clipboard::content_t content;
        std::string dib;
        invoke([&]() {
          content = read_clipboard(dib);
        });
        if (!dib.empty()) {
          content.image = image_converter_t {}.to_png(dib);
          content.kind = content.image.empty() ? clipboard::kind_e::none : clipboard::kind_e::image;
        }
        if (content.image.size() > clipboard::MAX_IMAGE_SIZE) {
          return {.kind = clipboard::kind_e::too_large};
        }
        return content;
      }

      bool write_text(const std::string &text) override {
        const auto wide = to_crlf(utf_utils::from_utf8(text));
        if (wide.empty()) {
          return false;
        }
        return write([&wide]() {
          return set_data(CF_UNICODETEXT, wide.c_str(), (wide.size() + 1) * sizeof(wchar_t));
        });
      }

      bool write_files(const std::vector<fs::path> &files) override {
        // CF_HDROP is a header followed by null-terminated paths and a final terminator.
        std::wstring paths;
        for (const auto &file : files) {
          paths += fs::path {file}.make_preferred().wstring();
          paths += L'\0';
        }
        if (paths.empty()) {
          return false;
        }
        paths += L'\0';

        DROPFILES header {};
        header.pFiles = sizeof(header);
        header.fWide = TRUE;
        std::vector<std::byte> data(sizeof(header) + paths.size() * sizeof(wchar_t));
        std::memcpy(data.data(), &header, sizeof(header));
        std::memcpy(data.data() + sizeof(header), paths.data(), paths.size() * sizeof(wchar_t));
        return write([this, &data]() {
          // Without this effect, pasting could move the files out of the transfer directory.
          constexpr DWORD effect = DROPEFFECT_COPY;
          return set_data(CF_HDROP, data.data(), data.size()) && set_data(drop_effect_format, &effect, sizeof(effect));
        });
      }

      bool write_image(const std::string &png) override {
        const auto dib = image_converter_t {}.to_dib(png);
        if (dib.empty()) {
          return false;
        }
        return write([this, &png, &dib]() {
          return set_data(png_format, png.data(), png.size()) && set_data(CF_DIB, dib.data(), dib.size());
        });
      }

      fs::path staging_root() override {
        if (!is_running_as_system()) {
          std::error_code ec;
          const auto directory = fs::temp_directory_path(ec);
          return ec ? fs::path {} : directory / "SunshineClipboard";
        }

        const auto token = retrieve_users_token(false);
        if (!token) {
          return {};
        }
        auto close_token = util::fail_guard([token]() {
          CloseHandle(token);
        });
        PWSTR directory = nullptr;
        const auto status = SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, token, &directory);
        auto free_directory = util::fail_guard([&directory]() {
          CoTaskMemFree(directory);
        });
        if (FAILED(status)) {
          print_status("Clipboard: couldn't find the user's data directory"sv, status);
          return {};
        }
        return fs::path {directory} / "Temp" / "SunshineClipboard";
      }

      bool run_as_user(const std::function<void()> &operation) override {
        if (!is_running_as_system()) {
          operation();
          return true;
        }
        // Never fall back to SYSTEM permissions for paths taken from the clipboard.
        const auto token = retrieve_users_token(false);
        if (!token) {
          return false;
        }
        auto close_token = util::fail_guard([token]() {
          CloseHandle(token);
        });
        return !impersonate_current_user(token, operation);
      }

    private:
      /**
       * @brief Read the clipboard in a process that belongs to the desktop user.
       * @details Windows hides formats that applications only create on demand from services. This includes the files
       * copied in Explorer, and could include the formats that mark private content.
       *
       * @return Clipboard content that may be synchronized.
       */
      static clipboard::content_t read_as_user() {
        const auto token = retrieve_users_token(false);
        if (!token) {
          return {};
        }
        auto close_token = util::fail_guard([token]() {
          CloseHandle(token);
        });
        std::wstring executable(32768, L'\0');
        executable.resize(GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size())));
        return clipboard::read_in_user_process(token, executable, L"winsta0\\default").value_or(clipboard::content_t {});
      }

      /**
       * @brief Run the message loop of the clipboard window.
       *
       * @param created Receives the window, or `nullptr` on failure.
       */
      void run(std::promise<HWND> &created) {
        set_thread_name("clipboard");
        const auto instance = GetModuleHandleW(nullptr);
        WNDCLASSW window_class {};
        window_class.lpfnWndProc = window_proc;
        window_class.hInstance = instance;
        window_class.lpszClassName = L"SunshineClipboard";
        // The class outlives this window when the service is recreated.
        RegisterClassW(&window_class);

        const auto created_window = CreateWindowExW(0, window_class.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, this);
        if (!created_window || !AddClipboardFormatListener(created_window)) {
          BOOST_LOG(error) << "Clipboard: couldn't monitor the clipboard: "sv << GetLastError();
          if (created_window) {
            DestroyWindow(created_window);
          }
          created.set_value(nullptr);
          return;
        }
        created.set_value(created_window);

        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
          DispatchMessageW(&message);
        }
      }

      /**
       * @brief Handle messages of the clipboard window.
       *
       * @param window Receiving window.
       * @param message Message identifier.
       * @param wparam First message parameter.
       * @param lparam Second message parameter.
       * @return Message result.
       */
      static LRESULT CALLBACK window_proc(const HWND window, const UINT message, const WPARAM wparam, const LPARAM lparam) {
        if (message == WM_NCCREATE) {
          SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW *>(lparam)->lpCreateParams));
        }
        auto *self = reinterpret_cast<clipboard_backend_t *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        switch (message) {
          case WM_CLIPBOARDUPDATE:
            self->on_change();
            return 0;
          case INVOKE_MESSAGE:
            // The message carries no pointer, because other processes can send messages too.
            if (const auto *operation = std::exchange(self->pending, nullptr)) {
              (*operation)();
            }
            return 0;
          case WM_DESTROY:
            RemoveClipboardFormatListener(window);
            PostQuitMessage(0);
            return 0;
          default:
            return DefWindowProcW(window, message, wparam, lparam);
        }
      }

      /**
       * @brief Run an operation on the window thread and wait for it.
       *
       * @param operation Operation to run. It must not throw.
       */
      void invoke(const std::function<void()> &operation) {
        std::scoped_lock lock {invoke_mutex};
        pending = &operation;
        SendMessageW(window, INVOKE_MESSAGE, 0, 0);
        pending = nullptr;
      }

      /**
       * @brief Replace the clipboard content on the window thread.
       *
       * @param set_content Puts the content on the open clipboard.
       * @return `true` on success.
       */
      bool write(const std::function<bool()> &set_content) {
        auto written = false;
        invoke([&]() {
          const clipboard_lock_t lock {window};
          constexpr char marker = 1;
          written = lock && EmptyClipboard() && set_content() && set_data(marker_format, &marker, sizeof(marker));
        });
        return written;
      }

      /**
       * @brief Read the clipboard on the window thread.
       *
       * @param dib Receives a bitmap that still has to be converted.
       * @return Clipboard content that may be synchronized.
       */
      clipboard::content_t read_clipboard(std::string &dib) const {
        const clipboard_lock_t lock {window};
        if (!lock || IsClipboardFormatAvailable(marker_format)) {
          return {};
        }
        // Password managers use these formats to keep secrets out of clipboard tools.
        if (IsClipboardFormatAvailable(exclude_format) || IsClipboardFormatAvailable(ignore_format) || is_flag_cleared(history_format) || is_flag_cleared(cloud_format)) {
          BOOST_LOG(debug) << "Clipboard: ignoring private content"sv;
          return {};
        }

        clipboard::content_t content;
        if (const auto drop = static_cast<HDROP>(GetClipboardData(CF_HDROP))) {
          const auto count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
          for (UINT i = 0; i < count; ++i) {
            std::wstring file(DragQueryFileW(drop, i, nullptr, 0) + 1, L'\0');
            file.resize(DragQueryFileW(drop, i, file.data(), static_cast<UINT>(file.size())));
            content.files.emplace_back(std::move(file));
          }
          content.kind = content.files.empty() ? clipboard::kind_e::none : clipboard::kind_e::files;
          return content;
        }

        const auto memory = GetClipboardData(CF_UNICODETEXT);
        if (const auto *text = memory ? static_cast<const wchar_t *>(GlobalLock(memory)) : nullptr) {
          const auto length = wcsnlen(text, GlobalSize(memory) / sizeof(wchar_t));
          if (length > clipboard::MAX_TEXT_SIZE) {
            content.kind = clipboard::kind_e::too_large;
          } else {
            content.text = utf_utils::to_utf8({text, length});
          }
          GlobalUnlock(memory);
        }
        if (content.text.size() > clipboard::MAX_TEXT_SIZE) {
          content.kind = clipboard::kind_e::too_large;
          content.text.clear();
        } else if (!content.text.empty()) {
          content.kind = clipboard::kind_e::text;
        }
        if (content.kind != clipboard::kind_e::none) {
          return content;
        }

        // Applications that support PNG usually offer it because bitmaps lose transparency.
        constexpr auto max_dib_size = static_cast<std::size_t>(clipboard::MAX_IMAGE_PIXELS * 4 + 1024);
        if (!get_data(png_format, clipboard::MAX_IMAGE_SIZE, content.image) || (content.image.empty() && !get_data(CF_DIB, max_dib_size, dib))) {
          content.kind = clipboard::kind_e::too_large;
        } else if (!content.image.empty()) {
          content.kind = clipboard::kind_e::image;
        }
        return content;
      }

      const UINT marker_format = RegisterClipboardFormatW(L"MoonlightClipboardSync");  ///< Marks content written by either end.
      const UINT drop_effect_format = RegisterClipboardFormatW(L"Preferred DropEffect");  ///< Requests a copy instead of a move.
      const UINT png_format = RegisterClipboardFormatW(L"PNG");  ///< PNG image, as used by browsers and image editors.
      const UINT exclude_format = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");  ///< Hides content from clipboard monitors.
      const UINT ignore_format = RegisterClipboardFormatW(L"Clipboard Viewer Ignore");  ///< Hides content from clipboard viewers.
      const UINT history_format = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");  ///< Zero keeps content out of the history.
      const UINT cloud_format = RegisterClipboardFormatW(L"CanUploadToCloudClipboard");  ///< Zero keeps content on this device.

      std::function<void()> on_change;  ///< Reports clipboard changes.
      std::mutex invoke_mutex;  ///< Serializes operations on the window thread.
      const std::function<void()> *pending = nullptr;  ///< Operation passed to the window thread.
      HWND window = nullptr;  ///< Message-only window.
      std::thread thread;  ///< Thread that owns the window.
    };
  }  // namespace
}  // namespace platf

namespace clipboard {
  int run_reader() {
    // The output is read by the service, so nothing else may be written to it.
    boost::log::core::get()->set_logging_enabled(false);
    platf::clipboard_backend_t backend {[]() {
      // Only the current content is needed.
    }};
    if (!backend) {
      return 1;
    }
    const auto content = backend.read();
    std::string output(1, static_cast<char>(content.kind));
    output += content.text;
    output += content.image;
    for (const auto &file : content.files) {
      const auto &path = file.native();
      output.append(reinterpret_cast<const char *>(path.c_str()), (path.size() + 1) * sizeof(wchar_t));
    }

    const auto pipe = GetStdHandle(STD_OUTPUT_HANDLE);
    for (std::size_t offset = 0; offset < output.size();) {
      DWORD written = 0;
      if (!WriteFile(pipe, output.data() + offset, static_cast<DWORD>(output.size() - offset), &written, nullptr) || written == 0) {
        return 1;
      }
      offset += written;
    }
    return 0;
  }

  std::optional<content_t> parse_reader_output(const std::string_view output) {
    if (output.empty()) {
      return std::nullopt;
    }
    content_t content;
    const auto data = output.substr(1);
    switch (static_cast<kind_e>(output[0])) {
      using enum kind_e;
      case none:
        return content;
      case too_large:
        content.kind = too_large;
        return content;
      case text:
        if (data.empty() || data.size() > MAX_TEXT_SIZE) {
          return std::nullopt;
        }
        content.kind = text;
        content.text = data;
        return content;
      case image:
        if (data.empty() || data.size() > MAX_IMAGE_SIZE) {
          return std::nullopt;
        }
        content.kind = image;
        content.image = data;
        return content;
      case files:
        {
          std::wstring paths(data.size() / sizeof(wchar_t), L'\0');
          std::memcpy(paths.data(), data.data(), paths.size() * sizeof(wchar_t));
          if (data.size() % sizeof(wchar_t) != 0 || paths.empty() || paths.back() != L'\0') {
            return std::nullopt;
          }
          for (std::size_t begin = 0; begin < paths.size();) {
            const auto end = paths.find(L'\0', begin);
            content.files.emplace_back(paths.substr(begin, end - begin));
            begin = end + 1;
          }
          content.kind = files;
          return content;
        }
      default:
        return std::nullopt;
    }
  }

  std::optional<content_t> read_in_user_process(const HANDLE token, const std::filesystem::path &executable, std::wstring desktop) {
    HANDLE read_pipe = nullptr;
    HANDLE write_pipe = nullptr;
    SECURITY_ATTRIBUTES attributes {sizeof(attributes), nullptr, TRUE};
    if (!CreatePipe(&read_pipe, &write_pipe, &attributes, 1024 * 1024)) {
      BOOST_LOG(error) << "Clipboard: couldn't create a pipe: "sv << GetLastError();
      return std::nullopt;
    }
    auto close_pipes = util::fail_guard([&]() {
      CloseHandle(read_pipe);
      if (write_pipe) {
        CloseHandle(write_pipe);
      }
    });
    SetHandleInformation(read_pipe, HANDLE_FLAG_INHERIT, 0);

    // Inherit nothing but the pipe, because the user must not get access to any handle of the service.
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<std::byte> buffer(size);
    STARTUPINFOEXW startup {};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdOutput = write_pipe;
    startup.StartupInfo.lpDesktop = desktop.data();
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
      return std::nullopt;
    }
    auto delete_attributes = util::fail_guard([&startup]() {
      DeleteProcThreadAttributeList(startup.lpAttributeList);
    });
    if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write_pipe, sizeof(write_pipe), nullptr, nullptr)) {
      return std::nullopt;
    }

    auto command = L"\"" + executable.wstring() + L"\" " + utf_utils::from_utf8(std::string {READER_ARGUMENT});
    PROCESS_INFORMATION process {};
    if (!CreateProcessAsUserW(token, executable.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process)) {
      const auto start_error = GetLastError();
      BOOST_LOG(error) << "Clipboard: couldn't start the process that reads the clipboard: "sv << start_error;
      return std::nullopt;
    }
    CloseHandle(process.hThread);
    CloseHandle(std::exchange(write_pipe, nullptr));
    auto close_process = util::fail_guard([&process]() {
      // This has no effect on a process that has already finished.
      TerminateProcess(process.hProcess, 1);
      CloseHandle(process.hProcess);
    });

    std::string output;
    const auto deadline = std::chrono::steady_clock::now() + platf::READER_TIMEOUT;
    for (;;) {
      DWORD available = 0;
      if (!PeekNamedPipe(read_pipe, nullptr, 0, nullptr, &available, nullptr)) {
        // The process has closed its end of the pipe.
        break;
      }
      if (output.size() + available > platf::MAX_READER_OUTPUT || std::chrono::steady_clock::now() > deadline) {
        BOOST_LOG(warning) << "Clipboard: reading the clipboard took too long or returned too much data"sv;
        return std::nullopt;
      }
      if (available == 0) {
        std::this_thread::sleep_for(5ms);
        continue;
      }
      const auto offset = output.size();
      output.resize(offset + available);
      DWORD read = 0;
      if (!ReadFile(read_pipe, output.data() + offset, available, &read, nullptr)) {
        return std::nullopt;
      }
      output.resize(offset + read);
    }

    DWORD exit_code = 1;
    if (WaitForSingleObject(process.hProcess, 5000) != WAIT_OBJECT_0 || !GetExitCodeProcess(process.hProcess, &exit_code) || exit_code != 0) {
      BOOST_LOG(warning) << "Clipboard: the process that reads the clipboard failed: "sv << exit_code;
      return std::nullopt;
    }
    auto content = parse_reader_output(output);
    if (!content) {
      BOOST_LOG(warning) << "Clipboard: received invalid clipboard content"sv;
    }
    return content;
  }

  std::unique_ptr<backend_t> make_platform_backend(std::function<void()> on_change) {
    auto backend = std::make_unique<platf::clipboard_backend_t>(std::move(on_change));
    if (!*backend) {
      return nullptr;
    }
    return backend;
  }
}  // namespace clipboard
