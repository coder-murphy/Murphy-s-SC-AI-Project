using System.Diagnostics;
using System.IO;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Threading;

namespace ScAiConfigurator;

public partial class RecordsWindow : Window
{
    public event Action<string?, string?>? ReviewRequested;
    private void Review_Click(object sender, RoutedEventArgs e) =>
        ReviewRequested?.Invoke(IdSelector.SelectedItem as string, null);

    private void ReviewRow_DoubleClick(object sender, System.Windows.Input.MouseButtonEventArgs e)
    {
        if (sender is DataGridRow { Item: MatchRow match } && e.ChangedButton == System.Windows.Input.MouseButton.Left)
            ReviewRequested?.Invoke(IdSelector.SelectedItem as string, match.Timestamp);
    }

    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(5) };
    private string _clientDir;
    private bool _suppressSelection;
    private string? _selectedId;
    private string? _selectedRace;
    private ProfileAggregate? _latest;
    private List<ProfileAggregate> _profiles = [];

    private static readonly SolidColorBrush BrushWin = FreezeBrush(Color.FromRgb(110, 231, 183));
    private static readonly SolidColorBrush BrushLoss = FreezeBrush(Color.FromRgb(251, 113, 133));
    private static readonly SolidColorBrush BrushNeutral = FreezeBrush(Color.FromRgb(148, 163, 184));

    public RecordsWindow(string clientDir)
    {
        InitializeComponent();
        _clientDir = clientDir;
        _timer.Tick += (_, _) => RefreshRecords();
        _timer.Start();
        Loaded += (_, _) => RefreshRecords();
        Closed += (_, _) => _timer.Stop();
    }

    private static SolidColorBrush FreezeBrush(Color c)
    {
        var b = new SolidColorBrush(c);
        b.Freeze();
        return b;
    }

    public void UpdateClientDir(string clientDir)
    {
        if (!string.Equals(clientDir, _clientDir, StringComparison.OrdinalIgnoreCase))
            _selectedId = _selectedRace = null;
        _clientDir = clientDir;
        RefreshRecords();
    }

    private void Refresh_Click(object sender, RoutedEventArgs e) => RefreshRecords();

    private void OpenWriteDir_Click(object sender, RoutedEventArgs e)
    {
        try
        {
            var writeDir = Path.Combine(_clientDir, "bwapi-data", "write");
            Directory.CreateDirectory(writeDir);
            Process.Start(new ProcessStartInfo(writeDir) { UseShellExecute = true });
        }
        catch (Exception ex)
        {
            StatusLabel.Text = "打开数据目录失败：" + ex.Message;
        }
    }

    private void Selector_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_suppressSelection) return;
        _selectedId = IdSelector.SelectedItem as string;
        _selectedRace = sender == RaceSelector ? RaceSelector.SelectedItem as string : null;
        RenderSelection();
    }

    private static HashSet<string> ReadCharacterIds(string clientDir)
    {
        var ids = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        var dir = Path.Combine(clientDir, "characters");
        if (!Directory.Exists(dir)) return ids;
        try
        {
            foreach (var file in Directory.EnumerateFiles(dir))
            {
                var ext = Path.GetExtension(file);
                if (!ext.Equals(".mpc", StringComparison.OrdinalIgnoreCase) &&
                    !ext.Equals(".spc", StringComparison.OrdinalIgnoreCase)) continue;
                var id = Path.GetFileNameWithoutExtension(file);
                if (!string.IsNullOrWhiteSpace(id)) ids.Add(id);
            }
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            // The game directory can disappear during refresh. History IDs still work.
        }
        return ids;
    }

    private static string PlayerId(JsonElement row, string title)
    {
        if (row.TryGetProperty("playerId", out var field) && field.GetString() is string id && !string.IsNullOrWhiteSpace(id))
            return id;
        // Older records only carry the composite title, e.g. "Bot(Protoss)".
        var start = title.LastIndexOf('(');
        return start > 0 && title.EndsWith(')') &&
            title[(start + 1)..^1] is "Terran" or "Protoss" or "Zerg" or "Unknown" or "T" or "P" or "Z" or "U"
            ? title[..start] : title;
    }

    private void SetOptions(ComboBox selector, List<string> values, string? selected)
    {
        _suppressSelection = true;
        try
        {
            // Keep an open menu and its scroll position intact across timer ticks.
            if (selector.ItemsSource is not List<string> current || !current.SequenceEqual(values))
                selector.ItemsSource = values;
            selector.IsEnabled = values.Count > 0;
            selector.SelectedItem = selected ?? values.FirstOrDefault();
        }
        finally { _suppressSelection = false; }
    }

    private void RenderSelection()
    {
        var id = IdSelector.SelectedItem as string;
        var profiles = _profiles.Where(p => string.Equals(p.PlayerId, id, StringComparison.OrdinalIgnoreCase)).ToList();
        var races = profiles.Select(p => p.RaceName).Distinct().ToList();
        if (_selectedRace != null && !races.Contains(_selectedRace)) _selectedRace = null;
        var recentRace = _latest != null && profiles.Contains(_latest) ? _latest.RaceName : null;
        SetOptions(RaceSelector, races, _selectedRace ?? recentRace);
        RaceSelector.Visibility = races.Count > 1 ? Visibility.Visible : Visibility.Collapsed;
        var race = RaceSelector.SelectedItem as string;
        var selected = profiles.FirstOrDefault(p => p.RaceName == race);
        if (selected != null) RenderProfile(selected);
        else RenderEmpty(id);
    }

    private void RefreshRecords()
    {
        var parsed = new Dictionary<string, ProfileAggregate>(StringComparer.OrdinalIgnoreCase);
        ProfileAggregate? latest = null;
        string? error = null;
        try
        {
            var writeDir = Path.Combine(_clientDir, "bwapi-data", "write");
            var historyPath = Path.Combine(writeDir, "match-history.jsonl");
            var recordsPath = Path.Combine(writeDir, "match-records.json");

            if (File.Exists(historyPath))
            {
                foreach (var raw in File.ReadLines(historyPath))
                {
                    var line = raw.Trim();
                    if (line.Length == 0) continue;
                    try
                    {
                        using var doc = JsonDocument.Parse(line);
                        var r = doc.RootElement;
                        var title = r.TryGetProperty("title", out var tEl) ? (tEl.GetString() ?? "") : "";
                        if (string.IsNullOrWhiteSpace(title)) continue;

                        var win = r.TryGetProperty("winner", out var wEl) && wEl.ValueKind == JsonValueKind.True;
                        var cat = r.TryGetProperty("category", out var cEl) ? (cEl.GetString() ?? "skirmish") : "skirmish";
                        var ts = r.TryGetProperty("timestamp", out var tsEl) ? (tsEl.GetString() ?? "") : "";
                        var myTeam = r.TryGetProperty("myTeam", out var mtEl) ? (mtEl.GetString() ?? "") : "";
                        var enemyTeam = r.TryGetProperty("enemyTeam", out var etEl) ? (etEl.GetString() ?? "") : "";
                        var map = r.TryGetProperty("map", out var mEl) ? (mEl.GetString() ?? "") : "";
                        var dur = r.TryGetProperty("durationSec", out var dEl) && dEl.TryGetInt32(out var dn) ? dn : 0;

                        var oppNames = new List<string>();
                        var oppRaces = new List<string>();
                        if (r.TryGetProperty("enemies", out var enEl) && enEl.ValueKind == JsonValueKind.Array)
                        {
                            foreach (var enemy in enEl.EnumerateArray())
                            {
                                var ename = enemy.TryGetProperty("name", out var nEl) ? (nEl.GetString() ?? "?") : "?";
                                var erace = enemy.TryGetProperty("race", out var rEl) ? (rEl.GetString() ?? "U") : "U";
                                oppNames.Add(ReviewPlayer.NameWithRace(ename, erace));
                                oppRaces.Add(erace);
                            }
                        }

                        var id = PlayerId(r, title);
                        var race = r.TryGetProperty("selfRaceShort", out var rs) ? rs.GetString() ?? "T" : "T";
                        var key = $"{id}({race})";
                        if (!parsed.TryGetValue(key, out var agg))
                            parsed[key] = agg = new ProfileAggregate(id, title, race);
                        agg.AddMatch(cat, win, oppRaces);
                        agg.RecentMatches.Add(new MatchRow
                        {
                            Timestamp = ts,
                            CategoryLabel = cat switch
                            {
                                "1v1" => "1v1",
                                "2v2" => "团体战 2v2",
                                _ => "遭遇战"
                            },
                            Lineup = $"{myTeam} vs {enemyTeam}",
                            ResultLabel = win ? "胜" : "负",
                            DurationText = $"{dur / 60:D2}:{dur % 60:D2}",
                            Map = map,
                            OpponentsText = string.Join("\n", oppNames)
                        });
                        latest = agg;
                    }
                    catch
                    {
                        // skip malformed line
                    }
                }
            }
            if (parsed.Count == 0 && File.Exists(recordsPath))
            {
                using var doc = JsonDocument.Parse(File.ReadAllText(recordsPath));
                if (doc.RootElement.TryGetProperty("profiles", out var profs) && profs.ValueKind == JsonValueKind.Array)
                {
                    foreach (var p in profs.EnumerateArray())
                    {
                        var title = p.TryGetProperty("title", out var tEl) ? (tEl.GetString() ?? "") : "";
                        if (string.IsNullOrWhiteSpace(title)) continue;
                        var rs = p.TryGetProperty("selfRaceShort", out var rsEl) ? (rsEl.GetString() ?? "T") : "T";
                        var agg = new ProfileAggregate(PlayerId(p, title), title, rs);
                        agg.LoadFromSummary(p);
                        parsed[title] = agg;
                        latest ??= agg;
                    }
                }
            }
        }
        catch (Exception ex)
        {
            error = "读取战绩失败：" + ex.Message;
        }

        _profiles = parsed.Values.ToList();
        _latest = latest;
        var ids = ReadCharacterIds(_clientDir);
        ids.UnionWith(_profiles.Select(p => p.PlayerId));
        if (_selectedId != null && !ids.Contains(_selectedId)) _selectedId = _selectedRace = null;
        var preferred = _selectedId ?? latest?.PlayerId;
        var sorted = ids.OrderBy(id => id, StringComparer.OrdinalIgnoreCase).ToList();
        SetOptions(IdSelector, sorted, preferred != null && ids.TryGetValue(preferred, out var displayId) ? displayId : null);
        RenderSelection();
        StatusLabel.Text = error ?? (ids.Count == 0
            ? "未找到本机 ID 或对局记录"
            : $"{ids.Count} 个 ID · 共 {_profiles.Sum(p => p.GameCount)} 场对局");
    }

    private void RenderEmpty(string? id)
    {
        ProfileTitleText.Text = id ?? "尚无玩家档案";
        OverallSummaryText.Text = "0胜 0负 · 胜率 --";
        OverallDetailText.Text = id == null ? "请检查客户端的 characters 目录" : "该 ID 暂无战绩，完成对战后自动记录";
        SoloSummaryText.Text = "0胜 0负 · --";
        TeamSummaryText.Text = "0胜 0负 · --";
        SkirmishSummaryText.Text = "0胜 0负 · --";
        SoloRowsList.ItemsSource = null;
        TeamRowsList.ItemsSource = null;
        SkirmishRowsList.ItemsSource = null;
        MatchesGrid.ItemsSource = null;
    }

    private void RenderProfile(ProfileAggregate agg)
    {
        ProfileTitleText.Text = agg.Title;
        var totalW = agg.SoloWins + agg.TeamWins + agg.SkirmishWins;
        var totalL = agg.SoloLosses + agg.TeamLosses + agg.SkirmishLosses;
        OverallSummaryText.Text = $"{totalW}胜 {totalL}负 · 胜率 {FormatRate(totalW, totalL)}";
        OverallDetailText.Text = $"1v1 {agg.SoloWins}-{agg.SoloLosses} · 团体战 {agg.TeamWins}-{agg.TeamLosses} · 遭遇战 {agg.SkirmishWins}-{agg.SkirmishLosses}";

        SoloSummaryText.Text = $"{agg.SoloWins}胜 {agg.SoloLosses}负 · {FormatRate(agg.SoloWins, agg.SoloLosses)}";
        TeamSummaryText.Text = $"{agg.TeamWins}胜 {agg.TeamLosses}负 · {FormatRate(agg.TeamWins, agg.TeamLosses)}";
        SkirmishSummaryText.Text = $"{agg.SkirmishWins}胜 {agg.SkirmishLosses}负 · {FormatRate(agg.SkirmishWins, agg.SkirmishLosses)}";

        var races = new[] { "T", "Z", "P" };
        SoloRowsList.ItemsSource = races.Select(r =>
        {
            var (w, l) = agg.SoloByRace.TryGetValue(r, out var wl) ? wl : (0, 0);
            return new StatRow
            {
                Label = $"{agg.SelfRaceShort}v{r}",
                RecordText = $"{w}胜 {l}负",
                MetricText = FormatRate(w, l),
                MetricBrush = (w + l == 0) ? BrushNeutral : (w >= l ? BrushWin : BrushLoss)
            };
        }).ToList();

        TeamRowsList.ItemsSource = races.Select(r =>
        {
            var (w, l) = agg.TeamByRace.TryGetValue(r, out var wl) ? wl : (0, 0);
            return new StatRow
            {
                Label = $"{agg.SelfRaceShort}v{r}",
                RecordText = $"{w}胜 {l}负",
                MetricText = FormatRate(w, l),
                MetricBrush = (w + l == 0) ? BrushNeutral : (w >= l ? BrushWin : BrushLoss)
            };
        }).ToList();

        SkirmishRowsList.ItemsSource = races.Select(r =>
        {
            var (w, l, pts) = agg.SkirmishByRace.TryGetValue(r, out var s) ? s : (0, 0, 0);
            var ptsStr = pts > 0 ? $"+{pts} 分" : $"{pts} 分";
            return new StatRow
            {
                Label = $"对 {r}",
                RecordText = $"{w}胜 {l}负",
                MetricText = ptsStr,
                MetricBrush = pts > 0 ? BrushWin : (pts < 0 ? BrushLoss : BrushNeutral)
            };
        }).ToList();

        MatchesGrid.ItemsSource = agg.RecentMatches.AsEnumerable().Reverse().ToList();
    }

    private static string FormatRate(int w, int l)
    {
        var t = w + l;
        return t == 0 ? "--" : $"{(w * 100.0 / t):F1}%";
    }

    private sealed class StatRow
    {
        public string Label { get; init; } = "";
        public string RecordText { get; init; } = "";
        public string MetricText { get; init; } = "";
        public Brush MetricBrush { get; init; } = Brushes.Gray;
    }

    private sealed class MatchRow
    {
        public string Timestamp { get; init; } = "";
        public string CategoryLabel { get; init; } = "";
        public string Lineup { get; init; } = "";
        public string ResultLabel { get; init; } = "";
        public string DurationText { get; init; } = "";
        public string Map { get; init; } = "";
        public string OpponentsText { get; init; } = "";
    }

    private sealed class ProfileAggregate
    {
        public string PlayerId { get; }
        public string Title { get; }
        public string SelfRaceShort { get; }
        public string RaceName => SelfRaceShort switch { "T" => "人族", "Z" => "虫族", "P" => "神族", _ => "未知" };
        public int SoloWins { get; private set; }
        public int SoloLosses { get; private set; }
        public int TeamWins { get; private set; }
        public int TeamLosses { get; private set; }
        public int SkirmishWins { get; private set; }
        public int SkirmishLosses { get; private set; }
        public int GameCount => SoloWins + SoloLosses + TeamWins + TeamLosses + SkirmishWins + SkirmishLosses;

        public Dictionary<string, (int w, int l)> SoloByRace { get; } = new(StringComparer.Ordinal);
        public Dictionary<string, (int w, int l)> TeamByRace { get; } = new(StringComparer.Ordinal);
        public Dictionary<string, (int w, int l, int pts)> SkirmishByRace { get; } = new(StringComparer.Ordinal);
        public List<MatchRow> RecentMatches { get; } = new();

        public ProfileAggregate(string playerId, string title, string selfRaceShort)
        {
            PlayerId = playerId;
            Title = title;
            SelfRaceShort = string.IsNullOrWhiteSpace(selfRaceShort) ? "T" : selfRaceShort;
        }

        public void AddMatch(string category, bool win, List<string> oppRaces)
        {
            if (category == "1v1")
            {
                if (win) ++SoloWins; else ++SoloLosses;
                if (oppRaces.Count > 0 && oppRaces[0] is "T" or "Z" or "P")
                {
                    SoloByRace.TryGetValue(oppRaces[0], out var cur);
                    SoloByRace[oppRaces[0]] = win ? (cur.w + 1, cur.l) : (cur.w, cur.l + 1);
                }
            }
            else if (category == "2v2")
            {
                if (win) ++TeamWins; else ++TeamLosses;
                foreach (var r in oppRaces)
                {
                    if (r is not ("T" or "Z" or "P")) continue;
                    TeamByRace.TryGetValue(r, out var cur);
                    TeamByRace[r] = win ? (cur.w + 1, cur.l) : (cur.w, cur.l + 1);
                }
            }
            else
            {
                if (win) ++SkirmishWins; else ++SkirmishLosses;
                foreach (var r in oppRaces)
                {
                    if (r is not ("T" or "Z" or "P")) continue;
                    SkirmishByRace.TryGetValue(r, out var cur);
                    SkirmishByRace[r] = win
                        ? (cur.w + 1, cur.l, cur.pts + 1)
                        : (cur.w, cur.l + 1, cur.pts - 1);
                }
            }
        }

        public void LoadFromSummary(JsonElement p)
        {
            if (p.TryGetProperty("solo1v1", out var s1))
            {
                SoloWins = s1.TryGetProperty("wins", out var w) ? w.GetInt32() : 0;
                SoloLosses = s1.TryGetProperty("losses", out var l) ? l.GetInt32() : 0;
                ReadMatchupMap(s1, SoloByRace);
            }
            if (p.TryGetProperty("team2v2", out var t2))
            {
                TeamWins = t2.TryGetProperty("wins", out var w) ? w.GetInt32() : 0;
                TeamLosses = t2.TryGetProperty("losses", out var l) ? l.GetInt32() : 0;
                ReadMatchupMap(t2, TeamByRace);
            }
            if (p.TryGetProperty("skirmish", out var sk))
            {
                SkirmishWins = sk.TryGetProperty("wins", out var w) ? w.GetInt32() : 0;
                SkirmishLosses = sk.TryGetProperty("losses", out var l) ? l.GetInt32() : 0;
                if (sk.TryGetProperty("opponentRaces", out var opp) && opp.ValueKind == JsonValueKind.Object)
                {
                    foreach (var prop in opp.EnumerateObject())
                    {
                        var ow = prop.Value.TryGetProperty("wins", out var we) ? we.GetInt32() : 0;
                        var ol = prop.Value.TryGetProperty("losses", out var le) ? le.GetInt32() : 0;
                        var op = prop.Value.TryGetProperty("points", out var pe) ? pe.GetInt32() : 0;
                        SkirmishByRace[prop.Name] = (ow, ol, op);
                    }
                }
            }
        }

        private void ReadMatchupMap(JsonElement parent, Dictionary<string, (int w, int l)> dest)
        {
            if (!parent.TryGetProperty("matchups", out var m) || m.ValueKind != JsonValueKind.Object) return;
            foreach (var prop in m.EnumerateObject())
            {
                if (prop.Name.Length < 3) continue;
                var race = prop.Name[^1].ToString();
                var w = prop.Value.TryGetProperty("wins", out var we) ? we.GetInt32() : 0;
                var l = prop.Value.TryGetProperty("losses", out var le) ? le.GetInt32() : 0;
                dest[race] = (w, l);
            }
        }
    }
}
