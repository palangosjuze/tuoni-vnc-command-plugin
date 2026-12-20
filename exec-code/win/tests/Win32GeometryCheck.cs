using System;
using System.Reflection;
using System.Runtime.InteropServices;

internal static class Win32GeometryCheck
{
    private static void Require(bool condition, string message)
    {
        if (!condition)
            throw new InvalidOperationException(message);
    }

    public static int Main(string[] args)
    {
        Require(args.Length == 1, "Expected the managed exec-unit path");
        Assembly assembly = Assembly.LoadFrom(args[0]);
        Type desktop = assembly.GetType("VncCommandExecUnit.Win32Desktop", true);
        MethodInfo normalize = desktop.GetMethod("NormalizeAbsoluteCoordinate",
            BindingFlags.NonPublic | BindingFlags.Static);
        Require(normalize != null, "Missing absolute virtual-desktop mapper");

        Func<int, int, int> map = (coordinate, extent) => (int)normalize.Invoke(
            null, new object[] { coordinate, extent });
        Require(map(0, 1) == 0 && map(1, 3) == 32768,
            "Absolute pointer mapping does not hit single-pixel and midpoint targets");
        // Each framebuffer pixel centre must map back to that pixel under both
        // normalisations Windows documents for MOUSEEVENTF_ABSOLUTE.
        int[] extents = new int[] { 2, 3, 1920, 3200 };
        for (int e = 0; e < extents.Length; e++)
        {
            int extent = extents[e];
            for (int coordinate = 0; coordinate < extent; coordinate++)
            {
                int current = map(coordinate, extent);
                int floorModel = (int)((long)current * extent / 65536L);
                int inclusiveModel = (int)Math.Min(extent - 1L,
                    ((long)current * (extent - 1L) + 32767L) / 65535L);
                Require(current >= 0 && current <= 65535 && floorModel == coordinate
                    && inclusiveModel == coordinate,
                    "Absolute pointer mapping misses pixel " + coordinate
                        + " of extent " + extent);
            }
        }
        int previous = -1;
        for (int coordinate = 0; coordinate != 3200; ++coordinate)
        {
            int current = map(coordinate, 3200);
            Require(current >= previous && current >= 0 && current <= 65535,
                "Absolute pointer mapping is not monotonic and bounded");
            previous = current;
        }
        Require(previous == 65525, "Wide desktop does not reach its final pixel centre");

        Type displayMode = assembly.GetType("VncCommandExecUnit.NativeDisplayMode", true);
        Type displayDevice = assembly.GetType("VncCommandExecUnit.NativeDisplayDevice", true);
        Require(Marshal.SizeOf(displayMode) == 220, "DEVMODEW ABI size changed");
        Require(Marshal.OffsetOf(displayMode, "PixelWidth").ToInt32() == 172,
            "DEVMODEW dmPelsWidth offset changed");
        Require(Marshal.OffsetOf(displayMode, "PixelHeight").ToInt32() == 176,
            "DEVMODEW dmPelsHeight offset changed");
        Require(Marshal.SizeOf(displayDevice) == 840, "DISPLAY_DEVICEW ABI size changed");
        Console.WriteLine("Windows physical-display ABI and pointer mapping verified.");
        return 0;
    }
}
