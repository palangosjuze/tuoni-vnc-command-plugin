#include "DesktopRuntime.h"
#include "X11Wire.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <sstream>
#include <utility>

namespace {
const std::size_t kMaximumRelayPayload = 262144u;
const std::size_t kMaximumQueuedBytes = 16u * 1024u * 1024u;
// Pointer and key events queue behind a slow frame; keep the same headroom as
// the Windows exec-unit so a burst of viewer input cannot fail the command.
const std::size_t kMaximumQueuedRecords = 4096u;
const std::size_t kMaximumInputBytes = 1024u * 1024u;
const std::size_t kMaximumCutTextBytes = 262144u;
const std::uint32_t kMaximumDimension = 32767u;
const std::size_t kMaximumPixels = 33554432u;
const unsigned int kTileSize = 64u;
// How long a temporary keycode binding outlives its keystroke (see
// Desktop::settleScratch): long enough for a client to read MappingNotify and
// the key event that depends on it, short enough not to shadow a borrowed key.
const std::chrono::milliseconds kScratchHoldMilliseconds(250u);

std::uint16_t little16(const std::uint8_t* bytes) {
    return static_cast<std::uint16_t>(bytes[0])
        | (static_cast<std::uint16_t>(bytes[1]) << 8);
}

std::uint32_t little32(const std::uint8_t* bytes) {
    return static_cast<std::uint32_t>(bytes[0])
        | (static_cast<std::uint32_t>(bytes[1]) << 8)
        | (static_cast<std::uint32_t>(bytes[2]) << 16)
        | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint16_t big16(const std::uint8_t* bytes) {
    return (static_cast<std::uint16_t>(bytes[0]) << 8)
        | static_cast<std::uint16_t>(bytes[1]);
}

std::uint32_t big32(const std::uint8_t* bytes) {
    return (static_cast<std::uint32_t>(bytes[0]) << 24)
        | (static_cast<std::uint32_t>(bytes[1]) << 16)
        | (static_cast<std::uint32_t>(bytes[2]) << 8)
        | static_cast<std::uint32_t>(bytes[3]);
}

bool strictUtf8(const std::uint8_t* bytes, std::size_t length) {
    std::size_t cursor = 0;
    while (cursor < length) {
        const std::uint8_t first = bytes[cursor++];
        if (first <= 0x7f) continue;
        if (first >= 0xc2 && first <= 0xdf) {
            if (cursor >= length || bytes[cursor] < 0x80 || bytes[cursor] > 0xbf)
                return false;
            ++cursor;
            continue;
        }
        if (first >= 0xe0 && first <= 0xef) {
            if (cursor + 1 >= length) return false;
            const std::uint8_t second = bytes[cursor];
            const std::uint8_t third = bytes[cursor + 1];
            if (third < 0x80 || third > 0xbf) return false;
            if ((first == 0xe0 && (second < 0xa0 || second > 0xbf))
                || (first == 0xed && (second < 0x80 || second > 0x9f))
                || ((first != 0xe0 && first != 0xed)
                    && (second < 0x80 || second > 0xbf))) return false;
            cursor += 2;
            continue;
        }
        if (first >= 0xf0 && first <= 0xf4) {
            if (cursor + 2 >= length) return false;
            const std::uint8_t second = bytes[cursor];
            const std::uint8_t third = bytes[cursor + 1];
            const std::uint8_t fourth = bytes[cursor + 2];
            if (third < 0x80 || third > 0xbf || fourth < 0x80 || fourth > 0xbf)
                return false;
            if ((first == 0xf0 && (second < 0x90 || second > 0xbf))
                || (first == 0xf4 && (second < 0x80 || second > 0x8f))
                || ((first != 0xf0 && first != 0xf4)
                    && (second < 0x80 || second > 0xbf))) return false;
            cursor += 3;
            continue;
        }
        return false;
    }
    return true;
}


struct Frame {
    unsigned int width;
    unsigned int height;
    std::vector<std::uint32_t> pixels;
};

unsigned int trailingZeroes(unsigned long mask) {
    unsigned int result = 0;
    while (mask != 0 && (mask & 1u) == 0) {
        ++result;
        mask >>= 1;
    }
    return result;
}

std::uint8_t component(unsigned long pixel, unsigned long mask) {
    if (mask == 0) return 0;
    const unsigned int shift = trailingZeroes(mask);
    const unsigned long maximum = mask >> shift;
    const unsigned long value = (pixel & mask) >> shift;
    return static_cast<std::uint8_t>((value * 255u + maximum / 2u) / maximum);
}

// Characters a viewer may type through a temporary keycode: Latin-1 text and
// the Unicode-style keysyms the bundled viewer derives from the typed character.
bool characterKeysym(std::uint32_t keysym) {
    if (keysym >= 0x20u && keysym <= 0xffu) return keysym < 0x80u || keysym >= 0xa0u;
    const std::uint32_t codePoint = keysym & 0x00ffffffu;
    return (keysym & 0xff000000u) == 0x01000000u && codePoint >= 0x100u
        && codePoint <= 0x10ffffu
        && !(codePoint >= 0xd800u && codePoint <= 0xdfffu);
}

class Desktop {
public:
    Desktop();
    ~Desktop();
    bool initialize(bool input, bool clipboard, std::string& error);
    bool geometry(unsigned int& width, unsigned int& height, std::string& error);
    unsigned int width() const { return width_; }
    unsigned int height() const { return height_; }
    bool capture(Frame& frame, std::string& error);
    bool pointer(std::uint8_t buttons, unsigned int x, unsigned int y);
    // True unless the X connection failed. A keysym this keyboard cannot
    // produce is typed through a temporary binding or ignored.
    bool key(bool pressed, std::uint32_t keysym);
    // Gives a temporary keycode binding back once clients have seen the keystroke.
    void settleScratch();
    bool setClipboard(const std::uint8_t* bytes, std::size_t length);
    bool pumpClipboard();
    bool releaseInputs(std::string& error);
    bool cancellationObserved() const { return wire_.cancellationObserved(); }
    void setCancellation(const void* state, X11Wire::CancellationCheck check) {
        wire_.setCancellation(state, check);
    }

private:
    static bool releaseTimedOut(const void* state) {
        const Desktop* desktop = static_cast<const Desktop*>(state);
        return desktop == NULL
            || std::chrono::steady_clock::now() >= desktop->releaseDeadline_;
    }
    bool releaseTracked(X11Wire& releaseWire);
    std::uint8_t keycodeFor(std::uint32_t keysym, std::uint8_t* column = NULL) const;
    std::uint32_t bindableKeysym(std::uint32_t keysym) const;
    bool chooseScratchKeycode();
    bool typeUnmapped(bool pressed, std::uint32_t keysym);
    bool restoreScratchKeycode();

    X11Wire wire_;
    std::chrono::steady_clock::time_point releaseDeadline_;
    std::uint32_t root_;
    std::uint32_t window_;
    unsigned int width_;
    unsigned int height_;
    std::uint8_t bitsPerPixel_;
    std::uint8_t scanlinePad_;
    std::uint8_t imageByteOrder_;
    std::uint32_t redMask_;
    std::uint32_t greenMask_;
    std::uint32_t blueMask_;
    std::uint8_t lastButtons_;
    bool keyDown_[256];
    // 0 until chosen, 0xff when the keymap offers no keycode to borrow.
    std::uint8_t scratchKeycode_;
    bool scratchDown_;
    bool scratchBound_;
    std::uint32_t scratchSymbol_;
    std::chrono::steady_clock::time_point scratchIdleSince_;
    std::vector<std::uint32_t> scratchSymbols_;
    bool input_;
    bool clipboard_;
    bool releaseStarted_;
    std::vector<std::uint8_t> clipboardBytes_;
    std::uint32_t clipboardAtom_;
    std::uint32_t primaryAtom_;
    std::uint32_t targetsAtom_;
    std::uint32_t atomAtom_;
    std::uint32_t utf8Atom_;
    std::uint32_t textAtom_;
    std::uint32_t stringAtom_;
    std::uint8_t minimumKeycode_;
    std::uint8_t keySymbolsPerCode_;
    std::uint8_t shiftKeycode_;
    std::uint8_t modeKeycode_;
    bool autoShift_[256];
    bool autoMode_[256];
    std::vector<std::uint32_t> keySymbols_;
};

Desktop::Desktop()
    : root_(0), window_(0), width_(0), height_(0), bitsPerPixel_(0),
      scanlinePad_(0), imageByteOrder_(0), redMask_(0), greenMask_(0),
      blueMask_(0), lastButtons_(0), scratchKeycode_(0), scratchDown_(false),
      scratchBound_(false), scratchSymbol_(0),
      input_(false), clipboard_(false), releaseStarted_(false),
      clipboardAtom_(0), primaryAtom_(1), targetsAtom_(0), atomAtom_(4),
      utf8Atom_(0), textAtom_(0), stringAtom_(31), minimumKeycode_(0),
      keySymbolsPerCode_(0), shiftKeycode_(0), modeKeycode_(0) {
    std::fill(keyDown_, keyDown_ + 256, false);
    std::fill(autoShift_, autoShift_ + 256, false);
    std::fill(autoMode_, autoMode_ + 256, false);
}

Desktop::~Desktop() {
    std::string ignored;
    try { (void)releaseInputs(ignored); } catch (...) { }
    wire_.close();
}

bool Desktop::initialize(bool input, bool clipboard, std::string& error) {
    input_ = input;
    clipboard_ = clipboard;
    if (!wire_.connectCurrent(error)) return false;
    root_ = wire_.root();
    bitsPerPixel_ = wire_.bitsPerPixel();
    scanlinePad_ = wire_.scanlinePad();
    imageByteOrder_ = wire_.imageByteOrder();
    redMask_ = wire_.redMask();
    greenMask_ = wire_.greenMask();
    blueMask_ = wire_.blueMask();
    if (input_ && (!wire_.enableTestExtension()
            || !wire_.getKeyboardMapping(minimumKeycode_,
                keySymbolsPerCode_, keySymbols_))) {
        error = "Interactive XTEST input is unavailable";
        return false;
    }
    for (std::size_t index = 0; input_ && index < keySymbols_.size(); ++index) {
        const std::uint8_t code = static_cast<std::uint8_t>(minimumKeycode_
            + index / keySymbolsPerCode_);
        if (shiftKeycode_ == 0u && (keySymbols_[index] == 0xffe1u
                || keySymbols_[index] == 0xffe2u)) shiftKeycode_ = code;
        if (modeKeycode_ == 0u && (keySymbols_[index] == 0xff7eu
                || keySymbols_[index] == 0xfe03u)) modeKeycode_ = code;
    }
    if (clipboard_ && (!wire_.createSelectionWindow(window_)
            || !wire_.internAtom("CLIPBOARD", clipboardAtom_)
            || !wire_.internAtom("TARGETS", targetsAtom_)
            || !wire_.internAtom("UTF8_STRING", utf8Atom_)
            || !wire_.internAtom("TEXT", textAtom_))) {
        error = "Interactive clipboard support is unavailable";
        return false;
    }
    return geometry(width_, height_, error);
}

bool Desktop::geometry(unsigned int& width, unsigned int& height,
    std::string& error) {
    // A normal RandR/Xinerama multi-monitor desktop is one X screen: its root
    // window spans every configured output. Capture and XTEST pointer input both
    // use this root so scaling/transforms cannot introduce a second coordinate space.
    std::uint16_t nativeWidth = 0;
    std::uint16_t nativeHeight = 0;
    if (!wire_.getGeometry(nativeWidth, nativeHeight)) {
        error = "The interactive desktop geometry is unavailable";
        return false;
    }
    width = nativeWidth;
    height = nativeHeight;
    return true;
}

bool Desktop::capture(Frame& frame, std::string& error) {
    unsigned int width = 0;
    unsigned int height = 0;
    if (!geometry(width, height, error)) return false;
    std::vector<std::uint8_t> reply;
    if (!wire_.getImage(static_cast<std::uint16_t>(width),
            static_cast<std::uint16_t>(height), reply)) {
        error = "The interactive desktop could not be captured";
        return false;
    }
    const std::size_t bytesPerPixel = bitsPerPixel_ / 8u;
    const std::size_t rowBytes = ((static_cast<std::size_t>(width)
        * bitsPerPixel_ + scanlinePad_ - 1u) / scanlinePad_)
        * (scanlinePad_ / 8u);
    if (reply.size() < 32u || rowBytes > (reply.size() - 32u) / height) {
        error = "The interactive desktop image extent is invalid";
        return false;
    }
    frame.width = width;
    frame.height = height;
    frame.pixels.resize(static_cast<std::size_t>(width) * height);
    const std::uint8_t* data = reply.data() + 32u;
    for (unsigned int y = 0; y < height; ++y) {
        const std::uint8_t* row = data + rowBytes * y;
        for (unsigned int x = 0; x < width; ++x) {
            const std::uint8_t* source = row + bytesPerPixel * x;
            std::uint32_t pixel = 0;
            if (imageByteOrder_ == 0) {
                for (std::size_t byte = 0; byte < bytesPerPixel; ++byte)
                    pixel |= static_cast<std::uint32_t>(source[byte])
                        << (byte * 8u);
            } else {
                for (std::size_t byte = 0; byte < bytesPerPixel; ++byte)
                    pixel = (pixel << 8u) | source[byte];
            }
            frame.pixels[static_cast<std::size_t>(y) * width + x]
                = (static_cast<std::uint32_t>(component(pixel, redMask_)) << 16u)
                | (static_cast<std::uint32_t>(component(pixel, greenMask_)) << 8u)
                | component(pixel, blueMask_);
        }
    }
    width_ = width;
    height_ = height;
    return true;
}

bool Desktop::pointer(std::uint8_t buttons, unsigned int x, unsigned int y) {
    // Without a known extent there is nothing to inject; that is not a failure.
    if (!input_ || width_ == 0u || height_ == 0u) return true;
    x = std::min(x, width_ - 1u);
    y = std::min(y, height_ - 1u);
    if (!wire_.fakeInput(6u, 0u, root_, static_cast<std::int16_t>(x),
            static_cast<std::int16_t>(y))) return false;
    const std::uint8_t changed = static_cast<std::uint8_t>(lastButtons_ ^ buttons);
    for (unsigned int bit = 0; bit < 8u; ++bit) {
        const std::uint8_t mask = static_cast<std::uint8_t>(1u << bit);
        if ((changed & mask) == 0u) continue;
        if ((buttons & mask) != 0u)
            lastButtons_ = static_cast<std::uint8_t>(lastButtons_ | mask);
        if (!wire_.fakeInput((buttons & mask) != 0u ? 4u : 5u,
                static_cast<std::uint8_t>(bit + 1u), 0u, 0, 0)) return false;
        if ((buttons & mask) == 0u)
            lastButtons_ = static_cast<std::uint8_t>(lastButtons_ & ~mask);
    }
    return true;
}

std::uint8_t Desktop::keycodeFor(std::uint32_t keysym, std::uint8_t* column) const {
    // Prefer the binding that needs the fewest modifiers: the unshifted level
    // of any key before a shifted one, whichever keycap carries the symbol.
    for (std::size_t wanted = 0u; wanted < 4u; ++wanted) {
        for (std::size_t index = wanted; index < keySymbols_.size();
             index += keySymbolsPerCode_) {
            if (keySymbols_[index] != keysym) continue;
            if (column != NULL) *column = static_cast<std::uint8_t>(wanted);
            return static_cast<std::uint8_t>(minimumKeycode_
                + index / keySymbolsPerCode_);
        }
    }
    return 0u;
}

// Viewers name the command key Meta or Super; a desktop binds only one of them.
std::uint32_t Desktop::bindableKeysym(std::uint32_t keysym) const {
    static const std::uint32_t aliases[][2] = {
        {0xffe7u, 0xffebu}, {0xffe8u, 0xffecu}};
    std::uint8_t column = 0u;
    if (keycodeFor(keysym, &column) != 0u && column == 0u) return keysym;
    for (const std::uint32_t(&alias)[2] : aliases) {
        const std::uint32_t partner = keysym == alias[0] ? alias[1]
            : keysym == alias[1] ? alias[0] : 0u;
        if (partner == 0u) continue;
        std::uint8_t partnerColumn = 0u;
        if (keycodeFor(partner, &partnerColumn) != 0u && partnerColumn == 0u)
            return partner;
    }
    return keysym;
}

// Prefers a keycode without symbols; a full keymap lends its highest key.
bool Desktop::chooseScratchKeycode() {
    scratchKeycode_ = 0xffu;
    const std::size_t count = keySymbols_.size() / keySymbolsPerCode_;
    std::uint8_t candidate = 0u;
    for (std::size_t index = count; index != 0u && candidate == 0u;) {
        --index;
        bool unused = true;
        for (std::size_t column = 0; column < keySymbolsPerCode_; ++column)
            unused = unused && keySymbols_[index * keySymbolsPerCode_ + column] == 0u;
        if (unused) candidate = static_cast<std::uint8_t>(minimumKeycode_ + index);
    }
    if (candidate == 0u) {
        // Nothing is free: borrow the last keycode and restore it afterwards.
        if (count == 0u || wire_.maximumKeycode() == 0u
            || static_cast<std::size_t>(wire_.maximumKeycode() - minimumKeycode_)
                != count - 1u)
            return false;
        candidate = wire_.maximumKeycode();
        scratchSymbols_.assign(keySymbols_.end() - static_cast<std::ptrdiff_t>(keySymbolsPerCode_),
            keySymbols_.end());
    }
    scratchKeycode_ = candidate;
    return true;
}

bool Desktop::restoreScratchKeycode() {
    if (!scratchSymbols_.empty())
        return wire_.changeKeyboardMapping(scratchKeycode_, 1u,
            static_cast<std::uint8_t>(scratchSymbols_.size()), scratchSymbols_.data());
    const std::uint32_t none = 0u;
    return wire_.changeKeyboardMapping(scratchKeycode_, 1u, 1u, &none);
}

// The viewer's keyboard layout is not the target's. Characters the target
// keymap cannot produce are typed through a temporarily rebound keycode, the
// way xdotool enters text it has no key for. Anything else is ignored; neither
// case may end the desktop session.
bool Desktop::typeUnmapped(bool pressed, std::uint32_t keysym) {
    if (!characterKeysym(keysym)) return true;
    if (scratchKeycode_ == 0u && !chooseScratchKeycode()) return true;
    if (scratchKeycode_ == 0xffu) return true;
    if (!pressed) {
        if (!scratchDown_) return true;
        scratchDown_ = false;
        scratchIdleSince_ = std::chrono::steady_clock::now();
        return wire_.fakeInput(3u, scratchKeycode_, 0u, 0, 0);
    }
    if (scratchDown_ && !wire_.fakeInput(3u, scratchKeycode_, 0u, 0, 0)) return false;
    scratchDown_ = false;
    // Repeated characters keep the binding they already have.
    if (!scratchBound_ || scratchSymbol_ != keysym) {
        if (!wire_.changeKeyboardMapping(scratchKeycode_, 1u, 1u, &keysym)) {
            // The server refused the rebinding: stop offering this aid.
            scratchBound_ = false;
            scratchKeycode_ = 0xffu;
            return true;
        }
        scratchBound_ = true;
        scratchSymbol_ = keysym;
    }
    if (!wire_.fakeInput(2u, scratchKeycode_, 0u, 0, 0)) return false;
    scratchDown_ = true;
    return true;
}

void Desktop::settleScratch() {
    // Clients learn a rebinding from MappingNotify, and they fetch the mapping
    // when they read it. The binding must still exist by then, so it outlives
    // the keystroke instead of vanishing with its release.
    if (!scratchBound_ || scratchDown_ || scratchKeycode_ == 0xffu
        || std::chrono::steady_clock::now() - scratchIdleSince_ < kScratchHoldMilliseconds)
        return;
    if (!restoreScratchKeycode()) scratchKeycode_ = 0xffu;
    scratchBound_ = false;
}

bool Desktop::key(bool pressed, std::uint32_t keysym) {
    if (!input_ || keySymbolsPerCode_ == 0u) return true;
    if ((keysym & 0xff000000u) == 0x01000000u
        && (keysym & 0x00ffffffu) <= 0xffu)
        keysym &= 0x00ffffffu;
    const std::uint32_t requested = keysym;
    keysym = bindableKeysym(keysym);
    std::uint8_t column = 0u;
    const std::uint8_t keycode = keycodeFor(keysym, &column);
    if (keycode == 0u || (column >= 2u && modeKeycode_ == 0u)
        || ((column & 1u) != 0u && shiftKeycode_ == 0u))
        return typeUnmapped(pressed, requested);
    if (pressed) {
        const bool needMode = column >= 2u && modeKeycode_ != 0u
            && !keyDown_[modeKeycode_];
        const bool needShift = (column & 1u) != 0u && shiftKeycode_ != 0u
            && !keyDown_[shiftKeycode_];
        if (column >= 2u && modeKeycode_ == 0u) return false;
        if ((column & 1u) != 0u && shiftKeycode_ == 0u) return false;
        if (needMode) {
            keyDown_[modeKeycode_] = true;
            autoMode_[keycode] = true;
            if (!wire_.fakeInput(2u, modeKeycode_, 0u, 0, 0)) return false;
        }
        if (needShift) {
            keyDown_[shiftKeycode_] = true;
            autoShift_[keycode] = true;
            if (!wire_.fakeInput(2u, shiftKeycode_, 0u, 0, 0)) return false;
        }
        keyDown_[keycode] = true;
        return wire_.fakeInput(2u, keycode, 0u, 0, 0);
    }

    if (!wire_.fakeInput(3u, keycode, 0u, 0, 0)) return false;
    keyDown_[keycode] = false;
    bool released = true;
    if (autoShift_[keycode]) {
        if (wire_.fakeInput(3u, shiftKeycode_, 0u, 0, 0)) {
            keyDown_[shiftKeycode_] = false;
            autoShift_[keycode] = false;
        } else {
            released = false;
        }
    }
    if (autoMode_[keycode]) {
        if (wire_.fakeInput(3u, modeKeycode_, 0u, 0, 0)) {
            keyDown_[modeKeycode_] = false;
            autoMode_[keycode] = false;
        } else {
            released = false;
        }
    }
    return released;
}

bool Desktop::setClipboard(const std::uint8_t* bytes, std::size_t length) {
    if (!clipboard_) return false;
    clipboardBytes_.clear();
    if (strictUtf8(bytes, length)) {
        if (length != 0u) clipboardBytes_.assign(bytes, bytes + length);
    } else {
        clipboardBytes_.reserve(length * 2u);
        for (std::size_t index = 0; index < length; ++index) {
            if (bytes[index] < 0x80u) {
                clipboardBytes_.push_back(bytes[index]);
            } else {
                clipboardBytes_.push_back(static_cast<std::uint8_t>(
                    0xc0u | (bytes[index] >> 6u)));
                clipboardBytes_.push_back(static_cast<std::uint8_t>(
                    0x80u | (bytes[index] & 0x3fu)));
            }
        }
    }
    return wire_.setSelectionOwner(window_, clipboardAtom_)
        && wire_.setSelectionOwner(window_, primaryAtom_);
}

bool Desktop::pumpClipboard() {
    while (true) {
        std::vector<std::uint8_t> event;
        const X11Wire::EventResult result = wire_.pollEvent(event);
        if (result == X11Wire::EventResult::None) return true;
        if (result == X11Wire::EventResult::Failed) return false;
        if (!clipboard_ || (event[0] & 0x7fu) != 30u) continue;
        if (event.size() != 32u) return false;
        const std::uint32_t time = little32(event.data() + 4u);
        const std::uint32_t owner = little32(event.data() + 8u);
        const std::uint32_t requestor = little32(event.data() + 12u);
        const std::uint32_t selection = little32(event.data() + 16u);
        const std::uint32_t target = little32(event.data() + 20u);
        std::uint32_t property = little32(event.data() + 24u);
        if (owner != window_) continue;
        if (property == 0u) property = target;
        bool supported = false;
        if (target == targetsAtom_) {
            const std::uint32_t targets[] = {
                targetsAtom_, utf8Atom_, textAtom_, stringAtom_
            };
            supported = wire_.changeProperty(requestor, property, atomAtom_,
                32u, targets, sizeof(targets));
        } else if (target == utf8Atom_ || target == textAtom_
            || target == stringAtom_) {
            supported = wire_.changeProperty(requestor, property, target,
                8u, clipboardBytes_.data(), clipboardBytes_.size());
        }
        if (!wire_.sendSelectionNotify(requestor, selection, target,
                supported ? property : 0u, time)) return false;
    }
}

bool Desktop::releaseInputs(std::string& error) {
    if (!releaseStarted_) {
        releaseStarted_ = true;
        releaseDeadline_ = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(1500);
    }
    wire_.setCancellation(this, releaseTimedOut);
    if (!input_) return true;
    bool outstanding = lastButtons_ != 0u || scratchDown_;
    for (unsigned int keycode = 1u; keycode < 256u; ++keycode)
        outstanding = outstanding || keyDown_[keycode];
    X11Wire recovery;
    X11Wire* releaseWire = &wire_;
    if (!wire_.active()) {
        if (!outstanding) return true;
        recovery.setCancellation(this, releaseTimedOut);
        std::string reconnectError;
        if (!recovery.connectCurrent(reconnectError)
            || !recovery.enableTestExtension()) {
            error = "The X display disconnected before injected input was released";
            return false;
        }
        releaseWire = &recovery;
    }
    bool released = releaseTracked(*releaseWire);
    outstanding = lastButtons_ != 0u || scratchDown_;
    for (unsigned int keycode = 1u; keycode < 256u; ++keycode)
        outstanding = outstanding || keyDown_[keycode];
    if (!released && outstanding && !releaseTimedOut(this)) {
        recovery.setCancellation(this, releaseTimedOut);
        std::string reconnectError;
        if (recovery.connectCurrent(reconnectError)
            && recovery.enableTestExtension())
            released = releaseTracked(recovery);
    }
    // Give a borrowed keycode back its own symbols while the display is usable.
    if (released && scratchBound_ && scratchKeycode_ != 0xffu && wire_.active()) {
        (void)restoreScratchKeycode();
        scratchBound_ = false;
    }
    if (!released) error = "Injected interactive input could not be released";
    return released;
}

bool Desktop::releaseTracked(X11Wire& releaseWire) {
    bool released = true;
    for (int bit = 0; bit < 8; ++bit) {
        const std::uint8_t mask = static_cast<std::uint8_t>(1u << bit);
        if ((lastButtons_ & mask) == 0u) continue;
        if (releaseWire.fakeInput(5u, static_cast<std::uint8_t>(bit + 1u),
                0u, 0, 0))
            lastButtons_ = static_cast<std::uint8_t>(lastButtons_ & ~mask);
        else
            released = false;
    }
    for (unsigned int keycode = 1u; keycode < 256u; ++keycode) {
        if (!keyDown_[keycode]) continue;
        if (releaseWire.fakeInput(3u, static_cast<std::uint8_t>(keycode),
                0u, 0, 0))
            keyDown_[keycode] = false;
        else
            released = false;
    }
    if (scratchDown_) {
        if (releaseWire.fakeInput(3u, scratchKeycode_, 0u, 0, 0))
            scratchDown_ = false;
        else
            released = false;
    }
    return released;
}

struct PixelFormat {
    std::uint8_t bitsPerPixel;
    std::uint8_t depth;
    bool bigEndian;
    std::uint16_t redMaximum;
    std::uint16_t greenMaximum;
    std::uint16_t blueMaximum;
    std::uint8_t redShift;
    std::uint8_t greenShift;
    std::uint8_t blueShift;

    PixelFormat()
        : bitsPerPixel(32), depth(24), bigEndian(false), redMaximum(255),
          greenMaximum(255), blueMaximum(255), redShift(16),
          greenShift(8), blueShift(0) {}
};

bool componentLayout(std::uint16_t maximum, std::uint8_t shift,
    std::uint8_t bitsPerPixel, std::uint64_t& mask, unsigned int& bits) {
    if (maximum == 0 || (maximum & static_cast<std::uint16_t>(maximum + 1)) != 0)
        return false;
    bits = 0;
    std::uint16_t value = maximum;
    while (value != 0) {
        ++bits;
        value >>= 1;
    }
    if (shift >= bitsPerPixel || bits > bitsPerPixel - shift) return false;
    mask = static_cast<std::uint64_t>(maximum) << shift;
    return true;
}

bool decodePixelFormat(const std::uint8_t* bytes, PixelFormat& output) {
    if ((bytes[0] != 8 && bytes[0] != 16 && bytes[0] != 32)
        || bytes[1] == 0 || bytes[1] > bytes[0] || bytes[2] > 1 || bytes[3] != 1
        || bytes[13] != 0 || bytes[14] != 0 || bytes[15] != 0) return false;

    PixelFormat candidate;
    candidate.bitsPerPixel = bytes[0];
    candidate.depth = bytes[1];
    candidate.bigEndian = bytes[2] != 0;
    candidate.redMaximum = big16(bytes + 4);
    candidate.greenMaximum = big16(bytes + 6);
    candidate.blueMaximum = big16(bytes + 8);
    candidate.redShift = bytes[10];
    candidate.greenShift = bytes[11];
    candidate.blueShift = bytes[12];

    std::uint64_t redMask = 0;
    std::uint64_t greenMask = 0;
    std::uint64_t blueMask = 0;
    unsigned int redBits = 0;
    unsigned int greenBits = 0;
    unsigned int blueBits = 0;
    if (!componentLayout(candidate.redMaximum, candidate.redShift,
            candidate.bitsPerPixel, redMask, redBits)
        || !componentLayout(candidate.greenMaximum, candidate.greenShift,
            candidate.bitsPerPixel, greenMask, greenBits)
        || !componentLayout(candidate.blueMaximum, candidate.blueShift,
            candidate.bitsPerPixel, blueMask, blueBits)
        || (redMask & greenMask) != 0 || (redMask & blueMask) != 0
        || (greenMask & blueMask) != 0
        || redBits + greenBits + blueBits > candidate.depth) return false;
    output = candidate;
    return true;
}

struct Rectangle {
    unsigned int x;
    unsigned int y;
    unsigned int width;
    unsigned int height;
    bool desktopSize;
};

struct UpdateRequest {
    bool incremental;
    unsigned int x;
    unsigned int y;
    unsigned int width;
    unsigned int height;
};

bool sendRelay(CommunicationNamedPipes& pipe, std::uint8_t type,
    const std::uint8_t* payload, std::size_t length) {
    if (length > kMaximumRelayPayload) return false;
    std::vector<std::uint8_t> record(5 + length);
    record[0] = type;
    const std::uint32_t value = static_cast<std::uint32_t>(length);
    record[1] = static_cast<std::uint8_t>(value);
    record[2] = static_cast<std::uint8_t>(value >> 8);
    record[3] = static_cast<std::uint8_t>(value >> 16);
    record[4] = static_cast<std::uint8_t>(value >> 24);
    if (length != 0) std::memcpy(record.data() + 5, payload, length);
    return pipe.sendResult(record);
}

class WireSender {
public:
    WireSender(CommunicationNamedPipes& pipe, const DesktopRuntime::RelayQueue& input)
        : pipe_(pipe), input_(input), gracefulCancelled_(false), operatorStopCancelled_(false) {
        data_.reserve(kMaximumRelayPayload);
    }

    bool bytes(const std::uint8_t* source, std::size_t length) {
        while (length != 0) {
            if (input_.isGracefullyStopped() && !input_.isStopped()
                && pipe_.isConnected()) gracefulCancelled_ = true;
            if (input_.isOperatorStopped() && pipe_.isConnected())
                operatorStopCancelled_ = true;
            if (input_.isStopped() || input_.isGracefullyStopped()
                || !pipe_.isConnected()) return false;
            const std::size_t available = kMaximumRelayPayload - data_.size();
            if (available == 0 && !flush()) return false;
            const std::size_t count = std::min(length, kMaximumRelayPayload - data_.size());
            data_.insert(data_.end(), source, source + count);
            source += count;
            length -= count;
        }
        return true;
    }

    bool byte(std::uint8_t value) { return bytes(&value, 1); }

    bool big16Value(std::uint16_t value) {
        const std::uint8_t data[2] = {
            static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)
        };
        return bytes(data, sizeof(data));
    }

    bool big32Value(std::uint32_t value) {
        const std::uint8_t data[4] = {
            static_cast<std::uint8_t>(value >> 24),
            static_cast<std::uint8_t>(value >> 16),
            static_cast<std::uint8_t>(value >> 8),
            static_cast<std::uint8_t>(value)
        };
        return bytes(data, sizeof(data));
    }

    bool flush() {
        if (data_.empty()) return true;
        if (input_.isGracefullyStopped() && !input_.isStopped()
            && pipe_.isConnected()) gracefulCancelled_ = true;
        if (input_.isOperatorStopped() && pipe_.isConnected())
            operatorStopCancelled_ = true;
        if (input_.isStopped() || input_.isGracefullyStopped()
            || !pipe_.isConnected()) return false;
        const bool sent = sendRelay(pipe_, 2, data_.data(), data_.size());
        data_.clear();
        return sent;
    }

    bool gracefulCancellationObserved() const { return gracefulCancelled_; }

    // True once the operator's stop, rather than a broken transport, cut a send.
    bool operatorStopCancellationObserved() const { return operatorStopCancelled_; }

private:
    CommunicationNamedPipes& pipe_;
    const DesktopRuntime::RelayQueue& input_;
    std::vector<std::uint8_t> data_;
    bool gracefulCancelled_;
    bool operatorStopCancelled_;
};

bool relayCancelled(const void* state) {
    const DesktopRuntime::RelayQueue* input =
        static_cast<const DesktopRuntime::RelayQueue*>(state);
    return input == NULL || input->isStopped() || input->isGracefullyStopped();
}

bool gracefulOnly(const DesktopRuntime::RelayQueue& input,
    const CommunicationNamedPipes& pipe) {
    std::string ignored;
    return input.isGracefullyStopped() && !input.isStopped()
        && !input.failed(ignored) && pipe.isConnected();
}

// True when the operator's stop ended the session and nothing failed. Only the
// agent's stop request sets this flag; error containment uses requestStop().
bool operatorStopOnly(const DesktopRuntime::RelayQueue& input) {
    std::string ignored;
    return input.isOperatorStopped() && !input.failed(ignored);
}

class ProtocolSession {
public:
    ProtocolSession(const DesktopRuntime::Configuration& configuration,
        CommunicationNamedPipes& pipe, DesktopRuntime::RelayQueue& input)
        : configuration_(configuration), pipe_(pipe), input_(input), sender_(pipe, input),
          stage_(Version), consumed_(0), attached_(false), pending_(false),
          desktopSize_(false), rawAllowed_(true), previousWidth_(0), previousHeight_(0),
          nextFrame_(std::chrono::steady_clock::now()) {
        desktop_.setCancellation(&input_, relayCancelled);
    }

    bool initialize(std::string& error) {
        if (!desktop_.initialize(configuration_.inputEnabled,
                configuration_.inputEnabled && configuration_.clipboardEnabled, error))
            return false;
        previousWidth_ = desktop_.width();
        previousHeight_ = desktop_.height();
        previous_.assign(static_cast<std::size_t>(previousWidth_) * previousHeight_, 0);
        tileValid_.assign(
            static_cast<std::size_t>((previousWidth_ + kTileSize - 1) / kTileSize)
                * ((previousHeight_ + kTileSize - 1) / kTileSize), 0);
        return true;
    }

    bool attach(std::string& error) {
        if (attached_) {
            error = "A viewer is already attached";
            return false;
        }
        attached_ = true;
        const std::uint8_t banner[12] = {
            0x52, 0x46, 0x42, 0x20, 0x30, 0x30, 0x33, 0x2e, 0x30, 0x30, 0x38, 0x0a
        };
        if (!sender_.bytes(banner, sizeof(banner)) || !sender_.flush()) {
            error = "The remote display stream could not be started";
            return false;
        }
        return true;
    }

    bool feed(const std::vector<std::uint8_t>& bytes, std::string& error) {
        if (!attached_) {
            error = "Display data arrived before attachment";
            return false;
        }
        const std::size_t available = buffer_.size() - consumed_;
        if (bytes.size() > kMaximumInputBytes - available) {
            error = "The remote display input exceeded its limit";
            return false;
        }
        if (consumed_ != 0 && consumed_ == buffer_.size()) {
            buffer_.clear();
            consumed_ = 0;
        } else if (consumed_ > buffer_.size() / 2) {
            buffer_.erase(buffer_.begin(), buffer_.begin() + consumed_);
            consumed_ = 0;
        }
        buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
        while (parseOne(error)) { }
        return error.empty();
    }

    bool pump(std::string& error) {
        desktop_.settleScratch();
        if (!desktop_.pumpClipboard()) {
            error = "The interactive clipboard could not service a request";
            return false;
        }
        if (!pending_ || std::chrono::steady_clock::now() < nextFrame_) return true;
        const UpdateRequest request = update_;
        pending_ = false;
        if (!sendUpdate(request, error)) return false;
        const unsigned int fps = configuration_.maximumFramesPerSecond;
        nextFrame_ = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(1000u / fps);
        return true;
    }

    bool releaseInputs(std::string& error) {
        return desktop_.releaseInputs(error);
    }

    bool cancellationObserved() const {
        return desktop_.cancellationObserved()
            || sender_.gracefulCancellationObserved()
            || sender_.operatorStopCancellationObserved();
    }

private:
    enum Stage { Version, Security, ClientInit, Normal };

    bool need(std::size_t count) const { return buffer_.size() - consumed_ >= count; }

    bool parseOne(std::string& error) {
        if (consumed_ == buffer_.size()) return false;
        const std::uint8_t* input = buffer_.data() + consumed_;
        if (stage_ == Version) {
            if (!need(12)) return false;
            const std::uint8_t expected[12] = {
                0x52, 0x46, 0x42, 0x20, 0x30, 0x30, 0x33, 0x2e, 0x30, 0x30, 0x38, 0x0a
            };
            if (std::memcmp(input, expected, sizeof(expected)) != 0) {
                error = "The viewer protocol version is unsupported";
                return false;
            }
            consumed_ += 12;
            const std::uint8_t security[2] = {1, 1};
            if (!sender_.bytes(security, sizeof(security)) || !sender_.flush()) {
                error = "The remote display stream failed";
                return false;
            }
            stage_ = Security;
            return true;
        }
        if (stage_ == Security) {
            if (!need(1)) return false;
            if (input[0] != 1) {
                error = "The viewer security selection is unsupported";
                return false;
            }
            ++consumed_;
            if (!sender_.big32Value(0) || !sender_.flush()) {
                error = "The remote display stream failed";
                return false;
            }
            stage_ = ClientInit;
            return true;
        }
        if (stage_ == ClientInit) {
            if (!need(1)) return false;
            ++consumed_;
            if (!sendServerInit(error)) return false;
            stage_ = Normal;
            return true;
        }
        if (!need(1)) return false;

        switch (input[0]) {
        case 0:
            if (!need(20)) return false;
            if (input[1] != 0 || input[2] != 0 || input[3] != 0
                || !decodePixelFormat(input + 4, format_)) {
                error = "The requested pixel format is unsupported";
                return false;
            }
            consumed_ += 20;
            return true;
        case 2: {
            if (!need(4)) return false;
            const std::uint16_t count = big16(input + 2);
            if (input[1] != 0 || count > 1024
                || static_cast<std::size_t>(count) > (kMaximumInputBytes - 4) / 4) {
                error = "The encoding list exceeded its limit";
                return false;
            }
            const std::size_t size = 4 + static_cast<std::size_t>(count) * 4;
            if (!need(size)) return false;
            desktopSize_ = false;
            rawAllowed_ = false;
            for (std::uint16_t index = 0; index < count; ++index) {
                const std::int32_t encoding = static_cast<std::int32_t>(
                    big32(input + 4 + index * 4));
                if (encoding == -223)
                    desktopSize_ = true;
                else if (encoding == 0)
                    rawAllowed_ = true;
            }
            consumed_ += size;
            return true;
        }
        case 3:
            if (!need(10)) return false;
            if (input[1] > 1) {
                error = "The framebuffer request is invalid";
                return false;
            }
            update_.incremental = input[1] != 0;
            update_.x = big16(input + 2);
            update_.y = big16(input + 4);
            update_.width = big16(input + 6);
            update_.height = big16(input + 8);
            pending_ = true;
            consumed_ += 10;
            return true;
        case 4:
            if (!need(8)) return false;
            if (input[1] > 1 || input[2] != 0 || input[3] != 0) {
                error = "The keyboard event is invalid";
                return false;
            }
            if (configuration_.inputEnabled
                && !desktop_.key(input[1] != 0, big32(input + 4))) {
                error = "The keyboard event could not be delivered";
                return false;
            }
            consumed_ += 8;
            return true;
        case 5:
            if (!need(6)) return false;
            if (configuration_.inputEnabled
                && !desktop_.pointer(input[1], big16(input + 2), big16(input + 4))) {
                error = "The pointer event could not be delivered";
                return false;
            }
            consumed_ += 6;
            return true;
        case 6: {
            if (!need(8)) return false;
            if (input[1] != 0 || input[2] != 0 || input[3] != 0) {
                error = "The clipboard event is invalid";
                return false;
            }
            const std::uint32_t length = big32(input + 4);
            if (length > kMaximumCutTextBytes) {
                error = "The clipboard data exceeded its limit";
                return false;
            }
            if (!need(8 + length)) return false;
            if (configuration_.inputEnabled && configuration_.clipboardEnabled
                && !desktop_.setClipboard(input + 8, length)) {
                error = "The clipboard data could not be delivered";
                return false;
            }
            consumed_ += 8 + length;
            return true;
        }
        default:
            error = "The viewer sent an unsupported message";
            return false;
        }
    }

    bool sendServerInit(std::string& error) {
        static const std::uint8_t pixelFormat[16] = {
            32, 24, 0, 1, 0, 255, 0, 255, 0, 255, 16, 8, 0, 0, 0, 0
        };
        static const std::uint8_t title[] = {
            'R','e','m','o','t','e',' ','d','e','s','k','t','o','p'
        };
        if (!sender_.big16Value(static_cast<std::uint16_t>(desktop_.width()))
            || !sender_.big16Value(static_cast<std::uint16_t>(desktop_.height()))
            || !sender_.bytes(pixelFormat, sizeof(pixelFormat))
            || !sender_.big32Value(sizeof(title))
            || !sender_.bytes(title, sizeof(title)) || !sender_.flush()) {
            error = "The remote display stream failed";
            return false;
        }
        return true;
    }

    bool sendUpdate(const UpdateRequest& request, std::string& error) {
        if (!rawAllowed_) {
            error = "The viewer did not enable Raw encoding";
            return false;
        }
        Frame current;
        if (!desktop_.capture(current, error)) return false;
        const bool resized = previousWidth_ != current.width || previousHeight_ != current.height;
        if (resized) {
            previous_.assign(current.pixels.size(), 0);
            tileValid_.assign(
                static_cast<std::size_t>((current.width + kTileSize - 1) / kTileSize)
                    * ((current.height + kTileSize - 1) / kTileSize), 0);
            previousWidth_ = current.width;
            previousHeight_ = current.height;
        }
        if (resized && !desktopSize_) {
            error = "The interactive desktop resized without viewer support";
            return false;
        }

        const unsigned int left = std::min(request.x, current.width);
        const unsigned int top = std::min(request.y, current.height);
        const unsigned int right = std::min(request.x + request.width, current.width);
        const unsigned int bottom = std::min(request.y + request.height, current.height);
        const unsigned int columns = (current.width + kTileSize - 1) / kTileSize;
        std::vector<Rectangle> rectangles;
        if (left < right && top < bottom) {
            if (!request.incremental || resized) {
                rectangles.push_back(Rectangle{left, top, right - left, bottom - top, false});
            } else {
                const unsigned int firstColumn = left / kTileSize;
                const unsigned int lastColumn = (right - 1) / kTileSize;
                const unsigned int firstRow = top / kTileSize;
                const unsigned int lastRow = (bottom - 1) / kTileSize;
                for (unsigned int row = firstRow; row <= lastRow; ++row) {
                    for (unsigned int column = firstColumn; column <= lastColumn; ++column) {
                        const unsigned int tileLeft = column * kTileSize;
                        const unsigned int tileTop = row * kTileSize;
                        const unsigned int tileRight = std::min(tileLeft + kTileSize, current.width);
                        const unsigned int tileBottom = std::min(tileTop + kTileSize, current.height);
                        const unsigned int x = std::max(left, tileLeft);
                        const unsigned int y = std::max(top, tileTop);
                        const unsigned int xEnd = std::min(right, tileRight);
                        const unsigned int yEnd = std::min(bottom, tileBottom);
                        bool dirty = tileValid_[static_cast<std::size_t>(row) * columns + column] == 0;
                        for (unsigned int yy = y; !dirty && yy < yEnd; ++yy) {
                            const std::size_t offset = static_cast<std::size_t>(yy) * current.width + x;
                            dirty = std::memcmp(&current.pixels[offset], &previous_[offset],
                                static_cast<std::size_t>(xEnd - x) * sizeof(std::uint32_t)) != 0;
                        }
                        if (dirty) rectangles.push_back(
                            Rectangle{x, y, xEnd - x, yEnd - y, false});
                    }
                }
            }
        }

        if (rectangles.size() + (resized ? 1u : 0u)
            > (std::numeric_limits<std::uint16_t>::max)()) {
            error = "The display update contained too many rectangles";
            return false;
        }
        if (!sender_.byte(0) || !sender_.byte(0)
            || !sender_.big16Value(static_cast<std::uint16_t>(rectangles.size()
                + (resized && desktopSize_ ? 1u : 0u)))) return false;
        if (resized && desktopSize_) {
            if (!sendRectangleHeader(0, 0, current.width, current.height, -223)) return false;
        }

        for (std::size_t index = 0; index < rectangles.size(); ++index) {
            const Rectangle& rectangle = rectangles[index];
            if (!sendRectangleHeader(rectangle.x, rectangle.y,
                    rectangle.width, rectangle.height, 0)
                || !sendPixels(current, rectangle, error)) return false;
            for (unsigned int y = rectangle.y;
                y < rectangle.y + rectangle.height; ++y) {
                const std::size_t offset = static_cast<std::size_t>(y) * current.width
                    + rectangle.x;
                std::copy(current.pixels.begin() + offset,
                    current.pixels.begin() + offset + rectangle.width,
                    previous_.begin() + offset);
            }
            const unsigned int firstColumn = rectangle.x / kTileSize;
            const unsigned int lastColumn = (rectangle.x + rectangle.width - 1) / kTileSize;
            const unsigned int firstRow = rectangle.y / kTileSize;
            const unsigned int lastRow = (rectangle.y + rectangle.height - 1) / kTileSize;
            for (unsigned int row = firstRow; row <= lastRow; ++row) {
                for (unsigned int column = firstColumn; column <= lastColumn; ++column) {
                    const unsigned int tileLeft = column * kTileSize;
                    const unsigned int tileTop = row * kTileSize;
                    const unsigned int tileRight = std::min(tileLeft + kTileSize, current.width);
                    const unsigned int tileBottom = std::min(tileTop + kTileSize, current.height);
                    if (rectangle.x <= tileLeft && rectangle.y <= tileTop
                        && rectangle.x + rectangle.width >= tileRight
                        && rectangle.y + rectangle.height >= tileBottom)
                        tileValid_[static_cast<std::size_t>(row) * columns + column] = 1;
                }
            }
        }
        if (!sender_.flush()) {
            error = "The display update could not be delivered";
            return false;
        }
        return true;
    }

    bool sendRectangleHeader(unsigned int x, unsigned int y, unsigned int width,
        unsigned int height, std::int32_t encoding) {
        return sender_.big16Value(static_cast<std::uint16_t>(x))
            && sender_.big16Value(static_cast<std::uint16_t>(y))
            && sender_.big16Value(static_cast<std::uint16_t>(width))
            && sender_.big16Value(static_cast<std::uint16_t>(height))
            && sender_.big32Value(static_cast<std::uint32_t>(encoding));
    }

    bool sendPixels(const Frame& frame, const Rectangle& rectangle, std::string& error) {
        const std::size_t bytesPerPixel = format_.bitsPerPixel / 8;
        std::vector<std::uint8_t> row(static_cast<std::size_t>(rectangle.width) * bytesPerPixel);
        for (unsigned int y = rectangle.y; y < rectangle.y + rectangle.height; ++y) {
            for (unsigned int x = 0; x < rectangle.width; ++x) {
                const std::uint32_t rgb = frame.pixels[static_cast<std::size_t>(y) * frame.width
                    + rectangle.x + x];
                const std::uint32_t red = ((rgb >> 16) & 0xffu) * format_.redMaximum / 255u;
                const std::uint32_t green = ((rgb >> 8) & 0xffu) * format_.greenMaximum / 255u;
                const std::uint32_t blue = (rgb & 0xffu) * format_.blueMaximum / 255u;
                const std::uint32_t value = (red << format_.redShift)
                    | (green << format_.greenShift) | (blue << format_.blueShift);
                for (std::size_t byte = 0; byte < bytesPerPixel; ++byte) {
                    const std::size_t target = static_cast<std::size_t>(x) * bytesPerPixel + byte;
                    const std::size_t shift = format_.bigEndian
                        ? (bytesPerPixel - byte - 1) * 8 : byte * 8;
                    row[target] = static_cast<std::uint8_t>(value >> shift);
                }
            }
            if (!sender_.bytes(row.data(), row.size())) {
                error = "The display update could not be delivered";
                return false;
            }
        }
        return true;
    }

    const DesktopRuntime::Configuration& configuration_;
    CommunicationNamedPipes& pipe_;
    DesktopRuntime::RelayQueue& input_;
    Desktop desktop_;
    WireSender sender_;
    PixelFormat format_;
    Stage stage_;
    std::vector<std::uint8_t> buffer_;
    std::size_t consumed_;
    bool attached_;
    bool pending_;
    bool desktopSize_;
    bool rawAllowed_;
    UpdateRequest update_;
    std::vector<std::uint32_t> previous_;
    std::vector<std::uint8_t> tileValid_;
    unsigned int previousWidth_;
    unsigned int previousHeight_;
    std::chrono::steady_clock::time_point nextFrame_;
};

// True when a failed session operation was cut by the stop or shutdown that is
// now ending the session. Any other failure keeps its recorded cause.
bool cancelledSession(const DesktopRuntime::RelayQueue& input,
    const CommunicationNamedPipes& pipe, ProtocolSession& session) {
    return (gracefulOnly(input, pipe) || operatorStopOnly(input))
        && session.cancellationObserved();
}

// Ends a session that a relayed SHUTDOWN or the operator's stop cancelled.
// Tracked input is released first; failing to release it is the only reason
// this reports a failure.
bool endCancelled(CommunicationNamedPipes& pipe,
    const DesktopRuntime::RelayQueue& input,
    std::unique_ptr<ProtocolSession>& session, std::string& error) {
    if (session.get() != NULL && !session->releaseInputs(error)) return false;
    session.reset();
    if (input.isOperatorStopped()) {
        // Same notice the Windows exec-unit sends, so one Java side shows the
        // same outcome for an operator stop on either platform.
        static const std::uint8_t stopped[] = {
            'D','e','s','k','t','o','p',' ','s','e','s','s','i','o','n',' ','s','t','o',
            'p','p','e','d',' ','b','y',' ','t','h','e',' ','o','p','e','r','a','t','o',
            'r','.'
        };
        (void)sendRelay(pipe, 4, stopped, sizeof(stopped));
    }
    return true;
}
}

namespace DesktopRuntime {

bool decodeConfiguration(const std::vector<std::uint8_t>& bytes,
    Configuration& output, std::string& error) {
    if (bytes.size() < 9 || bytes[0] != 1 || (bytes[1] & 0xfcu) != 0
        || bytes[2] < 1 || bytes[2] > 30 || bytes[3] != 0) {
        error = "The command configuration header is invalid";
        return false;
    }
    const std::uint16_t port = little16(bytes.data() + 4);
    const std::uint16_t addressLength = little16(bytes.data() + 6);
    if (port == 0 || addressLength == 0 || addressLength > 255
        || bytes.size() != 8u + addressLength) {
        error = "The command configuration length is invalid";
        return false;
    }
    const std::uint8_t* address = bytes.data() + 8;
    if (!strictUtf8(address, addressLength)
        || (addressLength >= 3 && address[0] == 0xef
            && address[1] == 0xbb && address[2] == 0xbf)) {
        error = "The server address is invalid UTF-8";
        return false;
    }
    for (std::size_t index = 0; index < addressLength; ++index) {
        if (address[index] == 0) {
            error = "The server address contains an invalid terminator";
            return false;
        }
    }

    output.inputEnabled = (bytes[1] & 1u) != 0;
    output.clipboardEnabled = (bytes[1] & 2u) != 0;
    output.maximumFramesPerSecond = bytes[2];
    output.serverPort = port;
    output.serverAddress.assign(reinterpret_cast<const char*>(address), addressLength);
    return true;
}

RelayQueue::RelayQueue()
    : queuedBytes_(0), stopped_(false), operatorStop_(false), gracefulStop_(false),
      invalid_(false) {}

void RelayQueue::setFailure(const char* error) {
    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!invalid_) {
            invalid_ = true;
            try { error_ = error; } catch (...) { }
        }
        stopped_.store(true);
    }
    ready_.notify_all();
}

void RelayQueue::accept(const std::vector<std::uint8_t>& bytes) {
    if (stopped_.load() || gracefulStop_.load()) return;
    std::deque<RelayRecord> parsed;
    std::size_t parsedBytes = 0;
    std::size_t cursor = 0;
    try {
        while (cursor < bytes.size()) {
            if (bytes.size() - cursor < 5 || parsed.size() >= kMaximumQueuedRecords) {
                setFailure("The relay update is malformed");
                return;
            }
            const std::uint8_t type = bytes[cursor];
            const std::uint32_t length = little32(bytes.data() + cursor + 1);
            cursor += 5;
            if (length > kMaximumRelayPayload || length > bytes.size() - cursor
                || (type != 1 && type != 2 && type != 3 && type != 5)
                || ((type == 1 || type == 3 || type == 5) && length != 0)) {
                setFailure("The relay update is malformed");
                return;
            }
            if (type == 5) {
                if (!parsed.empty() || bytes.size() != 5) {
                    setFailure("SHUTDOWN must be the only relay record");
                    return;
                }
                requestGracefulStop();
                return;
            }
            RelayRecord record;
            record.type = type;
            if (length != 0) record.payload.assign(bytes.begin() + cursor,
                bytes.begin() + cursor + length);
            parsedBytes += 5 + length;
            cursor += length;
            parsed.push_back(std::move(record));
        }
    } catch (...) {
        setFailure("The relay update could not be buffered");
        return;
    }
    if (parsed.empty()) {
        setFailure("The relay update is empty");
        return;
    }

    {
        std::lock_guard<std::mutex> guard(mutex_);
        if (stopped_.load() || gracefulStop_.load()) return;
        if (records_.size() + parsed.size() > kMaximumQueuedRecords
            || parsedBytes > kMaximumQueuedBytes - queuedBytes_) {
            invalid_ = true;
            try { error_ = "The relay queue exceeded its limit"; } catch (...) { }
            stopped_.store(true);
        } else {
            queuedBytes_ += parsedBytes;
            while (!parsed.empty()) {
                records_.push_back(std::move(parsed.front()));
                parsed.pop_front();
            }
        }
    }
    ready_.notify_all();
}

void RelayQueue::requestStop() {
    stopped_.store(true);
    ready_.notify_all();
}

void RelayQueue::requestOperatorStop() {
    // Record the reason before the flag that wakes and cancels the session, so
    // a worker released by stopped_ already observes the operator stop.
    operatorStop_.store(true);
    requestStop();
}

void RelayQueue::requestGracefulStop() {
    gracefulStop_.store(true);
    ready_.notify_all();
}

bool RelayQueue::pop(RelayRecord& record, unsigned int waitMilliseconds) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (records_.empty() && !stopped_.load())
        ready_.wait_for(lock, std::chrono::milliseconds(waitMilliseconds));
    if (records_.empty()) return false;
    const std::size_t size = records_.front().payload.size() + 5;
    record = std::move(records_.front());
    records_.pop_front();
    queuedBytes_ -= size;
    return true;
}

bool RelayQueue::failed(std::string& error) const {
    std::lock_guard<std::mutex> guard(mutex_);
    if (!invalid_) return false;
    error = error_.empty() ? "The relay failed" : error_;
    return true;
}

bool run(const Configuration& configuration, CommunicationNamedPipes& pipe,
    RelayQueue& input, std::string& error) {
    std::unique_ptr<ProtocolSession> session;
    if (input.failed(error)) return false;
    // A Tuoni stop request is an operator action, not a fault. Like the Windows
    // exec-unit, the session then ends cleanly and the command reports success.
    if (operatorStopOnly(input)) return endCancelled(pipe, input, session, error);
    if (input.isStopped() || !pipe.isConnected()) {
        if (error.empty()) error = "The session transport is unavailable";
        return false;
    }
    if (gracefulOnly(input, pipe)) return true;
    std::ostringstream notice;
    notice << "Remote desktop ready (" << configuration.serverAddress << ':'
        << configuration.serverPort << ')';
    const std::string noticeText = notice.str();
    if (operatorStopOnly(input)) return endCancelled(pipe, input, session, error);
    if (gracefulOnly(input, pipe)) return true;
    if (!sendRelay(pipe, 4, reinterpret_cast<const std::uint8_t*>(noticeText.data()),
            noticeText.size())) {
        error = "The session notice could not be delivered";
        return false;
    }

    while (true) {
        if (input.failed(error)) return false;
        if (operatorStopOnly(input)) return endCancelled(pipe, input, session, error);
        if (input.isStopped()) {
            error = "The session was stopped";
            return false;
        }
        if (!pipe.isConnected()) {
            error = "The command transport disconnected";
            return false;
        }
        if (gracefulOnly(input, pipe)) {
            return endCancelled(pipe, input, session, error);
        }

        RelayRecord record;
        if (input.pop(record, 20)) {
            if (record.type == 1) {
                if (session.get() != NULL) {
                    error = "A viewer is already attached";
                    return false;
                }
                session.reset(new ProtocolSession(configuration, pipe, input));
                if (!session->initialize(error)) {
                    if (cancelledSession(input, pipe, *session)
                        && endCancelled(pipe, input, session, error)) {
                        return true;
                    }
                    return false;
                }
                if (!session->attach(error)) {
                    if (cancelledSession(input, pipe, *session)
                        && endCancelled(pipe, input, session, error)) {
                        return true;
                    }
                    return false;
                }
            } else if (record.type == 2) {
                if (session.get() == NULL) return false;
                if (!session->feed(record.payload, error)) {
                    if (cancelledSession(input, pipe, *session)
                        && endCancelled(pipe, input, session, error)) {
                        return true;
                    }
                    return false;
                }
            } else if (record.type == 3) {
                if (session.get() == NULL) {
                    error = "The viewer detached before attachment";
                    return false;
                }
                if (!session->releaseInputs(error)) return false;
                session.reset();
                static const std::uint8_t detached[] = {
                    'V','i','e','w','e','r',' ','d','e','t','a','c','h','e','d',
                    ';',' ','r','e','l','a','y',' ','r','e','a','d','y'
                };
                if (gracefulOnly(input, pipe) || operatorStopOnly(input)) {
                    return endCancelled(pipe, input, session, error);
                }
                if (!sendRelay(pipe, 4, detached, sizeof(detached))) {
                    error = "The detach notice could not be delivered";
                    return false;
                }
            }
        }
        if (session.get() != NULL && !session->pump(error)) {
            if (cancelledSession(input, pipe, *session)
                && endCancelled(pipe, input, session, error)) {
                return true;
            }
            if (error.empty()) error = "The remote display operation failed";
            return false;
        }
    }
}

} // namespace DesktopRuntime
