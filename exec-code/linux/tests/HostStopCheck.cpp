// Operator-stop regression fixture for the Linux exec-unit.
//
// Loads the built library the way an agent does (dlopen, then run() or main())
// and speaks the FIFO protocol from the agent's side against a live X display.
// It observes what the host would observe for Tuoni's stop request (0x3f):
// input is released, one NOTICE and one success terminal follow, then EOF.
// Real failures must still end with diagnostic text and the failure terminal.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

const std::uint8_t kResult = 0x30;
const std::uint8_t kOptions = 0x31;
const std::uint8_t kError = 0x32;
const std::uint8_t kSuccess = 0x33;
const std::uint8_t kFailure = 0x34;
const std::uint8_t kData = 0x39;
const std::uint8_t kStop = 0x3f;
const std::uint8_t kAttach = 1;
// Relay record types carried inside 0x30 result frames.
const std::uint8_t kRelayData = 2;
const std::uint8_t kRelayNotice = 4;
const char kStoppedNotice[] = "Desktop session stopped by the operator.";
const unsigned kAdvertisedStopMilliseconds = 10000;

typedef std::chrono::steady_clock::time_point Time;

int g_checks = 0;
bool g_failed = false;

void check(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        g_failed = true;
        std::cerr << "FAIL: " << message << '\n';
    }
}

Time deadline(unsigned milliseconds) {
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
}

bool expired(const Time& end) {
    return std::chrono::steady_clock::now() >= end;
}

unsigned remaining(const Time& end) {
    const long long left = std::chrono::duration_cast<std::chrono::milliseconds>(
        end - std::chrono::steady_clock::now()).count();
    return left < 0 ? 0u : static_cast<unsigned>(left);
}

std::uint32_t little32(const std::uint8_t* bytes) {
    return static_cast<std::uint32_t>(bytes[0])
        | (static_cast<std::uint32_t>(bytes[1]) << 8)
        | (static_cast<std::uint32_t>(bytes[2]) << 16)
        | (static_cast<std::uint32_t>(bytes[3]) << 24);
}

std::uint16_t little16(const std::uint8_t* bytes) {
    return static_cast<std::uint16_t>(bytes[0]
        | (static_cast<std::uint16_t>(bytes[1]) << 8));
}

std::uint16_t big16(const std::uint8_t* bytes) {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(bytes[0]) << 8
        | bytes[1]);
}

std::uint32_t big32(const std::uint8_t* bytes) {
    return (static_cast<std::uint32_t>(bytes[0]) << 24)
        | (static_cast<std::uint32_t>(bytes[1]) << 16)
        | (static_cast<std::uint32_t>(bytes[2]) << 8)
        | static_cast<std::uint32_t>(bytes[3]);
}

// A relay record as defined in vnc-protocol.md: type, little-endian length, payload.
std::vector<std::uint8_t> relay(std::uint8_t type, const std::vector<std::uint8_t>& payload) {
    std::vector<std::uint8_t> record(5 + payload.size());
    record[0] = type;
    const std::uint32_t length = static_cast<std::uint32_t>(payload.size());
    record[1] = static_cast<std::uint8_t>(length);
    record[2] = static_cast<std::uint8_t>(length >> 8);
    record[3] = static_cast<std::uint8_t>(length >> 16);
    record[4] = static_cast<std::uint8_t>(length >> 24);
    if (length != 0) std::memcpy(record.data() + 5, payload.data(), payload.size());
    return record;
}

std::vector<std::uint8_t> bytes(const std::string& text) {
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

std::string text(const std::vector<std::uint8_t>& value, std::size_t offset = 0) {
    return std::string(value.begin() + static_cast<std::ptrdiff_t>(offset), value.end());
}

// Waits up to 100 ms for a descriptor; false only on a hard poll error. The
// FIFO descriptors are non-blocking, so a caller rechecks its own deadline.
bool waitReady(int descriptor, short events) {
    pollfd state;
    state.fd = descriptor;
    state.events = events;
    state.revents = 0;
    const int ready = poll(&state, 1, 100);
    return !(ready < 0 && errno != EINTR);
}

// Reports the step at which the fixture's own X client broke off.
bool failed(const char* step) {
    std::cerr << "X fixture client failed at " << step << " (errno " << errno << ")\n";
    return false;
}

// True only when the blocking X socket really has bytes to read.
bool waitReadable(int descriptor) {
    pollfd state;
    state.fd = descriptor;
    state.events = POLLIN;
    state.revents = 0;
    const int ready = poll(&state, 1, 100);
    return ready > 0 || (ready < 0 && errno == EINTR);
}

bool writeAll(int descriptor, const std::uint8_t* data, std::size_t length,
    const Time& end) {
    while (length != 0) {
        const ssize_t written = ::write(descriptor, data, length);
        if (written > 0) {
            data += static_cast<std::size_t>(written);
            length -= static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (expired(end) || !waitReady(descriptor, POLLOUT)) return false;
            continue;
        }
        return false;
    }
    return true;
}

struct Message {
    std::uint8_t type = 0;
    bool parent = false;
    std::vector<std::uint8_t> value;
    bool eof = false;
};

// The agent side of the two FIFOs: it writes updates to the exec-unit and reads
// its results. EOF on the result FIFO is the exec-unit closing its connection.
class AgentPeer {
public:
    ~AgentPeer() { close(); }

    bool create(const std::string& directory) {
        readPath_ = directory + "/agent-to-exec-unit";
        writePath_ = directory + "/exec-unit-to-agent";
        ::unlink(readPath_.c_str());
        ::unlink(writePath_.c_str());
        if (::mkfifo(readPath_.c_str(), 0600) != 0
            || ::mkfifo(writePath_.c_str(), 0600) != 0) return false;
        toExecUnit_ = ::open(readPath_.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        fromExecUnit_ = ::open(writePath_.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        return toExecUnit_ >= 0 && fromExecUnit_ >= 0;
    }

    const char* execUnitReadPath() const { return readPath_.c_str(); }
    const char* execUnitWritePath() const { return writePath_.c_str(); }

    bool send(std::uint8_t type, const std::vector<std::uint8_t>& value,
        bool parent = false) {
        std::vector<std::uint8_t> frame(9 + value.size());
        const std::uint32_t tlvLength = static_cast<std::uint32_t>(5 + value.size());
        frame[0] = static_cast<std::uint8_t>(tlvLength);
        frame[1] = static_cast<std::uint8_t>(tlvLength >> 8);
        frame[2] = static_cast<std::uint8_t>(tlvLength >> 16);
        frame[3] = static_cast<std::uint8_t>(tlvLength >> 24);
        frame[4] = static_cast<std::uint8_t>(parent ? type | 0x80 : type);
        frame[5] = static_cast<std::uint8_t>(value.size());
        frame[6] = static_cast<std::uint8_t>(value.size() >> 8);
        frame[7] = static_cast<std::uint8_t>(value.size() >> 16);
        frame[8] = static_cast<std::uint8_t>(value.size() >> 24);
        if (!value.empty()) std::memcpy(frame.data() + 9, value.data(), value.size());
        return writeAll(toExecUnit_, frame.data(), frame.size(), deadline(5000));
    }

    bool send(std::uint8_t type) { return send(type, std::vector<std::uint8_t>()); }

    // Reads exactly `count` bytes without regard to frame boundaries.
    bool readRaw(std::vector<std::uint8_t>& output, std::size_t count,
        unsigned timeoutMilliseconds) {
        return readExact(output, count, deadline(timeoutMilliseconds));
    }

    // The exec-unit announces an open connection with one unframed zero byte.
    bool expectReadyByte(unsigned timeoutMilliseconds) {
        const Time end = deadline(timeoutMilliseconds);
        while (!expired(end)) {
            std::vector<std::uint8_t> first;
            if (readExact(first, 1, end)) return first[0] == 0;
            if (eof_) return false;
        }
        return false;
    }

    Message receive(unsigned timeoutMilliseconds) {
        Message message;
        const Time end = deadline(timeoutMilliseconds);
        std::vector<std::uint8_t> frame;
        if (!readExact(frame, 4, end)) {
            message.eof = eof_;
            return message;
        }
        const std::uint32_t length = little32(frame.data());
        // The exec-unit bounds a frame at 16 MiB; anything larger is a defect.
        if (length < 5 || length > 16u * 1024u * 1024u) {
            message.eof = true;
            eof_ = true;
            return message;
        }
        if (!readExact(frame, length, end)) {
            message.eof = eof_;
            return message;
        }
        message.parent = (frame[4] & 0x80) != 0;
        message.type = static_cast<std::uint8_t>(frame[4] & 0x7f);
        message.value.assign(frame.begin() + 9, frame.end());
        return message;
    }

private:
    // Appends exactly `count` bytes to `output`. A zero-byte read before the
    // exec-unit opened its writer only means "no writer yet"; afterwards it is EOF.
    bool readExact(std::vector<std::uint8_t>& output, std::size_t count, const Time& end) {
        std::vector<std::uint8_t> buffer(count);
        std::size_t filled = 0;
        while (filled != count) {
            if (expired(end)) return false;
            if (!waitReady(fromExecUnit_, POLLIN)) return false;
            const ssize_t received = ::read(fromExecUnit_, buffer.data() + filled, count - filled);
            if (received > 0) {
                writerSeen_ = true;
                filled += static_cast<std::size_t>(received);
                continue;
            }
            if (received < 0 && errno == EINTR) continue;
            if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (received == 0 && !writerSeen_) continue;
            eof_ = true;
            return false;
        }
        output.insert(output.end(), buffer.begin(), buffer.end());
        return true;
    }

    void close() {
        if (toExecUnit_ >= 0) ::close(toExecUnit_);
        if (fromExecUnit_ >= 0) ::close(fromExecUnit_);
        toExecUnit_ = -1;
        fromExecUnit_ = -1;
    }

    std::string readPath_;
    std::string writePath_;
    int toExecUnit_ = -1;
    int fromExecUnit_ = -1;
    bool writerSeen_ = false;
    bool eof_ = false;
};

typedef void (*RunFunction)(char*, char*);
typedef int (*MainFunction)(int, char**);

// One exec-unit invocation inside this host process, as an agent runs it.
class Invocation {
public:
    ~Invocation() { unload(); }

    bool start(const std::string& library, bool throughMain, const AgentPeer& peer) {
        library_ = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (library_ == NULL) {
            std::cerr << "dlopen failed: " << dlerror() << '\n';
            return false;
        }
        if (throughMain) {
            mainFunction_ = reinterpret_cast<MainFunction>(dlsym(library_, "main"));
            if (mainFunction_ == NULL) {
                std::cerr << "dlsym(main) failed: " << dlerror() << '\n';
                return false;
            }
        } else {
            runFunction_ = reinterpret_cast<RunFunction>(dlsym(library_, "run"));
            if (runFunction_ == NULL) {
                std::cerr << "dlsym(run) failed: " << dlerror() << '\n';
                return false;
            }
        }
        readPath_ = peer.execUnitReadPath();
        writePath_ = peer.execUnitWritePath();
        throughMain_ = throughMain;
        returned_.store(false);
        thread_ = std::thread(&Invocation::enter, this);
        return true;
    }

    // True once the entrypoint returned; the library is unloaded at once, so
    // surviving work would fault or hang this process here.
    bool awaitReturn(unsigned timeoutMilliseconds) {
        const Time end = deadline(timeoutMilliseconds);
        while (!returned_.load()) {
            if (expired(end)) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        unload();
        return true;
    }

    void unload() {
        if (thread_.joinable()) thread_.join();
        if (library_ != NULL) {
            dlclose(library_);
            library_ = NULL;
        }
    }

private:
    void enter() {
        if (throughMain_) {
            char name[] = "check";
            // Daki passes the two FIFO paths as argv[1] (exec-unit reads) and
            // argv[2] (exec-unit writes).
            char* arguments[] = {name, const_cast<char*>(readPath_.c_str()),
                const_cast<char*>(writePath_.c_str()), NULL};
            mainFunction_(3, arguments);
        } else {
            runFunction_(const_cast<char*>(readPath_.c_str()),
                const_cast<char*>(writePath_.c_str()));
        }
        returned_.store(true);
    }

    void* library_ = NULL;
    RunFunction runFunction_ = NULL;
    MainFunction mainFunction_ = NULL;
    std::string readPath_;
    std::string writePath_;
    bool throughMain_ = false;
    std::thread thread_;
    std::atomic<bool> returned_;
};

// Minimal X11 core client: reads the server's own keyboard and button state,
// which XTEST input injected by the exec-unit changes.
class StateProbe {
public:
    ~StateProbe() { if (descriptor_ >= 0) ::close(descriptor_); }

    bool connectDisplay(const std::string& number) {
        const std::string path = "/tmp/.X11-unix/X" + number;
        descriptor_ = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (descriptor_ < 0) return failed("socket");
        sockaddr_un address;
        std::memset(&address, 0, sizeof(address));
        address.sun_family = AF_UNIX;
        std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
        if (::connect(descriptor_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
            return failed("connect");
        // Little-endian client, X11.0, no authorization (the fixture server runs with -ac).
        static const std::uint8_t handshake[12] = {'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        if (!send(handshake, sizeof(handshake))) return failed("handshake send");
        std::uint8_t header[8];
        std::vector<std::uint8_t> reply;
        if (!receive(reply, sizeof(header))) return failed("setup reply");
        std::memcpy(header, reply.data(), sizeof(header));
        // A refused setup carries its reason text in the same length field.
        if (header[0] != 1) {
            const std::uint32_t reason = static_cast<std::uint32_t>(little16(header + 6)) * 4u;
            std::cerr << "X server refused the fixture client (status "
                << static_cast<unsigned>(header[0]) << ")";
            reply.clear();
            if (reason <= 1024u && receive(reply, reason) && !reply.empty())
                std::cerr << ": " << text(reply);
            std::cerr << '\n';
            return false;
        }
        const std::uint32_t additional = static_cast<std::uint32_t>(little16(header + 6)) * 4u;
        reply.clear();
        if (additional > 65536u || !receive(reply, additional)) return failed("setup body");
        // Setup body: release, id base/mask, motion buffer, vendor length,
        // request limit, screen and format counts, keycodes, pad; then the
        // vendor string, 8-byte pixmap formats and the screens (root window first).
        if (reply.size() < 32u) return failed("setup size");
        const std::uint32_t vendor = little16(reply.data() + 16);
        const std::uint32_t formats = reply[21];
        if (reply[20] == 0) return failed("setup screens");
        const std::size_t screen = 32u + vendor + formats * 8u;
        if (reply.size() < screen + 40u) return failed("setup layout");
        root_ = little32(reply.data() + screen);
        return true;
    }


    // Number of keys the X server currently reports as held.
    bool heldKeys(unsigned& count) {
        count = 0;
        // QueryKeymap: opcode, unused, request length in 4-byte units (one).
        static const std::uint8_t keymap[4] = {44, 0, 1, 0};
        std::vector<std::uint8_t> reply;
        if (!request(keymap, sizeof(keymap), reply) || reply.size() != 40u) return false;
        for (std::size_t index = 8; index < reply.size(); ++index) {
            for (unsigned bit = 0; bit < 8; ++bit) count += (reply[index] >> bit) & 1u;
        }
        return true;
    }

    // Button mask (bit 8 is button 1) of the pointer on the root window.
    bool buttonMask(std::uint16_t& mask) {
        std::vector<std::uint8_t> query(8);
        query[0] = 38;   // QueryPointer
        query[2] = 2;
        query[4] = static_cast<std::uint8_t>(root_);
        query[5] = static_cast<std::uint8_t>(root_ >> 8);
        query[6] = static_cast<std::uint8_t>(root_ >> 16);
        query[7] = static_cast<std::uint8_t>(root_ >> 24);
        std::vector<std::uint8_t> reply;
        if (!request(query.data(), query.size(), reply) || reply.size() != 32u) return false;
        mask = little16(reply.data() + 24);
        return true;
    }

private:
    bool request(const std::uint8_t* data, std::size_t length,
        std::vector<std::uint8_t>& reply) {
        if (!send(data, length)) return false;
        // Events are 32 bytes with a type >= 2; only a reply carries state.
        for (unsigned attempt = 0; attempt < 16; ++attempt) {
            reply.clear();
            if (!receive(reply, 32)) return false;
            if (reply[0] != 1) continue;
            const std::uint32_t extra = little32(reply.data() + 4) * 4u;
            if (extra > 65536u) return false;
            return receive(reply, extra);
        }
        return false;
    }

    bool send(const std::uint8_t* data, std::size_t length) {
        const Time end = deadline(3000);
        if (!writeAll(descriptor_, data, length, end)) return false;
        static const std::uint8_t pad[3] = {0, 0, 0};
        return writeAll(descriptor_, pad, (4 - length % 4) % 4, end);
    }

    bool receive(std::vector<std::uint8_t>& output, std::size_t count) {
        std::vector<std::uint8_t> buffer(count);
        std::size_t filled = 0;
        const Time end = deadline(3000);
        while (filled != count) {
            if (expired(end) || !waitReadable(descriptor_)) return false;
            const ssize_t received = ::recv(descriptor_, buffer.data() + filled, count - filled, 0);
            if (received > 0) {
                filled += static_cast<std::size_t>(received);
                continue;
            }
            if (received < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            return false;
        }
        output.insert(output.end(), buffer.begin(), buffer.end());
        return true;
    }

    int descriptor_ = -1;
    std::uint32_t root_ = 0;
};

typedef bool (*StateCheck)(unsigned keys, std::uint16_t mask);

// Polls the X server until its state satisfies `stateCheck`.
bool waitState(StateProbe& probe, StateCheck stateCheck, unsigned& keys,
    std::uint16_t& mask, unsigned timeoutMilliseconds) {
    const Time end = deadline(timeoutMilliseconds);
    do {
        if (probe.heldKeys(keys) && probe.buttonMask(mask) && stateCheck(keys, mask)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    } while (!expired(end));
    return false;
}

bool nothingHeld(unsigned keys, std::uint16_t mask) { return keys == 0 && mask == 0; }
bool buttonHeld(unsigned, std::uint16_t mask) { return (mask & 0x100) != 0; }

// Consumes the three handling options the exec-unit sends before any result.
bool expectOptions(AgentPeer& peer, const std::string& scenario) {
    const std::uint8_t expectedTags[3] = {0x01, 0x02, 0x03};
    for (unsigned index = 0; index < 3; ++index) {
        const Message message = peer.receive(5000);
        check(message.type == kOptions && message.parent && !message.eof,
            scenario + ": expected a command option frame, got type "
            + std::to_string(message.type));
        if (message.type != kOptions || !message.parent) return false;
        // Each option is one child: tag, little-endian length, value.
        bool matches = message.value.size() >= 5 && message.value[0] == expectedTags[index];
        if (matches && expectedTags[index] == 0x03) {
            // Advertised cooperative stop time in milliseconds.
            matches = little32(message.value.data() + 1) == 4
                && little32(message.value.data() + 5) == kAdvertisedStopMilliseconds;
        } else if (matches) {
            matches = little32(message.value.data() + 1) == 1 && message.value[5] == 1;
        }
        check(matches, scenario + ": unexpected command option " + std::to_string(index));
    }
    return true;
}

// Reads result frames until the expected NOTICE record arrives.
bool expectNotice(AgentPeer& peer, const std::string& expected, const std::string& scenario) {
    const Time end = deadline(5000);
    while (!expired(end)) {
        const Message message = peer.receive(remaining(end));
        check(!message.eof, scenario + ": exec-unit closed before NOTICE " + expected);
        if (message.eof) return false;
        const bool notice = message.type == kResult && message.value.size() >= 5
            && message.value[0] == kRelayNotice;
        check(notice, scenario + ": expected a NOTICE record, got frame type "
            + std::to_string(message.type));
        if (!notice) return false;
        if (text(message.value, 5) == expected) return true;
    }
    check(false, scenario + ": timed out waiting for NOTICE " + expected);
    return false;
}

// Pulls RFB stream bytes out of DATA records until `count` are available.
bool readRfb(AgentPeer& peer, std::size_t count, std::string& output,
    const std::string& scenario) {
    const Time end = deadline(20000);
    while (output.size() < count && !expired(end)) {
        const Message message = peer.receive(remaining(end));
        check(!message.eof, scenario + ": exec-unit closed before RFB bytes arrived");
        if (message.eof) return false;
        const bool data = message.type == kResult && message.value.size() >= 5
            && message.value[0] == kRelayData;
        check(data, scenario + ": expected a DATA record, got frame type "
            + std::to_string(message.type));
        if (!data) return false;
        output.append(text(message.value, 5));
    }
    if (output.size() < count) {
        check(false, scenario + ": timed out waiting for RFB bytes");
        return false;
    }
    return true;
}

bool expectRfb(AgentPeer& peer, const std::vector<std::uint8_t>& expected,
    const std::string& scenario) {
    std::string output;
    if (!readRfb(peer, expected.size(), output, scenario)) return false;
    const bool equal = std::memcmp(output.data(), expected.data(), expected.size()) == 0;
    check(equal, scenario + ": unexpected RFB bytes from the exec-unit");
    return equal;
}

struct StopObservation {
    bool noticed = false;
    bool succeeded = false;
    // RFB bytes that still arrived in DATA records after the stop request.
    std::size_t dataBytes = 0;
};

// After the stop request: in-flight DATA may still arrive, then exactly one
// operator NOTICE, one success terminal, and EOF with no further frame.
bool expectOperatorStop(AgentPeer& peer, const std::string& scenario,
    StopObservation* observation = NULL) {
    StopObservation seen;
    const Time end = deadline(12000);
    while (true) {
        Message message = peer.receive(remaining(end));
        if (message.eof) break;
        if (expired(end)) {
            check(false, scenario + ": exec-unit did not close after the stop");
            return false;
        }
        check(!seen.succeeded, scenario + ": a frame followed the terminal");
        if (message.type == kResult && message.value.size() >= 5
            && message.value[0] == kRelayData && !seen.noticed) {
            seen.dataBytes += message.value.size() - 5;
            continue;
        }
        if (message.type == kResult && message.value.size() >= 5
            && message.value[0] == kRelayNotice && !seen.noticed) {
            seen.noticed = text(message.value, 5) == kStoppedNotice;
            check(seen.noticed, scenario + ": stop did not report the operator NOTICE");
            continue;
        }
        if (message.type == kSuccess) {
            seen.succeeded = message.value.empty();
            check(seen.succeeded, scenario + ": success terminal carried data");
            continue;
        }
        check(false, scenario + ": unexpected frame after the stop: type "
            + std::to_string(message.type));
        return false;
    }
    check(seen.noticed && seen.succeeded, scenario + ": stop did not end with NOTICE and success");
    if (observation != NULL) *observation = seen;
    return seen.noticed && seen.succeeded;
}

// A real failure keeps its diagnostic text and the failure terminal.
bool expectFailure(AgentPeer& peer, const std::string& expectedText,
    const std::string& scenario) {
    bool diagnosed = false;
    bool terminal = false;
    const Time end = deadline(8000);
    while (true) {
        Message message = peer.receive(remaining(end));
        if (message.eof) break;
        if (expired(end)) {
            check(false, scenario + ": exec-unit did not close after the failure");
            return false;
        }
        check(!terminal, scenario + ": a frame followed the terminal");
        if (message.type == kError) {
            diagnosed = text(message.value).find(expectedText) != std::string::npos;
            check(diagnosed, scenario + ": failure text was '" + text(message.value) + "'");
        } else if (message.type == kFailure) {
            terminal = message.value.empty();
            check(terminal, scenario + ": failure terminal carried data");
        } else {
            check(false, scenario + ": unexpected frame while failing: type "
                + std::to_string(message.type));
            return false;
        }
    }
    check(diagnosed && terminal, scenario + ": failure was not reported as failed");
    return diagnosed && terminal;
}

// Connects and reaches the "ready" state: readiness byte, the vnc-protocol.md
// startup payload, the handling options and the first NOTICE.
bool startSession(AgentPeer& peer, const std::string& scenario) {
    check(peer.expectReadyByte(10000), scenario + ": no readiness byte from the exec-unit");
    std::vector<std::uint8_t> configuration;
    configuration.push_back(1);        // version
    configuration.push_back(3);        // input and clipboard enabled
    configuration.push_back(8);        // maximum frames per second
    configuration.push_back(0);        // reserved
    configuration.push_back(0x0d);     // listener port 5901, little-endian
    configuration.push_back(0x17);
    const std::vector<std::uint8_t> address = bytes("0.0.0.0");
    configuration.push_back(static_cast<std::uint8_t>(address.size()));
    configuration.push_back(0);
    configuration.insert(configuration.end(), address.begin(), address.end());
    check(peer.send(0x01, configuration), scenario + ": startup configuration was not sent");
    return expectOptions(peer, scenario)
        && expectNotice(peer, "Remote desktop ready (0.0.0.0:5901)", scenario);
}

// ATTACH, then the server-first RFB banner.
bool attachBanner(AgentPeer& peer, const std::string& scenario) {
    check(peer.send(kData, relay(kAttach, std::vector<std::uint8_t>())),
        scenario + ": ATTACH was not sent");
    return expectRfb(peer, bytes("RFB 003.008\n"), scenario);
}

struct Geometry {
    unsigned width = 0;
    unsigned height = 0;
};

// Completes the RFB 3.8 handshake as a viewer and selects Raw encoding.
bool attachViewer(AgentPeer& peer, Geometry& geometry, const std::string& scenario) {
    if (!attachBanner(peer, scenario)) return false;
    const std::vector<std::uint8_t> one = {1};
    check(peer.send(kData, relay(kRelayData, bytes("RFB 003.008\n"))),
        scenario + ": protocol version was not sent");
    if (!expectRfb(peer, {1, 1}, scenario)) return false;
    check(peer.send(kData, relay(kRelayData, one)), scenario + ": security type was not sent");
    if (!expectRfb(peer, {0, 0, 0, 0}, scenario)) return false;
    check(peer.send(kData, relay(kRelayData, one)), scenario + ": ClientInit was not sent");
    std::string init;
    if (!readRfb(peer, 24, init, scenario)) return false;
    const std::uint8_t* header = reinterpret_cast<const std::uint8_t*>(init.data());
    geometry.width = big16(header);
    geometry.height = big16(header + 2);
    const std::uint32_t nameLength = big32(header + 20);
    check(geometry.width != 0 && geometry.height != 0 && nameLength == 14,
        scenario + ": invalid ServerInit");
    if (nameLength > 4096) return false;
    if (!readRfb(peer, 24 + nameLength, init, scenario)) return false;
    check(init.compare(24, nameLength, "Remote desktop") == 0,
        scenario + ": unexpected ServerInit name");
    const std::vector<std::uint8_t> encodings = {2, 0, 0, 1, 0, 0, 0, 0};
    check(peer.send(kData, relay(kRelayData, encodings)), scenario + ": SetEncodings was not sent");
    return true;
}

std::vector<std::uint8_t> keyEvent(bool down, std::uint32_t keysym) {
    std::vector<std::uint8_t> event(8);
    event[0] = 4;
    event[1] = down ? 1 : 0;
    event[4] = static_cast<std::uint8_t>(keysym >> 24);
    event[5] = static_cast<std::uint8_t>(keysym >> 16);
    event[6] = static_cast<std::uint8_t>(keysym >> 8);
    event[7] = static_cast<std::uint8_t>(keysym);
    return event;
}

std::vector<std::uint8_t> pointerEvent(std::uint8_t mask, unsigned x, unsigned y) {
    std::vector<std::uint8_t> event(6);
    event[0] = 5;
    event[1] = mask;
    event[2] = static_cast<std::uint8_t>(x >> 8);
    event[3] = static_cast<std::uint8_t>(x);
    event[4] = static_cast<std::uint8_t>(y >> 8);
    event[5] = static_cast<std::uint8_t>(y);
    return event;
}

// A FramebufferUpdateRequest for the whole framebuffer, not incremental.
std::vector<std::uint8_t> updateRequest(const Geometry& geometry) {
    std::vector<std::uint8_t> request(10);
    request[0] = 3;
    request[6] = static_cast<std::uint8_t>(geometry.width >> 8);
    request[7] = static_cast<std::uint8_t>(geometry.width);
    request[8] = static_cast<std::uint8_t>(geometry.height >> 8);
    request[9] = static_cast<std::uint8_t>(geometry.height);
    return request;
}

// The first 16 RFB bytes of an update: its header and the first rectangle header.
bool expectFullFrameHeader(const std::uint8_t* update, const Geometry& geometry,
    const std::string& scenario) {
    const bool matches = update[0] == 0 && big16(update + 2) == 1 && big32(update + 12) == 0
        && big16(update + 8) == geometry.width && big16(update + 10) == geometry.height;
    check(matches, scenario + ": expected one raw full-framebuffer rectangle");
    return matches;
}

// Requests one non-incremental framebuffer update and reads it to the end.
bool requestUpdate(AgentPeer& peer, const Geometry& geometry, std::string& stream,
    const std::string& scenario) {
    check(peer.send(kData, relay(kRelayData, updateRequest(geometry))),
        scenario + ": framebuffer update was not requested");
    if (!readRfb(peer, 16, stream, scenario)) return false;
    if (!expectFullFrameHeader(reinterpret_cast<const std::uint8_t*>(stream.data()),
            geometry, scenario)) return false;
    const std::size_t pixels = static_cast<std::size_t>(geometry.width) * geometry.height;
    return readRfb(peer, 16 + pixels * 4, stream, scenario);
}

bool stopWithoutViewer(AgentPeer& peer, StateProbe&) {
    const std::string scenario = "stop-without-viewer";
    if (!startSession(peer, scenario)) return false;
    check(peer.send(kStop), scenario + ": stop request was not sent");
    return expectOperatorStop(peer, scenario);
}

bool stopDuringHandshake(AgentPeer& peer, StateProbe&) {
    const std::string scenario = "stop-during-handshake";
    if (!startSession(peer, scenario) || !attachBanner(peer, scenario)) return false;
    // The viewer never answers the banner; the stop still ends the session cleanly.
    check(peer.send(kStop), scenario + ": stop request was not sent");
    return expectOperatorStop(peer, scenario);
}

bool stopWithHeldInput(AgentPeer& peer, StateProbe& probe) {
    const std::string scenario = "stop-with-held-input";
    if (!startSession(peer, scenario)) return false;
    Geometry geometry;
    if (!attachViewer(peer, geometry, scenario)) return false;

    // Hold Shift and 'a' with button 1 down, as an operator mid-click would.
    check(peer.send(kData, relay(kRelayData, keyEvent(true, 0xffe1))),
        scenario + ": Shift press was not sent");
    check(peer.send(kData, relay(kRelayData, keyEvent(true, 0x61))),
        scenario + ": 'a' press was not sent");
    check(peer.send(kData, relay(kRelayData, pointerEvent(1, 100, 100))),
        scenario + ": pointer press was not sent");
    unsigned keys = 0;
    std::uint16_t mask = 0;
    check(waitState(probe, buttonHeld, keys, mask, 3000),
        scenario + ": X server did not report the injected button");

    std::string stream;
    if (!requestUpdate(peer, geometry, stream, scenario)) return false;
    check(peer.send(kStop), scenario + ": stop request was not sent");
    if (!expectOperatorStop(peer, scenario)) return false;

    // The session gave back everything it had pressed before reporting success.
    // A server keymap without these symbols leaves the keys unbindable and the
    // exec-unit ignores them; the button then alone proves that input is released.
    check(waitState(probe, nothingHeld, keys, mask, 3000),
        scenario + ": stop left input held on the X server (keys " + std::to_string(keys)
        + ", button mask " + std::to_string(mask) + ")");
    return true;
}

bool stopMidFrame(AgentPeer& peer, StateProbe&) {
    const std::string scenario = "stop-mid-frame";
    if (!startSession(peer, scenario)) return false;
    Geometry geometry;
    if (!attachViewer(peer, geometry, scenario)) return false;

    // Request the whole framebuffer, then read only into its first relay record.
    // A 3200x1080 frame spans many records, so the unread remainder keeps the
    // exec-unit blocked inside the frame while the stop request is delivered.
    check(peer.send(kData, relay(kRelayData, updateRequest(geometry))),
        scenario + ": framebuffer update was not requested");
    // Frame length, result TLV header, relay record header, then the update and
    // its first rectangle header.
    std::vector<std::uint8_t> lead;
    const std::size_t consumed = 4 + 5 + 5 + 16;
    if (!peer.readRaw(lead, consumed, 20000)) {
        check(false, scenario + ": no framebuffer update arrived");
        return false;
    }
    const std::uint32_t frameLength = little32(lead.data());
    const bool framed = lead[4] == kResult && little32(lead.data() + 5) == frameLength - 5
        && lead[9] == kRelayData && little32(lead.data() + 10) == frameLength - 10;
    check(framed, scenario + ": unexpected framing of the framebuffer update");
    if (!framed) return false;
    // The record must outlast a pipe buffer for the unread remainder to block.
    check(frameLength - (consumed - 4) > 65536,
        scenario + ": the first update record is not a full relay record");
    if (!expectFullFrameHeader(lead.data() + 14, geometry, scenario)) return false;

    check(peer.send(kStop), scenario + ": stop request was not sent");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // Finish the interrupted record so framed reading can resume. The stop has
    // been pending the whole time, so no further record can start: what follows
    // is one NOTICE, the success terminal and EOF.
    std::vector<std::uint8_t> rest;
    if (!peer.readRaw(rest, frameLength - (consumed - 4), 20000)) {
        check(false, scenario + ": the interrupted frame record never completed");
        return false;
    }
    StopObservation observation;
    if (!expectOperatorStop(peer, scenario, &observation)) return false;

    // With the 16 bytes read above, the update stopped short of the whole frame.
    const std::size_t pixels = static_cast<std::size_t>(geometry.width) * geometry.height;
    check(rest.size() + observation.dataBytes < pixels * 4 - 16,
        scenario + ": the stop did not interrupt the frame in flight");
    return true;
}

bool viewerErrorStillFails(AgentPeer& peer, StateProbe&) {
    const std::string scenario = "viewer-error-still-fails";
    if (!startSession(peer, scenario) || !attachBanner(peer, scenario)) return false;
    check(peer.send(kData, relay(kRelayData, bytes("RFB 003.009\n"))),
        scenario + ": unsupported viewer version was not sent");
    return expectFailure(peer, "The viewer protocol version is unsupported", scenario);
}

bool failureBeforeStopStillFails(AgentPeer& peer, StateProbe&) {
    const std::string scenario = "failure-before-stop-still-fails";
    if (!startSession(peer, scenario)) return false;
    // A relay record no viewer can produce, followed at once by the stop
    // request: an existing failure must not be reclassified as an operator stop.
    check(peer.send(kData, relay(9, std::vector<std::uint8_t>())),
        scenario + ": malformed relay record was not sent");
    check(peer.send(kStop), scenario + ": stop request was not sent");
    return expectFailure(peer, "The relay update is malformed", scenario);
}

typedef bool (*Scenario)(AgentPeer&, StateProbe&);

bool runScenario(const std::string& name, const std::string& library,
    const std::string& directory, const std::string& display, bool throughMain,
    Scenario scenario) {
    const std::string fifos = directory + "/" + name;
    if (::mkdir(fifos.c_str(), 0700) != 0) {
        check(false, name + ": could not create a FIFO directory");
        return false;
    }
    StateProbe probe;
    if (!probe.connectDisplay(display)) {
        check(false, name + ": could not open the fixture X display");
        return false;
    }
    unsigned keys = 1;
    std::uint16_t mask = 0x100;
    check(waitState(probe, nothingHeld, keys, mask, 3000),
        name + ": a previous scenario left input held on the X server");

    AgentPeer peer;
    Invocation invocation;
    if (!peer.create(fifos)) {
        check(false, name + ": could not create the agent FIFOs");
        return false;
    }
    if (!invocation.start(library, throughMain, peer)) {
        check(false, name + ": exec-unit did not load");
        return false;
    }
    const bool exercised = scenario(peer, probe);
    // The exec-unit advertises a 10 s cooperative stop time; it must return
    // well inside it, and unloading straight afterwards must be safe.
    const bool returned = invocation.awaitReturn(kAdvertisedStopMilliseconds + 2000);
    check(returned, name + ": exec-unit did not return after its terminal");
    if (!returned) {
        // Joining or unloading live library work would hang or fault this
        // process; leave it running and fail without unwinding.
        std::cerr << "HostStopCheck: " << name << " left its exec-unit running\n";
        std::quick_exit(1);
    }
    ::unlink(peer.execUnitReadPath());
    ::unlink(peer.execUnitWritePath());
    ::rmdir(fifos.c_str());
    return exercised;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: " << argv[0] << " <library> <fifo-directory>\n";
        return 2;
    }
    // A closed FIFO must not kill the fixture process.
    signal(SIGPIPE, SIG_IGN);
    const char* display = std::getenv("DISPLAY");
    if (display == NULL || display[0] != ':' || display[1] == '\0') {
        std::cerr << "DISPLAY must name a local X server, for example :91\n";
        return 2;
    }
    const std::string number(display + 1);
    for (std::string::const_iterator character = number.begin(); character != number.end();
        ++character) {
        if (*character < '0' || *character > '9') {
            std::cerr << "DISPLAY must name a local X server, for example :91\n";
            return 2;
        }
    }
    const std::string library = argv[1];
    const std::string directory = argv[2];

    // An X server resets itself when its last client leaves, and drops
    // connections that arrive during that reset. Staying connected for the
    // whole run keeps the fixture display stable between scenarios.
    StateProbe anchor;
    if (!anchor.connectDisplay(number)) {
        std::cerr << "HostStopCheck: could not keep the fixture X display open\n";
        return 1;
    }

    runScenario("stop-without-viewer", library, directory, number, false, stopWithoutViewer);
    runScenario("stop-during-handshake", library, directory, number, false,
        stopDuringHandshake);
    runScenario("stop-with-held-input", library, directory, number, false, stopWithHeldInput);
    runScenario("stop-mid-frame", library, directory, number, false, stopMidFrame);
    runScenario("viewer-error-still-fails", library, directory, number, false,
        viewerErrorStillFails);
    runScenario("failure-before-stop-still-fails", library, directory, number, false,
        failureBeforeStopStillFails);
    // Each scenario above loaded and unloaded its own copy; the last one takes
    // the legacy shellcode agent's path into the same library.
    runScenario("main-stop-without-viewer", library, directory, number, true,
        stopWithoutViewer);

    if (g_failed) {
        std::cerr << "HostStopCheck: " << g_checks << " checks, failures listed above\n";
        return 1;
    }
    if (g_checks < 60) {
        std::cerr << "HostStopCheck: only " << g_checks << " checks ran\n";
        return 1;
    }
    std::cout << "HostStopCheck: " << g_checks << " checks passed\n";
    return 0;
}
