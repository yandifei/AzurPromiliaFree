# 小boss 灭杀与挑战次数研究

> 作者：yandifei
> 日期：2026-12-12
> 目标：搞清「本日剩余挑战次数 5/5」为什么击杀后不变，以及小boss 到底该怎么打。

---

## 1. 先回答：开放世界击杀是什么意思

游戏里同一个名字的小boss 有两层：

```text
开放世界实体：地图上能看见、能被打的普通实体
首领挑战：从入口进入的挑战副本/战斗，有每日 5 次次数
```

当前插件做的是第一层：

```text
传送到 b 刷新点 / 移动 AOI 到 b 刷新点
  -> 加载开放世界实体
  -> 按 Elite 过滤
  -> Strike
```

它打的是开放世界里的同名/附近实体，**没有进入首领挑战**。所以：

- 客户端可能确实击杀了某个怪；
- 但服务器没有收到“开始挑战/完成挑战”；
- 挑战次数 `BossRefreshInfo.refreshCount` 不会扣；
- 地图仍然显示 5/5。

这就是“开放世界击杀不消耗挑战次数”的意思。

---

## 2. 0.9.4 实测证据

```text
19:29:43 fixed boss route scene 100 visits=10
19:29:46 spot kills +2
19:29:57 spot kills +11
19:30:33 地图 新芽山谷 已清空 累计击杀 13
```

`nearby` 里是：

```text
500133/t14/c0
500134/t14/c0
500023/t14/c0
500047/t14/c0
500046/t14/c0
```

全是 `c0` 普通，没有小boss 的 `c1`。说明：

- b 刷新点加载到的是开放世界普通怪；
- 挑战boss 根本没有进入战斗；
- 所以既没有“挑战次数变化”，也没有真正的小boss 击杀记录。

---

## 3. dump 到的相关接口

### 3.1 BossRefreshInfo

```text
Protocal.Cs.BossRefreshInfo:
  bossId           uint
  refreshCount     uint
  lastRefreshTime  ulong
```

### 3.2 MapService

```text
SyncBossRefreshInfos(IList<BossRefreshInfo>, int)
GetBossRefreshCount(int scene, uint bossId) -> uint
TryGetBossRefreshCount(int scene, uint bossId, out uint)
RequestRemoteBossRefreshInfos(int scene)
```

### 3.3 挑战/入口相关

```text
EWorldObjectType.AffixBoss
EWorldObjectType.WeeklyBossEntrance
BossCoffinItem
EntityManager.CreateKiBoBossEntity(CreateKiBoBossData, ...)
EnemyUnit.GetKiboBossCreateData()
```

`AffixBoss` / `WeeklyBossEntrance` / `BossChallenge` 在 dump 中没有独立类（只有同名字段/枚举），说明挑战入口更多是 **UI/交互/服务器协议**，不是一个可直接调用的 `StartBossChallenge()` 方法。

---

## 4. 为什么切图回来还是 5/5

`refreshCount` 是服务器角色数据：

- 客户端切图、重载不会改；
- 只有服务器处理“开始挑战/完成挑战”才扣；
- 开放世界击杀不会触发这个流程。

---

## 5. 真正要打小boss，需要什么

```text
1. 找到该小boss 的挑战入口（地图图标/NPC/传送点）
2. 触发交互，客户端发“开始挑战”
3. 服务器扣 refreshCount，进入挑战场景/生成挑战boss
4. 击杀挑战boss，服务器结算奖励
```

当前插件缺的是 1–2 步，不是击杀伤害。

---

## 6. 下一步探针方向

1. dump 地图图标/交互相关的 UI 类（`ModuleMap...`、`Boss...`）；
2. dump `MapService` 的挑战请求方法（是否有 `RequestBossChallenge`/`EnterBoss`）；
3. 检查 `BossRefreshInfo` 与 `TDEnemy.bossId` 的映射；
4. 如果找到入口，再实现“走到入口 → 交互 → 进入挑战 → 击杀”。

在找到入口之前，继续在开放世界 b 点找同名怪不会改变 5/5。

---

## 7. 更正：目标是「挑战boss」，不是开放世界同名怪

用户确认：真正要打的是**挑战boss**，地图上的 5/5 就是挑战次数。

### 7.1 7 个点名的 boss 和其他挑战boss

目前观察：

- 7 个点名 boss（巨刺凶鸟、角斗蜥、铁鬃霸主、森彩灵蝶、怯影之翼、炎鬃霸主、雷冠牦）属于 `boss` 分类；
- 其他首领属于 `elite`（小boss）；
- 两类都可能有挑战入口，但入口/场景可能不同：7 个 boss 更像大世界/每日boss，其他小boss 更像地图挑战点。

这一点需要用 `EnterBossFieldAction` / `BossRefreshInfo.bossId` 进一步确认，不能只靠静态表。

### 7.2 已 dump 的交互接口

```text
WorldInteractObject:
  get_CanTrigger()
  get_HasInteractionAction()
  GetAction()
  TriggerInteract(PlayerInteractStatus)
  AbortInteract()
  RefreshInteract()

EnterBossFieldAction : WorldInteractActionBase
  InitAction(WorldInteractObject)
  CanTrigger(bool, WorldInteractData)
  OnTriggerInteract(InteractReason)
```

说明挑战入口是一个 **世界交互对象**，不是直接调用 `StartBossChallenge()`。

### 7.3 服务器次数

```text
MapBossRefreshInfo:
  HasRefreshData(scene, bossId)
  GetRefreshCount(scene, bossId)
  TryGetRefreshCount(scene, bossId, out count)
  ShouldApplyRefreshLimit(enemyPackId)
  IsRefreshCountExhausted(scene, bossId)

Protocal.Cs.BossRefreshInfo:
  bossId / refreshCount / lastRefreshTime
```

地图 5/5 就是 `GetRefreshCount` 的结果，只有服务器开始/完成挑战才会变。

### 7.4 下一步

1. 找到 boss 刷新点附近的 `WorldInteractObject`；
2. 读取 `GetAction()` 是否为 `EnterBossFieldAction`；
3. 调 `TriggerInteract(PlayerInteractStatus)`；
4. 等服务器扣次数并进入挑战；
5. 在挑战内击杀 boss。

当前插件只做了“走到 b 点 + AOI 加载”，没有触发 `WorldInteractObject`，所以挑战次数不变、挑战boss 不出现。

---

## 8. 找到的交互触发链（0.10.0）

### 8.1 管理器与入口

```text
AzurWorld.get_InteractMgr() -> WorldInteractManager
WorldInteractManager.GetInteractSidWithConfigId(EntityHandle, configId) -> int
WorldInteractManager.TryTriggerButtonClick(int interactSid) -> bool
WorldInteractManager.TryTrackInteraction(int interactSid)
WorldInteractObject.TriggerInteract(PlayerInteractStatus)
```

`WorldInteractManager` 由 `AzurWorld.get_InteractMgr()` 静态获取，不需要手动找场景对象。

### 8.2 0.10.0 实验

新增「Boss interact (experimental)」开关：

```text
Boss 点位加载到目标后：
  GetEntity(entityId) -> EntityHandle
  读 data.config.id -> configId
  GetInteractSidWithConfigId(handle, configId) -> sid
  TryTriggerButtonClick(sid)
```

日志：

```text
boss interact entity=... config=... sid=...
boss interact click=true/false
```

### 8.3 7 个 boss 与 elite 的入口差异

分类仍是：

```text
boss:   巨刺凶鸟、角斗蜥、铁鬃霸主、森彩灵蝶、怯影之翼、炎鬃霸主、雷冠牦
elite:  其他首领（菜鸡、菇噜噜、雷雷云……）
weekly: 阿玛尔蒂亚、柯瑞夏
```

它们都走 `WorldInteractManager`，但：
- boss 可能是大世界/每日挑战入口；
- elite 可能是地图挑战点；
- 需要看 `sid` 和 `TryTriggerButtonClick` 的真实返回。

### 8.4 下一轮测试

只勾：

- 新芽山谷
- 灭杀小boss
- Boss interact (experimental)

看：

```text
boss interact entity=... config=... sid=...
boss interact click=...
```

如果 `sid>0` 且 `click=true`，再观察 5/5 是否变化、挑战是否进入。

---

## 9. 0.10.0 实测：交互代码没有执行

### 9.1 日志

```text
19:51:04 fixed boss route scene 100 visits=10
19:51:09 settle timeout entities=6 targets=0 nearby=500932/t14/c0 500932/t14/c0
19:51:15 spot kills +1
19:51:21 spot kills +6
19:51:33 spot kills +1
19:51:48 spot kills +1
19:51:53 地图 新芽山谷 已清空 累计击杀 9
```

没有出现任何：

```text
boss interact entity=... config=... sid=...
```

说明 `TryBossInteract` 根本没被调用。

### 9.2 原因

交互代码写在：

```cpp
if (targets > 0) {
    if (s.bossInteract) TryBossInteract(...);
    phase = Kill;
}
```

但 b 点加载到的都是 `c0` 普通怪，`targets=0`，所以：

- 不会进入交互分支；
- 不会调用 `TryBossInteract`；
- 只会继续用普通过滤逻辑，偶尔杀几个 c0；
- 9 个击杀都是开放世界普通怪，不是挑战boss。

### 9.3 结论

0.10.0 的交互“写了但没跑到”，不是 sid 错，而是入口位置错：

```text
交互必须在到达 b 点时触发
不能等 targets>0
因为挑战boss 本身不在开放世界实体列表里
```

### 9.4 下一步

改为“点触发”：

1. 到达 b 点后，直接从 `WorldInteractManager.m_AllWorldInteracts` 里找距离最近的世界交互对象；
2. 读 `WorldInteractObject.GetAction()`，判断是否 `EnterBossFieldAction`；
3. 调 `TriggerInteract(PlayerInteractStatus)`；
4. 再等待服务器扣次数/进入挑战。

不再依赖 `GetAllMonsters` 里是否存在小boss。

---

## 10. 代码路径复核：为什么交互永远跑不到

### 10.1 当前路线

只勾小boss时：

```text
StartScene
  -> BuildFixedBossRoute：只取 kind=b，按 category Enabled 过滤
  -> visits=10（scene 100）
StartCurrent
  -> s.aoiScan && !visit.boss -> aoiPending=true（Elite 的 boss=false）
TickTravel
  -> MoveAoi(visit.x, visit.z)
  -> phase = Settle
TickSettle
  -> Access.Monsters()
  -> 计算 targets
  -> if (targets > 0) { if (s.bossInteract) TryBossInteract(...); phase=Kill; }
```

### 10.2 实际数据

b 点加载到的是：

```text
500932/t14/c0
500133/t14/c0
500134/t14/c0
500023/t14/c0
...
```

全部 `c0` 普通，`targets=0`，所以：

- `TryBossInteract` 永远不执行；
- 只有普通过滤逻辑偶尔杀 c0；
- 9 个击杀都是开放世界普通怪；
- `5/5` 不变。

### 10.3 关键发现

挑战boss **不在 `GetAllMonsters` 里**，所以不能等 `targets>0` 再交互。

正确的点触发需要对 `WorldInteractManager` 做枚举，而不是对怪物列表做过滤。

### 10.4 已 dump 的可用数据

```text
WorldInteractManager:
  private Dictionary<int, WorldInteractObject> m_AllWorldInteracts; // 0x40
  GetInteractSidWithConfigId(EntityHandle, int) -> int
  TryTriggerButtonClick(int sid) -> bool

WorldInteractObject:
  GetData() -> WorldInteractData
  GetAction() -> WorldInteractActionBase
  get_CanTrigger() -> bool
  TriggerInteract(PlayerInteractStatus)

WorldInteractData:
  sId
  Config
  hostPosition  // Vector3，可直接和 b 点坐标比较
  hostForward
  allowBattleInteract
  ...

PlayerInteractStatus:
  None / Default / AirMount / Swimming / Jumping / Collecting / Fishing / ...
```

### 10.5 下一步实现方案

1. 从 `AzurWorld.get_InteractMgr()` 拿 manager；
2. 读 `m_AllWorldInteracts`；
3. 把字典值转成可遍历列表（需要再确认 Dictionary 枚举的 native 调用方式）；
4. 用 `WorldInteractData.hostPosition` 找距离 b 点最近的对象；
5. 判断 `GetAction()` 类名是否包含 `EnterBoss` / `Boss`；
6. 调 `TriggerInteract(PlayerInteractStatus.Default)`，或 manager 的 `TryTriggerButtonClick(sid)`；
7. 观察 5/5 是否变化。

在 3 解决之前，不改击杀逻辑，避免再次“杀同名普通怪”。

---

## 11. 0.10.1：点触发交互实现

### 11.1 为什么用 FillAllActiveWorldInteracts

`WorldInteractManager.m_AllWorldInteracts` 是泛型字典，native 枚举麻烦；但管理器有：

```text
FillAllActiveWorldInteracts(List<WorldInteractObject>)
```

这是 private，但可以通过方法名直接调用。

我们从 `m_PendingReleaseInteracts` 字段拿到 `List<WorldInteractObject>` 的类型，用 `Runtime::New` 创建一个空 List，调用 fill，然后 `Items(list)` 遍历。

### 11.2 触发流程

```text
到 b 点 settle
  -> AzurWorld.get_InteractMgr()
  -> FillAllActiveWorldInteracts(list)
  -> 遍历 WorldInteractObject
  -> 读 WorldInteractData.hostPosition
  -> 找距离 b 点最近的对象（<=20m）
  -> GetAction() 类名包含 Boss/Interact
  -> get_CanTrigger()
  -> TriggerInteract(PlayerInteractStatus.Default)
```

日志：

```text
boss point interact count=N
boss point interact nearest=...
boss point interact action=EnterBossFieldAction
boss point interact triggered
```

### 11.3 下一轮测试

只勾：

- 新芽山谷
- 灭杀小boss
- Boss interact (experimental)

看是否出现：

```text
boss point interact count=...
boss point interact nearest=...
boss point interact action=...
boss point interact triggered
```

如果 `fill missing` 或 `count=0`，说明 Active interact 列表为空，需要改为 `m_AllWorldInteracts` 或先 `TryAddWorldInteractComponent`。

如果 `action` 不是 Boss 类，需要 dump 实际 action 类名再判断。

---

## 12. 0.11.0：撤掉错误的 Boss interact 实验

实测证明：

- b 点加载到的是普通开放世界怪；
- `Boss interact` 从未触发挑战入口；
- 9 个击杀都是 `c0` 普通怪，服务器 5/5 不变。

处理：

1. 删除 `Boss interact (experimental)` UI；
2. 删除 `TryBossInteract` / `TryBossPointInteract` / `BuildFixedBossRoute` 代码；
3. 只勾 小boss/boss/每周boss（普通奇波关闭）时，不再传送、不再击杀开放世界同名怪，而是提示：

```text
挑战boss暂未实现，已停止，避免误杀同名普通怪
```

4. 普通奇波 + 小boss 同时开启时，仍只按普通路线处理，不会把 b 点普通怪当小boss。

挑战boss 的入口（WorldInteractManager / GetAllWorldInteracts / TriggerInteract）调研保留在 `boss交互触发.md`，但当前版本不启用，避免再次误杀。
