# 蝴蝶灭绝计划（Butterfly Loop）

Cabbird 插件：遍历整张地图的蝴蝶刷新点，逐个传送过去，用游戏自己的伤害管线清掉范围内的普通奇波，特殊奇波一律不杀。全部点位清空后按设定间隔持续重扫，等 10 分钟刷新。

- 插件 id：`research.butterfly-loop`
- 当前版本：0.0.0
- 运行目录：`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\ButterflyLoop`
- 目标游戏：`ap`（Azur Promilia），`builds: ["ap-*"]`

## 功能

| 功能 | 说明 |
| --- | --- |
| 全图点位 | 读 `assets/data/kibo_points.tsv`，按 `petId 500043/500044/500045` 过滤出蝴蝶点位（50 行：18 固定 + 28 野生） |
| 逐个传送 | 宿主 `cabbird.unity.player-teleport` + `cabbird.unity.player-motion` HOLD；判决用 `request_sequence + applied_position + result_code` 三重校验 |
| 定点清场 | 传送到位后枚举已加载实体，把范围内的普通奇波交给 `native_aura::Strike`，走游戏自己的 `DamageElement → Entity.Execute` |
| 特殊排除 | 变体（`SpecialTypeParam/IsFlash/ColorfulId`）与保护物种（500220 星云伊欧、500313 绒心布里尼）在进入伤害管线前就被过滤 |
| 循环重扫 | 点位清空或 2.5 秒扫不到蝴蝶活体 → 进入刷新冷却（默认 600 秒）；全部冷却后按 1–60 秒可调间隔重扫 |
| 配置持久化 | 全部设置走 `cabbird.config`，Worker 防抖落盘 |

## 界面

一个窗口：「开始循环 / 停止循环」、阶段与点位进度、击杀计数、下次重扫倒计时，以及击杀半径、重新扫描间隔、刷新等待、攻击轮间隔、单目标段数、每轮目标数。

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

- **不能「站在一个点杀全图」**：未加载的实体在进程内不存在，伤害注入无从下手。本插件用「全图点位 + 逐个传送」覆盖，效果等价但需要移动。
- 点位坐标来自数据导出，游戏版本更新后可能漂移；落地后以活体实体为准，扫不到进冷却而不是判死。
- 点位表含多个场景的点位；跨场景传送会失败并冷却该点 120 秒，不自动切图。
- 每次扫描会遍历已加载怪物列表，怪物很多时会有短时帧开销；后续版本做预算控制。

## 版本记录

| 版本 | 内容 |
| --- | --- |
| 0.0.0 | 首次实现：点位表、传送、定点清场、特殊排除、循环重扫、配置持久化、部署 |
