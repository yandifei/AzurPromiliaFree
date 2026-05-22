# 赌狗的命（Gambler's Life）

Cabbird 独立插件 1.18.2，插件 ID `research.gamblers-life`。

## 研究资料

研究报告、开发记录与实测日志数据统一放在 `docs/`：

- `docs/README.md`：索引
- `docs/研究报告.md`：机制与专题实验结论
- `docs/超视距研究报告.md`：超视距专题结论
- `docs/问题复盘.md`：踩坑记录与防复发清单
- `docs/API参考.md`：类、方法签名、字段与实体入口
- `docs/版本报告/`：每个版本一份独立报告
- `docs/开发记录.md`：逐版本变更与实测记录
- `docs/logs/`：原始日志备份（不纳入 git）

## 版本校正

历史版本号没有严格按三段式递增（把功能当成主版本升了），现按规则重新映射，后续只按此规则递增：

| 旧版本 | 校正后 | 类型 |
| --- | --- | --- |
| 1.3.0 | 1.0.0 | 架构基线 |
| 1.4.0 | 1.1.0 | 功能 |
| 1.5.0 | 1.2.0 | 功能 |
| 1.6.0 | 1.3.0 | 功能 |
| 1.6.1 | 1.3.1 | 修复 |
| 1.7.0 | 1.4.0 | 功能 |
| 1.8.0 | 1.5.0 | 功能 |
| 2.0.0 | 1.6.0 | 功能 |
| 2.1.0 | 1.7.0 | 功能 |
| 2.2.0 | 1.7.1 | 修复 |
| 2.2.1 | 1.7.2 | 修复 |
| 2.3.0 | 1.8.0 | 功能 |
| 2.4.0 | 1.8.1 | 修复 |
| 2.5.0 | 1.8.2 | 修复 |
| 2.6.0 | 1.8.3 | 修复 |
| 当前 | 1.9.0 | 功能（原生 HUD 距离扩展） |

## 版本规则

采用 `主版本.次版本.修订号` 三段式：

- 架构调整或重大功能变化：主版本 +1，次版本与修订号归零（如 `2.6.0` → `3.0.0`）
- 功能新增或行为变化：次版本 +1，修订号归零（如 `2.6.0` → `2.7.0`）
- 纯 bug 修复：修订号 +1（如 `2.6.0` → `2.6.1`）

每次版本迭代都会提交 git 并推送 GitHub；提交信息用 Conventional Commit。

刷了一周的蝴蝶没出？让插件替你清场：普通奇波全部打死，闪光/异色/星彩和特殊物种一律不杀、只压到设定百分比的血，并在世界与屏幕边缘标出来、一键传送过去抓。1.6 新增“超视距”扫描：直接读游戏地图 UI 的奇波列表，未加载的稀有奇波也能显示名字与距离。

## 运行流程

打开插件后默认启用，按设定的间隔循环：

1. 扫描游戏当前已加载的敌对奇波（`EntityManager.GetAllMonsters`）。
2. 普通奇波**一直打到死**才换下一只（单只内置 256 次安全上限），没有每轮数量上限。
3. 闪光 / 异色 / 星彩用游戏自带的 HP 锁压到设定百分比（默认 1%），不会被打死。
4. 特殊物种（星云伊欧、绒心布里尼这类按 `TDPet.petrare` 或 Profile 显式 ID 判定的稀有奇波）**不杀**，同样压到设定百分比。
5. 已加载的保护目标画方框 + 名字 + 距离；窗口里每个目标都有“传送到 …”按钮。
6. “超视距奇波”开启时，每秒读一次游戏地图 UI 的 `MapStore.m_specialPets`：里面既有特殊奇波（`get_specialType` 区分异色/闪光/星彩等），也有普通奇波条目。再用 `WorldMapMgr.GetWorldMapCreatePos` 换成世界坐标，在**世界里**画出小方框 + 名字 + 距离（类似特殊奇波标记的蓝色图标），不需要加载实体，也不移动角色。
7. 持续清捕捉冷却（`UpdateCatchCoolDown` + `catchCdTime` + `m_catchCoolDown`），抓的时候不用等。
8. 插件停用或退出时释放 HP 锁、清空标记。

## 关于“全图”

游戏只在角色附近生成/同步怪物：`GetAllMonsters` 只能看到已加载的实体，移动 AOI 加载中心（1.5 的实验方案）实测不会让服务器发来远处的怪，所以那条路已经删掉。现在能覆盖“未加载区域”的只有“超视距奇波”——数据来自游戏自己的地图列表，不是实体。

- **能做的**：地图列表里的奇波（普通 + 闪光/异色/星彩/特殊物种）显示名字、距离、传送；特殊奇波带稀有度标签，普通条目显示为“奇波”。
- **不能做的**：对未加载的普通奇波直接造成伤害。伤害必须作用在存在的实体上。

## 参数

| 设置 | 默认 | 范围 | 说明 |
| --- | --- | --- | --- |
| 启用 | 开 | - | 插件总开关 |
| 间隔（秒） | 1.0 | 0.2–5 | 每轮扫描间隔 |
| 保留血量（%） | 1.0 | 0.1–50 | 保护目标压到的最大生命百分比，可手动输入 |
| 捕捉无冷却 | 开 | - | 持续清捕捉冷却 |
| 保护闪光、异色、星彩（不杀） | 开 | - | 关闭后闪光/异色/星彩也会被杀 |
| 超视距奇波（地图列表） | 开 | - | 读 MapStore，显示未加载的特殊/普通奇波 |
| 实验：导出地图 API（诊断） | 关 | - | 只读导出刷怪/刷新相关方法名到日志 |
| 实验：强制刷新地图对象 | 关 | - | 一次性：对最近怪物组执行 ResetObjectServerData → CreateServerData → RefreshMapObjectState → RequestRemoteDynamicObjects；怪物超过 200 时跳过 |
| 实验：HUD 标记测试 | 关 | - | 遍历 MapStore 特殊奇波列表，用 GetWorldMapCreatePos 取各自世界坐标并 SetSpecialMonsterPos，再 TriggerHud，验证全量本地 HUD 标记 |
| 包含首领 | 关 | - | 是否处理 `KiBoBoss` |
| 跳过宝箱怪 | 开 | - | 按配置名与 `blockedPetId` 排除拟态怪 |

## 实现说明

- 击杀走游戏自己的战斗管线：`SkillConfigManager.GetElement` 取伤害元素，`DamageElement.Parse` 构造，`Entity.Execute(IElement)` 执行。
- 保护目标用游戏原生 HP 锁：`AddLockHpData(percent, 10000, total)`，`percent = 设置值 × 100`（1% → 100）。多血条锁总血量。
- 特殊物种判定链：`configId → TDEnemy/TDEnemyPack → petId → TDPet.petrare >= rarePetRarity`（Profile 当前 8），另有 `protectedPet1..8` 显式 ID 兜底：`500220` 星云伊欧、`500313` 绒心布里尼。
- 超视距：`AzurWorld.get_MapMgr()`（静态）→ `MapManager.GetMapStore()` → `MapStore.m_specialPets`（回退 `m_specialPets_sunc`），每条 `Protocal.Cs.WorldSpecialMonster` 读 `get_objId` / `get_specialType` / `get_petId`，位置用 `WorldMapMgr.GetWorldMapCreatePos(objId, out Vector3)`。世界内用 `draw_entity_box3d` + `draw_entity_label` 画框与距离。
- 捕捉无冷却用 `EntityManager.<MainPlayer>k__BackingField` 静态句柄取玩家数据，写 `CatchCDBreakUpdate`、`catchCdTime`、`m_catchCoolDown`，并调用 `UpdateCatchCoolDown`；每次真正清零都会把“清除前/清除后”写进日志（`捕捉冷却清除：… -> …`），便于判断是客户端还是服务端在拦截。
- 伤害元素与公式 ID 来自 `profile/compatibility.profile.json`（`elementId 705283724`、`formulaId 104`）。

## 构建

需要 Cabbird SDK 安装目录（`lib/cmake/CabbirdSDK`）和 Visual Studio x64 工具链：

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64 `
  "-DCabbirdSDK_DIR=<Cabbird SDK 安装目录>/lib/cmake/CabbirdSDK"
cmake --build build --config RelWithDebInfo --parallel 8
```

产物在 `build/package/GamblersLife`，部署只需要 `manifest.json`、`plugin.dll`、`locales/`、`profile/`。

## 安装与启用

把构建产物 `package/GamblersLife` 整个文件夹放进 Cabbird 运行时的 `plugins` 目录，在插件管理器里启用“赌狗的命”。

## 风险与限制

- **超视距依赖 `MapStore.m_specialPets`。** 该列表由服务器下发，只包含特殊奇波（闪光/异色/星彩等），普通奇波不在里面；列表为空或方法形状变化时会写日志并停止该功能。
- **未加载的普通奇波打不到。** 这是游戏机制，不是开关问题。
- **捕捉冷却可能是服务端判定。** 客户端字段清零只对客户端逻辑有效；首次读取的日志能看到玩家数据是否真的取到。
- **传送是排队请求。** 宿主可能在下一帧被角色控制器或服务端纠正回原位。
- 与 CombatTools 不要同时开光环，会抢怪。
- 本插件包含来自 Cabbird 的 `plugin_support` 代码（`native_aura.hpp`、`native_runtime.hpp`，上游提交 `b2c3a74`），遵循 AGPL-3.0-only。
