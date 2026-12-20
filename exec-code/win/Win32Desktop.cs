using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace VncCommandExecUnit
{
    internal sealed class DesktopFrame
    {
        internal readonly int Left;
        internal readonly int Top;
        internal readonly int Width;
        internal readonly int Height;
        internal readonly byte[] Pixels;

        internal DesktopFrame(int left, int top, int width, int height, byte[] pixels)
        {
            Left = left;
            Top = top;
            Width = width;
            Height = height;
            Pixels = pixels;
        }
    }

    internal sealed class Win32Desktop : IDisposable
    {
        private const int MaximumDimension = 32767;
        private const int MaximumPixels = 33554432;
        private const uint RasterOperation = 0x40CC0020;
        private const uint RasterOperationFallback = 0x00CC0020;
        private const int MetricLeft = 76;
        private const int MetricTop = 77;
        private const int MetricWidth = 78;
        private const int MetricHeight = 79;
        private const uint InputKindMouse = 0;
        private const uint InputKindKeyboard = 1;
        private const uint KeyExtended = 0x0001;
        private const uint KeyReleased = 0x0002;
        private const uint KeyUnicode = 0x0004;
        private const uint MouseLeftDown = 0x0002;
        private const uint MouseLeftUp = 0x0004;
        private const uint MouseRightDown = 0x0008;
        private const uint MouseRightUp = 0x0010;
        private const uint MouseMiddleDown = 0x0020;
        private const uint MouseMiddleUp = 0x0040;
        private const uint MouseXDown = 0x0080;
        private const uint MouseXUp = 0x0100;
        private const uint MouseWheel = 0x0800;
        private const uint MouseMove = 0x0001;
        private const uint MouseVirtualDesktop = 0x4000;
        private const uint MouseAbsolute = 0x8000;
        private const uint ClipboardUnicode = 13;
        private const uint MovableZeroedMemory = 0x0042;

        private readonly NativeBridge _native;
        private readonly Dictionary<uint, NativeInput[]> _pressedKeys =
            new Dictionary<uint, NativeInput[]>();
        private byte _pressedButtons;
        // Last cursor position injected in framebuffer pixels; -1 forces a move.
        private int _cursorX = -1;
        private int _cursorY = -1;
        private bool _inputRejected;
        private int _width;
        private int _height;
        private IntPtr _previousDpiContext;
        private bool _disposed;

        internal Win32Desktop()
        {
            _native = new NativeBridge();
            if (_native.SetThreadDpiAwareness != null)
            {
                IntPtr previous = _native.SetThreadDpiAwareness(new IntPtr(-4));
                if (previous == IntPtr.Zero)
                    previous = _native.SetThreadDpiAwareness(new IntPtr(-3));
                if (previous != IntPtr.Zero)
                {
                    _previousDpiContext = previous;
                }
            }
        }

        internal bool TryCapture(out DesktopFrame frame, out string error)
        {
            frame = null;
            error = null;
            if (_disposed)
            {
                error = "The interactive desktop backend has already been released.";
                return false;
            }

            int left;
            int top;
            int width;
            int height;
            if (_previousDpiContext != IntPtr.Zero)
            {
                if (!_native.TryGetPhysicalVirtualScreen(out left, out top,
                        out width, out height))
                {
                    left = _native.Metrics(MetricLeft);
                    top = _native.Metrics(MetricTop);
                    width = _native.Metrics(MetricWidth);
                    height = _native.Metrics(MetricHeight);
                }
            }
            else
            {
                // Older Windows releases cannot scope DPI awareness per thread.
                // Keep capture and proportional absolute input in the same
                // virtualized desktop space instead of mixing logical GDI
                // pixels with physical display-mode bounds.
                left = _native.Metrics(MetricLeft);
                top = _native.Metrics(MetricTop);
                width = _native.Metrics(MetricWidth);
                height = _native.Metrics(MetricHeight);
            }
            long pixelCount = (long)width * height;
            if (width < 1 || height < 1 || width > MaximumDimension
                || height > MaximumDimension || pixelCount > MaximumPixels)
            {
                error = "The current interactive desktop geometry exceeds the supported bounds.";
                return false;
            }

            IntPtr source = IntPtr.Zero;
            IntPtr target = IntPtr.Zero;
            IntPtr bitmap = IntPtr.Zero;
            IntPtr previous = IntPtr.Zero;
            IntPtr bits = IntPtr.Zero;
            try
            {
                source = _native.AcquireContext(IntPtr.Zero);
                if (source == IntPtr.Zero)
                {
                    error = "The current interactive desktop could not be opened for capture.";
                    return false;
                }
                target = _native.CreateContext(source);
                if (target == IntPtr.Zero)
                {
                    error = "The desktop capture context could not be created.";
                    return false;
                }

                NativeBitmapInfo info = new NativeBitmapInfo();
                info.Header.Size = (uint)Marshal.SizeOf(typeof(NativeBitmapHeader));
                info.Header.Width = width;
                info.Header.Height = -height;
                info.Header.Planes = 1;
                info.Header.BitsPerPixel = 32;
                bitmap = _native.CreateBitmap(source, ref info, 0, out bits, IntPtr.Zero, 0);
                if (bitmap == IntPtr.Zero || bits == IntPtr.Zero)
                {
                    error = "The desktop capture buffer could not be created.";
                    return false;
                }
                previous = _native.Select(target, bitmap);
                if (previous == IntPtr.Zero || previous == new IntPtr(-1))
                {
                    error = "The desktop capture buffer could not be selected.";
                    return false;
                }
                if (!_native.CopyPixels(target, 0, 0, width, height, source, left, top,
                    RasterOperation)
                    && !_native.CopyPixels(target, 0, 0, width, height, source, left, top,
                        RasterOperationFallback))
                {
                    error = "The current interactive desktop could not be captured.";
                    return false;
                }

                int byteCount = checked((int)pixelCount * 4);
                byte[] pixels = new byte[byteCount];
                Marshal.Copy(bits, pixels, 0, pixels.Length);
                if (_width != width || _height != height)
                {
                    // Pointer coordinates are normalised over the new extent.
                    _cursorX = -1;
                    _cursorY = -1;
                }
                _width = width;
                _height = height;
                frame = new DesktopFrame(left, top, width, height, pixels);
                return true;
            }
            catch (Exception)
            {
                error = "The current interactive desktop capture failed.";
                return false;
            }
            finally
            {
                if (previous != IntPtr.Zero && previous != new IntPtr(-1) && target != IntPtr.Zero)
                    _native.Select(target, previous);
                if (bitmap != IntPtr.Zero)
                    _native.DestroyObject(bitmap);
                if (target != IntPtr.Zero)
                    _native.DestroyContext(target);
                if (source != IntPtr.Zero)
                    _native.ReleaseContext(IntPtr.Zero, source);
            }
        }

        internal bool TryApplyKey(uint keySymbol, bool down, out string error)
        {
            error = null;
            if (_disposed)
                return false;

            NativeInput[] inputs;
            if (!BuildKeyInputs(keySymbol, down, out inputs))
            {
                error = "The VNC key value is outside the supported range.";
                return false;
            }
            int sent = 0;
            for (; sent < inputs.Length; ++sent)
            {
                NativeInput[] single = { inputs[sent] };
                if (_native.Inject(1, single, Marshal.SizeOf(typeof(NativeInput))) != 1)
                    break;
            }
            if (sent != inputs.Length)
            {
                if (down && sent != 0)
                {
                    NativeInput[] active = new NativeInput[sent];
                    Array.Copy(inputs, active, sent);
                    _pressedKeys[keySymbol] = active;
                }
                error = "The current interactive desktop rejected keyboard input.";
                return false;
            }

            if (down)
                _pressedKeys[keySymbol] = inputs;
            else
                _pressedKeys.Remove(keySymbol);
            return true;
        }

        private static bool BuildKeyInputs(uint keySymbol, bool down, out NativeInput[] inputs)
        {
            ushort virtualKey;
            bool extended;
            if (TryMapVirtualKey(keySymbol, out virtualKey, out extended))
            {
                inputs = new NativeInput[1];
                inputs[0].Kind = InputKindKeyboard;
                inputs[0].Value.Key.VirtualKey = virtualKey;
                inputs[0].Value.Key.Flags = (extended ? KeyExtended : 0)
                    | (down ? 0 : KeyReleased);
                return true;
            }

            uint codePoint = keySymbol;
            if ((keySymbol & 0xFF000000U) == 0x01000000U)
                codePoint = keySymbol & 0x00FFFFFFU;
            if (codePoint > 0x10FFFFU || (codePoint >= 0xD800U && codePoint <= 0xDFFFU))
            {
                inputs = null;
                return false;
            }

            ushort[] codeUnits;
            if (codePoint <= 0xFFFFU)
            {
                codeUnits = new ushort[] { (ushort)codePoint };
            }
            else
            {
                codePoint -= 0x10000U;
                codeUnits = new ushort[] {
                    (ushort)(0xD800U + (codePoint >> 10)),
                    (ushort)(0xDC00U + (codePoint & 0x3FFU))
                };
            }
            inputs = new NativeInput[codeUnits.Length];
            for (int i = 0; i < codeUnits.Length; ++i)
            {
                inputs[i].Kind = InputKindKeyboard;
                inputs[i].Value.Key.Scan = codeUnits[i];
                inputs[i].Value.Key.Flags = KeyUnicode | (down ? 0 : KeyReleased);
            }
            return true;
        }

        private static bool TryMapVirtualKey(uint key, out ushort value, out bool extended)
        {
            value = 0;
            extended = false;
            if ((key >= 'a' && key <= 'z') || (key >= 'A' && key <= 'Z')
                || (key >= '0' && key <= '9'))
            {
                value = (ushort)(key >= 'a' && key <= 'z' ? key - 32U : key);
                return true;
            }
            switch (key)
            {
                case 0x20: value = 0x20; return true;
                case 0x08: case 0xFF08: value = 0x08; return true;
                case 0x09: case 0xFF09: value = 0x09; return true;
                case 0x0D: case 0xFF0D: value = 0x0D; return true;
                case 0x1B: case 0xFF1B: value = 0x1B; return true;
                case 0xFF50: value = 0x24; extended = true; return true;
                case 0xFF51: value = 0x25; extended = true; return true;
                case 0xFF52: value = 0x26; extended = true; return true;
                case 0xFF53: value = 0x27; extended = true; return true;
                case 0xFF54: value = 0x28; extended = true; return true;
                case 0xFF55: value = 0x21; extended = true; return true;
                case 0xFF56: value = 0x22; extended = true; return true;
                case 0xFF57: value = 0x23; extended = true; return true;
                case 0xFF63: value = 0x2D; extended = true; return true;
                case 0xFFFF: value = 0x2E; extended = true; return true;
                case 0xFF14: value = 0x91; return true;
                case 0xFF7F: value = 0x90; extended = true; return true;
                case 0xFFE1: value = 0xA0; return true;
                case 0xFFE2: value = 0xA1; return true;
                case 0xFFE3: value = 0xA2; return true;
                case 0xFFE4: value = 0xA3; extended = true; return true;
                case 0xFFE5: value = 0x14; return true;
                case 0xFFE7: value = 0x5B; extended = true; return true;
                case 0xFFE8: value = 0x5C; extended = true; return true;
                case 0xFFE9: value = 0xA4; return true;
                case 0xFFEA: value = 0xA5; extended = true; return true;
                case 0xFFEB: value = 0x5B; extended = true; return true;
                case 0xFFEC: value = 0x5C; extended = true; return true;
                case 0xFF8D: value = 0x0D; extended = true; return true;
                case 0xFFAA: value = 0x6A; return true;
                case 0xFFAB: value = 0x6B; return true;
                case 0xFFAD: value = 0x6D; return true;
                case 0xFFAE: value = 0x6E; return true;
                case 0xFFAF: value = 0x6F; return true;
                case 0xFFBE: value = 0x70; return true;
                case 0xFFBF: value = 0x71; return true;
                case 0xFFC0: value = 0x72; return true;
                case 0xFFC1: value = 0x73; return true;
                case 0xFFC2: value = 0x74; return true;
                case 0xFFC3: value = 0x75; return true;
                case 0xFFC4: value = 0x76; return true;
                case 0xFFC5: value = 0x77; return true;
                case 0xFFC6: value = 0x78; return true;
                case 0xFFC7: value = 0x79; return true;
                case 0xFFC8: value = 0x7A; return true;
                case 0xFFC9: value = 0x7B; return true;
            }

            switch (key)
            {
                case ';': case ':': value = 0xBA; return true;
                case '=': case '+': value = 0xBB; return true;
                case ',': case '<': value = 0xBC; return true;
                case '-': case '_': value = 0xBD; return true;
                case '.': case '>': value = 0xBE; return true;
                case '/': case '?': value = 0xBF; return true;
                case '`': case '~': value = 0xC0; return true;
                case '[': case '{': value = 0xDB; return true;
                case '\\': case '|': value = 0xDC; return true;
                case ']': case '}': value = 0xDD; return true;
                case '\'': case '"': value = 0xDE; return true;
            }
            return false;
        }

        internal bool TryApplyPointer(byte mask, int x, int y, out string error)
        {
            error = null;
            if (_disposed || _width < 1 || _height < 1)
            {
                // The desktop backend is gone; the session ends elsewhere.
                return true;
            }
            // Stale viewer coordinates after a resize land on the nearest edge.
            if (x < 0)
                x = 0;
            if (y < 0)
                y = 0;
            if (x >= _width)
                x = _width - 1;
            if (y >= _height)
                y = _height - 1;

            // The move and its button transitions travel in one SendInput batch,
            // so a click always lands where the viewer drew the pointer even when
            // the physical mouse moves at the same time.
            NativeInput[] batch = new NativeInput[8];
            byte[] batchButtons = new byte[8];
            int count = 0;
            if (x != _cursorX || y != _cursorY)
            {
                NativeInput move = MouseValue(MouseMove | MouseVirtualDesktop | MouseAbsolute, 0);
                move.Value.Mouse.X = NormalizeAbsoluteCoordinate(x, _width);
                move.Value.Mouse.Y = NormalizeAbsoluteCoordinate(y, _height);
                batch[count] = move;
                count++;
            }
            QueueButton(batch, batchButtons, ref count, mask, 0x01, MouseLeftDown, MouseLeftUp, 0);
            QueueButton(batch, batchButtons, ref count, mask, 0x02, MouseMiddleDown, MouseMiddleUp, 0);
            QueueButton(batch, batchButtons, ref count, mask, 0x04, MouseRightDown, MouseRightUp, 0);
            QueueButton(batch, batchButtons, ref count, mask, 0x20, MouseXDown, MouseXUp, 1);
            QueueButton(batch, batchButtons, ref count, mask, 0x40, MouseXDown, MouseXUp, 2);
            if ((mask & 0x08) != 0 && (_pressedButtons & 0x08) == 0)
                batch[count++] = MouseValue(MouseWheel, 120);
            if ((mask & 0x10) != 0 && (_pressedButtons & 0x10) == 0)
                batch[count++] = MouseValue(MouseWheel, unchecked((uint)-120));

            int applied = count == 0 ? 0
                : (int)_native.Inject((uint)count, batch, Marshal.SizeOf(typeof(NativeInput)));
            if (applied != count)
            {
                // SendInput is refused without a usable error when an elevated or
                // secure window owns the foreground. Only these events drop.
                _inputRejected = true;
            }
            uint buttonDowns = MouseLeftDown | MouseMiddleDown | MouseRightDown | MouseXDown;
            for (int index = 0; index < applied; index++)
            {
                if (batchButtons[index] == 0)
                {
                    if ((batch[index].Value.Mouse.Flags & MouseMove) != 0)
                    {
                        _cursorX = x;
                        _cursorY = y;
                    }
                    continue;
                }
                if ((batch[index].Value.Mouse.Flags & buttonDowns) != 0)
                    _pressedButtons |= batchButtons[index];
                else
                    _pressedButtons = (byte)(_pressedButtons & ~batchButtons[index]);
            }
            // Wheel bits are edge-triggered pseudo-buttons, not held buttons.
            _pressedButtons = (byte)((_pressedButtons & 0x67) | (mask & 0x18));
            return true;
        }

        // True once after the target refused simulated input; the session continues.
        internal bool TakeInputRejected()
        {
            bool rejected = _inputRejected;
            _inputRejected = false;
            return rejected;
        }

        // Queues one button transition when the mask changed it.
        private void QueueButton(NativeInput[] batch, byte[] batchButtons, ref int count,
            byte next, byte bit, uint downFlag, uint upFlag, uint value)
        {
            bool wasDown = (_pressedButtons & bit) != 0;
            bool isDown = (next & bit) != 0;
            if (wasDown == isDown)
                return;
            batch[count] = MouseValue(isDown ? downFlag : upFlag, value);
            batchButtons[count] = bit;
            count++;
        }

        private static int NormalizeAbsoluteCoordinate(int coordinate, int extent)
        {
            if (extent <= 1)
                return 0;
            // Pixel centre: exact under both published 65535 and 65536
            // normalisations for every supported extent, so the last row and
            // column stay reachable and no click drifts onto a neighbour.
            long centre = ((2L * coordinate + 1L) * 32768L) / extent;
            return (int)Math.Min(centre, 65535L);
        }

        private bool TryInjectMouse(uint flags, uint data)
        {
            NativeInput[] value = { MouseValue(flags, data) };
            return _native.Inject(1, value, Marshal.SizeOf(typeof(NativeInput))) == 1;
        }

        private static NativeInput MouseValue(uint flags, uint data)
        {
            NativeInput input = new NativeInput();
            input.Kind = InputKindMouse;
            input.Value.Mouse.Flags = flags;
            input.Value.Mouse.Data = data;
            return input;
        }

        internal bool TrySetClipboard(byte[] textBytes, out string error)
        {
            error = null;
            string text;
            try
            {
                text = new UTF8Encoding(false, true).GetString(textBytes);
            }
            catch (DecoderFallbackException)
            {
                text = Encoding.GetEncoding(28591).GetString(textBytes);
            }
            byte[] encoded = Encoding.Unicode.GetBytes(text + "\0");

            bool opened = false;
            for (int attempt = 0; attempt != 10 && !opened; ++attempt)
            {
                opened = _native.ClipboardOpen(IntPtr.Zero);
                if (!opened)
                    Thread.Sleep(10);
            }
            if (!opened)
            {
                error = "The current desktop clipboard is busy.";
                return false;
            }

            IntPtr memory = IntPtr.Zero;
            try
            {
                if (!_native.ClipboardEmpty())
                {
                    error = "The current desktop clipboard could not be cleared.";
                    return false;
                }
                memory = _native.Allocate(MovableZeroedMemory,
                    new UIntPtr((uint)encoded.Length));
                if (memory == IntPtr.Zero)
                {
                    error = "Clipboard memory could not be allocated.";
                    return false;
                }
                IntPtr destination = _native.LockMemory(memory);
                if (destination == IntPtr.Zero)
                {
                    error = "Clipboard memory could not be locked.";
                    return false;
                }
                try
                {
                    Marshal.Copy(encoded, 0, destination, encoded.Length);
                }
                finally
                {
                    _native.UnlockMemory(memory);
                }
                if (_native.SetClipboard(ClipboardUnicode, memory) == IntPtr.Zero)
                {
                    error = "Clipboard text could not be published.";
                    return false;
                }
                memory = IntPtr.Zero;
                return true;
            }
            finally
            {
                if (memory != IntPtr.Zero)
                    _native.FreeMemory(memory);
                _native.ClipboardClose();
            }
        }

        public void Dispose()
        {
            if (_disposed)
                return;
            try
            {
                string ignored;
                TryReleaseInputs(out ignored);
            }
            catch (Exception)
            {
                // Release remaining module references even if input restoration fails.
            }
            finally
            {
                _disposed = true;
                try
                {
                    if (_previousDpiContext != IntPtr.Zero
                        && _native.SetThreadDpiAwareness != null)
                    {
                        try { _native.SetThreadDpiAwareness(_previousDpiContext); }
                        catch (Exception) { /* Contain unmanaged/runtime cleanup failures. */ }
                        _previousDpiContext = IntPtr.Zero;
                    }
                }
                finally
                {
                    _native.Dispose();
                }
            }
        }

        internal bool TryReleaseInputs(out string error)
        {
            bool success = true;
            List<uint> keys = new List<uint>(_pressedKeys.Keys);
            foreach (uint key in keys)
            {
                try
                {
                    bool keyReleased = true;
                    NativeInput[] released;
                    if (!BuildKeyInputs(key, false, out released))
                        keyReleased = false;
                    else
                    {
                        for (int i = 0; i < released.Length; ++i)
                        {
                            bool sent = false;
                            NativeInput[] single = { released[i] };
                            for (int attempt = 0; attempt < 2 && !sent; ++attempt)
                                sent = _native.Inject(1, single,
                                    Marshal.SizeOf(typeof(NativeInput))) == 1;
                            keyReleased = keyReleased && sent;
                        }
                    }
                    if (keyReleased)
                        _pressedKeys.Remove(key);
                    success = success && keyReleased;
                }
                catch (Exception) { success = false; }
            }

            success = ReleaseButton(0x01, MouseLeftDown, MouseLeftUp, 0) && success;
            success = ReleaseButton(0x02, MouseMiddleDown, MouseMiddleUp, 0) && success;
            success = ReleaseButton(0x04, MouseRightDown, MouseRightUp, 0) && success;
            success = ReleaseButton(0x20, MouseXDown, MouseXUp, 1) && success;
            success = ReleaseButton(0x40, MouseXDown, MouseXUp, 2) && success;
            _pressedButtons = (byte)(_pressedButtons & ~0x18);
            error = success ? null : "One or more injected desktop inputs could not be released.";
            return success;
        }

        private bool ReleaseButton(byte bit, uint downFlag, uint upFlag, uint value)
        {
            for (int attempt = 0; attempt < 2 && (_pressedButtons & bit) != 0; ++attempt)
            {
                try
                {
                    // A release travels on its own, so a refused button-up can be
                    // retried without repeating a pointer move.
                    if (TryInjectMouse(upFlag, value))
                        _pressedButtons = (byte)(_pressedButtons & ~bit);
                }
                catch (Exception) { }
            }
            return (_pressedButtons & bit) == 0;
        }
    }
}
