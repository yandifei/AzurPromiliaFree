# Global Extermination

> 灭杀小首领模块：已完成（0.19.36；0.24.0 全图小首领测试修复特殊变体过滤；0.24.1 第二次全量点位移正；0.24.2 环影猴单次传送；0.24.3 空路线跳过；0.24.4 挑战次数检查；0.24.5 TDEnemy.bossId/计时/启动；0.24.6 移除自动截断日志）
>
> 灭杀首领模块：已完成（0.23.8；用户于 2026-12-15 宣布正式完结）
>
> 每周首领模块：已完成（0.24.8；2026-12-15 实测柯瑞夏/阿玛尔蒂亚，CG 屏蔽、挑战次数扣减）

> 刷了7天蝴蝶，每天睡6小时起来就刷，至今都没有抓到过一只特殊的蝴蝶，蛋也没孵出过，既然你不给我只能选择此等末路。

（插件管理页的 About 文案受宿主 i18n 规则限制不能用中文句号，原句末尾的句号在 `locales/zh-CN.json` 里改成了逗号，正文保持原意。）

Cabbird 插件：循环清扫《蓝色星原：旅谣》的奇波刷新组。每张地图按“普通奇波 → 小首领 → 首领 → 每周首领”四阶段执行；0.41.2 普通阶段按 0.4.9 路径执行：45 点/120m 全部对象候选、8 倍 AOI、500ms/5s、无位置接管、无补漏、按界面开关决定击杀对象；特殊奇波一律不杀。0.40.x 的 AOI 半径、位置接管与存活组补漏研究保留在 docs 中。

> 当前完整功能、保护规则、阶段设计与待实现项见 [功能总览](docs/功能总览.md)。

- 插件 id：`yandifei.global-extermination`
- 作者：yandifei
- 当前版本：0.41.2
- 运行目录：`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\GlobalExtermination`
- 目标游戏：`ap`（Azur Promilia），`builds: ["ap-*"]`

## 功能

| 功能 | 说明 |
| --- | --- |
| 地图多选 | 「新芽山谷」「弗利斯城邦」两个勾选，默认只选新芽山谷；只扫选中的图，清完按选择顺序切图 |
| 路线单选 | 选项卡样式：「全图路线」每张图按 普通奇波 → 小首领 → 首领 → 每周首领 四个阶段执行；「蝴蝶/蝙蝠路线」只走小浮蝶/浮蝶/幻蝶/小夜蝠/夜蝠/影蝠的固定刷新点（`kind=f`），按主区域过滤到雾叶密林，到点后周围已加载的普通奇波全部灭杀 |
| 普通阶段 | 0.41.1 普通阶段按 0.4.9：AOI 点位遍历全部 FixedEnemies/RandomEnemies 对象、45 点/120m，AOI 8 倍封顶，500ms settle、空点 5 秒超时，无位置接管、无补漏、单遍；击杀按界面开关（小首领关闭时不打 Elite），每轮最近 16 目标、原始 maxHits、40 轮上限。0.40.x 的 AOI 半径 13 中心与存活组补漏研究保留在 docs 和源码中 |
| 全量灭除 | 进入 AOI 中心后枚举已加载实体，把所有合法实体交给 `native_aura::Strike`，没有击杀半径限制 |
| 首领处理 | 首领刷新点单独精确传送，`StoryManager.PlayStory` 前置屏蔽首领/每周剧情，再对首领实体 refine/连击；boss/小首领/每周首领默认全关；Chief kills 只计进入挑战后击杀的挑战首领 |
| 普通阶段 | 普通奇波阶段包含同名野外小首领，作为普通点聚簇清理；排除 b 点挑战首领，不计 Chief kills，即使小首领/首领/每周首领开关关闭也清理野外同名小首领；普通阶段结束恢复 AOI 倍率、AOI 区域和角色坐标 |
| 特殊排除 | 变体（`SpecialTypeParam` / `IsFlash` / `ColorfulId`）与保护物种（500220 星云伊欧、500313 绒心布里尼）在进入伤害管线前就被过滤 |
| 自动切图 | 通过 `ProxyManager.RequestTransfer` 切到选中地图；失败 120 秒后重试 |
| 刷新循环 | 首领类统一 60 秒；普通开启使用界面“刷新等待秒”（610 秒）；以本轮第一只击杀到最后一只击杀的跨度判断，跨度达到周期就立即下一轮，否则等到第一只击杀 + 周期 |
| 精确击杀数 | hook 游戏自己的死亡通知 `EntityManager.OnEntityDead`，只统计本插件打过的实体，一实体一次 |
| AOI 路线研究（0.41.1 普通阶段不执行） | 1 倍实测 52m、8 倍 447m、16 倍 829m、18 倍仍为 829m；0.40.2 曾用 min(56×倍率,829) 做 farthest-first 主路线并按面积折算 16 倍 13 中心、8 倍 45 中心，加 15 秒等待、位置接管和存活组补漏；实测 11m34s/385，未超越 0.4.9，详见 docs/普通阶段路线研究结案.md |
| AOI 加载倍率 | 整数输入 1–18（默认 6）；0.41.1 普通阶段实际取 `min(设置, 8)`，界面为 16 时日志显示实际 8 倍 |
| AOI 中心扫描（0.41.1 普通阶段不执行） | 0.40.x 主路线用 AOI 半径选中心，补漏按存活组选中心，每点移动本地 AOI 窗口并改写服务端位置，等 15 秒；首领阶段仍真实传送。0.41.1 普通阶段恢复 0.4.9 的 45 点/120m、500ms/5s，详见 docs/普通阶段路线研究结案.md |
| 特殊奇波保护 | 四个开关都经过同一套保护层：`Protected` 物种、变体（SpecialTypeParam/IsFlash/ColorfulId）在进入伤害前过滤；详见 docs/特殊奇波保护审计.md |
| 实验：快照创建实体 | 读取整图对象快照并尝试 `CreateEnemeyEntity` 实例化远处实体（采样验证，brief item 已能创建） |
| 配置持久化 | 全部设置走 `cabbird.config` + `ConfigSaveQueue`，schema v2 |

## 界面

顶部「开始循环 / 停止循环」；状态区显示阶段、地图、传送点进度、清扫阶段（聚簇/落单/路线点）、已清组数、累计击杀、扫描来源与数量、实体/目标数、切图状态、刷新倒计时。

设置区：

- 路线：全图路线 / 蝴蝶 蝙蝠路线（矩形选项卡，宿主 `button_selected`）
- 全图路线显示：普通奇波 / 小首领 / 首领 / 每周首领 开关、清扫地图、聚簇半径、boss 触发等待
- 蝴蝶/蝙蝠路线不显示任何击杀开关、聚簇半径与 boss 触发等待；该路线固定只灭杀普通奇波，不含 boss
- 参数：灭杀轮间隔 0.2–2 秒（默认 0.35）、单目标段数（默认 32）、刷新等待 60–900 秒（默认 610）、重扫间隔 5–120 秒（默认 10）；全图路线另有聚簇半径 40–200 米（默认 120）与 boss 触发等待 5–60 秒（默认 30）

## 数据来源

1. **运行时清单（主）**：`AzurWorld.get_MapMgr()` → `MapManager.GetMapStore()` → `MapStore.m_specialPets`，坐标用 `AzurWorld.get_WorldMapMgr()` → `WorldMapMgr.GetWorldMapCreatePos(objId)`。当前场景带坐标条目 ≥ 20 时使用。
2. **整图已创建敌人组（诊断/落点剔除）**：`AzurWorld.get_EnemyGroupMgr()` → `GetAllCreateEnemyGroupUnits()` 是整图已创建敌人组，不是 AOI 局部窗口；但创建有延迟，地图开局可能只有少量组。实测同一位置 1 倍/8 倍分别为 264/267 组、最远 1043m，说明它不受 AOI 半径限制。0.31.0 不用它做初始候选，只用它判断落点范围内哪些组还活着/已消失。
3. **静态点位表（普通阶段回退/小首领等）**：`assets/data/kibo_points.tsv`，场景 100/101 共 2032 行；全图路线只取固定刷新点 `f` 与首领刷新点 `b`，去掉野生漫游 `w` 和随机 `r`，4 米去重后再聚簇。
4. **MapService 对象（0.27.0 起，位置索引）**：`GetObjectsIdByType(FixedEnemies/RandomEnemies)` + `GetServerData(id)` + `GetWorldMapCreatePos(id)` 用来建立整图静态位置索引；`MapStore.m_specialPets` 实测为空，只保存稀有野外奇波展示，不用于普通阶段规划。

界面上的「来源」会显示本轮实际用的那条。0.1.0 修正了 0.0.0 把 `get_WorldMapMgr` 当成 store 管理器导致 `GetMapStore` 返回 null 的问题。

## 首领处理

- 0.0.0 直接对 boss 使用伤害管线，但 boss 需要靠近触发 CG 才进入战斗，实测击杀数为 0。
- 0.1.0 让 boss 刷新点永远单独成点精确传送；落地后等待 `bossWait` 秒，轮询 `GetAllMonsters`，boss 实体一旦出现就按普通目标连击（最多 120 轮）。若超时仍未出现，日志会打印 `boss encounter did not start` 和附近的 petId 列表；若出现了但 120 轮内没掉血，会打印 `took no damage`，便于下一步找绕过 CG 的入口。

## 构建

```powershell
$cmake = "A:\Microsoft Visual Studio\Microsoft Visual Studio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$sdk   = "B:\AzurPromiliaFree\docs\科技强国\Cabbird研究\Cabbird\.build\observer-sdk\lib\cmake\CabbirdSDK"

& $cmake -S "B:\AzurPromiliaFree\docs\科技强国\GlobalExtermination" `
         -B "B:\AzurPromiliaFree\docs\科技强国\GlobalExtermination\.build2" `
         -G "Visual Studio 18 2026" -A x64 -DCabbirdSDK_DIR="$sdk"
& $cmake --build "B:\AzurPromiliaFree\docs\科技强国\GlobalExtermination\.build2" --config RelWithDebInfo
```

产物：`.build2\package\GlobalExtermination\`（`plugin.dll` + `manifest.json` + `locales/` + `profile/` + `assets/`）。

离线校验：

```powershell
B:\AzurPromiliaFree\docs\科技强国\Cabbird研究\Cabbird\.build\windows-vs2026\RelWithDebInfo\cabbird-plugin.exe validate <包目录>
```

## 部署

把包内容复制到 `A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\GlobalExtermination\`，宿主会热重载。
新插件默认禁用，需要在插件列表里启用，或在 `config\plugin-enablement.json` 写入 `"yandifei.global-extermination": true`。

## 依赖的宿主服务

`cabbird.core`、`ui`、`window`、`localization`、`config`、`scheduler`、`json`、`profile`、`unity.il2cpp`(v2)、`unity.player`、`unity.player-teleport`、`unity.player-motion`（可选）、`cabbird.unity.method-hook`、`game-lifecycle`。

## 首领分类

`assets/data/boss_categories.json`：

- boss：巨刺凶鸟（按名字兜底，当前 pet 表没有它的 id）、角斗蜥 500042、铁鬃霸主 500231、森彩灵蝶 500185、怯影之翼 500360、炎鬃霸主 500814、雷冠牦 500082
- 小boss：其余 18 个首领刷新物种
- 每周boss：阿玛尔蒂亚 500364、柯瑞夏 500537
- 保护：星云伊欧 500220、绒心布里尼 500313
- 蝴蝶/蝙蝠路线物种：500043/500044/500045、500573/500574/500575（不含 500185、500360）

## 已知限制

- **`EnemyGroupManager` 是整图已创建组，不是 AOI 局部组**：1 倍/8 倍同位置实测为 264/267 组、最远 1043m，远超 56m AOI 窗口；不同位置最多 633/640 组、最远 1645m。它会随创建/服务器同步进度变化，地图开局可能只有 15 组；0.29/0.30 正是在开局用这个不完整清单过滤整图候选，导致“新芽山谷第一张图只有 1 个点”。0.31.0 已改用整图静态刷新组做初始候选。
- **AOI 实际半径**：0.32.11/0.33.0 探针按 `AOIItemBase.m_IsInRange` 和 `m_Dist2D` 测得 `OtherMonster` 1 倍约 55m、8 倍约 447m，符合 `GetCreateRange=56` 乘倍率；之前看到的 1.1–1.6km 是整图已创建组/已加载实体距离，不是 AOI 范围，不能用它扩大路线覆盖。
- **AOI 内目标是全量处理的**：0.30.0 起每轮提交指定 AOI 内全部通过过滤的目标，不再按玩家距离只选最近 4–7/8–12 个；只有连续 20 轮零击杀进展才结束该点。
- **“2 个点、10 秒全图”目前不成立**：8 倍 AOI 半径实测约 448m，路线点数由它决定；不能用整图 1.6km 数据收点。
- 0.0.0 实测 `MapStore` 取到 null；0.1.0 已改用 `get_MapMgr`，仍待游戏内确认。取不到时自动用静态点位表。
- 静态坐标来自数据导出，游戏版本更新后可能漂移；落地后以活体实体为准，扫不到就跳过，不会判死。
- 0.0.0 实测传送判定过严（要求落点等于目标 0.25 m 内），游戏落地校正会导致每个点被判定失败；0.1.0 改为只看 `result_code`，并记录落点偏差。
- boss 需要 CG/战斗状态才可伤害；0.1.0 采用「传送到刷新点 → 等 CG → 出现即连击」，若游戏实际需要额外确认页，仍需补 UI 应答。
- 击杀目标是 `Monster / KiBoMonster / KiBoBoss` 三类实体里 `petId > 0` 的个体，不按阵营过滤，避免漏掉被动奇波。
- 一轮完整全图清扫需要数十次传送（场景 100 约 55 个点、场景 101 约 77 个点），以分钟计；聚簇半径越大越快。

## 版本记录

| 版本 | 内容 |
| --- | --- |
| 0.0.0 | 首次实现：双数据源、三级清扫、特殊排除、首领开关、跨图、刷新循环、配置持久化、界面 |
| 0.1.0 | 地图多选（默认新芽山谷）、蝴蝶/蝙蝠路线、每图独立三级清扫的阶段显示、boss 触发等待与连击、修复 MapStore 管理器取错、修复传送落点判定过严、补诊断日志 |
| 0.1.1 | 蝴蝶/蝙蝠路线改为到点全灭并按主区域过滤到雾叶密林、路线选择改成矩形选项卡、路线模式隐藏聚簇半径与 boss 等待 |
| 0.1.2 | 击杀数改由 `EntityManager.IsEntityDead` + 实体消失确认（参考探索工具），修复「实际击杀了但 UI 显示 0」；蝴蝶/蝙蝠路线只用固定刷新点、隐藏小boss/boss/每周boss 开关 |
| 0.1.3 | 击杀计数按 entityId + UUID 去重，修复死亡实体留在 `GetAllMonsters` 里被每轮重复计数导致数字飙升；蝴蝶/蝙蝠路线隐藏全部击杀开关，固定只灭杀普通奇波 |
| 0.1.4 | 击杀判定改为只认 `MonsterData.aliveState != Alive`，移除「从怪物列表消失即击杀」的误判；每次 Strike 后立即结算，并按点打印 `spot kills +N` 方便核对 |
| 0.1.5 | 击杀判定改为 `aliveState` 相对首次命中基线的跃迁，不再依赖 Alive 枚举值；句柄消失时才用 `IsEntityDead` 兜底，并打印 `aliveState` 样本 |
| 0.1.6 | IL2CPP 探针定位到游戏死亡通知 `EntityManager.OnEntityDead`，改用 method-hook 事件计数（一实体一次，不再轮询状态）；hook 不可用时自动退回 0.1.5 方案 |
| 0.1.7 | 死亡事件按 `petId` 拆分为蝴蝶/蝙蝠/其它三个计数，界面与按点日志可直接和肉眼统计对账 |
| 0.1.8 | 物种分类改用命中前记录在 `struck` 里的 `petId`，修复死亡回调里读不到实体导致全部落到「其它」；物种行只在蝴蝶/蝙蝠路线显示 |
| 0.1.9 | 蝴蝶/蝙蝠/其它计数移到「蝴蝶/蝙蝠路线」选项卡内容里；实测总账 59 = 蝴蝶 26 + 蝙蝠 11 + 其它 22，蝙蝠与肉眼完全一致 |
| 0.2.0 | 全图路线只取固定/首领刷新点并去重；空路线时提示「没有每周boss/没有目标」而不是进入倒计时；新增 [击杀计数方案](docs/击杀计数.md) |
| 0.2.2 | 新增 AOI 加载倍率实验设置；探针研究 AOI/整图对象 API 与攻击链，结论见 [AOI与整图加载研究](docs/AOI与整图加载研究.md) |
| 0.3.0 | 一次上线三个最小验证：AOI 倍率、AOI 中心扫描（不传送）、按地图快照创建实体采样 |
| 0.3.4 | 用 dump 服务导出 AOI/实体创建相关结构字段；按 `CreateBriefItem -> CreateEnemeyEntity` 真实创建链实现快照建实体；AOI 移动后追加 `ForceCompleteLoadingAOI` |
| 0.3.5 | 修复 dump 写插件目录导致宿主无限热重载（点击开始无反应）；移除无效的 AOI 倍率 UI |
| 0.3.6 | AOI 倍率改整数输入；AOI 扫描期间每 0.5 秒刷新中心；brief item 创建后补 ProcessBriefItemCreateQueue + IsEntityCreated 诊断 |
| 0.3.7 | 第三级补漏改用 `MapService.GetObjectsIdByType + GetServerData + GetWorldMapCreatePos` 的整图快照；实测 AOI 中心扫描 + 倍率 3 约 5 分钟清 1103 个普通奇波 |
| 0.19.36 | 灭杀小首领模块结案：暗夜守望者直接到脸击杀，用户实测确认当日挑战次数用尽 |
| 0.20.0 | 灭杀首领模块启动：AOI 不传送可行性实验（首领点也允许只移动 AOI）、首领点 AOI 诊断日志、新增 Battle/Story/AreaTrigger/InteractType/TDWorldInteract IL2CPP 探针 |
| 0.21.0 | AOI 不传送首领实测失败并归档；首领改回真实传送，新增首领目标距离日志、enterBossField 交互探针、StoryManager 播放状态探针并在剧情播放时等待 |
| 0.22.0 | 真实传送首领实测击杀 2 个并记录位置；按 BossKibo 规则补充目录外首领（巨刺凶鸟）/每日 spawner/AffixBoss；允许 petId=0 的首领分类；剧情播放时调用 PageStory/StoryManager 跳过 CG |
| 0.23.0 | 0.22.0 实测 3 只首领击杀（含巨刺凶鸟）；修正 CG 跳过：不再把 StoryManager.SkipStory 的 true 当作成功，改为每 0.5 秒重试 PageStory 路径；更新角斗蜥与巨刺凶鸟初始传送点 |
| 0.23.4 | 探针确认首领 CG 是 TimelineStory（type=3，isSkip=1，isRepeat=1，isAuto=1）；新增 StoryManager.PlayStory hook：首领目标出现后武装，拦截剧情不再播放，下一帧用原 end callback + 默认 StoryRealEndCallbackParam 让遭遇流程继续；失败则回退原函数与 PageStory 跳过；**实测三只首领无 CG、均可击杀、战斗次数正常扣减** |
| 0.23.5 | 临时把巨刺凶鸟、角斗蜥、铁鬃霸主的第一段瞬移点位改为 0.23.4 最后 refine 位置；随后完成新芽山谷 5 只日boss全量测试，5/5 击杀；测试证明最后 refine 是战斗移动位置，不是首次出现位置 |
| 0.23.6 | 按 0.23.5 全量测试的首次 `boss target found`，修正 5 只日boss第一段 seed：森彩灵蝶、巨刺凶鸟、怯影之翼、铁鬃霸主、角斗蜥；新增 500185/500360 显式 seed；第二次传送（playerDist refine）作为独立问题保留 |
| 0.23.7 | 0.23.6 第二轮 5 只首领测试后，按“第二次传送点”修正：角斗蜥 y 改为 133.337997；森彩灵蝶第二次传送点与 seed 相同，数值不变 |
| 0.23.8 | 弗利斯城邦炎鬃霸主（500814）测试并记录点位；把第二次传送点 551.700012,232.709991,115.099998 写入 `kBossCenterSeeds` |
| 0.23.9 | 弗利斯城邦每周首领柯瑞夏（500537）测试并记录点位；把第二次传送点 347.399994,210.023849,435.089996 写入 `kBossCenterSeeds` |
| 0.24.0 | 修复小首领/首领/每周首领共用的 `BossPetMatch` 缺少 `info.variant` 过滤导致误杀特殊奇波的问题；两图小首领全量测试后按最后 refine 更新 17 个小首领 seed |
| 0.24.1 | 0.24.0 第二次两图小首领全量测试（总击杀 17 = 路线点数）后，按用户点名 9 个二次传送点及日志中另 6 个有最后 refine 的点更新 seed |
| 0.24.2 | 0.24.1 再测确认环影猴 seed、第二次跳跃、最后 refine 同为 -358.579803...；第二次跳跃是 playerDist refine，0.24.2 对环影猴禁用 boss refine，避免二次跳动 |
| 0.24.3 | 修复小首领/首领/每周首领共用路径：live boss 路线为空（全部 done/inactive）时仍回退静态 b 点导致逐个传送耗尽点位的问题；新增 `liveBossDataOk`，live 数据正常且路线为空时直接跳过该地图并切下一张图 |
| 0.24.4 | 第二张图 live 对象仍 active 但挑战次数耗尽：改用 `TryGetBossRefreshCount` 并尝试 object/pet/config/spawner/dynamicRefreshPos 五路 bossId；记录 `m_refreshInfos` 字典 key 用于确认真正的 bossId；三模块两图共用同一检查 |
| 0.24.5 | 真实 key 确认为 high=scene、low=TDEnemy.bossId（320xxx/400xxx）；新增第六路 `TDEnemy.bossId` 候选；普通奇波关闭时 50 秒/开启时界面 610 秒，从本轮开始计时；停止后重新开始不续旧倒计时；开始循环时尝试清空运行时日志；双图首领耗尽且普通关闭时停止并显示提示 |
| 0.24.6 | 移除开始循环时自动截断 `cabbird-runtime.jsonl` 的逻辑：Cabbird 运行中持有日志句柄，自动截断会影响当前进程写日志；需要清日志时请退出游戏/Cabbird 后手动清 |
| 0.24.7 | 将每周首领纳入 `BossRouteCategory`，使其也走 Story/CG 屏蔽与 BossField 探测；移除“杀完读取有效实体补漏”UI 开关，补漏固定执行 |
| 0.24.8 | 0.24.7 每周首领实测通过：柯瑞夏/阿玛尔蒂亚 CG 被屏蔽、挑战次数扣减；按实测最后 refine 更新两位每周首领 seed；每周首领循环冷却改为 60 秒 |
| 0.24.9 | 修复 challenge bossId：先经 `MapBossRefreshInfo.GetEnemyIdByEnemyPackId` 解析 enemy pack，再读 `TDEnemy.bossId`；单图/双图停止改为按已选地图、已勾选首领类的真实次数；计时改为第一只击杀到最后一只击杀跨度判断，首领类 60 秒 |
| 0.25.0 | 四阶段顺序实现（普通→小首领→首领→每周首领）；普通阶段野外同名小首领按普通奇波清理并排除 b 点；Chief kills 只计挑战击杀；普通阶段结束/停止恢复 AOI 倍率、AOI 区域与角色坐标 |
| 0.25.1 | 次数判断改为只信任 enemyPack→enemy→bossId 权威路径；停止统计补充 AffixBoss 额外 daily 首领；地图开始时清空上一张图的清扫坐标；普通阶段启动时立即应用 AOI 倍率 |
| 0.25.2 | 恢复 AOI 中心扫描模式下跳过 verify 的行为，避免普通阶段额外 44–85 个补漏传送点导致速度大幅下降；新增 TDEnemyPackTable 解析 fallback 并扩展 count mapping probe 到 9007/9025/9013/9012 |
| 0.26.0 | AOI 点位改为按实际 AOI create range 动态覆盖规划，移除固定 45 点/120 米上限；倍率上限改为 18；普通阶段快照点/verify 只保留普通与野外同名小首领目标，AOI 模式恢复补漏检查 |
| 0.26.1 | 修正 AOI 范围未乘 AOIRangeScale 的 bug：0.26.0 的 8/16 倍都按 base=56 计算导致 284 个点；现在覆盖半径=base*scale（8 倍 448、16 倍 896），点位随倍率显著变化 |
| 0.27.0 | 移除普通阶段二次全图补漏（verify），落点清完直接进入下一阶段；AOI 路线候选改为服务器 active 且未 complete 的整图对象；新增 AOI debug visible range、create/ignore count、m_LoadDist 与实际加载最远距离探针日志 |
| 0.27.1 | 增加 MapManager/MapStore/MapNodeBase 的 IL2CPP dump 与运行时 mapnode 探针 |
| 0.27.2 | 增加 `GetMapNodeListByType` 分类计数与 MapService `GetDynamicObjects/GetAllInActiveObj` 探针 |
| 0.27.3 | 修正 AOI RangeGetter 读取返回类型，读取 `GetAOIVisibleRange/GetEnemyVisibleRange/GetEnemyInvisibleDist` |
| 0.27.4 | 一次性读取 1/6/8/16/18 倍下的 RangeGetter 值，确认它们不随 AOIRangeScale 变化 |
| 0.27.5 | 尝试读取 `GetCurMaxRange`，当前游戏内返回不可用 |
| 0.27.6 | 增加 MapService 远程动态对象缓存 `GetCachedRemoteDynamicObjectsIdByType` 探针 |
| 0.27.7 | 删除临时修改 AOI 倍率的启动探针，保留只读 MapManager/MapService/AOI 诊断 |
| 0.28.0 | 增加 EnemyGroupManager 实时敌人组探针；普通阶段 AOI 路线改为每落点动态重算，并增加连续空点截尾 |
| 0.28.1–0.28.9 | 修复 EnemyGroupManager 向量读取；补齐实时组 id 与静态对象匹配验证；当时误判该列表为局部 AOI 组 |
| 0.29.0 | 用 EnemyGroupManager 组 id 过滤路线候选；当时开局只看到 15 个已创建组，导致路线=1；后经同位置 1 倍/8 倍探针证明它是整图已创建组，只是创建有延迟 |
| 0.30.0 | 删除每轮 4–7/8–12 个目标的数量限制；每轮提交 AOI 内所有合法目标；删除普通阶段 40–400 轮硬上限，改为仅 20 轮零击杀进展保护；仍排除特殊奇波 |
| 0.31.0 | 修复“新芽山谷首图只有 1 个点”：初始路线恢复用整图静态刷新组；修复重建路线后 NextVisit 又 `++cursor` 导致跳过/提前结束；保留 0.30.0 全量目标提交 |
| 0.32.0 | 曾试改初始 AOI 规划半径为 200×倍率；因未从 API 直接验证，0.32.1 已撤回并改为运行 1 倍/8 倍实际范围探针 |
| 0.32.1 | 撤回 200m 假设；增加自动 AOI 范围探针（1 倍和 8 倍各等待 8 秒，记录已加载实体/已创建敌人组/AOI 项/调试接口）；保留路线避重 |
| 0.32.2–0.32.11 | 探针改由 WorldAOIMgr 玩家位置驱动、支持移动/暂停玩家，读取 `AOIItemBase.m_IsInRange/m_Dist2D`、`GetCheckType`、`GetCreateItemDict`；实测 OtherMonster 1 倍 55m、8 倍 447m |
| 0.33.0 | 动态路线覆盖恢复为 `GetCreateRange * AOIRangeScale`（8 倍 448m），不再用整图 farthest 放大；日志字段改为 groupMgrGroups/groupMgrUnits；关闭自动探针 |
| 0.34.0 | 普通阶段改为固定静态路线顺序清扫，不再按活体组重建；所有中心走两遍；移除 5 个 0 击杀点提前截尾 |
| 0.35.0–0.35.1 | 固定路线改为最多 5 遍，按剩余候选组审计决定继续；增加静态覆盖 maxNearest 日志；16 倍 AOI 探针改为进入 100/101 野图后才运行，等待实测 |
| 0.35.2–0.35.4 | 1 倍/16 倍 20 秒加载跟踪；16 倍实测 829m；实体加载约 12 秒；每点等待 15 秒后击杀；自动探针关闭 |
| 0.35.5–0.35.6 | 18 倍实测仍为 829m，普通敌人最远加载距离形成 829m 平台；规划覆盖封顶 829，避免用本地 896/1008 误算路线 |
| 0.36.0 | 路线中心从 farthest-first 改为 829m 半径贪心集合覆盖（固定点模拟约 2/4 个中心）；新增固定点覆盖审计；目标 2 遍清完，最少时间（0.37.1 已回退中心算法） |
| 0.37.0 | 已撤回：0.36.0 实测首图仅 60，错误推断“服务端 AOI 跟随玩家”，改为普通中心真实传送；该改动与普通阶段不传送设计冲突 |
| 0.37.1 | 恢复普通阶段 AOI 中心扫描不传送；中心算法回退为 farthest-first（16 倍约 4/5 个中心）；保留 16 倍、829 平台、15 秒加载等待、最多 5 遍；补充 `groupMgrAlive` 与玩家/中心距离诊断 |
| 0.38.0 | 0.37.1 实测两图只杀 142，确认只移动本地 AOI 不够；复用 SpecialKiboMarkers 的 `MarkDirty + StateUpdateService.RequestUpdate`，普通 AOI 中心改写 StateUpdate 位置但不移动玩家 Transform；中心结束/停止时发回真实位置；诊断新增 `rewrites/targetValid/scanActive` |
| 0.39.0 | 已回滚：临时恢复 45 点/120m 旧路线；0.40.0 已替代 |
| 0.40.0 | 回到 0.38.0 基座重做普通阶段：AOI 半径主路线 + 存活候选组逐点补漏；保留全量目标击杀、位置接管和特殊奇波保护；修复 0.18.7 的固定距离使 AOI 倍率失效、4–7 目标截断两个问题。实测把等待缩到 5 秒后每中心只加载 1–3 个目标，累计只杀 48，0.40.1 已恢复 15 秒 |
| 0.40.1 | 恢复每点 15 秒的实体流式等待（0.35.3 实测 12 秒开始、15 秒稳定），继续保留 AOI 半径主路线、存活组补漏、位置接管和全量目标；新增每 3 秒 `AOI settle progress` 日志；修正 `AOI visit settleMs` 旧日志字符串 |
| 0.40.2 | 只改路线点位规划：主路线中心数用 0.18.7 的 45 点/8 倍基准按 AOI 面积折算（16 倍 13 个），并用 farthest-first 继续选满；补漏、15 秒等待、位置接管、击杀逻辑不变。实测第一轮 11m34s/385，第二轮首图 9m24s/723，未超越 0.4.9 |
| 0.41.0 | 普通阶段先回退到 45 点/120m、AOI 8 倍、500ms/5s、无接管、无补漏、16 目标、原始 maxHits；17:18 实测 9m10s/607。未完全回退：普通阶段仍打 Elite、AOI 点位仍过滤 14 个对象，已由 0.41.1 修正 |
| 0.41.1 | 补齐 0.4.9 普通阶段：小首领关闭时不再把 Elite 作为目标；AOI 点位改为全部 546/648 个对象、45 点/120m。其余 0.4.9 路径与保护层保持。部署后待实测 |
| 0.41.2 | 修复 12/17 更新后伤害只飘字不掉血：`vendor/native_aura.hpp` 的 `SkillVerifyTypeGM` 改为 `SkillVerifyTypeNone`。 |

首领模块结案：2026-12-15，用户宣布正式完结。最终版本 0.23.8。

## 相关文档

- [首领战斗CG屏蔽：研究、实现与实测](docs/首领战斗CG屏蔽.md)
- [功能总览](docs/功能总览.md)
- [特殊奇波保护审计](docs/特殊奇波保护审计.md)
- [2026-12-15 新芽山谷全量首领测试](docs/测试日志/2026-12-15_boss_0.23.5_fullmap说明.md)
- [2026-12-15 新芽山谷全量首领测试（0.23.6）](docs/测试日志/2026-12-15_boss_0.23.6说明.md)
- [2026-12-15 弗利斯城邦炎鬃霸主测试](docs/测试日志/2026-12-15_boss_0.23.7_felice说明.md)
- [2026-12-15 每周首领柯瑞夏测试](docs/测试日志/2026-12-15_boss_0.23.8_weekly_柯瑞夏说明.md)
- [2026-12-15 每周首领 0.24.7 实测](docs/测试日志/2026-12-15_weekly_0.24.7说明.md)
- [2026-12-15 0.24.9 次数与停止说明](docs/测试日志/2026-12-15_0.24.9_次数与停止说明.md)
- [2026-12-15 0.25.0 四阶段与恢复说明](docs/测试日志/2026-12-15_0.25.0_四阶段与恢复说明.md)
- [2026-12-16 0.26.0 动态 AOI 规划说明](docs/测试日志/2026-12-16_0.26.0_动态AOI规划说明.md)
- [2026-12-16 0.26.1 AOI 实际范围说明](docs/测试日志/2026-12-16_0.26.1_AOI实际范围说明.md)
- [2026-12-16 0.27.0 移除补漏与有效对象规划](docs/测试日志/2026-12-16_0.27.0_移除补漏与有效对象规划.md)
- [2026-12-16 0.27.7 8倍16倍对比与MapManager探针](docs/测试日志/2026-12-16_0.27.7_8倍16倍对比与MapManager探针.md)
- [2026-12-16 0.29.0 实时群组路线与击杀轮转说明](docs/测试日志/2026-12-16_0.29.0_实时群组路线与击杀轮转说明.md)
- [2026-12-16 0.30.0 全量目标灭杀说明](docs/测试日志/2026-12-16_0.30.0_全量目标灭杀说明.md)
- [2026-12-16 0.31.0 首图单点与局部敌人组修复](docs/测试日志/2026-12-16_0.31.0_首图单点与局部敌人组修复.md)
- [2026-12-16 0.32.0 全图规划与AOI窗口范围说明](docs/测试日志/2026-12-16_0.32.0_全图规划与AOI窗口范围说明.md)
- [2026-12-16 0.32.1 AOI默认1倍与8倍范围探针](docs/测试日志/2026-12-16_0.32.1_AOI默认1倍与8倍范围探针.md)
- [2026-12-16 0.33.0 AOI范围实测与全图路线修复](docs/测试日志/2026-12-16_0.33.0_AOI范围实测与全图路线修复.md)
- [2026-12-16 0.34.0 固定静态路线与两遍清扫](docs/测试日志/2026-12-16_0.34.0_固定静态路线与两遍清扫.md)
- [2026-12-16 0.35.0–0.35.1 多遍清扫与16倍探针](docs/测试日志/2026-12-16_0.35.1_多遍清扫与16倍探针.md)
- [2026-12-16 0.36.0 集合覆盖路线与最短时间](docs/测试日志/2026-12-16_0.36.0_集合覆盖路线与最短时间.md)
- [2026-12-16 0.37.0 传送改动与撤回记录](docs/测试日志/2026-12-16_0.37.0_传送与首图60修正.md)
- [2026-12-16 0.37.1 恢复不传送与回退集合覆盖](docs/测试日志/2026-12-16_0.37.1_恢复不传送与回退集合覆盖.md)
- [2026-12-16 0.38.0 位置接管与普通 AOI](docs/测试日志/2026-12-16_0.38.0_位置接管与普通AOI.md)
- [2026-12-16 0.40.0 AOI 半径主路线与存活组补漏](docs/测试日志/2026-12-16_0.40.0_AOI半径主路线与存活组补漏.md)
- [2026-12-16 0.40.1 恢复 15 秒流式等待](docs/测试日志/2026-12-16_0.40.1_恢复15秒流式等待.md)
- [2026-12-16 0.40.2 主路线中心数按 AOI 折算](docs/测试日志/2026-12-16_0.40.2_主路线中心数按AOI折算.md)
- [2026-12-16 0.41.0 普通杀怪回退 0.4.9](docs/测试日志/2026-12-16_0.41.0_普通杀怪回退0.4.9.md)
- [2026-12-16 0.41.0 实测分析与 0.41.1 修正](docs/测试日志/2026-12-16_0.41.0_实测分析与0.41.1修正.md)
- [2026-12-16 0.41.1 补齐 0.4.9 点位与击杀过滤](docs/测试日志/2026-12-16_0.41.1_补齐0.4.9点位与击杀过滤.md)
- [2026-12-16 0.41.0 实测日志丢失与重测说明](docs/测试日志/2026-12-16_0.41.0_实测日志丢失与重测说明.md)
- [普通阶段路线研究结案](docs/普通阶段路线研究结案.md)
- [2026-12-15 两图小首领全量测试](docs/测试日志/2026-12-15_smallboss_full说明.md)
- [2026-12-15 第二次两图小首领全量测试](docs/测试日志/2026-12-15_smallboss_second说明.md)
- [2026-12-15 环影猴 0.24.1 测试](docs/测试日志/2026-12-15_smallboss_0.24.1_环影猴说明.md)
- [2026-12-15 小首领空路线问题](docs/测试日志/2026-12-15_smallboss_emptyroute说明.md)
- [2026-12-15 第二张图挑战次数检查](docs/测试日志/2026-12-15_smallboss_scene101_count说明.md)
- [2026-12-15 0.24.5 启动与计时说明](docs/测试日志/2026-12-15_0.24.5_启动与计时说明.md)
- [首领传送机制](docs/首领传送机制.md)
- [灭杀首领模块开发](docs/灭杀首领模块开发.md)
- [探针与数据结构](docs/探针与数据结构.md)
- [开发记录](docs/开发记录.md)





















