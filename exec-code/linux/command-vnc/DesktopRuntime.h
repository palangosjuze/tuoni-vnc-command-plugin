#pragma once

#include "../common/CommunicationNamedPipes.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace DesktopRuntime {

struct Configuration {
    bool inputEnabled;
    bool clipboardEnabled;
    std::uint8_t maximumFramesPerSecond;
    std::uint16_t serverPort;
    std::string serverAddress;
};

bool decodeConfiguration(const std::vector<std::uint8_t>& bytes,
    Configuration& output, std::string& error);

struct RelayRecord {
    std::uint8_t type;
    std::vector<std::uint8_t> payload;
};

class RelayQueue {
public:
    RelayQueue();
    void accept(const std::vector<std::uint8_t>& bytes);
    // Ends the session because the operator stopped it through Tuoni. This is
    // an operator action rather than a fault, so the reason is kept apart from
    // requestStop(), which only contains failures.
    void requestOperatorStop();
    void requestStop();
    void requestGracefulStop();
    bool pop(RelayRecord& record, unsigned int waitMilliseconds);
    bool isStopped() const { return stopped_.load(); }
    // True only after requestOperatorStop(); the session then completes cleanly.
    bool isOperatorStopped() const { return operatorStop_.load(); }
    bool isGracefullyStopped() const { return gracefulStop_.load(); }
    bool failed(std::string& error) const;

private:
    void setFailure(const char* error);

    mutable std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<RelayRecord> records_;
    std::size_t queuedBytes_;
    std::atomic<bool> stopped_;
    std::atomic<bool> operatorStop_;
    std::atomic<bool> gracefulStop_;
    bool invalid_;
    std::string error_;
};

bool run(const Configuration& configuration, CommunicationNamedPipes& pipe,
    RelayQueue& input, std::string& error);

} // namespace DesktopRuntime
