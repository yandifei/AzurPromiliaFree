# 赌狗的命（Gambler's Life）

Cabbird 独立插件 1.5.0，插件 ID `research.gamblers-life`。

刷了一周的蝴蝶没出？让插件替你清场：普通奇波全部打死，闪光/异色/星彩和特殊物种一律不杀、只压到设定百分比的血，并在画面里框出来、一键传送过去抓。打开“全图加载（实验）”后，角色站着不动也能让游戏把整张地图流式加载出来，逐个区域清过去。

## 运行流程

打开插件后默认启用，按设定的间隔循环：

1. 扫描游戏当前已加载的敌对奇波（`EntityManager.GetAllMonsters`）。
2. 普通奇波**一直打到死**才换下一只（单只内置 256 次安全上限），不再有“每轮目标数”限制，扫到多少处理多少。
3. 闪光 / 异色 / 星彩（`IsFlash`、`ColorfulId`、`SpecialParam`、`SpecialTypeParam`）用游戏自带的 HP 锁（`AliveProperty.AddLockHpData`）压到设定百分比（默认 1%），不会被打死。
4. 特殊物种（星云伊欧、绒心布里尼这类按 `TDPet.petrare` 或 Profile 显式 ID 判定的稀有奇波）**不杀**：整张已加载地图检测、不受范围限制，同样压到设定百分比。
5. 所有保护目标在世界里画 **方框 + 名字 + 距离**（特殊物种橙色，闪光/异色/星彩青色），窗口里每个目标有一个“传送到 …”按钮。
6. 同时持续清除捕捉冷却（`UpdateCatchCoolDown` + `catchCdTime`），抓的时候不用等。
7. 插件停用或游戏退出时释放所有 HP 锁、恢复 AOI 中心、清空标记。

## 全图加载（实验）

游戏只把 AOI 范围内的怪加载出来，所以“全图”不能靠实体列表。插件默认就按全图设计：没有“范围”选项，也不区分“已加载/未加载”开关，常驻开启“全图加载（人不动，实验）”。

- 以角色位置为中心，按设定的半径和步长生成网格，由近到远排列
- 每 2 秒把世界流式加载中心（`WorldAOIMgr.UpdateAOI`，自由相机用的同一个入口）移到下一个点
- 角色不动，游戏把该区域加载出来，主循环立刻清掉普通怪、保护目标压到设定百分比并记录
- 遍历结束后 AOI 中心恢复到角色脚下

半径越大、步长越小，覆盖越全，但加载压力越大。窗口里的“全图加载 3/81”是进度；显示“未开始”表示插件没启用或还没开始遍历。如果进度在走、击杀数不涨，说明当前游戏版本的怪物不是按客户端 AOI 同步的，这个模式只会加载地形/场景。

## 参数

| 设置 | 默认 | 范围 | 说明 |
| --- | --- | --- | --- |
| 启用 | 开 | - | 插件总开关 |
| 间隔（秒） | 1.0 | 0.2–5 | 每轮扫描间隔 |
| 保留血量（%） | 1.0 | 0.1–50 | 保护目标压到的最大生命百分比，可手动输入 |
| 捕捉无冷却 | 开 | - | 持续清捕捉冷却 |
| 保护闪光、异色、星彩（不杀） | 开 | - | 关闭后闪光/异色/星彩也会被杀 |
| 全图加载（人不动，实验） | 开 | - | 移动 AOI 中心，遍历地图区块 |
| 全图加载半径（米） | 800 | 200–3000 | 以角色为中心的覆盖半径 |
| 加载步长（米） | 200 | 100–500 | 网格间距，越小越细 |
| 包含首领 | 关 | - | 是否处理 `KiBoBoss` |
| 跳过宝箱怪 | 开 | - | 按配置名与 `blockedPetId` 排除拟态怪 |

## 实现说明

- 击杀不是删除实体，而是走游戏自己的战斗管线：`SkillConfigManager.GetElement` 取伤害元素，`DamageElement.Parse` 构造，`Entity.Execute(IElement)` 执行。与 CombatTools 杀戮光环、ExplorationTools 巡回、RouteCapture 击杀模式是同一条路径。
- 普通目标单次选中后连续执行伤害直到死亡或 256 次上限；保护目标连续执行到 HP 锁下限。两者都不再有“每轮目标数”或“每目标攻击段数”限制。
- “保留血量”用游戏原生 HP 锁：`AddLockHpData(percent, 10000, total)`，`percent = 设置值 × 100`（1% → 100）。多血条敌人锁定总血量，避免只锁住当前血条。
- 特殊物种判定链：`configId → TDEnemy/TDEnemyPack → petId → TDPet.petrare >= rarePetRarity`，阈值写在 Profile 的 `rarePetRarity`（当前 8）。Profile 里另有 `protectedPet1..8` 显式 ID 兜底：`500220` 星云伊欧、`500313` 绒心布里尼。
- ESP 标记用 `cabbird.unity.entities` 的相机快照 + `cabbird.ui` 的 `draw_entity_box3d` / `draw_entity_label`；只有当前已加载的实体会有标记。
- 传送按钮调用 `cabbird.unity.player-teleport`，请求排队交给游戏线程，实际落点由宿主复检。
- 捕捉无冷却用 `EntityManager.<MainPlayer>k__BackingField` 静态句柄取玩家数据（与 CombatTools 相同），再写 `CatchCDBreakUpdate`、`catchCdTime`、`UpdateCatchCoolDown`。
- 全图加载用 `AzurWorld.get_AOI()` + `WorldAOIMgr.UpdateAOI(Vector3)`；只移动流式中心，不写角色位置。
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

注意：该运行时的 `config/plugin-enablement.json` 是 `defaultEnabled: false`，新插件默认禁用，必须在插件管理器里手动打开。

## 风险与限制

- **没有每轮数量上限后，一轮的伤害调用次数会随已加载怪物数量增长**，怪特别多时可能掉帧；可以把间隔调大或勾选“包含首领”关闭来降低压力。
- **全图加载是实验功能。** 只移动 AOI 中心；如果服务器按角色位置而不是 AOI 同步怪物，远处区域不会有怪。遍历时可能卡顿或画面跳变，随时可以关掉，插件会恢复 AOI。
- **服务端是否采纳伤害未验证。** 伤害用 `SkillVerifyTypeGM` 构造验证信息，服务端可能接受、丢弃或回滚；账号风险自担。
- **传送是排队请求。** 宿主可能在下一帧被角色控制器或服务端纠正回原位。
- **与 CombatTools 不要同时开光环。** 两边都会枚举同一批怪、各自锁定/攻击，容易抢怪。
- 本插件包含来自 Cabbird 的 `plugin_support` 代码（`native_aura.hpp`、`native_runtime.hpp`，上游提交 `b2c3a74`），遵循 AGPL-3.0-only。感谢 Cabbird / Sakuya 的实现。
