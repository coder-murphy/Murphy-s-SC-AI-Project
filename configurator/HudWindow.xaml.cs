using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Threading;
using MaterialDesignThemes.Wpf;

namespace ScAiConfigurator;

public partial class HudWindow : Window
{
    [StructLayout(LayoutKind.Sequential)]
    private struct RECT
    {
        public int Left;
        public int Top;
        public int Right;
        public int Bottom;
    }

    [DllImport("user32.dll", SetLastError = true)]
    private static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);

    [DllImport("user32.dll", CharSet = CharSet.Auto)]
    private static extern IntPtr FindWindow(string? lpClassName, string? lpWindowName);

    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(1) };
    private string _clientDir;

    private readonly HudQueue.Lane[] _lanes = HudQueue.CreateLanes();
    public event RoutedEventHandler? RecordsRequested;

    private void Records_Click(object sender, RoutedEventArgs e) => RecordsRequested?.Invoke(this, e);

    private static readonly HashSet<string> StarterNoiseTechs = new()
    {
        "", "Scanner_Sweep", "Defensive_Matrix", "Infestation", "Dark_Swarm",
        "Parasite", "Archon_Warp", "Dark_Archon_Meld", "Feedback", "Healing", "Nuclear_Strike"
    };

    public HudWindow(string clientDir)
    {
        InitializeComponent();
        QueueLanes.ItemsSource = _lanes;
        _clientDir = clientDir;
        _timer.Tick += (_, _) => Refresh();
        Loaded += (_, _) =>
        {
            // Snap once to the right edge of the StarCraft window on open; does NOT follow drags.
            SnapToStarCraftRight();
            Refresh();
            _timer.Start();
        };
        Closed += (_, _) => _timer.Stop();
    }

    public void UpdateClientDir(string clientDir)
    {
        if (clientDir != _clientDir)
        {
            LineupText.Visibility = Visibility.Collapsed;
            foreach (var lane in _lanes) lane.Items.Clear();
            QueueSummary.Text = "5 通道";
        }
        _clientDir = clientDir;
        Refresh();
    }

    // ---------------------------------------------------------------- window positioning

    private void SnapToStarCraftRight()
    {
        var dpiX = 1.0;
        var dpiY = 1.0;
        var src = PresentationSource.FromVisual(this);
        if (src?.CompositionTarget != null)
        {
            dpiX = src.CompositionTarget.TransformFromDevice.M11;
            dpiY = src.CompositionTarget.TransformFromDevice.M22;
        }

        IntPtr hwnd = FindStarCraftHwnd();
        double desiredLeft;
        double desiredTop;

        if (hwnd != IntPtr.Zero && GetWindowRect(hwnd, out var rect) && rect.Right > rect.Left)
        {
            desiredLeft = rect.Right * dpiX + 6;
            desiredTop = rect.Top * dpiY;
        }
        else
        {
            var wa = SystemParameters.WorkArea;
            desiredLeft = wa.Right - Width - 12;
            desiredTop = wa.Top + 40;
        }

        // Clamp cleanly inside virtual desktop bounds so the window is never pushed off-screen.
        double vLeft = SystemParameters.VirtualScreenLeft;
        double vTop = SystemParameters.VirtualScreenTop;
        double vRight = vLeft + SystemParameters.VirtualScreenWidth;
        double vBottom = vTop + SystemParameters.VirtualScreenHeight;

        if (desiredLeft + Width > vRight) desiredLeft = vRight - Width - 4;
        if (desiredLeft < vLeft) desiredLeft = vLeft + 4;
        if (desiredTop + Height > vBottom) desiredTop = Math.Max(vTop + 4, vBottom - Height - 4);
        if (desiredTop < vTop) desiredTop = vTop + 4;

        Left = desiredLeft;
        Top = desiredTop;
    }

    private static IntPtr FindStarCraftHwnd()
    {
        var byTitle = FindWindow("SWarClass", null);
        if (byTitle != IntPtr.Zero) return byTitle;
        byTitle = FindWindow(null, "Brood War");
        if (byTitle != IntPtr.Zero) return byTitle;
        foreach (var name in new[] { "StarCraft", "starcraft" })
        {
            try
            {
                var procs = Process.GetProcessesByName(name);
                foreach (var p in procs)
                {
                    if (p.MainWindowHandle != IntPtr.Zero) return p.MainWindowHandle;
                }
            }
            catch
            {
                // ignore access errors
            }
        }
        return IntPtr.Zero;
    }

    private void Header_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
    {
        if (e.ChangedButton == MouseButton.Left) DragMove();
    }

    private void Snap_Click(object sender, RoutedEventArgs e) => SnapToStarCraftRight();

    private void Topmost_Click(object sender, RoutedEventArgs e)
    {
        bool on = TopmostBtn.IsChecked == true;
        Topmost = on;
        PinIcon.Kind = on ? PackIconKind.Pin : PackIconKind.PinOff;
        PinIcon.Foreground = new SolidColorBrush(on ? Color.FromRgb(0xFF, 0xB3, 0x00) : Color.FromRgb(0x64, 0x74, 0x8B));
    }

    private void Close_Click(object sender, RoutedEventArgs e) => Close();

    // ---------------------------------------------------------------- live polling

    private static string ReadTextShared(string path)
    {
        using var fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        using var sr = new StreamReader(fs);
        return sr.ReadToEnd();
    }

    private void Refresh()
    {
        if (string.IsNullOrWhiteSpace(_clientDir))
        {
            LiveStatusText.Text = "未选择客户端目录";
            LiveDot.Fill = Brushes.SlateGray;
            return;
        }

        var writeDir = Path.Combine(_clientDir, "bwapi-data", "write");
        var statePath = Path.Combine(writeDir, "state.json");
        if (!File.Exists(statePath))
        {
            LiveStatusText.Text = "等待对局生成 state.json...";
            LiveDot.Fill = Brushes.SlateGray;
            return;
        }

        try
        {
            var mtime = File.GetLastWriteTimeUtc(statePath);
            var ageSec = (DateTime.UtcNow - mtime).TotalSeconds;
            bool fresh = ageSec <= 6.0;
            LiveDot.Fill = new SolidColorBrush(fresh ? Color.FromRgb(0x34, 0xD3, 0x99) : Color.FromRgb(0xFB, 0xBF, 0x24));
            LiveStatusText.Text = fresh ? $"实时同步 ({mtime.ToLocalTime():HH:mm:ss})" : $"历史快照 ({(int)ageSec}s 前)";

            using var doc = JsonDocument.Parse(ReadTextShared(statePath));
            var r = doc.RootElement;

            int GI(string k) => r.TryGetProperty(k, out var v) && v.TryGetInt32(out var n) ? n : 0;
            string GS(string k) => r.TryGetProperty(k, out var v) ? (v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : v.ToString()) : "";

            var aiName = GS("aiName");
            AiTitleText.Text = string.IsNullOrWhiteSpace(aiName) ? "SC AI · HUD" : aiName.ToUpperInvariant();
            LineupText.Text = ReviewPlayer.LiveLineup(r);
            LineupText.Visibility = LineupText.Text.Length > 0 ? Visibility.Visible : Visibility.Collapsed;

            int secs = GI("seconds");
            GameTimeText.Text = $"{secs / 60:00}:{secs % 60:00}";
            FrameText.Text = $"  #{GI("frame")}";

            int minerals = GI("minerals");
            int gas = GI("gas");
            int supUsed = GI("supplyUsed");
            int supTotal = GI("supplyTotal");
            MineralsText.Text = minerals.ToString();
            GasText.Text = gas.ToString();
            SupplyText.Text = $"{supUsed}/{supTotal}";
            SupplyBar.Value = supTotal > 0 ? Math.Min(100, supUsed * 100.0 / supTotal) : 0;
            SupplyBar.Foreground = new SolidColorBrush((supTotal > 0 && supTotal - supUsed <= 2)
                ? Color.FromRgb(0xFB, 0x71, 0x85)
                : Color.FromRgb(0xF5, 0x9E, 0x0B));

            int workers = GI("workers");
            int mW = GI("mineralWorkers");
            int gW = GI("gasWorkers");
            int iW = GI("idleWorkers");
            WorkerText.Text = $"农民 {workers} (矿 {mW} · 气 {gW} · 闲 {iW})";
            WorkerText.Foreground = new SolidColorBrush((iW > 0 || (gW == 0 && workers >= 10))
                ? Color.FromRgb(0xFB, 0xBF, 0x24)
                : Color.FromRgb(0xCB, 0xD5, 0xE1));

            ArmyText.Text = $"军 {GI("armySupply")} / 敌 {GI("enemyArmySupplyVisible")}";

            int threat = GI("threatLevel");
            (string label, Color bg, Color fg) = threat switch
            {
                3 => ("基地受袭!", Color.FromRgb(0x4C, 0x11, 0x1D), Color.FromRgb(0xFB, 0x71, 0x85)),
                2 => ("交战中", Color.FromRgb(0x45, 0x27, 0x09), Color.FromRgb(0xFB, 0xBF, 0x24)),
                1 => ("发现敌情", Color.FromRgb(0x1E, 0x33, 0x4A), Color.FromRgb(0x7D, 0xD3, 0xFC)),
                _ => ("安全", Color.FromRgb(0x10, 0x31, 0x26), Color.FromRgb(0x6E, 0xE7, 0xB7)),
            };
            ThreatText.Text = label;
            ThreatBadge.Background = new SolidColorBrush(bg);
            ThreatText.Foreground = new SolidColorBrush(fg);

            string mode = GS("mode");
            (string mCn, Color mBg, Color mFg) = mode switch
            {
                "attack" => ("进攻 attack", Color.FromRgb(0x45, 0x1A, 0x21), Color.FromRgb(0xFC, 0xA5, 0xA5)),
                "defend" => ("防守 defend", Color.FromRgb(0x42, 0x2E, 0x0B), Color.FromRgb(0xFC, 0xD3, 0x4D)),
                "assist" => ("协防 assist", Color.FromRgb(0x2E, 0x1F, 0x4B), Color.FromRgb(0xC4, 0xB5, 0xFD)),
                "retreat" => ("撤退 retreat", Color.FromRgb(0x33, 0x41, 0x55), Color.FromRgb(0xE2, 0xE8, 0xF0)),
                _ => ("发育 develop", Color.FromRgb(0x0E, 0x30, 0x42), Color.FromRgb(0x7D, 0xD3, 0xFC)),
            };
            ModeText.Text = mCn;
            ModeBadge.Background = new SolidColorBrush(mBg);
            ModeText.Foreground = new SolidColorBrush(mFg);
            OrderText.Text = $"指令: {GS("order")}";

            string apmMode = GS("apmMode");
            int apmCap = GI("apmCap");
            int apmVal = GI("apm");
            int bwApm = GI("bwapiApm");
            int apmDropped = GI("apmDropped");
            (string apmLabel, Color apmBg, Color apmFg) = apmMode switch
            {
                "normal" => ($"常规 {(apmCap > 0 ? apmCap : 300)}", Color.FromRgb(0x10, 0x31, 0x26), Color.FromRgb(0x6E, 0xE7, 0xB7)),
                "berserk" => ("狂暴 ∞", Color.FromRgb(0x4C, 0x11, 0x1D), Color.FromRgb(0xFB, 0x71, 0x85)),
                "custom" => ($"自定义 {apmCap}", Color.FromRgb(0x1E, 0x3A, 0x5F), Color.FromRgb(0x7D, 0xD3, 0xFC)),
                _ => ($"职业 {(apmCap > 0 ? apmCap : 550)}", Color.FromRgb(0x42, 0x2E, 0x0B), Color.FromRgb(0xFC, 0xD3, 0x4D)),
            };
            ApmModeText.Text = apmLabel;
            ApmModeBadge.Background = new SolidColorBrush(apmBg);
            ApmModeText.Foreground = new SolidColorBrush(apmFg);
            ApmStatsText.Text = apmCap > 0
                ? $"APM {apmVal}/{apmCap} · BW {bwApm} · 限 {apmDropped}"
                : $"APM {apmVal}/∞ · BW {bwApm}";

            QueueSummary.Text = HudQueue.Update(_lanes, r);

            // Build metadata
            int unfinishedCount = r.TryGetProperty("unfinished", out var uf) && uf.ValueKind == JsonValueKind.Array ? uf.GetArrayLength() : 0;
            int pendingCount = r.TryGetProperty("pendingBuilds", out var pb) && pb.ValueKind == JsonValueKind.Array ? pb.GetArrayLength() : 0;
            int blockedCount = r.TryGetProperty("blockedTiles", out var bt) && bt.ValueKind == JsonValueKind.Array ? bt.GetArrayLength() : 0;
            BuildMetaText.Text = $"残楼 {unfinishedCount} · 预留 {pendingCount} · 拉黑 {blockedCount}";

            // Units census chips
            UnitsPanel.Children.Clear();
            if (r.TryGetProperty("units", out var units) && units.ValueKind == JsonValueKind.Object)
            {
                foreach (var prop in units.EnumerateObject().OrderByDescending(p => p.Value.GetInt32()))
                {
                    int cnt = prop.Value.GetInt32();
                    if (cnt <= 0) continue;
                    string unitLabel = HudQueue.ShortName(prop.Name);
                    var chip = new Border
                    {
                        Background = new SolidColorBrush(Color.FromRgb(0x18, 0x24, 0x35)),
                        BorderBrush = new SolidColorBrush(Color.FromRgb(0x2B, 0x3E, 0x56)),
                        BorderThickness = new Thickness(1),
                        CornerRadius = new CornerRadius(4),
                        Padding = new Thickness(6, 2, 6, 2),
                        Margin = new Thickness(0, 0, 4, 4),
                        ToolTip = prop.Name,
                        Child = new TextBlock
                        {
                            Text = $"{unitLabel} {cnt}",
                            FontSize = 10.5,
                            FontFamily = new FontFamily("Consolas"),
                            Foreground = new SolidColorBrush(Color.FromRgb(0xE2, 0xE8, 0xF0))
                        }
                    };
                    UnitsPanel.Children.Add(chip);
                }
            }

            // Techs & upgrades
            var techItems = new List<string>();
            if (r.TryGetProperty("techs", out var ts) && ts.ValueKind == JsonValueKind.Array)
            {
                foreach (var t in ts.EnumerateArray())
                {
                    var name = t.GetString() ?? "";
                    if (!StarterNoiseTechs.Contains(name)) techItems.Add($"✓{name}");
                }
            }
            if (r.TryGetProperty("upgrades", out var ups) && ups.ValueKind == JsonValueKind.Array)
            {
                foreach (var u in ups.EnumerateArray())
                {
                    var name = u.GetString() ?? "";
                    if (!string.IsNullOrEmpty(name)) techItems.Add($"↑{name}");
                }
            }
            if (r.TryGetProperty("researching", out var rs) && rs.ValueKind == JsonValueKind.Array)
            {
                foreach (var x in rs.EnumerateArray())
                {
                    var name = x.GetString() ?? "";
                    if (!string.IsNullOrEmpty(name)) techItems.Add($"⏳{name}");
                }
            }
            if (r.TryGetProperty("upgrading", out var us) && us.ValueKind == JsonValueKind.Array)
            {
                foreach (var x in us.EnumerateArray())
                {
                    var name = x.GetString() ?? "";
                    if (!string.IsNullOrEmpty(name)) techItems.Add($"⏳{name}");
                }
            }
            TechText.Text = techItems.Count > 0 ? string.Join("  ", techItems) : "（暂无关键科技）";

            // Live blackbox feed
            EventsPanel.Children.Clear();
            var bbPath = Path.Combine(writeDir, "blackbox.json");
            if (File.Exists(bbPath))
            {
                using var bdoc = JsonDocument.Parse(ReadTextShared(bbPath));
                if (bdoc.RootElement.TryGetProperty("events", out var ev) && ev.ValueKind == JsonValueKind.Array)
                {
                    var lines = ev.EnumerateArray().Select(x => x.GetString() ?? "").TakeLast(10).Reverse();
                    foreach (var line in lines)
                    {
                        Color col = Color.FromRgb(0x94, 0xA3, 0xB8);
                        if (line.Contains("fail:") || line.Contains("canceled") || line.Contains("error"))
                            col = Color.FromRgb(0xFB, 0x71, 0x85);
                        else if (line.Contains("cmd:"))
                            col = Color.FromRgb(0x6E, 0xE7, 0xB7);
                        else if (line.Contains("mode ->") || line.Contains("order ->") || line.Contains("ai started"))
                            col = Color.FromRgb(0xFC, 0xD3, 0x4D);
                        else if (line.Contains("diag:"))
                            col = Color.FromRgb(0x38, 0xBD, 0xF8);

                        EventsPanel.Children.Add(new TextBlock
                        {
                            Text = line,
                            FontSize = 10,
                            FontFamily = new FontFamily("Consolas"),
                            Foreground = new SolidColorBrush(col),
                            TextWrapping = TextWrapping.Wrap,
                            Margin = new Thickness(0, 1, 0, 1)
                        });
                    }
                }
            }
        }
        catch (Exception ex)
        {
            LiveStatusText.Text = "读取暂缓：" + ex.Message;
        }
    }

}
