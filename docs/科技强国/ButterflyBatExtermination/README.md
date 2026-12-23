# 蝴蝶/蝙蝠灭杀计划（Butterfly/Bat Extermination Plan）

Cabbird 插件：遍历整张地图的蝴蝶与蝙蝠固定刷新点，逐个传送过去，用游戏自己的伤害管线灭掉内存里所有已加载的普通奇波，特殊奇波一律不杀。全部点位冷却后按设定间隔持续重扫。

- 插件 id：`research.butterfly-loop`（沿用，避免更换启用配置）
- 作者：yandifei
- 当前版本：0.1.8
- 运行目录：`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\ButterflyBatExtermination`
- 目标游戏：`ap`（Azur Promilia），`builds: ["ap-*"]`

## 目标物种

| 中文名 | petId |
| --- | --- |
| 小浮蝶 | 500043 |
| 浮蝶 | 500044 |
| 幻蝶 | 500045 |
| 小夜蝠 | 500573 |
| 夜蝠 | 500574 |
| 影蝠 | 500575 |

## 功能

| 功能 | 说明 |
| --- | --- |
| 全图点位 | `assets/data/kibo_points.tsv` 只含六个物种的**固定刷新点**（`kind=f`），按场景+x/z 10 米聚类去重后 21 个传送点 |
| 逐个传送 | 宿主 `cabbird.unity.player-teleport` + `player-motion` HOLD；判决用 `request_sequence + applied_position + result_code` 三重校验 |
| 全量灭除 | 传送到位后枚举已加载实体，把**所有合法实体**交给 `native_aura::Strike`（每轮 16 个、最多 30 轮），不设击杀半径 |
| 特殊排除 | 变体（`SpecialTypeParam/IsFlash/ColorfulId`）与保护物种（500220 星云伊欧、500313 绒心布里尼）在进入伤害管线前就被过滤 |
| 循环重扫 | 点位清空或 2.5 秒扫不到目标物种活体 → 进入 610 秒刷新冷却；全部冷却后按 1–60 秒可调间隔重扫 |
| 配置持久化 | 全部设置走 `cabbird.config`，Worker 防抖落盘（schema v2） |

## 界面

「开始循环 / 停止循环」、阶段与点位进度、击杀计数、上次扫描结果（实体 / 蝴蝶·蝙蝠数 / 目标数）、下次重扫倒计时，以及「范围内所有普通奇波」开关、重新扫描间隔、刷新等待、攻击轮间隔、单目标段数。

## 构建

```powershell
$cmake = "A:\Microsoft Visual Studio\Microsoft Visual Studio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$sdk   = "B:\AzurPromiliaFree\docs\科技强国\Cabbird研究\Cabbird\.build\observer-sdk\lib\cmake\CabbirdSDK"

& $cmake -S "B:\AzurPromiliaFree\docs\科技强国\ButterflyBatExtermination" `
         -B "B:\AzurPromiliaFree\docs\科技强国\ButterflyBatExtermination\.build" `
         -G "Visual Studio 18 2026" -A x64 -DCabbirdSDK_DIR="$sdk"
& $cmake --build "B:\AzurPromiliaFree\docs\科技强国\ButterflyBatExtermination\.build" --config RelWithDebInfo
```

产物：`.build\package\ButterflyBatExtermination\`（`plugin.dll` + `manifest.json` + `locales/` + `profile/` + `assets/`）。

离线校验：

```powershell
B:\AzurPromiliaFree\docs\科技强国\Cabbird研究\Cabbird\.build\windows-vs2026\RelWithDebInfo\cabbird-plugin.exe validate <包目录>
```

## 部署

把包内容复制到 `A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\ButterflyBatExtermination\`，宿主会热重载。
同时在 `config\plugin-enablement.json` 写入 `"research.butterfly-loop": true`（0.1.0 部署时发现该值被重置成 false，已改回）。

成品副本放在 `B:\AzurPromiliaFree\docs\科技强国\研究成品\ButterflyBatExtermination\`。

## 依赖的宿主服务

`cabbird.core`、`ui`、`window`、`localization`、`config`、`scheduler`、`json`、`profile`、`unity.il2cpp`(v2)、`unity.player`、`unity.player-teleport`、`unity.player-motion`（可选）、`game-lifecycle`。

## 已知限制

- **不能「站在一个点杀全图」**：未加载的实体在进程内不存在。本插件用「全图点位 + 逐个传送」覆盖。
- 点位坐标来自数据导出，游戏版本更新后可能漂移；落地后以活体实体为准，扫不到进冷却而不是判死。
- 点位表只有场景 100 的固定点；漫游点（`kind=w`）不纳入路线，因为到点时目标可能已经走开。
- 每次扫描会遍历已加载怪物列表，怪物很多时有短时帧开销。

## 版本记录

| 版本 | 内容 |
| --- | --- |
| 0.0.0 | 首次实现：蝴蝶点位表、传送、定点清场、特殊排除、循环重扫、配置持久化 |
| 0.0.1 | 删除击杀半径与每轮目标数（改为全量灭除）、冷却改 610 秒、点位表改为过滤后的唯一蝴蝶点、配置 schema 升 v2 |
| 0.1.0 | 增加蝙蝠物种（小夜蝠 500573 / 夜蝠 500574 / 影蝠 500575）、点位表改为六物种固定点并按 10 米聚类去重（21 个点）、插件更名「蝴蝶/蝙蝠灭杀计划」、作者署名 yandifei |
| 0.1.1 | 修复清空点位不进冷却导致的重复传送；实体筛选增加存活判定（死亡实体不再算作存在）；项目目录更名 ButterflyBatExtermination |
| 0.1.2 | 修复传送到达判定过严（不再要求落点与请求坐标完全相等，改按 result_code 判定），补充传送失败日志 |
| 0.1.3 | 新增伤害链路只读自检与击杀诊断日志（应对 12-17 游戏数据更新后的「伤害无效」反馈），击杀逻辑未改动 |
| 0.1.4 | 修复诊断日志占位符悬空导致数字乱码；诊断增加目标血量前后值采样 |
| 0.1.5 | 探针枚举伤害相关类方法，`Strike` 增加估算伤害输出 |
| 0.1.6 | 修复 12/17 更新后伤害只飘字不掉血：按上游 #221 把 `SkillVerifyTypeGM` 改为 `SkillVerifyTypeNone`，并同步上游 `native_aura.hpp`（含 #223 击杀判定） |
| 0.1.7 | 审查修复：vendor 头文件同步上游最新（修复 api_ 悬空引用 UAF + 延迟死亡复查）、补 zh-TW 语言包、Draw 改走 uiSnapshot/uiCommand 消除无锁竞争、u8path 换 std::filesystem::path |
| 0.1.8 | 补 English 语言包（en-US），三种语言（zh-CN / zh-TW / en-US）key 与占位符逐一对齐，代码英文回退同步 |








