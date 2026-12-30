/**
 * @file src/platform/windows/virtual_files.cpp
 * @brief Definitions for clipboard files whose content is only transferred when they are pasted.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

// platform includes
// clang-format off
// Windows.h needs to be included first
#include <Windows.h>
#include <ShlObj.h>
#include <shldisp.h>
// clang-format on

// lib includes
#include <boost/log/core.hpp>

// local includes
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "utf_utils.h"
#include "virtual_files.h"

using namespace std::literals;

namespace platf::virtual_files {
  namespace {
    constexpr UINT STOP_MESSAGE = WM_APP + 1;  ///< Wakes the message loop after the offer was withdrawn.
    constexpr UINT CHECK_INTERVAL_MS = 500;  ///< Interval of checks whether the offer is still in use.
    constexpr auto OPEN_ATTEMPTS = 20;  ///< Attempts to change a clipboard that another application is using.
    constexpr DWORD OPEN_RETRY_DELAY_MS = 25;  ///< Delay between those attempts.
    constexpr std::size_t BUFFERED_CHUNKS = 2;  ///< Chunks loaded ahead for each file that is being read.
    constexpr auto HELPER_START_TIMEOUT = 15s;  ///< Longest time that the helper process may take to offer the files.
    constexpr DWORD HELPER_EXIT_TIMEOUT_MS = 3000;  ///< Longest time that the helper process may take to exit.

    /**
     * @brief State of one file that is being read.
     */
    struct channel_t {
      explicit channel_t(const std::size_t index, const std::uint64_t size):
          index {index},
          size {size},
          changed {CreateEventW(nullptr, TRUE, FALSE, nullptr)} {
      }

      ~channel_t() {
        CloseHandle(changed);
      }

      channel_t(const channel_t &) = delete;
      channel_t &operator=(const channel_t &) = delete;

      const std::size_t index;  ///< Index in the file list.
      const std::uint64_t size;  ///< Size of the file.
      HANDLE changed;  ///< Signaled when data arrives or reading fails.
      std::uint64_t position = 0;  ///< Next byte that the application reads.
      std::uint64_t fetched = 0;  ///< Next byte to request.
      std::deque<std::string> chunks;  ///< Data between both positions.
      std::size_t consumed = 0;  ///< Bytes already read from the first chunk.
      std::optional<std::uint32_t> pending;  ///< Unanswered request.
      bool failed = false;  ///< Whether a request failed.
      bool canceled = false;  ///< Whether the paste was canceled.
    };

    /**
     * @brief State shared by an offer and the COM objects that applications use.
     */
    class source_t {
    public:
      source_t(std::vector<clipboard::entry_t> entries, std::function<void(std::uint32_t, std::size_t, std::uint64_t)> on_request):
          entries {std::move(entries)},
          on_request {std::move(on_request)} {
      }

      /**
       * @brief Prepare for reading a file.
       *
       * @param index Index of the file.
       * @return State of the file, or `nullptr` when the paste was canceled.
       */
      std::shared_ptr<channel_t> open(const std::size_t index) {
        std::scoped_lock lock {mutex};
        if (stopped || canceled) {
          return nullptr;
        }
        auto channel = std::make_shared<channel_t>(index, entries[index].size);
        std::erase_if(channels, [](const auto &other) {
          return other.expired();
        });
        channels.push_back(channel);
        return channel;
      }

      /**
       * @brief Stop loading a file that nobody reads anymore.
       *
       * @param channel State of the file.
       */
      void close(channel_t &channel) {
        std::scoped_lock lock {mutex};
        reset(channel, channel.position);
      }

      /**
       * @brief Check whether an application is reading a file.
       */
      bool in_use() {
        std::scoped_lock lock {mutex};
        return std::ranges::any_of(channels, [](const auto &channel) {
          return !channel.expired();
        });
      }

      /**
       * @brief Read from the current position, waiting for data when necessary.
       *
       * @param channel State of the file.
       * @param target Receives the data.
       * @param length Number of bytes wanted.
       * @param read Receives the number of bytes read, which is only smaller at the end of the file.
       * @return COM result.
       */
      HRESULT read(channel_t &channel, char *target, const std::size_t length, std::size_t &read) {
        read = 0;
        for (;;) {
          std::optional<request_t> request;
          auto done = false;
          {
            std::scoped_lock lock {mutex};
            if (stopped || channel.canceled) {
              return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            }
            while (read < length && !channel.chunks.empty()) {
              const auto &chunk = channel.chunks.front();
              const auto count = std::min(length - read, chunk.size() - channel.consumed);
              std::memcpy(target + read, chunk.data() + channel.consumed, count);
              read += count;
              channel.consumed += count;
              channel.position += count;
              if (channel.consumed == chunk.size()) {
                channel.chunks.pop_front();
                channel.consumed = 0;
              }
            }
            done = read == length || channel.position >= channel.size;
            if (!done && channel.failed) {
              return STG_E_READFAULT;
            }
            request = next_request(channel);
            if (!done) {
              ResetEvent(channel.changed);
            }
          }
          if (request) {
            on_request(request->id, request->index, request->offset);
          }
          if (done) {
            return S_OK;
          }

          // Keep answering other applications, because they all share this thread.
          DWORD signaled = 0;
          if (FAILED(CoWaitForMultipleHandles(COWAIT_DISPATCH_CALLS | COWAIT_DISPATCH_WINDOW_MESSAGES, INFINITE, 1, &channel.changed, &signaled))) {
            WaitForSingleObject(channel.changed, INFINITE);
          }
        }
      }

      /**
       * @brief Move the current position.
       *
       * @param channel State of the file.
       * @param position New position.
       */
      void seek(channel_t &channel, const std::uint64_t position) {
        std::scoped_lock lock {mutex};
        if (position != channel.position) {
          reset(channel, position);
        }
      }

      /**
       * @brief Get the current position.
       *
       * @param channel State of the file.
       * @return Offset of the next byte to read.
       */
      std::uint64_t position(const channel_t &channel) {
        std::scoped_lock lock {mutex};
        return channel.position;
      }

      /**
       * @brief Answer a request.
       *
       * @param id Identifier of the request.
       * @param data Next part of the file, or `std::nullopt` when it can't be read.
       */
      void supply(const std::uint32_t id, std::optional<std::string> data) {
        std::optional<request_t> request;
        {
          std::scoped_lock lock {mutex};
          const auto it = requests.find(id);
          if (it == requests.end()) {
            return;
          }
          const auto channel = it->second.lock();
          requests.erase(it);
          if (!channel) {
            return;
          }
          channel->pending.reset();
          if (!data || data->empty() || data->size() > channel->size - channel->fetched) {
            channel->failed = true;
          } else {
            channel->fetched += data->size();
            channel->chunks.push_back(std::move(*data));
            request = next_request(*channel);
          }
          SetEvent(channel->changed);
        }
        if (request) {
          on_request(request->id, request->index, request->offset);
        }
      }

      /**
       * @brief Accept reads again, because an application starts another paste.
       */
      void begin_paste() {
        std::scoped_lock lock {mutex};
        canceled = false;
      }

      /**
       * @brief Fail the paste in progress.
       */
      void cancel() {
        std::scoped_lock lock {mutex};
        canceled = true;
        cancel_channels();
      }

      /**
       * @brief Fail all reads from now on.
       */
      void stop() {
        std::scoped_lock lock {mutex};
        stopped = true;
        cancel_channels();
      }

      const std::vector<clipboard::entry_t> entries;  ///< Offered files.

    private:
      /**
       * @brief Part of a file wanted next.
       */
      struct request_t {
        std::uint32_t id;  ///< Identifier of the request.
        std::size_t index;  ///< Index of the file.
        std::uint64_t offset;  ///< Offset of the first byte.
      };

      std::optional<request_t> next_request(channel_t &channel) {
        if (stopped || channel.pending || channel.failed || channel.canceled || channel.chunks.size() >= BUFFERED_CHUNKS || channel.fetched >= channel.size) {
          return std::nullopt;
        }
        const auto id = ++last_request;
        for (const auto &weak : channels) {
          if (const auto shared = weak.lock(); shared.get() == &channel) {
            requests.emplace(id, weak);
          }
        }
        channel.pending = id;
        return request_t {id, channel.index, channel.fetched};
      }

      void reset(channel_t &channel, const std::uint64_t position) {
        if (channel.pending) {
          requests.erase(*channel.pending);
          channel.pending.reset();
        }
        channel.chunks.clear();
        channel.consumed = 0;
        channel.failed = false;
        channel.position = position;
        channel.fetched = position;
      }

      void cancel_channels() {
        requests.clear();
        for (const auto &weak : channels) {
          if (const auto channel = weak.lock()) {
            channel->pending.reset();
            channel->canceled = true;
            SetEvent(channel->changed);
          }
        }
      }

      const std::function<void(std::uint32_t, std::size_t, std::uint64_t)> on_request;  ///< Requests file content. Never called with the lock held.
      std::mutex mutex;  ///< Protects everything below.
      std::vector<std::weak_ptr<channel_t>> channels;  ///< Files that are being read.
      std::map<std::uint32_t, std::weak_ptr<channel_t>> requests;  ///< Unanswered requests.
      std::uint32_t last_request = 0;  ///< Identifier of the last request.
      bool canceled = false;  ///< Whether the current paste was canceled.
      bool stopped = false;  ///< Whether the offer was withdrawn.
    };

    /**
     * @brief Reference counting for COM objects.
     *
     * @tparam interfaces Implemented COM interfaces.
     */
    template<class... interfaces>
    class com_object_t: public interfaces... {
    public:
      virtual ~com_object_t() = default;

      /**
       * @brief Get an interface of this object.
       *
       * @param id Interface identifier.
       * @param object Receives the interface.
       * @return COM result.
       */
      HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **object) override {
        if (!object) {
          return E_POINTER;
        }
        *object = find(id);
        if (!*object) {
          return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
      }

      /**
       * @brief Add a reference.
       *
       * @return Number of references.
       */
      ULONG STDMETHODCALLTYPE AddRef() override {
        return ++references;
      }

      /**
       * @brief Drop a reference.
       *
       * @return Number of remaining references.
       */
      ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references;
        if (remaining == 0) {
          delete this;
        }
        return remaining;
      }

      /**
       * @brief Get the number of references.
       */
      ULONG count() const {
        return references;
      }

    protected:
      /**
       * @brief Find an implemented interface.
       *
       * @param id Interface identifier.
       * @return Interface, or `nullptr`.
       */
      virtual void *find(REFIID id) = 0;

    private:
      std::atomic<ULONG> references {1};
    };

    /**
     * @brief Stream that loads a file while it is being read.
     */
    class stream_t final: public com_object_t<IStream> {
    public:
      stream_t(std::shared_ptr<source_t> source, std::shared_ptr<channel_t> channel):
          source {std::move(source)},
          channel {std::move(channel)} {
      }

      ~stream_t() override {
        source->close(*channel);
      }

      HRESULT STDMETHODCALLTYPE Read(void *target, const ULONG length, ULONG *read) override {
        std::size_t count = 0;
        // A nested call may release this object while the read waits.
        AddRef();
        const auto status = source->read(*channel, static_cast<char *>(target), length, count);
        Release();
        if (read) {
          *read = static_cast<ULONG>(count);
        }
        return SUCCEEDED(status) && count < length ? S_FALSE : status;
      }

      HRESULT STDMETHODCALLTYPE Seek(const LARGE_INTEGER distance, const DWORD origin, ULARGE_INTEGER *position) override {
        const auto base = origin == STREAM_SEEK_CUR ? source->position(*channel) : origin == STREAM_SEEK_END ? channel->size :
                                                                                                               0;
        const auto target = static_cast<LONGLONG>(base) + distance.QuadPart;
        if (origin > STREAM_SEEK_END || target < 0) {
          return STG_E_INVALIDFUNCTION;
        }
        source->seek(*channel, static_cast<std::uint64_t>(target));
        if (position) {
          position->QuadPart = static_cast<ULONGLONG>(target);
        }
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE Stat(STATSTG *stat, DWORD) override {
        if (!stat) {
          return STG_E_INVALIDPOINTER;
        }
        *stat = {};
        stat->type = STGTY_STREAM;
        stat->cbSize.QuadPart = channel->size;
        stat->grfMode = STGM_READ;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE CopyTo(IStream *target, const ULARGE_INTEGER length, ULARGE_INTEGER *read, ULARGE_INTEGER *written) override {
        std::vector<char> buffer(256 * 1024);
        ULONGLONG total = 0;
        auto status = target ? S_OK : STG_E_INVALIDPOINTER;
        while (SUCCEEDED(status) && total < length.QuadPart) {
          ULONG count = 0;
          status = Read(buffer.data(), static_cast<ULONG>(std::min<ULONGLONG>(buffer.size(), length.QuadPart - total)), &count);
          if (FAILED(status) || count == 0) {
            break;
          }
          status = target->Write(buffer.data(), count, nullptr);
          total += SUCCEEDED(status) ? count : 0;
        }
        if (read) {
          read->QuadPart = total;
        }
        if (written) {
          written->QuadPart = total;
        }
        return SUCCEEDED(status) ? S_OK : status;
      }

      HRESULT STDMETHODCALLTYPE Write(const void *, ULONG, ULONG *) override {
        return STG_E_ACCESSDENIED;
      }

      HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override {
        return STG_E_ACCESSDENIED;
      }

      HRESULT STDMETHODCALLTYPE Commit(DWORD) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE Revert() override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
      }

      HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
      }

      HRESULT STDMETHODCALLTYPE Clone(IStream **) override {
        return E_NOTIMPL;
      }

    protected:
      void *find(REFIID id) override {
        return IsEqualIID(id, __uuidof(IUnknown)) || IsEqualIID(id, __uuidof(ISequentialStream)) || IsEqualIID(id, __uuidof(IStream)) ? static_cast<IStream *>(this) : nullptr;
      }

    private:
      const std::shared_ptr<source_t> source;
      const std::shared_ptr<channel_t> channel;
    };

    /**
     * @brief Describes the offered files to other applications.
     */
    class data_object_t final: public com_object_t<IDataObject, IDataObjectAsyncCapability> {
    public:
      explicit data_object_t(std::shared_ptr<source_t> source):
          source {std::move(source)} {
      }

      HRESULT STDMETHODCALLTYPE GetData(FORMATETC *format, STGMEDIUM *medium) override {
        if (!medium) {
          return E_POINTER;
        }
        *medium = {};
        if (const auto status = QueryGetData(format); status != S_OK) {
          return status;
        }
        if (format->cfFormat == contents_format) {
          // Some applications don't set the index when there is only one file.
          const auto index = format->lindex == -1 && source->entries.size() == 1 ? 0 : format->lindex;
          if (index < 0 || static_cast<std::size_t>(index) >= source->entries.size() || source->entries[index].directory) {
            return DV_E_LINDEX;
          }
          auto channel = source->open(static_cast<std::size_t>(index));
          if (!channel) {
            return HRESULT_FROM_WIN32(ERROR_CANCELLED);
          }
          medium->tymed = TYMED_ISTREAM;
          medium->pstm = new stream_t {source, std::move(channel)};
          return S_OK;
        }

        if (format->cfFormat == descriptor_format) {
          source->begin_paste();
          medium->hGlobal = describe_files();
        } else if (format->cfFormat == drop_effect_format) {
          constexpr DWORD effect = DROPEFFECT_COPY;
          medium->hGlobal = allocate(&effect, sizeof(effect));
        } else {
          constexpr char marker = 1;
          medium->hGlobal = allocate(&marker, sizeof(marker));
        }
        medium->tymed = TYMED_HGLOBAL;
        return medium->hGlobal ? S_OK : E_OUTOFMEMORY;
      }

      HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override {
        return DV_E_FORMATETC;
      }

      HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *format) override {
        if (!format) {
          return E_POINTER;
        }
        for (const auto &supported : formats) {
          if (supported.cfFormat == format->cfFormat) {
            return format->dwAspect != DVASPECT_CONTENT ? DV_E_DVASPECT : (format->tymed & supported.tymed) ? S_OK :
                                                                                                              DV_E_TYMED;
          }
        }
        return DV_E_FORMATETC;
      }

      HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *result) override {
        if (!result) {
          return E_POINTER;
        }
        result->ptd = nullptr;
        return E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE SetData(FORMATETC *, STGMEDIUM *, BOOL) override {
        return E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE EnumFormatEtc(const DWORD direction, IEnumFORMATETC **enumerator) override {
        return direction == DATADIR_GET ? SHCreateStdEnumFmtEtc(static_cast<UINT>(std::size(formats)), formats, enumerator) : E_NOTIMPL;
      }

      HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override {
        return OLE_E_ADVISENOTSUPPORTED;
      }

      HRESULT STDMETHODCALLTYPE SetAsyncMode(BOOL) override {
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE GetAsyncMode(BOOL *async) override {
        // This keeps Explorer responsive while it pastes the files.
        if (!async) {
          return E_POINTER;
        }
        *async = TRUE;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE StartOperation(IBindCtx *) override {
        in_operation = true;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE InOperation(BOOL *active) override {
        if (!active) {
          return E_POINTER;
        }
        *active = in_operation;
        return S_OK;
      }

      HRESULT STDMETHODCALLTYPE EndOperation(HRESULT, IBindCtx *, DWORD) override {
        in_operation = false;
        return S_OK;
      }

    protected:
      void *find(REFIID id) override {
        if (IsEqualIID(id, __uuidof(IUnknown)) || IsEqualIID(id, __uuidof(IDataObject))) {
          return static_cast<IDataObject *>(this);
        }
        return IsEqualIID(id, __uuidof(IDataObjectAsyncCapability)) ? static_cast<IDataObjectAsyncCapability *>(this) : nullptr;
      }

    private:
      static HGLOBAL allocate(const void *data, const std::size_t size) {
        const auto memory = GlobalAlloc(GMEM_MOVEABLE, size);
        if (auto *target = memory ? GlobalLock(memory) : nullptr) {
          std::memcpy(target, data, size);
          GlobalUnlock(memory);
        }
        return memory;
      }

      HGLOBAL describe_files() const {
        const auto &entries = source->entries;
        const auto memory = GlobalAlloc(GHND, offsetof(FILEGROUPDESCRIPTORW, fgd) + entries.size() * sizeof(FILEDESCRIPTORW));
        auto *group = memory ? static_cast<FILEGROUPDESCRIPTORW *>(GlobalLock(memory)) : nullptr;
        if (!group) {
          return memory;
        }
        group->cItems = static_cast<UINT>(entries.size());
        for (std::size_t i = 0; i < entries.size(); ++i) {
          auto &file = group->fgd[i];
          const auto &entry = entries[i];
          file.dwFlags = FD_ATTRIBUTES | FD_FILESIZE | FD_PROGRESSUI | FD_UNICODE;
          file.dwFileAttributes = entry.directory ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
          file.nFileSizeHigh = static_cast<DWORD>(entry.size >> 32);
          file.nFileSizeLow = static_cast<DWORD>(entry.size);
          auto name = utf_utils::from_utf8(entry.path);
          std::ranges::replace(name, L'/', L'\\');
          name.copy(file.cFileName, std::size(file.cFileName) - 1);
        }
        GlobalUnlock(memory);
        return memory;
      }

      static CLIPFORMAT get_format(const wchar_t *name) {
        return static_cast<CLIPFORMAT>(RegisterClipboardFormatW(name));
      }

      const std::shared_ptr<source_t> source;
      std::atomic_bool in_operation {false};
      const CLIPFORMAT descriptor_format = get_format(L"FileGroupDescriptorW");
      const CLIPFORMAT contents_format = get_format(L"FileContents");
      const CLIPFORMAT drop_effect_format = get_format(L"Preferred DropEffect");
      const CLIPFORMAT marker_format = get_format(L"MoonlightClipboardSync");  ///< Marks content written by either end.
      const CLIPFORMAT exclude_format = get_format(L"ExcludeClipboardContentFromMonitorProcessing");  ///< Keeps clipboard tools from starting a transfer.
      const FORMATETC formats[5] = {
        {descriptor_format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
        {contents_format, nullptr, DVASPECT_CONTENT, -1, TYMED_ISTREAM},
        {drop_effect_format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
        {marker_format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
        {exclude_format, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL},
      };
    };

    /**
     * @brief Offers files from a thread of this process.
     */
    class local_offer_t: public clipboard::file_offer_t {
    public:
      local_offer_t(const std::vector<clipboard::entry_t> &entries, clipboard::offer_callbacks_t callbacks):
          source {std::make_shared<source_t>(entries, std::move(callbacks.on_request))},
          on_finished {std::move(callbacks.on_finished)} {
        std::promise<bool> created;
        auto created_future = created.get_future();
        thread = std::thread {[this, created = std::move(created)]() mutable {
          run(created);
        }};
        active = created_future.get();
      }

      ~local_offer_t() override {
        stopping = true;
        source->stop();
        if (window) {
          PostMessageW(window, STOP_MESSAGE, 0, 0);
        }
        thread.join();
      }

      /**
       * @brief Check whether the files were put on the clipboard.
       */
      explicit operator bool() const {
        return active;
      }

      void supply(const std::uint32_t request, std::optional<std::string> data) override {
        source->supply(request, std::move(data));
      }

      void cancel() override {
        source->cancel();
      }

    private:
      void run(std::promise<bool> &created) {
        set_thread_name("clipboard::files");
        const auto initialized = OleInitialize(nullptr);
        window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
        auto *object = new data_object_t {source};
        auto status = SUCCEEDED(initialized) && window ? CLIPBRD_E_CANT_OPEN : E_FAIL;
        for (auto attempt = 0; attempt < OPEN_ATTEMPTS && status == CLIPBRD_E_CANT_OPEN; ++attempt) {
          if (attempt > 0) {
            Sleep(OPEN_RETRY_DELAY_MS);
          }
          status = OleSetClipboard(object);
        }
        if (FAILED(status)) {
          BOOST_LOG(error) << "Clipboard: couldn't offer files: "sv << util::hex(status).to_string_view();
        } else {
          SetTimer(window, 1, CHECK_INTERVAL_MS, nullptr);
        }
        created.set_value(SUCCEEDED(status));

        // The offer ends when other content replaces it on the clipboard and no application uses it anymore. Messages
        // can also be handled while a read waits, so this must not depend on seeing a particular message.
        MSG message;
        while (SUCCEEDED(status) && !stopping && (object->count() > 1 || source->in_use()) && GetMessageW(&message, nullptr, 0, 0) > 0) {
          DispatchMessageW(&message);
        }

        source->stop();
        if (SUCCEEDED(status) && OleIsCurrentClipboard(object) == S_OK) {
          OleSetClipboard(nullptr);
        }
        CoDisconnectObject(static_cast<IDataObject *>(object), 0);
        object->Release();
        if (window) {
          DestroyWindow(window);
        }
        if (SUCCEEDED(initialized)) {
          OleUninitialize();
        }
        if (SUCCEEDED(status) && on_finished) {
          on_finished();
        }
      }

      const std::shared_ptr<source_t> source;
      const std::function<void()> on_finished;
      std::atomic<HWND> window {nullptr};
      std::atomic_bool stopping {false};
      bool active = false;
      std::thread thread;
    };

    /**
     * @brief Kinds of messages exchanged with the helper process.
     */
    enum class message_e : std::uint32_t {
      entries,  ///< To the helper: file list as JSON
      data,  ///< To the helper: answer to a request
      failure,  ///< To the helper: a request can't be answered
      cancel,  ///< To the helper: fail the paste in progress
      ready,  ///< From the helper: the files are on the clipboard
      request  ///< From the helper: part of a file is wanted
    };

    /**
     * @brief Header of a message exchanged with the helper process.
     */
    struct message_t {
      message_e type;  ///< Kind of message.
      std::uint32_t request = 0;  ///< Identifier of the request.
      std::uint64_t value = 0;  ///< Size of the data that follows, or the index of the requested file.
      std::uint64_t offset = 0;  ///< Offset of the requested data.
    };

    bool write_all(const HANDLE pipe, const void *data, const std::size_t size) {
      const auto *bytes = static_cast<const char *>(data);
      for (std::size_t offset = 0; offset < size;) {
        DWORD written = 0;
        if (!WriteFile(pipe, bytes + offset, static_cast<DWORD>(std::min<std::size_t>(size - offset, 1024 * 1024)), &written, nullptr) || written == 0) {
          return false;
        }
        offset += written;
      }
      return true;
    }

    bool read_all(const HANDLE pipe, void *data, const std::size_t size) {
      auto *bytes = static_cast<char *>(data);
      for (std::size_t offset = 0; offset < size;) {
        DWORD read = 0;
        if (!ReadFile(pipe, bytes + offset, static_cast<DWORD>(std::min<std::size_t>(size - offset, 1024 * 1024)), &read, nullptr) || read == 0) {
          return false;
        }
        offset += read;
      }
      return true;
    }

    /**
     * @brief Offers files through a helper process.
     * @details Nothing that the helper sends is trusted.
     */
    class remote_offer_t: public clipboard::file_offer_t {
    public:
      remote_offer_t(const HANDLE process, const HANDLE input, const HANDLE output, const std::vector<clipboard::entry_t> &entries, clipboard::offer_callbacks_t callbacks):
          process {process},
          input {input},
          output {output},
          callbacks {std::move(callbacks)} {
        clipboard::state_t state;
        state.kind = clipboard::kind_e::files;
        state.entries = entries;
        send(message_e::entries, 0, clipboard::to_json(state));
        auto ready_future = ready.get_future();
        reader = std::thread {&remote_offer_t::receive, this};
        writer = std::thread {&remote_offer_t::transmit, this};
        active = ready_future.wait_for(HELPER_START_TIMEOUT) == std::future_status::ready && ready_future.get();
        if (!active) {
          BOOST_LOG(error) << "Clipboard: the process that offers files couldn't do so"sv;
        }
      }

      ~remote_offer_t() override {
        {
          std::scoped_lock lock {mutex};
          stopping = true;
        }
        wake.notify_all();
        // The helper removes the files from the clipboard and exits when its input ends. The writer closes it, unless it is
        // blocked by a helper that doesn't respond.
        if (WaitForSingleObject(process, active ? HELPER_EXIT_TIMEOUT_MS : 0) != WAIT_OBJECT_0) {
          TerminateProcess(process, 1);
        }
        writer.join();
        reader.join();
        CloseHandle(output);
        CloseHandle(process);
      }

      /**
       * @brief Check whether the files were put on the clipboard.
       */
      explicit operator bool() const {
        return active;
      }

      void supply(const std::uint32_t request, std::optional<std::string> data) override {
        if (data) {
          send(message_e::data, request, std::move(*data));
        } else {
          send(message_e::failure, request, {});
        }
      }

      void cancel() override {
        send(message_e::cancel, 0, {});
      }

    private:
      void send(const message_e type, const std::uint32_t request, std::string data) {
        {
          std::scoped_lock lock {mutex};
          queue.emplace_back(message_t {type, request, data.size()}, std::move(data));
        }
        wake.notify_all();
      }

      void transmit() {
        std::unique_lock lock {mutex};
        for (;;) {
          wake.wait(lock, [this]() {
            return stopping || !queue.empty();
          });
          if (stopping) {
            break;
          }
          const auto [header, data] = std::move(queue.front());
          queue.pop_front();
          lock.unlock();
          const auto written = write_all(input, &header, sizeof(header)) && write_all(input, data.data(), data.size());
          lock.lock();
          if (!written) {
            break;
          }
        }
        CloseHandle(input);
      }

      void receive() {
        auto is_ready = false;
        message_t message;
        while (read_all(output, &message, sizeof(message))) {
          if (message.type == message_e::ready && !is_ready) {
            is_ready = true;
            ready.set_value(true);
          } else if (message.type == message_e::request && is_ready) {
            callbacks.on_request(message.request, static_cast<std::size_t>(message.value), message.offset);
          } else {
            break;
          }
        }
        if (!is_ready) {
          ready.set_value(false);
        } else {
          callbacks.on_finished();
        }
      }

      const HANDLE process;
      const HANDLE input;  ///< Closed by the writer.
      const HANDLE output;
      const clipboard::offer_callbacks_t callbacks;
      std::promise<bool> ready;
      bool active = false;
      std::mutex mutex;
      std::condition_variable wake;
      std::deque<std::pair<message_t, std::string>> queue;
      bool stopping = false;
      std::thread reader;
      std::thread writer;
    };
  }  // namespace

  std::unique_ptr<clipboard::file_offer_t> offer(const std::vector<clipboard::entry_t> &entries, clipboard::offer_callbacks_t callbacks) {
    auto result = std::make_unique<local_offer_t>(entries, std::move(callbacks));
    if (!*result) {
      return nullptr;
    }
    return result;
  }

  void *start_user_process(void *token, const std::filesystem::path &executable, std::wstring desktop, const std::string_view argument, void *input, void *output) {
    // Inherit nothing but the pipes, because the user must not get access to any other handle of the service.
    std::array<HANDLE, 2> handles {output, input};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<std::byte> buffer(size);
    STARTUPINFOEXW startup {};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input;
    startup.StartupInfo.hStdOutput = output;
    startup.StartupInfo.lpDesktop = desktop.data();
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
      return nullptr;
    }
    auto delete_attributes = util::fail_guard([&startup]() {
      DeleteProcThreadAttributeList(startup.lpAttributeList);
    });
    if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), (input ? 2 : 1) * sizeof(HANDLE), nullptr, nullptr)) {
      return nullptr;
    }

    auto command = L"\"" + executable.wstring() + L"\" " + utf_utils::from_utf8(std::string {argument});
    PROCESS_INFORMATION process {};
    if (!CreateProcessAsUserW(token, executable.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, &startup.StartupInfo, &process)) {
      const auto start_error = GetLastError();
      BOOST_LOG(error) << "Clipboard: couldn't start a process as the current user: "sv << start_error;
      return nullptr;
    }
    CloseHandle(process.hThread);
    return process.hProcess;
  }

  std::unique_ptr<clipboard::file_offer_t> offer_in_user_process(void *token, const std::filesystem::path &executable, std::wstring desktop, const std::vector<clipboard::entry_t> &entries, clipboard::offer_callbacks_t callbacks) {
    HANDLE helper_input = nullptr;
    HANDLE input = nullptr;
    HANDLE output = nullptr;
    HANDLE helper_output = nullptr;
    SECURITY_ATTRIBUTES attributes {sizeof(attributes), nullptr, TRUE};
    auto close_pipes = util::fail_guard([&]() {
      for (const auto handle : {helper_input, input, output, helper_output}) {
        if (handle) {
          CloseHandle(handle);
        }
      }
    });
    if (!CreatePipe(&helper_input, &input, &attributes, 1024 * 1024) || !CreatePipe(&output, &helper_output, &attributes, 0)) {
      BOOST_LOG(error) << "Clipboard: couldn't create a pipe: "sv << GetLastError();
      return nullptr;
    }
    SetHandleInformation(input, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(output, HANDLE_FLAG_INHERIT, 0);
    const auto process = start_user_process(token, executable, std::move(desktop), HELPER_ARGUMENT, helper_input, helper_output);
    if (!process) {
      return nullptr;
    }
    // The pipes must break when the helper exits.
    CloseHandle(std::exchange(helper_input, nullptr));
    CloseHandle(std::exchange(helper_output, nullptr));
    auto result = std::make_unique<remote_offer_t>(process, std::exchange(input, nullptr), std::exchange(output, nullptr), entries, std::move(callbacks));
    if (!*result) {
      return nullptr;
    }
    return result;
  }

  int run_helper() {
    // The output is read by the service, so nothing else may be written to it.
    boost::log::core::get()->set_logging_enabled(false);
    const auto input = GetStdHandle(STD_INPUT_HANDLE);
    const auto output = GetStdHandle(STD_OUTPUT_HANDLE);

    message_t message;
    std::string data;
    const auto receive = [&]() {
      if (!read_all(input, &message, sizeof(message)) || message.value > clipboard::MAX_REQUEST_SIZE) {
        return false;
      }
      data.resize(static_cast<std::size_t>(message.value));
      return read_all(input, data.data(), data.size());
    };
    if (!receive() || message.type != message_e::entries) {
      return 1;
    }
    const auto entries = clipboard::parse_offer(data);
    if (!entries) {
      return 1;
    }

    // Requests can arrive before the service knows that the files are on the clipboard.
    std::mutex output_mutex;
    std::vector<message_t> early_requests;
    auto announced = false;
    const auto offered = offer(*entries, {[&](const std::uint32_t request, const std::size_t index, const std::uint64_t offset) {
                                            const message_t header {message_e::request, request, index, offset};
                                            std::scoped_lock lock {output_mutex};
                                            if (announced) {
                                              write_all(output, &header, sizeof(header));
                                            } else {
                                              early_requests.push_back(header);
                                            }
                                          },
                                          []() {
                                            // The main thread waits for input, which the service has no reason to send anymore.
                                            ExitProcess(0);
                                          }});
    if (!offered) {
      return 1;
    }
    {
      std::scoped_lock lock {output_mutex};
      const message_t header {message_e::ready};
      write_all(output, &header, sizeof(header));
      write_all(output, early_requests.data(), early_requests.size() * sizeof(message_t));
      announced = true;
    }

    while (receive()) {
      if (message.type == message_e::data) {
        offered->supply(message.request, std::move(data));
        data = {};
      } else if (message.type == message_e::failure) {
        offered->supply(message.request, std::nullopt);
      } else if (message.type == message_e::cancel) {
        offered->cancel();
      }
    }
    return 0;
  }
}  // namespace platf::virtual_files
