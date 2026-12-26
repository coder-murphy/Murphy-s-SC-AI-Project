# Mph.StarCraft1.AIProject

这是一个基于 **BWAPI 4.4.0** 的《星际争霸：母巢之战》1.16.1 AI 项目。你可以在 Web 编辑器里用积木编排建造顺序、出兵和攻防策略，通过桌面配置器部署到游戏中。对局中也能调整策略，无需重新编译 DLL。

本项目采用 [MIT 许可证](LICENSE)。欢迎分享战术方案和对局反馈，也欢迎使用 Claude、Gemini、Codex 等工具参与开发。

---

## 预览（Web 积木编辑器）

### 1. 双树并排编排视图（决策树 + 生产树 + 发育权重）

![双树并排编排视图](docs/images/editor-overview.png)

- **左侧面板**：配置方案元信息（`meta`：文件名、种族、标题、评估周期）与 **7 维发育权重（`profile`）**，支持一键切换 5 套预设（均衡 / 经济扩张 / 科技攀爬 / 人海战术 / 合作助手）。
- **中间决策树（`decision`）**：自上而下按优先级求值，根据受袭、盟友求援、玩家聊天指令、进攻兵力阈值等条件决定当前模式（`mode`）与持久军事意图（`order`），第一条命中即止。
- **右侧生产树（`production`）**：按 **5 条独立执行通道**（训练 / 建筑 / 扩张 / 科技 / 采气）并行推进，不会因持续暴兵而饿死建筑或科技升级。
- **顶部工具栏**：方案切换、新建、`Ctrl+Z`/`Ctrl+Y` 撤销重做、四视图切换、Ajv 实时校验状态徽章、导入/导出、原子保存到仓库以及一键**热更新到游戏客户端**。

### 2. 生产树、权重表达式实时计算与分类积木选择器

![生产树与积木选择器](docs/images/editor-production.png)

- **权重映射实时预览**：任意数值参数均可一键在「固定数值 `#`」与「权重映射 `{weight, min, max}`」之间切换，旁边金色徽章（如 `兵力规模(55): 10 ~ 18 = 14`、`扩张分矿(35): 300 ~ 500 = 370`）按与 C++ 运行时完全一致的四舍五入公式实时算出当前生效值；悬停左侧某个权重滑块还会高亮树中所有引用该权重的积木。
- **契约驱动积木选择器**：点击 `+ 添加积木` 直接从 `contract/blocks.json` 动态渲染当前树上下文允许的积木，支持中英文关键词搜索与功能说明提示；所有单位/建筑/科技字段自带三族常用 BWAPI 枚举联想补全。
- **拖拽与嵌套**：支持拖拽或上下箭调整优先级、复制/折叠/删除，以及给任意生产叶子附加可选的 `when` 条件门控。

### 3. 双向 JSON 源码、Ajv 2020-12 校验与实时对局遥测

![JSON 源码与校验遥测](docs/images/editor-json.png)

- **双向源码同步**：切到 `JSON` 视图可直接查看、复制或手改 Plan JSON 并一键同步回积木树。
- **Ajv draft 2020-12 实时校验**：对照 `contract/plan.schema.json` 实时校验，报错自动标红对应积木节点并在底部抽屉列出 JSON Pointer 路径与中文原因，同时拦截非法方案的热部署。
- **原子热更与实时遥测**：左下角绑定 StarCraft 客户端目录后，点「热更新到游戏」会按契约先写 `.tmp` 再原子 `rename` 到 `bwapi-data/AI/plans/`，游戏内无需重启即可秒生效；同时定时轮询 `bwapi-data/write/state.json` 与 `plan-errors.log` 展示实时矿气、人口、农民数与当前模式。

---

## 系统架构

```mermaid
flowchart LR
    C["contract/<br/>blocks.json · plan.schema.json<br/>(单一事实源)"] --> E["editor/<br/>Vite + React + Ajv<br/>Web 积木编辑器"]
    C --> R["core/<br/>C++ BWAPI AIModule DLL<br/>5通道运行时 + PlayerState"]
    E -->|"原子写 (.tmp -> rename)"| P["plans/*.json<br/>bwapi-data/AI/plans/"]
    P -->|"mtime 热重载"| R
    R -->|"每 ~1s / 终局转储"| W["bwapi-data/write/<br/>state.json · blackbox.json · scai.log"]
    W -->|"实时遥测"| E
    W -->|"对局监控面板"| G["configurator/<br/>WPF + MaterialDesign<br/>桌面配置与启动器"]
    G -->|"部署 DLL + 方案 / 启动 Chaoslauncher"| R
```

### 核心设计亮点

1. **单一事实源契约 (`contract/`)**
   - `blocks.json` 定义全部 **35 个积木**（20 条件 / 3 决策动作 / 7 生产动作 / 5 控制流）、**7 个发育权重** 与 **5 套预设**；`plan.schema.json` 为 JSON Schema draft 2020-12 强约束；详细语义与迭代日志见 [contract/runtime-contract.md](contract/runtime-contract.md)。
   - 权重表达式统一公式：`effective = round(min + (max - min) * clamp(profile[weight], 0, 100) / 100)`。

2. **C++ 多通道运行时 (`core/`)**
   - **5 条独立执行通道**（`ChTrain` / `ChBuild` / `ChExpand` / `ChResearch` / `ChWorker`）：彻底消除「持续造兵饿死造建筑/升科技」问题，每通道独立节流与失败退避。
   - **只读状态快照 `PlayerState`**：每 `evalEveryFrames`（默认 12 帧 ≈ 0.5s）一次性采样资源、人口、单位普查、科技/升级进度、残楼列表、可见敌情、威胁等级与分矿候选点，所有条件与执行通道共享同一份快照。
   - **人族建筑学选址与防拥堵**：
     - 严格占地校验 `isFootprintFree`（地形 + 逐格地面单位占位）+ 建造预留表 `pendingBuilds_`（防多农民抢建）+ 失败格黑名单与需求冷却（防单点卡死）。
     - 三档渐进间距 + 同类对齐集群（补给站整洁 `2×2` 小块、兵营 `3` 连排、重工/星港带附属位对齐列），跨类保留 2 格大道，强制保护每块矿/气的采矿走廊，并逐 4×4 mini walk tile 避开悬崖死角。
     - Terran 半途丢失建造者的残楼自动派空闲/采矿 SCV 续建；空闲工人无距离上限自动回矿。
   - **黑匣子可观测性**：定期及终局写入 `state.json`（含 5 通道状态、残楼、预留、黑名单）与 `blackbox.json`（最近 200 条带时间戳的状态变化与命令流水）。

3. **协作与热重载**
   - 对局内修改 `bwapi-data/AI/plans/<name>.json` 自动按 `mtime` 热重载；校验失败自动保留旧方案并写 `plan-errors.log`，绝不崩游戏。
   - 支持聊天指令 `reload`、`plan <name>`，以及中英文玩家协作指令（`进攻` / `防守` / `回来` / `跟我` / `停` / `协防` 或 `attack` / `defend` / `follow` / `hold` / `assist`，60 秒自动过期）。

---

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| `core/` | C++ BWAPI `AIModule` DLL 工程（`ScAiModule.vcxproj`、`Source/`）：零依赖 JSON 解析、双树求值、5 通道执行器、三族策略工厂、建筑学选址、残楼续建、黑匣子日志。 |
| `contract/` | 单一事实源：`plan.schema.json`、`blocks.json`、`runtime-contract.md`。 |
| `plans/` | 三族合作方案，可在编辑器中切换 [人族](plans/coop_terran.json)、[神族](plans/coop_protoss.json) 和 [虫族](plans/coop_zerg.json)。 |
| `editor/` | Vite + React + TypeScript + Ajv Web 积木编辑器（含本地原子写入与遥测中间件）。 |
| `configurator/` | WPF + MaterialDesignThemes 5.4 桌面配置器（`net11.0-windows`）：选择客户端目录、部署 DLL 与方案、启动 Chaoslauncher、实时监控面板。 |
| `tools/` | PowerShell 脚本：`build-core.ps1`、`deploy-core.ps1`、`start-editor.ps1`。 |
| `docs/images/` | README 展示截图。 |
| *(仅本地，已 gitignore)* | `Runtime/BWAPI/Release_Binary/`（官方 BWAPI 4.4.0 包）、`backup/`、`Versions/`、游戏资源、构建产物、`configurator/Assets/Background/*`。 |

---

## 快速上手

### 1. 构建并部署 C++ 核心 (`core/`)

前置环境：
1. Visual Studio 2022 Build Tools（`v143` 工具集，C++ x86）。
2. 官方 **BWAPI 4.4.0 Release_Binary** 解压至 `Runtime/BWAPI/Release_Binary/`（提供 `include/` 头文件与 `BWAPILIB` 工程）。

```powershell
powershell -ExecutionPolicy Bypass -File tools\build-core.ps1
powershell -ExecutionPolicy Bypass -File tools\deploy-core.ps1 -ClientDir "C:\Path\To\Your\StarCraft"
```

客户端目录须为包含 `bwapi-data/` 与 `Chaoslauncher.exe` 的 **StarCraft 1.16.1 + BWAPI** 目录。脚本和桌面配置器默认将 DLL 复制到 `bwapi-data/AI/`，将三族合作方案复制到 `bwapi-data/AI/plans/`，并按需更新 `bwapi.ini`（备份为 `bwapi.ini.bak`）。如果只想部署神族方案和 DLL，可给脚本加上 `-Plan coop_protoss`。

开局会按 AI 自己的种族选择方案。**神族 GPT Thuban** 使用 [coop_protoss](plans/coop_protoss.json)，由方案和 DLL 一起控制建造、升级与防守。

- 第三个兵营后接锻炉，地面一攻开研后补第四个兵营。随后安排机械台（VF）、阿顿圣殿（VA）和天文台。敌方有虫族时提前插入星门（VS），其他对局等圣堂档案馆再补星门。二矿头两门炮开工后补第五个兵营。单矿积压 600 矿，或开局 8 分钟后仍无可用分矿时，可跳过二矿炮位条件。
- 四兵营后，地面战斗人口达到 8 且家中没有警报时，优先给首架侦测器留气。天文台依次研究视野和速度。侦测器优先反隐、随军，其余分赴两翼巡查。
- 双矿各有至少 8 个探机、第五个兵营已安排时，补第二座锻炉并行升地面攻防。海盗船达到 4 艘、空攻尚未完成且有 150 气时，再考虑第二座控制核心并行升空军攻防。
- 只有敌方包含虫族时才给海盗船留气并生产。海盗船每 4 帧检查空情，优先拦截爆蚊、空卫和飞龙，空闲时分队游猎宿主。发现飞龙后按近期规模补到 8–12 艘，约半数留守矿区。连续 90 秒未再见飞龙，恢复常规编制。
- 分矿枢纽选址会参考地图上的气矿和整排水晶，即使探机还没到场。AI 会沿可通行地形估算采集路程，优先兼顾三名采气探机和最远的水晶，避免在同一排水晶两侧重复开矿。
- 各分矿独立采气、供电和设防。入口两侧先建 2 门光子炮，后续炮台让兵营和关键科技先建。平时补到 5 门，有空中威胁时补到 6 门。扣除在途建造后余矿至少 1000，且已完成 12 座兵营或当地正遇袭时，可补到 10 门。多气泉地图上，富矿缺气且探机充足时每处可加第二座气矿，总计最多 6 座。
- 第五座兵营建成后，至少四分之三的兵营持续开工 4 秒，按余矿 1500、3000、4500、6000 分别扩到 12、16、18、20 座。接近满人口且余矿至少 3000 时可提前扩产，准备接战后补兵。双矿余气至少 800、余矿至少 600 时补第二座机械台，按空军需求建设 2 至 3 座星门。
- 水晶至少 400 且超过瓦斯三倍，有 4 个龙骑后，优先把狂热者和龙骑的数量比补到 3∶2。近期有飞龙时按 1∶1 保留对空火力。
- 双矿后安排运输机带金甲随主力作战，对虫族增至两组。各组独立装载、避开防空、投放和回收。富矿时再补一艘运输机救援被困探机。
- 对虫族研究圣堂能量升级，闪电兵目标 6 名，余气至少 500 时增至 8 名。闪电兵在地面主力后方约 4 至 6 格跟进，有掩护时可为施法前探。优先电密集敌群，敌我混战时控制误伤。
- 能量低于 50 或生命加护盾不超过 30 的圣堂武士可就近合白球，无需等待三矿。配对后暂停接收集体指令和自动闪电，挡路且未交战的地面部队会向侧面让开。合体中断或 6 秒未能靠拢时解除配对，短时间内避开同一组合。可在 `scai.log` 中搜索 `merge:` 查看配对结果和让路次数。
- 三矿成型，或开局 15 分钟后已有双矿，地面战斗人口至少 36 时开始安排仲裁庭和 4 架仲裁者。开局 20 分钟后，拥有三矿且地面战斗人口达到 60 时增至 5 架。先研究冰冻再研究召回，可向前线调援或紧急回防。
- 双矿、8 座兵营、36 战斗人口且防空压力较小时，开局 12 分钟后若地面绕行严重、余矿和余气各有 1200，可配合仲裁者转航母。普通地图在 15 分钟后、余气达到 1800 时也可转型。航母最多 6 艘，自动补拦截机并升级机库。遇密集防空至少暂停追加 45 秒。
- 最早 4 分钟、双矿各有 10 名探机且战斗人口达到 28 时发起主攻，7 分钟后放宽双矿条件。出击后可持续至 20 战斗人口。主矿和二矿平时留守 8 至 16 人口，二矿有 5 门通电炮台且后方安全时降至 4 至 8 人口。队友遇袭时优先派预备队支援，主力继续进攻。本家告急时优先回防，敌情消失后继续戒备 10 秒。
- 在 `scai.log` 搜索 `Thuban:` 可查看扩产目标与航母转型。战斗人口达到过 100、随后跌至 40 或以下时，`Thuban: rebuild` 会在恢复到 100 后记录从最低点起算的补兵秒数。
- 河流或悬崖挡路时，地面部队按各自的位置绕行。过桥期间暂停全队高地集结，后续增援自行跟进。可在 `blackbox.json` 中搜索 `ground detour` 查看绕行路点和目标的地图格坐标。

运行时输出文件（位于 `bwapi-data/write/`）：
- `scai.log` — 带时间戳的状态/模式/指令/异常日志
- `state.json` — 只读状态快照（资源、人口、工人、单位普查、科技升级、残楼、预留、黑名单、5 通道状态、分矿候选、敌情）
- `blackbox.json` — 最近 200 条状态与命令流水黑匣子
- `last-match-report.json` — 当前或最近一局的战报，局内约每 30 游戏秒更新一次
- `reports/match_*.json` — 对局结束时归档的完整战报，可复制到其他电脑打开
- `match-history.jsonl` — 每局的胜负、阵容、时长与得分
- `plan-errors.log` — 方案解析错误与未知积木/类型告警

### 2. 启动 Web 积木编辑器 (`editor/`)

前置环境：Node.js LTS（18+ / 20+ / 22+ / 26+）。

```powershell
powershell -ExecutionPolicy Bypass -File tools\start-editor.ps1
```

或在 `editor/` 目录手动运行：

```powershell
cd editor
npm install
npm run dev
```

浏览器访问 `http://localhost:5173/` 即可编排方案并一键热更新到游戏客户端。

### 3. 构建 WPF 桌面配置器 (`configurator/`)

要显示原版按钮、指令图标和分段进度条，首次构建前运行 `./tools/import-hud-icons.ps1`。脚本默认从项目上一级游戏目录读取 MPQ，使用客户端自带的 32 位 `Libs/SFmpq.dll`。其他安装位置可用 `-ClientDir` 和 `-Library` 指定。生成的 `configurator/Assets/Hud/commands.png` 仅嵌入本地构建，不提交到 Git。跳过导入时，队列使用通道图标。

```powershell
dotnet build configurator\ScAiConfigurator.csproj -c Release
configurator\bin\Release\net11.0-windows\ScAiConfigurator.exe
```

- 采用 WPF + MaterialDesignThemes 5.4（`net11.0-windows`，暗色主题）。
- 背景插图槽：将你本地的 StarCraft 1 图片（`*.png / *.jpg / *.bmp / *.gif`）放入 `configurator/Assets/Background/` 即可随机展示（受版权保护，不入库；为空时自动使用深色渐变背景）。

#### 态势窗

- 部队和建筑沿用执行队列的原版图标与种族边框，右下角蓝色数字显示快照中的数量。悬停图标可查看中文简称、数量和完整单位名。
- 攻防与科技按种族排列。未研究为灰色，已生效为金色，蓝框表示正在研究。攻防角标显示已生效的等级，升级完成后才会增加。悬停可查看当前等级和升级目标。
- 新版图集同时包含 MPQ 中的金色和灰色调色盘。旧版 640 × 675 图集仍可用，配置器会自动转为灰度显示未研究项目。重新运行 `./tools/import-hud-icons.ps1` 并编译即可使用原版灰色调色盘。

#### 战略复盘

在配置器右上角打开 **战略复盘** 查看最近一局，或在 **战绩胜负表** 双击某条对局明细。也可以用 **打开战报** 读取别处的 JSON。复盘窗口只读战报，不改动方案和战绩。

- **关键战役** 按发生时间和区域绘制。圆点越大，参战各方损失总值越高。绿色代表团队交换占优，红色代表吃亏。点选战役可定位交战点，查看出击、留守、到场兵力和战前最近一次经济采样。
- **参战势力** 可在个人战损比和损失价值间切换。价值按水晶加 1.5 倍瓦斯折算。个人战损比用 BWAPI 计分的击毁价值除以阵亡价值。团队交换比用战报记录的敌方损失除以我方与盟友损失之和。两种统计来源不同，视野和游戏计数会影响结果。
- **势力简报和路径热力图** 随选中的玩家切换。每 72 帧（约 3 游戏秒）采样一次可见作战单位，位置发生变化才在落点所在的 4 × 4 格区域累计一次。热图展示整局的移动分布，失去视野期间不补画路径。
- 旧版详细战报可显示阵营战损和我方每分钟的部队中心，地图范围按已有坐标估计。只有历史胜负记录的对局显示阵容和结果，不推算个人战损或路线。

#### BWAI 电脑名称

开局前 60 个游戏秒内，AI 模块根据电脑实际发出的脚本报幕识别名称和版本。比如 `Fenris Brood` 报出 `Rocky II Zerg v2.7a` 后，本机报幕、态势窗、战绩表和复盘会显示 `Rocky II v2.7a(Zerg)`。没有版本号时只显示名称和种族，未识别的电脑沿用原名。在复盘中悬停玩家行可查看原电脑名和完整报幕。配置器能从旧战报保存的报幕中提取版本，原文件保持不变。

模块接收 [BWAPI 玩家消息](https://bwapi.github.io/class_b_w_a_p_i_1_1_a_i_module.html)，也会检查经典版 StarCraft 1.16.1 的[本机屏幕文字](https://www.scrmaps.com/tutorials/reference/offsets)。只改写与电脑名和脚本报幕都匹配的本机提示行，保留玩家颜色和版本信息。原生玩家槽位、外交菜单、结算界面和其他客户端的名字保持原样。同名脚本按玩家 ID 分别统计。

---

## 路线图（Roadmap）

- [x] **Phase 1 — C++ 积木运行时与契约 v1**：35 个积木、5 通道并行执行、`PlayerState` 快照、人族建筑学集群选址、残楼续建、黑匣子与热重载。
- [x] **Phase 2 — Web 可视化积木编辑器 (`editor/`)**：嵌套积木树、7 维权重滑块与实时算值、Ajv draft 2020-12 校验、本地原子保存与游戏热更、实时遥测。
- [ ] **Phase 3 — 配置器深度联动与监控升级 (`configurator/`)**：多方案选择/部署、可视化展示 5 通道/残楼/单位普查/黑盒日志流、一键拉起或内嵌积木编辑器。
- [ ] **Phase 4 — 战术与三族内容扩展**：坡口堵口打法（Wall-In + 兵营起飞开门）、多兵种/机械化/神族/虫族方案库与部队技能微操（如自动打针）。
