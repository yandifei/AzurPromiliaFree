# 全图灭绝计划（Global Extermination）

> 刷了7天蝴蝶，每天睡6小时起来就刷，至今都没有抓到过一只特殊的蝴蝶，蛋也没孵出过，既然你不给我只能选择此等末路。

（插件管理页的 About 文案受宿主 i18n 规则限制不能用中文句号，原句末尾的句号在 `locales/zh-CN.json` 里改成了逗号，正文保持原意。）

Cabbird 插件：循环清扫《蓝色星原：旅谣》两张有怪的地图（100 新芽山谷 / 101 弗利斯城邦）。每一轮先聚簇传送到刷新组密集处，用游戏自己的伤害管线灭掉落地后**已加载的全部合法奇波**，再逐点补落单组，最后重新读取运行时有效实体清单做一遍保底补漏。两张图清空后按刷新冷却等待，再从头循环。特殊奇波一律不杀。

- 插件 id：`yandifei.global-extermination`
- 作者：yandifei
- 当前版本：0.0.0
- 运行目录：`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\GlobalExtermination`
- 目标游戏：`ap`（Azur Promilia），`builds: ["ap-*"]`

## 功能

| 功能 | 说明 |
| --- | --- |
| 全图巡回 | 扫描场景 100/101 的奇波刷新组，聚簇后按离玩家距离由近到远传送 |
| 三级清扫 | ① 聚簇批量灭杀 → ② 落单组逐点补杀 → ③ 重新读取有效实体清单，对扫描范围外的目标再补一遍 |
| 全量灭除 | 落地后枚举已加载实体，把所有合法实体交给 `native_aura::Strike`，没有击杀半径限制 |
| 特殊排除 | 变体（`SpecialTypeParam` / `IsFlash` / `ColorfulId`）与保护物种（500220 星云伊欧、500313 绒心布里尼）在进入伤害管线前就被过滤 |
| 首领开关 | 小boss / boss / 每周boss 分别开关，默认全关；分类名单在 `assets/data/boss_categories.json` |
| 自动切图 | 一张图清空后通过 `ProxyManager.RequestTransfer` 切到另一张图继续 |
| 刷新循环 | 第一只奇波被击杀的时刻 + 610 秒（可调）+ 0–10 秒随机抖动后重新扫描 |
| 配置持久化 | 全部设置走 `cabbird.config` + `ConfigSaveQueue`，schema v1 |

## 界面

顶部「开始循环 / 停止循环」；状态区显示阶段、当前地图、传送点进度、已清组数、累计击杀、扫描来源与数量、保底复核剩余、切图状态、刷新倒计时；下面是首领开关、跨图开关、补漏开关与五个参数。

- 聚簇半径默认 120 米
- 灭杀轮间隔默认 0.35 秒
- 单目标段数默认 32
- 刷新等待默认 610 秒
- 重扫间隔默认 10 秒

## 数据来源

1. **运行时清单（主）**：`AzurWorld.MapMgr` → `MapManager.GetMapStore()` → `MapStore.m_specialPets`，逐条读 `get_objId / get_petId / get_groupId / get_specialType / get_mapId`，坐标用 `MapManager.GetWorldMapCreatePos(objId)`。当当前场景能解析到 ≥ 20 个带坐标的条目时使用。
2. **静态点位表（兜底）**：`assets/data/kibo_points.tsv`，从 RouteCapture 的官方数据导出里筛出场景 100/101，共 2032 行（含首领刷新点 `b`）。

两条来源都可以单独工作；界面上的「来源」会显示本轮实际用的那条。

## 构建

```powershell
$cmake = "A:\Microsoft Visual Studio\Microsoft Visual Studio\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
$sdk   = "B:\AzurPromiliaFree\docs\科技强国\Cabbird\.build\observer-sdk\lib\cmake\CabbirdSDK"

& $cmake -S "B:\AzurPromiliaFree\docs\科技强国\GlobalExtermination" `
         -B "B:\AzurPromiliaFree\docs\科技强国\GlobalExtermination\.build" `
         -G "Visual Studio 18 2026" -A x64 -DCabbirdSDK_DIR="$sdk"
& $cmake --build "B:\AzurPromiliaFree\docs\科技强国\GlobalExtermination\.build" --config RelWithDebInfo
```

产物：`.build\package\GlobalExtermination\`（`plugin.dll` + `manifest.json` + `locales/` + `profile/` + `assets/`）。

离线校验：

```powershell
B:\AzurPromiliaFree\docs\科技强国\Cabbird\.build\windows-vs2026\RelWithDebInfo\cabbird-plugin.exe validate <包目录>
```

## 部署

把包内容复制到 `A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\GlobalExtermination\`，宿主会热重载。
新插件默认禁用，需要在插件列表里启用，或在 `config\plugin-enablement.json` 写入 `"yandifei.global-extermination": true`。

## 依赖的宿主服务

`cabbird.core`、`ui`、`window`、`localization`、`config`、`scheduler`、`json`、`profile`、`unity.il2cpp`(v2)、`unity.player`、`unity.player-teleport`、`unity.player-motion`（可选）、`game-lifecycle`。

## 首领分类

`assets/data/boss_categories.json`：

- boss：巨刺凶鸟（按名字兜底，当前 pet 表没有它的 id）、角斗蜥 500042、铁鬃霸主 500231、森彩灵蝶 500185、怯影之翼 500360、炎鬃霸主 500814、雷冠牦 500082
- 小boss：其余 18 个首领刷新物种（菜鸡、钻山蜥、星鳐、环影猴、炎晶甲、蓝羽西格尼、森境鹿、火岩卫、菇噜噜、利牙虎、猎燃狂鲨、晶晶萤、音霸蛙、羊面悍狼、蓝晶刺、暗夜守望者、雷雷云、黄羽阿尔比）
- 每周boss：阿玛尔蒂亚 500364、柯瑞夏 500537
- 保护：星云伊欧 500220、绒心布里尼 500313

## 已知限制

- **不能站在一个点杀全图**：未加载的实体在进程内不存在。本插件靠「聚簇传送 + 全量灭除 + 补漏」覆盖。
- 运行时清单若只包含稀有奇波（`m_specialPets` 的语义随版本可能变化），会自动退回静态点位表；界面来源会显示「静态点位表」。
- 静态坐标来自数据导出，游戏版本更新后可能漂移；落地后以活体实体为准，扫不到就跳过，不会判死。
- 自动切图走 `ProxyManager.RequestTransfer`；若游戏弹出确认页，需要额外处理（当前未处理）。
- 击杀目标是 `Monster / KiBoMonster / KiBoBoss` 三类实体里 `petId > 0` 的个体，不按阵营过滤，避免漏掉被动奇波；因此同场景内的非奇波怪物也会被清掉。
- 一轮完整清扫需要数百次传送，耗时以小时计；聚簇半径越大越快，但边缘目标可能落到 200 米加载范围外。

## 版本记录

| 版本 | 内容 |
| --- | --- |
| 0.0.0 | 首次实现：运行时/静态双数据源、三级清扫、特殊排除、首领开关、跨图切换、刷新循环、配置持久化、界面 |
