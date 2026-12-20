// Session-discovery regression fixture for the Linux exec-unit.
//
// A beacon started outside the graphical session (service, SSH, cron) inherits
// neither DISPLAY nor XAUTHORITY, and display managers keep the session cookie
// outside ~/.Xauthority. This fixture loads the built library the way the
// legacy agent does (dlopen, then main()) from an environment that names at
// most one of them and with the display's cookie only where a display manager
// keeps it, then checks from the agent's side of the FIFOs that a viewer
// completes the RFB handshake on the expected display.

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

unsigned long g_checks = 0u;
bool g_failed = false;
const std::size_t kMaximumFrameBytes = 16u * 1024u * 1024u;
// Offset of the RFB ServerInit inside the viewer byte stream: the 12-byte
// banner, the two offered security types and the four-byte SecurityResult.
const std::size_t kServerInitOffset = 18u;

void check(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        g_failed = true;
        std::cerr << "FAIL: " << message << '\n';
    }
}

void fail(const std::string& message) {
    check(false, message);
}

bool writeAll(int descriptor, const void* data, std::size_t length) {
    const std::uint8_t* cursor = static_cast<const std::uint8_t*>(data);
    while (length != 0u) {
        const ssize_t written = ::write(descriptor, cursor, length);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        cursor += static_cast<std::size_t>(written);
        length -= static_cast<std::size_t>(written);
    }
    return true;
}

bool readReady(int descriptor, std::chrono::steady_clock::time_point deadline) {
    while (true) {
        const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;
        int wait = static_cast<int>(std::chrono::duration_cast<
            std::chrono::milliseconds>(deadline - now).count());
        if (wait > 100) wait = 100;
        if (wait < 1) wait = 1;
        pollfd state = {descriptor, POLLIN, 0};
        const int ready = ::poll(&state, 1, wait);
        if (ready < 0 && errno == EINTR) continue;
        return ready > 0;
    }
}

bool readExact(int descriptor, void* data, std::size_t length,
    unsigned int timeoutMilliseconds) {
    std::uint8_t* cursor = static_cast<std::uint8_t*>(data);
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMilliseconds);
    while (length != 0u) {
        if (!readReady(descriptor, deadline)) return false;
        const ssize_t received = ::read(descriptor, cursor, length);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) return false;
        cursor += static_cast<std::size_t>(received);
        length -= static_cast<std::size_t>(received);
    }
    return true;
}

std::uint32_t little32(const std::uint8_t* value) {
    return static_cast<std::uint32_t>(value[0])
        | (static_cast<std::uint32_t>(value[1]) << 8)
        | (static_cast<std::uint32_t>(value[2]) << 16)
        | (static_cast<std::uint32_t>(value[3]) << 24);
}

std::uint16_t big16(const std::uint8_t* value) {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(value[0]) << 8)
        | value[1]);
}

std::uint32_t big32(const std::uint8_t* value) {
    return (static_cast<std::uint32_t>(value[0]) << 24)
        | (static_cast<std::uint32_t>(value[1]) << 16)
        | (static_cast<std::uint32_t>(value[2]) << 8)
        | value[3];
}

bool parseUnsigned(const char* text, unsigned long maximum, unsigned long& output) {
    if (text == NULL || *text == '\0') return false;
    unsigned long value = 0u;
    for (const char* cursor = text; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') return false;
        const unsigned long digit = static_cast<unsigned long>(*cursor - '0');
        if (value > (maximum - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    output = value;
    return true;
}

struct Message {
    Message() : type(0u), parent(false), closed(false) {}
    std::uint8_t type;
    bool parent;
    // True when no frame arrived: the FIFO closed or the wait ran out.
    bool closed;
    std::vector<std::uint8_t> value;
};

// The agent's end of the two FIFOs, framed like the Rust agent frames them:
// a four-byte little-endian length, then one TLV.
class AgentPeer {
public:
    AgentPeer() : toExecUnit_(-1), fromExecUnit_(-1) {}
    ~AgentPeer() { destroy(); }
    bool create(const std::string& directory);
    const char* readPath() const { return readPath_.c_str(); }
    const char* writePath() const { return writePath_.c_str(); }
    bool waitSync(unsigned int timeoutMilliseconds);
    bool send(std::uint8_t type, const std::vector<std::uint8_t>& value);
    Message receive(unsigned int timeoutMilliseconds);
    void destroy();

private:
    std::string readPath_;
    std::string writePath_;
    int toExecUnit_;
    int fromExecUnit_;
};

bool AgentPeer::create(const std::string& directory) {
    readPath_ = directory + "/agent-to-exec-unit";
    writePath_ = directory + "/exec-unit-to-agent";
    ::unlink(readPath_.c_str());
    ::unlink(writePath_.c_str());
    if (::mkfifo(readPath_.c_str(), 0600) != 0
        || ::mkfifo(writePath_.c_str(), 0600) != 0) return false;
    // Both ends are opened O_RDWR, as the Rust agent does, so neither open
    // blocks and an end without a writer does not report EOF.
    toExecUnit_ = ::open(readPath_.c_str(), O_RDWR | O_CLOEXEC);
    fromExecUnit_ = ::open(writePath_.c_str(), O_RDWR | O_CLOEXEC);
    return toExecUnit_ >= 0 && fromExecUnit_ >= 0;
}

bool AgentPeer::waitSync(unsigned int timeoutMilliseconds) {
    std::uint8_t sync = 0xffu;
    if (!readExact(fromExecUnit_, &sync, 1u, timeoutMilliseconds)) return false;
    return sync == 0u;
}

bool AgentPeer::send(std::uint8_t type, const std::vector<std::uint8_t>& value) {
    if (toExecUnit_ < 0 || value.size() > kMaximumFrameBytes - 9u) return false;
    std::vector<std::uint8_t> frame;
    const std::uint32_t length = static_cast<std::uint32_t>(value.size() + 5u);
    for (int index = 0; index < 4; ++index)
        frame.push_back(static_cast<std::uint8_t>(length >> (8 * index)));
    frame.push_back(type);
    for (int index = 0; index < 4; ++index)
        frame.push_back(static_cast<std::uint8_t>(value.size() >> (8 * index)));
    frame.insert(frame.end(), value.begin(), value.end());
    return writeAll(toExecUnit_, frame.data(), frame.size());
}

Message AgentPeer::receive(unsigned int timeoutMilliseconds) {
    Message message;
    std::uint8_t prefix[4];
    if (fromExecUnit_ < 0
        || !readExact(fromExecUnit_, prefix, sizeof(prefix), timeoutMilliseconds)) {
        message.closed = true;
        return message;
    }
    const std::uint32_t length = little32(prefix);
    if (length < 5u || length > kMaximumFrameBytes) {
        message.closed = true;
        return message;
    }
    std::vector<std::uint8_t> frame(length);
    if (!readExact(fromExecUnit_, frame.data(), frame.size(), timeoutMilliseconds)
        || little32(frame.data() + 1u) != length - 5u) {
        message.closed = true;
        return message;
    }
    message.type = static_cast<std::uint8_t>(frame[0] & 0x7fu);
    message.parent = (frame[0] & 0x80u) != 0u;
    message.value.assign(frame.begin() + 5, frame.end());
    return message;
}

void AgentPeer::destroy() {
    if (toExecUnit_ >= 0) ::close(toExecUnit_);
    if (fromExecUnit_ >= 0) ::close(fromExecUnit_);
    toExecUnit_ = -1;
    fromExecUnit_ = -1;
    if (!readPath_.empty()) ::unlink(readPath_.c_str());
    if (!writePath_.empty()) ::unlink(writePath_.c_str());
}

typedef int (*MainFunction)(int, char**, char**);

// One exec-unit invocation through the legacy agent's entry point. A failed
// scenario exits the process without joining: the thread keeps its own copies
// of the FIFO paths for the life of the process.
class Invocation {
public:
    Invocation() : library_(NULL), mainFunction_(NULL) {}
    bool start(const std::string& library, const AgentPeer& peer);
    void stop() {
        if (thread_.joinable()) thread_.join();
    }

private:
    static void enter(MainFunction mainFunction, std::string* readPath,
        std::string* writePath) {
        char program[] = "listener";
        char* argv[4] = {program, &(*readPath)[0], &(*writePath)[0], NULL};
        char* envp[1] = {NULL};
        (void)mainFunction(3, argv, envp);
    }

    void* library_;
    MainFunction mainFunction_;
    std::thread thread_;
};

bool Invocation::start(const std::string& library, const AgentPeer& peer) {
    library_ = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (library_ == NULL) {
        std::cerr << "dlopen failed: " << dlerror() << '\n';
        return false;
    }
    mainFunction_ = reinterpret_cast<MainFunction>(dlsym(library_, "main"));
    if (mainFunction_ == NULL) {
        std::cerr << "dlsym(main) failed: " << dlerror() << '\n';
        return false;
    }
    thread_ = std::thread(&Invocation::enter, mainFunction_,
        new std::string(peer.readPath()), new std::string(peer.writePath()));
    return true;
}

std::vector<std::uint8_t> relayRecord(std::uint8_t type, const char* payload,
    std::size_t length) {
    std::vector<std::uint8_t> record(5u, 0u);
    record[0] = type;
    for (int index = 0; index < 4; ++index)
        record[1u + static_cast<std::size_t>(index)] =
            static_cast<std::uint8_t>(length >> (8 * index));
    if (length != 0u) record.insert(record.end(), payload, payload + length);
    return record;
}

void appendRecord(std::vector<std::uint8_t>& update, std::uint8_t type,
    const char* payload, std::size_t length) {
    const std::vector<std::uint8_t> record = relayRecord(type, payload, length);
    update.insert(update.end(), record.begin(), record.end());
}

struct Size {
    Size() : width(0u), height(0u) {}
    unsigned int width;
    unsigned int height;
};

// Completes one viewer handshake, reads the offered framebuffer size and ends
// the session the way a Job Stop does. A failure leaves the invocation behind
// without joining its thread; the caller must then exit at once.
bool attachViewer(const std::string& library, const std::string& directory,
    const std::string& name, Size& size) {
    AgentPeer peer;
    if (!peer.create(directory)) {
        fail(name + ": the FIFO pair was not created");
        return false;
    }
    Invocation invocation;
    if (!invocation.start(library, peer)) {
        fail(name + ": the exec-unit was not loaded through main()");
        return false;
    }
    check(peer.waitSync(5000u), name + ": the exec-unit did not announce its transport");

    // VncCommandConfiguration.toPayload(): version, flags, maxFps, reserved,
    // port, address length, address.
    std::vector<std::uint8_t> configuration;
    const char address[] = "0.0.0.0";
    configuration.push_back(1u);
    configuration.push_back(0x03u);
    configuration.push_back(8u);
    configuration.push_back(0u);
    configuration.push_back(0x0eu); // 5902
    configuration.push_back(0x17u);
    configuration.push_back(static_cast<std::uint8_t>(sizeof(address) - 1u));
    configuration.push_back(0u);
    configuration.insert(configuration.end(), address, address + sizeof(address) - 1u);
    check(peer.send(0x01u, configuration), name + ": the configuration was not sent");

    // Ongoing results, relay in blocks and the stop timeout come first.
    for (unsigned int index = 0u; index < 3u; ++index) {
        const Message options = peer.receive(5000u);
        check(options.type == 0x31u && options.parent && !options.closed,
            name + ": handling option " + std::to_string(index + 1u) + " was not sent");
    }
    const Message ready = peer.receive(5000u);
    check(ready.type == 0x30u && !ready.closed && ready.value.size() >= 5u
        && ready.value[0] == 4u
        && std::string(ready.value.begin() + 5, ready.value.end())
            == "Remote desktop ready (0.0.0.0:5902)",
        name + ": the readiness notice was not sent");

    std::vector<std::uint8_t> update;
    appendRecord(update, 1, NULL, 0u);
    appendRecord(update, 2, "RFB 003.008\n", 12u);
    check(peer.send(0x39u, update), name + ": ATTACH was not sent");

    static const std::uint8_t banner[12] = {
        'R', 'F', 'B', ' ', '0', '0', '3', '.', '0', '0', '8', '\n'
    };
    std::vector<std::uint8_t> stream;
    std::string error;
    bool selected = false;
    bool stopped = false;
    bool final = false;
    bool success = false;
    for (unsigned int round = 0u; round < 64u && !final; ++round) {
        const Message message = peer.receive(20000u);
        if (message.closed) {
            fail(name + ": the relay stopped before the handshake completed");
            break;
        }
        if (message.type == 0x32u) {
            error.assign(message.value.begin(), message.value.end());
        } else if (message.type == 0x33u) {
            final = true;
            success = true;
        } else if (message.type == 0x34u) {
            final = true;
        } else if (message.type == 0x30u) {
            for (std::size_t cursor = 0u; cursor + 5u <= message.value.size();) {
                const std::uint32_t length = little32(message.value.data() + cursor + 1u);
                if (length > message.value.size() - cursor - 5u) break;
                if (message.value[cursor] == 2u)
                    stream.insert(stream.end(), message.value.begin() + cursor + 5u,
                        message.value.begin() + cursor + 5u + length);
                cursor += 5u + length;
            }
            if (!selected && stream.size() >= sizeof(banner)) {
                check(std::memcmp(stream.data(), banner, sizeof(banner)) == 0,
                    name + ": the RFB banner was not relayed");
                selected = true;
                // Security type None, then ClientInit (shared).
                update.clear();
                appendRecord(update, 2, "\x01\x01", 2u);
                check(peer.send(0x39u, update), name + ": the security selection was not sent");
            } else if (!stopped && stream.size() >= kServerInitOffset + 24u) {
                const std::uint32_t nameLength =
                    big32(stream.data() + kServerInitOffset + 20u);
                if (stream.size() >= kServerInitOffset + 24u + nameLength) {
                    size.width = big16(stream.data() + kServerInitOffset);
                    size.height = big16(stream.data() + kServerInitOffset + 2u);
                    stopped = true;
                    update.clear();
                    appendRecord(update, 5, NULL, 0u);
                    check(peer.send(0x39u, update), name + ": SHUTDOWN was not sent");
                }
            }
        }
    }
    check(error.empty(), name + ": unexpected error text: " + error);
    check(stopped, name + ": no ServerInit reached the viewer");
    check(final, name + ": no terminal status arrived");
    check(success, name + ": the session did not end with success");
    check(size.width != 0u && size.height != 0u, name + ": the framebuffer size is zero");
    if (!final) return false;
    invocation.stop();
    return stopped && success && error.empty();
}

// Writes the binary authority record a display manager would keep: FamilyLocal,
// this host, the display number, MIT-MAGIC-COOKIE-1 and a fixed test cookie.
int writeAuthority(const std::string& path, const std::string& display) {
    char hostname[256] = {};
    if (gethostname(hostname, sizeof(hostname) - 1u) != 0) return 1;
    const std::string host(hostname);
    const std::string method = "MIT-MAGIC-COOKIE-1";
    std::vector<std::uint8_t> record;
    const std::string fields[3] = {host, display, method};
    record.push_back(1u); // FamilyLocal (256), big-endian
    record.push_back(0u);
    for (unsigned int field = 0u; field < 3u; ++field) {
        record.push_back(static_cast<std::uint8_t>(fields[field].size() >> 8));
        record.push_back(static_cast<std::uint8_t>(fields[field].size()));
        record.insert(record.end(), fields[field].begin(), fields[field].end());
    }
    record.push_back(0u);
    record.push_back(16u);
    for (unsigned int index = 0u; index < 16u; ++index)
        record.push_back(static_cast<std::uint8_t>(0x31u + index));
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (descriptor < 0) return 1;
    const bool written = writeAll(descriptor, record.data(), record.size());
    ::close(descriptor);
    return written ? 0 : 1;
}

// Re-executes this program as a same-user process that only sits in a
// graphical session, so /proc/<pid>/environ names its display and authority.
pid_t startReference(const std::string& authority, const std::string& display) {
    const pid_t child = ::fork();
    if (child != 0) return child;
    std::string displayEntry = "DISPLAY=" + display;
    std::string authorityEntry = "XAUTHORITY=" + authority;
    char* environment[3] = {&displayEntry[0], &authorityEntry[0], NULL};
    char self[] = "/proc/self/exe";
    char program[] = "display-discovery-check";
    char mode[] = "reference";
    char* arguments[3] = {program, mode, NULL};
    (void)::execve(self, arguments, environment);
    ::_exit(127);
    return -1;
}

bool lowerDisplayExists(unsigned long display) {
    DIR* directory = opendir("/tmp/.X11-unix");
    if (directory == NULL) return false;
    bool found = false;
    while (!found) {
        errno = 0;
        const struct dirent* entry = readdir(directory);
        if (entry == NULL) break;
        unsigned long number = 0u;
        if (entry->d_name[0] == 'X'
            && parseUnsigned(entry->d_name + 1, 65535u, number) && number < display)
            found = true;
    }
    closedir(directory);
    return found;
}

int runAttach(int argc, char** argv) {
    const std::string library = argv[2];
    const std::string directory = argv[3];
    const std::string expectation = argv[6];
    unsigned long expectedWidth = 0u;
    unsigned long expectedHeight = 0u;
    unsigned long protectedDisplay = 0u;
    if (!parseUnsigned(argv[4], 65535u, expectedWidth)
        || !parseUnsigned(argv[5], 65535u, expectedHeight)
        || !parseUnsigned(argv[7], 65535u, protectedDisplay)
        || (expectation != "exact" && expectation != "other" && expectation != "lowest")) {
        std::cerr << "DisplayDiscoveryCheck: invalid attach arguments\n";
        return 2;
    }
    pid_t reference = -1;
    if (argc == 10) reference = startReference(argv[8], argv[9]);
    else if (argc != 8) {
        std::cerr << "DisplayDiscoveryCheck: invalid attach arguments\n";
        return 2;
    }

    Size size;
    const bool attached = attachViewer(library, directory, expectation, size);
    if (reference > 0) {
        (void)::kill(reference, SIGTERM);
        int status = 0;
        while (::waitpid(reference, &status, 0) < 0 && errno == EINTR) { }
    }
    if (!attached) {
        std::cerr << "DisplayDiscoveryCheck: the '" << expectation
            << "' scenario failed before its geometry check\n";
        return 1;
    }
    const std::string captured = std::to_string(size.width) + "x" + std::to_string(size.height);
    const std::string expected = std::to_string(expectedWidth) + "x" + std::to_string(expectedHeight);
    const bool matches = size.width == expectedWidth && size.height == expectedHeight;
    if (expectation == "exact") {
        check(matches, "the protected display was not captured with its cookie: got " + captured);
    } else if (expectation == "other") {
        check(!matches, "the protected display was captured without its cookie: got " + captured);
    } else if (lowerDisplayExists(protectedDisplay)) {
        // Another local display with a lower number may legitimately rank first
        // on a development host; the strict order is asserted in the build.
        std::cout << "DisplayDiscoveryCheck: note, a lower-numbered local display exists; captured "
            << captured << ", expected " << expected << " only when none does\n";
    } else {
        check(matches, "the discovered display was not the lowest protected one: got " + captured);
    }

    if (g_failed) {
        std::cerr << "DisplayDiscoveryCheck: " << g_checks << " checks, failures listed above\n";
        return 1;
    }
    if (g_checks < 12u) {
        std::cerr << "DisplayDiscoveryCheck: only " << g_checks << " checks ran\n";
        return 1;
    }
    std::cout << "DisplayDiscoveryCheck: " << g_checks << " checks passed (" << expectation
        << ", captured " << captured << ")\n";
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    // A closed FIFO must not kill the fixture process.
    signal(SIGPIPE, SIG_IGN);
    if (argc == 2 && std::strcmp(argv[1], "reference") == 0) {
        for (;;) pause();
    }
    if (argc == 4 && std::strcmp(argv[1], "write-authority") == 0)
        return writeAuthority(argv[2], argv[3]);
    if (argc >= 8 && std::strcmp(argv[1], "attach") == 0) return runAttach(argc, argv);
    std::cerr << "usage: " << argv[0] << " write-authority <file> <display>\n"
        << "       " << argv[0] << " attach <library> <fifo-directory> <width> <height>"
            " <exact|other|lowest> <protected-display> [<reference-authority> <reference-display>]\n";
    return 2;
}
