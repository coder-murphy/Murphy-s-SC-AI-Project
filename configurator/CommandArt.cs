using System.Windows;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace ScAiConfigurator;

// The local sprite sheet comes from tools/import-hud-icons.ps1. Keep the
// original indexed artwork at 1:1 and reuse frozen crops across HUD refreshes.
internal sealed record CommandArt(BitmapSource Icon, BitmapSource Button, BitmapSource EmptyBar, BitmapSource FullBar)
{
    internal enum Race { Terran, Protoss, Zerg }

    private static readonly BitmapSource? Sheet = LoadSheet();
    private static readonly Dictionary<(Race, int, bool), CommandArt> Cache = new();

    private static BitmapSource? LoadSheet()
    {
        using var stream = typeof(CommandArt).Assembly.GetManifestResourceStream("ScAi.CommandIcons.png");
        if (stream == null) return null;
        var sheet = BitmapFrame.Create(stream, BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad);
        sheet.Freeze();
        return sheet;
    }

    public static CommandArt? Get(Race race, int frame, bool disabled = false)
    {
        if (Sheet == null) return null;
        var key = (race, frame, disabled);
        if (Cache.TryGetValue(key, out var art)) return art;

        BitmapSource Crop(int x, int y, int width, int height)
        {
            var image = new CroppedBitmap(Sheet, new Int32Rect(x, y, width, height));
            image.Freeze();
            return image;
        }

        var barY = 640 + (int)race * 9;
        bool nativeGray = Sheet.PixelWidth >= 1280;
        var icon = Crop(frame % 20 * 32 + (disabled && nativeGray ? 640 : 0), frame / 20 * 32, 32, 32);
        if (disabled && !nativeGray)
        {
            // First-generation portable atlases only contain the gold frames.
            icon = new FormatConvertedBitmap(icon, PixelFormats.Gray8, null, 0);
            icon.Freeze();
        }
        return Cache[key] = new CommandArt(icon,
            Crop((int)race * 36, 640, 36, 35),
            Crop(108, barY, 36, 9),
            Crop(144, barY, 36, 9));
    }
}
