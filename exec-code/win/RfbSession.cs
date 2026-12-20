using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using ExecUnitUtils;

namespace VncCommandExecUnit
{
    internal sealed class RfbSession : IDisposable
    {
        private const int MaximumClipboardBytes = RelayRecordQueue.MaximumRecordPayload;
        private const int MaximumInputBytes = RelayRecordQueue.MaximumRecordPayload * 2;
        private const int TileSize = 64;
        private static readonly byte[] ProtocolVersion = {
            (byte)'R', (byte)'F', (byte)'B', (byte)' ', (byte)'0', (byte)'0',
            (byte)'3', (byte)'.', (byte)'0', (byte)'0', (byte)'8', (byte)'\n'
        };

        private readonly CommunicationNamedPipesCommand _pipe;
        private readonly RelayRecordQueue _records;
        private readonly VncConfiguration _configuration;
        private readonly RfbInputBuffer _input = new RfbInputBuffer(MaximumInputBytes);
        private readonly int _frameIntervalMilliseconds;
        private Win32Desktop _desktop;
        private RfbPixelFormat _pixelFormat = RfbPixelFormat.Default;
        private bool _attached;
        private bool _shutdown;
        // Control record taken while a frame was being sent; the main loop keeps it.
        private RelayRecord _deferredRecord;
        private bool _hasDeferredRecord;
        private bool _inputNoticeSent;
        private bool _disposed;
        private int _handshakeState;
        private bool _rawAllowed = true;
        private bool _desktopResizeAllowed;
        private bool _updatePending;
        private bool _pendingIncremental;
        private int _pendingX;
        private int _pendingY;
        private int _pendingWidth;
        private int _pendingHeight;
        private int _nextFrameTick;
        private int _frameLeft;
        private int _frameTop;
        private int _frameWidth;
        private int _frameHeight;
        private byte[] _baseline;
        private bool[] _knownTiles;
        private int _tileColumns;

        internal string LastError { get; private set; }

        internal RfbSession(CommunicationNamedPipesCommand pipe, RelayRecordQueue records,
            VncConfiguration configuration)
        {
            _pipe = pipe;
            _records = records;
            _configuration = configuration;
            _frameIntervalMilliseconds = Math.Max(1,
                1000 / configuration.MaxFramesPerSecond);
            _nextFrameTick = Environment.TickCount;
        }

        internal bool Run()
        {
            bool result = false;
            try
            {
                result = RunCore();
            }
            catch (Exception error)
            {
                result = Fail(string.IsNullOrEmpty(error.Message)
                    ? "The VNC session failed." : error.Message);
            }
            finally
            {
                if (!ResetViewerSession())
                    result = false;
                _records.StopAccepting();
            }
            return result;
        }

        private bool RunCore()
        {
                while (true)
                {
                    string queueFailure = _records.Failure;
                    if (queueFailure != null)
                        return Fail(queueFailure);
                    if (_records.StopRequested)
                        return Fail("The VNC session was stopped by the operator.");
                    if (_records.ShutdownRequested)
                        return true;
                    if (!_pipe.IsActive)
                        return Fail("The beacon relay disconnected before graceful job shutdown.");
                    if (_hasDeferredRecord)
                    {
                        RelayRecord deferred = _deferredRecord;
                        _deferredRecord = null;
                        _hasDeferredRecord = false;
                        if (!HandleRelayRecord(deferred))
                            return false;
                        continue;
                    }
                    PublishInputNotice();

                    RelayRecord record;
                    bool processedRecord = false;
                    while (_records.TryTake(out record))
                    {
                        processedRecord = true;
                        if (!HandleRelayRecord(record))
                            return false;
                        if (_shutdown)
                            break;
                    }
                    if (_shutdown)
                        continue;

                    int now = Environment.TickCount;
                    if (_updatePending && IsDue(now, _nextFrameTick))
                    {
                        if (!SendPendingUpdate())
                            return false;
                        _nextFrameTick = unchecked(Environment.TickCount
                            + _frameIntervalMilliseconds);
                        continue;
                    }

                    int wait = 200;
                    if (_updatePending)
                    {
                        int remaining = unchecked(_nextFrameTick - now);
                        if (remaining > 0 && remaining < wait)
                            wait = remaining;
                        else if (remaining <= 0)
                            wait = 1;
                    }
                    if (!processedRecord)
                    {
                        // Keep applying viewer input while pacing the next frame
                        // instead of sleeping through it.
                        while (wait > 0)
                        {
                            int slice = Math.Min(wait, 10);
                            _records.WaitForSignal(slice);
                            wait -= slice;
                            if (!PumpInput())
                                return false;
                            if (_shutdown || _hasDeferredRecord)
                                break;
                        }
                    }
                }
        }

        // Applies viewer input that queued up while the RFB thread waits or sends
        // a frame, so a click is not delayed behind the frame it caused. Control
        // records and other client messages keep their order for the main loop.
        private bool PumpInput()
        {
            for (int guard = 0; guard < 1024; guard++)
            {
                if (_shutdown)
                    return true;
                RelayRecord record;
                if (!_records.TryTake(out record))
                    return true;
                if (record.Type == RelayRecordType.Shutdown)
                {
                    _shutdown = true;
                    return true;
                }
                if (record.Type != RelayRecordType.Data)
                {
                    _deferredRecord = record;
                    _hasDeferredRecord = true;
                    return true;
                }
                if (!_attached)
                {
                    _deferredRecord = record;
                    _hasDeferredRecord = true;
                    return true;
                }
                if (!_input.Append(record.Payload))
                    return Fail("The VNC client stream exceeded its pending-byte limit.");
                if (_input.Count < 1)
                    continue;
                byte type = _input.GetByte(0);
                if (type != 3 && type != 4 && type != 5)
                    return true;
                bool consumed;
                if (!ProcessOneClientMessage(out consumed))
                    return false;
            }
            return true;
        }

        // The target refuses SendInput without a usable error when an elevated or
        // secure window owns the foreground; say so once and keep the session.
        private void PublishInputNotice()
        {
            if (_inputNoticeSent || !_attached || _desktop == null || !_desktop.TakeInputRejected())
                return;
            _inputNoticeSent = true;
            try
            {
                _pipe.sendResult(RelayRecordQueue.EncodeNotice(Encoding.UTF8.GetBytes(
                    "The target refused simulated input: an elevated or secure window owns the foreground.")));
            }
            catch (Exception) { }
        }

        private bool HandleRelayRecord(RelayRecord record)
        {
            if (record.Type == RelayRecordType.Attach)
            {
                if (_attached)
                    return Fail("Only one VNC viewer may attach to a command invocation.");
                _desktop = new Win32Desktop();
                _attached = true;
                if (!SendRfb(ProtocolVersion, 0, ProtocolVersion.Length))
                    return Fail("The RFB protocol banner could not be relayed.");
                return true;
            }
            if (record.Type == RelayRecordType.Shutdown)
            {
                _shutdown = true;
                return true;
            }
            if (!_attached)
                return Fail("VNC stream data arrived before the viewer attached.");

            if (record.Type == RelayRecordType.Detach)
            {
                if (!ResetViewerSession())
                    return false;
                return SendWaitingNotice();
            }
            if (record.Type != RelayRecordType.Data)
                return Fail("Unsupported VNC relay record direction.");
            if (!_input.Append(record.Payload))
                return Fail("The VNC client stream exceeded its pending-byte limit.");

            bool consumed;
            do
            {
                if (!ProcessOneClientMessage(out consumed))
                    return false;
            }
            while (consumed);
            return true;
        }

        private bool ProcessOneClientMessage(out bool consumed)
        {
            consumed = false;
            if (_records.ShutdownRequested)
            {
                _shutdown = true;
                return true;
            }
            if (_handshakeState == 0)
            {
                if (_input.Count < ProtocolVersion.Length)
                    return true;
                for (int i = 0; i < ProtocolVersion.Length; ++i)
                {
                    if (_input.GetByte(i) != ProtocolVersion[i])
                        return Fail("The viewer did not negotiate the required RFB 3.8 profile.");
                }
                _input.Consume(ProtocolVersion.Length);
                byte[] security = { 1, 1 };
                if (!SendRfb(security, 0, security.Length))
                    return Fail("The RFB security offer could not be relayed.");
                _handshakeState = 1;
                consumed = true;
                return true;
            }
            if (_handshakeState == 1)
            {
                if (_input.Count < 1)
                    return true;
                if (_input.GetByte(0) != 1)
                    return Fail("The viewer selected an unsupported RFB security type.");
                _input.Consume(1);
                byte[] accepted = { 0, 0, 0, 0 };
                if (!SendRfb(accepted, 0, accepted.Length))
                    return Fail("The RFB security result could not be relayed.");
                _handshakeState = 2;
                consumed = true;
                return true;
            }
            if (_handshakeState == 2)
            {
                if (_input.Count < 1)
                    return true;
                _input.Consume(1);
                DesktopFrame frame;
                string error;
                if (!_desktop.TryCapture(out frame, out error))
                    return Fail(error);
                if (!SendServerInitialization(frame))
                    return false;
                ResetBaseline(frame);
                _handshakeState = 3;
                consumed = true;
                return true;
            }

            if (_input.Count < 1)
                return true;
            switch (_input.GetByte(0))
            {
                case 0: return ProcessPixelFormat(out consumed);
                case 2: return ProcessEncodings(out consumed);
                case 3: return ProcessUpdateRequest(out consumed);
                case 4: return ProcessKeyEvent(out consumed);
                case 5: return ProcessPointerEvent(out consumed);
                case 6: return ProcessClipboardEvent(out consumed);
                default: return Fail("The viewer sent an unsupported RFB client message.");
            }
        }

        private bool ProcessPixelFormat(out bool consumed)
        {
            consumed = false;
            if (_input.Count < 20)
                return true;
            if (_input.GetByte(1) != 0 || _input.GetByte(2) != 0
                || _input.GetByte(3) != 0)
                return Fail("The RFB pixel-format message padding is invalid.");
            RfbPixelFormat candidate;
            if (!RfbPixelFormat.TryRead(_input, 4, out candidate))
                return Fail("The viewer requested an invalid RFB pixel format.");
            _pixelFormat = candidate;
            _input.Consume(20);
            consumed = true;
            return true;
        }

        private bool ProcessEncodings(out bool consumed)
        {
            consumed = false;
            if (_input.Count < 4)
                return true;
            int count = _input.ReadUInt16(2);
            if (_input.GetByte(1) != 0 || count > 1024)
                return Fail("The viewer supplied too many RFB encodings.");
            int length = 4 + count * 4;
            if (_input.Count < length)
                return true;
            _rawAllowed = false;
            _desktopResizeAllowed = false;
            for (int i = 0; i < count; ++i)
            {
                int encoding = unchecked((int)_input.ReadUInt32(4 + i * 4));
                if (encoding == 0)
                    _rawAllowed = true;
                else if (encoding == -223)
                    _desktopResizeAllowed = true;
            }
            _input.Consume(length);
            consumed = true;
            return true;
        }

        private bool ProcessUpdateRequest(out bool consumed)
        {
            consumed = false;
            if (_input.Count < 10)
                return true;
            int incrementalValue = _input.GetByte(1);
            if (incrementalValue > 1)
                return Fail("The RFB update request has an invalid incremental flag.");
            int x = _input.ReadUInt16(2);
            int y = _input.ReadUInt16(4);
            int width = _input.ReadUInt16(6);
            int height = _input.ReadUInt16(8);
            QueueUpdate(x, y, width, height, incrementalValue == 1);
            _input.Consume(10);
            consumed = true;
            return true;
        }

        private void QueueUpdate(int x, int y, int width, int height, bool incremental)
        {
            if (!_updatePending)
            {
                _pendingX = x;
                _pendingY = y;
                _pendingWidth = width;
                _pendingHeight = height;
                _pendingIncremental = incremental;
                _updatePending = true;
                return;
            }

            long right = Math.Max((long)_pendingX + _pendingWidth, (long)x + width);
            long bottom = Math.Max((long)_pendingY + _pendingHeight, (long)y + height);
            int left = Math.Min(_pendingX, x);
            int top = Math.Min(_pendingY, y);
            _pendingX = left;
            _pendingY = top;
            _pendingWidth = (int)Math.Min(65535L, right - left);
            _pendingHeight = (int)Math.Min(65535L, bottom - top);
            _pendingIncremental = _pendingIncremental && incremental;
        }

        private bool ProcessKeyEvent(out bool consumed)
        {
            consumed = false;
            if (_input.Count < 8)
                return true;
            int down = _input.GetByte(1);
            if (down > 1 || _input.GetByte(2) != 0 || _input.GetByte(3) != 0)
                return Fail("The RFB key event has an invalid direction flag.");
            uint key = _input.ReadUInt32(4);
            if (_configuration.InputEnabled)
            {
                string error;
                // An unsupported keysym or a refused SendInput drops only this
                // event; the desktop session itself is unaffected.
                _desktop.TryApplyKey(key, down == 1, out error);
            }
            _input.Consume(8);
            consumed = true;
            return true;
        }

        private bool ProcessPointerEvent(out bool consumed)
        {
            consumed = false;
            if (_input.Count < 6)
                return true;
            if (_configuration.InputEnabled)
            {
                // Moves queued with the same button mask collapse into the newest
                // position; button transitions keep their exact coordinates.
                while (_input.Count >= 12 && _input.GetByte(6) == 5
                    && _input.GetByte(7) == _input.GetByte(1))
                {
                    _input.Consume(6);
                }
                string error;
                if (!_desktop.TryApplyPointer(_input.GetByte(1), _input.ReadUInt16(2),
                    _input.ReadUInt16(4), out error))
                {
                    return Fail(error);
                }
            }
            _input.Consume(6);
            consumed = true;
            return true;
        }

        private bool ProcessClipboardEvent(out bool consumed)
        {
            consumed = false;
            if (_input.Count < 8)
                return true;
            if (_input.GetByte(1) != 0 || _input.GetByte(2) != 0
                || _input.GetByte(3) != 0)
            {
                return Fail("The RFB clipboard message padding is invalid.");
            }
            uint unsignedLength = _input.ReadUInt32(4);
            if (unsignedLength > MaximumClipboardBytes)
                return Fail("The RFB clipboard value exceeds the supported byte limit.");
            int length = (int)unsignedLength;
            if (_input.Count < 8 + length)
                return true;
            if (_configuration.InputEnabled && _configuration.ClipboardEnabled)
            {
                byte[] text = _input.Copy(8, length);
                string error;
                if (!_desktop.TrySetClipboard(text, out error))
                    return Fail(error);
            }
            _input.Consume(8 + length);
            consumed = true;
            return true;
        }

        private bool SendServerInitialization(DesktopFrame frame)
        {
            byte[] name = Encoding.UTF8.GetBytes("Current user desktop");
            byte[] message = new byte[24 + name.Length];
            WriteUInt16(message, 0, frame.Width);
            WriteUInt16(message, 2, frame.Height);
            RfbPixelFormat.Default.Write(message, 4);
            WriteUInt32(message, 20, (uint)name.Length);
            Buffer.BlockCopy(name, 0, message, 24, name.Length);
            _frameLeft = frame.Left;
            _frameTop = frame.Top;
            _frameWidth = frame.Width;
            _frameHeight = frame.Height;
            if (!SendRfb(message, 0, message.Length))
                return Fail("The RFB server initialization could not be relayed.");
            return true;
        }

        private bool SendWaitingNotice()
        {
            if (_records.ShutdownRequested)
            {
                _shutdown = true;
                return true;
            }
            byte[] message = Encoding.UTF8.GetBytes("Waiting for one VNC viewer.");
            if (!_pipe.sendResult(RelayRecordQueue.EncodeNotice(message)))
                return Fail("The VNC waiting state could not be relayed.");
            return true;
        }

        private bool ResetViewerSession()
        {
            bool released = true;
            if (_desktop != null)
            {
                string error;
                try { released = _desktop.TryReleaseInputs(out error); }
                catch (Exception) { released = false; error = null; }
                if (!released && LastError == null)
                    LastError = string.IsNullOrEmpty(error)
                        ? "The current desktop input could not be released." : error;
                try { _desktop.Dispose(); } catch (Exception) { released = false; }
                _desktop = null;
            }
            _attached = false;
            _handshakeState = 0;
            _pixelFormat = RfbPixelFormat.Default;
            _rawAllowed = true;
            _desktopResizeAllowed = false;
            _updatePending = false;
            _pendingIncremental = false;
            _pendingX = 0;
            _pendingY = 0;
            _pendingWidth = 0;
            _pendingHeight = 0;
            _nextFrameTick = Environment.TickCount;
            _frameLeft = 0;
            _frameTop = 0;
            _frameWidth = 0;
            _frameHeight = 0;
            _baseline = null;
            _knownTiles = null;
            _tileColumns = 0;
            _input.Clear();
            return released;
        }

        private bool SendPendingUpdate()
        {
            _updatePending = false;
            if (_records.ShutdownRequested)
            {
                _shutdown = true;
                return true;
            }
            if (!_rawAllowed)
                return Fail("The viewer did not advertise the required raw framebuffer encoding.");

            DesktopFrame frame;
            string error;
            if (!_desktop.TryCapture(out frame, out error))
                return Fail(error);
            bool resized = frame.Width != _frameWidth || frame.Height != _frameHeight;
            bool originChanged = frame.Left != _frameLeft || frame.Top != _frameTop;
            if (resized)
            {
                if (!_desktopResizeAllowed)
                    return Fail("The desktop size changed but the viewer cannot accept resize updates.");
                if (!SendDesktopResize(frame))
                    return false;
                _pendingX = 0;
                _pendingY = 0;
                _pendingWidth = frame.Width;
                _pendingHeight = frame.Height;
                _pendingIncremental = false;
            }
            if (resized || originChanged)
                ResetBaseline(frame);

            Rectangle requested = ClipRectangle(_pendingX, _pendingY,
                _pendingWidth, _pendingHeight, frame.Width, frame.Height);
            List<Rectangle> rectangles = new List<Rectangle>();
            if (!requested.Empty)
            {
                if (!_pendingIncremental)
                    rectangles.Add(requested);
                else
                    FindDirtyRectangles(frame, requested, rectangles);
            }
            if (rectangles.Count > 65535)
                return Fail("The framebuffer update contains too many rectangles.");

            byte[] updateHeader = new byte[4];
            updateHeader[0] = 0;
            WriteUInt16(updateHeader, 2, rectangles.Count);
            if (!SendRfb(updateHeader, 0, updateHeader.Length))
                return Fail("The framebuffer update header could not be relayed.");
            for (int i = 0; i < rectangles.Count; ++i)
            {
                if (_records.ShutdownRequested)
                {
                    _shutdown = true;
                    return true;
                }
                if (!SendRawRectangle(frame, rectangles[i]))
                    return false;
                UpdateBaseline(frame, rectangles[i]);
                // Viewer input queued behind this frame is applied right here.
                if (!PumpInput())
                    return false;
            }
            _frameLeft = frame.Left;
            _frameTop = frame.Top;
            _frameWidth = frame.Width;
            _frameHeight = frame.Height;
            return true;
        }

        private bool SendDesktopResize(DesktopFrame frame)
        {
            byte[] header = new byte[4];
            WriteUInt16(header, 2, 1);
            if (!SendRfb(header, 0, header.Length))
                return Fail("The desktop resize header could not be relayed.");
            Rectangle full = new Rectangle(0, 0, frame.Width, frame.Height);
            if (!SendRectangleHeader(full, -223))
                return Fail("The desktop resize could not be relayed.");
            _frameWidth = frame.Width;
            _frameHeight = frame.Height;
            return true;
        }

        private bool SendRawRectangle(DesktopFrame frame, Rectangle rectangle)
        {
            if (!SendRectangleHeader(rectangle, 0))
                return Fail("A raw framebuffer rectangle header could not be relayed.");

            int rowBytes = checked(rectangle.Width * _pixelFormat.BytesPerPixel);
            int rowsPerChunk = Math.Max(1, RelayRecordQueue.MaximumRecordPayload / rowBytes);
            byte[] converted = new byte[Math.Min(rectangle.Height, rowsPerChunk) * rowBytes];
            int row = 0;
            while (row < rectangle.Height)
            {
                if (_records.ShutdownRequested)
                {
                    _shutdown = true;
                    return true;
                }
                int rows = Math.Min(rowsPerChunk, rectangle.Height - row);
                int outputLength = rows * rowBytes;
                ConvertPixels(frame, rectangle.X, rectangle.Y + row, rectangle.Width,
                    rows, converted);
                if (!SendRfb(converted, 0, outputLength))
                    return Fail("Raw framebuffer bytes could not be relayed.");
                row += rows;
            }
            return true;
        }

        private void ConvertPixels(DesktopFrame frame, int x, int y, int width,
            int height, byte[] destination)
        {
            int output = 0;
            int bytesPerPixel = _pixelFormat.BytesPerPixel;
            for (int row = 0; row < height; ++row)
            {
                int source = ((y + row) * frame.Width + x) * 4;
                for (int column = 0; column < width; ++column)
                {
                    byte blue = frame.Pixels[source];
                    byte green = frame.Pixels[source + 1];
                    byte red = frame.Pixels[source + 2];
                    uint value = _pixelFormat.Pack(red, green, blue);
                    if (_pixelFormat.BigEndian)
                    {
                        for (int b = bytesPerPixel - 1; b >= 0; --b)
                            destination[output++] = (byte)(value >> (b * 8));
                    }
                    else
                    {
                        for (int b = 0; b < bytesPerPixel; ++b)
                            destination[output++] = (byte)(value >> (b * 8));
                    }
                    source += 4;
                }
            }
        }

        private bool SendRectangleHeader(Rectangle rectangle, int encoding)
        {
            byte[] header = new byte[12];
            WriteUInt16(header, 0, rectangle.X);
            WriteUInt16(header, 2, rectangle.Y);
            WriteUInt16(header, 4, rectangle.Width);
            WriteUInt16(header, 6, rectangle.Height);
            WriteUInt32(header, 8, unchecked((uint)encoding));
            return SendRfb(header, 0, header.Length);
        }

        private void FindDirtyRectangles(DesktopFrame frame, Rectangle requested,
            List<Rectangle> result)
        {
            int firstTileX = requested.X / TileSize;
            int lastTileX = (requested.Right - 1) / TileSize;
            int firstTileY = requested.Y / TileSize;
            int lastTileY = (requested.Bottom - 1) / TileSize;
            for (int tileY = firstTileY; tileY <= lastTileY; ++tileY)
            {
                int runStart = -1;
                for (int tileX = firstTileX; tileX <= lastTileX + 1; ++tileX)
                {
                    bool dirty = false;
                    if (tileX <= lastTileX)
                    {
                        Rectangle tile = TileIntersection(tileX, tileY, requested,
                            frame.Width, frame.Height);
                        int tileIndex = tileY * _tileColumns + tileX;
                        dirty = !_knownTiles[tileIndex] || RegionChanged(frame, tile);
                    }
                    if (dirty && runStart < 0)
                        runStart = tileX;
                    if (!dirty && runStart >= 0)
                    {
                        int x = Math.Max(requested.X, runStart * TileSize);
                        int right = Math.Min(requested.Right,
                            Math.Min(frame.Width, tileX * TileSize));
                        int y = Math.Max(requested.Y, tileY * TileSize);
                        int bottom = Math.Min(requested.Bottom,
                            Math.Min(frame.Height, (tileY + 1) * TileSize));
                        result.Add(new Rectangle(x, y, right - x, bottom - y));
                        runStart = -1;
                    }
                }
            }
        }

        private bool RegionChanged(DesktopFrame frame, Rectangle area)
        {
            for (int row = area.Y; row < area.Bottom; ++row)
            {
                int current = (row * frame.Width + area.X) * 4;
                int end = current + area.Width * 4;
                for (int index = current; index < end; ++index)
                {
                    if (frame.Pixels[index] != _baseline[index])
                        return true;
                }
            }
            return false;
        }

        private void ResetBaseline(DesktopFrame frame)
        {
            _baseline = new byte[frame.Pixels.Length];
            _tileColumns = (frame.Width + TileSize - 1) / TileSize;
            int tileRows = (frame.Height + TileSize - 1) / TileSize;
            _knownTiles = new bool[_tileColumns * tileRows];
            _frameLeft = frame.Left;
            _frameTop = frame.Top;
            _frameWidth = frame.Width;
            _frameHeight = frame.Height;
        }

        private void UpdateBaseline(DesktopFrame frame, Rectangle area)
        {
            for (int row = area.Y; row < area.Bottom; ++row)
            {
                int offset = (row * frame.Width + area.X) * 4;
                Buffer.BlockCopy(frame.Pixels, offset, _baseline, offset, area.Width * 4);
            }
            int firstTileX = area.X / TileSize;
            int lastTileX = (area.Right - 1) / TileSize;
            int firstTileY = area.Y / TileSize;
            int lastTileY = (area.Bottom - 1) / TileSize;
            for (int tileY = firstTileY; tileY <= lastTileY; ++tileY)
            {
                for (int tileX = firstTileX; tileX <= lastTileX; ++tileX)
                {
                    int tileLeft = tileX * TileSize;
                    int tileTop = tileY * TileSize;
                    int tileRight = Math.Min(frame.Width, tileLeft + TileSize);
                    int tileBottom = Math.Min(frame.Height, tileTop + TileSize);
                    if (area.X <= tileLeft && area.Y <= tileTop
                        && area.Right >= tileRight && area.Bottom >= tileBottom)
                    {
                        _knownTiles[tileY * _tileColumns + tileX] = true;
                    }
                }
            }
        }

        private static Rectangle TileIntersection(int tileX, int tileY, Rectangle requested,
            int frameWidth, int frameHeight)
        {
            int left = Math.Max(requested.X, tileX * TileSize);
            int top = Math.Max(requested.Y, tileY * TileSize);
            int right = Math.Min(requested.Right,
                Math.Min(frameWidth, (tileX + 1) * TileSize));
            int bottom = Math.Min(requested.Bottom,
                Math.Min(frameHeight, (tileY + 1) * TileSize));
            return new Rectangle(left, top, Math.Max(0, right - left),
                Math.Max(0, bottom - top));
        }

        private static Rectangle ClipRectangle(int x, int y, int width, int height,
            int frameWidth, int frameHeight)
        {
            int left = Math.Max(0, Math.Min(x, frameWidth));
            int top = Math.Max(0, Math.Min(y, frameHeight));
            long requestedRight = (long)x + width;
            long requestedBottom = (long)y + height;
            int right = Math.Max(left, Math.Min(frameWidth,
                (int)Math.Min(Int32.MaxValue, requestedRight)));
            int bottom = Math.Max(top, Math.Min(frameHeight,
                (int)Math.Min(Int32.MaxValue, requestedBottom)));
            return new Rectangle(left, top, right - left, bottom - top);
        }

        private bool SendRfb(byte[] data, int offset, int length)
        {
            while (length != 0)
            {
                if (_records.ShutdownRequested)
                {
                    _shutdown = true;
                    return true;
                }
                int count = Math.Min(length, RelayRecordQueue.MaximumRecordPayload);
                byte[] record = RelayRecordQueue.Encode(RelayRecordType.Data, data, offset, count);
                if (!_pipe.sendResult(record))
                    return false;
                offset += count;
                length -= count;
            }
            return true;
        }

        private bool Fail(string message)
        {
            if (LastError == null)
                LastError = string.IsNullOrEmpty(message) ? "The VNC session failed." : message;
            _records.StopAccepting();
            return false;
        }

        public void Dispose()
        {
            if (_disposed)
                return;
            _disposed = true;
            ResetViewerSession();
        }

        private static bool IsDue(int now, int deadline)
        {
            return unchecked(now - deadline) >= 0;
        }

        private static void WriteUInt16(byte[] target, int offset, int value)
        {
            target[offset] = (byte)(value >> 8);
            target[offset + 1] = (byte)value;
        }

        private static void WriteUInt32(byte[] target, int offset, uint value)
        {
            target[offset] = (byte)(value >> 24);
            target[offset + 1] = (byte)(value >> 16);
            target[offset + 2] = (byte)(value >> 8);
            target[offset + 3] = (byte)value;
        }

        private sealed class Rectangle
        {
            internal readonly int X;
            internal readonly int Y;
            internal readonly int Width;
            internal readonly int Height;
            internal int Right { get { return X + Width; } }
            internal int Bottom { get { return Y + Height; } }
            internal bool Empty { get { return Width <= 0 || Height <= 0; } }

            internal Rectangle(int x, int y, int width, int height)
            {
                X = x;
                Y = y;
                Width = width;
                Height = height;
            }
        }
    }

    internal sealed class RfbInputBuffer
    {
        private readonly byte[] _buffer;
        private int _start;
        private int _end;

        internal RfbInputBuffer(int capacity)
        {
            _buffer = new byte[capacity];
        }

        internal int Count { get { return _end - _start; } }

        internal bool Append(byte[] value)
        {
            if (value == null || value.Length > _buffer.Length - Count)
                return false;
            if (value.Length > _buffer.Length - _end)
            {
                Buffer.BlockCopy(_buffer, _start, _buffer, 0, Count);
                _end -= _start;
                _start = 0;
            }
            Buffer.BlockCopy(value, 0, _buffer, _end, value.Length);
            _end += value.Length;
            return true;
        }

        internal byte GetByte(int offset)
        {
            return _buffer[_start + offset];
        }

        internal ushort ReadUInt16(int offset)
        {
            int index = _start + offset;
            return (ushort)((_buffer[index] << 8) | _buffer[index + 1]);
        }

        internal uint ReadUInt32(int offset)
        {
            int index = _start + offset;
            return ((uint)_buffer[index] << 24) | ((uint)_buffer[index + 1] << 16)
                | ((uint)_buffer[index + 2] << 8) | _buffer[index + 3];
        }

        internal byte[] Copy(int offset, int length)
        {
            byte[] value = new byte[length];
            if (length != 0)
                Buffer.BlockCopy(_buffer, _start + offset, value, 0, length);
            return value;
        }

        internal void Consume(int length)
        {
            _start += length;
            if (_start == _end)
            {
                _start = 0;
                _end = 0;
            }
        }

        internal void Clear()
        {
            _start = 0;
            _end = 0;
        }
    }

    internal sealed class RfbPixelFormat
    {
        internal static readonly RfbPixelFormat Default = new RfbPixelFormat(
            32, 24, false, 255, 255, 255, 16, 8, 0);

        internal readonly int BitsPerPixel;
        internal readonly int Depth;
        internal readonly bool BigEndian;
        internal readonly int RedMaximum;
        internal readonly int GreenMaximum;
        internal readonly int BlueMaximum;
        internal readonly int RedShift;
        internal readonly int GreenShift;
        internal readonly int BlueShift;
        internal int BytesPerPixel { get { return BitsPerPixel / 8; } }

        private RfbPixelFormat(int bitsPerPixel, int depth, bool bigEndian,
            int redMaximum, int greenMaximum, int blueMaximum,
            int redShift, int greenShift, int blueShift)
        {
            BitsPerPixel = bitsPerPixel;
            Depth = depth;
            BigEndian = bigEndian;
            RedMaximum = redMaximum;
            GreenMaximum = greenMaximum;
            BlueMaximum = blueMaximum;
            RedShift = redShift;
            GreenShift = greenShift;
            BlueShift = blueShift;
        }

        internal static bool TryRead(RfbInputBuffer input, int offset,
            out RfbPixelFormat format)
        {
            int bpp = input.GetByte(offset);
            int depth = input.GetByte(offset + 1);
            int bigEndian = input.GetByte(offset + 2);
            int trueColor = input.GetByte(offset + 3);
            int redMax = input.ReadUInt16(offset + 4);
            int greenMax = input.ReadUInt16(offset + 6);
            int blueMax = input.ReadUInt16(offset + 8);
            int redShift = input.GetByte(offset + 10);
            int greenShift = input.GetByte(offset + 11);
            int blueShift = input.GetByte(offset + 12);
            if ((bpp != 8 && bpp != 16 && bpp != 32) || depth < 1 || depth > bpp
                || bigEndian > 1 || trueColor != 1
                || input.GetByte(offset + 13) != 0 || input.GetByte(offset + 14) != 0
                || input.GetByte(offset + 15) != 0
                || !ValidComponent(redMax, redShift, bpp)
                || !ValidComponent(greenMax, greenShift, bpp)
                || !ValidComponent(blueMax, blueShift, bpp)
                || ComponentBits(redMax) + ComponentBits(greenMax)
                    + ComponentBits(blueMax) > depth)
            {
                format = null;
                return false;
            }
            uint redMask = (uint)redMax << redShift;
            uint greenMask = (uint)greenMax << greenShift;
            uint blueMask = (uint)blueMax << blueShift;
            if ((redMask & greenMask) != 0 || (redMask & blueMask) != 0
                || (greenMask & blueMask) != 0)
            {
                format = null;
                return false;
            }
            format = new RfbPixelFormat(bpp, depth, bigEndian != 0,
                redMax, greenMax, blueMax, redShift, greenShift, blueShift);
            return true;
        }

        private static bool ValidComponent(int maximum, int shift, int bpp)
        {
            if (maximum < 1 || ((maximum + 1) & maximum) != 0)
                return false;
            int bits = 0;
            int value = maximum;
            while (value != 0)
            {
                ++bits;
                value >>= 1;
            }
            return shift >= 0 && shift < bpp && bits <= bpp - shift;
        }

        private static int ComponentBits(int maximum)
        {
            int bits = 0;
            while (maximum != 0)
            {
                ++bits;
                maximum >>= 1;
            }
            return bits;
        }

        internal uint Pack(byte red, byte green, byte blue)
        {
            uint r = (uint)((red * RedMaximum + 127) / 255) << RedShift;
            uint g = (uint)((green * GreenMaximum + 127) / 255) << GreenShift;
            uint b = (uint)((blue * BlueMaximum + 127) / 255) << BlueShift;
            return r | g | b;
        }

        internal void Write(byte[] target, int offset)
        {
            target[offset] = (byte)BitsPerPixel;
            target[offset + 1] = (byte)Depth;
            target[offset + 2] = (byte)(BigEndian ? 1 : 0);
            target[offset + 3] = 1;
            target[offset + 4] = (byte)(RedMaximum >> 8);
            target[offset + 5] = (byte)RedMaximum;
            target[offset + 6] = (byte)(GreenMaximum >> 8);
            target[offset + 7] = (byte)GreenMaximum;
            target[offset + 8] = (byte)(BlueMaximum >> 8);
            target[offset + 9] = (byte)BlueMaximum;
            target[offset + 10] = (byte)RedShift;
            target[offset + 11] = (byte)GreenShift;
            target[offset + 12] = (byte)BlueShift;
            target[offset + 13] = 0;
            target[offset + 14] = 0;
            target[offset + 15] = 0;
        }
    }
}
