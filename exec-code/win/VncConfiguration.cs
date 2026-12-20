using System;
using System.Text;

namespace VncCommandExecUnit
{
    internal sealed class VncConfiguration
    {
        internal bool InputEnabled { get; private set; }
        internal bool ClipboardEnabled { get; private set; }
        internal int MaxFramesPerSecond { get; private set; }
        internal int Port { get; private set; }
        internal string BindAddress { get; private set; }

        private VncConfiguration()
        {
        }

        internal static VncConfiguration Decode(byte[] payload)
        {
            if (payload == null || payload.Length < 9)
                throw new ArgumentException("VNC configuration payload is truncated.");
            if (payload[0] != 1)
                throw new ArgumentException("Unsupported VNC configuration version.");

            byte flags = payload[1];
            if ((flags & 0xFC) != 0)
                throw new ArgumentException("VNC configuration contains reserved flags.");
            int maxFps = payload[2];
            if (maxFps < 1 || maxFps > 30 || payload[3] != 0)
                throw new ArgumentException("VNC maximum frame rate or reserved byte is invalid.");

            int port = payload[4] | (payload[5] << 8);
            int addressLength = payload[6] | (payload[7] << 8);
            if (port < 1 || addressLength < 1 || addressLength > 255
                || payload.Length != 8 + addressLength)
            {
                throw new ArgumentException("VNC listener fields have invalid lengths or bounds.");
            }
            if (addressLength >= 3 && payload[8] == 0xEF && payload[9] == 0xBB
                && payload[10] == 0xBF)
                throw new ArgumentException("VNC bind address must not contain a UTF-8 BOM.");

            string address;
            try
            {
                address = new UTF8Encoding(false, true).GetString(payload, 8, addressLength);
            }
            catch (DecoderFallbackException error)
            {
                throw new ArgumentException("VNC bind address is not valid UTF-8.", error);
            }
            if (address.Length == 0 || address.IndexOf('\0') >= 0)
                throw new ArgumentException("VNC bind address is empty or contains a null character.");

            return new VncConfiguration
            {
                InputEnabled = (flags & 0x01) != 0,
                ClipboardEnabled = (flags & 0x02) != 0,
                MaxFramesPerSecond = maxFps,
                Port = port,
                BindAddress = address
            };
        }
    }
}
