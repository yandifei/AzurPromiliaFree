# 首领战斗 CG 屏蔽：研究、实现与实测

> 插件：`yandifei.global-extermination`
> 作者：yandifei
> CG 屏蔽版本：0.23.4
> 最终点位版本：0.23.6
> 实测日期：2026-12-15
> 状态：CG 屏蔽三只首领专项实测通过；0.23.5 完成新芽山谷 5 只日boss全量测试
> 模块状态：灭杀首领模块 0.23.8 已结案（2026-12-15）

---

## 1. 摘要

首领（角斗蜥、铁鬃霸主、巨刺凶鸟）进入战斗前会强制播放一段剧情 CG。此前 0.22.0 尝试调用
`StoryManager.SkipStory()`，0.23.0 改为持续重试 `PageStory` 页面跳过；这两种方式都仍然要
“先进入剧情，再跳过”，用户希望的是**不进入 CG，直接触发 boss 挑战并亮血条**。

0.23.4 改为在剧情入口 `StoryManager.PlayStory` 处做前置拦截：

```text
首领目标出现
  -> 武装 story suppress
StoryManager.PlayStory 被调用
  -> 不调用原函数，剧情完全不启动
  -> 保存它的 onRealEnd 结束回调
下一个插件 tick
  -> 用默认 StoryRealEndCallbackParam 调用 onRealEnd(true, param)
  -> boss 遭遇流程按“剧情已结束”继续
```

2026-12-15 在“新芽山谷 + 灭杀首领”下实测：

- 巨刺凶鸟（6110005）、角斗蜥（6110004）、铁鬃霸主（6110003）的剧情全部被前置拦截；
- 没有出现 `boss story playing=1`，没有 CG；
- 三只首领都进入战斗并被击杀，地图显示“累计击杀 3”；
- 用户确认战斗次数实际扣除了。

这不再是“跳过 UI”的时序技巧，而是直接拦截游戏的剧情入口，并用游戏自己的结束回调恢复遭遇流程。

---

## 2. 问题背景

### 2.1 强制 CG 的来源

0.21.0 / 0.22.0 日志已经确认，三只首领的强制剧情来自 `StoryManager`：

| 首领 | 标识 | 剧情 ID |
| --- | --- | --- |
| 铁鬃霸主 | petId 500231 | 6110003 |
| 角斗蜥 | petId 500042 | 6110004 |
| 巨刺凶鸟 | petId 0，spawner 99013 | 6110005 |

此前日志中会出现：

```text
boss story playing=1 id=6110003
boss story playing=0 id=0
```

### 2.2 为什么“跳过”不够

0.22.0 第一次检测到剧情时调用：

```text
StoryManager.SkipStory()
```

它返回了 true，但剧情仍完整播放。反汇编和后续行为确认：

```text
SkipStory()
  -> SkipToStop()
  -> SetSkipTag()
```

`SkipStory` 只是设置“跳到这里”的标记，并不是立刻结束剧情；而 `PageStory` 路径只有在页面
准备好后才可用。0.23.0 改成每 0.5 秒重试 `PageStory` 后可以跳过，但用户仍然会先看到剧情，
再等页面和跳转生效。这个体验不满足“不要进入 CG”。

### 2.3 需求

```text
不要 CG 画面
不要“进入后再跳过”
直接让 boss 挑战开始，boss 血条正常出现
击杀、击杀计数、每日战斗次数扣减都不能被破坏
```

---

## 3. 关键研究

### 3.1 剧情表：TDStory

通过运行时探针对 6110003 / 6110004 / 6110005 读取 `TDStoryTable.GetData(int)`：

```text
story probe id=6110003 rowId=6110003 type=3 isSkip=1 isRepeat=1
  hideStoryUI=0 hideHud=0 isAuto=1 prepareType=0 mapId=0
story probe id=6110004 ...
story probe id=6110005 ...
```

相关字段：

```text
TDStory.get_storyType()   -> int
TDStory.get_isSkip()      -> int
TDStory.get_isRepeat()    -> int
TDStory.get_hideStoryUI() -> int
TDStory.get_hideHud()     -> int
TDStory.get_isAuto()      -> int
TDStory.get_prepareType() -> int
TDStory.get_mapId()       -> int
```

`StoryType` 的值：

```text
NormalStory     = 0
NpcDialog       = 1
FreedomDialog   = 2
TimelineStory   = 3
Video           = 4
```

三只首领的剧情都是：

- `type=3`：`StoryType.TimelineStory`；
- `isSkip=1`：剧情本身允许跳过；
- `isRepeat=1`：可以重复播放；
- `isAuto=1`：自动播放；
- `hideStoryUI=0`、`hideHud=0`。

这证明了 0.22.0 跳过失败不是“游戏不允许跳过”，而是调用时机不对：页面还没就绪，或
`SkipStory` 只设置了 skip tag，没有立刻结束剧情。更重要的是，`TDStory` 里没有一个能直接
“禁止整段 Timeline 播放”的开关；`hideStoryUI` 从字段语义上只是控制 Story UI 的显示，
不等同于禁止整段 Timeline 的镜头和演出。因此要在入口处把剧情本身拦掉。

### 3.2 剧情入口：StoryManager.PlayStory

`docs/IL2CPP导出/probe_Story.txt` 中的签名：

```text
StoryManager.PlayStory(
    System.Int32 storyId,
    Action<System.Boolean,Lens.Gameplay.Story.StoryRealEndCallbackParam> onRealEnd,
    System.Boolean,
    Action<Lens.Gameplay.Story.StoryReturnParam>,
    Action<Lens.Gameplay.Story.StoryReturnParam>,
    Action<Lens.Gameplay.Story.StoryReturnParam>,
    Lens.Gameplay.Story.StoryCallPlayParam,
    System.Boolean,
    Action<System.Boolean>,
    Func<System.Boolean>)
```

第 2 个参数就是剧情真正结束时的回调。调用方（`PlayStoryBehaviour`、`CanvasNodes.PlayStory`、
FlowCanvas/Blueprint 的 PlayStory 节点等）依赖这个回调继续后续流程。只要在 PlayStory
真正开始播放之前不调用原函数，而是“手工完成”这个回调，调用方就会认为剧情已经结束。

### 3.3 结束参数的结构

```text
Lens.Gameplay.Story.StoryRealEndCallbackParam
  int stopTag                   // 0x10
  StoryReturnParam endParam     // 0x18

Lens.Gameplay.Story.StoryReturnParam
  List<CharacterInfo> CharacterInfos  // 0x10
  int EndTag                          // 0x18
  int CameraBlendTag                  // 0x1C
  int CameraBlendTimeMs               // 0x20
  AnimationCurve CameraBlendCurve     // 0x28
  int CameraResetTag                  // 0x30
  int SkipTag                         // 0x34
```

反汇编证据（`GameAssembly.dll`，ImageBase `0x180000000`）：

- `StoryRealEndCallbackParam..ctor`，RVA `0x5FABE90`：在偏移 0x18 创建并保存一个
  `StoryReturnParam`。所以 `new StoryRealEndCallbackParam()` 自带一个有效的默认
  `endParam`，不是 null。
- `PlayStoryBehaviour.OnPlayEnd(bool, StoryRealEndCallbackParam)`，RVA `0x1A4A360`；
- `CanvasNodes.PlayStory.PlayEnd(bool, StoryRealEndCallbackParam)`，RVA `0x2486A20`；
  两者都会读取参数对象偏移 0x18 的 `endParam`，并对它做空值检查。

这就是“可以手工调用 onRealEnd”的基础。

### 3.4 Hook 基础设施

使用 Cabbird 的 `cabbird.unity.method-hook` 服务，对 `StoryManager.PlayStory` 安装 detour：

```text
CabbirdUnityMethodHookServiceV1
  create(...)
  begin_callback(user, hook_handle, &lease)
  with_runtime(user, lease, CabbirdIl2CppCallbackV2, user)
  end_callback(user, lease)
```

其中 SDK 注释明确说明：

```text
Borrow V2 only during a live callback lease on the observed Game thread.
Background detours receive PERMISSION_DENIED and must pass through.
```

因此不能直接在 detour 里调用托管方法，正确方式是：

1. 用 `begin_callback` 拿到活动租约；
2. 用 `with_runtime` 在 Game 线程借用 IL2CPP API；
3. 在 `with_runtime` 的回调里为 `onRealEnd` 创建 GC handle；
4. detour 返回，不播放剧情；
5. 下一个插件 tick 再用 IL2CPP API 取回委托并调用 `onRealEnd(true, param)`；
6. 释放 GC handle。

这样既满足宿主权限模型，也避免了在 `PlayStory` 调用栈里同步重入调用方。

---

## 4. 最终实现（0.23.4）

### 4.1 总体流程

```text
TickSettle 找到 Boss 目标
  -> bossCategory && targets > 0 && storyHookActive
  -> storySuppressArmed = true
  -> storySuppressUntilMs = now + 15s
  -> storySuppressAttemptedId = -1   // 防止本次 visit 重复武装

游戏 AI/流程调用 StoryManager.PlayStory
  -> StoryPlayDetour
  -> 检查 armed / onRealEnd / storyId / 时间窗口
  -> begin_callback 拿租约
  -> with_runtime -> SuppressStoryHookCallback
       -> 找到委托的 Invoke(bool, StoryRealEndCallbackParam)
       -> il2cpp_gchandle_new(onRealEnd, false)
       -> pendingStoryDelegate = handle
       -> pendingStoryId = storyId
  -> 不调用原函数
  -> 结束回调租约

下一个插件 Tick（在 running 判断之前）
  -> ProcessSuppressedStory
  -> il2cpp_gchandle_get_target(handle)
  -> new StoryRealEndCallbackParam
  -> Invoke(true, param)
  -> 释放 GC handle
  -> 游戏流程继续，boss 挑战开始
```

### 4.2 武装条件

`TickSettle` 中：

```text
bossCategory = visitBoss && BossRouteCategory(c)
if (bossCategory && targets > 0 && storyHookActive)
   if (storySuppressAttemptedId == 0 && !storySuppressArmed)
      storySuppressArmed = true
      storySuppressUntilMs = now + 15000ms
      storySuppressAttemptedId = -1
      log "boss story suppress armed"
```

- 只在“已到达首领点且发现首领实体”后武装，不干扰普通小怪和普通地图剧情；
- 15 秒窗口足够覆盖 0.5 秒左右出现的首领剧情；
- `storySuppressAttemptedId` 在本次 visit 只武装一次，避免同一 visit 里反复尝试；
- 每次切换到新的首领点（`StartCurrent` / 下一次 visit）时清理这些状态。

### 4.3 拦截与回调保存

`StoryPlayDetour` 的 native ABI（实例方法）为：

```cpp
void __fastcall StoryPlayDetour(
    void* self, int storyId, void* onRealEnd, bool flag3,
    void* loadCb, void* beginCb, void* endCb, void* playParam,
    bool flag8, void* startCb, void* canStartCb, const Method* method) noexcept;
```

守卫条件：

```text
storyHookActive
storySuppressArmed
onRealEnd != nullptr
storyId > 0
hooks->with_runtime != nullptr
当前时间在 15 秒窗口内
```

满足时：

- 不调用 `original`，剧情不会加载、不会创建 Timeline 页面；
- `SuppressStoryHookCallback` 先用 `Runtime`/反射找到委托的 `Invoke` 方法，确认回调可调用；
- 用 `il2cpp_gchandle_new` 创建 GC handle，把委托延寿到下一个 tick；
- 记录 `pendingStoryDelegate` 和 `pendingStoryId`；
- 任何一步失败都不拦截，回退调用原 `PlayStory`。

### 4.4 下一帧调用 onRealEnd

`ProcessSuppressedStory` 在 `Tick` 的前段执行（在 `if (!running) return` 之前），因此即使
循环停止，待处理的结束回调也会被完成。

```text
handle = pendingStoryDelegate.exchange(0)
delegate = il2cpp_gchandle_get_target(handle)
param = new StoryRealEndCallbackParam      // 内部自动创建 StoryReturnParam
Invoke(delegate, true, param)
il2cpp_gchandle_free(handle)
log "boss story suppressed id=..."
```

使用 `true` 表示剧情正常结束。`StoryRealEndCallbackParam` 使用默认构造，`endParam` 是一个
默认 `StoryReturnParam`（EndTag / SkipTag / CameraBlendTag 都为默认 0）。

本次三只首领实测表明，这个默认结束参数足以让后续 boss 挑战正常开始。

### 4.5 失败回退

以下情况会回退为原 `StoryManager.PlayStory`：

```text
begin_callback 租约失败
with_runtime 失败
委托找不到 Invoke
GC handle 创建失败
```

回退后仍保留 0.23.0 的 `PageStory` 持续跳过逻辑，作为第二层兜底。换句话说：

```text
首选：前置屏蔽 + 手工结束回调（不出现 CG）
兜底：如果屏蔽失败，让剧情正常开始，再由 PageStory 路径跳过
```

### 4.6 清理

- 插件卸载时释放 story hook；
- 对尚未处理的 `pendingStoryDelegate`，在 `CleanupTick` 中先尝试调用并释放；
- 再兜底释放残留 GC handle，避免泄漏。

### 4.7 代码位置

| 位置 | 作用 |
| --- | --- |
| `plugin.cpp` 中 `Context` 的 `storyHook` / `pendingStoryDelegate` / `storySuppress*` | hook 与待处理状态 |
| `InstallStoryHook` | 安装 `StoryManager.PlayStory` 的唯一 hook |
| `StoryPlayDetour` | 拦截入口，决定是否屏蔽 |
| `SuppressStoryHookCallback` | 在 `with_runtime` 租约内校验 Invoke 并创建 GC handle |
| `ProcessSuppressedStory` | 下一个 tick 调用 `onRealEnd(true, param)` |
| `TickSettle` 的武装分支 | 首领目标出现后开启 15 秒窗口 |
| `Tick` 首次加载 / `CleanupTick` | hook 安装、重试、卸载与 GC handle 清理 |
| `RefreshStoryState` / `TrySkipBossStory` | 保留的 PageStory 兜底路径 |
| `ProbeStoryTable` | 每轮加载一次的剧情表诊断探针 |

---

## 5. 实测结果

### 5.1 测试条件

```text
时间：2026-12-15 00:25（本地时间；日志 UTC 16:25）
地图：新芽山谷
模式：灭杀首领
插件：0.23.4
游戏进程：48932
```

### 5.2 关键日志

```text
2026-12-14T16:25:18.807593Z  boss story suppress armed
2026-12-14T16:25:18.807611Z  boss target found routePet=0 pet=0 ... pos=207.199997,275.263611,168.600006
2026-12-14T16:25:18.828104Z  boss refine teleport to 207.199997,274.900513,168.600006
2026-12-14T16:25:19.029811Z  boss story suppressed id=6110005
...
2026-12-14T16:25:22.626427Z  boss refine teleport to 210.560059,275.037903,165.755875
2026-12-14T16:25:27.678972Z  spot end still-alive=0 gone=1

2026-12-14T16:25:31.533194Z  boss story suppress armed
2026-12-14T16:25:31.533216Z  boss target found routePet=500042 pet=500042 ...
2026-12-14T16:25:31.607567Z  boss story suppressed id=6110004
2026-12-14T16:25:41.025252Z  spot end still-alive=0 gone=1

2026-12-14T16:25:43.101905Z  boss story suppress armed
2026-12-14T16:25:43.101923Z  boss target found routePet=500231 pet=500231 ...
2026-12-14T16:25:43.900287Z  boss story suppressed id=6110003
2026-12-14T16:25:45.030182Z  boss refine teleport to -153.927658,103.678215,-324.128113
2026-12-14T16:25:52.760371Z  spot end still-alive=0 gone=1
2026-12-14T16:25:52.760393Z  地图 新芽山谷 已清空 累计击杀 3
```

### 5.3 结果汇总

| 首领 | 剧情 ID | 结果 | 最后 refine 点位 |
| --- | --- | --- | --- |
| 巨刺凶鸟 | 6110005 | `boss story suppressed`，击杀，`gone=1` | 210.560059, 275.037903, 165.755875 |
| 角斗蜥 | 6110004 | `boss story suppressed`，击杀，`gone=1` | 92.285995, 133.215912, -477.743011 |
| 铁鬃霸主 | 6110003 | `boss story suppressed`，击杀，`gone=1` | -153.927658, 103.678215, -324.128113 |

- 本次测试中没有出现 `boss story playing=1`；
- 三只首领的 `boss story suppressed` 距各自 `boss target found` 约 0.07–0.80 秒；
- 击杀流程和 `spot end still-alive=0 gone=1` 正常；
- 用户确认战斗次数实际扣减。

原始日志：

- [2026-12-15_boss_0.23.4_events.jsonl](测试日志/2026-12-15_boss_0.23.4_events.jsonl)
- 测试说明：[2026-12-15_boss_0.23.4说明.md](测试日志/2026-12-15_boss_0.23.4说明.md)

---

## 6. 首领第一段瞬移点位：0.23.5 全量测试与 0.23.6 矫正

### 6.1 0.23.5 曾短暂使用“最后 refine”作为第一段

用户此前要求把三只首领的第一段瞬移点改为 0.23.4 实测中的最后 refine 点位，0.23.5 按此
写入了 `kBossCenterSeeds` / `kExtraBossSeeds`。随后 0.23.5 的全量首领测试证明：

```text
最后 refine = 战斗中 boss 移动后的位置
首次 boss target found = boss 第一次出现的位置
```

“最后 refine”不一定适合作为第一段传送点；第一段应使用首次 target。

### 6.2 0.23.5 全量测试（新芽山谷 5 只日boss）

```text
地图：新芽山谷
模式：灭杀首领
路线：live boss route scene 100 visits=5
结果：5 只全部击杀，地图累计击杀 5
```

| 顺序 | 首领 | 标识 | 首次 target | 首次 playerDist | 最后 refine |
| --- | --- | --- | --- | --- | --- |
| 1 | 森彩灵蝶 | petId 500185 | -301.519989, 157.442993, 167.339996 | 17.063019 | -298.765930, 157.442993, 161.529373 |
| 2 | 巨刺凶鸟 | spawner 99013 | 207.199997, 275.309998, 168.600006 | 14.079384 | 209.523331, 275.015930, 167.516769 |
| 3 | 怯影之翼 | petId 500360 | -700.000000, 101.580620, 196.000000 | 2.583097 | -692.197876, 101.592628, 192.940491 |
| 4 | 铁鬃霸主 | petId 500231 | -154.110001, 103.612999, -326.540009 | 5.089126 | -153.484009, 103.624008, -325.863800 |
| 5 | 角斗蜥 | petId 500042 | 92.285995, 133.281021, -477.743011 | 26.909749 | 91.277077, 133.201630, -476.680573 |

完整测试记录见 [2026-12-15 新芽山谷全量首领测试](测试日志/2026-12-15_boss_0.23.5_fullmap说明.md)。

### 6.3 0.23.6/0.23.7 seed 矫正

0.23.6 已把五只首领的第一段 seed 全部改为上表的“首次 target”：

```text
plugin.cpp
  kBossCenterSeeds
    500185 森彩灵蝶 = -301.519989, 157.442993, 167.339996
    500360 怯影之翼 = -700.000000, 101.580620, 196.000000
    500231 铁鬃霸主 = -154.110001, 103.612999, -326.540009
    500042 角斗蜥   =  92.285995, 133.337997, -477.743011
  kExtraBossSeeds
    99013 巨刺凶鸟  = 207.199997, 275.309998, 168.600006
```

其中 500185、500360 之前没有显式 seed，使用的是静态路线点；0.23.6 把它们显式写入
`kBossCenterSeeds`，避免以后数据表变化时第一段漂移。

0.23.7 根据 0.23.6 第二轮测试，把角斗蜥 seed 从首次 target 改为第二次传送点
`92.285995, 133.337997, -477.743011`；森彩灵蝶第二次传送点与 seed 完全相同，数值不变。

### 6.4 第二次传送是另一个问题

本轮即使 seed 已经落在 boss 上（森彩灵蝶 routeDist=0.000000、角斗蜥 routeDist=0.065109），
第一次传送后发现目标时 `playerDist` 仍然分别达到 17.06m 和 26.91m，于是 kill 阶段的
`playerDist > 4m` refine 再次触发。巨刺凶鸟、铁鬃霸主也有同样现象；怯影之翼本轮
`playerDist=2.58m`，没有立即触发。

因此：

```text
0.23.6 修正的是“第一段 seed 瞄错”
“第一次传送后本地玩家未到位”导致的第二次传送仍然存在，需要单独处理
```

击杀阶段仍保留 refine 到 boss 当前坐标，因此移动型首领依然能被跟踪。

---

## 7. 边界、风险与后续

### 7.1 默认结束参数

当前使用默认 `StoryRealEndCallbackParam`（`EndTag=0`、`SkipTag=0`、`CameraBlendTag=0`）。
在新芽山谷三只首领上验证通过；但不同场景/不同首领的 Flow 节点可能依赖故事自然结束时的
特定 EndTag/SkipTag。若后续首领出现“CG 屏蔽了但战斗没开始”，下一步应：

1. 先做真实结束参数抓取：让剧情自然结束，记录 `StoryRealEndCallbackParam` 字段；
2. 或改为按首领白名单保存各自期望的结束参数；
3. 或退回 PageStory 早期强制 `DoSkipStory` 的方案，仍保留“无可见 CG”目标。

### 7.2 15 秒窗口

拦截依赖“目标出现后 15 秒内发生第一次 PlayStory”。如果某首领的剧情在目标被插件发现之前
就已经触发，或延迟超过 15 秒，会错过窗口。日志中可通过以下标志判断：

```text
boss story suppress armed
boss story suppressed id=...
boss story suppress failed id=...
```

### 7.3 一次 visit 只拦截一次

`storySuppressAttemptedId` 在本次 visit 只武装一次；如果某首领后续还有第二段 CG，第二段
会走 PageStory 跳过兜底，而不是无 CG 前置屏蔽。当前三只首领都只有一段强制剧情。

### 7.4 可能误伤窗口内其他剧情

武装后，如果 15 秒窗口内出现与本首领无关的 PlayStory，同样会被拦截。当前测试没有出现
该情况。未来可以在武装时增加白名单（按 `TDStory.storyType == TimelineStory`、故事 ID 或
触发源）以进一步收窄。

### 7.5 回调异常风险

如果在剧情已被屏蔽后，下一帧 `onRealEnd` 调用抛出异常，游戏内可能看不到剧情且遭遇无法
继续。当前代码会：
- 在 hook 阶段预校验 `Invoke`；
- 使用 `StoryRealEndCallbackParam` 默认构造，保证 `endParam` 非空；
- 记录 `boss story suppress callback failed`；
- 清理 GC handle。

本次实测未出现。若未来出现，可考虑保存完整的原始 PlayStory 参数，以便在回调失败时重播。

### 7.6 对话/视频类剧情

当前方案针对 `TimelineStory` 首领演出。`NpcDialog`、`FreeDialog`、`Video` 等剧情如果走
`StoryManager.PlayStory` 也能被同一 hook 拦截，但默认结束参数和后续 Flow 的兼容性需要单独
验证。

---

## 8. 研究意义

这次实现的价值不只是“跳过更快”，而是找到了一种通用的强制演出处理方式：

1. **从“UI 跳过”升级为“入口拦截”**
   跳过页面需要等页面创建、权限和动画状态，必然先进入 CG；在 `PlayStory` 入口拦截可以
   让 Timeline 从源头上不启动。

2. **用游戏自己的结束回调恢复流程**
   不是绕过剧情后硬塞一个战斗或强行改状态，而是完成调用方传入的 `onRealEnd`，让遭遇、
   任务、Flow 节点按原逻辑继续。这保住了服务端/挑战次数等状态。

3. **验证了 Hook + 延迟托管回调的可行模式**
   `begin_callback` 租约 + `with_runtime` 借用 IL2CPP + GC handle 跨 tick 保存委托，
   这个组合可以复用于其他“native hook 需要调用托管回调”的场合。

4. **提供了可复用的分析模板**
   先读 Story 表确认故事类型和 isSkip/isRepeat/isAuto，再找 PlayStory 签名和结束回调
   结构，最后选择入口拦截而不是 UI 重试。对后续场景（例如第二张地图）可按同样流程扩展。

---

## 9. 验证方法

启动游戏并加载插件后：

```powershell
$log = "A:\AzurPromilia\Cabbird-runtime\Cabbird\logs\cabbird-runtime.jsonl"
Select-String -Path $log -Pattern '"plugin_id":"yandifei.global-extermination"' |
  Where-Object { $_.Line -match 'boss story suppress|boss story playing|boss target found|boss refine teleport|spot end|已清空' } |
  Select-Object -Last 80
```

关键判断：

```text
boss story hook active                       // hook 安装成功
boss story suppress armed                    // 到达首领后武装成功
boss story suppressed id=611000X             // 剧情被前置拦截
boss story playing=1                         // 不应再出现
spot end still-alive=0 gone=1                // 击杀成功
地图 新芽山谷 已清空 累计击杀 3             // 流程结束
```

测试建议只勾选：

```text
新芽山谷
灭杀首领
```

---

## 10. 相关文件

- 插件源码：[plugin.cpp](../plugin.cpp)
- 首领模块开发记录：[灭杀首领模块开发.md](灭杀首领模块开发.md)
- 瞬移机制与点位表：[首领传送机制.md](首领传送机制.md)
- 探针与数据结构：[探针与数据结构.md](探针与数据结构.md)
- Story dump：[IL2CPP导出/probe_Story.txt](IL2CPP导出/probe_Story.txt)
- PageStory dump：[IL2CPP导出/probe_PageStory.txt](IL2CPP导出/probe_PageStory.txt)
- 本次实测日志：[测试日志/2026-12-15_boss_0.23.4_events.jsonl](测试日志/2026-12-15_boss_0.23.4_events.jsonl)
- 本次实测说明：[测试日志/2026-12-15_boss_0.23.4说明.md](测试日志/2026-12-15_boss_0.23.4说明.md)
- 0.23.5 全量首领测试日志：[测试日志/2026-12-15_boss_0.23.5_fullmap_events.jsonl](测试日志/2026-12-15_boss_0.23.5_fullmap_events.jsonl)
- 0.23.5 全量首领测试说明：[测试日志/2026-12-15_boss_0.23.5_fullmap说明.md](测试日志/2026-12-15_boss_0.23.5_fullmap说明.md)
- 0.23.6 第二轮测试日志：[测试日志/2026-12-15_boss_0.23.6_events.jsonl](测试日志/2026-12-15_boss_0.23.6_events.jsonl)
- 0.23.6 第二轮测试说明：[测试日志/2026-12-15_boss_0.23.6说明.md](测试日志/2026-12-15_boss_0.23.6说明.md)

## 11. 版本记录

```text
0.23.4  实现 StoryManager.PlayStory 前置屏蔽 + onRealEnd 手工完成
        已实测通过：三只首领无 CG、可击杀、战斗次数扣减

0.23.5  按用户要求临时把三只首领的第一段瞬移点位改为 0.23.4 最后 refine 位置
        随后完成新芽山谷 5 只日boss全量测试：5/5 击杀，地图累计击杀 5
        测试证明“最后 refine”是战斗移动位置，不一定是首次出现位置

0.23.6  将 500185 森彩灵蝶、500360 怯影之翼、500231 铁鬃霸主、
        500042 角斗蜥、99013 巨刺凶鸟的第一段 seed 全部改为首次 target
        第二次传送（playerDist refine）作为独立问题保留

0.23.7  0.23.6 第二轮测试后，按“第二次传送点”修正：
        角斗蜥 y 改为 92.285995, 133.337997, -477.743011
        森彩灵蝶第二次传送点与 seed 相同，数值不变

0.24.7  每周首领取入 BossRouteCategory，复用 Story/CG hook 与 BossField 探测；
        实测柯瑞夏 CG id=6110009、阿玛尔蒂亚 CG id=6110014 被 suppressed，
        两位 weekly 均击杀、挑战次数扣减；BossField probe field=none。
        实测每周刷新间隔 1 分钟，0.24.8 将 weekly 循环冷却设为 60 秒。
```
