# 方案A 结案报告与死亡管线研究

> 作者：yandifei
> 日期：2026-12-12
> 结论：方案A（客户端按地图快照创建全图奇波）不可行。本文记录关键卡点、证据、协议结论，以及死亡函数 / AOI 可见性 / 服务器 presence 的后续方向。

---

## 1. 方案A 的目标与最终结论

目标：不移动玩家、不依赖 AOI 范围，直接按 `MapService` 快照创建整图奇波实体，再用死亡 hook 统计/秒杀。

最终结论：

1. 客户端能拿到**对象/配置快照**，但快照不是实体；
2. 客户端所有创建入口只返回**预创建 / AOI item id**，`EntityManager.GetEntity` 始终为空；
3. 实体创建由服务器 presence 驱动，客户端无法独立完成；
4. 协议层没有 C→S“按 objectId 生成怪物”的请求。

---

## 2. 关键卡点与证据

### 2.1 快照 ≠ 实体

```text
MapService.GetObjectsIdByType(scene, type)  -> TDWorldmap 行 id
TDWorldmapTable.GetData(worldMapId, cityId) -> get_expandId()/get_spawnerId()
MapService.GetServerData(objectId)          -> active/complete/objIndex
```

这些只有配置和服务器状态，没有 HP/Entity/AliveData。

### 2.2 客户端创建入口全部只返回 id

| 入口 | 返回 | GetEntity |
| --- | --- | --- |
| `CreateMonsterEntity` | 469025 / 471445 / 473774 | 空 |
| `PreCreateMonsterEntity` | 90262 / 93549 / 95227 | 空 |
| `ActivatePreMonsterEntity` | 调用成功 | 空 |
| `PreloadAndCreateEntity` | 调用成功 | 空 |
| `CreateEnemy(EnemyUnitKey,...)` | 29245 / 29369 | 空 |

`CreateMonsterEntityTask` 返回 `UniTask`，native Invoke 直接抛 `Managed invocation failed`。

### 2.3 CreateWorldEntity 不适用

`EWorldBasicType` 只有 `None / NPC / Item`，没有 Monster。

### 2.4 协议没有生成请求

dump `Spawn / CreateMonster / Monster` 类：

```text
Spawn          classes=4（全是 Unity/Live2D Spawner）
CreateMonster  classes=0
Monster        classes=0
```

没有 `Protocal.Cs` 的生成消息。

### 2.5 EnemyUnit 依赖服务器

`EnemyUnit` 关键字段：

```text
UUID, ServerAgentUid, ServerPresenceState, ObjType, ObjID, ObjIndex, BelongGroup
```

`ServerAgentUid` / `ServerPresenceState` 由服务器下发；客户端 `CreateEnemy` 传 `Appear` 也不能凭空生成。

---

## 3. 死亡 hook 现状

已 hook：

```text
Lens.Gameplay.Modules.BigWorld.EntityManager.OnEntityDead(System.Int32, System.Boolean)
```

- 日志 `death event hook active`；
- 击杀数、蝴蝶/蝙蝠/其它分类都来自这个事件；
- `struck` 记录命中前 aliveState，用于去重与 fallback；
- 实测 `still-alive=0`，说明正常 `Strike` 后服务器死亡事件也到了。

死亡链路（已知）：

```text
DamageElement(GM) -> FormulaUtility.Calculate -> Entity.Execute
  -> AliveProperty / AliveData
  -> EntityManager.OnEntityDead / 触发器 / 掉落 / 任务
```

---

## 4. 决策 1：关闭部分 AOI 类型，只保留 Entity

已 dump：

```text
WorldAOIMgr.SetAllDisable(bool, EAOIDisableType, EAOIDisableReason)
WorldAOIMgr.SetCheckTypeDisable(bool, EAOICheckType, EAOIDisableType, EAOIDisableReason)
EAOIDisableType: None / DisableAll / ExceptIgnore
EAOIDisableReason: None / GM / Battle / KiboDuel / ...
```

思路：

- 用 `SetCheckTypeDisable` 按类型关闭 Item / Environment / Npc 等，只保留 Monster 类型；
- 用 `EAOIDisableReason.GM` 标记，避免和正常战斗冲突；
- 注意 `SetAllDisable` 可能连怪物也关掉，不建议直接用。

这一步还需要实验验证是否影响 Entity 创建；下一版会提供开关。

---

## 5. 决策 2：让服务器 presence 覆盖整图？

结论：**不是 AOI 加载倍率能决定的。**

- `AOIRangeScale` / `SetDefaultVisibleRange` 是**客户端** AOI 创建半径；
- 服务器 presence 范围由服务器自己的 AOI/兴趣管理决定；
- 把客户端半径调到 10 只会让客户端请求更多，但服务器仍按自己的规则下发 presence；
- 实测 8 倍已经能覆盖较大范围，继续调高收益饱和（8 倍实体数 37、9 倍 27、10 倍 31）。

所以“让服务器一次性给整图 presence”在当前协议下没有入口。

---

## 6. 决策 3/4：直接死亡函数与服务器校验

### 可调用入口

```text
EntityUtility.KillAliveEntity(EntityHandle handle, int damage)  // static
AliveStateNetwork.Dead()
AliveStateNetwork.MainControlDead()
AliveStateNetwork.RemoteEntityDead()
EntityManager.OnEntityDead(int, bool)
```

### 机制判断

- `KillAliveEntity` 绕过 `DamageElement/FormulaUtility`，直接改 AliveData/触发死亡；
- 死亡是否被服务器记录，取决于它内部是否调用 `AliveStateNetwork.Dead`（客户端→服务器 RPC）；
- `AliveStateNetwork` 的 `MainControlDead` / `RemoteEntityDead` 说明死亡有主控/远端两种同步路径；
- 如果只改本地 AliveData 而不走 AliveStateNetwork，服务器不会记录，实体会在同步时复活/回滚。

### 实验

0.8.3 新增「瞬时死亡（实验）」开关：

```text
EntityUtility.KillAliveEntity(handle, 0)
```

- 观察死亡 hook 是否触发；
- 观察服务器是否记录（怪物是否回滚/复活、掉落/任务是否计数）；
- 如果服务器不认，说明必须走 `Strike` 的伤害/死亡事件链。

---

## 7. 结论与建议

| 方案 | 状态 |
| --- | --- |
| A：客户端快照创建 | 不可行，本文档结案 |
| B：AOI 中心扫描 + 快照补漏 | 主方案，两图 9 分 19 秒 |
| AOI 仅实体加载 | 可实验，预计降低内存/加载 |
| 直接死亡函数 | 可实验，服务器是否认需实测 |
| 请求服务器整图 presence | 协议无入口 |

建议：

1. 方案B 作为稳定主方案；
2. 用 AOI 类型 disable 降低加载开销；
3. 用「瞬时死亡」实验判断服务器对直接死亡的接受度；
4. 若服务器不认直接死亡，保留 `Strike` + 死亡 hook 的现有方案。

---

## 8. 死亡 hook、服务器参与与“直接死亡”为什么不行

### 8.1 死亡 hook 没有失效

`EntityManager.OnEntityDead` 仍然正常工作：

- 正常 `Strike` 击杀后，hook 收到事件；
- 击杀数、蝴蝶/蝙蝠/其它分类都来自它；
- 实测 `still-alive=0`，说明服务器死亡也到了客户端。

失效的是 **直接调用死亡函数**，不是 hook。hook 只是“听死亡通知”，自己不会制造死亡。

### 8.2 一次正常攻击到死亡，服务器参与在哪

用后端能懂的话：

```text
客户端 = 前端/游戏服客户端
服务器 = 后端/权威数据源
```

一次 `Strike` 的链路：

```text
1. 客户端构造 DamageElement（带 GM 校验标记）
2. 客户端 FormulaUtility 算伤害
3. 客户端 Entity.Execute 扣血
4. 客户端触发死亡：
   - EntityManager.OnEntityDead（本地事件，hook 在这里）
   - AliveStateNetwork.Dead / MainControlDead / RemoteEntityDead（客户端 -> 服务器同步）
5. 服务器收到死亡/血量变化，更新权威状态
6. 掉落、任务计数、图鉴等以服务器状态为准
```

服务器参与的部分：

- **实体生成 / presence**：服务器决定；
- **死亡同步**：客户端发 `AliveStateNetwork.Dead` 之类的事件；
- **掉落/任务/统计**：服务器权威，客户端死亡事件只是触发；
- **校验**：服务器可以校验距离、伤害、频率；GM 标记只是客户端跳过技能合法性检查，不等于服务器完全不看。

### 8.3 直接调用 KillAliveEntity 为什么没用

`EntityUtility.KillAliveEntity` 只改本地 AliveData/触发本地死亡，不会自动走 `AliveStateNetwork.Dead` 的服务器同步。

结果：

- 客户端可能短暂显示死亡；
- 服务器仍认为怪物活着；
- 没有服务器死亡事件、没有掉落/任务计数；
- 下一次同步/重载会复活或回滚；
- 我们的实测就是 `instant kill 16/16` 反复执行，但 `spot kills` 为 0、怪物不消失。

所以“去掉 GM 攻击、直接死亡函数”不能替代正常伤害链路；服务器不认，也无法计数/掉落。

### 8.4 会不会“被抓”

- 正常 `Strike` 会发伤害/死亡事件，服务器能看到 DPS、位置、频率；
- 直接 `KillAliveEntity` 不发这些事件，服务器看不到死亡，但也不会给掉落/计数；
- 想“既让服务器认、又没有攻击过程”在当前客户端架构里没有入口。

结论：保留 `Strike` + `OnEntityDead` hook 是唯一可靠且可解释的击杀/计数路径。
