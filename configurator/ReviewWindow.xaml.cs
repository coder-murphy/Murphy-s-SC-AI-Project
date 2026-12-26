using System.IO;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Threading;
using Microsoft.Win32;
using static ScAiConfigurator.ReviewCharts;

namespace ScAiConfigurator;

public partial class ReviewWindow : Window
{
    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(6) };
    private string _write = "";
    private DateTime _lastChange;
    private int _generation;
    private bool _binding, _lossMetric, _followLatest = true;
    private ReviewEntry? _external;
    private ReviewReport? _report;
    private ReviewPlayer[] _roster = [];
    private int _battle, _player, _skipped;

    public ReviewWindow()
    {
        InitializeComponent();
        _timer.Tick += (_, _) =>
        {
            if (!Games.IsDropDownOpen && _external == null && Changed() != _lastChange) _ = Reload();
        };
        Loaded += (_, _) => _timer.Start();
        Closed += (_, _) => { _timer.Stop(); ++_generation; };
    }

    public void UpdateClientDir(string clientDir, string? player = null, string? timestamp = null)
    {
        var write = Path.Combine(clientDir, "bwapi-data", "write");
        bool reset = !string.Equals(_write, write, StringComparison.OrdinalIgnoreCase);
        _write = write;
        _external = null;
        if (reset || player != null) _followLatest = player == null;
        _ = Reload(player, reset, timestamp);
    }

    private DateTime Changed()
    {
        try
        {
            return new[] { "last-match-report.json", "reports", "match-history.jsonl" }
                .Select(name => File.GetLastWriteTimeUtc(Path.Combine(_write, name))).Max();
        }
        catch (Exception ex) when (ReviewFiles.ReadError(ex)) { return DateTime.MinValue; }
    }

    private void Refresh_Click(object sender, RoutedEventArgs e)
    {
        _external = null;
        _ = Reload();
    }

    private async Task Reload(string? player = null, bool reset = false, string? timestamp = null)
    {
        int generation = ++_generation;
        var write = _write;
        var old = reset ? null : Games.SelectedItem as ReviewEntry;
        var changed = Changed();
        try
        {
            var (entries, skipped) = await Task.Run(() => ReviewFiles.Scan(write));
            if (generation != _generation) return;
            _lastChange = changed;
            _skipped = skipped;
            bool MatchesPlayer(ReviewEntry e) => string.Equals(e.Meta.PlayerId, player, StringComparison.OrdinalIgnoreCase);
            var selected = player != null
                ? entries.FirstOrDefault(e => MatchesPlayer(e) &&
                    (timestamp == null || timestamp == e.Meta.Timestamp || timestamp == e.HistoryTimestamp))
                : _followLatest ? entries.FirstOrDefault() : entries.FirstOrDefault(e => e.Key == old?.Key);
            if (selected == null && player == null) selected = entries.FirstOrDefault();
            _binding = true;
            Games.ItemsSource = entries;
            Games.SelectedItem = selected;
            Games.IsEnabled = entries.Count > 0;
            _binding = false;
            if (selected == null)
            {
                ShowEmpty(player == null ? "还没有可读的战报" : $"暂无 {player} 的对应战报",
                    "使用新版 AI 开始一局游戏后，这里会自动显示战报。也可以从其他电脑打开已归档的 JSON 文件。");
                return;
            }
            bool preserve = old?.Key == selected.Key ||
                (old?.Meta.Final == false && old.File != null && old.Meta.Winner == null &&
                 old.Meta.PlayerId == selected.Meta.PlayerId && old.Meta.Map == selected.Meta.Map &&
                 old.Meta.DurationSec <= selected.Meta.DurationSec);
            await Display(selected, preserve);
        }
        catch (Exception ex) when (ReviewFiles.ReadError(ex))
        {
            if (generation == _generation) ShowEmpty("战报目录暂时不可用", ex.Message);
        }
    }

    private async void Open_Click(object sender, RoutedEventArgs e)
    {
        var picker = new OpenFileDialog { Filter = "对局战报 (*.json)|*.json", Title = "打开战略复盘战报" };
        if (Directory.Exists(_write)) picker.InitialDirectory = _write;
        if (picker.ShowDialog(this) != true) return;
        try
        {
            var entry = ReviewFiles.HeaderFor(picker.FileName);
            var entries = Games.Items.OfType<ReviewEntry>().Where(g => g != _external && g.File != entry.File).ToList();
            _external = entry;
            entries.Insert(0, entry);
            _binding = true;
            Games.ItemsSource = entries;
            Games.SelectedItem = entry;
            Games.IsEnabled = true;
            _binding = false;
            await Display(entry);
        }
        catch (Exception ex) when (ReviewFiles.ReadError(ex))
        {
            Status.Text = "无法打开战报  ·  " + ex.Message;
        }
    }

    private async void Games_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_binding || Games.SelectedItem is not ReviewEntry entry) return;
        if (entry != _external) _external = null;
        _followLatest = Games.SelectedIndex == 0;
        await Display(entry);
    }

    private string Skipped => _skipped > 0 ? $"  ·  跳过 {_skipped} 条不可读记录" : "";

    private void ShowEmpty(string title, string hint)
    {
        Dashboard.Visibility = Visibility.Collapsed;
        Empty.Visibility = Visibility.Visible;
        EmptyTitle.Text = title;
        EmptyHint.Text = hint;
        Status.Text = _write + Skipped;
    }

    private async Task Display(ReviewEntry entry, bool preserve = false)
    {
        var generation = ++_generation;
        var previousBattle = preserve ? SelectedBattle?.Id : null;
        Status.Text = "正在读取战报…";
        try
        {
            var report = await Task.Run(() => ReviewFiles.Load(entry));
            if (generation != _generation) return;
            _report = report;
            _roster = report.Roster();
            if (!preserve || _player >= _roster.Length) _player = 0;
            if (!preserve || report.Legacy) _lossMetric = report.Legacy;
            Dashboard.Visibility = Visibility.Visible;
            Empty.Visibility = Visibility.Collapsed;
            var m = report.Meta;
            var totals = report.Totals;
            MapTitle.Text = m.MapTitle;
            MapTitle.ToolTip = m.MapTitle;
            Lineup.Text = $"{ReviewPlayer.NameWithRace(m.PlayerId, m.SelfRace)}   ·   {1 + m.Allies.Length} v {m.Enemies.Length}";
            Result.Text = m.Result;
            Result.Foreground = m.Winner == null ? Cyan : m.Winner.Value ? Green : Red;
            Duration.Text = ReviewReport.Time(m.DurationSec);
            Exchange.Text = totals == null ? "—" : ReviewReport.Exchange(totals.Enemy, totals.Self + totals.Ally);
            Exchange.Foreground = totals == null || totals.Enemy == totals.Self + totals.Ally ? Dim :
                totals.Enemy > totals.Self + totals.Ally ? Green : Red;
            SummaryLabel.Text = totals == null ? "得分" : "我方损失价值";
            Summary.Text = totals == null ? m.Score?.ToString("N0") ?? "—" : totals.Self.ToString("N0");
            TeamScore.Text = totals == null ? "仅有历史胜负记录" :
                $"我方 {totals.Self:N0}    盟友 {totals.Ally:N0}    敌方 {totals.Enemy:N0}";
            TimelinePanel.Visibility = MapPanel.Visibility = totals == null ? Visibility.Collapsed : Visibility.Visible;
            MetricSwitch.Visibility = report.Legacy ? Visibility.Collapsed : Visibility.Visible;
            BattleCount.Text = $"{report.Battles.Length} 场";
            NoBattles.Visibility = report.Battles.Length == 0 ? Visibility.Visible : Visibility.Collapsed;
            BattleDetail.Visibility = report.Battles.Length == 0 ? Visibility.Collapsed : Visibility.Visible;
            int index = Array.FindIndex(report.Battles, b => b.Id == previousBattle);
            if (index < 0 && report.Battles.Length != 0)
                index = Array.IndexOf(report.Battles, report.Battles.MaxBy(b => b.Size));
            _battle = index;
            RenderPlayers();
            SelectBattle(index);
            var source = entry == _external ? "外部战报" : entry.File == null ? "历史战绩" :
                m.Final ? "归档战报" : "进行中  ·  每 30 秒更新";
            Status.Text = $"{source}    ·    {Path.GetFileName(entry.File ?? "match-history.jsonl")}" + Skipped;
            Status.ToolTip = entry.File ?? _write;
        }
        catch (Exception ex) when (ReviewFiles.ReadError(ex))
        {
            if (generation == _generation) ShowEmpty("无法读取这份战报", ex.Message);
        }
    }

    private ReviewBattle? SelectedBattle => _report?.Battles.ElementAtOrDefault(_battle);

    private void Prev_Click(object sender, RoutedEventArgs e) => SelectBattle(_battle - 1);
    private void Next_Click(object sender, RoutedEventArgs e) => SelectBattle(_battle + 1);
    private void Timeline_SizeChanged(object sender, SizeChangedEventArgs e) => DrawTimeline();

    private void DrawTimeline()
    {
        if (_report != null) Scatter(Timeline, _report, _battle, SelectBattle);
    }

    private void SelectBattle(int index)
    {
        if (_report == null) return;
        _battle = index;
        DrawTimeline();
        DrawMap();
        if (SelectedBattle is not { } b) return;
        Prev.IsEnabled = _battle > 0;
        Next.IsEnabled = _battle < _report.Battles.Length - 1;
        var mode = b.Mode switch { "attack" => "进攻", "assist" => "支援", "defend" => "防守", "develop" => "发展", _ => b.Mode };
        var where = b.Tile is [var x, var y, ..] ? $"  ({x}, {y})" : "";
        BattleTitle.Text = $"#{b.Id}    {b.Clock}    {ReviewBattle.Zones[b.Lane]}{where}    ·    {mode}";
        BattleSummary.Text = $"团队交换 {b.Ratio}     我方损失 {b.Losses.Self:N0}    盟友 {b.Losses.Ally:N0}    敌方 {b.Losses.Enemy:N0}";
        static string Units(Dictionary<string, int> units) => units.Count == 0 ? "—" : string.Join("   ",
            units.OrderByDescending(p => p.Value).Select(p => $"{p.Key} ×{p.Value}"));
        BattleSummary.ToolTip = $"我方损失  {Units(b.Losses.SelfUnits)}\n敌方损失  {Units(b.Losses.EnemyUnits)}";
        var d = b.Deployment;
        Deployment.Text = $"出击 {d.StrikeSupply:0.#}   留守 {d.ReserveSupply:0.#}     现场人口（初始 → 峰值）  我 {d.InitLocalSelfSup:0.#} → {d.PeakLocalSelfSup:0.#}    友 {d.InitLocalAllySup:0.#} → {d.PeakLocalAllySup:0.#}    敌 {d.InitLocalEnemySup:0.#} → {d.PeakLocalEnemySup:0.#}";
        var sample = _report.Timeline.LastOrDefault(t => t.Sec <= b.StartSec);
        Economy.Text = sample == null ? "交战前暂无经济采样" :
            $"{ReviewReport.Time(sample.Sec)}  采样     水晶 {sample.Minerals:N0}     瓦斯 {sample.Gas:N0}     工人 {sample.Workers}     主力人口 {sample.ArmySupply:0.#}";
    }

    private void Ratio_Click(object sender, RoutedEventArgs e) { _lossMetric = false; RenderPlayers(); }
    private void Loss_Click(object sender, RoutedEventArgs e) { _lossMetric = true; RenderPlayers(); }

    private void RenderPlayers()
    {
        if (_report == null) return;
        PlayerRows.Children.Clear();
        RatioButton.Foreground = _lossMetric ? Dim : Cyan;
        LossButton.Foreground = _lossMetric ? Cyan : Dim;
        MetricHint.Text = _report.Totals == null ? "这场对局早于战报功能，未记录逐场战损或移动位置。" :
            _report.Legacy ? "旧战报仅含阵营合计。多人一方不拆分个人损失，热图仅示我方每分钟中心。" :
            _lossMetric ? "按可见损失统计，价值 = 水晶 + 1.5 × 瓦斯。点击玩家切换热图。" :
            "战损比 = 个人击毁价值 ÷ 阵亡价值（按游戏计数）。点击玩家切换热图。";
        double? Value(ReviewPlayer p) => _lossMetric ? p.Loss :
            p.DeadValue > 0 ? p.KilledValue / p.DeadValue : null;
        double max = Math.Max(1, _roster.Max(p => Value(p) ?? 0));
        for (int i = 0; i < _roster.Length; ++i)
        {
            var p = _roster[i];
            var color = p.Side == "self" ? Cyan : p.Side == "ally" ? Ally : Red;
            var row = new Grid();
            foreach (var width in new[] { new GridLength(56), new GridLength(1.3, GridUnitType.Star),
                         new GridLength(1.15, GridUnitType.Star), new GridLength(75) })
                row.ColumnDefinitions.Add(new() { Width = width });
            void Column(int n, UIElement element)
            {
                Grid.SetColumn(element, n);
                row.Children.Add(element);
            }
            static TextBlock Label(string text, Brush brush) => new()
            {
                Text = text, Foreground = brush, TextTrimming = TextTrimming.CharacterEllipsis,
                VerticalAlignment = VerticalAlignment.Center, FontSize = 13
            };
            bool duplicate = _roster.Any(other => other != p && other.Label == p.Label && other.Id != p.Id);
            Column(0, Label(duplicate ? $"{p.Role} #{p.Id}" : p.Role, color));
            Column(1, Label(p.Label, Brushes.White));
            var value = Value(p);
            bool perfect = !_lossMetric && p.KilledValue > 0 && p.DeadValue == 0 && !(p.Loss > 0);
            var bar = new Grid { Height = 9 };
            double frac = perfect ? 1 : Math.Clamp((value ?? 0) / max, 0, 1);
            bar.ColumnDefinitions.Add(new() { Width = new(frac, GridUnitType.Star) });
            bar.ColumnDefinitions.Add(new() { Width = new(1-frac, GridUnitType.Star) });
            var track = new Border { CornerRadius = new(4), Background = GridLine };
            Grid.SetColumnSpan(track, 2);
            bar.Children.Add(track);
            bar.Children.Add(new Border { CornerRadius = new(4), Background = color });
            if (_report.Totals != null) Column(2, bar);
            string metric = perfect ? "无损" : value?.ToString(_lossMetric ? "N0" : "0.00'×'") ?? "—";
            var number = Label(metric, color);
            number.HorizontalAlignment = HorizontalAlignment.Right;
            Column(3, number);
            var button = new Button
            {
                Height = 37, Padding = new(10,0,10,0), Margin = new(0,1,0,1), BorderThickness = new(0),
                Style = (Style)FindResource("MaterialDesignFlatButton"), Background = i == _player ? Paint(0x1B344A) : Brushes.Transparent,
                HorizontalContentAlignment = HorizontalAlignment.Stretch, Content = row,
                ToolTip = p.KilledValue + p.DeadValue > 0
                    ? $"{p.Details}\n击毁  {p.KilledValue:N0}      阵亡  {p.DeadValue:N0}\n水晶 + 1.5 × 瓦斯"
                    : p.Details
            };
            int index = i;
            button.Click += (_, _) => { _player = index; RenderPlayers(); DrawMap(); };
            PlayerRows.Children.Add(button);
        }

        var selected = _roster[_player];
        PlayerTitle.Text = selected.Label;
        PlayerTitle.ToolTip = selected.Details;
        if (_report.Totals == null)
        {
            Brief.Text = $"{selected.Role}    {selected.Faction}\n地图    {_report.Meta.MapTitle}\n对局时长    {Duration.Text}";
            Coverage.Text = "新版 AI 完成对局后会自动归档详细战报。";
            return;
        }
        var units = selected.Kills + selected.Deaths > 0 ? $"{selected.Kills} / {selected.Deaths}" : "—";
        Brief.Text = $"击毁 / 阵亡    {units}        兵力峰值    {selected.PeakArmy?.ToString("0.#") ?? "—"}\n" +
            $"损失水晶    {selected.LostM?.ToString("N0") ?? "—"}        瓦斯    {selected.LostG?.ToString("N0") ?? "—"}\n" +
            $"工人损失    {selected.WorkersLost?.ToString() ?? "—"}        基地损失    {selected.BasesLost?.ToString() ?? "—"}";
        Coverage.Text = _report.Legacy ? "此战报未记录玩家路径。地图按已知坐标估计范围。" :
            "每 3 秒采样移动单位，按 4 × 4 格累计到访。兵力和移动受视野限制，未提供的统计标为 —。";
    }

    private void DrawMap()
    {
        if (_report?.Totals == null) { Heat.Source = null; return; }
        var p = _roster[_player];
        HeatName.Text = _report.Legacy ? "我方中心采样" : p.Label;
        HeatName.ToolTip = _report.Legacy ? null : p.Details;
        Heat.Source = Heatmap(_report, p, SelectedBattle);
        bool empty = _report.Legacy ? !_report.Timeline.Any(t => t.ArmyCenter is { Length: >= 2 }) : p.Visits.Length == 0;
        MapHint.Text = Heat.Source == null ? "没有可用的地图坐标" : "尚无移动采样";
        MapHint.Visibility = empty || Heat.Source == null ? Visibility.Visible : Visibility.Collapsed;
    }
}
