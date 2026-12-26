// Build a local sprite sheet from the user's classic StarCraft installation.
// SFmpq is a 32-bit, read-only dependency of this import step, never of the HUD.
using System;
using System.Drawing;
using System.Drawing.Imaging;
using System.IO;
using System.Runtime.InteropServices;

internal static class ImportHudIcons
{
    const string Lib = "SFmpq.dll";
    [DllImport(Lib)] static extern bool SFileOpenArchive(string path, uint priority, uint flags, out IntPtr archive);
    [DllImport(Lib)] static extern bool SFileCloseArchive(IntPtr archive);
    [DllImport(Lib)] static extern bool SFileOpenFileEx(IntPtr archive, string name, uint flags, out IntPtr file);
    [DllImport(Lib)] static extern uint SFileGetFileSize(IntPtr file, IntPtr high);
    [DllImport(Lib)] static extern bool SFileReadFile(IntPtr file, [Out] byte[] bytes, uint size, out uint read, IntPtr reserved);
    [DllImport(Lib)] static extern bool SFileCloseFile(IntPtr file);

    static byte[] Read(string name)
    {
        foreach (var path in new[] { "Patch_rt.mpq", "BrooDat.mpq", "StarDat.mpq" })
        {
            IntPtr archive, file;
            if (!SFileOpenArchive(path, 0, 0, out archive)) continue;
            try
            {
                if (!SFileOpenFileEx(archive, name, 0, out file)) continue;
                try
                {
                    uint length = SFileGetFileSize(file, IntPtr.Zero), read;
                    if (length > 1024 * 1024) throw new InvalidDataException(name);
                    var data = new byte[length];
                    if (!SFileReadFile(file, data, length, out read, IntPtr.Zero) || read != length)
                        throw new IOException(name);
                    return data;
                }
                finally { SFileCloseFile(file); }
            }
            finally { SFileCloseArchive(archive); }
        }
        throw new FileNotFoundException(name);
    }

    static int Word(byte[] data, int offset) { return BitConverter.ToUInt16(data, offset); }

    // 8-bit, single-plane PCX. The last 768 bytes are the RGB palette.
    static byte[] Pixels(byte[] data, int width, int height)
    {
        if (data[3] != 8 || data[65] != 1 || Word(data, 66) != width ||
            Word(data, 10) - Word(data, 6) + 1 != height || data[data.Length - 769] != 12)
            throw new InvalidDataException("Unexpected PCX layout.");
        var pixels = new byte[width * height];
        int src = 128, dst = 0;
        while (dst < pixels.Length)
        {
            byte code = data[src++];
            int n = code >= 192 ? code & 63 : 1;
            byte color = code >= 192 ? data[src++] : code;
            if (n == 0 || dst + n > pixels.Length) throw new InvalidDataException("Invalid PCX run.");
            while (n-- > 0) pixels[dst++] = color;
        }
        return pixels;
    }

    static Color[] Palette(byte[] data)
    {
        var colors = new Color[256];
        for (int i = 0, p = data.Length - 768; i < colors.Length; ++i, p += 3)
            colors[i] = Color.FromArgb(data[p], data[p + 1], data[p + 2]);
        return colors;
    }

    // GRP frames have their own offsets and a scanline table. Skip transparent
    // runs so the original bevel remains visible under the command glyph.
    static void Draw(Bitmap sheet, int x, int y, byte[] grp, int frame, Color[] colors)
    {
        int p = 6 + frame * 8;
        int w = grp[p + 2], h = grp[p + 3], start = BitConverter.ToInt32(grp, p + 4);
        x += grp[p];
        y += grp[p + 1];
        for (int row = 0; row < h; ++row)
        {
            int src = start + Word(grp, start + row * 2);
            for (int col = 0; col < w; )
            {
                int code = grp[src++];
                bool skip = (code & 128) != 0, repeat = (code & 64) != 0;
                int n = code & (skip ? 127 : 63);
                if (n == 0 || col + n > w) throw new InvalidDataException("Invalid GRP run.");
                if (skip) { col += n; continue; }
                int index = repeat ? grp[src++] : 0;
                while (n-- > 0) sheet.SetPixel(x + col++, y + row, colors[repeat ? index : grp[src++]]);
            }
        }
    }

    static void Main(string[] args)
    {
        Directory.SetCurrentDirectory(args[0]);
        var icons = Read(@"unit\cmdbtns\cmdicons.grp");
        var pcx = Read(@"unit\cmdbtns\ticon.pcx");
        var table = Pixels(pcx, 96, 1);
        var palette = Palette(pcx);
        var gold = (Color[])palette.Clone();
        var gray = (Color[])palette.Clone();
        // The first two index remaps are available and disabled commands.
        for (int i = 0; i < 16; ++i)
        {
            gold[i] = palette[table[i]];
            gray[i] = palette[table[16 + i]];
        }

        int count = Word(icons, 0);
        if (count < 365 || count > 400) throw new InvalidDataException("Unexpected command icon count.");
        // 20 x 20 original 32px commands, followed by three 36px button faces
        // and a pair of progress strips for each race, in T/P/Z order.
        // Keep the original 640px atlas intact at left. Add the disabled
        // icons on the right so older configurators can still use this file.
        using (var sheet = new Bitmap(1280, 675, PixelFormat.Format32bppArgb))
        {
            for (int i = 0; i < count; ++i)
            {
                Draw(sheet, i % 20 * 32, i / 20 * 32, icons, i, gold);
                Draw(sheet, 640 + i % 20 * 32, i / 20 * 32, icons, i, gray);
            }
            for (int race = 0; race < 3; ++race)
            {
                char r = "tpz"[race];
                Draw(sheet, race * 36, 640, Read(@"unit\cmdbtns\" + r + "cmdbtns.grp"), 0, palette);
                for (int state = 0; state < 2; ++state)
                {
                    var strip = Read(@"game\" + r + (state == 0 ? "pbrempt.pcx" : "pbrfull.pcx"));
                    var pixels = Pixels(strip, 108, 9);
                    var colors = Palette(strip);
                    // Trim complete segments from the middle, keeping both end caps at 1:1.
                    for (int y = 0; y < 9; ++y)
                        for (int x = 0; x < 36; ++x)
                            sheet.SetPixel(108 + state * 36 + x, 640 + race * 9 + y,
                                           colors[pixels[y * 108 + (x < 18 ? x : x + 72)]]);
                }
            }
            sheet.Save(args[1], ImageFormat.Png);
        }
        Console.WriteLine("Imported {0} command icons and all three races' button frames and progress bars.", count);
    }
}
