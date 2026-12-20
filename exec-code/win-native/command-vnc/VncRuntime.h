#pragma once

#include "../exec-unit-utils/CommunicationNamedPipesCommand.h"

#include <Windows.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

struct VncRuntimeConfiguration final
{
    std::uint8_t maxFps;
    bool inputEnabled;
    bool clipboardEnabled;
    std::uint16_t port;
    char bindAddress[256];
    std::uint16_t bindAddressLength;
};

// RelayQueue owns copies made from the pipe listener's borrowed update vector.
// Its slots stay alive until the main invocation thread consumes them or the
// callback-owning pipe has been joined and queue destruction drains them.
class VncRelayQueue final
{
public:
    struct Record final
    {
        std::uint8_t type;
        std::uint8_t* data;
        std::uint32_t length;
    };

    VncRelayQueue() noexcept;
    ~VncRelayQueue() noexcept;

    bool usable() const noexcept;
    bool enqueue(const std::vector<std::uint8_t>& bytes) noexcept;
    // A zero timeout makes this a non-blocking take used while a frame is sent.
    bool wait(Record& record, DWORD timeoutMilliseconds) noexcept;
    void release(Record& record) noexcept;
    void requestStop() noexcept;
    void requestGracefulStop() noexcept;
    void requestFailure() noexcept;
    bool stopRequested() const noexcept;
    bool gracefulStopRequested() const noexcept;
    bool failed() const noexcept;

private:
    // The agent delivers viewer input in beacon-sized bursts, one record per
    // pointer event. A burst that arrives while a frame is being relayed must
    // wait for the RFB thread instead of failing the command.
    static constexpr std::size_t SlotCount = 4096u;
    static constexpr std::size_t MaximumQueuedBytes = 16u * 1024u * 1024u;
    Record slots_[SlotCount];
    std::size_t head_;
    std::size_t tail_;
    std::size_t count_;
    std::size_t queuedBytes_;
    SRWLOCK lock_;
    HANDLE changed_;
    std::atomic<bool> stop_;
    std::atomic<bool> gracefulStop_;
    std::atomic<bool> failed_;

    VncRelayQueue(const VncRelayQueue&) = delete;
    VncRelayQueue& operator=(const VncRelayQueue&) = delete;
};

bool DecodeVncRuntimeConfiguration(
    const std::vector<std::uint8_t>& bytes,
    VncRuntimeConfiguration& configuration) noexcept;

bool SendVncNotice(
    ExecUnitUtils::CommunicationNamedPipesCommand& pipe,
    const char* text) noexcept;

// True when this process can reach an interactive user desktop: it is not in
// Windows session 0 and runs on the interactive window station. On false the
// reason is copied so the command can fail with an actionable message.
bool VncInteractiveDesktopAvailable(char* reason, std::size_t reasonCapacity) noexcept;

// Runs one attached VNC viewer. A clean DETACH returns true. A Tuoni stop,
// malformed RFB stream, capture/input failure, overflow, or transport failure
// returns false. All desktop and parser state is owned by the calling thread.
// `diagnostic` receives a human-readable failure reason when false is returned.
bool RunVncRuntime(
    ExecUnitUtils::CommunicationNamedPipesCommand& pipe,
    VncRelayQueue& queue,
    const VncRuntimeConfiguration& configuration,
    char* diagnostic,
    std::size_t diagnosticCapacity) noexcept;
