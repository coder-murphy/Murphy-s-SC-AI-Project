using System.IO;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace ScAiConfigurator;

internal sealed class ReportMeta
{
    public string Timestamp { get; set; } = "";
    public string PlayerId { get; set; } = "";
    public string SelfRace { get; set; } = "";
    public string Map { get; set; } = "";
    public bool Final { get; set; }
    public bool? Winner { get; set; }
    public int DurationSec { get; set; }
    public int MapWidth { get; set; }
    public int MapHeight { get; set; }
    public int[]? SelfBase { get; set; }
    public int[]? AllyBase { get; set; }
    public int[]? EnemyBase { get; set; }
    public ReviewPlayer[] Allies { get; set; } = [];
    public ReviewPlayer[] Enemies { get; set; } = [];
    public int? Score { get; set; }
    public string Result => Winner == null ? "进行中" : Winner.Value ? "胜利" : "落败";
    public string MapTitle => string.IsNullOrWhiteSpace(Map) ? "未知地图" : new(Map.Where(c => !char.IsControl(c)).ToArray());
}

internal sealed class ReviewPlayer
{
    public int Id { get; set; }
    public string Name { get; set; } = "";
    public string OriginalName { get; set; } = "";
    public string AiIntro { get; set; } = "";
    public string AiVersion { get; set; } = "";
    public string Race { get; set; } = "";
    public string Side { get; set; } = "";
    public double? PeakArmy { get; set; }
    public int? WorkersLost { get; set; }
    public int? BasesLost { get; set; }
    public int? Kills { get; set; }
    public int? Deaths { get; set; }
    public double? KilledValue { get; set; }
    public double? DeadValue { get; set; }
    public int? LostM { get; set; }
    public int? LostG { get; set; }
    public int[][] Visits { get; set; } = [];
    public double? Loss => LostM + 1.5 * LostG;
    public string Label => NameWithRace(Name, Race, AiVersion, AiIntro);
    public string Details => AiIntro.Length == 0 ? Label : $"{Label}  ·  {OriginalName}\n{AiIntro}";
    public static string NameWithRace(string name, string race, string version = "", string intro = "")
    {
        // Older reports kept the full script greeting but no separate version.
        if (version.Length == 0 && intro.Length != 0)
        {
            int by = intro.IndexOf(" by ", StringComparison.OrdinalIgnoreCase);
            var match = Regex.Match(by < 0 ? intro : intro[..by], @"\s[vV]?([0-9][0-9a-zA-Z._-]*)");
            if (match.Success) version = "v" + match.Groups[1].Value;
        }
        if (version.Length > 0 && !name.EndsWith(" " + version, StringComparison.OrdinalIgnoreCase))
            name += " " + version;
        string faction = race switch
        {
            "P" or "Protoss" => "Protoss", "Z" or "Zerg" => "Zerg", "T" or "Terran" => "Terran", _ => "Unknown"
        };
        return name.EndsWith($"({faction})", StringComparison.OrdinalIgnoreCase) ? name : $"{name}({faction})";
    }

    public static string PlayerLabel(JsonElement player)
    {
        string Field(string key) => player.TryGetProperty(key, out var value) && value.ValueKind == JsonValueKind.String
            ? value.GetString() ?? "" : "";
        string name = Field("name");
        return name.Length == 0 ? Field("displayName") :
            NameWithRace(name, Field("race"), Field("aiVersion"), Field("aiIntro"));
    }

    public static string LiveLineup(JsonElement state)
    {
        var lines = new List<string>();
        void Team(string field, string label)
        {
            if (!state.TryGetProperty(field, out var team) || team.ValueKind != JsonValueKind.Array) return;
            var titles = team.EnumerateArray().Where(p => p.ValueKind == JsonValueKind.Object)
                .Select(PlayerLabel).Where(n => !string.IsNullOrWhiteSpace(n));
            var names = string.Join("  ·  ", titles);
            if (names.Length > 0) lines.Add($"{label}  {names}");
        }
        Team("allies", "盟友");
        Team("enemies", "敌方");
        return string.Join("\n", lines);
    }
    public string Role => Side switch { "self" => "我方", "ally" => "盟友", _ => "敌方" };
    public string Faction => Race switch
    {
        "P" or "Protoss" => "神族", "Z" or "Zerg" => "虫族", "T" or "Terran" => "人族", _ => "未知种族"
    };
}

// The totals fields use a 'Lost' infix. Battle-local values do not.
internal sealed class ReviewTotals
{
    public int SelfLostM { get; set; }
    public int SelfLostG { get; set; }
    public int AllyLostM { get; set; }
    public int AllyLostG { get; set; }
    public int EnemyLostM { get; set; }
    public int EnemyLostG { get; set; }
    public int SelfWorkersLost { get; set; }
    public int SelfBasesLost { get; set; }
    public double Self => SelfLostM + 1.5 * SelfLostG;
    public double Ally => AllyLostM + 1.5 * AllyLostG;
    public double Enemy => EnemyLostM + 1.5 * EnemyLostG;
}

internal sealed class BattleLosses
{
    public int SelfM { get; set; }
    public int SelfG { get; set; }
    public int AllyM { get; set; }
    public int AllyG { get; set; }
    public int EnemyM { get; set; }
    public int EnemyG { get; set; }
    public Dictionary<string, int> SelfUnits { get; set; } = [];
    public Dictionary<string, int> EnemyUnits { get; set; } = [];
    public double Self => SelfM + 1.5 * SelfG;
    public double Ally => AllyM + 1.5 * AllyG;
    public double Enemy => EnemyM + 1.5 * EnemyG;
}

internal sealed class BattleDeployment
{
    public double StrikeSupply { get; set; }
    public double ReserveSupply { get; set; }
    public double InitLocalSelfSup { get; set; }
    public double InitLocalAllySup { get; set; }
    public double InitLocalEnemySup { get; set; }
    public double PeakLocalSelfSup { get; set; }
    public double PeakLocalAllySup { get; set; }
    public double PeakLocalEnemySup { get; set; }
}

internal sealed class ReviewBattle
{
    public int Id { get; set; }
    public int StartSec { get; set; }
    public int EndSec { get; set; }
    public string Zone { get; set; } = "";
    public string Mode { get; set; } = "";
    public int[]? Tile { get; set; }
    public bool Major { get; set; } = true;
    public BattleLosses Losses { get; set; } = new();
    public BattleDeployment Deployment { get; set; } = new();
    public double Size => Losses.Self + Losses.Ally + Losses.Enemy;
    public double Net => Losses.Enemy - (Losses.Self + Losses.Ally);
    public int Lane => Zone switch { "self_base" => 0, "ally_base" => 1, "enemy_base" => 3, _ => 2 };
    public static readonly string[] Zones = ["我方基地", "盟友基地", "野外", "敌方基地"];
    public string Clock => $"{ReviewReport.Time(StartSec)} – {ReviewReport.Time(EndSec)}";
    public string Ratio => ReviewReport.Exchange(Losses.Enemy, Losses.Self + Losses.Ally);
}

internal sealed class MinutePoint
{
    public int Sec { get; set; }
    public int[]? ArmyCenter { get; set; }
    public int Minerals { get; set; }
    public int Gas { get; set; }
    public int Workers { get; set; }
    public double ArmySupply { get; set; }
}

internal sealed class ReviewReport
{
    public ReportMeta Meta { get; set; } = new();
    public ReviewTotals? Totals { get; set; }
    public ReviewPlayer[] Players { get; set; } = [];
    public ReviewBattle[] Battles { get; set; } = [];
    public MinutePoint[] Timeline { get; set; } = [];
    public string Terrain { get; set; } = "";
    public bool Legacy => Players.Length == 0;
    public bool HasDimensions => Meta.MapWidth is > 0 and <= 256 && Meta.MapHeight is > 0 and <= 256;
    public static string Time(int sec) => $"{sec / 60:00}:{sec % 60:00}";
    public static string Exchange(double numerator, double denominator) =>
        denominator > 0 ? $"{numerator / denominator:0.00}×" : numerator > 0 ? "无损" : "—";

    public ReviewPlayer[] Roster()
    {
        if (!Legacy) return Players.OrderBy(p => p.Side == "self" ? 0 : p.Side == "ally" ? 1 : 2).ToArray();

        // With an older report only the reporter and single-member sides have identifiable losses.
        List<ReviewPlayer> roster = [new() { Name = Meta.PlayerId, Race = Meta.SelfRace, Side = "self",
            LostM = Totals?.SelfLostM, LostG = Totals?.SelfLostG, WorkersLost = Totals?.SelfWorkersLost,
            BasesLost = Totals?.SelfBasesLost }];
        foreach (var ally in Meta.Allies.OfType<ReviewPlayer>())
            roster.Add(new() { Id = ally.Id, Name = ally.Name, Race = ally.Race, Side = "ally",
                OriginalName = ally.OriginalName, AiIntro = ally.AiIntro, AiVersion = ally.AiVersion,
                LostM = Meta.Allies.Length == 1 ? Totals?.AllyLostM : null, LostG = Meta.Allies.Length == 1 ? Totals?.AllyLostG : null });
        foreach (var enemy in Meta.Enemies.OfType<ReviewPlayer>())
            roster.Add(new() { Id = enemy.Id, Name = enemy.Name, Race = enemy.Race, Side = "enemy",
                OriginalName = enemy.OriginalName, AiIntro = enemy.AiIntro, AiVersion = enemy.AiVersion,
                LostM = Meta.Enemies.Length == 1 ? Totals?.EnemyLostM : null, LostG = Meta.Enemies.Length == 1 ? Totals?.EnemyLostG : null });
        return roster.ToArray();
    }
}

internal sealed record ReviewEntry(ReportMeta Meta, string? File, string? HistoryTimestamp = null)
{
    public string Label => $"{Meta.Timestamp}   ·   {ReviewPlayer.NameWithRace(Meta.PlayerId, Meta.SelfRace)}   ·   {Meta.MapTitle}   ·   {Meta.Result}" +
                           (File == null ? "  (仅战绩)" : "");
    public string Key => KeyAt(Meta.Timestamp);
    public string KeyAt(string timestamp) => $"{timestamp}|{Meta.PlayerId}|{Meta.Map}|{Meta.DurationSec}";
}

internal static class ReviewFiles
{
    private sealed class Header { public ReportMeta? Meta { get; set; } }
    private static readonly JsonSerializerOptions Options = new(JsonSerializerDefaults.Web) { RespectNullableAnnotations = true };

    private static T Read<T>(string file) where T : class
    {
        using var stream = new FileStream(file, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
        return JsonSerializer.Deserialize<T>(stream, Options) ?? throw new InvalidDataException("战报为空");
    }

    public static bool ReadError(Exception e) => e is IOException or UnauthorizedAccessException or JsonException or InvalidDataException;

    public static ReviewEntry HeaderFor(string path)
    {
        var meta = Read<Header>(path).Meta;
        if (meta == null || string.IsNullOrWhiteSpace(meta.PlayerId)) throw new InvalidDataException("请选择对局战报 JSON");
        return new(meta, path);
    }

    public static ReviewReport Load(ReviewEntry entry)
    {
        if (entry.File == null) return new() { Meta = entry.Meta };
        var report = Read<ReviewReport>(entry.File);
        if (report.Totals == null || string.IsNullOrWhiteSpace(report.Meta.PlayerId))
            throw new InvalidDataException("战报缺少对局信息或战损统计");
        report.Battles = report.Battles.Where(b => b is { Major: true }).OrderBy(b => b.StartSec).ToArray();
        report.Players = report.Players.OfType<ReviewPlayer>().ToArray();
        report.Timeline = report.Timeline.OfType<MinutePoint>().OrderBy(t => t.Sec).ToArray();
        return report;
    }

    public static (List<ReviewEntry> Entries, int Skipped) Scan(string write)
    {
        var entries = new Dictionary<string, ReviewEntry>();
        int skipped = 0;
        void Index(string file)
        {
            try
            {
                var entry = HeaderFor(file);
                entries.TryAdd(entry.Key, entry);
            }
            catch (Exception e) when (ReadError(e)) { skipped++; }
        }
        string archive = Path.Combine(write, "reports"), latest = Path.Combine(write, "last-match-report.json");
        if (Directory.Exists(archive))
            foreach (var file in Directory.EnumerateFiles(archive, "match_*.json")) Index(file);
        if (File.Exists(latest)) Index(latest);
        var history = Path.Combine(write, "match-history.jsonl");
        if (File.Exists(history))
            foreach (var line in File.ReadLines(history))
            {
                if (string.IsNullOrWhiteSpace(line)) continue;
                try
                {
                    var meta = JsonSerializer.Deserialize<ReportMeta>(line, Options);
                    if (meta == null || string.IsNullOrWhiteSpace(meta.PlayerId)) continue;
                    var entry = new ReviewEntry(meta, null);
                    // History is written just before the final snapshot. The clock can
                    // cross a second boundary between the two writes.
                    if (entries.ContainsKey(entry.Key)) continue;
                    if (DateTime.TryParseExact(meta.Timestamp, "yyyy-MM-dd HH:mm:ss",
                            System.Globalization.CultureInfo.InvariantCulture, System.Globalization.DateTimeStyles.None, out var time)
                        && time < DateTime.MaxValue.AddSeconds(-1)
                        && entries.TryGetValue(entry.KeyAt(time.AddSeconds(1).ToString("yyyy-MM-dd HH:mm:ss",
                            System.Globalization.CultureInfo.InvariantCulture)), out var final)
                        && final.Meta.Final && final.Meta.Winner == meta.Winner)
                        entries[final.Key] = final with { HistoryTimestamp = meta.Timestamp };
                    else entries.Add(entry.Key, entry);
                }
                catch (JsonException) { skipped++; }
            }
        return (entries.Values.OrderByDescending(e => e.Meta.Timestamp, StringComparer.Ordinal).ToList(), skipped);
    }
}
