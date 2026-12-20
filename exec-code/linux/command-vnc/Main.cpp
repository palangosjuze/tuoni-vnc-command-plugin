#include "DesktopRuntime.h"

#include <string>
#include <vector>

extern "C" __attribute__((visibility("default"))) void run(
    char* pipeNameRead, char* pipeNameWrite) {
    if (pipeNameRead == NULL || pipeNameWrite == NULL) return;

    try {
        DesktopRuntime::RelayQueue input;
        CommunicationNamedPipes pipe(pipeNameRead, pipeNameWrite);
        pipe.setCallbackNewData([&input](const std::vector<std::uint8_t>& bytes) {
            try { input.accept(bytes); }
            catch (...) { input.requestStop(); }
        });
        pipe.setCallbackStop([&input]() { input.requestOperatorStop(); });

        bool succeeded = false;
        std::string error;
        try {
            std::vector<std::uint8_t> configurationBytes;
            DesktopRuntime::Configuration configuration;
            if (!pipe.connect(configurationBytes)) {
                error = "Unable to establish the command transport";
            } else if (!DesktopRuntime::decodeConfiguration(
                    configurationBytes, configuration, error)) {
                succeeded = false;
            } else if (!pipe.sendConf_ongoingResult()
                || !pipe.sendConf_relayInBlocks()
                || !pipe.sendConf_stoppable(10000u)) {
                error = "Unable to configure the command transport";
            } else {
                succeeded = DesktopRuntime::run(configuration, pipe, input, error);
            }
        } catch (...) {
            try { error = "The remote desktop operation failed"; } catch (...) { }
            succeeded = false;
        }

        input.requestStop();
        if (!succeeded && pipe.isConnected() && !error.empty()) {
            try {
                const std::vector<std::uint8_t> message(error.begin(), error.end());
                (void)pipe.sendError(message);
            } catch (...) { }
        }
        if (pipe.isConnected()) {
            const bool reported = succeeded
                ? pipe.sendReturnSuccess() : pipe.sendReturnFailed();
            if (!reported) input.requestStop();
        }
        pipe.close();
    } catch (...) {
        // The hosting process owns this thread and must remain alive.
    }
}

// Tuoni's native-lib loader calls run() directly. An agent that cannot receive
// exec units (it advertises no exec-unit capabilities) gets this library through
// the legacy shellcode form instead, loads it with dlopen(), and calls main()
// with the same two FIFO paths as argv[1] (read) and argv[2] (write).
extern "C" __attribute__((visibility("default"))) int main(int argc, char** argv) {
    if (argc < 3 || argv == NULL || argv[1] == NULL || argv[2] == NULL) return 1;
    run(argv[1], argv[2]);
    return 0;
}
