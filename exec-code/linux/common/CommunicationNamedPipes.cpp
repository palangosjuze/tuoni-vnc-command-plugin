#include "CommunicationNamedPipes.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <utility>
#include <unistd.h>

namespace {
const std::size_t kMaximumFrameBytes = 16u * 1024u * 1024u;

bool writeAll(int descriptor, const void* data, std::size_t length,
    const std::atomic<bool>& active) {
    sigset_t blocked;
    sigset_t previous;
    sigset_t pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    if (pthread_sigmask(SIG_BLOCK, &blocked, &previous) != 0) return false;
    if (sigpending(&pending) != 0) {
        (void)pthread_sigmask(SIG_SETMASK, &previous, NULL);
        return false;
    }

    const bool alreadyPending = sigismember(&pending, SIGPIPE) == 1;
    const std::uint8_t* cursor = static_cast<const std::uint8_t*>(data);
    bool complete = true;
    bool brokenPipe = false;
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(4);
    while (length != 0) {
        const ssize_t written = write(descriptor, cursor, length);
        if (written < 0 && errno == EINTR) continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!active.load() || std::chrono::steady_clock::now() >= deadline) {
                complete = false;
                break;
            }
            pollfd state;
            state.fd = descriptor;
            state.events = POLLOUT;
            state.revents = 0;
            const int ready = poll(&state, 1, 100);
            if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
            if (ready < 0 || (state.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                complete = false;
                break;
            }
            continue;
        }
        if (written <= 0) {
            brokenPipe = written < 0 && errno == EPIPE;
            complete = false;
            break;
        }
        cursor += static_cast<std::size_t>(written);
        length -= static_cast<std::size_t>(written);
    }

    if (brokenPipe && !alreadyPending) {
        const timespec noWait = {0, 0};
        while (sigtimedwait(&blocked, NULL, &noWait) < 0 && errno == EINTR) { }
    }
    if (pthread_sigmask(SIG_SETMASK, &previous, NULL) != 0) complete = false;
    return complete;
}

int openWriteBounded(const std::string& path) {
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        const int descriptor = open(path.c_str(), O_WRONLY | O_NONBLOCK);
        if (descriptor != -1) return descriptor;
        if (errno != ENXIO && errno != ENOENT && errno != EINTR) return -1;
        timespec interval;
        interval.tv_sec = 0;
        interval.tv_nsec = 25000000;
        while (nanosleep(&interval, &interval) < 0 && errno == EINTR) { }
    }
    return -1;
}

std::uint32_t readLittle32(const std::uint8_t bytes[4]) {
    return static_cast<std::uint32_t>(bytes[0])
        | (static_cast<std::uint32_t>(bytes[1]) << 8)
        | (static_cast<std::uint32_t>(bytes[2]) << 16)
        | (static_cast<std::uint32_t>(bytes[3]) << 24);
}
}

bool CommunicationNamedPipes::connect(std::vector<std::uint8_t>& configuration) {
    configuration.clear();
    pipe_read = open(pipeNameRead.c_str(), O_RDONLY | O_NONBLOCK);
    if (pipe_read == -1) return false;

    pipe_write = openWriteBounded(pipeNameWrite);
    if (pipe_write == -1) {
        close();
        return false;
    }

    active.store(true);
    const std::uint8_t ready = 0;
    if (!writeAll(pipe_write, &ready, 1, active)) {
        active.store(false);
        close();
        return false;
    }

    const std::vector<std::uint8_t> frame = getData(10000);
    if (!active.load() || frame.size() < 5 || (frame[0] & TLV_PARENT_TYPE_FLAG) != 0) {
        close();
        return false;
    }
    const std::uint32_t payloadLength = static_cast<std::uint32_t>(frame[1])
        | (static_cast<std::uint32_t>(frame[2]) << 8)
        | (static_cast<std::uint32_t>(frame[3]) << 16)
        | (static_cast<std::uint32_t>(frame[4]) << 24);
    if (payloadLength != frame.size() - 5) {
        close();
        return false;
    }

    TLV envelope;
    if (!envelope.load(frame) || envelope.isParent()
        || envelope.getTotalLength() != frame.size()) {
        close();
        return false;
    }
    configuration = envelope.getValue();
    startListenerIfNeeded();
    return active.load();
}

std::vector<std::uint8_t> CommunicationNamedPipes::getData(
    unsigned int timeoutMilliseconds) {
    std::vector<std::uint8_t> result;
    if (!active.load()) return result;

    std::uint8_t prefix[4] = {0, 0, 0, 0};
    if (!readExact(prefix, sizeof(prefix), timeoutMilliseconds)) {
        active.store(false);
        return result;
    }
    const std::uint32_t length = readLittle32(prefix);
    if (length < 5 || length > kMaximumFrameBytes) {
        active.store(false);
        return result;
    }

    result.resize(length);
    if (!readExact(result.data(), result.size(), timeoutMilliseconds)) {
        result.clear();
        active.store(false);
    }
    return result;
}

bool CommunicationNamedPipes::readExact(void* data, std::size_t length,
    unsigned int timeoutMilliseconds) {
    std::uint8_t* cursor = static_cast<std::uint8_t*>(data);
    const std::chrono::steady_clock::time_point deadline =
        std::chrono::steady_clock::now()
            + std::chrono::milliseconds(timeoutMilliseconds);
    while (length != 0 && active.load()) {
        pollfd state;
        state.fd = pipe_read;
        state.events = POLLIN;
        state.revents = 0;
        int wait = 100;
        if (timeoutMilliseconds != 0) {
            const std::chrono::steady_clock::time_point now =
                std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            wait = std::min(wait, static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count()));
            if (wait < 1) wait = 1;
        }
        const int ready = poll(&state, 1, wait);
        if (ready == 0 || (ready < 0 && errno == EINTR)) continue;
        if (ready < 0 || (state.revents & (POLLERR | POLLNVAL)) != 0)
            return false;
        if ((state.revents & POLLHUP) != 0 && (state.revents & POLLIN) == 0) {
            if (timeoutMilliseconds != 0) continue;
            return false;
        }
        const ssize_t received = read(pipe_read, cursor, length);
        if (received < 0 && errno == EINTR) continue;
        if (received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (received == 0 && timeoutMilliseconds != 0) continue;
        if (received <= 0) return false;
        cursor += static_cast<std::size_t>(received);
        length -= static_cast<std::size_t>(received);
    }
    return length == 0;
}

bool CommunicationNamedPipes::putData(const std::vector<std::uint8_t>& data) {
    std::lock_guard<std::mutex> guard(mtx);
    if (!active.load() || data.size() > kMaximumFrameBytes
        || data.size() > (std::numeric_limits<std::uint32_t>::max)()) return false;

    const std::uint32_t length = static_cast<std::uint32_t>(data.size());
    std::uint8_t prefix[4] = {
        static_cast<std::uint8_t>(length),
        static_cast<std::uint8_t>(length >> 8),
        static_cast<std::uint8_t>(length >> 16),
        static_cast<std::uint8_t>(length >> 24)
    };
    if (!writeAll(pipe_write, prefix, sizeof(prefix), active)
        || !writeAll(pipe_write, data.data(), data.size(), active)) {
        active.store(false);
        return false;
    }
    return true;
}

void CommunicationNamedPipes::close() {
    active.store(false);
    if (listen_thread.joinable() && listen_thread.get_id() != std::this_thread::get_id())
        listen_thread.join();
    if (pipe_read != -1) {
        ::close(pipe_read);
        pipe_read = -1;
    }
    if (pipe_write != -1) {
        ::close(pipe_write);
        pipe_write = -1;
    }
}

bool CommunicationNamedPipes::sendResult(const std::vector<std::uint8_t>& data) {
    if (!active.load()) return false;
    TLV tlv(0x30, data);
    return putData(tlv.genBytes());
}

bool CommunicationNamedPipes::sendError(const std::vector<std::uint8_t>& data) {
    if (!active.load()) return false;
    TLV tlv(0x32, data);
    return putData(tlv.genBytes());
}

bool CommunicationNamedPipes::sendReturnSuccess() {
    if (!active.load()) return false;
    TLV tlv(0x33);
    return putData(tlv.genBytes());
}

bool CommunicationNamedPipes::sendReturnFailed() {
    if (!active.load()) return false;
    TLV tlv(0x34);
    return putData(tlv.genBytes());
}

bool CommunicationNamedPipes::sendConf_ongoingResult() {
    if (!active.load()) return false;
    TLV tlv(0x31);
    tlv.addChild(std::shared_ptr<TLV>(new TLV(0x01, (PVOID)"\x01", 1)));
    return putData(tlv.genBytes());
}

bool CommunicationNamedPipes::sendConf_relayInBlocks() {
    if (!active.load()) return false;
    TLV tlv(0x31);
    tlv.addChild(std::shared_ptr<TLV>(new TLV(0x02, (PVOID)"\x01", 1)));
    return putData(tlv.genBytes());
}

bool CommunicationNamedPipes::sendConf_stoppable(std::uint32_t waitTime) {
    if (!active.load()) return false;
    std::uint8_t encoded[4] = {
        static_cast<std::uint8_t>(waitTime),
        static_cast<std::uint8_t>(waitTime >> 8),
        static_cast<std::uint8_t>(waitTime >> 16),
        static_cast<std::uint8_t>(waitTime >> 24)
    };
    TLV tlv(0x31);
    tlv.addChild(std::shared_ptr<TLV>(new TLV(0x03, encoded, sizeof(encoded))));
    return putData(tlv.genBytes());
}

void CommunicationNamedPipes::setCallbackNewData(
    std::function<void(const std::vector<std::uint8_t>&)> callbackIn) {
    callbackNewData = std::move(callbackIn);
    startListenerIfNeeded();
}

void CommunicationNamedPipes::setCallbackStop(std::function<void()> callbackIn) {
    callbackStop = std::move(callbackIn);
    startListenerIfNeeded();
}

void CommunicationNamedPipes::startListenerIfNeeded() {
    if (!active.load() || listenerStarted || (!callbackNewData && !callbackStop)) return;
    listen_thread = std::thread(&CommunicationNamedPipes::listenForMessages, this);
    listenerStarted = true;
}

void CommunicationNamedPipes::listenForMessages() {
    try {
        while (active.load()) {
            const std::vector<std::uint8_t> frame = getData();
            if (!active.load()) break;
            const std::uint32_t payloadLength = frame.size() >= 5
                ? static_cast<std::uint32_t>(frame[1])
                    | (static_cast<std::uint32_t>(frame[2]) << 8)
                    | (static_cast<std::uint32_t>(frame[3]) << 16)
                    | (static_cast<std::uint32_t>(frame[4]) << 24)
                : 0;
            TLV tlv;
            if (frame.size() < 5 || (frame[0] & TLV_PARENT_TYPE_FLAG) != 0
                || payloadLength != frame.size() - 5 || !tlv.load(frame)
                || tlv.isParent() || tlv.getTotalLength() != frame.size()) {
                active.store(false);
                break;
            }
            if (tlv.getType() == 0x39 && callbackNewData) {
                try { callbackNewData(tlv.getValue()); }
                catch (...) { active.store(false); }
            } else if (tlv.getType() == 0x3f && callbackStop) {
                if (tlv.getValueLength() != 0) {
                    active.store(false);
                    break;
                }
                try { callbackStop(); }
                catch (...) { active.store(false); }
            }
        }
    } catch (...) {
        active.store(false);
    }
}
