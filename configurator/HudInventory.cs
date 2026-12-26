using System.Collections.ObjectModel;
using System.Text.Json;

namespace ScAiConfigurator;

internal sealed class HudInventory
{
    internal sealed record Icon(string Label, CommandArt? Art, string Detail, int? Badge,
                                bool Level = false, bool Disabled = false, bool Busy = false);

    public ObservableCollection<Icon> Units { get; } = [];
    public ObservableCollection<Icon> Buildings { get; } = [];
    public ObservableCollection<Icon> Levels { get; } = [];
    public ObservableCollection<Icon> Techs { get; } = [];

    public void Clear()
    {
        Units.Clear();
        Buildings.Clear();
        Levels.Clear();
        Techs.Clear();
    }

    public void Update(JsonElement state)
    {
        var race = HudQueue.RaceOf(state);
        List<Icon> units = [], buildings = [];
        if (state.TryGetProperty("units", out var counts) && counts.ValueKind == JsonValueKind.Object)
        {
            foreach (var entry in counts.EnumerateObject())
            {
                if (entry.Value.ValueKind != JsonValueKind.Number || !entry.Value.TryGetInt32(out int count) || count <= 0)
                    continue;
                var (label, frame) = HudQueue.Symbol(entry.Name);
                var art = frame >= 0 ? CommandArt.Get(race, frame) : null;
                // Classic unit-type frames 106 through 172 are the races' buildings.
                var group = frame is >= 106 and <= 172 ? buildings : units;
                group.Add(new(label, art, $"{label} × {count}\n{entry.Name}", count));
            }
        }
        HudQueue.Sync(Units, units.OrderByDescending(icon => icon.Badge).ToList());
        HudQueue.Sync(Buildings, buildings.OrderByDescending(icon => icon.Badge).ToList());

        var completed = ReadResearch(state, "techs", "upgrades");
        var inProgress = ReadResearch(state, "researching", "upgrading");
        // A pending channel request is not research. Only actual producers
        // count, including older snapshots with only queue telemetry.
        if (state.TryGetProperty("queue", out var queue) && queue.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in queue.EnumerateArray())
            {
                if (item.ValueKind != JsonValueKind.Object || HudQueue.Read(item, "channel") != "research" ||
                    HudQueue.Read(item, "status") is not ("active" or "paused")) continue;
                int target = item.TryGetProperty("level", out var level) && level.ValueKind == JsonValueKind.Number &&
                    level.TryGetInt32(out var n) ? n : 0;
                inProgress.TryAdd(HudQueue.Read(item, "name"), target);
            }
        }

        List<Icon> levels = [], techs = [];
        foreach (var item in HudQueue.ResearchByRace[race])
        {
            int done = completed.GetValueOrDefault(item.Name);
            bool busy = inProgress.TryGetValue(item.Name, out int target);
            bool disabled = done == 0;
            var status = item.Multi ? $"当前 {done} / 3 级" : disabled ? "未研究" : "已完成";
            if (busy) status = item.Multi ? $"{status} · 正在升至 {Math.Max(target, done + 1)} 级" : "研究中";
            var icon = new Icon(item.Label, CommandArt.Get(race, item.Frame, disabled),
                $"{item.Label} · {status}\n{item.Name}", item.Multi ? done : null, item.Multi, disabled, busy);
            (item.Multi ? levels : techs).Add(icon);
        }
        // Fixed slots keep both acquired and unavailable research in the same place.
        HudQueue.Sync(Levels, levels);
        HudQueue.Sync(Techs, techs);
    }

    private static Dictionary<string, int> ReadResearch(JsonElement state, params string[] keys)
    {
        var items = new Dictionary<string, int>();
        foreach (var key in keys)
        {
            if (!state.TryGetProperty(key, out var array) || array.ValueKind != JsonValueKind.Array) continue;
            foreach (var value in array.EnumerateArray())
            {
                if (value.ValueKind != JsonValueKind.String) continue;
                var parts = value.GetString()!.Split(" Lv", 2);
                items[parts[0]] = parts.Length == 2 && int.TryParse(parts[1], out int level) ? level : 1;
            }
        }
        return items;
    }
}
