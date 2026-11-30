# 蝴蝶灭绝计划（Butterfly Loop）

Cabbird 插件：遍历整张地图的蝴蝶刷新点，逐个传送过去，用游戏自己的伤害管线灭掉内存里所有已加载的普通奇波，特殊奇波一律不杀。全部点位冷却后按设定间隔持续重扫，等 10 分钟刷新。

- 插件 id：`research.butterfly-loop`
- 当前版本：0.0.1
- 运行目录：`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\ButterflyLoop`
- 目标游戏：`ap`（Azur Promilia），`builds: ["ap-*"]`

## 功能

| 功能 | 说明 |
| --- | --- |
| 全图点位 | `assets/data/kibo_points.tsv` 只含蝴蝶点位：原始 50 行（小浮蝶/浮蝶/幻蝶），按场景+坐标去重后 46 个点 |
| 逐个传送 | 宿主 `cabbird.unity.player-teleport` + `player-motion` HOLD；判决用 `request_sequence + applied_position + result_code` 三重校验 |
| 全量灭除 | 传送到位后枚举已加载实体，把**所有合法实体**交给 `native_aura::Strike`（每轮 16 个、最多 30 轮），不设击杀半径 |
| 特殊排除 | 变体（`SpecialTypeParam/IsFlash/ColorfulId`）与保护物种（500220 星云伊欧、500313 绒心布里尼）在进入伤害管线前就被过滤 |
| 循环重扫 | 点位清空或 2.5 秒扫不到蝴蝶活体 → 进入 610 秒刷新冷却；全部冷却后按 1–60 秒可调间隔重扫 |
| 配置持久化 | 全部设置走 `cabbird.config`，Worker 防抖落盘（schema v2） |

## 界面

「开始循环 / 停止循环」、阶段与点位进度、击杀计数、上次扫描结果（实体 / 蝴蝶 / 目标数）、下次重扫倒计时，以及「范围内所有普通奇波」开关、重新扫描间隔、刷新等待、攻击轮间隔、单目标段数。

## 构建

```powershell
$cmake = "A:\Microsoft Visual Studio\Microsoft Visual Studio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$sdk   = "B:\AzurPromiliaFree\docs\科技强国\Cabbird\.build\observer-sdk\lib\cmake\CabbirdSDK"

& $cmake -S "B:\AzurPromiliaFree\docs\科技强国\ButterflyLoop" `
         -B "B:\AzurPromiliaFree\docs\科技强国\ButterflyLoop\.build" `
         -G "Visual Studio 18 2026" -A x64 -DCabbirdSDK_DIR="$sdk"
& $cmake --build "B:\AzurPromiliaFree\docs\科技强国\ButterflyLoop\.build" --config RelWithDebInfo
```

产物：`.build\package\ButterflyLoop\`（`plugin.dll` + `manifest.json` + `locales/` + `profile/` + `assets/`）。

离线校验：

```powershell
B:\AzurPromiliaFree\docs\科技强国\Cabbird\.build\windows-vs2026\RelWithDebInfo\cabbird-plugin.exe validate <包目录>
```

## 部署

把包内容复制到 `A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\ButterflyLoop\`，宿主会热重载。
新插件默认禁用，需要在插件列表里启用，或在 `config\plugin-enablement.json` 写入 `"research.butterfly-loop": true`。

## 依赖的宿主服务

`cabbird.core`、`ui`、`window`、`localization`、`config`、`scheduler`、`json`、`profile`、`unity.il2cpp`(v2)、`unity.player`、`unity.player-teleport`、`unity.player-motion`（可选）、`game-lifecycle`。

## 已知限制

- **不能「站在一个点杀全图」**：未加载的实体在进程内不存在。本插件用「全图点位 + 逐个传送」覆盖。
- 点位坐标来自数据导出，游戏版本更新后可能漂移；落地后以活体实体为准，扫不到进冷却而不是判死。
- 点位表含场景 100 与 200 的点位；跨场景传送会失败并冷却该点 120 秒，不自动切图。
- 每次扫描会遍历已加载怪物列表，怪物很多时有短时帧开销。

## 版本记录

| 版本 | 内容 |
| --- | --- |
| 0.0.0 | 首次实现：点位表、传送、定点清场、特殊排除、循环重扫、配置持久化 |
| 0.0.1 | 删除击杀半径与每轮目标数（改为全量灭除）、冷却改 610 秒、点位表改为过滤后的 46 个唯一蝴蝶点、配置 schema 升 v2 |
