#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

// A synchronous, bounded X11 core-protocol client. It has no external X11
// library dependency and owns exactly one current-user DISPLAY connection.
// The inherited DISPLAY is tried first; when the beacon has no usable one, the
// same user's graphical session (its processes' displays, then local X sockets)
// is searched with this user's authority files.
class X11Wire final {
public:
    enum class EventResult { None, Event, Failed };
    typedef bool (*CancellationCheck)(const void*);

    X11Wire();
    ~X11Wire();

    bool connectCurrent(std::string& error);
    void setCancellation(const void* state, CancellationCheck check) noexcept;
    void close() noexcept;
    bool active() const noexcept;
    bool cancellationObserved() const noexcept { return cancellationObserved_; }

    std::uint32_t root() const noexcept { return root_; }
    std::uint32_t rootVisual() const noexcept { return rootVisual_; }
    std::uint8_t rootDepth() const noexcept { return rootDepth_; }
    std::uint8_t bitsPerPixel() const noexcept { return bitsPerPixel_; }
    std::uint8_t scanlinePad() const noexcept { return scanlinePad_; }
    std::uint8_t imageByteOrder() const noexcept { return imageByteOrder_; }
    std::uint32_t redMask() const noexcept { return redMask_; }
    std::uint32_t greenMask() const noexcept { return greenMask_; }
    std::uint32_t blueMask() const noexcept { return blueMask_; }

    bool getGeometry(std::uint16_t& width, std::uint16_t& height);
    bool getImage(std::uint16_t width, std::uint16_t height,
        std::vector<std::uint8_t>& reply);
    bool getKeyboardMapping(std::uint8_t& minimumKeycode,
        std::uint8_t& symbolsPerKeycode, std::vector<std::uint32_t>& symbols);
    std::uint8_t maximumKeycode() const noexcept { return maximumKeycode_; }
    // Rebinds keycodes for the remaining session (XChangeKeyboardMapping) and
    // returns once the server has applied it.
    bool changeKeyboardMapping(std::uint8_t firstKeycode, std::uint8_t count,
        std::uint8_t keysymsPerKeycode, const std::uint32_t* symbols);
    bool enableTestExtension();
    bool fakeInput(std::uint8_t type, std::uint8_t detail,
        std::uint32_t root, std::int16_t x, std::int16_t y);
    bool queryPointer(std::uint32_t root, std::int16_t& x, std::int16_t& y);

    bool createSelectionWindow(std::uint32_t& window);
    bool internAtom(const char* name, std::uint32_t& atom);
    bool setSelectionOwner(std::uint32_t owner, std::uint32_t selection);
    bool changeProperty(std::uint32_t window, std::uint32_t property,
        std::uint32_t type, std::uint8_t format, const void* data,
        std::size_t dataBytes);
    bool sendSelectionNotify(std::uint32_t requestor, std::uint32_t selection,
        std::uint32_t target, std::uint32_t property, std::uint32_t time);
    EventResult pollEvent(std::vector<std::uint8_t>& event);

private:
    bool handshake(std::uint8_t selectedScreen, const std::string& authority);
    bool parseSetup(const std::vector<std::uint8_t>& setup,
        std::uint8_t selectedScreen);
    bool checkedVoid(std::vector<std::uint8_t>& request);
    bool replyRequest(std::vector<std::uint8_t>& request,
        std::size_t maximumReply, std::vector<std::uint8_t>& reply);
    bool sendRequest(std::vector<std::uint8_t>& request,
        std::uint16_t& sequence);
    bool receiveMessage(std::size_t maximumBytes,
        std::vector<std::uint8_t>& message);
    bool queueEvent(std::vector<std::uint8_t>& event);
    bool cancelled() const noexcept;
    bool readExact(void* destination, std::size_t length);
    bool writeAll(const void* source, std::size_t length);

    int descriptor_;
    const void* cancellationState_;
    CancellationCheck cancellationCheck_;
    bool cancellationObserved_;
    std::uint32_t sequence_;
    std::uint32_t maximumRequestBytes_;
    bool localDisplay_;
    std::string displayNumber_;
    std::string displayHost_;
    int peerFamily_;
    std::vector<std::uint8_t> peerAddress_;
    std::deque<std::vector<std::uint8_t>> events_;
    std::uint32_t resourceBase_;
    std::uint32_t resourceMask_;
    std::uint32_t root_;
    std::uint32_t rootVisual_;
    std::uint8_t rootDepth_;
    std::uint8_t bitsPerPixel_;
    std::uint8_t scanlinePad_;
    std::uint8_t imageByteOrder_;
    std::uint32_t redMask_;
    std::uint32_t greenMask_;
    std::uint32_t blueMask_;
    std::uint8_t minimumKeycode_;
    std::uint8_t maximumKeycode_;
    std::uint8_t testOpcode_;

    X11Wire(const X11Wire&) = delete;
    X11Wire& operator=(const X11Wire&) = delete;
};
