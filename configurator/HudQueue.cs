using System.Collections.ObjectModel;
using System.Text.Json;
using System.Windows.Media;
using MaterialDesignThemes.Wpf;

namespace ScAiConfigurator;

// The HUD shares the same short names between census chips and queue tiles.
internal static class HudQueue
{
    private static readonly Dictionary<string, (string Label, PackIconKind Icon)> Symbols = new()
    {
        ["Terran_SCV"] = ("SCV", PackIconKind.Robot),
        ["Terran_Marine"] = ("枪兵", PackIconKind.Pistol),
        ["Terran_Firebat"] = ("火蝠", PackIconKind.Fire),
        ["Terran_Medic"] = ("护士", PackIconKind.MedicalBag),
        ["Terran_Ghost"] = ("幽灵", PackIconKind.Ghost),
        ["Terran_Vulture"] = ("秃鹫", PackIconKind.Motorbike),
        ["Terran_Siege_Tank_Tank_Mode"] = ("坦克", PackIconKind.Tank),
        ["Terran_Siege_Tank_Siege_Mode"] = ("架坦", PackIconKind.Tank),
        ["Terran_Goliath"] = ("机器人", PackIconKind.RobotAngry),
        ["Terran_Wraith"] = ("隐飞", PackIconKind.Airplane),
        ["Terran_Dropship"] = ("运输", PackIconKind.Helicopter),
        ["Terran_Science_Vessel"] = ("科学球", PackIconKind.Atom),
        ["Terran_Valkyrie"] = ("女武神", PackIconKind.Rocket),
        ["Terran_Battlecruiser"] = ("大舰", PackIconKind.SpaceStation),
        ["Terran_Command_Center"] = ("基地", PackIconKind.HomeCity),
        ["Terran_Comsat_Station"] = ("雷达", PackIconKind.Radar),
        ["Terran_Supply_Depot"] = ("补给", PackIconKind.Warehouse),
        ["Terran_Refinery"] = ("气矿", PackIconKind.GasCylinder),
        ["Terran_Barracks"] = ("兵营", PackIconKind.Castle),
        ["Terran_Academy"] = ("学院", PackIconKind.School),
        ["Terran_Engineering_Bay"] = ("工程湾", PackIconKind.HammerWrench),
        ["Terran_Factory"] = ("重工", PackIconKind.Factory),
        ["Terran_Machine_Shop"] = ("车间", PackIconKind.Cog),
        ["Terran_Armory"] = ("军械库", PackIconKind.Anvil),
        ["Terran_Starport"] = ("星港", PackIconKind.RocketLaunch),
        ["Terran_Control_Tower"] = ("控制塔", PackIconKind.RadioTower),
        ["Terran_Science_Facility"] = ("科设", PackIconKind.Flask),
        ["Terran_Bunker"] = ("地堡", PackIconKind.ShieldHome),
        ["Terran_Missile_Turret"] = ("防空", PackIconKind.CrosshairsGps),
        ["Protoss_Probe"] = ("探机", PackIconKind.StarFourPoints),
        ["Protoss_Zealot"] = ("叉子", PackIconKind.SwordCross),
        ["Protoss_Dragoon"] = ("龙骑", PackIconKind.Spider),
        ["Protoss_High_Templar"] = ("电兵", PackIconKind.LightningBolt),
        ["Protoss_Dark_Templar"] = ("隐刀", PackIconKind.Sword),
        ["Protoss_Archon"] = ("白球", PackIconKind.FlashCircle),
        ["Protoss_Dark_Archon"] = ("黑球", PackIconKind.CrystalBall),
        ["Protoss_Carrier"] = ("航母", PackIconKind.SpaceStation),
        ["Protoss_Reaver"] = ("金甲", PackIconKind.RobotMower),
        ["Protoss_Observer"] = ("侦测器", PackIconKind.Eye),
        ["Protoss_Corsair"] = ("海盗船", PackIconKind.Airplane),
        ["Protoss_Shuttle"] = ("运输机", PackIconKind.Ufo),
        ["Protoss_Nexus"] = ("主矿", PackIconKind.Pyramid),
        ["Protoss_Pylon"] = ("水晶", PackIconKind.DiamondStone),
        ["Protoss_Gateway"] = ("BG", PackIconKind.Gate),
        ["Protoss_Stargate"] = ("VS", PackIconKind.StarCircle),
        ["Protoss_Robotics_Facility"] = ("机械台", PackIconKind.RobotIndustrial),
        ["Protoss_Cybernetics_Core"] = ("龙骑塔", PackIconKind.Chip),
        ["Protoss_Assimilator"] = ("气矿", PackIconKind.GasCylinder),
        ["Protoss_Forge"] = ("锻炉", PackIconKind.Anvil),
        ["Protoss_Citadel_of_Adun"] = ("提速塔", PackIconKind.Castle),
        ["Protoss_Templar_Archives"] = ("圣堂库", PackIconKind.BookOpenVariant),
        ["Protoss_Photon_Cannon"] = ("光子炮", PackIconKind.CrosshairsGps),
        ["Protoss_Observatory"] = ("天文台", PackIconKind.Telescope),
        ["Zerg_Drone"] = ("工蜂", PackIconKind.Bee),
        ["Zerg_Zergling"] = ("小狗", PackIconKind.Paw),
        ["Zerg_Hydralisk"] = ("刺蛇", PackIconKind.Snake),
        ["Zerg_Lurker"] = ("地刺", PackIconKind.Shuriken),
        ["Zerg_Mutalisk"] = ("飞龙", PackIconKind.Bat),
        ["Zerg_Overlord"] = ("领主", PackIconKind.Jellyfish),
        ["Zerg_Hatchery"] = ("一本", PackIconKind.Egg),
        ["Zerg_Lair"] = ("二本", PackIconKind.HexagonMultiple),
        ["Zerg_Hive"] = ("三本", PackIconKind.BeehiveOutline),
        ["Zerg_Spawning_Pool"] = ("狗池", PackIconKind.Water),
        ["Zerg_Hydralisk_Den"] = ("刺蛇塔", PackIconKind.Snake),
        ["Zerg_Extractor"] = ("气矿", PackIconKind.GasCylinder),
        ["Zerg_Evolution_Chamber"] = ("进化腔", PackIconKind.Dna),
        ["Zerg_Creep_Colony"] = ("菌落", PackIconKind.Bacteria),
        ["Zerg_Sunken_Colony"] = ("地堡", PackIconKind.ShieldHome),
        ["Protoss_Ground_Armor"] = ("地甲", PackIconKind.Shield),
        ["Protoss_Ground_Weapons"] = ("地攻", PackIconKind.Sword),
        ["Protoss_Plasma_Shields"] = ("护盾", PackIconKind.ShieldStar),
        ["Leg_Enhancements"] = ("提速", PackIconKind.RunFast),
        ["Psionic_Storm"] = ("闪电", PackIconKind.WeatherLightning),
        ["Singularity_Charge"] = ("射程", PackIconKind.CrosshairsGps),
        ["Terran_Infantry_Armor"] = ("步兵甲", PackIconKind.ShieldPerson),
        ["Terran_Infantry_Weapons"] = ("步兵攻", PackIconKind.Pistol),
        ["Terran_Vehicle_Plating"] = ("机械甲", PackIconKind.ShieldCar),
        ["Terran_Vehicle_Weapons"] = ("机械攻", PackIconKind.Tank),
        ["Terran_Ship_Plating"] = ("空甲", PackIconKind.ShieldPlane),
        ["Terran_Ship_Weapons"] = ("空攻", PackIconKind.Rocket),
        ["Apollo_Reactor"] = ("隐飞能", PackIconKind.Flash),
        ["Titan_Reactor"] = ("球能量", PackIconKind.Flash),
        ["Charon_Boosters"] = ("空射程", PackIconKind.CrosshairsGps),
        ["Cloaking_Field"] = ("隐形", PackIconKind.EyeOff),
        ["EMP_Shockwave"] = ("EMP", PackIconKind.FlashCircle),
        ["Ion_Thrusters"] = ("车速", PackIconKind.Speedometer),
        ["Irradiate"] = ("辐射", PackIconKind.Radiation),
        ["Spider_Mines"] = ("布雷", PackIconKind.Bomb),
        ["Stim_Packs"] = ("兴奋剂", PackIconKind.Needle),
        ["Tank_Siege_Mode"] = ("架坦", PackIconKind.Tank),
        ["U_238_Shells"] = ("射程", PackIconKind.Bullet),
        ["Zerg_Carapace"] = ("甲壳", PackIconKind.ShieldBug),
        ["Zerg_Missile_Attacks"] = ("远攻", PackIconKind.ArrowProjectileMultiple),
        ["Grooved_Spines"] = ("射程", PackIconKind.Crosshairs),
        ["Lurker_Aspect"] = ("地刺", PackIconKind.Shuriken),
        ["Metabolic_Boost"] = ("狗速", PackIconKind.RunFast),
        ["Muscular_Augments"] = ("蛇速", PackIconKind.Speedometer),
        ["trainWorker"] = ("工人", PackIconKind.AccountHardHat),
        ["ensureSupply"] = ("补给", PackIconKind.Warehouse),
        ["ensureGas"] = ("气矿", PackIconKind.GasCylinder),
        ["ensureGas:assign"] = ("采气", PackIconKind.GasCylinder),
        ["expand"] = ("分矿", PackIconKind.MapMarkerPlus),
    };

    internal static string ShortName(string name) =>
        Symbols.TryGetValue(name, out var symbol) ? symbol.Label :
        name.Replace("Terran_", "").Replace("Protoss_", "").Replace("Zerg_", "").Replace('_', ' ');

    internal sealed record Tile(string Label, PackIconKind Icon, Brush Tint, string Caption,
                                double Fraction, bool Active, string Detail)
    {
        public double Opacity => Active ? 1 : 0.62;
    }

    internal sealed record Lane(string Key, string Title, PackIconKind Icon, Brush Tint)
    {
        public ObservableCollection<Tile> Items { get; } = new();
    }

    internal static Lane[] CreateLanes() =>
    [
        new("train", "训练", PackIconKind.SwordCross, ColorBrush(0x34, 0xD3, 0x99)),
        new("build", "建造", PackIconKind.Hammer, ColorBrush(0x38, 0xBD, 0xF8)),
        new("expand", "扩张", PackIconKind.MapMarkerPlus, ColorBrush(0xFB, 0xBF, 0x24)),
        new("research", "科研", PackIconKind.Flask, ColorBrush(0xB9, 0x9A, 0xFF)),
        new("worker", "工人", PackIconKind.Pickaxe, ColorBrush(0xFB, 0x92, 0x3C))
    ];

    private static Brush ColorBrush(byte r, byte g, byte b)
    {
        var brush = new SolidColorBrush(Color.FromRgb(r, g, b));
        brush.Freeze();
        return brush;
    }

    private static string Read(JsonElement item, string key) =>
        item.TryGetProperty(key, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";

    private static Tile MakeTile(Lane lane, string name, string status, double? progress, string suffix = "")
    {
        var label = ShortName(name) + suffix;
        var icon = Symbols.TryGetValue(name, out var symbol) ? symbol.Icon : lane.Icon;
        var fraction = Math.Clamp(progress ?? 0, 0, 1);
        var caption = status switch
        {
            "paused" => "暂停",
            "travel" => "在途",
            "queued" => "排队",
            "waiting" => "待执行",
            _ => progress.HasValue ? $"{Math.Floor(fraction * 100)}%" : "进行中"
        };
        var detail = $"{label} · {caption}\n{name}";
        return new Tile(label, icon, lane.Tint, caption, fraction, status == "active", detail);
    }

    // Real tasks outlive the command that started them. A pending demand is a
    // separate tile, never a percentage inferred from the executor's retry delay.
    internal static string Update(Lane[] lanes, JsonElement state)
    {
        var next = lanes.ToDictionary(l => l.Key, _ => new List<Tile>());
        int active = 0, other = 0;
        if (state.TryGetProperty("queue", out var queue) && queue.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in queue.EnumerateArray())
            {
                if (item.ValueKind != JsonValueKind.Object) continue;
                var key = Read(item, "channel");
                var name = Read(item, "name");
                var lane = Array.Find(lanes, l => l.Key == key);
                if (lane == null || name.Length == 0) continue;
                var status = Read(item, "status");
                double? progress = item.TryGetProperty("progress", out var p) && p.ValueKind == JsonValueKind.Number
                    && p.TryGetDouble(out var value) ? value : null;
                var suffix = item.TryGetProperty("level", out var level) && level.ValueKind == JsonValueKind.Number
                    ? level.ToString() : "";
                next[key].Add(MakeTile(lane, name, status, progress, suffix));
                if (status == "active") active++; else other++;
            }
        }

        // Also works with snapshots produced before per-producer telemetry.
        if (state.TryGetProperty("channels", out var channels) && channels.ValueKind == JsonValueKind.Object)
        {
            foreach (var channel in channels.EnumerateObject())
            {
                if (channel.Value.ValueKind != JsonValueKind.Object) continue;
                var label = Read(channel.Value, "label");
                var key = label == "trainWorker" ? "worker" : channel.Name;
                var lane = Array.Find(lanes, l => l.Key == key);
                if (lane == null || label.Length == 0) continue;
                var name = label.StartsWith("ensureGas") ? label : label[(label.IndexOf(':') + 1)..];
                var parts = name.Split(" Lv", 2);
                var tile = MakeTile(lane, parts[0], "waiting", null, parts.Length == 2 ? parts[1] : "");
                var retry = channel.Value.TryGetProperty("retryInFrames", out var frames) && frames.ValueKind == JsonValueKind.Number
                    && frames.TryGetInt32(out var n) && n > 0 ? $" · {n} 帧后重试" : "";
                next[key].Add(tile with { Detail = $"{tile.Label} · 待执行{retry}\n{label}" });
                other++;
            }
        }

        foreach (var lane in lanes)
        {
            // Keep simultaneous production ahead of queued orders from other buildings.
            var items = next[lane.Key].OrderByDescending(t => t.Active).ToList();
            while (lane.Items.Count > items.Count) lane.Items.RemoveAt(lane.Items.Count - 1);
            for (var i = 0; i < items.Count; i++)
            {
                if (i == lane.Items.Count) lane.Items.Add(items[i]);
                else if (lane.Items[i] != items[i]) lane.Items[i] = items[i];
            }
        }
        return active + other == 0 ? "5 通道 · 空闲" : $"共 {active + other} 项   ·   进行中 {active}";
    }
}
