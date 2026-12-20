using System;
using System.Collections.Generic;
using System.Threading;

namespace VncCommandExecUnit
{
    internal enum RelayRecordType : byte
    {
        Attach = 1,
        Data = 2,
        Detach = 3,
        Notice = 4,
        Shutdown = 5
    }

    internal sealed class RelayRecord
    {
        internal RelayRecordType Type { get; private set; }
        internal byte[] Payload { get; private set; }

        internal RelayRecord(RelayRecordType type, byte[] payload)
        {
            Type = type;
            Payload = payload;
        }
    }

    internal sealed class RelayRecordQueue
    {
        internal const int MaximumRecordPayload = 262144;
        // The agent delivers viewer input in beacon-sized bursts, one record per
        // pointer event. A burst that arrives while a frame is being relayed must
        // wait for the RFB thread instead of failing the command.
        private const int MaximumQueuedBytes = MaximumRecordPayload * 64;
        private const int MaximumQueuedRecords = 4096;
        private const int MaximumRecordsPerUpdate = 4096;

        private readonly object _sync = new object();
        private readonly Queue<RelayRecord> _records = new Queue<RelayRecord>();
        private int _queuedBytes;
        private bool _accepting = true;
        private bool _stopRequested;
        private bool _shutdownRequested;
        private string _failure;

        internal void AcceptUpdate(byte[] update)
        {
            if (update == null)
            {
                Fail("VNC relay update is missing.");
                return;
            }

            try
            {
                List<RelayRecord> parsed = new List<RelayRecord>();
                int copiedBytes = 0;
                int recordCount = 0;
                int offset = 0;
                while (offset < update.Length)
                {
                    if (recordCount >= MaximumRecordsPerUpdate || update.Length - offset < 5)
                    {
                        Fail("VNC relay update contains too many or truncated records.");
                        return;
                    }
                    ++recordCount;
                    RelayRecordType type = (RelayRecordType)update[offset];
                    uint unsignedLength = (uint)(update[offset + 1]
                        | (update[offset + 2] << 8)
                        | (update[offset + 3] << 16)
                        | (update[offset + 4] << 24));
                    offset += 5;
                    if (unsignedLength > MaximumRecordPayload
                        || unsignedLength > (uint)(update.Length - offset))
                    {
                        Fail("VNC relay record length is invalid.");
                        return;
                    }
                    int length = (int)unsignedLength;
                    if (type != RelayRecordType.Attach && type != RelayRecordType.Data
                        && type != RelayRecordType.Detach && type != RelayRecordType.Shutdown)
                    {
                        Fail("VNC relay update contains an unsupported record type.");
                        return;
                    }
                    if ((type == RelayRecordType.Attach || type == RelayRecordType.Detach
                        || type == RelayRecordType.Shutdown) && length != 0)
                    {
                        Fail("VNC lifecycle records must be empty.");
                        return;
                    }
                    if (type == RelayRecordType.Shutdown
                        && (parsed.Count != 0 || update.Length != 5))
                    {
                        Fail("SHUTDOWN must be the only VNC relay record.");
                        return;
                    }

                    if (length > MaximumQueuedBytes - copiedBytes - 5)
                    {
                        Fail("VNC relay update exceeds the queued-byte limit.");
                        return;
                    }

                    byte[] payload = new byte[length];
                    if (length != 0)
                        Buffer.BlockCopy(update, offset, payload, 0, length);
                    // Empty stream data carries no state; accepting it as a no-op
                    // avoids an empty record consuming a queue slot indefinitely.
                    if (type != RelayRecordType.Data || length != 0)
                    {
                        parsed.Add(new RelayRecord(type, payload));
                        copiedBytes += length + 5;
                    }
                    offset += length;
                }
                if (recordCount == 0)
                {
                    Fail("VNC relay update contains no complete record.");
                    return;
                }

                if (parsed.Count == 1 && parsed[0].Type == RelayRecordType.Shutdown)
                {
                    lock (_sync)
                    {
                        if (!_accepting || _stopRequested || _failure != null)
                            return;
                        _accepting = false;
                        _shutdownRequested = true;
                        _records.Clear();
                        _queuedBytes = 0;
                        Monitor.PulseAll(_sync);
                    }
                    return;
                }

                lock (_sync)
                {
                    if (!_accepting)
                        return;
                    if (parsed.Count > MaximumQueuedRecords - _records.Count
                        || copiedBytes > MaximumQueuedBytes - _queuedBytes)
                    {
                        SetFailureLocked("VNC relay input queue exceeded its byte limit.");
                        Monitor.PulseAll(_sync);
                        return;
                    }
                    for (int i = 0; i < parsed.Count; ++i)
                        _records.Enqueue(parsed[i]);
                    _queuedBytes += copiedBytes;
                    Monitor.PulseAll(_sync);
                }
            }
            catch (Exception)
            {
                Fail("VNC relay update could not be copied into the input queue.");
            }
        }

        internal void RequestStop()
        {
            lock (_sync)
            {
                _stopRequested = true;
                _accepting = false;
                Monitor.PulseAll(_sync);
            }
        }

        internal void StopAccepting()
        {
            lock (_sync)
            {
                _accepting = false;
                Monitor.PulseAll(_sync);
            }
        }

        internal void Fail(string message)
        {
            lock (_sync)
            {
                SetFailureLocked(message);
                Monitor.PulseAll(_sync);
            }
        }

        private void SetFailureLocked(string message)
        {
            if (_failure == null)
                _failure = message;
            _accepting = false;
        }

        internal bool TryTake(out RelayRecord record)
        {
            lock (_sync)
            {
                if (_records.Count == 0)
                {
                    record = null;
                    return false;
                }
                record = _records.Dequeue();
                _queuedBytes -= record.Payload.Length + 5;
                return true;
            }
        }

        internal void WaitForSignal(int milliseconds)
        {
            lock (_sync)
            {
                if (_records.Count == 0 && _failure == null && !_stopRequested
                    && !_shutdownRequested
                    && milliseconds > 0)
                {
                    Monitor.Wait(_sync, milliseconds);
                }
            }
        }

        internal bool StopRequested
        {
            get { lock (_sync) { return _stopRequested; } }
        }

        internal bool ShutdownRequested
        {
            get { lock (_sync) { return _shutdownRequested; } }
        }

        internal string Failure
        {
            get { lock (_sync) { return _failure; } }
        }

        internal static byte[] Encode(RelayRecordType type, byte[] payload, int offset, int length)
        {
            if (payload == null || offset < 0 || length < 0
                || offset > payload.Length - length || length > MaximumRecordPayload)
            {
                throw new ArgumentException("Invalid outgoing VNC relay record.");
            }
            byte[] record = new byte[5 + length];
            record[0] = (byte)type;
            record[1] = (byte)length;
            record[2] = (byte)(length >> 8);
            record[3] = (byte)(length >> 16);
            record[4] = (byte)(length >> 24);
            if (length != 0)
                Buffer.BlockCopy(payload, offset, record, 5, length);
            return record;
        }

        internal static byte[] EncodeNotice(byte[] utf8)
        {
            return Encode(RelayRecordType.Notice, utf8, 0, utf8.Length);
        }
    }
}
