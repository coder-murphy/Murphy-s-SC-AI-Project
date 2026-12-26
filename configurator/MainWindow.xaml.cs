using System.IO;
using System.Net.Sockets;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

namespace ScAiConfigurator;

public partial class MainWindow : Window
{
    private readonly DispatcherTimer _timer = new() { Interval = TimeSpan.FromSeconds(3) };
    private string? _clientDir;
    private HudWindow? _hud;
    private RecordsWindow? _records;
    private ReviewWindow? _review;
    private bool _initializing = true;
    private string _apmMode = "pro";
    private int _apmCap = 550;

    public MainWindow()
    {
        InitializeComponent();
        LoadBackground();
        LoadConfig();
        _timer.Tick += (_, _) => RefreshState();
        _timer.Start();
        Loaded += (_, _) => RefreshState();
    }

    // ---------------------------------------------------------------- background

    private void LoadBackground()
    {
        try
        {
            var dir = Path.Combine(AppContext.BaseDirectory, "Assets", "Background");
            if (!Directory.Exists(dir)) return;
            var files = Directory.GetFiles(dir)
                .Where(f =>
                {
                    var e = Path.GetExtension(f).ToLowerInvariant();
                    return e is ".png" or ".jpg" or ".jpeg" or ".bmp" or ".gif";
                })
                .ToArray();
            if (files.Length == 0) return;
            var pick = files[Random.Shared.Next(files.Length)];
            var bmp = new BitmapImage();
            bmp.BeginInit();
            bmp.CacheOption = BitmapCacheOption.OnLoad;
            bmp.UriSource = new Uri(pick, UriKind.Absolute);
            bmp.EndInit();
            BackgroundImage.Source = bmp;
        }
        catch
        {
            // keep the gradient background
        }
    }

    // ---------------------------------------------------------------- config

    private static string ConfigPath => Path.Combine(AppContext.BaseDirectory, "config.json");

    private void LoadConfig()
    {
        try
        {
            if (File.Exists(ConfigPath))
            {
                using var doc = JsonDocument.Parse(File.ReadAllText(ConfigPath));
                var root = doc.RootElement;
                if (root.TryGetProperty("clientDir", out var v))
                    _clientDir = v.GetString();
                if (root.TryGetProperty("apmMode", out var mv))
                {
                    var m = (mv.GetString() ?? "").Trim().ToLowerInvariant();
                    if (m is "normal" or "pro" or "berserk")
                        _apmMode = m;
                }
                if (root.TryGetProperty("apmCap", out var cv) && cv.TryGetInt32(out var cap))
                    _apmCap = cap;
            }
        }
        catch
        {
            // ignore broken config
        }

        (_apmMode, _apmCap) = _apmMode switch
        {
            "normal" => ("normal", _apmCap > 0 ? _apmCap : 300),
            "berserk" => ("berserk", 0),
            _ => ("pro", _apmCap > 0 ? _apmCap : 550),
        };

        ClientDirBox.Text = _clientDir ?? "";
        if (_apmMode == "normal") ApmNormalRadio.IsChecked = true;
        else if (_apmMode == "berserk") ApmBerserkRadio.IsChecked = true;
        else ApmProRadio.IsChecked = true;
        _initializing = false;
    }

    private void SaveConfig()
    {
        try
        {
            var json = JsonSerializer.Serialize(new
            {
                clientDir = _clientDir ?? "",
                apmMode = _apmMode,
                apmCap = _apmCap
            }, new JsonSerializerOptions { WriteIndented = true });
            File.WriteAllText(ConfigPath, json);
        }
        catch
        {
            // non-fatal
        }
    }

    private string ApmDisplayLabel() => _apmMode switch
    {
        "normal" => $"常规模式 ({_apmCap} APM)",
        "berserk" => "狂暴模式 (Unlimit)",
        _ => $"职业模式 ({_apmCap} APM)",
    };

    private bool WriteRuntimeConfig(string clientDir, out string? error)
    {
        error = null;
        try
        {
            var bwapiData = Path.Combine(clientDir, "bwapi-data");
            if (!Directory.Exists(bwapiData))
            {
                error = "未找到 bwapi-data 目录";
                return false;
            }
            var aiDir = Path.Combine(bwapiData, "AI");
            Directory.CreateDirectory(aiDir);
            var dest = Path.Combine(aiDir, "runtime-config.json");
            var tmp = dest + ".tmp";
            var json = JsonSerializer.Serialize(new
            {
                apmMode = _apmMode,
                apmCap = _apmCap
            }, new JsonSerializerOptions { WriteIndented = true });
            File.WriteAllText(tmp, json, new UTF8Encoding(false));
            File.Move(tmp, dest, overwrite: true);
            return true;
        }
        catch (Exception ex)
        {
            error = ex.Message;
            return false;
        }
    }

    private void ApmMode_Checked(object sender, RoutedEventArgs e)
    {
        if (_initializing) return;
        if (sender == ApmNormalRadio) { _apmMode = "normal"; _apmCap = 300; }
        else if (sender == ApmBerserkRadio) { _apmMode = "berserk"; _apmCap = 0; }
        else if (sender == ApmProRadio) { _apmMode = "pro"; _apmCap = 550; }
        else return;

        SaveConfig();
        var dir = ClientDirBox.Text?.Trim() ?? "";
        if (dir.Length > 0 && Directory.Exists(Path.Combine(dir, "bwapi-data")))
        {
            if (WriteRuntimeConfig(dir, out var err))
                StatusText.Text = $"已切换手速：{ApmDisplayLabel()}（已写入 runtime-config.json，局内约 0.5 秒热生效）。";
            else
                StatusText.Text = $"手速已保存：{ApmDisplayLabel()}，但写入 runtime-config.json 失败：{err}";
        }
        else
        {
            StatusText.Text = $"手速已设为：{ApmDisplayLabel()}（选择客户端目录或部署时自动同步）。";
        }
    }

    private void BrowseClient_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new Microsoft.Win32.OpenFolderDialog
        {
            Title = "选择 StarCraft 1.16.1 + BWAPI 客户端目录"
        };
        var cur = ClientDirBox.Text?.Trim();
        if (!string.IsNullOrWhiteSpace(cur) && Directory.Exists(cur)) dlg.InitialDirectory = cur;
        if (dlg.ShowDialog() == true)
        {
            _clientDir = dlg.FolderName;
            ClientDirBox.Text = _clientDir;
            SaveConfig();
            if (Directory.Exists(Path.Combine(_clientDir, "bwapi-data")))
                WriteRuntimeConfig(_clientDir, out _);
            _hud?.UpdateClientDir(_clientDir);
            _records?.UpdateClientDir(_clientDir);
            _review?.UpdateClientDir(_clientDir);
            RefreshState();
        }
    }

    private bool TryGetClientDir(out string dir)
    {
        dir = ClientDirBox.Text?.Trim() ?? "";
        if (dir.Length > 0 && Directory.Exists(dir)) return true;
        StatusText.Text = "请先选择有效的 StarCraft 客户端目录。";
        return false;
    }

    private static string? FindRepoRoot()
    {
        var d = new DirectoryInfo(AppContext.BaseDirectory);
        for (int i = 0; i < 8 && d != null; ++i, d = d.Parent)
        {
            if (File.Exists(Path.Combine(d.FullName, "core", "ScAiModule.vcxproj")))
                return d.FullName;
        }
        return null;
    }

    // ---------------------------------------------------------------- actions

    private void Deploy_Click(object sender, RoutedEventArgs e)
    {
        if (!TryGetClientDir(out var dir)) return;
        try
        {
            var bwapiData = Path.Combine(dir, "bwapi-data");
            if (!Directory.Exists(bwapiData))
            {
                StatusText.Text = "该目录没有 bwapi-data，可能不是 BWAPI 客户端目录。";
                return;
            }
            var repo = FindRepoRoot();
            if (repo == null)
            {
                StatusText.Text = "找不到仓库根目录（请从仓库内的构建输出目录运行配置器）。";
                return;
            }
            var dll = Path.Combine(repo, "core", "Release", "Mph.StarCraft1.AIProject.dll");
            if (!File.Exists(dll))
            {
                StatusText.Text = "未找到 core\\Release\\Mph.StarCraft1.AIProject.dll，请先运行 tools\\build-core.ps1。";
                return;
            }

            var aiDir = Path.Combine(bwapiData, "AI");
            var plansDir = Path.Combine(aiDir, "plans");
            Directory.CreateDirectory(plansDir);
            Directory.CreateDirectory(Path.Combine(bwapiData, "write"));

            var destDll = Path.Combine(aiDir, "Mph.StarCraft1.AIProject.dll");
            var dllPending = false;
            try
            {
                File.Copy(dll, destDll, overwrite: true);
            }
            catch (IOException)
            {
                File.Copy(dll, destDll + ".new", overwrite: true);
                dllPending = true;
            }
            foreach (var file in new[] { "coop_terran.json", "coop_protoss.json", "coop_zerg.json" })
            {
                var plan = Path.Combine(repo, "plans", file);
                if (File.Exists(plan))
                    File.Copy(plan, Path.Combine(plansDir, file), overwrite: true);
            }

            WriteRuntimeConfig(dir, out var cfgErr);

            var ini = Path.Combine(bwapiData, "bwapi.ini");
            if (File.Exists(ini))
            {
                var text = File.ReadAllText(ini);
                if (!Regex.IsMatch(text, @"(?m)^ai\s*=\s*bwapi-data/AI/Mph\.StarCraft1\.AIProject\.dll"))
                {
                    var bak = ini + ".bak";
                    if (!File.Exists(bak)) File.Copy(ini, bak);
                    text = Regex.Replace(text, @"(?m)^ai\s*=.*$", "ai     = bwapi-data/AI/Mph.StarCraft1.AIProject.dll");
                    File.WriteAllText(ini, text);
                }
            }
            var apmNote = cfgErr == null ? $"，手速：{ApmDisplayLabel()}" : $"（runtime-config 写入失败：{cfgErr}）";
            StatusText.Text = dllPending
                ? $"方案已更新{apmNote}；DLL 被游戏占用，新文件已放到 {destDll}.new（关掉游戏后重试部署）。"
                : $"部署完成：{destDll}{apmNote}";
        }
        catch (Exception ex)
        {
            StatusText.Text = "部署失败：" + ex.Message;
        }
    }

    private static string? FindChaoslauncherExe(string clientDir, string? repoRoot)
    {
        // Prefer a dedicated Chaoslauncher directory (with its companion Plugins/ and ogg/vorbis DLLs)
        // over a bare Chaoslauncher.exe in the StarCraft root, because Chaoslauncher recursively scans
        // subdirectories for *.bwl plugins and fails with Error 126 when companion DLLs are missing.
        var candidates = new List<string>();
        if (!string.IsNullOrEmpty(repoRoot))
            candidates.Add(Path.Combine(repoRoot, "Runtime", "BWAPI", "Release_Binary", "Chaoslauncher", "Chaoslauncher.exe"));
        candidates.Add(Path.Combine(clientDir, "Chaoslauncher", "Chaoslauncher.exe"));
        candidates.Add(Path.Combine(clientDir, "Chaoslauncher.exe"));

        foreach (var path in candidates)
        {
            if (File.Exists(path)) return path;
        }
        return null;
    }

    private void Launch_Click(object sender, RoutedEventArgs e)
    {
        if (!TryGetClientDir(out var dir)) return;
        var exe = FindChaoslauncherExe(dir, FindRepoRoot());
        if (exe == null)
        {
            StatusText.Text = "未找到 Chaoslauncher.exe（已检查 Runtime\\BWAPI\\Release_Binary\\Chaoslauncher、Chaoslauncher\\ 与客户端根目录）。";
            return;
        }
        try
        {
            var workDir = Path.GetDirectoryName(exe) ?? dir;
            System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(exe)
            {
                WorkingDirectory = workDir,
                UseShellExecute = true
            });
            StatusText.Text = $"已启动 Chaoslauncher：{exe}（注入需要管理员权限，建议以管理员运行本配置器）。";
        }
        catch (Exception ex)
        {
            StatusText.Text = "启动失败：" + ex.Message;
        }
    }

    private void OpenHud_Click(object sender, RoutedEventArgs e)
    {
        if (!TryGetClientDir(out var dir)) return;
        if (_hud == null || !_hud.IsLoaded)
        {
            _hud = new HudWindow(dir);
            _hud.RecordsRequested += OpenRecords_Click;
            _hud.Closed += (_, _) => _hud = null;
            _hud.Show();
        }
        else
        {
            _hud.UpdateClientDir(dir);
            _hud.Activate();
        }
        StatusText.Text = "已打开侧边态势窗（首次打开自动贴靠星际右侧，不会跟随游戏移动；可点右上角图标手动重新贴靠）。";
    }

    private void OpenReview_Click(object sender, RoutedEventArgs e) => ShowReview(null);

    private void ShowReview(string? player, string? timestamp = null)
    {
        if (!TryGetClientDir(out var dir)) return;
        if (_review == null)
        {
            _review = new ReviewWindow { Owner = this };
            _review.Closed += (_, _) => _review = null;
            _review.Show();
        }
        _review.UpdateClientDir(dir, player, timestamp);
        if (_review.WindowState == WindowState.Minimized) _review.WindowState = WindowState.Normal;
        _review.Activate();
    }

    private void OpenRecords_Click(object sender, RoutedEventArgs e)
    {
        if (!TryGetClientDir(out var dir)) return;
        if (_records == null || !_records.IsLoaded)
        {
            _records = new RecordsWindow(dir) { Owner = this };
            _records.ReviewRequested += ShowReview;
            _records.Closed += (_, _) => _records = null;
            _records.Show();
        }
        else
        {
            _records.UpdateClientDir(dir);
            if (_records.WindowState == WindowState.Minimized) _records.WindowState = WindowState.Normal;
            _records.Activate();
        }
        StatusText.Text = "已打开战绩胜负表（按 Id(种族) 统计 1v1 / 团体战 2v2 / 遭遇战）。";
    }

    private static bool IsLocalPortOpen(int port, int timeoutMs = 150)
    {
        try
        {
            using var client = new TcpClient();
            var task = client.ConnectAsync("127.0.0.1", port);
            return task.Wait(timeoutMs) && client.Connected;
        }
        catch
        {
            return false;
        }
    }

    private void OpenEditor_Click(object sender, RoutedEventArgs e)
    {
        const int port = 5173;
        const string url = "http://localhost:5173";
        try
        {
            if (IsLocalPortOpen(port))
            {
                System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo(url)
                {
                    UseShellExecute = true
                });
                StatusText.Text = $"可视化编辑器已在运行，已在浏览器打开 {url}。";
                return;
            }

            var repo = FindRepoRoot();
            if (repo == null)
            {
                StatusText.Text = "找不到仓库根目录（请从仓库内的构建输出目录运行配置器）。";
                return;
            }
            var script = Path.Combine(repo, "tools", "start-editor.ps1");
            if (!File.Exists(script))
            {
                StatusText.Text = $"未找到编辑器启动脚本：{script}";
                return;
            }

            SaveConfig();
            System.Diagnostics.Process.Start(new System.Diagnostics.ProcessStartInfo("powershell.exe")
            {
                Arguments = $"-NoExit -ExecutionPolicy Bypass -File \"{script}\" -Port {port}",
                WorkingDirectory = repo,
                UseShellExecute = true
            });
            StatusText.Text = $"正在启动可视化积木编辑器（{url}），请稍候浏览器自动打开...";
        }
        catch (Exception ex)
        {
            StatusText.Text = "启动可视化编辑器失败：" + ex.Message;
        }
    }

    // ---------------------------------------------------------------- state panel

    private void RefreshState()
    {
        var dir = ClientDirBox.Text?.Trim();
        if (string.IsNullOrWhiteSpace(dir)) return;
        try
        {
            var writeDir = Path.Combine(dir, "bwapi-data", "write");
            var statePath = Path.Combine(writeDir, "state.json");
            if (!File.Exists(statePath))
            {
                StateText.Text = "（尚无对局数据）";
                return;
            }
            using var doc = JsonDocument.Parse(File.ReadAllText(statePath));
            var r = doc.RootElement;
            string G(string k) => r.TryGetProperty(k, out var v) ? v.ToString() : "?";

            var sb = new StringBuilder();
            sb.AppendLine($"游戏时间 : {G("seconds")}s  (frame {G("frame")})");
            sb.AppendLine($"资源     : {G("minerals")} 矿 / {G("gas")} 气");
            sb.AppendLine($"人口     : {G("supplyUsed")}/{G("supplyTotal")}");
            sb.AppendLine($"工兵     : {G("workers")} (采矿 {G("mineralWorkers")}, 采气 {G("gasWorkers")}, 空闲 {G("idleWorkers")})");
            sb.AppendLine($"军队人口 : {G("armySupply")}   威胁: {G("threatLevel")}");
            sb.AppendLine($"模式     : {G("mode")}   指令: {G("order")}");
            if (r.TryGetProperty("apmMode", out _))
            {
                var cap = r.TryGetProperty("apmCap", out var capEl) && capEl.TryGetInt32(out var cn) ? cn : 0;
                var capStr = cap > 0 ? cap.ToString() : "∞";
                sb.AppendLine($"APM      : {G("apm")} / {capStr} ({G("apmMode")})  BWAPI:{G("bwapiApm")}  限流:{G("apmDropped")}");
            }
            if (r.TryGetProperty("unfinished", out var uf) && uf.ValueKind == JsonValueKind.Array)
                sb.AppendLine($"未完工建筑: {uf.GetArrayLength()}");
            if (r.TryGetProperty("expansionSites", out var es) && es.ValueKind == JsonValueKind.Array)
                sb.AppendLine($"扩张候选 : {es.GetArrayLength()}   可见敌人: {G("visibleEnemies")}");
            var lineup = ReviewPlayer.LiveLineup(r);
            if (lineup.Length != 0) sb.AppendLine(lineup);

            var bb = Path.Combine(writeDir, "blackbox.json");
            if (File.Exists(bb))
            {
                using var bdoc = JsonDocument.Parse(File.ReadAllText(bb));
                if (bdoc.RootElement.TryGetProperty("events", out var ev) && ev.ValueKind == JsonValueKind.Array)
                {
                    var lines = ev.EnumerateArray().Select(x => x.GetString() ?? "").ToList();
                    sb.AppendLine();
                    sb.AppendLine("最近事件:");
                    foreach (var line in lines.TakeLast(8)) sb.AppendLine("  " + line);
                }
            }
            StateText.Text = sb.ToString();
        }
        catch (Exception ex)
        {
            StateText.Text = "（读取 state.json 失败：" + ex.Message + "）";
        }
    }
}
