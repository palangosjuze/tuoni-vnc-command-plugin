#include "VncRuntime.h"
#include "CommandEntry.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace
{
    void sendDiagnostic(
        ExecUnitUtils::CommunicationNamedPipesCommand& pipe,
        const char* message) noexcept
    {
        if (message == nullptr || !pipe.IsActive())
            return;
        try
        {
            const std::size_t length = std::strlen(message);
            const std::vector<std::uint8_t> bytes(message, message + length);
            (void)pipe.sendError(bytes);
        }
        catch (...)
        {
            // Defensive containment for allocation/runtime failure only. A still
            // usable channel proceeds to the minimal failure terminal below.
        }
    }
}

void RunVncInvocation(const char* pipeName) noexcept
{
    try
    {
        if (pipeName == nullptr || *pipeName == '\0')
            return;

        VncRelayQueue queue;
        if (!queue.usable())
            return;

        auto options = ExecUnitUtils::CommunicationNamedPipesOptions::structuredCommand();
        options.maxInboundFrameBytes = 64u * 1024u * 1024u;
        ExecUnitUtils::CommunicationNamedPipesCommand pipe(
            pipeName,
            [&queue](const std::vector<std::uint8_t>& bytes)
            {
                (void)queue.enqueue(bytes);
            },
            [&queue]()
            {
                queue.requestStop();
            },
            options);

        bool connected = false;
        bool success = false;
        bool operatorStop = false;
        const char* diagnostic = "Desktop session failed.";
        char reason[192]{};
        try
        {
            std::vector<std::uint8_t> payload;
            connected = pipe.TryConnect(payload);
            VncRuntimeConfiguration configuration{};
            if (connected && !DecodeVncRuntimeConfiguration(payload, configuration))
                diagnostic = "Invalid desktop-session configuration.";
            else if (connected && (!pipe.sendConf_ongoingResult()
                || !pipe.sendConf_relayInBlocks()
                || !pipe.sendConf_stoppable(5000u)))
                diagnostic = "Could not configure desktop relay.";
            else if (connected && !VncInteractiveDesktopAvailable(reason, sizeof(reason)))
            {
                // A session-0 or non-interactive beacon has no desktop to show.
                // Fail at once with the cause in the command output instead of
                // an unexplained capture failure after a viewer connects.
                (void)SendVncNotice(pipe, reason);
                diagnostic = reason;
            }
            else if (connected && !SendVncNotice(pipe, "Waiting for an interactive viewer."))
                diagnostic = "Could not publish desktop-session state.";
            else if (connected)
            {
                success = RunVncRuntime(pipe, queue, configuration, reason, sizeof(reason));
                // A Tuoni stop request is an operator action, not a fault: the
                // session shut down cleanly, so it completes with a clean result.
                operatorStop = !success && queue.stopRequested() && !queue.failed();
                if (!success && !operatorStop && reason[0] != '\0')
                    diagnostic = reason;
            }
        }
        catch (...)
        {
            diagnostic = "Desktop session encountered a runtime failure.";
        }

        if (connected && pipe.IsActive() && !success && !operatorStop)
            sendDiagnostic(pipe, diagnostic);
        if (connected && pipe.IsActive() && operatorStop)
            (void)SendVncNotice(pipe, "Desktop session stopped by the operator.");
        if (connected && pipe.IsActive())
        {
            const bool terminalReported = (success || operatorStop)
                ? pipe.sendReturnSuccess() : pipe.sendReturnFailed();
            if (!terminalReported)
                queue.requestFailure();
        }
        // The scoped pipe cancels and joins its reader here while queue callbacks
        // and all desktop state remain alive. No result is emitted after terminal.
    }
    catch (...)
    {
        // Dependency/runtime containment: no C++ exception crosses the C export.
    }
}

#if !defined(VNC_SHELLCODE_INPUT)
extern "C" __declspec(dllexport) void __cdecl start(const char* pipeName)
{
    RunVncInvocation(pipeName);
}
#endif
