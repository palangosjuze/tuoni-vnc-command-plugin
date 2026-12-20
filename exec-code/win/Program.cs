using System;
using System.IO;
using System.Text;
using ExecUnitUtils;

namespace VncCommandExecUnit
{
    public static class Program
    {
        // Reflection entry point for DOTNET_DLL; wait for all work before returning.
        public static void start(string[] args)
        {
            Main(args);
        }

        private static int Main(string[] args)
        {
            if (args == null || args.Length != 1 || string.IsNullOrWhiteSpace(args[0]))
                return 1;
            string pipeName = args[0];
            CommunicationNamedPipesCommand pipe = null;
            RelayRecordQueue relay = new RelayRecordQueue();
            bool succeeded = false;
            int exitCode = 1;
            try
            {
                // Keep ownership local to this invocation, including failed startup.
                pipe = new CommunicationNamedPipesCommand(pipeName,
                    delegate(byte[] update)
                    {
                        try { relay.AcceptUpdate(update); }
                        catch (Exception) { relay.Fail("The VNC relay callback failed."); }
                    },
                    delegate
                    {
                        try { relay.RequestStop(); }
                        catch (Exception) { relay.Fail("The VNC stop callback failed."); }
                    });
                VncConfiguration configuration = Initialize(pipe);
                Execute(pipe, relay, configuration);
                succeeded = true;
            }
            catch (Exception error)
            {
                // Diagnostic reporting is optional; it must not bypass completion.
                if (pipe != null)
                {
                    try { pipe.sendError(Encoding.UTF8.GetBytes(error.Message)); }
                    catch (Exception) { }
                }
            }
            finally
            {
                if (pipe != null)
                {
                    relay.StopAccepting();
                    try
                    {
                        bool reported = Complete(pipe, succeeded);
                        exitCode = succeeded && reported ? 0 : 1;
                    }
                    catch (Exception) { exitCode = 1; }
                    finally { Cleanup(pipe); }
                }
            }
            return exitCode;
        }

        private static VncConfiguration Initialize(CommunicationNamedPipesCommand pipe)
        {
            byte[] payload = pipe.Connect(10000);
            if (payload == null)
                throw new IOException("Unable to receive command configuration.");
            return VncConfiguration.Decode(payload);
        }

        private static void Execute(CommunicationNamedPipesCommand pipe, RelayRecordQueue relay,
            VncConfiguration configuration)
        {
            if (!pipe.sendConf_ongoingResult()
                || !pipe.sendConf_relayInBlocks()
                || !pipe.sendConf_stopWait(5000))
            {
                throw new IOException("Unable to configure the VNC beacon relay.");
            }
            byte[] notice = Encoding.UTF8.GetBytes("Waiting for one VNC viewer.");
            string desktopAccess = NativeBridge.DescribeDesktopAccess();
            if (desktopAccess != null)
            {
                // A session-0 or non-interactive beacon has no desktop to show:
                // publish the cause, then fail instead of stalling on capture.
                pipe.sendResult(RelayRecordQueue.EncodeNotice(
                    Encoding.UTF8.GetBytes(desktopAccess)));
                throw new IOException(desktopAccess);
            }
            if (!pipe.sendResult(RelayRecordQueue.EncodeNotice(notice)))
                throw new IOException("Unable to publish the VNC relay endpoint state.");

            using (RfbSession session = new RfbSession(pipe, relay, configuration))
            {
                if (!session.Run())
                {
                    // A Tuoni stop request is an operator action: the session ended
                    // cleanly, so it completes instead of failing.
                    if (relay.StopRequested && relay.Failure == null)
                    {
                        if (!pipe.sendResult(RelayRecordQueue.EncodeNotice(Encoding.UTF8.GetBytes(
                                "Desktop session stopped by the operator."))))
                            throw new IOException("Unable to publish the stopped state.");
                        return;
                    }
                    throw new IOException(session.LastError ?? "The VNC session failed.");
                }
            }
        }

        private static bool Complete(CommunicationNamedPipesCommand pipe, bool succeeded)
        {
            // Exactly one terminal attempt; never replay a failed/partial frame.
            return succeeded ? pipe.sendReturnSuccess() : pipe.sendReturnFailed();
        }

        private static void Cleanup(CommunicationNamedPipesCommand pipe)
        {
            // Stop and join any operation workers added to Execute before completion.
            // No invocation-owned work may survive return to the agent host.
            try { pipe.Dispose(); }
            catch (Exception) { }
        }
    }
}
