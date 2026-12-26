using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;

namespace ScAiConfigurator;

internal static class ReviewCharts
{
    public static readonly Brush Cyan = Paint(0x66DCF3), Gold = Paint(0xFFD188), Dim = Paint(0x96ACC4),
        Green = Paint(0x5BDFC0), Red = Paint(0xFA8096), Ally = Paint(0x94B6FF), GridLine = Paint(0x27394C);
    public static Brush Paint(int rgb)
    {
        var brush = new SolidColorBrush(Color.FromRgb((byte)(rgb >> 16), (byte)(rgb >> 8), (byte)rgb));
        brush.Freeze();
        return brush;
    }

    public static void Scatter(Canvas canvas, ReviewReport report, int selected, Action<int> choose)
    {
        canvas.Children.Clear();
        double width = canvas.ActualWidth, height = canvas.ActualHeight;
        if (width < 140 || height < 100 || report.Battles.Length == 0) return;
        const double left = 65, top = 5;
        double right = width - 22, lane = (height - top - 24) / 4;
        int end = Math.Max(1, Math.Max(report.Meta.DurationSec, report.Battles.Max(b => b.EndSec)));
        double X(int sec) => left + Math.Clamp((double)sec / end, 0, 1) * (right - left);
        double Y(int row) => top + lane * (row + 0.5);
        void Place(UIElement item, double x, double y)
        {
            Canvas.SetLeft(item, x);
            Canvas.SetTop(item, y);
            canvas.Children.Add(item);
        }
        void Label(string text, double x, double y, double w, TextAlignment align) =>
            Place(new TextBlock { Text = text, Width = w, TextAlignment = align, FontSize = 11.5, Foreground = Dim }, x, y);
        for (int i = 0; i < 4; ++i)
        {
            Label(ReviewBattle.Zones[i], 0, Y(i) - 9, left, TextAlignment.Left);
            Place(new Rectangle { Width = right - left, Height = 1, Fill = GridLine }, left, Y(i));
        }
        int ticks = Math.Max(2, (int)((right - left) / 92));
        for (int i = 0; i <= ticks; ++i)
        {
            int sec = (int)Math.Round((double)end * i / ticks);
            Place(new Rectangle { Width = 1, Height = 4 * lane, Fill = GridLine, Opacity = .64 }, X(sec), top);
            Label(ReviewReport.Time(sec), X(sec) - 22, height - 19, 44, TextAlignment.Center);
        }
        double max = Math.Max(1, report.Battles.Max(b => b.Size));
        // Horizontal position always encodes time. Offset overlapping dots only inside their lane.
        List<(double x, int lane)> placed = [];
        for (int i = 0; i < report.Battles.Length; ++i)
        {
            var b = report.Battles[i];
            double x = X(b.StartSec), r = 4 + 6 * Math.Sqrt(Math.Max(0, b.Size) / max);
            int nearby = placed.Count(p => p.lane == b.Lane && Math.Abs(x - p.x) < 19);
            double y = Y(b.Lane) + ((nearby % 3) switch { 1 => -8, 2 => 8, _ => 0 });
            placed.Add((x, b.Lane));
            var color = b.Net > 0 ? Green : b.Net < 0 ? Red : Dim;
            if (i == selected)
            {
                Place(new Line { X2 = 0, Y2 = 4 * lane, Stroke = Gold, Opacity = .65,
                    StrokeDashArray = new DoubleCollection { 3, 4 }, IsHitTestVisible = false }, x, top);
                Place(new Ellipse { Width = 2*r+8, Height = 2*r+8, Stroke = Gold, StrokeThickness = 1.6,
                    IsHitTestVisible = false }, x-r-4, y-r-4);
            }
            var dot = new Ellipse
            {
                Width = 2 * r, Height = 2 * r, Fill = color, Stroke = Paint(0x0B1625), StrokeThickness = 1.2,
                Cursor = System.Windows.Input.Cursors.Hand,
                ToolTip = $"{b.Clock}   {ReviewBattle.Zones[b.Lane]}\n团队交换比  {b.Ratio}\n我方  {b.Losses.Self:N0}    盟友  {b.Losses.Ally:N0}    敌方  {b.Losses.Enemy:N0}"
            };
            int index = i;
            dot.MouseLeftButtonDown += (_, _) => choose(index);
            ToolTipService.SetInitialShowDelay(dot, 120);
            Place(dot, x-r, y-r);
        }
    }

    // Sparse bins record movement endpoints. Never connect sightings with
    // straight lines across rivers or across periods without vision.
    public static ImageSource? Heatmap(ReviewReport report, ReviewPlayer player, ReviewBattle? battle)
    {
        var m = report.Meta;
        var samples = report.Legacy
            ? report.Timeline.Where(t => t.ArmyCenter is { Length: >= 2 }).Select(t => new[] { t.ArmyCenter![0], t.ArmyCenter[1], 1 }).ToArray()
            : player.Visits;
        bool Valid(int[]? p) => p is { Length: >= 2 } && p[0] is >= 0 and < 256 && p[1] is >= 0 and < 256;
        var points = samples.Where(p => Valid(p) && p.Length >= 3 && p[2] > 0).ToArray();
        var markers = new[] { m.SelfBase, m.AllyBase, m.EnemyBase, battle?.Tile };
        var coords = points.Concat(markers.OfType<int[]>()).Concat(report.Battles.Select(b => b.Tile).OfType<int[]>()).Where(Valid);
        int extent = coords.Select(p => Math.Max(p[0], p[1])).DefaultIfEmpty(0).Max();
        if (extent == 0 && !report.HasDimensions) return null;
        int inferred = Math.Clamp((extent / 32 + 1) * 32, 64, 256);
        int w = report.HasDimensions ? m.MapWidth : inferred, h = report.HasDimensions ? m.MapHeight : inferred;
        int scale = Math.Clamp(512 / Math.Max(w,h), 2, 8);
        int width = scale * w, height = scale * h;
        var density = new double[width * height];
        int radius = 6 * scale;
        double peak = 0;
        foreach (var p in points)
        {
            int offset = report.Legacy ? 0 : 2;
            int cx = (p[0] + offset) * scale, cy = (p[1] + offset) * scale;
            for (int y = Math.Max(0, cy-radius); y < Math.Min(height, cy+radius); y++)
                for (int x = Math.Max(0, cx-radius); x < Math.Min(width, cx+radius); x++)
                {
                    double f = 1 - ((x-cx)*(x-cx) + (y-cy)*(y-cy)) / (double)(radius*radius);
                    if (f <= 0) continue;
                    peak = Math.Max(peak, density[y*width+x] += p[2] * f*f*f);
                }
        }
        var pixels = new int[width * height];
        bool terrain = report.Terrain.Length == w * h;
        int[] stops = [0x276B96, 0x2CD0DB, 0xFFE07D, 0xFF6641];
        double normalizer = Math.Log(1 + peak);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
            {
                int i = y*width + x;
                var level = terrain ? report.Terrain[(y/scale)*w + x/scale] : '1';
                int bg = level switch { '0' => 0x0B1729, '2' => 0x2B4456, '3' => 0x39576A, _ => 0x1B3144 };
                if (x % (scale*16) == 0 || y % (scale*16) == 0) bg = Mix(bg, 0x7FBBD5, .13);
                if (density[i] > 0)
                {
                    double t = Math.Log(1 + density[i]) / normalizer;
                    int j = Math.Min(2, (int)(t * 3));
                    bg = Mix(bg, Mix(stops[j], stops[j+1], t*3-j), Math.Min(.96, t*3));
                }
                pixels[i] = bg;
            }
        var bitmap = BitmapSource.Create(width, height, 96, 96, PixelFormats.Bgr32, null, pixels, 4 * width);
        var drawing = new DrawingGroup();
        using (var ctx = drawing.Open())
        {
            var rect = new Rect(0, 0, width, height);
            ctx.PushClip(new RectangleGeometry(rect));
            ctx.DrawImage(bitmap, rect);
            double size = Math.Max(width, height) / 302.0;
            Brush[] colors = [Cyan, Ally, Red, Gold];
            for (int i = 0; i < markers.Length; ++i)
            {
                var p = markers[i];
                if (!Valid(p)) continue;
                var center = new Point((p![0]+.5) * scale, (p[1]+.5) * scale);
                if (i < 3)
                {
                    ctx.DrawRectangle(colors[i], new Pen(Brushes.White, size),
                        new Rect(center.X - 4*size, center.Y - 4*size, 8*size, 8*size));
                }
                else
                {
                    ctx.DrawEllipse(null, new Pen(Brushes.Black, 3*size), center, 9*size, 9*size);
                    ctx.DrawEllipse(null, new Pen(Gold, 2*size), center, 9*size, 9*size);
                    ctx.DrawEllipse(Gold, new Pen(Brushes.Black, size), center, 3*size, 3*size);
                }
            }
            ctx.Pop();
        }
        var image = new DrawingImage(drawing);
        image.Freeze();
        return image;
    }

    private static int Mix(int a, int b, double t)
    {
        int Channel(int shift) => (int)(((a >> shift) & 255)*(1-t) + ((b >> shift) & 255)*t) << shift;
        return Channel(16) | Channel(8) | Channel(0);
    }
}
