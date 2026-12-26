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
    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(5) };
    private string _clientDir;
    private bool _suppressSelection;
    private Dictionary<string, ProfileAggregate> _profiles = new(StringComparer.Ordinal);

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

    private void IdSelector_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_suppressSelection) return;
        if (IdSelector.SelectedItem is string title && _profiles.TryGetValue(title, out var agg))
            RenderProfile(agg);
    }

    private void RefreshRecords()
    {
        try
        {
            var writeDir = Path.Combine(_clientDir, "bwapi-data", "write");
            var historyPath = Path.Combine(writeDir, "match-history.jsonl");
            var recordsPath = Path.Combine(writeDir, "match-records.json");

            var parsed = new Dictionary<string, ProfileAggregate>(StringComparer.Ordinal);
            string? latestTitle = null;
            int totalRows = 0;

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

                        if (!parsed.TryGetValue(title, out var agg))
                        {
                            var selfRaceShort = r.TryGetProperty("selfRaceShort", out var rsEl)
                                ? (rsEl.GetString() ?? "T")
                                : "T";
                            agg = new ProfileAggregate(title, string.IsNullOrWhiteSpace(selfRaceShort) ? "T" : selfRaceShort);
                            parsed[title] = agg;
                        }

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
                                oppNames.Add($"{ename}({erace})");
                                oppRaces.Add(erace);
                            }
                        }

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
                            OpponentsText = string.Join(", ", oppNames)
                        });
                        latestTitle = title;
                        ++totalRows;
                    }
                    catch
                    {
                        // skip malformed line
                    }
                }
            }
            else if (File.Exists(recordsPath))
            {
                using var doc = JsonDocument.Parse(File.ReadAllText(recordsPath));
                if (doc.RootElement.TryGetProperty("profiles", out var profs) && profs.ValueKind == JsonValueKind.Array)
                {
                    foreach (var p in profs.EnumerateArray())
                    {
                        var title = p.TryGetProperty("title", out var tEl) ? (tEl.GetString() ?? "") : "";
                        if (string.IsNullOrWhiteSpace(title)) continue;
                        var rs = p.TryGetProperty("selfRaceShort", out var rsEl) ? (rsEl.GetString() ?? "T") : "T";
                        var agg = new ProfileAggregate(title, string.IsNullOrWhiteSpace(rs) ? "T" : rs);
                        agg.LoadFromSummary(p);
                        parsed[title] = agg;
                        latestTitle ??= title;
                    }
                }
            }

            _profiles = parsed;
            var prevSelected = IdSelector.SelectedItem as string;
            var titles = _profiles.Keys.OrderBy(k => k, StringComparer.Ordinal).ToList();

            _suppressSelection = true;
            IdSelector.ItemsSource = titles;
            if (prevSelected != null && _profiles.ContainsKey(prevSelected))
                IdSelector.SelectedItem = prevSelected;
            else if (latestTitle != null && _profiles.ContainsKey(latestTitle))
                IdSelector.SelectedItem = latestTitle;
            else if (titles.Count > 0)
                IdSelector.SelectedIndex = 0;
            _suppressSelection = false;

            if (IdSelector.SelectedItem is string sel && _profiles.TryGetValue(sel, out var selectedAgg))
            {
                RenderProfile(selectedAgg);
                StatusLabel.Text = $"已加载 {titles.Count} 个 ID 档案 · 共 {totalRows} 场记录 · {DateTime.Now:HH:mm:ss}";
            }
            else
            {
                RenderEmpty();
                StatusLabel.Text = "尚无对局记录（完成一局后将自动写入 match-history.jsonl）";
            }
        }
        catch (Exception ex)
        {
            StatusLabel.Text = "读取战绩失败：" + ex.Message;
        }
    }

    private void RenderEmpty()
    {
        ProfileTitleText.Text = "尚无对局记录";
        OverallSummaryText.Text = "0胜 0负 · 胜率 --";
        OverallDetailText.Text = "完成一局对战后将自动记录到 match-history.jsonl";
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
        public string Title { get; }
        public string SelfRaceShort { get; }
        public int SoloWins { get; private set; }
        public int SoloLosses { get; private set; }
        public int TeamWins { get; private set; }
        public int TeamLosses { get; private set; }
        public int SkirmishWins { get; private set; }
        public int SkirmishLosses { get; private set; }

        public Dictionary<string, (int w, int l)> SoloByRace { get; } = new(StringComparer.Ordinal);
        public Dictionary<string, (int w, int l)> TeamByRace { get; } = new(StringComparer.Ordinal);
        public Dictionary<string, (int w, int l, int pts)> SkirmishByRace { get; } = new(StringComparer.Ordinal);
        public List<MatchRow> RecentMatches { get; } = new();

        public ProfileAggregate(string title, string selfRaceShort)
        {
            Title = title;
            SelfRaceShort = selfRaceShort;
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
