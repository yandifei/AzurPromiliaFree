# 保留一滴血 · 文档

插件 id `laoyb114514.keep-one-hp`，当前版本 `0.0.1`，作者 `laoyb114514 / yandifei`。

## 文档索引

| 文档 | 内容 |
| --- | --- |
| [原理与修复](原理与修复.md) | 旧实现为什么只能锁普通怪、BOSS 为什么几秒后失效、修复后的三条链 |
| [BOSS 误判修复](BOSS误判修复.md) | 野外 BOSS 用 `EMonsterType.BOSS` 而非 `EEntityType.KiBoBoss`，以及定位过程 |
| [实体扫描与定位方法](实体扫描与定位方法.md) | 来自 GlobalExtermination/BuffTools 的可靠扫描/定位/注入方法清单，模块开发依据 |
| [锁血模式修正 per-bar](锁血模式修正per-bar.md) | 模块一实测时间线：total 锁不住 BOSS 的根因与 per-bar 修正 |
| [2026-12-31 dump 实证](2026-12-31_dump实证与预置锁血元素.md) | cabbird.unity.dump 用法与踩坑、准确签名、BOSS 自带的未激活 LockHpElement |
| [友爱团子锁血链路](友爱团子锁血链路.md) | 团子的运行时落点、两条元素路径、各类奇波的调度差异 |
| [友爱团子锁血链路实现](友爱团子锁血链路实现.md) | method hook 抓到的团子真实加锁调用与参数，以及复刻实现与踩坑 |
| [探针与验证](探针与验证.md) | 临时探针、采样字段、反汇编工具、实机验证清单 |
| [tools](tools/) | `rva_disasm.py`、`find_callers.py`，均以本机 dump 为输入 |

## 结论速记

- **普通奇波锁血已实机成功（5/5）**：`AddLockHpData(lower, 10000, total=true)`，
  只补不删；**世界 BOSS 团子可锁约 30–60 秒（实测），插件用同样参数却无效，差异待定位**。
- 旧实现：`AliveProperty.AddLockHpData` 只写本地字典，本机扣血时生效。
- BOSS 与多段血目标：血量由服务器 `OnServerDamageInfoSync` / `ApplyServerPhaseHp`
  直接 `SetHp` 写入，**不查锁字典**，客户端锁会被覆盖（已用调用扫描确证）。
- 团子的真实链路（method hook 实测）：`AddLockHpData(100, 0, true)` 以约 0.37 s
  反复重放，来自 `LockHpElement` 子元素；其载体是 `BuffElement cfg=300000`（`remote=0`）。
- 团子实测（hook + self→entityId 反查）：锁把目标压在 `664/66302` = **1.0015%**，持续 30 秒；
  参数为 `AddLockHpData(100, 0, true)`，纯客户端（`remote=0`）。
- 早期失败的真正原因：探针跟错目标；复刻里每 370 ms `Remove`+`Add` 制造了锁的空档。
- 正式实现已改为：**total 通道 + 只补不删**（读 `lockTotalHpPercent`，低于下限才加）。
- 详见 [友爱团子锁血链路实现](友爱团子锁血链路实现.md) 第 4.9 节。

## 三条锁血链

| 类别 | 判定 | 下限 | 主通道 |
| --- | --- | --- | --- |
| BOSS | `EEntityType.KiBoBoss` 或 `EMonsterType.BOSS` | 5% | `LockHpElement`（per-bar） |
| 特殊奇波 | `SpecialTypeParam != Normal` | 1（万分之 1） | `LockHpElement` + 原生兜底 |
| 普通奇波 | 其余敌对奇波 | 1 | 原生 `AddLockHpData`（本机结算足够） |

## 版本记录

| 版本 | 日期 | 变更 |
| --- | --- | --- |
| 0.0.1 | 2026-12-29 | 重写锁血链：BOSS 改用游戏自带锁血元素，新增类别分派、阶段重放、元素释放；作者补充 yandifei |

## 构建与部署

本机没有安装 CabbirdSDK 的 CMake 包，开发期直接用 MSVC 编译单文件插件：

```powershell
call "A:\Microsoft Visual Studio\Microsoft Visual Studio\VC\Auxiliary\Build\vcvars64.bat"
cl /nologo /std:c++20 /EHsc /O2 /LD `
   /I "B:\Cabbird\include" `
   /I "B:\AzurPromiliaFree\docs\科技强国\.temp\deps" `
   "B:\AzurPromiliaFree\docs\科技强国\KeepOneHp\plugin.cpp" `
   /Fe:plugin.dll
```

`/I ...\.temp\deps` 只为 `nlohmann/json.hpp`（`plugin_support` 间接头依赖）。
产物与 `manifest.json`、`locales/` 一起放到
`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\KeepOneHp\`，宿主会按文件监听热重载。


## 最新状态（2026-12-31 05:00）

- 世界 BOSS 锁血已实测成功（04:31 BOSS 93031 卡在 149/14876 = 1%；04:37 继续成功）。
- BOSS 判定不按名字：`monsterType == BOSS` 且 camp 为 Monster/Monster2，同时扫描
  `GetAllMonsters` 与 `GetKiBoBoss`。
- 锁参数：total（`total=true`）+ per-bar（`total=false`）各一条，`lower=100`（1%），只补不删。
- 04:37 后「怯影之翼(400070)会死、森彩灵蝶(400065)能锁」的根因：
  `EnsureLock` 找到目标自带的 LockHpElement 后跳过 raw 兜底，但直接调用
  `Execute` 并未产生锁（`lock=0 rows=0`）。已改为元素路径之后仍以实际
  `lockTotalHpPercent/lockHpPercent` 校验并补 raw 锁；热重载后 400070 恢复
  `lock=100/10000/100 rows=2`。
- 同时修正「已有更严格锁（如游戏加的 900=9%）时仍每 pass 追加 100 锁」的 rows 膨胀。
- 详情见 [友爱团子锁血链路实现](友爱团子锁血链路实现.md) 第 24 节。

## 世界 BOSS 锁血：结论（2026-12-31 07:50 更正）

| 项 | 结论 |
| --- | --- |
| 普通/特殊奇波锁血 | ✅ 可用（实机 5/5） |
| 世界 BOSS 锁血 | ❌ **尚未实现** |
| 死亡由谁决定 | 服务器下发 `OnEntityDead(fromServer=1)`，但**依赖客户端完成死亡流程** |
| 关键发现 | **拦截 `AliveEntity.OnDying/OnDead` 后，结算不提交：没有奖励、挑战次数不扣**（玩家实测） |
| 拦死亡流程的代价 | 出现共享血条的静止副本；血量只停在 15–30% |
| 当前代码 | 元素锁（`LockHp` 每 20 秒重建）+ 改包 + 各链路钩子；死亡拦截当前**未启用** |

> 完整的路线清单、每条的失败原因、以及**已废弃的错误说法**，见
> [路线全景与失败记录](路线全景与失败记录.md)。
> 该文档中的"错误说法"一节列出了本次研究里被数据推翻的判断，避免重复踩坑。

## 世界 BOSS 锁血：已成功（2026-12-31 08:00）

巨刺凶鸟（400064）实测：血量压到 `399/39931`（1%）后**不再死亡**，
全程无 `OnEntityDead`。成功关键在于两点：

1. 注入团子 BuffElement 时**清零捕获字节里的 `uniqueID`/`parentUniqueID`**
2. **不要用"玩家身上有 300000 就跳过"**——玩家本来就永久携带该元素

前置条件：`KeepOneHp-capture.bin` 存在（吃一次团子生成，192 字节）。
详细过程见 [路线全景与失败记录](路线全景与失败记录.md) 第 8、9 节。

> **更正（08:05）**：上面"已成功"仅在**巨刺凶鸟**上验证过。换角斗蜥失败，
> 原因是「最多 2 层」的门控把注入卡死（过期元素仍计数）。已改为 25 秒定时续期。
> 通用性需要重新验证后才能对外声明。详见路线文档第 10 节。