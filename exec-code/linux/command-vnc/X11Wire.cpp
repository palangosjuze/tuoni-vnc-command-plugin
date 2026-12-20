#include "X11Wire.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pwd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#include <utility>

namespace {
const int kIoTimeoutMilliseconds = 3000;
const std::size_t kMaximumAuthorityBytes = 4u * 1024u * 1024u;
const std::size_t kMaximumAsyncBytes = 1024u * 1024u;
const std::size_t kMaximumQueuedEvents = 64u;
const std::size_t kMaximumPixels = 33554432u;
// Session discovery bounds: the inherited display stays first, and a beacon
// without one searches this user's graphical session for at most this many
// display/authority attempts, candidates, files, processes and milliseconds.
const unsigned int kMaximumSessionAttempts = 16u;
const unsigned int kMaximumSessionCandidates = 8u;
const std::size_t kMaximumSessionAuthorities = 8u;
const unsigned int kMaximumSessionProcesses = 256u;
const unsigned int kMaximumSessionSockets = 64u;
const std::size_t kMaximumProcessEnvironmentBytes = 128u * 1024u;
const int kSessionSearchMilliseconds = 8000;

std::uint16_t little16(const std::uint8_t* value) {
    return static_cast<std::uint16_t>(value[0])
        | (static_cast<std::uint16_t>(value[1]) << 8);
}

std::uint32_t little32(const std::uint8_t* value) {
    return static_cast<std::uint32_t>(value[0])
        | (static_cast<std::uint32_t>(value[1]) << 8)
        | (static_cast<std::uint32_t>(value[2]) << 16)
        | (static_cast<std::uint32_t>(value[3]) << 24);
}

std::uint16_t big16(const std::uint8_t* value) {
    return (static_cast<std::uint16_t>(value[0]) << 8)
        | static_cast<std::uint16_t>(value[1]);
}

void setLittle16(std::uint8_t* output, std::uint16_t value) {
    output[0] = static_cast<std::uint8_t>(value);
    output[1] = static_cast<std::uint8_t>(value >> 8);
}

void setLittle32(std::uint8_t* output, std::uint32_t value) {
    output[0] = static_cast<std::uint8_t>(value);
    output[1] = static_cast<std::uint8_t>(value >> 8);
    output[2] = static_cast<std::uint8_t>(value >> 16);
    output[3] = static_cast<std::uint8_t>(value >> 24);
}

std::size_t padded4(std::size_t length) {
    return (length + 3u) & ~static_cast<std::size_t>(3u);
}

bool contiguous(std::uint32_t mask) {
    if (mask == 0) return false;
    while ((mask & 1u) == 0) mask >>= 1;
    return (mask & (mask + 1u)) == 0;
}

bool parseNumber(const std::string& text, unsigned long maximum,
    unsigned long& output) {
    if (text.empty()) return false;
    unsigned long value = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] < '0' || text[index] > '9') return false;
        const unsigned long digit = static_cast<unsigned long>(text[index] - '0');
        if (value > (maximum - digit) / 10u) return false;
        value = value * 10u + digit;
    }
    output = value;
    return true;
}

bool boundedCString(const char* text, std::size_t maximum,
    std::size_t& length) {
    if (text == NULL) return false;
    length = 0u;
    while (length <= maximum && text[length] != '\0') ++length;
    return length <= maximum;
}

struct DisplayTarget {
    bool local;
    unsigned long display;
    unsigned long screen;
    std::string displayText;
    std::string host;
};

bool parseDisplayValue(const std::string& value, DisplayTarget& target) {
    if (value.empty()) return false;
    const std::size_t colon = value.rfind(':');
    if (colon == std::string::npos || colon + 1u >= value.size()) return false;
    std::string tail = value.substr(colon + 1u);
    const std::size_t dot = tail.find('.');
    const std::string display = dot == std::string::npos ? tail : tail.substr(0, dot);
    const std::string screen = dot == std::string::npos ? "0" : tail.substr(dot + 1u);
    if (dot != std::string::npos && screen.find('.') != std::string::npos) return false;
    if (!parseNumber(display, 65535u, target.display)
        || !parseNumber(screen, 255u, target.screen)) return false;
    target.displayText = display;
    target.host = value.substr(0, colon);
    if (target.host.size() >= 2u && target.host[0] == '['
        && target.host[target.host.size() - 1u] == ']') {
        target.host = target.host.substr(1u, target.host.size() - 2u);
    }
    const std::string suffix = "/unix";
    target.local = target.host.empty() || target.host == "unix"
        || (target.host.size() >= suffix.size()
            && target.host.compare(target.host.size() - suffix.size(),
                suffix.size(), suffix) == 0);
    char hostname[256]{};
    if (!target.local && target.host.find('/') == std::string::npos
        && gethostname(hostname, sizeof(hostname) - 1u) == 0
        && target.host == hostname) target.local = true;
    if (!target.local) {
        const std::size_t protocol = target.host.find('/');
        if (protocol != std::string::npos) {
            if (target.host.substr(0, protocol) != "tcp") return false;
            target.host = target.host.substr(protocol + 1u);
            if (gethostname(hostname, sizeof(hostname) - 1u) == 0
                && target.host == hostname) target.host = "localhost";
        }
    }
    // ":0", "unix:0", "host/unix:0" and the local hostname all name the local
    // server; one spelling keeps discovered candidates comparable.
    if (target.local) target.host.clear();
    return !target.host.empty() || target.local;
}

bool parseDisplay(DisplayTarget& target) {
    const char* variable = std::getenv("DISPLAY");
    if (variable == NULL || *variable == '\0') return false;
    std::size_t variableLength = 0u;
    if (!boundedCString(variable, 1024u, variableLength)) return false;
    return parseDisplayValue(std::string(variable, variableLength), target);
}

bool sameDisplay(const DisplayTarget& left, const DisplayTarget& right) {
    return left.local == right.local && left.display == right.display
        && left.screen == right.screen && left.host == right.host;
}

bool numericName(const char* text, unsigned long maximum, unsigned long& output) {
    if (text == NULL || *text == '\0') return false;
    return parseNumber(std::string(text), maximum, output);
}

bool configureDescriptor(int descriptor) {
    const int status = fcntl(descriptor, F_GETFL, 0);
    if (status < 0 || fcntl(descriptor, F_SETFL, status | O_NONBLOCK) < 0)
        return false;
    const int descriptorFlags = fcntl(descriptor, F_GETFD, 0);
    return descriptorFlags >= 0
        && fcntl(descriptor, F_SETFD, descriptorFlags | FD_CLOEXEC) == 0;
}

bool connectionCancelled(const void* state, X11Wire::CancellationCheck check) {
    return check != NULL && check(state);
}

bool finishConnect(int descriptor, const sockaddr* address, socklen_t length,
    const void* cancellationState, X11Wire::CancellationCheck cancellationCheck,
    bool& wasCancelled) {
    if (connectionCancelled(cancellationState, cancellationCheck)) {
        wasCancelled = true;
        return false;
    }
    if (!configureDescriptor(descriptor)) return false;
    if (::connect(descriptor, address, length) == 0) return true;
    if (errno != EINPROGRESS && errno != EINTR && errno != EAGAIN
        && errno != EALREADY) return false;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now()
            + std::chrono::milliseconds(kIoTimeoutMilliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
        if (connectionCancelled(cancellationState, cancellationCheck)) {
            wasCancelled = true;
            return false;
        }
        pollfd state = {descriptor, POLLOUT, 0};
        int ready = poll(&state, 1, 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) continue;
        if ((state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;
        int failure = 0;
        socklen_t failureLength = sizeof(failure);
        return getsockopt(descriptor, SOL_SOCKET, SO_ERROR,
            &failure, &failureLength) == 0 && failure == 0;
    }
    return false;
}

int connectUnix(unsigned long display, const void* cancellationState,
    X11Wire::CancellationCheck cancellationCheck, bool& wasCancelled) {
    const std::string path = "/tmp/.X11-unix/X" + std::to_string(display);
    sockaddr_un extent{};
    if (path.size() + 1u > sizeof(extent.sun_path)) return -1;
    for (int abstract = 0; abstract < 2; ++abstract) {
        int descriptor = socket(AF_UNIX, SOCK_STREAM, 0);
        if (descriptor < 0) return -1;
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        socklen_t length = 0;
        if (abstract == 0) {
            std::memcpy(address.sun_path, path.c_str(), path.size() + 1u);
            length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path)
                + path.size() + 1u);
        } else {
            address.sun_path[0] = '\0';
            std::memcpy(address.sun_path + 1, path.data(), path.size());
            length = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path)
                + path.size() + 1u);
        }
        if (finishConnect(descriptor,
                reinterpret_cast<const sockaddr*>(&address), length,
                cancellationState, cancellationCheck, wasCancelled))
            return descriptor;
        (void)::close(descriptor);
    }
    return -1;
}

int connectTcp(const DisplayTarget& target, int& family,
    std::vector<std::uint8_t>& addressBytes, const void* cancellationState,
    X11Wire::CancellationCheck cancellationCheck, bool& wasCancelled) {
    if (target.display > 59535u) return -1;
    const std::uint16_t port = htons(static_cast<std::uint16_t>(
        6000u + target.display));
    sockaddr_storage addresses[2]{};
    socklen_t lengths[2]{};
    int count = 0;
    sockaddr_in ipv4{};
    ipv4.sin_family = AF_INET;
    ipv4.sin_port = port;
    sockaddr_in6 ipv6{};
    ipv6.sin6_family = AF_INET6;
    ipv6.sin6_port = port;
    if (target.host == "localhost") {
        (void)inet_pton(AF_INET, "127.0.0.1", &ipv4.sin_addr);
        std::memcpy(&addresses[count], &ipv4, sizeof(ipv4));
        lengths[count++] = sizeof(ipv4);
        (void)inet_pton(AF_INET6, "::1", &ipv6.sin6_addr);
        std::memcpy(&addresses[count], &ipv6, sizeof(ipv6));
        lengths[count++] = sizeof(ipv6);
    } else if (inet_pton(AF_INET, target.host.c_str(), &ipv4.sin_addr) == 1) {
        std::memcpy(&addresses[count], &ipv4, sizeof(ipv4));
        lengths[count++] = sizeof(ipv4);
    } else if (inet_pton(AF_INET6, target.host.c_str(), &ipv6.sin6_addr) == 1) {
        std::memcpy(&addresses[count], &ipv6, sizeof(ipv6));
        lengths[count++] = sizeof(ipv6);
    }
    for (int index = 0; index < count; ++index) {
        const sockaddr* address = reinterpret_cast<const sockaddr*>(&addresses[index]);
        int candidate = socket(address->sa_family, SOCK_STREAM, 0);
        if (candidate < 0) continue;
        if (finishConnect(candidate, address, lengths[index], cancellationState,
                cancellationCheck, wasCancelled)) {
            family = address->sa_family;
            if (family == AF_INET) {
                const sockaddr_in* selected =
                    reinterpret_cast<const sockaddr_in*>(address);
                const std::uint8_t* bytes =
                    reinterpret_cast<const std::uint8_t*>(&selected->sin_addr);
                addressBytes.assign(bytes, bytes + 4u);
            } else {
                const sockaddr_in6* selected =
                    reinterpret_cast<const sockaddr_in6*>(address);
                const std::uint8_t* bytes =
                    reinterpret_cast<const std::uint8_t*>(&selected->sin6_addr);
                addressBytes.assign(bytes, bytes + 16u);
            }
            return candidate;
        }
        (void)::close(candidate);
    }
    return -1;
}

// The authority file an inherited session names: XAUTHORITY, else the home
// directory's .Xauthority. Empty when neither can be determined.
void inheritedAuthorityPath(std::string& path) {
    path.clear();
    const char* configured = std::getenv("XAUTHORITY");
    if (configured != NULL && *configured != '\0') {
        std::size_t configuredLength = 0u;
        if (boundedCString(configured, 4096u, configuredLength))
            path.assign(configured, configuredLength);
        return;
    }
    const char* homeDirectory = std::getenv("HOME");
    if (homeDirectory != NULL && *homeDirectory != '\0') {
        std::size_t homeLength = 0u;
        if (!boundedCString(homeDirectory, 4096u, homeLength)) return;
        path.assign(homeDirectory, homeLength);
    } else {
        char accountBuffer[16384];
        passwd account{};
        passwd* result = NULL;
        if (getpwuid_r(geteuid(), &account, accountBuffer,
                sizeof(accountBuffer), &result) != 0 || result == NULL
            || result->pw_dir == NULL || *result->pw_dir == '\0') return;
        std::size_t directoryLength = 0u;
        if (!boundedCString(result->pw_dir, 4096u, directoryLength)) return;
        path.assign(result->pw_dir, directoryLength);
    }
    path += "/.Xauthority";
    if (path.size() > 4096u) path.clear();
}

// Reads one authority file; a missing or unusable file yields no records.
bool readAuthorityPath(const std::string& path,
    std::vector<std::uint8_t>& contents) {
    contents.clear();
    if (path.empty() || path.size() > 4096u) return false;
    int descriptor = open(path.c_str(), O_RDONLY | O_NONBLOCK);
    if (descriptor < 0) return false;
    const int flags = fcntl(descriptor, F_GETFD, 0);
    if (flags < 0 || fcntl(descriptor, F_SETFD, flags | FD_CLOEXEC) != 0) {
        (void)::close(descriptor);
        return false;
    }
    struct stat state{};
    if (fstat(descriptor, &state) != 0 || !S_ISREG(state.st_mode)
        || state.st_size < 0
        || static_cast<std::uint64_t>(state.st_size) > kMaximumAuthorityBytes) {
        (void)::close(descriptor);
        return false;
    }
    contents.reserve(static_cast<std::size_t>(state.st_size));
    std::uint8_t buffer[4096];
    bool complete = true;
    while (true) {
        const ssize_t received = read(descriptor, buffer, sizeof(buffer));
        if (received < 0 && errno == EINTR) continue;
        if (received < 0) { complete = false; break; }
        if (received == 0) break;
        if (contents.size() > kMaximumAuthorityBytes
            - static_cast<std::size_t>(received)) {
            complete = false;
            break;
        }
        contents.insert(contents.end(), buffer, buffer + received);
    }
    (void)::close(descriptor);
    return complete;
}

bool takeAuthorityField(const std::vector<std::uint8_t>& input,
    std::size_t& offset, const std::uint8_t*& data, std::size_t& length) {
    if (offset > input.size() || input.size() - offset < 2u) return false;
    length = big16(input.data() + offset);
    offset += 2u;
    if (length > input.size() - offset) return false;
    data = input.data() + offset;
    offset += length;
    return true;
}

bool same(const std::uint8_t* value, std::size_t length,
    const void* expected, std::size_t expectedLength) {
    return length == expectedLength
        && (length == 0 || std::memcmp(value, expected, length) == 0);
}

int authorityScore(std::uint16_t family, const std::uint8_t* address,
    std::size_t addressLength, bool local, const std::string& host,
    int peerFamily, const std::vector<std::uint8_t>& peerAddress) {
    if (family == 0xffffu) return 5;
    char hostname[256]{};
    const bool haveHostname = gethostname(hostname, sizeof(hostname) - 1u) == 0;
    if (local && family == 256u) {
        if (addressLength == 0) return 30;
        return haveHostname && same(address, addressLength,
            hostname, std::strlen(hostname)) ? 40 : 20;
    }
    if (!local && peerFamily == AF_INET && family == 0u)
        return same(address, addressLength, peerAddress.data(), peerAddress.size())
            ? 50 : 10;
    if (!local && peerFamily == AF_INET6 && family == 6u)
        return same(address, addressLength, peerAddress.data(), peerAddress.size())
            ? 50 : 10;
    if (!local && family == 256u && (host == "localhost" || host == "127.0.0.1"))
        return haveHostname && same(address, addressLength,
            hostname, std::strlen(hostname)) ? 35 : 15;
    return -1;
}

void findAuthority(bool local, const std::string& host,
    const std::string& displayNumber, int peerFamily,
    const std::vector<std::uint8_t>& peerAddress,
    const std::string& authority,
    std::vector<std::uint8_t>& name, std::vector<std::uint8_t>& data) {
    std::vector<std::uint8_t> input;
    if (!readAuthorityPath(authority, input)) return;
    static const char method[] = "MIT-MAGIC-COOKIE-1";
    int bestScore = -1;
    std::size_t offset = 0;
    while (offset < input.size()) {
        if (input.size() - offset < 2u) return;
        const std::uint16_t family = big16(input.data() + offset);
        offset += 2u;
        const std::uint8_t* address = NULL;
        const std::uint8_t* number = NULL;
        const std::uint8_t* recordName = NULL;
        const std::uint8_t* recordData = NULL;
        std::size_t addressLength = 0;
        std::size_t numberLength = 0;
        std::size_t nameLength = 0;
        std::size_t dataLength = 0;
        if (!takeAuthorityField(input, offset, address, addressLength)
            || !takeAuthorityField(input, offset, number, numberLength)
            || !takeAuthorityField(input, offset, recordName, nameLength)
            || !takeAuthorityField(input, offset, recordData, dataLength)) return;
        if (!same(number, numberLength, displayNumber.data(), displayNumber.size())
            || !same(recordName, nameLength, method, sizeof(method) - 1u)
            || dataLength == 0 || dataLength > 256u) continue;
        const int score = authorityScore(family, address, addressLength,
            local, host, peerFamily, peerAddress);
        if (score > bestScore) {
            bestScore = score;
            name.assign(recordName, recordName + nameLength);
            data.assign(recordData, recordData + dataLength);
        }
    }
}

void pushUnique(std::vector<std::string>& values, const std::string& value) {
    if (value.empty() || values.size() >= kMaximumSessionAuthorities) return;
    if (std::find(values.begin(), values.end(), value) == values.end())
        values.push_back(value);
}

// One process environment contributes at most its display and the authority
// file named beside it; only those two values are kept.
bool readProcessEnvironment(const std::string& process, std::string& display,
    std::string& authority) {
    const std::string path = "/proc/" + process + "/environ";
    const int descriptor = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0) return false;
    std::vector<std::uint8_t> contents;
    std::uint8_t buffer[4096];
    while (contents.size() < kMaximumProcessEnvironmentBytes) {
        const ssize_t received = read(descriptor, buffer, sizeof(buffer));
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) break;
        contents.insert(contents.end(), buffer, buffer + received);
    }
    (void)::close(descriptor);
    static const char displayPrefix[] = "DISPLAY=";
    static const char authorityPrefix[] = "XAUTHORITY=";
    const std::size_t displayPrefixBytes = sizeof(displayPrefix) - 1u;
    const std::size_t authorityPrefixBytes = sizeof(authorityPrefix) - 1u;
    std::size_t offset = 0u;
    while (offset < contents.size()) {
        std::size_t end = offset;
        while (end < contents.size() && contents[end] != 0u) ++end;
        const char* entry = reinterpret_cast<const char*>(
            contents.data() + offset);
        const std::size_t length = end - offset;
        if (display.empty() && length > displayPrefixBytes
            && std::memcmp(entry, displayPrefix, displayPrefixBytes) == 0)
            display.assign(entry + displayPrefixBytes, length - displayPrefixBytes);
        else if (authority.empty() && length > authorityPrefixBytes
            && std::memcmp(entry, authorityPrefix, authorityPrefixBytes) == 0)
            authority.assign(entry + authorityPrefixBytes,
                length - authorityPrefixBytes);
        offset = end + 1u;
    }
    return true;
}

struct SessionCandidate {
    DisplayTarget target;
    unsigned long references;
    std::vector<std::string> authorities;
};

// The local displays this user's other processes already use, each with the
// authority file it names. Another user's process is skipped before anything
// is read; an unreadable or vanished process is ignored.
void harvestSessionProcesses(std::vector<SessionCandidate>& referenced,
    std::vector<std::string>& common) {
    DIR* processes = opendir("/proc");
    if (processes == NULL) return;
    const uid_t identifier = geteuid();
    const pid_t self = getpid();
    unsigned int examined = 0u;
    while (examined < kMaximumSessionProcesses) {
        errno = 0;
        const struct dirent* entry = readdir(processes);
        if (entry == NULL) break;
        unsigned long process = 0u;
        if (!numericName(entry->d_name, 4194304u, process)
            || static_cast<pid_t>(process) == self) continue;
        struct stat state{};
        if (stat(("/proc/" + std::to_string(process)).c_str(), &state) != 0
            || state.st_uid != identifier) continue;
        ++examined;
        std::string display;
        std::string authority;
        if (!readProcessEnvironment(std::to_string(process), display, authority))
            continue;
        pushUnique(common, authority);
        DisplayTarget target{};
        if (!parseDisplayValue(display, target) || !target.local) continue;
        std::size_t slot = referenced.size();
        for (std::size_t index = 0u; index < referenced.size(); ++index) {
            if (sameDisplay(referenced[index].target, target)) slot = index;
        }
        if (slot == referenced.size()) {
            if (referenced.size() >= kMaximumSessionCandidates) continue;
            SessionCandidate item;
            item.target = target;
            item.references = 0u;
            referenced.push_back(item);
        }
        ++referenced[slot].references;
        pushUnique(referenced[slot].authorities, authority);
    }
    closedir(processes);
}

// Cookie files the common display managers and Wayland compositors keep for
// this user outside the home directory.
void wellKnownAuthorityPaths(std::vector<std::string>& paths) {
    std::string runtime;
    const char* configured = std::getenv("XDG_RUNTIME_DIR");
    std::size_t configuredLength = 0u;
    if (configured != NULL && configured[0] == '/'
        && boundedCString(configured, 1024u, configuredLength))
        runtime.assign(configured, configuredLength);
    else
        runtime = "/run/user/" + std::to_string(static_cast<unsigned long>(geteuid()));
    while (runtime.size() > 1u && runtime[runtime.size() - 1u] == '/')
        runtime.erase(runtime.size() - 1u);
    pushUnique(paths, runtime + "/gdm/Xauthority");
    // GNOME gives its Xwayland cookie file a random suffix.
    static const char mutterPrefix[] = ".mutter-Xwaylandauth";
    DIR* directory = opendir(runtime.c_str());
    if (directory != NULL) {
        unsigned int scanned = 0u;
        while (scanned < 1024u) {
            errno = 0;
            const struct dirent* entry = readdir(directory);
            if (entry == NULL) break;
            ++scanned;
            if (std::strncmp(entry->d_name, mutterPrefix,
                    sizeof(mutterPrefix) - 1u) != 0) continue;
            pushUnique(paths, runtime + "/" + entry->d_name);
        }
        closedir(directory);
    }
    char accountBuffer[16384];
    passwd account{};
    passwd* result = NULL;
    if (getpwuid_r(geteuid(), &account, accountBuffer, sizeof(accountBuffer),
            &result) != 0 || result == NULL || result->pw_name == NULL) return;
    std::size_t nameLength = 0u;
    if (!boundedCString(result->pw_name, 256u, nameLength)) return;
    const std::string name(result->pw_name, nameLength);
    if (name.find('/') != std::string::npos) return;
    pushUnique(paths, "/var/run/lightdm/" + name + "/xauthority");
    pushUnique(paths, "/run/lightdm/" + name + "/xauthority");
}

// Local X servers advertise themselves through /tmp/.X11-unix sockets.
void listLocalSockets(std::vector<unsigned long>& numbers) {
    DIR* directory = opendir("/tmp/.X11-unix");
    if (directory == NULL) return;
    while (numbers.size() < kMaximumSessionSockets) {
        errno = 0;
        const struct dirent* entry = readdir(directory);
        if (entry == NULL) break;
        unsigned long number = 0u;
        if (entry->d_name[0] != 'X'
            || !numericName(entry->d_name + 1, 65535u, number)) continue;
        if (std::find(numbers.begin(), numbers.end(), number) == numbers.end())
            numbers.push_back(number);
    }
    closedir(directory);
    std::sort(numbers.begin(), numbers.end());
}

bool moreUsed(const SessionCandidate& left, const SessionCandidate& right) {
    if (left.references != right.references)
        return left.references > right.references;
    return left.target.display < right.target.display;
}

// Candidate order: the inherited display with its inherited authority, then
// the local displays this user's processes already use (most used first), then
// the remaining local X sockets by number. A display tries the authority file
// named beside it before this user's other cookie files.
void collectSessionCandidates(const DisplayTarget* inherited,
    const std::string& inheritedAuthority,
    std::vector<SessionCandidate>& candidates) {
    std::vector<std::string> common;
    std::string home;
    inheritedAuthorityPath(home);
    pushUnique(common, home);
    wellKnownAuthorityPaths(common);
    std::vector<SessionCandidate> referenced;
    harvestSessionProcesses(referenced, common);
    std::sort(referenced.begin(), referenced.end(), moreUsed);
    candidates.clear();
    if (inherited != NULL) {
        SessionCandidate first;
        first.target = *inherited;
        first.references = 0u;
        pushUnique(first.authorities, inheritedAuthority);
        for (std::size_t index = 0u; index < common.size(); ++index)
            pushUnique(first.authorities, common[index]);
        candidates.push_back(first);
    }
    std::vector<SessionCandidate> found;
    for (std::size_t index = 0u; index < referenced.size(); ++index) {
        SessionCandidate item = referenced[index];
        for (std::size_t file = 0u; file < common.size(); ++file)
            pushUnique(item.authorities, common[file]);
        found.push_back(item);
    }
    std::vector<unsigned long> sockets;
    listLocalSockets(sockets);
    for (std::size_t index = 0u; index < sockets.size(); ++index) {
        SessionCandidate item;
        item.references = 0u;
        if (!parseDisplayValue(":" + std::to_string(sockets[index]), item.target)
            || !item.target.local) continue;
        item.authorities = common;
        found.push_back(item);
    }
    for (std::size_t index = 0u; index < found.size()
        && candidates.size() < kMaximumSessionCandidates; ++index) {
        bool present = false;
        for (std::size_t existing = 0u; existing < candidates.size(); ++existing) {
            if (sameDisplay(candidates[existing].target, found[index].target))
                present = true;
        }
        if (!present) candidates.push_back(found[index]);
    }
}

struct SessionAttempt {
    const DisplayTarget* target;
    std::string authority;
};

// One display/authority pair; a display without any authority file is still
// tried once, unauthenticated.
void appendAttempt(std::vector<SessionAttempt>& plan,
    const SessionCandidate& candidate, std::size_t rank) {
    if (plan.size() >= kMaximumSessionAttempts) return;
    if (rank != 0u && rank >= candidate.authorities.size()) return;
    SessionAttempt attempt;
    attempt.target = &candidate.target;
    attempt.authority = candidate.authorities.empty()
        ? std::string() : candidate.authorities[rank];
    plan.push_back(attempt);
}
}

X11Wire::X11Wire()
    : descriptor_(-1), cancellationState_(NULL), cancellationCheck_(NULL),
      cancellationObserved_(false),
      sequence_(0), maximumRequestBytes_(0),
      localDisplay_(false), peerFamily_(AF_UNSPEC), resourceBase_(0),
      resourceMask_(0), root_(0), rootVisual_(0), rootDepth_(0),
      bitsPerPixel_(0), scanlinePad_(0), imageByteOrder_(0), redMask_(0),
      greenMask_(0), blueMask_(0), minimumKeycode_(0), maximumKeycode_(0),
      testOpcode_(0) {}

X11Wire::~X11Wire() { close(); }

void X11Wire::setCancellation(const void* state,
    CancellationCheck check) noexcept {
    cancellationState_ = state;
    cancellationCheck_ = check;
}

bool X11Wire::cancelled() const noexcept {
    return cancellationCheck_ != NULL && cancellationCheck_(cancellationState_);
}

bool X11Wire::connectCurrent(std::string& error) {
    if (cancelled()) {
        cancellationObserved_ = true;
        return false;
    }
    close();
    peerFamily_ = AF_UNSPEC;
    peerAddress_.clear();
    sequence_ = 0u;
    maximumRequestBytes_ = 0u;
    testOpcode_ = 0u;
    cancellationObserved_ = false;
    // The inherited display keeps first place with its inherited authority. A
    // beacon started outside the graphical session (service, SSH, cron)
    // inherits neither, so the same user's session is searched next.
    DisplayTarget inherited{};
    const bool haveInherited = parseDisplay(inherited);
    std::string inheritedAuthority;
    if (haveInherited) inheritedAuthorityPath(inheritedAuthority);
    std::vector<SessionCandidate> candidates;
    collectSessionCandidates(haveInherited ? &inherited : NULL,
        inheritedAuthority, candidates);
    if (candidates.empty()) {
        error = "No valid current-user DISPLAY is available";
        return false;
    }
    // Displays are tried in candidate order and each exhausts its authority
    // files before the next one: an open server must not win merely because a
    // protected display's cookie is not in its first file. The inherited
    // display may use at most half of the attempts, so a beacon with a stale
    // DISPLAY still reaches the discovered session.
    std::vector<SessionAttempt> plan;
    const std::size_t priority = haveInherited ? 1u : 0u;
    if (haveInherited) {
        for (std::size_t rank = 0u; rank <= kMaximumSessionAuthorities
            && plan.size() < kMaximumSessionAttempts / 2u; ++rank)
            appendAttempt(plan, candidates[0], rank);
    }
    for (std::size_t index = priority; index < candidates.size(); ++index) {
        for (std::size_t rank = 0u; rank <= kMaximumSessionAuthorities; ++rank)
            appendAttempt(plan, candidates[index], rank);
    }
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now()
        + std::chrono::milliseconds(kSessionSearchMilliseconds);
    bool reachedServer = false;
    for (std::size_t index = 0u; index < plan.size(); ++index) {
        if (cancelled()) {
            cancellationObserved_ = true;
            error = "The current-user X display is not reachable";
            return false;
        }
        if (index != 0u && std::chrono::steady_clock::now() >= deadline) break;
        localDisplay_ = plan[index].target->local;
        displayNumber_ = plan[index].target->displayText;
        displayHost_ = plan[index].target->host;
        bool connectCancelled = false;
        descriptor_ = localDisplay_
            ? connectUnix(plan[index].target->display, cancellationState_,
                cancellationCheck_, connectCancelled)
            : connectTcp(*plan[index].target, peerFamily_, peerAddress_,
                cancellationState_, cancellationCheck_, connectCancelled);
        const bool connected = descriptor_ >= 0;
        const bool established = connected
            && handshake(static_cast<std::uint8_t>(plan[index].target->screen),
                plan[index].authority);
        if (established) return true;
        const bool interrupted = connectCancelled || cancelled();
        if (connected) reachedServer = true;
        close();
        if (interrupted) {
            cancellationObserved_ = true;
            error = "The current-user X display is not reachable";
            return false;
        }
    }
    // Name the stage that failed; a refused connection is not an
    // authentication problem and must not send operators looking for one.
    error = reachedServer ? "The current-user X display could not be authenticated"
        : "The current-user X display is not reachable";
    return false;
}

bool X11Wire::handshake(std::uint8_t selectedScreen, const std::string& authority) {
    std::vector<std::uint8_t> authName;
    std::vector<std::uint8_t> authData;
    findAuthority(localDisplay_, displayHost_, displayNumber_, peerFamily_,
        peerAddress_, authority, authName, authData);
    if (authName.size() > 65535u || authData.size() > 65535u) return false;
    std::vector<std::uint8_t> hello(12u, 0u);
    hello[0] = 0x6cu;
    setLittle16(hello.data() + 2u, 11u);
    setLittle16(hello.data() + 6u,
        static_cast<std::uint16_t>(authName.size()));
    setLittle16(hello.data() + 8u,
        static_cast<std::uint16_t>(authData.size()));
    hello.insert(hello.end(), authName.begin(), authName.end());
    hello.resize(12u + padded4(authName.size()), 0u);
    hello.insert(hello.end(), authData.begin(), authData.end());
    hello.resize(12u + padded4(authName.size()) + padded4(authData.size()), 0u);
    if (!writeAll(hello.data(), hello.size())) return false;

    std::uint8_t prefix[8]{};
    if (!readExact(prefix, sizeof(prefix))) return false;
    const std::uint32_t additional =
        static_cast<std::uint32_t>(little16(prefix + 6u)) * 4u;
    if (additional < 32u || additional > 262140u) return false;
    std::vector<std::uint8_t> setup(additional);
    if (!readExact(setup.data(), setup.size()) || prefix[0] != 1u
        || little16(prefix + 2u) != 11u) return false;
    sequence_ = 0;
    return parseSetup(setup, selectedScreen);
}

bool X11Wire::parseSetup(const std::vector<std::uint8_t>& setup,
    std::uint8_t selectedScreen) {
    if (setup.size() < 32u) return false;
    resourceBase_ = little32(setup.data() + 4u);
    resourceMask_ = little32(setup.data() + 8u);
    const std::uint16_t vendorLength = little16(setup.data() + 16u);
    const std::uint16_t maximumUnits = little16(setup.data() + 18u);
    const std::uint8_t screenCount = setup[20u];
    const std::uint8_t formatCount = setup[21u];
    imageByteOrder_ = setup[22u];
    minimumKeycode_ = setup[26u];
    maximumKeycode_ = setup[27u];
    if (maximumUnits < 16u || selectedScreen >= screenCount
        || imageByteOrder_ > 1u || maximumKeycode_ < minimumKeycode_)
        return false;
    maximumRequestBytes_ = static_cast<std::uint32_t>(maximumUnits) * 4u;

    const std::size_t formatOffset = 32u + padded4(vendorLength);
    if (formatOffset > setup.size()
        || static_cast<std::size_t>(formatCount)
            > (setup.size() - formatOffset) / 8u) return false;
    std::uint8_t formatBits[256]{};
    std::uint8_t formatPads[256]{};
    for (std::uint8_t index = 0; index < formatCount; ++index) {
        const std::uint8_t* format = setup.data() + formatOffset
            + static_cast<std::size_t>(index) * 8u;
        formatBits[format[0]] = format[1];
        formatPads[format[0]] = format[2];
    }

    std::size_t offset = formatOffset + static_cast<std::size_t>(formatCount) * 8u;
    for (std::uint8_t screenIndex = 0; screenIndex < screenCount; ++screenIndex) {
        if (offset > setup.size() || setup.size() - offset < 40u) return false;
        const std::uint8_t* screen = setup.data() + offset;
        const std::uint32_t candidateRoot = little32(screen);
        const std::uint32_t candidateVisual = little32(screen + 32u);
        const std::uint8_t candidateDepth = screen[38u];
        const std::uint8_t depthCount = screen[39u];
        offset += 40u;
        bool foundVisual = false;
        std::uint32_t candidateRed = 0;
        std::uint32_t candidateGreen = 0;
        std::uint32_t candidateBlue = 0;
        for (std::uint8_t depthIndex = 0; depthIndex < depthCount; ++depthIndex) {
            if (offset > setup.size() || setup.size() - offset < 8u) return false;
            const std::uint8_t depth = setup[offset];
            const std::uint16_t visualCount = little16(setup.data() + offset + 2u);
            offset += 8u;
            if (static_cast<std::size_t>(visualCount)
                > (setup.size() - offset) / 24u) return false;
            for (std::uint16_t visualIndex = 0; visualIndex < visualCount;
                    ++visualIndex) {
                const std::uint8_t* visual = setup.data() + offset
                    + static_cast<std::size_t>(visualIndex) * 24u;
                if (screenIndex == selectedScreen && depth == candidateDepth
                    && little32(visual) == candidateVisual && visual[4u] == 4u) {
                    candidateRed = little32(visual + 8u);
                    candidateGreen = little32(visual + 12u);
                    candidateBlue = little32(visual + 16u);
                    foundVisual = true;
                }
            }
            offset += static_cast<std::size_t>(visualCount) * 24u;
        }
        if (screenIndex != selectedScreen) continue;
        const std::uint8_t candidateBits = formatBits[candidateDepth];
        const std::uint8_t candidatePad = formatPads[candidateDepth];
        if (!foundVisual || candidateDepth == 0u || candidateDepth > candidateBits
            || (candidateBits != 8u && candidateBits != 16u
                && candidateBits != 24u && candidateBits != 32u)
            || candidatePad < 8u || candidatePad > 32u
            || (candidatePad & (candidatePad - 1u)) != 0u
            || !contiguous(candidateRed) || !contiguous(candidateGreen)
            || !contiguous(candidateBlue)
            || (candidateBits < 32u
                && ((candidateRed | candidateGreen | candidateBlue)
                    >> candidateBits) != 0u)
            || (candidateRed & candidateGreen) != 0u
            || (candidateRed & candidateBlue) != 0u
            || (candidateGreen & candidateBlue) != 0u) return false;
        root_ = candidateRoot;
        rootVisual_ = candidateVisual;
        rootDepth_ = candidateDepth;
        bitsPerPixel_ = candidateBits;
        scanlinePad_ = candidatePad;
        redMask_ = candidateRed;
        greenMask_ = candidateGreen;
        blueMask_ = candidateBlue;
        return root_ != 0u;
    }
    return false;
}

bool X11Wire::active() const noexcept {
    return descriptor_ >= 0;
}

void X11Wire::close() noexcept {
    if (descriptor_ >= 0) {
        (void)::close(descriptor_);
        descriptor_ = -1;
    }
    events_.clear();
}

bool X11Wire::readExact(void* destination, std::size_t length) {
    std::uint8_t* cursor = static_cast<std::uint8_t*>(destination);
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now()
            + std::chrono::milliseconds(kIoTimeoutMilliseconds);
    while (length != 0u && descriptor_ >= 0) {
        if (cancelled()) {
            cancellationObserved_ = true;
            break;
        }
        const std::chrono::steady_clock::time_point now =
            std::chrono::steady_clock::now();
        if (now >= deadline) break;
        int wait = static_cast<int>(std::chrono::duration_cast<
            std::chrono::milliseconds>(deadline - now).count());
        if (wait > 100) wait = 100;
        if (wait < 1) wait = 1;
        pollfd state = {descriptor_, POLLIN, 0};
        const int ready = poll(&state, 1, wait);
        if (ready < 0 && errno == EINTR) continue;
        if (ready == 0) continue;
        if (ready < 0 || (state.revents & (POLLERR | POLLNVAL)) != 0
            || ((state.revents & POLLHUP) != 0
                && (state.revents & POLLIN) == 0)) break;
        const ssize_t received = recv(descriptor_, cursor, length, 0);
        if (received < 0 && errno == EINTR) continue;
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (received <= 0) break;
        cursor += static_cast<std::size_t>(received);
        length -= static_cast<std::size_t>(received);
    }
    if (length == 0u) return true;
    close();
    return false;
}

bool X11Wire::writeAll(const void* source, std::size_t length) {
    const std::uint8_t* cursor = static_cast<const std::uint8_t*>(source);
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now()
            + std::chrono::milliseconds(kIoTimeoutMilliseconds);
    while (length != 0u && descriptor_ >= 0) {
        if (cancelled()) {
            cancellationObserved_ = true;
            break;
        }
        const ssize_t sent = send(descriptor_, cursor, length, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const std::chrono::steady_clock::time_point now =
                std::chrono::steady_clock::now();
            if (now >= deadline) break;
            int wait = static_cast<int>(std::chrono::duration_cast<
                std::chrono::milliseconds>(deadline - now).count());
            if (wait > 100) wait = 100;
            if (wait < 1) wait = 1;
            pollfd state = {descriptor_, POLLOUT, 0};
            const int ready = poll(&state, 1, wait);
            if (ready < 0 && errno == EINTR) continue;
            if (ready <= 0) continue;
            if ((state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) break;
            continue;
        }
        if (sent <= 0) break;
        cursor += static_cast<std::size_t>(sent);
        length -= static_cast<std::size_t>(sent);
    }
    if (length == 0u) return true;
    close();
    return false;
}

bool X11Wire::receiveMessage(std::size_t maximumBytes,
    std::vector<std::uint8_t>& message) {
    message.assign(32u, 0u);
    if (!readExact(message.data(), message.size())) return false;
    const std::uint8_t response = message[0] & 0x7fu;
    std::size_t extra = 0u;
    if (response == 1u || response == 35u) {
        const std::uint32_t units = little32(message.data() + 4u);
        if (maximumBytes < 32u
            || static_cast<std::size_t>(units) > (maximumBytes - 32u) / 4u) {
            close();
            return false;
        }
        extra = static_cast<std::size_t>(units) * 4u;
    }
    message.resize(32u + extra);
    return extra == 0u || readExact(message.data() + 32u, extra);
}

bool X11Wire::queueEvent(std::vector<std::uint8_t>& event) {
    if ((event[0] & 0x7fu) != 30u) return true;
    if (events_.size() >= kMaximumQueuedEvents) return false;
    events_.push_back(std::move(event));
    return true;
}

bool X11Wire::sendRequest(std::vector<std::uint8_t>& request,
    std::uint16_t& sequence) {
    if (cancelled()) {
        cancellationObserved_ = true;
        return false;
    }
    if (descriptor_ < 0 || request.size() < 4u
        || request.size() > (std::numeric_limits<std::size_t>::max)() - 3u)
        return false;
    request.resize(padded4(request.size()), 0u);
    const std::size_t units = request.size() / 4u;
    if (units > 65535u || request.size() > maximumRequestBytes_) return false;
    setLittle16(request.data() + 2u, static_cast<std::uint16_t>(units));
    sequence = static_cast<std::uint16_t>(++sequence_);
    return writeAll(request.data(), request.size());
}

bool X11Wire::replyRequest(std::vector<std::uint8_t>& request,
    std::size_t maximumReply, std::vector<std::uint8_t>& reply) {
    std::uint16_t expected = 0;
    if (!sendRequest(request, expected)) return false;
    bool accepted = true;
    while (descriptor_ >= 0) {
        std::vector<std::uint8_t> message;
        if (!receiveMessage(maximumReply, message)) return false;
        const std::uint8_t response = message[0] & 0x7fu;
        if (response == 0u) {
            if (little16(message.data() + 2u) == expected) return false;
            accepted = false;
            continue;
        }
        if (response == 1u) {
            if (little16(message.data() + 2u) != expected || !accepted) {
                close();
                return false;
            }
            reply.swap(message);
            return true;
        }
        if (!queueEvent(message)) accepted = false;
    }
    return false;
}

bool X11Wire::checkedVoid(std::vector<std::uint8_t>& request) {
    std::uint16_t target = 0;
    if (!sendRequest(request, target)) return false;
    std::vector<std::uint8_t> barrier(4u, 0u);
    barrier[0] = 43u; // GetInputFocus synchronizes preceding void requests.
    std::uint16_t barrierSequence = 0;
    if (!sendRequest(barrier, barrierSequence)) return false;
    bool accepted = true;
    while (descriptor_ >= 0) {
        std::vector<std::uint8_t> message;
        if (!receiveMessage(kMaximumAsyncBytes, message)) return false;
        const std::uint8_t response = message[0] & 0x7fu;
        if (response == 0u) {
            accepted = false;
            continue;
        }
        if (response == 1u) {
            if (little16(message.data() + 2u) != barrierSequence) {
                close();
                return false;
            }
            return accepted;
        }
        if (!queueEvent(message)) accepted = false;
    }
    (void)target;
    return false;
}

bool X11Wire::getGeometry(std::uint16_t& width, std::uint16_t& height) {
    std::vector<std::uint8_t> request(8u, 0u);
    request[0] = 14u;
    setLittle32(request.data() + 4u, root_);
    std::vector<std::uint8_t> reply;
    if (!replyRequest(request, 32u, reply) || reply.size() != 32u
        || reply[1u] != rootDepth_ || little32(reply.data() + 8u) != root_)
        return false;
    width = little16(reply.data() + 16u);
    height = little16(reply.data() + 18u);
    return width != 0u && height != 0u && width <= 32767u && height <= 32767u
        && static_cast<std::size_t>(width) <= kMaximumPixels / height;
}

bool X11Wire::getImage(std::uint16_t width, std::uint16_t height,
    std::vector<std::uint8_t>& reply) {
    if (width == 0u || height == 0u || scanlinePad_ == 0u) return false;
    const std::size_t rowBytes = ((static_cast<std::size_t>(width)
        * bitsPerPixel_ + scanlinePad_ - 1u) / scanlinePad_)
        * (scanlinePad_ / 8u);
    const std::size_t expected = rowBytes * height;
    std::vector<std::uint8_t> request(20u, 0u);
    request[0] = 73u;
    request[1] = 2u;
    setLittle32(request.data() + 4u, root_);
    setLittle16(request.data() + 12u, width);
    setLittle16(request.data() + 14u, height);
    setLittle32(request.data() + 16u, 0xffffffffu);
    if (!replyRequest(request, 32u + padded4(expected), reply)
        || reply.size() < 32u || reply[1u] != rootDepth_
        || little32(reply.data() + 8u) != rootVisual_
        || reply.size() - 32u != padded4(expected)) return false;
    return true;
}

bool X11Wire::getKeyboardMapping(std::uint8_t& minimumKeycode,
    std::uint8_t& symbolsPerKeycode, std::vector<std::uint32_t>& symbols) {
    const unsigned int count = static_cast<unsigned int>(maximumKeycode_)
        - minimumKeycode_ + 1u;
    if (count == 0u || count > 255u) return false;
    std::vector<std::uint8_t> request(8u, 0u);
    request[0] = 101u;
    request[4] = minimumKeycode_;
    request[5] = static_cast<std::uint8_t>(count);
    std::vector<std::uint8_t> reply;
    if (!replyRequest(request, 32u + static_cast<std::size_t>(count) * 255u * 4u,
            reply) || reply.size() < 32u || reply[1u] == 0u)
        return false;
    const std::size_t expected = static_cast<std::size_t>(count) * reply[1u];
    if (reply.size() - 32u != expected * 4u) return false;
    symbols.resize(expected);
    for (std::size_t index = 0; index < expected; ++index)
        symbols[index] = little32(reply.data() + 32u + index * 4u);
    minimumKeycode = minimumKeycode_;
    symbolsPerKeycode = reply[1u];
    return true;
}

bool X11Wire::changeKeyboardMapping(std::uint8_t firstKeycode, std::uint8_t count,
    std::uint8_t keysymsPerKeycode, const std::uint32_t* symbols) {
    const std::size_t values = static_cast<std::size_t>(count) * keysymsPerKeycode;
    if (count == 0u || keysymsPerKeycode == 0u || symbols == NULL || values == 0u
        || values > 1024u) return false;
    // Layout: opcode, keycode count, request length, first keycode, keysyms
    // per keycode, two unused bytes, then the keysym list.
    const std::size_t bytes = 8u + values * 4u;
    if (bytes > maximumRequestBytes_) return false;
    std::vector<std::uint8_t> request(bytes, 0u);
    request[0] = 100u;
    request[1] = count;
    request[4] = firstKeycode;
    request[5] = keysymsPerKeycode;
    for (std::size_t index = 0u; index < values; ++index)
        setLittle32(request.data() + 8u + index * 4u, symbols[index]);
    // Framed here so that a refusal can be reported without dropping the
    // display connection the way a failed void request does.
    if (cancelled()) {
        cancellationObserved_ = true;
        return false;
    }
    const std::size_t units = bytes / 4u;
    if (descriptor_ < 0 || units > 65535u) return false;
    setLittle16(request.data() + 2u, static_cast<std::uint16_t>(units));
    const std::uint16_t expected = static_cast<std::uint16_t>(++sequence_);
    if (!writeAll(request.data(), request.size())) return false;
    // GetInputFocus synchronizes preceding void requests, so the binding is
    // in effect before the XTEST event that depends on it.
    std::vector<std::uint8_t> barrier(4u, 0u);
    barrier[0] = 43u;
    std::uint16_t barrierSequence = 0u;
    if (!sendRequest(barrier, barrierSequence)) return false;
    while (descriptor_ >= 0) {
        std::vector<std::uint8_t> message;
        if (!receiveMessage(kMaximumAsyncBytes, message)) return false;
        const std::uint8_t response = message[0] & 0x7fu;
        if (response == 0u) {
            // A refused rebinding is a dropped keystroke, not a lost display.
            if (little16(message.data() + 2u) == expected) return false;
            continue;
        }
        if (response == 1u) {
            if (little16(message.data() + 2u) != barrierSequence) continue;
            return true;
        }
        (void)queueEvent(message);
    }
    return false;
}

bool X11Wire::enableTestExtension() {
    static const char extension[] = "XTEST";
    std::vector<std::uint8_t> request(8u + sizeof(extension) - 1u, 0u);
    request[0] = 98u;
    setLittle16(request.data() + 4u,
        static_cast<std::uint16_t>(sizeof(extension) - 1u));
    std::memcpy(request.data() + 8u, extension, sizeof(extension) - 1u);
    std::vector<std::uint8_t> reply;
    if (!replyRequest(request, 32u, reply) || reply.size() != 32u
        || reply[8u] == 0u || reply[9u] == 0u) return false;
    testOpcode_ = reply[9u];

    // XTEST GetVersion 2.0: minor opcode zero, eight-byte request/reply.
    std::vector<std::uint8_t> version(8u, 0u);
    version[0] = testOpcode_;
    version[1] = 0u;
    version[4] = 2u;
    std::vector<std::uint8_t> versionReply;
    return replyRequest(version, 32u, versionReply)
        && versionReply.size() == 32u && versionReply[1u] >= 2u;
}

bool X11Wire::fakeInput(std::uint8_t type, std::uint8_t detail,
    std::uint32_t root, std::int16_t x, std::int16_t y) {
    if (testOpcode_ == 0u) return false;
    std::vector<std::uint8_t> request(36u, 0u);
    request[0] = testOpcode_;
    request[1] = 2u;
    request[4] = type;
    request[5] = detail;
    setLittle32(request.data() + 12u, root);
    setLittle16(request.data() + 24u, static_cast<std::uint16_t>(x));
    setLittle16(request.data() + 26u, static_cast<std::uint16_t>(y));
    return checkedVoid(request);
}

bool X11Wire::queryPointer(std::uint32_t root, std::int16_t& x,
    std::int16_t& y) {
    std::vector<std::uint8_t> request(8u, 0u);
    request[0] = 38u;
    setLittle32(request.data() + 4u, root);
    std::vector<std::uint8_t> reply;
    if (!replyRequest(request, 32u, reply) || reply.size() != 32u
        || reply[1u] == 0u || little32(reply.data() + 8u) != root)
        return false;
    x = static_cast<std::int16_t>(little16(reply.data() + 16u));
    y = static_cast<std::int16_t>(little16(reply.data() + 18u));
    return true;
}

bool X11Wire::createSelectionWindow(std::uint32_t& window) {
    if (resourceMask_ == 0u) return false;
    window = resourceBase_ | (1u & resourceMask_);
    if (window == 0u) return false;
    std::vector<std::uint8_t> request(32u, 0u);
    request[0] = 1u;
    setLittle32(request.data() + 4u, window);
    setLittle32(request.data() + 8u, root_);
    setLittle16(request.data() + 16u, 1u);
    setLittle16(request.data() + 18u, 1u);
    setLittle16(request.data() + 22u, 1u);
    return checkedVoid(request);
}

bool X11Wire::internAtom(const char* name, std::uint32_t& atom) {
    if (name == NULL) return false;
    const std::size_t length = std::strlen(name);
    if (length > 65535u || length > maximumRequestBytes_ - 8u) return false;
    std::vector<std::uint8_t> request(8u + length, 0u);
    request[0] = 16u;
    setLittle16(request.data() + 4u, static_cast<std::uint16_t>(length));
    std::memcpy(request.data() + 8u, name, length);
    std::vector<std::uint8_t> reply;
    if (!replyRequest(request, 32u, reply) || reply.size() != 32u) return false;
    atom = little32(reply.data() + 8u);
    return atom != 0u;
}

bool X11Wire::setSelectionOwner(std::uint32_t owner,
    std::uint32_t selection) {
    std::vector<std::uint8_t> request(16u, 0u);
    request[0] = 22u;
    setLittle32(request.data() + 4u, owner);
    setLittle32(request.data() + 8u, selection);
    return checkedVoid(request);
}

bool X11Wire::changeProperty(std::uint32_t window, std::uint32_t property,
    std::uint32_t type, std::uint8_t format, const void* data,
    std::size_t dataBytes) {
    if ((dataBytes != 0u && data == NULL) || (format != 8u && format != 32u)
        || (format == 32u && (dataBytes & 3u) != 0u)
        || maximumRequestBytes_ < 28u) return false;
    const std::size_t maximumData = maximumRequestBytes_ - 24u;
    const std::uint8_t* cursor = static_cast<const std::uint8_t*>(data);
    std::size_t remaining = dataBytes;
    bool first = true;
    do {
        std::size_t amount = std::min(remaining, maximumData);
        if (format == 32u) amount &= ~static_cast<std::size_t>(3u);
        if (remaining != 0u && amount == 0u) return false;
        std::vector<std::uint8_t> request(24u + amount, 0u);
        request[0] = 18u;
        request[1] = first ? 0u : 2u;
        setLittle32(request.data() + 4u, window);
        setLittle32(request.data() + 8u, property);
        setLittle32(request.data() + 12u, type);
        request[16u] = format;
        setLittle32(request.data() + 20u, static_cast<std::uint32_t>(
            amount / (format == 32u ? 4u : 1u)));
        if (amount != 0u) std::memcpy(request.data() + 24u, cursor, amount);
        if (!checkedVoid(request)) return false;
        cursor += amount;
        remaining -= amount;
        first = false;
    } while (remaining != 0u || first);
    return true;
}

bool X11Wire::sendSelectionNotify(std::uint32_t requestor,
    std::uint32_t selection, std::uint32_t target, std::uint32_t property,
    std::uint32_t time) {
    std::vector<std::uint8_t> request(44u, 0u);
    request[0] = 25u;
    setLittle32(request.data() + 4u, requestor);
    request[12u] = 31u;
    setLittle32(request.data() + 16u, time);
    setLittle32(request.data() + 20u, requestor);
    setLittle32(request.data() + 24u, selection);
    setLittle32(request.data() + 28u, target);
    setLittle32(request.data() + 32u, property);
    return checkedVoid(request);
}

X11Wire::EventResult X11Wire::pollEvent(std::vector<std::uint8_t>& event) {
    if (cancelled()) {
        cancellationObserved_ = true;
        return EventResult::Failed;
    }
    if (!events_.empty()) {
        event = std::move(events_.front());
        events_.pop_front();
        return EventResult::Event;
    }
    if (descriptor_ < 0) return EventResult::Failed;
    pollfd state = {descriptor_, POLLIN, 0};
    int ready = poll(&state, 1, 0);
    if (ready < 0 && errno == EINTR) return EventResult::None;
    if (ready == 0) return EventResult::None;
    if (ready < 0 || (state.revents & (POLLERR | POLLNVAL)) != 0
        || ((state.revents & POLLHUP) != 0
            && (state.revents & POLLIN) == 0)) {
        close();
        return EventResult::Failed;
    }
    if (!receiveMessage(kMaximumAsyncBytes, event)) return EventResult::Failed;
    const std::uint8_t response = event[0] & 0x7fu;
    if (response == 0u || response == 1u) {
        close();
        return EventResult::Failed;
    }
    return EventResult::Event;
}
