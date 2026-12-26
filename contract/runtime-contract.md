# SC AI Runtime 契约 v1

第一阶段约定（2026-12-20）。Runtime 尚未实现；本契约是 **C++ 积木运行时** 与 **Web 积木编辑器** 的共同接口。

| 文件 | 作用 |
|---|---|
| `contract/plan.schema.json` | 一套方案的 JSON Schema（draft 2020-12） |
| `contract/blocks.json` | 积木目录：权重/预设/模式/首批 35 个积木，GUI 据此渲染 |
| `plans/coop_terran.json`、`plans/coop_protoss.json`、`plans/coop_zerg.json` | 人族、神族、虫族合作助手 |
| `contract/runtime-contract.md` | 本文件：语义 + 评估循环伪代码 |

方案放在客户端根目录 `bwapi-data/AI/plans/<name>.json`。开局按己方种族策略的 `raceName()` 加载 `coop_<race>.json`。对局中输入 `plan <name>` 可切换方案，输入 `reload` 可重读当前文件。

---

## 1. 概念模型

| 概念 | 说明 |
|---|---|
| **Profile 发育权重** | 7 个 0–100 的维度：`economy / expansion / tech / army / aggression / defense / support`。不直接下命令，只通过 `expr` 影响阈值/目标/门槛。 |
| **Mode 模式** | 字符串：`develop / defend / assist / attack / retreat`。由决策树 `setMode` 写入，生产树用 `modeIs` 门控。 |
| **Order 军事意图** | 持久意图 `{kind, target, minArmySupply}`，由决策树 `order` 写入，Executor 每个 tick 按它指挥部队；`kind=none` 清除。 |
| **Demand 生产需求** | 生产树叶子返回的行动请求（如"训练一个陆战队员"），Executor 负责落地。 |
| **Blackboard 黑板** | 单次 `tickPlan` 采样出来的只读状态 + 运行时可写字段（mode、order、vars、playerOrder）。条件积木只能读黑板。 |
| **Tick 节奏** | `onFrame` 每帧执行 Executor；每 `evalEveryFrames` 帧（默认 12，约 0.5s）执行一次 `tickPlan`（先决策树，再生产树）。 |

### 数值表达式 `expr`

- 数字字面量：原样使用。
- 权重表达式：`{"weight":"aggression","min":20,"max":50}`
  ```
  effective = round( min + (max - min) * clamp(profile[weight], 0, 100) / 100 )
  ```
  四舍五入，`.5` 进位。例：aggression=25、min=20、max=50 → 20 + 30×0.25 = 27.5 → **28**。

---

## 2. 黑板（初始 key 约定）

| key | 类型 | 含义 |
|---|---|---|
| `frame` / `seconds` | int / double | 游戏帧号 / 开局经过秒数（`getFrameCount()/24`） |
| `minerals` / `gas` | int | 当前晶体矿 / 高能瓦斯 |
| `supply_used` / `supply_max` / `supply_left` | int | 已用人口 / 人口上限 / 余量 |
| `workers` | int | 己方农民数量（含生产队列） |
| `army_supply` | double | 己方战斗单位人口总和（非农民、非建筑） |
| `own_count[unit]` | int | 己方某单位数量（含生产/建造中，可带 `includePending=false`） |
| `tech[tech]` | bool | 科技/升级是否完成 |
| `threat_level` | int 0–3 | 0 无；1 可视敌情；2 己方或盟友部队受损；3 基地受袭 |
| `last_damaged_self` / `last_damaged_ally` | double | 己方 / 盟友基地类建筑最近一次受伤的时间戳（秒） |
| `enemy_army_supply_visible` | double | 当前可见敌方战斗单位人口和 |
| `ally_exists` | bool | 是否存在盟友（2 人合作时 true） |
| `ally_base` / `self_base` / `enemy_base` | TilePosition | 起始点（`Player::getStartLocation()`；`enemy_base` 取最近敌方起始点或已侦察到的敌方基地） |
| `player_pos` | Position | 盟友（玩家）当前部队中心，用于 `target:"player"` |
| `mode` | string | 当前模式，默认 `develop` |
| `order` | object | 当前军事意图，默认 `{"kind":"none"}` |
| `vars` | map | 方案自定义变量（`setVar` / `varAtLeast` / `varEquals`） |
| `playerOrder` | string | 聊天解析出的玩家指令：`none/attack/defend/follow/hold`，默认 `none`，60 秒过期 |

采样时同步计算 `threat_level`、受损时间戳，**不要**在条件积木里每帧重复遍历单位。

---

## 3. 评估循环伪代码

```text
// 全局状态
plan        : 当前已通过 schema 校验的方案
prevPlan    : 上一次成功加载的方案（reload 失败时保留）
bb          : Blackboard
exec        : Executor { demand, order, nextActionFrame, nextOrderFrame }
evalEvery   : plan.meta.evalEveryFrames ?? 12
actionGap   : 2 帧（同一 Demand 两次落地尝试的最小间隔）
orderGap    : 12 帧（同一 Order 两次下令的最小间隔）

onStart():
  loadPlan("bwapi-data/AI/plans/coop_" + raceStrategy.raceName() + ".json")
  bb.reset()                                          // mode="develop", order=none, vars={}
  exec.reset()

onFrame():                                            // 每帧
  exec.tick()                                         // ① 每帧：落地当前 demand / order
  if frame % evalEvery == 0:                          // ② 每 evalEvery 帧一次
    tickPlan()

onReceiveText(text):
  if text == "reload": reloadPlan(force = true)       // 重读同一文件
  if text startsWith "plan ": switchPlan(rest)        // 换方案（校验通过才切换）
  // 可选（phase 1.5）：关键词 -> bb.playerOrder（攻击/防守/跟随/停），记录时间戳，60s 过期

tickPlan():
  if planFileMtimeChanged(): reloadPlan()             // 热重载：失败保留 prevPlan 并写错误日志
  bb.sample()                                         // 见 §2，读一次游戏状态
  bb.playerOrder = expireIfTimeout(bb.playerOrder, 60)
  blackboard.orderIssued = false                       // 标记本轮决策是否写了新 order
  runDecision(plan.decision)                            // ③ 先决策树
  exec.setDemand(evalProd(plan.production))             // ④ 再生产树

// ---------- 决策树：返回 HIT / MISS ----------
runDecision(node) -> HIT | MISS:
  switch node.type:
    "priority":
      for c in node.children:
        if runDecision(c) == HIT: return HIT
      return MISS
    "if":
      if evalCond(node.cond):
        for c in node.then: runDecision(c)
        return HIT
      else:
        for c in node.else: runDecision(c)
        return HIT           // 有 else 也算该分支命中；无 else 返回 HIT 亦可（分支已被条件判断）
      return MISS
    "seq":
      for c in node.children: runDecision(c)
      return HIT
    "every":
      if globalFrame % node.frames == 0:
        for c in node.children: runDecision(c); return HIT
      return MISS
    "cooldown":
      if now - nodeLastRun[path] >= node.seconds:
        nodeLastRun[path] = now
        for c in node.children: runDecision(c); return HIT
      return MISS
    "setMode":  bb.mode = node.mode;  return HIT
    "setVar":   bb.vars[node.name] = node.value; return HIT
    "order":    bb.order = { kind: node.kind,
                             target: resolveTarget(node.target),
                             minArmySupply: evalExpr(node.minArmySupply, default=0),
                             issuedAt: now };
                if node.kind == "none": bb.order = { kind: "none" }
                return HIT
    default:    logUnknownBlock(node.type); return MISS

// ---------- 条件求值（全部只读黑板）----------
evalCond(node) -> bool:
  always                       -> true
  all                          -> every(evalCond, node.conds)
  any                          -> some(evalCond, node.conds)
  not                          -> !evalCond(node.cond)
  mineralsAtLeast             -> bb.minerals >= evalExpr(node.value)
  gasAtLeast                  -> bb.gas >= evalExpr(node.value)
  supplyLeftAtMost            -> bb.supply_left <= node.value
  supplyUsedAtLeast           -> bb.supply_used >= evalExpr(node.value)
  workersAtLeast              -> bb.workers >= evalExpr(node.value)
  armySupplyAtLeast           -> bb.army_supply >= evalExpr(node.value)
  ownCountAtLeast             -> bb.own_count[node.unit, includePending=(node.includePending ?? true)] >= evalExpr(node.value)
  hasTech                     -> completed(node.tech) || ((node.includePending ?? false) && inProgress(node.tech))
  modeIs                      -> bb.mode == node.mode
  varAtLeast                  -> (bb.vars[node.name] ?? 0) >= node.value
  varEquals                   -> (bb.vars[node.name] ?? null) == node.value
  baseUnderAttack             -> now - bb.lastDamaged[who] <= (node.withinSeconds ?? 5)
  threatAtLeast               -> bb.threat_level >= node.level
  enemyArmySupplyAtLeast      -> bb.enemy_army_supply_visible >= node.value
  gameSecondsAtLeast          -> bb.seconds >= node.value
  playerOrderIs               -> bb.playerOrder == node.value
  default                     -> logUnknownBlock; false

// ---------- 生产树：返回 DONE | WAIT | DEMAND ----------
evalProdList(list) -> DONE | WAIT | DEMAND:
  for c in list:
    r = evalProd(c)
    if r is DEMAND: return r
  return WAIT

evalProd(node) -> DONE | WAIT | DEMAND:
  switch node.type:
    "priority":
      for c in node.children:
        r = evalProd(c)
        if r is DEMAND: return r
      return WAIT
    "if":
      if evalCond(node.cond): return evalProdList(node.then)
      else:                   return evalProdList(node.else)     // else 省略 -> WAIT
    "every":
      if globalFrame % node.frames == 0: return evalProdList(node.children)
      return WAIT
    "cooldown":
      if now - nodeLastRun[path] >= node.seconds:
        nodeLastRun[path] = now
        return evalProdList(node.children)
      return WAIT

    // ---- 生产叶子：都是 "ensure X" 语义 ----
    default:
      if node.when != null and !evalCond(node.when): return WAIT
      req = resolveRequirement(node)          // 见下，产出 { satisfied, inProgress, canStart, demand }
      if req.satisfied or req.inProgress: return DONE
      if !req.canStart: return WAIT           // 前置不满足（缺科技/缺前置建筑/人口满等）
      return DEMAND(req.demand)               // 资源不够由 Executor 判断，下个 eval 再试

resolveRequirement(node):
  ensureSupply   : 种族人口建筑 = race.getSupplyProvider()
                   若 supply_left > buffer(默认2) 或 已有在造/在建的人口建筑 -> DONE
                   否则 DEMAND{ build(种族人口建筑) }
  trainWorker    : 目标 = evalExpr(target)
                   workers(含生产队列) >= 目标 -> DONE
                   否则若 资源>=成本 且 人口足够 -> DEMAND{ train(race.getWorker()) }
  trainUnit      : 目标 = evalExpr(count); own_count[unit](含队列) >= 目标 -> DONE
                   否则若 前置建筑/科技满足 且 可训练 -> DEMAND{ train(unit) }
  buildBuilding  : 目标 = evalExpr(count ?? 1); own_count[building](含在建) >= 目标 -> DONE
                   否则若 前置满足 -> DEMAND{ build(building, 选点: 基地附近/分矿) }
  ensureGas      : 目标 = evalExpr(refineries ?? 1); 气矿数(含在建) >= 目标 -> DONE
                   否则若 前置满足 -> DEMAND{ build(气矿) }
                   气矿都完成但采气农民 < workers(默认3) -> DEMAND{ assignGas(workers) }
  expand         : 目标 = evalExpr(targetCount ?? 2); 基地数(含在建) >= 目标 -> DONE
                   若 minerals < evalExpr(minMinerals ?? 400) 或 无可扩张点 -> WAIT
                   否则 DEMAND{ build(基地, 分矿点) }
  research       : 已研究完 或 正在研究 -> DONE
                   否则若 前置科技/建筑满足 且 资源够 -> DEMAND{ research(tech) }
  unknown        : logUnknownBlock; WAIT

// ---------- 每帧执行器 ----------
exec.tick():
  now = frame
  if demand != null and now >= nextActionFrame:
    if tryExecute(demand):                 // 检查资源/人口/前置，向合适的空闲单位发 BWAPI 指令
      nextActionFrame = now + actionGap
      demand = null                       // 下个 tickPlan 会重新生成
    // 失败则等下个 eval（不改变 nextActionFrame 太多，避免刷指令）
  if order != null and order.kind != "none" and now >= nextOrderFrame:
    if bb.army_supply >= order.minArmySupply:
      issueArmyOrder(order)                // 见 §4
      nextOrderFrame = now + orderGap
```

---

## 4. Order 与 Executor 语义

| kind | 行为（对己方战斗单位） |
|---|---|
| `none` | 无意图：部队在基地待命/回防，不主动出击 |
| `defend` + `selfBase`/`allyBase` | 部队集结到 `target` 据点周围（防守半径）并攻击进入半径的敌人 |
| `assist` + `player` | 跟随 `player_pos`，攻击玩家附近的敌人；玩家转移时部队跟进 |
| `attack` + `enemyBase`/`nearestEnemyBase` | 集结后推进到目标，攻击沿途与目标附近敌人 |
| `follow` + `player` | 贴身跟随玩家，不主动接敌（除非被攻击） |
| `retreat` | 退回 `selfBase` |
| `scout` | 派 1 个农民/非战斗单位侦察 `nearestEnemyBase` |

- 意图是**持久**的：只在 `tickPlan` 时被决策树覆盖；`orderGap` 只限制重复下令频率。
- `minArmySupply` 大于当前 `army_supply` 时 Executor 等待（意图保留）。
- Executor 只对**空闲**单位下令，不打断正在执行的攻击/移动；同一单位下一命令间隔 ≥ `orderGap`。

---

## 5. 稳定性 / 错误处理约定

1. **schema 校验**：`reload` / 切换方案时用 Ajv（GUI 端）/ 等价校验（C++ 端可只做结构检查 + 未知 type 降级）。校验失败 → 保留旧方案，写 `bwapi-data/write/plan-errors.log`。
2. **未知积木**：条件 → `false`；生产 → `WAIT`；决策 → `MISS`。不崩游戏。
3. **模式防抖**：`baseUnderAttack` 的 `withinSeconds` 天然带迟滞；需要更强迟滞可在规则里用 `var` + `cooldown`。
4. **每帧预算**：`tickPlan` 只在 `evalEveryFrames` 时跑，采样 O(单位数)；`evalCond/evalProd` 只读黑板，不再遍历游戏对象。
5. **热重载**：每 `tickPlan` 检查方案文件 mtime（不读内存缓存外的内容）；文件写入过程中切勿半截替换——GUI 保存时先写 `.tmp` 再原子 `rename`。
6. **聊天指令**：`reload` 重载当前方案；`plan <文件名>` 切换 `bwapi-data/AI/plans/<文件名>.json`；`playerOrder` 关键词解析（可选，phase 1.5）：含"进攻/attack/go" → `attack`；含"防守/defend/回来" → `defend`；含"跟我/follow" → `follow`；含"停/hold" → `hold`；60 秒无新指令自动回 `none`。

---

## 6. 首批积木（15 条件 + 3 决策动作 + 7 生产 + 5 控制 = 30 余个）

完整字段、标题与参数见 `contract/blocks.json`。**单位/建筑/科技名必须用 BWAPI 枚举名**（`UnitType::getType()` / `TechType::getType()` 解析，如 `Terran_Marine`、`Terran_Barracks`、`Stim_Packs` 而不是 `Stim_Pack`；解析失败会在 `plan-errors.log` 记录一次并跳过该节点）。速览：

- **条件 cond**：`always / all / any / not / mineralsAtLeast / gasAtLeast / supplyLeftAtMost / supplyUsedAtLeast / workersAtLeast / armySupplyAtLeast / ownCountAtLeast / hasTech / modeIs / varAtLeast / varEquals / baseUnderAttack / threatAtLeast / enemyArmySupplyAtLeast / gameSecondsAtLeast / playerOrderIs`
- **决策动作 order**：`setMode / setVar / order`
- **生产动作 prod**：`ensureSupply / trainWorker / trainUnit / buildBuilding / ensureGas / expand / research`（均支持可选 `when` 门控）
- **控制 ctrl**：`priority`（两树语义不同）、`if`（两树）、`seq`（仅决策）、`every`、`cooldown`

典型方案的评估顺序：`priority[ 基地受袭 self → 基地受袭 ally → 玩家指令 → 进攻阈值 → 兜底 develop ]`，生产树 `priority[ 卡人口补人口 → 按模式分支 → 发育顺序 ]`（见 `plans/coop_terran.json`）。

---

## 7. C++ 实现落点（下一步）

- 新建工程 `MurphyAIModule`（复制 `ExampleAIModule.vcxproj`，PlatformToolset v143，Win32 Release），输出 `bwapi-data/AI/MurphyAIModule.dll`，导出 `gameInit / newAIModule`；`bwapi.ini` 的 `ai` 指过去。
- 源文件建议：
  - `runtime/Blackboard.h/.cpp` — §2 采样 + 威胁/受损计时 + `vars/mode/order/playerOrder`
  - `runtime/BlockRegistry.h/.cpp` — 积木 id → 解析/校验/渲染元数据（可读 `blocks.json` 或编译内置）
  - `runtime/Plan.h/.cpp` — JSON 加载（header-only `nlohmann/json`）+ 结构校验 + mtime 热重载
  - `runtime/DecisionRunner.cpp` / `runtime/ProductionRunner.cpp` — §3 两个求值器
  - `runtime/Executor.h/.cpp` — §4 demand 落地与 army order
  - `AIModule.cpp/.h` — 仅做 `onStart/onFrame/onReceiveText` 转发与 `Broodwar <<` 日志
- 运行期日志：`bwapi-data/write/murphy.log`（tickPlan 摘要、模式切换、demand/order、错误）。
- GUI（第二阶段）只读 `blocks.json` + `plan.schema.json`，写 `bwapi-data/AI/plans/*.json`（原子写），不直接参与游戏进程。

---

## 8. 实现状态（契约 v1，持续演进）

工程：`core/ScAiModule.vcxproj`（原 `MurphyAIModule.vcxproj`，v143，Win32，Debug/Release；`ProjectReference` → `Runtime/BWAPI/Release_Binary/BWAPILIB/BWAPILIB.vcxproj`）

> 注：上文 §3 伪代码为契约 v1 初版单 DEMAND 概念模型；实际实现已自第七、八轮演进为 **5 通道独立并行（`DemandSet`: train / build / expand / research / worker）+ `PlayerState` 只读快照**，契约 JSON Schema 与积木语义完全兼容。

| 文件 | 职责 |
|---|---|
| `Source/Json.h/.cpp` | 零依赖 JSON DOM + 解析器（对象/数组/字符串/数字/布尔/null，`\u` 与代理对转 UTF-8，嵌套深度上限 64） |
| `Source/Runtime.h/.cpp` | Profile、Blackboard 采样、plan 加载 + mtime 热重载、`evalExpr` / `evalCond` / 决策树 `runDecision` / 生产树 `evalProd`、聊天指令与 `playerOrder` 解析、日志 |
| `Source/Executor.h/.cpp` | 生产 Demand 落地：`tryBuildStructure`（近基地 / 气矿 / 扩张选点）、`tryTrain`、`tryAssignGas`、`tryResearch`；`issueArmyOrder`（attack/defend/assist/follow/retreat/scout） |
| `Source/ScAiModule.h/.cpp`、`Source/Dll.cpp` | `BWAPI::AIModule` 回调转发；导出 `gameInit` / `newAIModule` |
| `Source/Executor.cpp` | 执行节流：`kActionGap = 2` 帧、`kOrderGap = 12` 帧 |

实现取舍（与上文伪代码/契约的对应）：

- 未引入 `nlohmann/json`，改用自带 `Json.h/.cpp`（零依赖、体积小）。
- 契约 §7 里建议的 `Blackboard` / `PlanLoader` 等拆分合并进 `Runtime.h/.cpp`（首版从简），后续如膨胀再拆。
- `countOwn(type, includePending)`：`allUnitCount` 不包含训练队列 → 额外累加 `getTrainingQueue()`，Zerg 蛋用 `Unit::getBuildType()` 计入；建筑在建已由 `allUnitCount` 覆盖，不重复计数。
- `ensureGas` 简化：`refineries` 已含在建；采气农民数按 `isGatheringGas() || isCarryingGas()` 统计并与 `workers × 完成气矿数` 比较。
- `order` 仅在 `kind/target/minArmySupply` 变化时写 `murphy.log`；`setMode` 仅在模式变化时写日志。
- `order.kind = "none"` 清除意图；`attack/defend/assist/retreat` 用 `Unit::attack(Position)`（攻击移动），`follow` 用 `Unit::move(Position)`，`scout` 派一个空闲农民 `move` 到目标；每 `kOrderGap` 帧重发一次（`minArmySupply` 不足时等待）。
- 失败重试：Demand 执行失败（资源不够、前置未满足、无空闲建造者/选点失败）返回 `false`，保留 Demand 并在 `kActionGap` 帧后重试；每 `tickPlan` 会重新求值生产树覆盖 Demand。
- 工人管理（2026-12-20 修复）：`Executor::manageWorkers` 每 6 帧检查一次己方空闲农民——背矿先 `returnCargo()`，否则 `gather()` 最近的矿脉；正在建造、采气、执行其他命令的工人不打扰。首版漏了这一步导致 SCV 原地不动、矿石不增长。
- 调试日志（2026-12-20 新增）：`first sample: workers=N minerals=N ...`（开局第一帧样本）、`demand -> <label>`（生产需求切换，如 `demand -> trainWorker` / `trainUnit:Terran_Marine` / `buildBuilding:Terran_Barracks` / `none`）。
- 扩张/阻塞修复（2026-12-20 第二轮）：
  - 问题：生产树里 `expand` 位于兵营2/学院/Stim 之前，选址或建造失败时 `expand` 持续返回 DEMAND，`priority` 被永久卡住，后续节点全部饿死；且旧进攻门槛（aggression 25 → 28 人口）高于 develop 阶段陆战队目标（8），军队永远不会出击。
  - `evalLeaf(expand)`：门槛改为 `max(minMinerals, 基地矿价)`（人族 400 矿）。
  - `findExpansionTile` 重写：起始点优先 → 矿物簇回退；每个候选点用 `getBuildLocation(range=20)` + `canBuildHere` + 与主基地/盟友基地/敌方基地/已有基地的距离约束校验。
  - `Executor::tryBuildStructure` 失败原因 `logOnce` 写入 `murphy.log`：`exec: no valid build tile for <type> (placement=...)`、`exec: build command failed for <type> at (x,y) err=...`、`exec: cannot start <type> (prerequisites not met)`、`exec: no available worker to build <type>`。
  - 示例方案 `coop_terran.json` 调整：`expand` 移到发展序列末尾（失败不再阻塞后续）；进攻门槛 `aggression` 表达式 `min:8,max:24`（当前权重 25 → 12 人口，order `minArmySupply` 同步）；develop 陆战队 `army` 8..16（→12）、攻/协防分支 `army` 12..20（→16）。
- 闪退修复（2026-12-20 第三轮，Errors\2026 Dec 20.txt 23:23:13，FAULT 在 MurphyAIModule.dll）：
  - 根因：MSVC 14.44 在 `Executor::tick` 的 switch 跳转表分派处把 `this` 传错（ECX 实际是 `frame+2`）。此前各 `try*` 处理函数都不访问 Executor 成员所以从未暴露；新增 `Executor::onceKeys_` 后 `tryBuildStructure → logOnce → set::insert` 首次解引用 `this` 即崩溃（崩溃寄存器 ECX=ESI=0xE4B，正好等于 frame+2）。
  - 修复：所有 Demand 处理函数（`tryExecute/tryBuildStructure/tryTrain/tryAssignGas/tryResearch/issueArmyOrder/manageWorkers`）改为 `murphy` 命名空间下的普通自由函数（无 `this`）；`onceKeys_/logOnce` 移入 `Runtime`（`Runtime::onceLogged_` / `Runtime::logOnce`），Executor 类只保留 `hasDemand_/demand_/nextActionFrame_/nextOrderFrame_/lastOrderKey_` 与 `reset/setDemand/tick`。
  - 已用反汇编核对新 DLL：`tryBuildStructure` 等自由函数只通过显式参数（Runtime&、const Demand&）取数据，调用点参数寄存器设置正确。
- 卡顿修复（2026-12-20 第四轮）：
  - 现象：SCV 建造建筑时帧率明显卡顿。日志显示 `expand` 长期保持为当前 DEMAND（如 23:40:27→23:40:50 之后一直未变），而 `Executor::tick` 每 2 帧重试一次失败的 DEMAND → 每次 `tryBuildStructure(expand)` 都执行 `findExpansionTile`，对每个矿物候选调用 `getBuildLocation(range=20)` + `canBuildHere`，几十个候选 × 每 2 帧 → 每帧预算被吃光。
  - 修复 1（失败退避）：`Executor::tick` 中 `tryExecute` 失败后改为 `nextActionFrame_ = frame + kFailGap (24 帧≈1s)`；成功后仍为 `kActionGap=2`；`setDemand` 检测到 DEMAND 变化（kind/label 不同）时把 `nextActionFrame_` 归零立即尝试，同一 DEMAND 保持退避。
  - 修复 2（扩张选点缓存）：`Runtime` 新增 `expandCache_ / expandCacheFrame_ / expandCacheValid_`；`tryBuildStructure(Expansion)` 仅在缓存失效且距上次搜索 ≥ `kExpandRecheck (168 帧≈7s)` 时才调用 `findExpansionTile`，找到后写入日志 `exec: expansion site found at (x,y)` 或 `exec: no valid expansion site found (rechecking every ~7s)`；建造成功或失败后缓存失效并进入下一个 7s 周期。
  - 修复 3：NearBase 的 `getBuildLocation` 搜索半径 32 → 16；`manageWorkers` 的 `getClosestUnit(IsMineralField)` 限定半径 384。
- 进攻停滞修复（2026-12-20 第五轮，日志 `23:37:52 mode -> attack` 后 23:40:27→23:41:59 一直 `expand`，`23:44:54 game end, winner=no`）：
  - 现象：学院/Stim 完成后，约 12+ 枪兵站在一个矿点不动，生产也停（develop 兜底分支已全部满足，只剩失败的 `expand`）。
  - 根因 1：`issueArmyOrder` 的 `attack` 只把全部战斗单位 `attack(Position)` 到固定的 `enemyBase` 中心坐标，到达后若无可见敌人就永远站着，没有追击/扫图逻辑；`assist/defend` 也不会主动找可见敌人。
  - 根因 2：方案上限太低且无后续扩张项：develop 只出 12 个陆战队、attack 只出 16 个、无工程湾/攻防升级；打完后生产树只剩失败的 `expand`，表现为 AI 停工。
  - 修复：`issueArmyOrder` 改为动态选目标——`attack` 优先打最近的可见敌方单位/建筑；目标点 8 格内无敌人时依次扫其他起始点（排除己方/盟友主矿与当前点），2 人图则扫其他远离己方基地的矿簇（每次换点写一次 `exec: nothing at attack target, sweeping to (x,y)`）；`assist`/`defend` 若目标附近 16/24 格内有可见敌人则打敌人。
  - 方案调整：develop 陆战队 `army` 8..16 → 10..18（→14）；attack/assist 分支陆战队 12..20 → 16..28（→23）、兵营 2 → 3 座；develop 在 Stim 后新增 `Terran_Engineering_Bay` + `research Terran_Infantry_Weapons`，再是 `expand`。
- 来回走修复（2026-12-21 第六轮，日志 `00:08:36 mode -> attack` → `00:08:48 exec: nothing at attack target, sweeping to (1472,4432)`）：
  - 根因：sweep 目标没有持久化。`issueArmyOrder` 每次（每 12 帧）都从 `target = baseCenter(enemyBase)` 重新算：军队走出 baseT 8 格后 `armyCenter.getDistance(target) <= 8*32` 变假 → 目标又变回 baseT → 部队掉头；回到 8 格内又触发 sweep → 在 baseT 与 sweep 点之间来回走（振荡）。
  - 修复：`Runtime` 新增 `attackSweep_ / attackSweepValid_ / attackSearching_ / attackVisited_`（vector<Position>，5 格半径去重）；到达 baseT 且无可见敌人后进入 searching：持久走向当前 sweep 点，抵达（≤4 格）才标记 visited 并就近选下一个未访问点（其他起始点优先，其次远离己方/盟友基地与 baseT 的矿簇），全部访问过则清空 visited 重新巡逻；发现任何可见敌人立即清空 sweep 并转入追击。`order` 变化（kind/target/minArmy 变化）时清空状态。
  - 日志：`order -> attack @enemyBase (minArmy=12) selfBase=(x,y) enemyBase=(x,y) allyBase=(x,y)`（便于核对目标点）；sweep 换点 `exec: nothing at attack target, sweeping to (x,y)`。
- 多通道执行重构（2026-12-21 第七轮，"经济上千但建筑不落地"）：
  - 根因：旧生产评估只返回**单个** DEMAND（`priority` 遇到第一个 DEMAND 就停）。develop 序列里 `trainUnit:Terran_Marine` 排在兵营2/学院/工程湾之前，而训练是慢需求：只要陆战队未达标，它一直是唯一 DEMAND；兵营在忙 → `tryTrain` 失败退避 24 帧后重试，后面的建筑全部被饿死；矿物自然堆到上千。
  - 思路：不引入真实 OS 线程（BWAPI API 非线程安全，所有调用必须在游戏主线程），而是在主线程内做**独立通道**：`ChTrain / ChBuild / ChExpand / ChResearch / ChWorker`。
  - `DemandSet`（Runtime.h）：5 个通道槽位；`evalProd` 改为**扫完整棵生产树**，按树序为每个通道填第一个未满足 DEMAND（同通道已有则忽略，保证通道内优先级不变）。
  - `Executor`：每通道独立 `hasDemand_/demand_/nextActionFrame_`；每帧依次尝试所有通道；成功 `kActionGap=2`，失败 `kFailGap=24`；`setDemands` 在通道 DEMAND 变化时把该通道计时器归零。
  - 效果：训练/建筑/研究/扩张/采气分配互不阻塞；例如兵营在训练的同一时刻，另一 SCV 可并行落地下一座兵营/学院/工程湾，气矿与研究也可各自推进。
  - 日志：单条 `demand -> ...` 改为 `demands -> train:... build:... expand:... research:... worker:... none`（变化时才写）。
- 只读状态快照 PlayerState（2026-12-21 第八轮）：
  - `Blackboard` 重命名并扩展为 `PlayerState`：`sample()` 在每次 `tickPlan` 开头**一次性**重建整份快照，条件/生产树/各通道 Executor 只读同一份数据（仅命令下发时用 BWAPI 即时值复核）。
  - 新增字段：`mineralWorkers / gasWorkers / idleWorkers / workers`；`allCount`（UnitType id → 含在建/生产队列/虫蛋的拥有数）、`doneCount`（仅完成）；`techDone / upgradeDone / researchingTechs / upgradingUpgrades` 及 `hasTech()/hasUpgrade()/countAll()/countDone()`；`combatUnits`（已完成战斗单位列表）+ `armyCenter/armyCenterValid`；`visibleEnemyPos`（全部可见敌方单位/建筑坐标，`enemyArmySupplyVisible` 由它计算）；静态地图数据 `allStartLocations`、`mineralSpots`（矿点 tile+pos，进游戏后采样一次）。
  - **扩张点信息**：`PlayerState::expansionSites`（tile、中心 pos、附近矿数/气矿数、距主基地距离，按由近到远排序，最多 4 个）。由 `Runtime::refreshExpansionSites()` 在每轮采样里按缓存刷新（默认 168 帧≈7s 一次，或 `invalidateExpansionSites(frame)` 后下一轮重算）；`getBuildLocation(20)+canBuildHere+距离约束` 从 Executor 移到 Sampler 一次完成；Executor 只用 `expansionSites[0].tile`，建造成功/失败后调用 `invalidateExpansionSites`。
  - `countOwn / prereqsMet / hasProducerFor / canBuildStructure / hasTech 条件 / ensureGas 采气人数 / research 完成与研究中判断` 全部改为读快照；`issueArmyOrder` 的战斗单位、军队中心、可见敌人、扫图起始点/矿点全部读快照。
  - 每 24 次评估（约 12 秒）把快照写入 `bwapi-data/write/state.json`（frame/seconds/矿气人口/各类工人/armySupply/mode/order/armyCenter/expansionSites/visibleEnemies/threatLevel），供 GUI/调试。
- 建造防抢占（2026-12-21 第九轮，"多个农民抢一个建造导致都造不了"）：
  - 根因：建筑在 SCV/Probe 走到工地之前不生成单位，`countOwn(type, true)` 仍为 0；每 12 帧重新评估时又派一个"可用"农民去同一工地（之前派出的农民在走路，已不算 idle/采矿），越派越多；且 `manageWorkers` 每 6 帧对"看起来还 idle"的农民下采矿命令，会覆盖刚下发的建造命令；多通道（ChBuild/ChExpand/ChWorker）同帧可能选到同一个农民。
  - 修复：`Runtime::pendingBuilds_`（`PendingBuild{type, tile, workerId, startFrame}`）作为"已派出建造"的预留表。
    - `tryBuildStructure` 成功下发 `worker->build()` 后登记预留；选工人时跳过已被预留的农民；发现同类型同位置（<2.5 格）已有预留则直接返回 false。
    - `countOwn(type, includePending=true)` 把预留中的同类建筑计入数量 → 生产树在看到"已派出"后不再重复发 DEMAND。
    - `manageWorkers`、`tryAssignGas` 选农民时同样跳过预留中的农民，避免采矿/采气命令覆盖建造命令。
    - `sample()` 每轮对账：① 目标格 3 格内出现该建筑单位（已开工）→ 移除预留，此后由 `allCount` 统计；② 农民消失 / 变回 idle 且非建造中（订单被取消或走不到）/ 超过 60 秒 → 移除预留，生产树下一轮会重新下需求（扩张点缓存同时失效重算）。
- 建造失败重试 / 防饿死（2026-12-21 第十轮，"goal build 占位失败后农民不重试、AI 不发展"）：
  - 现象：日志 `00:32:28 exec: trying expansion site (84,16)` → `exec: build command failed for Terran_Command_Center at (84,16) err=Unbuildable_Location`，之后无新需求；`state.json` 里矿 898/气 416、armySupply 0。
  - 根因 1：失败后 `getBuildLocation`/`expansionSites[0]` 下一次仍给出同一个已被占/不可建的格，反复失败；且工人抵近后订单被取消（占位）时只移除预留、不记失败，下一次又选同一格。
  - 根因 2：失败的那个 build 叶子仍是该通道的 DEMAND（同一 label），占着 `ChBuild`/`ChExpand`，排在它后面的兵营/学院/工程湾/训练生产者条件全被卡住（例如 `ensureSupply` 一直失败 → 永远轮不到兵营2、学院）。
  - 修复：`Runtime::blockedTiles_`（tile + untilFrame）与 `buildLabelCooldown_`（label → untilFrame）。
    - `blockBuildAttempt(label, tile, frame)`：失败格拉黑 240 帧（10s）；该 build 需求 label 冷却 60 帧（2.5s）。`isTileBlocked/isBuildLabelCoolingDown` 供采样/评估读取。
    - `evalProd` 的叶子：结果若是 `BuildStructure` 且 label 在冷却 → 该叶子本轮不产生 DEMAND → 同通道后面排队的其他建筑需求得以进入。
    - NearBase 选点改为绕主基地 17 个偏移点（±6/±10 格）各调用 `getBuildLocation(range=4)`，跳过被拉黑/已有同类预留的格；Expansion 改为从 `expansionSites` 里挑第一个未被拉黑的 site。
    - 触发点：`worker->build()` 返回 false、`target` 无效（只冷却 label）、以及 `sample()` 对账发现建造订单被取消（`worker->isIdle()` 且未开工 / 超时 60s）→ 拉黑该格并记日志 `exec: construction at (x,y) was canceled, tile blacklisted for 10s`。
    - `PendingBuild` 增加 `label` 字段以便失败时冷却对应需求。
- 类型名解析：`UnitType::getType / TechType::getType / UpgradeType::getType`（忽略空格与下划线、大小写不敏感）；未知类型 `warnOnce` 写 `plan-errors.log`，节点降级为跳过/条件为假。
- 选址与续建（2026-12-22 第十一轮，三个问题：建筑不靠矿周边 / 建造前不校验占位 / 学院后科技停摆）：
  - 现象（日志 21:31:52 局）：`Unit_Busy` 反复失败（`Terran_Academy at (14,67)`、`Terran_Supply_Depot at (13,67)`、`Terran_Command_Center at (34,85)`）、`construction at (15,69)/(9,75)/(13,67) was canceled`；最后 `supplyUsed=supplyTotal=68` 卡死、矿 2904/气 1396 堆积，生产只剩 `train:trainUnit:Terran_Marine` + 反复失败的 `expand:expand`，学院之后无任何科技需求。
  - 根因 1（选址）：NearBase 用 17 个固定偏移 + `getBuildLocation`，不检查格子上是否有单位/其他待建预留，不同建筑会选到同一个格子 → 工人到场被占位卡住、`Unit_Busy`/订单取消。
  - 根因 2（校验）：`getBuildLocation` 不保证目标格无单位；`worker->build()` 前没有独立的"格子是否被单位/地形占用"检查。
  - 根因 3（科技停摆）：半途丢建造者的 Terran 残楼（`!isCompleted && !isConstructing`）永久留在 `allCount` 中 → `countOwn(type, true) > done` 永远成立：补给站残楼让 `ensureSupply` 再也发不出需求（人口 68/68 卡死），工程湾残楼让 `buildBuilding:Terran_Engineering_Bay` 被判"已满足"而 `research:Terran_Infantry_Weapons` 又因 `countDone(Engineering_Bay)<=0` 永远不成立；同时 `sample()` 的 `started` 判定会把同类型**已完成**的相邻建筑误认成新预留已开工，提前抹掉预留。
  - 修复：
    - `Runtime::isFootprintFree(tile, type, isRefinery)`：边界 + 逐格 `isBuildable` + `canBuildHere`（非气矿）+ 逐格 `getUnitsOnTile` 扫描（任何地面单位/建筑/矿/气（气矿对精炼厂放行）都视为占用）；`isRefinery` 必须踩在 `Resource_Vespene_Geyser` 上。
    - `findNearBaseTile`（Executor）：在基地 ±11 格窗口枚举所有候选，评分 `距基地 + 0.45×距矿簇质心` 升序，排除基地→矿脉走廊（垂距 <2 格）避免堵矿，按序返回第一个通过 `placementReady`（未拉黑 + `isFootprintFree` + 与任何 pending 的预留矩形（外扩 1 格）不重叠）的格子 → 优先贴着基地/矿脉造。
    - `findGeyserTileForBuild`：所有 20 格内气矿按距离排序，取第一个 `placementReady(..., isRefinery=true)` 的。
    - Expansion：`refreshExpansionSites` 改为绕 desired 5 个锚点各试 `getBuildLocation` 并用 `isFootprintFree` 过滤；Executor 逐条用 `placementReady` 复验候选点。
    - 续建：`PlayerState::unfinishedBuildings` 每轮采样收集己方未完成建筑；`Executor::tick` 每 12 帧调用 `resumeAbandonedBuildings`：对无建造者（`getBuildUnit()` 为空/未建造）的残楼，派一个空闲/采矿 SCV `rightClick`（失败则 `repair`）续建，同一建筑 5s 重试一次，写日志 `exec: resuming construction of X at (x,y)`（仅 Terran；P/Z 自动完成）。
    - `sample()` 对账：`started` 只认同类型**未完成**的建筑；农民回到采矿/采气、或在造别的东西、或空闲/超时 60s → 取消预留并拉黑该格。
    - 已部署：`bwapi-data/AI/MurphyAIModule.dll` 437,248 B（21:53:06，sha `5DC1F7D2…`）。
- 黑匣子 / 黑盒转储增强（2026-12-22 第十二轮）：
  - `state.json` 在原有字段后追加：`units`（己方单位普查，含在建/队列/预留）、`techs`/`upgrades`/`researching`/`upgrading`、`unfinished`（未完成建筑：类型/位置/HP%/是否有建造者 `builder`）、`pendingBuilds`（已派工未开工的预留）、`blockedTiles`（失败格子黑名单及到期帧）、`channels`（5 条执行通道各自 in-flight 需求 label + 距下次重试帧数）。
  - 新增 `bwapi-data/write/blackbox.json`：`time/frame/seconds/矿气人口/mode/order` + `events`（最近 200 条带时间戳事件）。`Runtime::recordEvent()` 写入内存环形缓冲，不落 murphy.log；`logLine` 的内容也会进环（不重复），所以黑盒里能同时看到状态变化与最后一串命令。
  - 命令流水（只进黑盒，不刷 murphy.log）：`cmd: build X by worker#id at (x,y)`、`cmd: train X`、`cmd: assign gas worker#id`、`cmd: research ...`、`cmd: worker#id resume X at (x,y)`、`fail: build X at (x,y) err=...`、`order: kind|target|minArmy`（仅在 order key 变化时记一次，避免刷屏）。
  - 写出时机：每 24 次评估（≈12s）先写 `state.json` 再写 `blackbox.json`；`onEnd` 时强制再写一次（终局/崩溃前的最后现场）。
  - `Executor::tick` 每帧把 `hasDemand_/demand_.label/nextActionFrame_` 镜像到 `Runtime::channelDebug[ch]` 供快照读取。
  - 已部署：`bwapi-data/AI/MurphyAIModule.dll` 459,264 B（22:03:44，sha `D0736351…`）。
- 实机前代码审计修复（2026-12-22 第十三轮）：
  - **关键修复（`sample()` 建造预留误取消）**：第十一轮在 `pendingBuilds_` 对账时加入的 `else if (w->isConstructing()) canceled = true;` 存在严重回归——BWAPI 中 `Unit::isConstructing()` 在农民**走往工地途中**（`Orders::PlaceBuilding`）即返回 `true`，且命令下发后存在数帧延迟期间 `isGatheringMinerals()` 仍为 `true`，会导致几乎每次刚派出的建造都在下一轮 `tickPlan()` 被误判取消并拉黑格子 10 秒。现改为：增加延迟宽限期 `max(12, getLatencyFrames() + 4)`；宽限期后若 `w->isConstructing()`，仅在 `getBuildType()` 变为其他建筑类型或 `getBuildUnit()` 距离预留格 >3 格时才判取消；否则若不再 `isConstructing()` 且变回 `idle`/采矿/采气则判取消。
  - `ensureSupply` 满人口保护：`bb_.supplyTotal >= 400`（游戏内 200 人口上限）时直接返回 `false`，避免满人口后仍不断造补给站。
  - 聊天指令大小写一致：`parsePlayerOrder` 中 `kKwAssist` 改用小写化后的 `low` 匹配（`Help`/`ASSIST` 大小写不敏感，GBK 中文不受影响）。
- 防拥堵与防悬崖死角选址重构（2026-12-22 第十四轮，实机截图反馈：建筑过密、农民被堵、悬崖边缘死角堵兵）：
  - 根因：旧 `findNearBaseTile` 以 `db + 0.45×dm` 主动把建筑拉向矿脉（甚至钻到矿脉背后）、仅排除主基地到矿簇质心的单条细线、建筑之间无间距约束（0 格贴边）、不检查周边可行走性与高地落差，导致建筑紧贴基地/矿脉/彼此/悬崖边缘形成死角。
  - 修复（`core/Source/Executor.cpp` `findNearBaseTile`）：
    - **三档渐进间距**（搜索半径 `R=18`）：Tier 0 宽松（建筑/主基地/悬崖缓冲均 2 格，同高地）→ Tier 1 紧凑（均 1 格，同高地）→ Tier 2 溢出（均 1 格，允许跨高地但仍须平坦可达）。绝不出现 0 格贴边或对角贴角；带附属建筑槽位（`canBuildAddon()`）的结构右侧额外预留 2 格。
    - **全矿脉/气矿采矿走廊保护**：对主基地附近每块晶体矿与气矿均强制至少 2 格净空，并保护「主基地中心 → 每块矿/气」走廊不被遮挡；评分改为优先主基地远离矿脉的开阔侧，严厉惩罚钻到矿脉背后建楼。
    - **防悬崖死角 + 可达性校验**：新增 `isTileFullyWalkable`（逐 4×4 mini walk tile 校验）+ `getGroundHeight()/2` 同海拔校验，要求建筑四周完整缓冲环全部平坦可行走（天然避开悬崖边与狭窄死角），最终再经 `Broodwar->hasPath` 确认与主基地连通。
  - **建完后农民发呆修复（`Executor.cpp` `manageWorkers`）**：旧版 `getClosestUnit(IsMineralField, 384)` 半径只有 12 格，建筑拉到主基地开阔侧后建完的 SCV 距矿脉常超过 12 格而永远闲置；且旧版 `if (isCarryingGas()) continue` 会跳过背着瓦斯的空闲农民。现改为：不限 384px 半径，空闲农民若背矿/背气先 `returnCargo()`，否则优先派往距自己最近己方基地周边（≤12 格）的可达矿脉（`u->hasPath(m)`），无则回退全图最近可达矿脉或回到主基地。
- 人族建筑学分区集群（2026-12-23 第十五轮）：
  - **同类紧凑集群 + 跨区分道**：在保留防堵矿、防悬崖死角、跨类建筑 2 格大道的基础上，新增同类对齐集群：
    - 人口建筑（Supply Depot / Pylon）：允许正交贴边对齐形成整洁小块（上限 4 座，如 2×2 方块），块外四周仍留 2 格大道，满块后隔路另起新块；
    - 无附属产兵建筑（Barracks / Gateway）：允许正交贴边对齐成排/成列（上限 3 座），排外留 2 格大道；
    - 带附属产兵建筑（Factory / Starport）：右侧预留 2 格附属位，鼓励同列垂直对齐（留 1 格通道确保坦克不卡）。
  - 堵口打法（Wall-In）待作为后续显式战术选址模式单独设计（需配合坡口检测 + 像素缝隙 + 兵营起飞开门，避免把己方陆军关在主矿内）。
- 人口刻度统一、真并行训练/研究、驻防与分矿探雾（2026-12-23 第十六轮）：
  - **人口刻度统一为 1× 真实显示人口**：BWAPI 原始人口为 2 倍（1 枪兵 = 2），此前导致阈值 `12` 实际只有 6 个枪兵就出门送死。现 `PlayerState` 的 `supplyUsed/supplyTotal/supplyLeft/armySupply/enemyArmySupplyVisible` 统一除以 2（1 枪兵 = 1.0，上限 200），与游戏界面及积木编辑器完全一致。
  - **训练与研究真并行（资源预留 + 通道顺序 + 空闲生产者检查）**：
    - `Executor::tick` 通道执行顺序调整为 `ChWorker → ChResearch → ChBuild → ChExpand → ChTrain`，且在 `ChResearch` 有待启动研究（气量接近足够）或 `ChBuild` 为 `ensureSupply` 时，对 `ChTrain` 预留所需矿气（早期 <10 农民不阻塞造农民），避免每攒 50 矿就被兵营吃光导致研究长期饿死。
    - 新增 `Runtime::hasIdleProducerFor`：`trainWorker` / `trainUnit` 仅在存在空闲生产者时占槽，彻底消除「基地造农民时卡死兵营造兵 / 兵营造枪兵时卡死重营造坦克」的伪串行问题。
  - **驻防与基地受袭修复**：`baseUnderAttack(self/ally)` 改为覆盖**任意己方/盟友建筑**受损（不再只盯基地主楼）；敌军进入主基地 22 格内自动将 `threatLevel` 提至 3；`defend @selfBase` 无敌情时在主基地远离矿脉的开阔前方 7 格处安静驻防集结，有敌情（28 格内）立即迎击。
  - **附属建筑 + 分矿探雾**：`canBuildStructure` / `tryBuildStructure` 新增 `type.isAddon()` 支持（`Terran_Machine_Shop` / `Terran_Comsat_Station` 等由母建筑 `buildAddon`）；分矿目标在迷雾中（`!isExplored`）时先派农民 `move` 探路（15s 节流），不再直接 `build` 反复报 `Unbuildable_Location` 拉黑。
  - **示例方案 `plans/coop_terran.json` 升级**：发育期默认 `defend @selfBase` 驻防，进攻阈值调至 1× 真实人口 `14..30`（默认 19 人口再出门），发育序列内置 3 兵营 + 医疗兵 + 工程湾攻防 + 重工 + 机械车间 + 坦克 + 架起模式。
- 三族核心基建与战斗微操（2026-12-23 第十七轮，AI 代号 `Gemini Polaris v1.0`）：
  - **公屏喊话**：`onStart()` 非录像模式下通过 `sendTextEx(false, "[Gemini Polaris v1.0] online! (plan: ...)")` 向公屏播报并写日志。
  - **虫族 Morph 完整支持**：
    - `sample()` 统计 `Zerg_Egg` / `Zerg_Lurker_Egg` / `Zerg_Cocoon` 与 `isMorphing()` 建筑的目标类型，且 `isTwoUnitsInOneEgg()`（小狗/自杀蝠）按 2 只计数。
    - `countOwn()` 与 `prereqsMet()` 自动归并等价进阶形态（`Hatchery ← Lair ← Hive`、`Spire ← Greater_Spire`、`Tank_Mode ← Siege_Mode`），避免升本/架起后误判丢失基地/前置/单位。
    - `canBuildStructure()` / `tryBuildStructure()` 支持虫族建筑变形（`Zerg_Lair`、`Zerg_Hive`、`Zerg_Sunken_Colony`、`Zerg_Spore_Colony`、`Zerg_Greater_Spire`）。
    - `hasIdleProducerFor()` / `tryTrain()` 对 `Zerg_Larva` 改用 `u->morph()`，并支持 `Zerg_Lurker` / `Zerg_Guardian` / `Zerg_Devourer` 单位变形（人口校验按差值计算）。
  - **神族合体与自动补弹药**：
    - `hasIdleProducerFor()` / `tryTrain()` 支持 `Protoss_Archon` / `Protoss_Dark_Archon` 双圣堂合体（`Archon_Warp` / `Dark_Archon_Meld`）。
    - `manageSpecialUnits` 每 12 帧后台自动为航母补小飞机（4/8）、为金甲虫补炮弹（5/10）。
  - **人族轻量微操**：研究完后枪兵/火蝠交战自动打针（HP ≥ 25），坦克遇敌 4–11.5 格自动架起、推进且 13 格内无敌情自动收起，`issueArmyOrder` 跳过已架起坦克防止误拉。
- 气矿双通道、100矿预留、补农民间隔与2BB方案调整（2026-12-23 第十八轮）：
  - **`ensureGas` 双通道并行**：`evalProd` 内直接处理 `ensureGas`，不再因 `total < target` 提前 `return` 而跳过已完工气矿的农民分配；同时 `findGeyserTileForBuild` 支持搜索任意已完成基地 16 格内的气矿。
  - **8 农民后 100 水晶余量**：当 `workers >= 8` 且 `ChBuild` 或 `ChResearch` 有待执行需求时，`ChTrain` 至少预留 100 水晶，防止高消耗建筑/科技被廉价枪兵抢光矿。
  - **补农民 0.5s 间隔**：`lastWorkerTrainFrame_` 记录上次训农民帧号，间隔 < 12 帧（0.5s）时暂停发新的农民需求，让兵营/重工/建筑有喘息窗口。
  - **`plans/coop_terran.json` 调整**：3BB → 2BB 降低前期水晶压力；顶层 `ensureGas(refineries=1, workers=3, when workers>=8)` 全模式持续采气（二矿完工后再补第 2 座气矿）；医疗兵与坦克按气量条件排在枪兵之前避免被纯枪兵饿死。
- 科技前置受益单位校验、急补人口锁与去掉100矿预留（2026-12-23 第十九轮）：
  - **科技前置单位检查**：`evalLeaf(research)` 检查 `TechType::whatUses()` / `UpgradeType::whatUses()`，至少存在 1 个己方已完成受益单位（含等效变形形态，如 `Tank_Mode/Siege_Mode`）才发起研究/升级，避免钱提前花在空科技上（例如 `Lurker_Aspect` 的 `whatUses()` 为 `Zerg_Hydralisk`，不会死锁）。
  - **人口余量 ≤ 2 优先锁**：当 `supplyTotal < 200` 且 `supplyLeft <= 2`（1× 真实人口）且尚无在建/在训人口建筑/领主时，`Executor::tick` 暂缓其余所有消耗水晶的通道（`ChResearch` / 非补人口 `ChBuild` / `ChExpand` / 非领主 `ChTrain`），补人口一开工立刻恢复。
  - **移除 100 水晶通用预留**：按实机反馈去掉 `trainReserveM >= 100` 通用预留，恢复前期经济与出兵节奏；仅保留精准的 `ensureSupply` 与可立即启动研究的预留。
  - **实时快照与 WPF 侧边态势窗（`configurator/HudWindow`）**：`state.json` 改为 ~1s 原子落盘（含 `aiName`）、`blackbox.json` 改为 ~2s 原子落盘；配置器新增独立无边框侧边态势窗，首次打开单次贴靠星际右侧且不跟随游戏窗口拖动。
- 修复农民 `getTrainingQueue()` 污染建筑计数及攻防升级误判农民（2026-12-24 第二十轮）：
  - **根本原因**：星际 1.16.1 / BWAPI 4.4.0 中，`Terran_SCV` 被下达建造指令后，其内部 `buildQueue`（由 `getTrainingQueue()` 暴露）会残留建筑类型，即便建造失败/取消也不清零。`sample()` 此前无条件遍历所有己方单位的 `getTrainingQueue()` 并计入 `allCount`，导致一次建造取消后 `Supply_Depot` / `Refinery` / `Command_Center` 被永久多计为 `allCount > doneCount`，进而永久锁死 `ensureSupply` / `ensureGas`（同时也解释了上一局 `Refinery=2` 却 `gas=0`、`gasWorkers=0` 以及本局 `diag: ensureGas sees total=2 done=0`）。
  - **修复**：`sample()` 仅在 `t.isBuilding() && u->isCompleted() && u->isTraining()` 时统计 `getTrainingQueue()` 且过滤掉 `!it->isBuilding()`。
  - **受益单位校验修正**：`Terran_Infantry_Armor` 等攻防升级的 `whatUses()` 包含农民（`Terran_SCV`），导致 0 兵力时即抢跑升级；`evalLeaf(research)` 在 `whatUses()` 存在非农民单位时自动忽略农民。
- 进攻防抖、受袭果断防守、1BB后开气与2BB速双科技（2026-12-25 第二十一轮）：
  - **进攻防抖（`issueCombatMove`）**：不再每 12 帧对全部单位无条件重发 `attack()`；跳过正在开火（`isAttackFrame`/`isStartingAttack`）、正在交战且目标仍在附近（`isAttacking`/`AttackUnit`）、正在治疗（`MedicHeal`）以及已在向同区域 `AttackMove`/`HealMove`（误差 ≤ 5 格）的单位，消除开火抖动与医疗兵打断。
  - **主矿受袭果断出兵与防拉扯**：
    - `defend` 模式下切换通道顺序为 `ChWorker → ChTrain → ChBuild → ChResearch`（仅保留补人口锁），暂缓 `ChExpand` 并清空非补人口的建筑/研究资源预留，保证家里挨打时所有矿立刻爆兵（方案 `defend` 分支同步加入坦克生产）。
    - `sample()` 记录 `lastDamagedSelfPos` 与所有己方基地 `ownDepotPos`，将盟友受袭与己方受袭分离（`threatLevel=3` 仅限己方主/分矿遇险）；`defend` 引入 5 秒（120 帧）接敌锚点滞回 `defendAnchor_`，敌军短暂进迷雾或越界时不再立刻拉回集结点。
  - **1BB 后开气 + 2BB 稳经济后学院/重工并行**：`plans/coop_terran.json` 调整 `ensureGas` 条件为 `ownCountAtLeast(Terran_Barracks, 1, includePending=true)`；`workers >= 11` 且 2BB 落地后将 `Academy` 与 `Factory`（+ `Machine_Shop`）紧邻排在 `Engineering_Bay` 之前；非 `defend` 且 `workers >= 10` 时，`Executor::tick` 为当前就绪的 `ChBuild` 建筑精准预留矿/气并优先于 `ChResearch`，避免枪兵/医疗兵/科技抢走重工 200 矿 100 气。
- 建筑自动维修、陆地步行+安全位选矿、动态饱和农民数与开局4矿分流（2026-12-25 第二十二轮）：
  - **人族建筑自动维修（`repairDamagedBuildings`）**：每 12 帧扫描己方受损已完成建筑，优先维修地堡/基地/防空或血量 < 50% 建筑（派 2 SCV，轻伤派 1 SCV），总维修农民上限 `min(4, max(1, workers/3))`，不抢建造或采气农民。
  - **陆地真实步行距离 + 安全位分矿选址**：开局一次性以 4 邻接共享微格边可通行性 BFS 计算主基地到全图的真实陆地步行距离 `groundDistFromMain_`（严格跨不过河流/悬崖，兼容窄坡与桥梁）；`refreshExpansionSites` 收集全部可达起始点与矿群（至少 4 粒矿），过滤不可达点并按 `陆地距离 + 敌侧安全惩罚 + 敌军占点惩罚 - 气矿加分` 综合排序取前 4。
  - **动态基地饱和农民数**：`sample()` 实时统计己方已完成基地周边有效水晶数（`localMineralPatches`）与气矿数（`localGeysers`），计算 `optimalWorkers = min(66, 2*水晶 + 3*气矿)` 并写入 `state.json`；`trainWorker.target <= 0` 时自动采用 `optimalWorkers`（正数目标也会以此为上限防过饱和），`plans/coop_terran.json` 已切换为 `target: 0`。
  - **开局 4 农民散开采矿与均衡分流**：`manageWorkers()` 统计每粒水晶已分配农民数并按「低负载优先、再按距离」分配且循环内立即递增计数，开局第 0 帧 4 个农民立即分散至 4 粒不同水晶，后续补农民平滑填满至每矿 2 农。
  - **雷达站（Comsat）与自动撒雷达（`Scanner_Sweep`）**：`plans/coop_terran.json` 在学院完工后补第 1 座 `Terran_Comsat_Station`，二矿完工后补第 2 座；附属建筑因母建筑忙于训兵时缩短重试间隔至 6 帧（避开被 12 帧训农民抢占），遇 `Unbuildable_Location` 走冷却防止堵通道；`manageSpecialUnits` 发现部队 14 格或基地 16 格内存在未显形隐身/潜地单位且雷达能量 ≥ 50 时自动施放 `Scanner_Sweep`（4 秒全局节流）。
- 三族策略工厂重构（`IRaceStrategy` + `RaceStrategyFactory`，2026-12-25 第二十三轮）：
  - 新增 `IRaceStrategy.h`、`RaceStrategyFactory.h/.cpp`（`createStrategyFromRace("terran"|"zerg"|"protoss" / BWAPI::Race)`）与公共选址工具 `PlacementUtil.h`，`Runtime::onStart()` 按己方种族一次性实例化策略对象；`Runtime` 与 `Executor` 剥离全部种族 `if/else` 分支。
  - **`TerranStrategy.h/.cpp`**：无损承接人族 SimCity 集群选址、附属建筑建/快重试、残楼续建、自动维修、自动撒雷达、枪兵打针、坦克架起/收起、60 人口后双补给站并发。
  - **`ZergStrategy.h/.cpp`**：菌毯感知紧凑选址（遍历全部己方基地/二本/三本）、幼虫防饥饿门控（`allowWorkerTrain`，防止工蜂永久抢死战斗兵）、36 人口后双领主并发、虫族建筑与单位 Morph、地刺自动潜地/起身、领主随军反隐与残血回撤。
  - **`ProtossStrategy.h/.cpp`**：水晶电网感知选址（水晶塔优先开阔地并保持 5–7 格间距，耗电建筑围绕全部已完成水晶塔并检查 `hasPower`）、双圣堂合体（白球/黑球）、航母小飞机与金甲炮弹自动补充、OB 随军反隐、电兵心灵风暴（对 3+ 敌军集群自动释放）。
- 空军威胁感知、科学球微操与人族 3BB+3VF+1VS / SK 对空分支（2026-12-25 第二十四轮）：
  - **新增条件积木 `enemyAirSupplyAtLeast`**：同步写入 `contract/plan.schema.json`、`contract/blocks.json`、`editor/src/components/CondEditor.tsx`（及 `Irradiate` 枚举）与 `Runtime`；`sample()` 统计敌方空中威胁单位人口（排除领主/侦测器/小飞机/茧）并维护粘性峰值 `enemyAirSupplyPeak`（写入 `state.json` 的 `enemyAirSupply`），避免空军骚扰退入迷雾时反复切回导致抖动。
  - **侦测器保护与科学球微操**：`issueCombatMove` 跳过无武器空中反隐单位（`Terran_Science_Vessel`、`Protoss_Observer`）；`TerranStrategy::microSpecialUnits` 每 24 帧调度科学球随军/追查隐形单位，每 36 帧自动对敌方生物单位施放 `Irradiate`（优先飞龙/地刺/守护者/雷兽/蝎子/电兵）或对受袭关键友军（坦克/护士/科学球/机器人）施放 `Defensive_Matrix`。
  - **`plans/coop_terran.json` 升级**：标准运营线为 `2BB → 1VF+学院 → 3BB → 2矿 → 3VF+1VS (+控制塔/VA/科学设施)`；新增顶层 `enemyAirSupplyAtLeast(2)` 响应式 SK 对空分支（防空 + 1VS + 并行 2VS/+1VF+VA -> 3BB+3VF+2VS+VA + 科学球/女武神/机器人）。
  - **敌方种族感知 `enemyRaceIs` 与 EMP 自动微操**：新增 `enemyRaceIs(Terran|Protoss|Zerg)` 条件积木（含随机种族侦察识别，输出 `state.json` 的 `enemyRaces`）及 `EMP_Shockwave` 科技枚举；`TerranStrategy::microSpecialUnits` 优先对 8 格内敌方施法者/护盾集群施放 `EMP_Shockwave`（`score >= 160`），其次 `Irradiate` / `Defensive_Matrix`；`plans/coop_terran.json` 在侦测到敌对神族时将 `EMP_Shockwave` 研究排在 `Irradiate` 之前。
- 附属生产者精准匹配、雷车甩尾布雷与 3:1 雷车坦克配比（2026-12-25 第二十五轮）：
  - **附属建筑生产者匹配**：`Runtime::hasIdleProducerFor` 校验 `requiredUnits()` 中的附属建筑（如车间/控制塔），防止空重工/空星港误判为可造坦克/科学球卡死 `ChTrain`；`Executor::cpp` 的 `tryTrain` 在无需附属建筑时优先调度空重工/空星港（留有车间的重工专职造坦克）。
  - **4 帧微操节奏与雷车甩尾布雷**：`microSpecialUnits` 调至每 4 帧执行；`issueCombatMove` 在雷车布雷或 8 格内有地面敌军时交由 `TerranStrategy` 接管；`TerranStrategy` 对雷车实现冷却=0 秒回头开火、冷却中向后方（混合 25% 回基地/坦克方向）拉扯甩尾，并在敌军 2.5–6.5 格且周围 3.5 格无友军非雷车单位/建筑时安全前压布设蜘蛛雷。
  - **`plans/coop_terran.json` 编制**：对虫族/神族启用 `雷车:坦克 = 3:1`（`9..18` 雷车 / `3..6` 坦克），研究 `Ion_Thrusters` 与 `Spider_Mines`；探测到空中威胁时配置与坦克同数量级（`3..6`）的歌利亚对空。
- 三档手速模式（`ApmLimiter`）、`runtime-config.json` 热重载与 12 单位框选批指令（2026-12-25 第二十六轮）：
  - **模式预设与配置热重载**：支持 `normal`（常规 300 APM）、`pro`（职业 550 APM，默认）、`berserk`（狂暴无限制，`apmCap=0`）；配置器切换模式时原子写入 `bwapi-data/AI/runtime-config.json`（`{"apmMode":"pro","apmCap":550}`），`Runtime` 启动及每次 `tickPlan`（约 0.5s）按 mtime 自动热重载。
  - **滑窗 + 令牌桶双层限流与优先级分级**：60 秒（1440 帧）滑动窗口确保长期真实 APM 不越限，令牌桶平滑突发；`ApmPriority::Critical`（建造/训练/采气/研究/关键技能如 EMP/辐射/防护网/扫隐/埋雷/打针/心灵风暴/虫族变形）> `Standard`（补矿/维修/续建/大部队移动/坦克架起/探测随军）> `Micro`（雷车高频甩尾）。手速吃紧时先降频微操，绝不卡死运营。
  - **12 单位 `BWAPI::Unitset` 批指令**：`Executor::issueBatchedCombatMove` 按星际 1 真实编队上限每 12 个战斗单位合并为一次 `Unitset::attack` / `Unitset::move`，大幅节省团战 APM。
  - **局内聊天指令与状态输出**：公屏支持 `apm`（查询）、`apm normal`、`apm pro`、`apm berserk`（或 `unlimit`/`0`）、`apm <60..5000>`；`state.json` 新增 `apmMode / apmCap / apm / bwapiApm / apmDropped / apmDroppedTotal`，`MainWindow` 与 `HudWindow` 实时展示。
- 编辑器入口、建造工人分级与生化配比优化（2026-12-25 第二十七轮）：
  - **配置器编辑器入口**：`MainWindow` 新增「可视化编辑器」按钮（检测 `localhost:5173` 在线直接开浏览器，否则拉起 `tools/start-editor.ps1` 并自动打开）。
  - **建造工人选择分级（`tryBuildStructure`）**：跳过维修中农民，按 `空闲空手 (0) > 非采气空手（走矿优先于正挖矿）(100000) > 背矿非采气 (300000) > 采气空手 (500000) > 背气 (700000)` 分层选最近工人，减少采气中断与丢矿。
  - **`plans/coop_terran.json` 护士/火兵规则**：所有分支（`defend` / `attack+assist` / `develop`）的 `Terran_Medic` 均须学院完成且已完成 `Terran_Marine >= 7` 后再造；对敌方 `Zerg` 时紧随护士配置同数量的 `Terran_Firebat`。
- 在途建造资金托管与二矿探路防自堵（2026-12-25 第二十八轮）：
  - **在途建造资金托管（`Runtime::pendingBuildCost`）**：星际 1 在农民抵达工地落基前不会扣钱，此前分矿农民走路途中 400 矿被 `ChBuild`/`ChTrain`/`ChResearch` 花掉导致到点取消开矿（同时引发中期 VF/BB/VS 连环取消）。现 `tryBuildStructure`、`tryTrain`、`tryResearch` 与 `ZergStrategy::tryTrainSpecial` 统一扣除尚未落基的在途建造矿气（`< 6` 农民时仍不阻塞紧急补农民）。
  - **二矿全占地视野检查与外围探路**：改为检查完整 `w×h` 占地格是否全部 `isExplored`，未全开时把探路农民派到分矿中心朝主矿偏移 4 格的外围（用 7 格视野照亮全地块且不踩在基地落点上）；`pendingBuilds_` 取消日志同步输出原因（`worker_dead`/`timeout`/`switched_build`/`order_dropped`）及当前存款/所需矿气。
- 双编队波次增援、副矿/隘口驻防与高地集群推进（2026-12-25 第二十九轮）：
  - **反添油双编队（`strikeSquadIds_` vs `reserveUnits`）**：后方新造单位默认归入预备队驻守副矿外围或主矿高地隘口（`computeHomeGuardPos`），不再逐个穿过全图送死；仅在突击队尚在守卫点 16 格内，或预备队攒够完整增援波次（`>= 12` 人口，175+ 人口后期 `>= 8`）时整波并入突击队；突击队战损至 `< 5` 人口时自动撤回守卫点重组。
  - **高地迂回集群与决战集结（`StrikePhase`）**：远距离转移（`> 20` 格）按 14 格步长结合侧翼偏移（`strikeFlankSign_` 每波交替）挑选高地路径点推进；行军队形拉长或接敌 12–22 格前自动在高地 `Rally` 集结（硬超时 5–6s、冷却 12–15s，13 格内遇敌立即切 `Assault` 开打）；家里受袭时若预备队足以独自化解骚扰，前线突击队继续稳守高地不盲目回拉。
  - **状态输出与随军反隐对齐**：`sample()` 在突击队存活 ≥ 3 单位时以突击队重心作为 `armyCenter`（确保科学球/OB/领主跟随前线主战群）；`state.json` 新增 `strikePhase / strikeSupply / reserveSupply`。
- 双研究并行、开局 7/10 农双弧探路与人族 4BB+5VF / 2:1:1 机械化（2026-12-26 第三十轮）：
  - **空闲研究建筑检查（`hasIdleResearchBuilding`）**：`evalLeaf("research")` 改为校验存在空闲且未在研究的已完成母建筑，双工程湾（BE）与双军械库（VA）可真正并行攻防升级，且不会因单建筑忙碌饿死 `ChResearch`。
  - **开局农民探路（`manageOpeningScouts`）**：7 农民派出 1 号探路农沿地图中心极角顺时针巡查未探起始点；`> 6` 人图在 10 农民时再派 2 号探路农逆时针扫描另一半地图。发现敌方建筑后锁定 `confirmedEnemyBase_` 并自动召回农民采矿（残血 HP ≤ 25 亦自动回撤），探路期间由 `isWorkerReserved` 保护不被建造/采矿抢占。
  - **`plans/coop_terran.json` 升级**：双 `Terran_Engineering_Bay` 与双 `Terran_Armory`；`3VF`（1 车间，精确 1:2）后补 `4BB`、`4VF`、`5VF` 并于 `5VF` 后补第 2 座车间（2:3）；优先研究 `Tank_Siege_Mode` 与 `Spider_Mines`；2VF 起混出 `2 坦克 + 4 雷车 + 2 歌利亚`，全编 `雷车:坦克:歌利亚 = 2:1:1`（`8..16 / 4..8 / 4..8`）。
  - **首兵营瞬时出枪兵**：`Executor::tick` 在基础兵营完工且 `armySupply < 4` 时不让非补人口建筑/研究预留卡住战斗单位训练；方案在 1BB 后紧跟 `trainUnit: Terran_Marine (count=4)` 并将发育线 `Terran_Engineering_Bay` 门控在学院之后（避免 10 农抢资源）。
- 二矿攒钱预留与 1VF→2矿→2VF 节奏（2026-12-26 第三十一轮）：
  - **`ChExpand` 主动预留矿石**：`evalLeaf("expand")` 只要存在可用 `expansionSites` 即发出需求（不再要求提前凑满 400 矿）；`Executor::tick` 在非 `defend`、非急补人口、且 `armySupply >= 6` 时把 `ChExpand` 排在非补人口 `ChBuild` 之前并预留 `expandReserveM`（暂停其余非补人口建筑/研究/训练抢矿，直至 400 矿派出开矿农民）。
  - **`plans/coop_terran.json`**：将 `expand (targetCount=2)` 移至 `1VF`（+ 车间/雷达）之后、`3BB`/`2VF` 之前，严格实现 `1VF → 2矿 → 2VF`。
  - **前期 3 雷车优先 + 枪兵:护士 3:1 + 火兵 ≤ 4**：三个分支先出 `3` 辆雷车再混出坦克（`3 雷车 → 2 坦克 → 6 雷车 → 2 歌利亚 → 2:1:1`）；兵营改为 `3:1` 阶梯（`7 枪兵→2 护士→12 枪兵→4 护士→16 枪兵→满编护士`），对虫族火兵严格封顶 **`≤ 4` 个**（仅用于烧狗）。
- 集群相邻建筑防多农民扎堆抢造（2026-12-26 第三十二轮）：
  - **根本原因**：`sample()` 与 `pendingBuildCost()` 此前用 `tileDist(u, pb.tile) <= 3.0` 判定新预留建筑是否已落基；人族贴边集群的兵营（4×3，纵向间距恰好 3.0）或补给站（3×2，间距 2.0/3.0）会误认相邻未完工母体为新建筑，当场抹掉 `PendingBuild` 导致每 0.5 秒又派一个农民去同坐标（如 8 个 SCV 同时扑向 `(113,64)`）。
  - **修复**：`sample()` 的 `started`/`switched_build` 与 `pendingBuildCost()` 全部改为**精确格坐标匹配（`== pb.tile` / `!= pb.tile`）**；`tryBuildStructure()` 另加 `PlaceBuilding` 重复派工拦截守卫（已有农民正在前往同类型同格时直接返回 `false`）。
- 分矿同高地无悬崖校验与避让盟友占矿（2026-12-26 第三十三轮）：
  - **同高地直通校验（`isSameElevationLineClear`）**：检查基地四角与资源格海拔一致、且连线中间格均同海拔可行走（无悬崖/坡口落差）；`refreshExpansionSites()` 与 `sample()` 仅统计同高地无悬崖可达的矿与气矿，彻底杜绝隔着悬崖拍基地却采不到矿。
  - **避让盟友与他方占矿**：`refreshExpansionSites()` 过滤距任意他方基地或盟友建筑 `< 12` 格（或有 `≥ 2` 盟友农民在 10 格内采矿）的矿点；`tryBuildStructure()` 在分矿探开视野后落基前再做一次实时复核，发现已被盟友抢先占领立即拉黑并切换下一候选矿点。
- 三矿运作→8VF+3VS、紧凑防卡重工布局、隘口地堡/非边缘防空埋雷与 150+ 科技球/隐飞偷宿主（2026-12-26 第三十四轮）：
  - **新条件积木 `operationalBasesAtLeast`**：统计已完成且同高地 14 格内有 `≥ minWorkers`（默认 10）名农民运作的己方基地数（同步导出 `state.json` 的 `baseWorkers` 数组）；配合 `Executor::tryTrain` 优先在最少农民基地造农民、及 `manageWorkers` 每 3 秒自动调拨过饱和主矿农民支援新分矿。
  - **5VF 后下 3 矿 → 3 矿运作好补 8VF+3VS**：`plans/coop_terran.json` 在 `5VF` 后触发 `expand(targetCount=3)`，待 3 座基地均 ≥ 10 农民运作后扩展至 `8VF`（3 车间）、`3VS`（2 控制塔）、3 雷达与 3 气矿，并把机械化兵力上限提升至 `雷车 16..24 / 坦克 8..12 / 歌利亚 8..12`。
  - **VF/VS 紧凑列排 + 防 addon 卡出生口**：`TerranStrategy::findBuildTile` 允许 VF/VS 纵向紧贴排成最多 4 座一列，并优先两列间留出 2 格出口走廊；所有 `Terran_Factory` 强制保护左侧 2 格出生通道与右侧 2 格附属建筑位不被他楼/资源/悬崖遮挡（紧角落退让检查底部 2 格通道），`overlapsPending` 同步预留 addon 宽度。
  - **隘口/桥梁/高地坡地堡与非边缘防空/埋雷**：`findBunkerTile` 基于可行走边界 BFS（`canWalkEdge`）沿基地出路精确锁定真实可行走坡口（过滤悬崖死墙）或窄桥/隘口（`width <= 7`），并在坡口/隘口己方侧 `2.0..6.5` 格处落子（每矿最多 2 座，优先前线/分矿），`manageBunkers` 自动调入附近步兵驻防；`findTurretTile` 按各矿数量均衡布置并避开地图边缘死角、贴近矿线覆盖空投通道；`manageBasePerimeterMines` 在非边缘外围为每矿维持最多 3 颗防空投蜘蛛雷。
  - **大后期（150+ 人口）科技球与对虫族隐飞偷宿主**：150 人口起保持 `7..9` 科技球（配 `Titan_Reactor`、散阵跟随、双施法节流与去重目标）；若敌方含虫族，额外爆 `6` 隐飞（配 `Cloaking_Field`/`Apollo_Reactor`），`microWraiths` 独立接管编队隐身、避自杀蝠、集火孤立宿主并巡航敌侧矿区与边缘；地面军令自动剔除驻堡步兵与对虫族隐飞。
- 步坦协同、U-238 射程与气矿农民动态转采水晶（2026-12-26 第三十五轮）：
  - **气矿→水晶动态弹性调拨（`effectiveGasWorkerCap` + `manageWorkers`）**：矿工 `< 5` 或爆气缺矿（如 `>= 550g 且 < 300m`）时自动把气矿农民调回采水晶，气矿枯竭且 `>= 200g` 时立即撤离，绝不死守 `9m / 1868g`；枯竭分矿全部残留矿工亦自动迁往活矿。
  - **紧急防守不卡廉价步兵**：`evalLeaf("trainUnit")` 在 `defend` 且 `armySupply < 12` 时跳过买不起的高价单位（`>= 100m`），避免坦克卡死空闲兵营出枪兵/护士；`plans/coop_terran.json` 三个分支全面改为**生化-机械交错生产**（`8 枪兵 → 2 护士 → 2 火兵(vsZ) → 3 雷车 → 2 坦克 → 12 枪兵 → 4 护士 → 4 坦克 → 6 雷车 → 2 歌利亚 → 满编步坦`），并在 `defend` 加 `trainWorker(target=8)` 经济底线、在 `develop` 的 `Stim_Packs` 后紧跟研究 `U_238_Shells`。
  - **步坦协同微操（`TerranStrategy::microSpecialUnits`）**：坦克仅对可见**地面**单位架起（不再为过路宿主原地架死），被近战贴脸且无中距目标时自动收炮反击；己方步兵自动护坦清近身狗/叉（每次最多 4 单位），空闲医疗兵紧跟最近步兵。
- 3BB+2VF 资源紧张期优先保兵力、双矿经济好转后再扩建科技/工厂（2026-12-26 第三十六轮）：
  - **执行器部队优先调度（`Executor::tick`）**：当已有 `≥ 3` 座产兵建筑且（`armySupply < 28` 或可用矿 `< 350`）时进入 `armyPriorityMode`：切换为 `ChWorker → ChTrain → ChResearch → ChExpand → ChBuild`，暂停非必要科技/产兵建筑（除补人口、气矿、地堡、已侦察空军时的防空塔）的矿气预留，且仅在留足 `120m`（`< 22` 兵力）或 `60m` 缓冲后才允许铺设；二矿预留门槛提到 `armySupply >= 8`，三矿提到 `>= 28`；研究矿石仅在兵力 `≥ 14` 或矿 `≥ 220` 时预留。
  - **方案分阶段经济/兵力门控（`plans/coop_terran.json`）**：`3BB` 门控 `army ≥ 6`、`2VF` 门控 `army ≥ 10`、`2地堡/1BE` 门控 `army ≥ 14`、`3VF/1VS/控制塔/1VA` 门控 `army ≥ 20`、`SciFac/4BB/4VF/5VF/2车间/2BE/2VA` 门控 `双矿各 10 农运作 + army ≥ 26`、`三矿` 门控 `army ≥ 28`（应急对空 `enemyAirSupplyAtLeast: 2` 分支不受限制）。
- 单气矿 3 人上限、雷车积极埋雷、分矿防务城建与基地最优点位（2026-12-26 第三十七轮）：
  - **单气矿精确分配与防扎堆（`tryAssignGas` + `manageWorkers`）**：按每座 `Refinery` 独立统计采气人数（严格 `≤ 3` 人），派工仅向未满气矿调取最近农民；发现某座气矿超员（`> 3`）立即转派空缺气矿或退回采水晶，彻底杜绝二矿农民扎堆挤爆主矿气矿。
  - **分矿最优点位居中搜索（`Runtime::refreshExpansionSites`）**：收集同海拔水晶与气矿簇并枚举质心周围 `17×17` 候选格，综合最大化覆盖矿数/气数与右侧 `2×2` 雷达位可用性、最小化往返矿气距离，杜绝分矿拍偏。
  - **雷车全场景积极埋雷（`TerranStrategy`）**：战斗雷冷却 `24→8` 帧、范围扩至 `2.0..8.5` 格；基地外围雷冷却 `72→24` 帧、每矿上限 `3→5` 颗并放宽边缘距离；新增 `manageForwardMines()`（每 `16` 帧在前线/守卫点控图埋雷）。
  - **分矿雷达与碉堡/防空前置**：`Executor::tick` 将 `Terran_Comsat_Station` 与各矿前 `2` 座 `Terran_Missile_Turret` 纳入 `buildIsEssential`，附属建筑快重试 `6→1` 帧抢占造农间隙；`findBunkerTile` 放宽桥宽至 `9` 并为无坡口分矿提供朝敌 `7` 格兜底；`findTurretTile` 优先补齐分矿且放宽边缘至 `≥ 4` 格；`plans/coop_terran.json` 将 `2雷达`、`2..4地堡`、`1BE+2/4/6防空` 全部提前至 `3VF/VS/4BB/5VF` 之前。
- 雷车留雷机动部署与有的放矢布雷（2026-12-26 第三十八轮）：
  - **家里外围雷（`manageBasePerimeterMines`）**：仅从 `≥ 2` 颗雷的空闲雷车抽调并强烈优先满 `3` 颗雷的新雷车（家里埋 1 颗、带 2 颗出门），每矿上限回调至 `4` 颗，并加权坡口/窄地形方向。
  - **前线控图雷（`manageForwardMines`）**：要求雷车 `≥ 2` 颗雷（恒留最后 `1` 颗给实战交战使用，战斗雷仍可全打光），雷距放宽至 `5.5` 格，且仅在**隘口/桥梁/坡口、守卫/集结点、或敌侧可封分矿矿区**埋雷，杜绝空地浪费。
- 职业级农民路径迟滞阻挡（2026-12-26 第三十九轮）：
  - **应急民兵调度（`manageEmergencyWorkerDefense` + `militiaWorkerIds_`）**：当敌方地面部队逼近已完成基地 `16` 格且本地守军不足时，按威胁程度动态拉起本地健康矿工的 **`1/3`**（中度）或 **`1/2`**（重度）；由 `isWorkerReserved()` 锁定防止被建造/采矿抢走。
  - **路径卡位 + 包夹 + 穿矿逃生**：农民优先插位至敌军（优先狂热者/小狗/隐刀/火兵等近战）与己方远程/地堡之间 `1.25` 格处迟滞走位，卡到位后冷却 `0` 时顺手攻击包夹、冷却期间回踩卡位点；血量 `≤ 20` 立刻点矿穿碰撞逃生，解围后全员自动回矿。
- 分矿在建期提前爆农与落成瞬时转矿（2026-12-26 第四十轮）：
  - **在建分矿预留农民预算（`Runtime::sample`）**：每有 1 座在建或已派工在途的分矿基地，`optimalWorkers` 自动增加 `+10`（仍封顶 `66`），让主矿趁分矿建造的 75 秒内提前不停造农。
  - **分矿落成瞬时分片转矿（`manageWorkers` Phase A/B）**：新分矿完工且矿工不足 `min(8, liveMinerals)` 时，每秒从富裕主矿（保留 `>= max(10, liveMinerals + 4)` 矿工）批量调拨最多 `4` 名空手富余农民，自动分散指派至分矿不同晶簇（不再全挤 1 粒矿）；日常过饱和/采空迁矿保持每 3 秒 1 名。
- 每矿独立归属计数、地堡配对防空反隐与防务密度升级（2026-12-26 第四十一轮）：
  - **最近基地唯一归属（`findBunkerTile` / `findTurretTile`）**：每座地堡/防空塔只归属最近的已完成基地，修复主矿与二矿距离较近时互相把对方地堡/防空重复算入上限导致二矿 0 地堡的问题；防空优先为尚无反隐覆盖的地堡配对（`+18`），搜索半径扩至 `12.5` 格、塔距收紧至 `4.2` 格。
  - **防务配额翻密**：`plans/coop_terran.json` 提升为**每矿 2 地堡（`1/3/4/6`）+ 每矿 3 防空（`3/6/9`）**，`Executor::tick` 的 `turretNeedForBases` 同步提高至 `completedDepots * 3`。
- 稳双矿大军压境与以退为进弹性防御（2026-12-26 第四十二轮）：
  - **收紧出击门槛与留守二矿**：`plans/coop_terran.json` 出击要求 `≥ 360s` + （**双矿各 `≥ 10` 农运作** 或 `≥ 600s`）+ **`32..52` 战斗人口**（默认 `aggression=30` 约 `38` 人口）；`issueArmyOrder` 发兵时保留 `~6` 人口（优先 1 坦克 + 近处枪兵/雷车）作为二矿机动守军。
  - **以退为进弹性防御（`StrikePhase::Retreat`）**：前线突击队局部兵力明显劣势（`敌 >= 8 且 敌 > 友(含盟友) * 1.35`）时，沿高地步退回防至最近地堡/雷区/守卫点并汇合增援（3s 迟滞防抖）；家里防守严重劣势（`> 1.4x`）时主动退守地堡后 `3` 格（无地堡且 `> 1.85x` 则退守主矿高地坡）；撤退期间前线坦克若敌近至 `7` 格内自动收炮后撤、雷车继续甩尾埋雷迟滞。
- 聊天：`onSendText` 里 `reload`、`plan <name>`、`apm ...` 为命令；其余文本与 `onReceiveText`（来自自己或盟友）解析为 `playerOrder`（60 秒过期）——ASCII 关键词 `attack/go`、`defend/come back`、`follow`、`hold/stop`、`assist/help`，以及 GBK 编码的中文关键词（进攻/回来/防守/跟我/停/协防）。
- 日志：`bwapi-data/write/scai.log`（plan loaded、mode/order 变更、playerOrder、game end、player left）；`bwapi-data/write/plan-errors.log`（缺失/解析失败/未知积木，按 key 去重）。
- 默认部署会将三族合作方案复制到 `bwapi-data/AI/plans/`，并将 `bwapi-data/bwapi.ini` 的 `[ai] ai` 指向 `bwapi-data/AI/Mph.StarCraft1.AIProject.dll`（原值备份在 `bwapi-data/bwapi.ini.bak`）。

构建与部署命令（BuildTools 2022，Release|Win32）：

```powershell
powershell -ExecutionPolicy Bypass -File tools\build-core.ps1
powershell -ExecutionPolicy Bypass -File tools\deploy-core.ps1 -ClientDir "<StarCraft客户端目录>"
```

产物：`core\Release\Mph.StarCraft1.AIProject.dll`（导出 `gameInit` / `newAIModule`；依赖 KERNEL32 + `MSVCP140.dll` / `VCRUNTIME140.dll` / UCRT，运行库本机已具备）。

待游戏内实测验证项（P0）：
1. 建造与选址：建筑贴近基地/矿周边且不堵采矿走廊；不再出现 `Unit_Busy` 或刚派工即误判取消；`pendingBuilds_` 正常收敛。
2. 残楼续建：手动拉走或模拟打断 SCV 后，未完成建筑能由空闲/采矿 SCV 自动续建，不卡人口/不卡科技。
3. 科技与经济流程：SCV / Marine / 3 Barracks / Refinery + 采气 / Academy + `Stim_Packs` / Engineering Bay + `Terran_Infantry_Weapons` / 分矿扩张全链路跑通。
4. 军事与协作：`attack`（含无敌情扫图不振荡）、`defend`、`assist` 与聊天指令（`reload`、`plan <name>`、中文/英文玩家指令）。
5. 黑匣子观测：对局中实时产出 `state.json` / `blackbox.json` / `scai.log`，`plan-errors.log` 无异常报错，且 WPF `configurator/` 可正常读取展示。
