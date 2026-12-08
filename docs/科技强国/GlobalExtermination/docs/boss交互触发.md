# BossKibo 调研：Boss 交互触发与星结卡捕捉

> 作者：yandifei
> 日期：2026-12-13
> 调研对象：`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\BossKibo`（作者 Sakuya，AGPL-3.0）
> 参考：`RouteCapture`（同作者）、Cabbird 官方 API 文档
> 说明：BossKibo/RouteCapture 只提供 `plugin.dll`，没有源码；以下是从 DLL 字符串、IL2CPP dump 和现有插件代码中还原的调用链。

---

## 1. 结论先行

1. **Boss 交互触发不需要自己造**。BossKibo 使用：
   ```text
   AzurWorld.get_InteractMgr()
   WorldInteractManager.GetAllWorldInteracts(List<WorldInteractObject>&)
   ```
   拿到世界交互对象列表后，按 `WorldInteractData.hostPosition` 找 Boss 点附近的对象，再调 `WorldInteractObject.TriggerInteract`。

2. **我们的 0.10.2 已改成同样的入口**：`GetAllWorldInteracts(List<WorldInteractObject>&)`，不再用私有 `FillAllActiveWorldInteracts`。

3. **星结卡捕捉**是完整的“选卡 → 发卡 → 服务器返回 catchKey → 发捕捉 → 播放结束”协议链，BossKibo 和 RouteCapture 都实现了；我们目前只做击杀，没有接捕捉。

---

## 2. Boss 交互触发链路（BossKibo）

### 2.1 管理器

```text
AzurWorld.get_InteractMgr() -> WorldInteractManager
```

### 2.2 拿交互对象列表

DLL 字符串中明确出现：

```text
System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>&
GetAllWorldInteracts
```

IL2CPP dump 确认签名：

```text
WorldInteractManager.GetAllWorldInteracts(List<WorldInteractObject>&) -> Void
```

参数是 **List 的引用**，调用时传一个已创建的 `List<WorldInteractObject>` 对象指针。

### 2.3 交互对象

```text
WorldInteractObject:
  GetData() -> WorldInteractData
  GetAction() -> WorldInteractActionBase
  GetHost() -> WorldInteractHost
  get_CanTrigger() -> bool
  TriggerInteract(PlayerInteractStatus)
  AbortInteract()
```

```text
WorldInteractData:
  sId
  Config (TDWorldInteract)
  hostPosition  // Vector3
  hostForward
  allowBattleInteract
  ...
```

```text
WorldInteractActionBase
  └─ HitCollectionAction
  └─ EnterBossFieldAction（Boss 入口）
```

### 2.4 BossKibo 的触发方式

从字符串和 dump 推断：

```text
GetAllWorldInteracts(list)
  -> 遍历 WorldInteractObject
  -> 读 Data.hostPosition，找 Boss 刷新点附近的对象
  -> 判断 Action 是否为 Boss/交互类
  -> TriggerInteract(PlayerInteractStatus.Default)
```

BossKibo 还额外处理：

- `Boss is not catchable; weakening`：先削弱再捕捉；
- `boss.linger`：Boss 有多管血时停留等待下一管；
- `boss.stall`：HP 不下降就放弃；
- `boss.daily`：地图每日 Boss。

这些是“进入战斗后”的逻辑，触发入口仍然是 `WorldInteractObject.TriggerInteract`。

---

## 3. Boss 分类与挑战次数

```text
boss:   巨刺凶鸟、角斗蜥、铁鬃霸主、森彩灵蝶、怯影之翼、炎鬃霸主、雷冠牦
elite:  其他首领（菜鸡、菇噜噜、雷雷云……）
weekly: 阿玛尔蒂亚、柯瑞夏
```

服务器次数：

```text
Protocal.Cs.BossRefreshInfo:
  bossId / refreshCount / lastRefreshTime

MapBossRefreshInfo:
  GetRefreshCount(scene, bossId)
  TryGetRefreshCount(scene, bossId, out count)
  IsRefreshCountExhausted(scene, bossId)
```

地图 5/5 是 `refreshCount`，只有服务器开始/完成挑战才会变。

---

## 4. 星结卡捕捉流程（BossKibo + RouteCapture）

### 4.1 相关类

```text
Lens.Gameplay.Modules.BigWorld.PetCatchManager
  get_PetCatchManagerMgr
  CanMonsterBeCatch(...)
  GetCurrentCatchBallId()

Lens.Gameplay.UI.PetStore
  get_m_PetStore
  GetOwnPetDic() -> Dictionary<ulong, PetData>

Azur.Gameplay.PlayerModule.PetManager
  get_petMgr
  getPetList()

Azur.Gameplay.Table.TDPet / TDPetTable
  petId / petrare
```

### 4.2 捕捉协议

```text
Protocal.Cs.CSCatchPetCard
Protocal.Cs.SCCatchPetCard
Protocal.Cs.CSCatchPet
Protocal.Cs.SCCatchPet
Protocal.Cs.CSCatchPetPlayOver
```

流程：

```text
1. 目标可捕捉（CanMonsterBeCatch / catchable）
2. 选择卡（GetCurrentCatchBallId / 卡 ID）
3. 发 CSCatchPetCard
4. 收 SCCatchPetCard，拿到 catchKey
5. 发 CSCatchPet（带 catchKey）
6. 收 SCCatchPet
7. 发 CSCatchPetPlayOver，播放结束
```

BossKibo 字符串中的错误：

```text
card_rejected
Capture-card response type mismatch
Capture-card response has no credentials
```

说明 `catchKey` 必须从 `SCCatchPetCard` 原样带回，类型/凭据不匹配会被拒绝。

### 4.3 卡片

```text
1000001 Ordinary
1000002 Curious
1000003 Precious
1000004 Shining
1000005 Gilded
1000006 Superb
1000007 Exquisite
1000008 Outstanding
1000009 Card 1000009
1000091 Prismatic
```

BossKibo 逻辑：

- 按目标选择卡；
- 卡用完提示 `No allowed capture card`；
- 普通闪光先用 prismatic（实验性）；
- 月卡奖励页 `pageMonthCardDailyReward` 可跳过。

### 4.4 制作卡

RouteCapture/BossKibo 字符串：

```text
req_CSProtoSimpleProductStart
Protocal.Cs.laborInfo
ore.starglow
```

流程：

```text
检查卡数量 -> 低于阈值 -> 检查配方/材料
  -> req_CSProtoSimpleProductStart
  -> 服务器开始制作
```

失败提示：

```text
This card cannot be quick-produced
The recipe of this card is locked
Not enough materials for cards
```

### 4.5 星界/星结识别

```text
special.astral
special.shiny_astral
petrare
```

BossKibo 会区分：

- 普通
- Shiny（闪光）
- Astral（星界）
- Shiny Astral
- Colorful / 异色

捕捉时优先保留特殊，普通可击杀/放生。

---

## 5. 可抄/可借鉴的代码结构

| 模块 | BossKibo 做法 | 我们可复用 |
| --- | --- | --- |
| Boss 交互 | `GetAllWorldInteracts` + hostPosition + TriggerInteract | **直接复用** |
| Boss 血量/多管血 | `boss.linger` 等待下一管 | 后续 |
| 捕捉卡协议 | CSCatchPetCard → catchKey → CSCatchPet | 需要新增 |
| 卡选择 | 卡 ID 表 + 自动选择 | 需要新增 |
| 卡制作 | SimpleProductStart + 材料检查 | 可选 |
| 特殊识别 | petrare / special type | 已有部分 |
| 放生/仓库 | PetStore / PetManager | 可选 |

---

## 6. 我们的下一步

1. 用 `GetAllWorldInteracts` 完成 Boss 点交互触发（0.10.2 代码已切换）；
2. 测试 `TriggerInteract` 是否能扣 5/5；
3. 如果成功，接捕捉协议：
   - `CanMonsterBeCatch`
   - `CSCatchPetCard` / `SCCatchPetCard` catchKey
   - `CSCatchPet` / `SCCatchPet`
   - `CSCatchPetPlayOver`
4. 星界/闪光识别、卡选择、卡制作可参考 BossKibo/RouteCapture 的字符串流程逐步实现。

---

## 7. 参考

- BossKibo manifest：AGPL-3.0-only，作者 Sakuya，描述“Boss patrol… captures shiny/color variant/astral bosses”。
- RouteCapture manifest：同作者，捕捉/击杀路线。
- DLL 字符串（已提取到 `docs/IL2CPP导出` 之外的调研笔记）。
- IL2CPP dump：`WorldInteractManager`、`WorldInteractObject`、`WorldInteractData`、`PetCatchManager` 等。

---

## 8. 找到 BossKibo 源码后的修正（0.13.0）

Cabbird 仓库里其实有源码：

```text
plugins/BossKibo/plugin.cpp
  #include "../RouteCapture/capture.cpp"
plugins/BossKibo/boss_live.hpp
```

### 8.1 BossKibo 并不调用 TriggerInteract

`boss_live.hpp` 的实际做法：

```text
MapService.GetObjectsIdByType(city, FixedEnemies)
  -> 每个对象 TDWorldmapTable.GetData(id, city) 取 Position / spawnerId
  -> MapService.IsObjectComplete(id) == false
  -> MapService.IsDynamicObjectActive(city, id) == true
  -> 这些才是当前真实在刷新的首领点
```

BossKibo 只是传送到这些点，然后扫描并击杀/捕捉；没有显式的 Boss 交互函数。

### 8.2 我们之前的错误

我们用静态 `kibo_points.tsv` 的 b 点，不判断服务器当前是否刷新，所以：

- 到了空点，附近只有普通怪；
- 没有首领实体；
- 5/5 不会变。

### 8.3 0.13.0 抄过来的逻辑

```text
BuildLiveBossRoute:
  GetObjectsIdByType(FixedEnemies)
  -> IsObjectComplete / IsDynamicObjectActive 过滤
  -> GetDynamicData.pos 作为真实刷新点
  -> 按最近 b 点映射 Category
  -> 只保留 Enabled 的首领
  -> 按距离排序
```

静态 b 点只作为分类参考；空点不再传送。

### 8.4 传送

用户要求 AOI 移动：

- `aoiScan` 开启时，首领路线也只移动 AOI，不传送玩家；
- `aoiScan` 关闭时才使用传送。

### 8.5 每日首领

BossKibo 还会读 `AffixBoss` + `GetObjectsIdByTypeFromRebornPos` 补当日首领；0.13.0 先做 FixedEnemies，后续再补。

---

## 9. 更正：BossKibo 会扣次数，靠的是服务器认可的伤害

之前说“即使击杀 5/5 也可能不变”是错的。

BossKibo 的 `native_aura.hpp::Hit`：

```text
SkillVerifyTypeGM
Parse(element config, SkillSourceStruct, CustomBattleVerifyInfo)
Entity.Execute(DamageElement)
```

它通过游戏自己的伤害元素执行，服务器收到 SkillVerify 后按正常战斗结算；首领死亡会走服务器挑战计数，所以 5/5 会扣。

我们插件里的 `aura.Strike` 也是同一套：

```text
ClassManager.Get(DamageElement)
SetExecutor(me, target, me)
Parse(..., CustomBattleVerifyInfo)
Entity.Execute(element)
```

不是客户端伪造死亡，也没有绕过服务器。

之前次数不变，是因为：

- 目标是 `targets=0` / 普通怪；
- 没有真正打中 `c1` 小首领；
- 不是服务器不认伤害。

0.13.7 起 `Wanted` 只用插件分类，`500024/c1` 会进入目标，Strike 后服务器应按正常首领死亡扣次数。

---

## 10. BossKibo 全源码复核：没有“触发节点函数”

已下载 Cabbird 源码包并检查 BossKibo / RouteCapture 全部文件：

```text
plugins/BossKibo/
  boss_live.hpp   // 读取实时 FixedEnemies / 每日 AffixBoss
  boss_plan.hpp   // 只做点位选择、轮数、无敌
  boss_ui.hpp
  plugin.cpp      // #include "../RouteCapture/capture.cpp"
plugins/RouteCapture/
  native_route.hpp
  native_transfer.hpp
  native_mining.hpp
  capture.cpp
```

全文件搜索 `Interact / Trigger / Breakable / WorldInteract`：

- `native_mining.hpp` 有 `WorldInteractObject + HitCollectionAction + BreakableItem.OnDamageToDestroy`；
- 但这是**采矿/破坏物**，没有被 Boss 流程调用；
- `boss_live.hpp` 只读 `MapService`，没有 `TriggerInteract`；
- `native_route.hpp` 的 Boss 流程是：
  ```text
  传送/到达首领点
  -> 扫描实体
  -> aura_.HitTarget(...)
  ```

所以 BossKibo 没有“触发节点函数”。它靠的是：

```text
native_aura.hpp::Hit
  ClassManager.Get(DamageElement)
  SetExecutor(...)
  Parse(..., CustomBattleVerifyInfo, SkillVerifyTypeGM)
  Entity.Execute(element)
```

服务器收到 SkillVerify 后按正常战斗结算，Boss 死亡后扣 5/5。

## 11. 我们插件现在也是同一条路

`aura.Strike` 与 BossKibo `HitTarget` 使用同一套 `DamageElement + SkillVerifyTypeGM + Entity.Execute`。

之前不扣次数，是因为 `targets=0`，没有对 `c1` 首领执行伤害，不是缺触发函数。

0.13.7 起 `Wanted` 只用插件分类，`500024/c1` 会作为目标进入 `aura.Strike`。
