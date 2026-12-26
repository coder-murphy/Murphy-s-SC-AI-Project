using System.Collections.ObjectModel;
using System.Text.Json;
using System.Windows.Media;
using MaterialDesignThemes.Wpf;

namespace ScAiConfigurator;

// The queue, unit census and research panel share one command catalog.
internal static class HudQueue
{
    // Zero-based cmdicons.grp frames. Unit IDs map directly, while abilities
    // and upgrades use the icon entries from techdata.dat and upgrades.dat.
    private static readonly Dictionary<string, (string Label, int Frame)> Symbols = new()
    {
        ["Terran_SCV"] = ("SCV", 7),
        ["Terran_Marine"] = ("枪兵", 0),
        ["Terran_Firebat"] = ("火蝠", 32),
        ["Terran_Medic"] = ("护士", 34),
        ["Terran_Ghost"] = ("幽灵", 1),
        ["Terran_Vulture"] = ("秃鹫", 2),
        ["Terran_Vulture_Spider_Mine"] = ("蜘蛛雷", 13),
        ["Terran_Civilian"] = ("平民", 15),
        ["Terran_Siege_Tank_Tank_Mode"] = ("坦克", 5),
        ["Terran_Siege_Tank_Siege_Mode"] = ("架坦", 30),
        ["Terran_Goliath"] = ("机器人", 3),
        ["Terran_Wraith"] = ("隐飞", 8),
        ["Terran_Dropship"] = ("运输", 11),
        ["Terran_Science_Vessel"] = ("科学球", 9),
        ["Terran_Valkyrie"] = ("女武神", 58),
        ["Terran_Battlecruiser"] = ("大舰", 12),
        ["Terran_Nuclear_Missile"] = ("核弹", 14),
        ["Terran_Command_Center"] = ("基地", 106),
        ["Terran_Comsat_Station"] = ("雷达", 107),
        ["Terran_Nuclear_Silo"] = ("核弹井", 108),
        ["Terran_Supply_Depot"] = ("补给", 109),
        ["Terran_Refinery"] = ("气矿", 110),
        ["Terran_Barracks"] = ("兵营", 111),
        ["Terran_Academy"] = ("学院", 112),
        ["Terran_Engineering_Bay"] = ("工程湾", 122),
        ["Terran_Factory"] = ("重工", 113),
        ["Terran_Machine_Shop"] = ("车间", 120),
        ["Terran_Armory"] = ("军械库", 123),
        ["Terran_Starport"] = ("星港", 114),
        ["Terran_Control_Tower"] = ("控制塔", 115),
        ["Terran_Science_Facility"] = ("科设", 116),
        ["Terran_Covert_Ops"] = ("谍报站", 117),
        ["Terran_Physics_Lab"] = ("物理室", 118),
        ["Terran_Bunker"] = ("地堡", 125),
        ["Terran_Missile_Turret"] = ("防空", 124),
        ["Protoss_Probe"] = ("探机", 64),
        ["Protoss_Zealot"] = ("叉子", 65),
        ["Protoss_Dragoon"] = ("龙骑", 66),
        ["Protoss_High_Templar"] = ("电兵", 67),
        ["Protoss_Dark_Templar"] = ("隐刀", 61),
        ["Protoss_Archon"] = ("白球", 68),
        ["Protoss_Dark_Archon"] = ("黑球", 63),
        ["Protoss_Carrier"] = ("航母", 72),
        ["Protoss_Reaver"] = ("金甲", 83),
        ["Protoss_Observer"] = ("侦测器", 84),
        ["Protoss_Corsair"] = ("海盗船", 60),
        ["Protoss_Shuttle"] = ("运输机", 69),
        ["Protoss_Scout"] = ("侦察机", 70),
        ["Protoss_Arbiter"] = ("仲裁者", 71),
        ["Protoss_Interceptor"] = ("拦截机", 73),
        ["Protoss_Scarab"] = ("甲虫弹", 85),
        ["Protoss_Nexus"] = ("主矿", 154),
        ["Protoss_Pylon"] = ("水晶", 156),
        ["Protoss_Gateway"] = ("BG", 160),
        ["Protoss_Stargate"] = ("VS", 167),
        ["Protoss_Robotics_Facility"] = ("机械台", 155),
        ["Protoss_Cybernetics_Core"] = ("龙骑塔", 164),
        ["Protoss_Assimilator"] = ("气矿", 157),
        ["Protoss_Forge"] = ("锻炉", 166),
        ["Protoss_Citadel_of_Adun"] = ("提速塔", 163),
        ["Protoss_Templar_Archives"] = ("圣堂库", 165),
        ["Protoss_Photon_Cannon"] = ("光子炮", 162),
        ["Protoss_Observatory"] = ("天文台", 159),
        ["Protoss_Fleet_Beacon"] = ("舰队塔", 169),
        ["Protoss_Arbiter_Tribunal"] = ("仲裁庭", 170),
        ["Protoss_Robotics_Support_Bay"] = ("机械库", 171),
        ["Protoss_Shield_Battery"] = ("护盾站", 172),
        ["Zerg_Larva"] = ("幼虫", 35),
        ["Zerg_Egg"] = ("虫卵", 36),
        ["Zerg_Lurker_Egg"] = ("地刺卵", 36), // Frame 97 is blank in the classic atlas.
        ["Zerg_Cocoon"] = ("虫茧", 59),
        ["Zerg_Broodling"] = ("寄生虫", 40),
        ["Zerg_Drone"] = ("工蜂", 41),
        ["Zerg_Zergling"] = ("小狗", 37),
        ["Zerg_Hydralisk"] = ("刺蛇", 38),
        ["Zerg_Lurker"] = ("地刺", 103),
        ["Zerg_Mutalisk"] = ("飞龙", 43),
        ["Zerg_Ultralisk"] = ("大牛", 39),
        ["Zerg_Guardian"] = ("守护者", 44),
        ["Zerg_Queen"] = ("皇后", 45),
        ["Zerg_Defiler"] = ("蝎子", 46),
        ["Zerg_Scourge"] = ("自爆蝠", 47),
        ["Zerg_Infested_Terran"] = ("感染兵", 50),
        ["Zerg_Devourer"] = ("吞噬者", 62),
        ["Zerg_Overlord"] = ("领主", 42),
        ["Zerg_Infested_Command_Center"] = ("感染基地", 130),
        ["Zerg_Hatchery"] = ("一本", 131),
        ["Zerg_Lair"] = ("二本", 132),
        ["Zerg_Hive"] = ("三本", 133),
        ["Zerg_Nydus_Canal"] = ("虫道", 134),
        ["Zerg_Defiler_Mound"] = ("蝎子塔", 136),
        ["Zerg_Greater_Spire"] = ("大飞塔", 137),
        ["Zerg_Queens_Nest"] = ("皇后巢", 138),
        ["Zerg_Ultralisk_Cavern"] = ("牛塔", 140),
        ["Zerg_Spire"] = ("飞龙塔", 141),
        ["Zerg_Spawning_Pool"] = ("狗池", 142),
        ["Zerg_Hydralisk_Den"] = ("刺蛇塔", 135),
        ["Zerg_Extractor"] = ("气矿", 149),
        ["Zerg_Evolution_Chamber"] = ("进化腔", 139),
        ["Zerg_Creep_Colony"] = ("菌落", 143),
        ["Zerg_Spore_Colony"] = ("孢子塔", 144),
        ["Zerg_Sunken_Colony"] = ("地堡", 146),
        ["trainWorker"] = ("工人", 7),
        ["ensureSupply"] = ("补给", 109),
        ["ensureGas"] = ("气矿", 110),
        ["ensureGas:assign"] = ("采气", 231),
        ["expand"] = ("分矿", 106),
    };

    internal sealed record Research(string Name, string Label, int Frame, bool Multi = false);

    // Researchable items only. The queue and the HUD use the same frame IDs.
    internal static readonly Dictionary<CommandArt.Race, Research[]> ResearchByRace = new()
    {
        [CommandArt.Race.Terran] =
        [
            new("Terran_Infantry_Armor", "步兵甲", 292, Multi: true),
            new("Terran_Infantry_Weapons", "步兵攻", 288, Multi: true),
            new("Terran_Vehicle_Plating", "机械甲", 293, Multi: true),
            new("Terran_Vehicle_Weapons", "机械攻", 289, Multi: true),
            new("Terran_Ship_Plating", "空甲", 291, Multi: true),
            new("Terran_Ship_Weapons", "空攻", 290, Multi: true),
            new("Stim_Packs", "兴奋剂", 237),
            new("U_238_Shells", "射程", 238),
            new("Restoration", "恢复", 366),
            new("Optical_Flare", "致盲", 373),
            new("Caduceus_Reactor", "护士能", 384),

            new("Spider_Mines", "布雷", 243),
            new("Ion_Thrusters", "车速", 287),
            new("Tank_Siege_Mode", "架坦", 245),
            new("Charon_Boosters", "空射程", 380),

            new("Cloaking_Field", "隐形", 252),
            new("Apollo_Reactor", "隐飞能", 284),

            new("EMP_Shockwave", "EMP", 241),
            new("Irradiate", "辐射", 242),
            new("Titan_Reactor", "球能量", 248),

            new("Yamato_Gun", "大和炮", 251),
            new("Colossus_Reactor", "大舰能", 285),

            new("Lockdown", "锁定", 240),
            new("Personnel_Cloaking", "隐身", 252),
            new("Ocular_Implants", "幽灵眼", 249),
            new("Moebius_Reactor", "幽灵能", 256),
        ],
        [CommandArt.Race.Protoss] =
        [
            new("Protoss_Ground_Armor", "地甲", 303, Multi: true),
            new("Protoss_Ground_Weapons", "地攻", 305, Multi: true),
            new("Protoss_Air_Armor", "空甲", 304, Multi: true),
            new("Protoss_Air_Weapons", "空攻", 306, Multi: true),
            new("Protoss_Plasma_Shields", "护盾", 310, Multi: true),
            new("Singularity_Charge", "射程", 281),
            new("Leg_Enhancements", "提速", 307),

            new("Psionic_Storm", "闪电", 275),
            new("Hallucination", "幻象", 277),
            new("Khaydarin_Amulet", "电兵能", 318),
            new("Mind_Control", "心控", 371),
            new("Maelstrom", "漩涡", 381),
            new("Argus_Talisman", "黑球能", 385),

            new("Scarab_Damage", "甲虫攻", 314),
            new("Reaver_Capacity", "甲虫仓", 315),
            new("Gravitic_Drive", "运输速", 316),

            new("Sensor_Array", "OB视野", 317),
            new("Gravitic_Boosters", "OB速度", 276),

            new("Apial_Sensors", "侦察眼", 319),
            new("Gravitic_Thrusters", "侦察速", 320),
            new("Carrier_Capacity", "机库", 321),
            new("Disruption_Web", "干扰网", 369),
            new("Argus_Jewel", "海盗能", 383),

            new("Stasis_Field", "冰冻", 278),
            new("Recall", "召回", 280),
            new("Khaydarin_Core", "仲裁能", 322),
        ],
        [CommandArt.Race.Zerg] =
        [
            new("Zerg_Carapace", "甲壳", 297, Multi: true),
            new("Zerg_Flyer_Carapace", "空甲", 298, Multi: true),
            new("Zerg_Melee_Attacks", "近攻", 299, Multi: true),
            new("Zerg_Flyer_Attacks", "空攻", 301, Multi: true),
            new("Zerg_Missile_Attacks", "远攻", 300, Multi: true),
            new("Burrowing", "钻地", 259),
            new("Ventral_Sacs", "空投", 261),
            new("Antennae", "领主眼", 262),
            new("Pneumatized_Carapace", "领主速", 296),

            new("Metabolic_Boost", "狗速", 263),
            new("Adrenal_Glands", "狗攻速", 264),

            new("Muscular_Augments", "蛇速", 266),
            new("Grooved_Spines", "射程", 268),
            new("Lurker_Aspect", "地刺", 376),

            new("Spawn_Broodlings", "产卵", 40),
            new("Ensnare", "诱捕", 267),
            new("Gamete_Meiosis", "皇后能", 294),

            new("Consume", "吞食", 302),
            new("Plague", "瘟疫", 265),
            new("Metasynaptic_Node", "蝎子能", 295),

            new("Chitinous_Plating", "牛甲", 379),
            new("Anabolic_Synthesis", "牛速", 378),
        ],
    };

    static HudQueue()
    {
        foreach (var tech in ResearchByRace.Values.SelectMany(items => items))
            Symbols.Add(tech.Name, (tech.Label, tech.Frame));
    }

    internal static (string Label, int Frame) Symbol(string name) =>
        Symbols.TryGetValue(name, out var symbol) ? symbol :
        (name.Replace("Terran_", "").Replace("Protoss_", "").Replace("Zerg_", "").Replace('_', ' '), -1);

    internal sealed record Tile(string Label, CommandArt? Art, PackIconKind Fallback, Brush Tint, string Caption,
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

    internal static string Read(JsonElement item, string key) =>
        item.TryGetProperty(key, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? "" : "";

    internal static CommandArt.Race RaceOf(JsonElement state)
    {
        if (state.TryGetProperty("units", out var units) && units.ValueKind == JsonValueKind.Object)
        {
            if (units.TryGetProperty("Protoss_Nexus", out _) || units.TryGetProperty("Protoss_Probe", out _))
                return CommandArt.Race.Protoss;
            if (units.TryGetProperty("Zerg_Drone", out _) || units.TryGetProperty("Zerg_Hatchery", out _) ||
                units.TryGetProperty("Zerg_Lair", out _) || units.TryGetProperty("Zerg_Hive", out _))
                return CommandArt.Race.Zerg;
            if (units.TryGetProperty("Terran_Command_Center", out _) || units.TryGetProperty("Terran_SCV", out _))
                return CommandArt.Race.Terran;
            foreach (var unit in units.EnumerateObject())
            {
                if (unit.Name.StartsWith("Protoss_")) return CommandArt.Race.Protoss;
                if (unit.Name.StartsWith("Zerg_")) return CommandArt.Race.Zerg;
            }
        }
        return CommandArt.Race.Terran;
    }

    private static Tile MakeTile(CommandArt.Race race, Lane lane, string name, string status, double? progress, string suffix = "")
    {
        var label = Symbol(name).Label + suffix;
        // Pending executor commands may have no BWAPI unit name yet.
        var iconName = name switch
        {
            "trainWorker" => race switch { CommandArt.Race.Protoss => "Protoss_Probe", CommandArt.Race.Zerg => "Zerg_Drone", _ => "Terran_SCV" },
            "ensureSupply" => race switch { CommandArt.Race.Protoss => "Protoss_Pylon", CommandArt.Race.Zerg => "Zerg_Overlord", _ => "Terran_Supply_Depot" },
            "ensureGas" => race switch { CommandArt.Race.Protoss => "Protoss_Assimilator", CommandArt.Race.Zerg => "Zerg_Extractor", _ => "Terran_Refinery" },
            "expand" => race switch { CommandArt.Race.Protoss => "Protoss_Nexus", CommandArt.Race.Zerg => "Zerg_Hatchery", _ => "Terran_Command_Center" },
            _ => name
        };
        var art = Symbols.TryGetValue(iconName, out var symbol) ? CommandArt.Get(race, symbol.Frame) : null;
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
        return new Tile(label, art, lane.Icon, lane.Tint, caption, fraction, status == "active", detail);
    }

    // Real tasks outlive the command that started them. A pending demand is a
    // separate tile, never a percentage inferred from the executor's retry delay.
    internal static string Update(Lane[] lanes, JsonElement state)
    {
        var race = RaceOf(state);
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
                next[key].Add(MakeTile(race, lane, name, status, progress, suffix));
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
                var tile = MakeTile(race, lane, parts[0], "waiting", null, parts.Length == 2 ? parts[1] : "");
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
            Sync(lane.Items, items);
        }
        return active + other == 0 ? "5 通道 · 空闲" : $"共 {active + other} 项   ·   进行中 {active}";
    }

    internal static void Sync<T>(ObservableCollection<T> current, IReadOnlyList<T> next)
    {
        while (current.Count > next.Count) current.RemoveAt(current.Count - 1);
        for (var i = 0; i < next.Count; i++)
        {
            if (i == current.Count) current.Add(next[i]);
            else if (!EqualityComparer<T>.Default.Equals(current[i], next[i])) current[i] = next[i];
        }
    }
}
