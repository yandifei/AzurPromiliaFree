# 方案A：客户端实体创建研究（结论：不可行）

> 作者：yandifei
> 时间：2026-12-11
> 目标：不移动玩家、不依赖 AOI 范围，直接按地图快照创建奇波实体，再用 hook 死亡事件击杀，从而把两张图压进 10 分钟。
> 结论：**在当前游戏版本里，客户端无法独立创建可被 `EntityManager.GetEntity` 拿到的怪物实体。** 实体创建由服务器 presence / AOI 驱动，客户端伪造的 id 只会进入预创建队列，不会产生真正的 Entity。

---

## 1. 尝试过的入口总览

| # | 入口 | 结果 |
| --- | --- | --- |
| 1 | `MapService.GetObjectsIdByType` 快照 | 成功，拿到 478 固定 + 68 随机对象 |
| 2 | `WorldAOIMgr.CreateBriefItem(AOIBaseInfo, AOIWorldMapCreateData)` | 成功返回 itemId（166650 / 183622 / 184189） |
| 3 | `WorldAOIMgr.GetAOIItem(itemId)` | 同帧、5 秒后都返回 null |
| 4 | `WorldAOIMgr.CreateEnemeyEntity(itemId)` | `monsters 7 -> 7`，无实体 |
| 5 | `EntityManager.CreateMonsterEntity(CreateMonsterData, ...)` | 返回 469025 / 471445 / 473774，`GetEntity` 为空 |
| 6 | `EntityManager.PreCreateMonsterEntity(...)` | 返回 90262 / 93549 / 94668 / 95227，同样无实体 |
| 7 | `EntityManager.ActivatePreMonsterEntity(id)` | 调用成功，实体仍为空 |
| 8 | `EntityManager.PreloadAndCreateEntity()` | 调用成功，实体仍为空 |
| 9 | `EntityManager.CreateMonsterEntityTask(...)` | **native Invoke 直接抛异常**（UniTask 返回类型不支持） |
| 10 | `EntityManager.CreateWorldEntity(WorldInstanceCreationData, ...)` | 结构不适用：`EWorldBasicType` 只有 `None/NPC/Item`，没有 Monster |
| 11 | `WorldAOIMgr.CreateEnemy(EnemyUnitKey, ...)` | 返回 29245 / 29369，`GetEntity` 仍为空 |

---

## 2. 关键数据结构（IL2CPP dump）

dump 方法：`cabbird.unity.dump`，`flags=FIELDS|METHODS`，`image_filter=nullptr`，输出 `C:\probe_<Class>.txt`。失败时 `state=4`，成功时 `state=2`。

### CreateMonsterData（0xB0 数据区）

```text
configID, position, rotation, injectAttrs, lv, campType, spawnerId,
isSummon, corpseTime, hideViewWhenCreate, hideViewSource, attScale,
networkState, owner, waveId, subWaveId, guid, defaultScene,
createWithEffect, isWorldMonster, belongUnit, aiId, blueprintId,
worldFsmId, enemyPackId, fightType, specialTypeParam, specialColorParam,
colorfulId, randPropSkills, uncatchableType, isAOIManaged, isPreloadCreate
```

### WorldInstanceCreationData（0xA8 数据区）

```text
guid, worldUnitId, spawnerId, pos, rot, scale, aiId, blueprintId, fsmId,
dynamic, onceGameObject, basicType, objectType, initAction,
disableGraphAutoStart, callback, aoiId, entityUUID, serverConfirmedEntity,
noFadeIn, loadPriority, forceSyncLoad, dynamicLoadPriorityProvider,
aoiCallbacks, isTaskCreate, isTaskCreateAndFadeIn
```

### EnemyUnitKey

```text
FightObjType ObjType;  // FOMonster
int ObjID;             // worldMapId
int ObjIndex;          // 服务器 objIndex（实测 1728）
```

### TDWorldmap 行

`TDWorldmapTable.GetData(worldMapId, cityId)`（顺序是 **id, scene**）返回行，行上有：

```text
get_expandId()  -> 敌人配置 id（例：200507 -> 102）
get_spawnerId() -> 刷新器 id（例：99013）
get_aiTree() / get_blueprint() / get_fsm() / get_Position()
```

这是能拿到 `configID` 的唯一正确来源；`MapService.GetDynamicData(id)` 对 fixed 点返回全 0，不能用。

### ELoadMode

```text
Async / Sync
```

`Sync` 也试过，仍然不产生实体。

---

## 3. 失败原因分析

### 3.1 预创建 id ≠ Entity id

`CreateMonsterEntity`、`PreCreateMonsterEntity`、`CreateEnemy` 返回的都是 **AOI item / 预创建注册 id**，不是 `EntityManager.GetEntity` 能查到的实体 id。

- `GetAllMonsters` 一直是 7 或 57 个，没有新增；
- `GetEntity(返回 id)` 一直为空；
- `ActivatePreMonsterEntity` 只是把预创建条目标记为可加载，并不等于资源/实体已经生成。

### 3.2 UniTask 入口不可调用

`CreateMonsterEntityTask` / `PreCreateMonsterEntityTask` 返回 `Cysharp.Threading.Tasks.UniTask`，native Invoke 无法处理这种异步结构，调用直接抛：

```text
Managed invocation failed: EntityManager.CreateMonsterEntityTask
```

插件 ABI 没有 await/continuation 机制，无法走这条完整异步链。

### 3.3 实体生成由服务器 presence 驱动

`EnemyUnit` 的关键字段：

```text
UUID, ServerAgentUid, ServerPresenceState, ObjType, ObjID, ObjIndex, BelongGroup
```

`ServerAgentUid` / `ServerPresenceState` 都由服务器下发。客户端 `CreateEnemy` 即使传了 `ESvrObjPresenceState.Appear`，服务器没有对应 presence 时也不会真正生成实体。

### 3.4 `CreateWorldEntity` 不适用于怪物

`EWorldBasicType` 只有：

```text
None / NPC / Item
```

没有 Monster。所以这条路只能创建 NPC/物件，不能创建奇波。

---

## 4. 已经排除的代码方向

1. `CreateBriefItem` + `CreateEnemeyEntity`：brief item 能创建，但 `GetAOIItem` 取不到，实体实例化不触发。
2. `CreateMonsterEntity` + `PreCreateMonsterEntity` + `ActivatePreMonsterEntity`：只注册、不生成。
3. `CreateMonsterEntityTask`：UniTask 不可 Invoke。
4. `CreateWorldEntity`：basicType 无 Monster。
5. `CreateEnemy`：返回 AOI item id，`ObjIndex` 用服务器 1728 也一样，无实体。
6. 直接改 `AliveData.SetAliveState` / `IsBeKill`：只改本地状态，服务器不认，会回滚/复活。

---

## 5. 结论

**方案A（客户端一次创建全图奇波 + hook 击杀）在当前游戏版本不可行。**

原因不是参数没找对，而是架构限制：

- 实体创建是服务器/AOI 驱动的；
- 客户端能伪造预创建 id，但无法让服务器 presence 出现；
- 没有服务器 presence，就不会有真正的 `Entity`、HP、死亡事件。

继续在客户端找入口只会得到更多“返回 id 但没有实体”的结果。

---

## 6. 可行路线

| 路线 | 状态 |
| --- | --- |
| 方案B：AOI 中心扫描 + 快照补漏 | **已验证**，两图 9 分 19 秒 |
| 方案A：客户端创建 | **不可行**，本文档结论 |
| 服务器包伪造 / 直接发包 | 不在插件 ABI 能力内，且风险极高，不建议 |
| 等待服务器 presence 后创建 | 等价于 AOI/服务器驱动，没有速度优势 |

### 建议

- 保留方案B 作为主方案；
- 方案A 的代码保留在 `planA` 开关下，仅用于未来版本验证或研究；
- 开源文档里明确写出“客户端无法创建服务器实体”的边界，避免其他人重复踩坑。

---

## 7. 为什么不能“请求服务器按快照生成实体”

你的理解方向是对的：客户端确实有整图**配置/对象快照**，但快照不是“实体实例”。

### 7.1 快照里有什么

`MapService.GetObjectsIdByType(scene, type)` 返回的是 **TDWorldmap 行 id**：

- 它描述“这个位置应该刷什么、刷新器是谁、expandId 是多少”；
- `GetServerData(objectId)` 返回 `ObjectServerData`：`active / complete / bornPosition / presenceAgents / objIndex`；
- 它**没有 HP、没有 Entity、没有 AliveData**。

实体是服务器 presence 出现后，由客户端 AOI 按配置实例化出来的运行时对象。

### 7.2 客户端创建函数为什么失败

我们调用的 `CreateMonsterEntity / PreCreateMonsterEntity / CreateEnemy` 都是**客户端本地函数**，它们要么：

- 只登记预创建 id，等资源/服务器 presence 才真正生成；
- 要么要求 `EnemyUnit.ServerPresenceState` 已经是服务器下发的 `Appear`。

我们传入的快照数据没有服务器 presence 背书，所以客户端只能返回 id，不能生成 Entity。这不是“参数不对”，是缺少服务器状态。

### 7.3 协议里有没有“生成实体”的请求

现有的 `MapService` 方法只有同步/查询，没有“按 objectId 生成怪物”的 C→S 请求：

```text
RequestRemoteDynamicObjects(scene, callback)   // 查询动态对象列表
QueryRemoteDynamicObjectsIdByType(...)          // 查询
ApplyDynamicWorldObject(WorldObj)               // 服务器 -> 客户端
SyncMapInfoOnEnterScene(WorldMap, ...)          // 进入场景同步
GetServerData(objectId)                         // 读服务器状态
```

没有 `RequestSpawnMonster(objectId)` 这类接口。

服务器生成实体的条件通常是：

```text
玩家/AOI 进入该区域 -> 服务器下发 presence -> 客户端 AOI 创建 EnemyUnit / Entity
```

所以“请求服务器按快照生成”在当前协议里没有对应入口；能做的只是让 presence 出现，也就是方案B 的 AOI 移动。

### 7.4 方案A 与方案B 的真实关系

- **方案A 的“加载”部分无法独立于服务器**；
- 让服务器加载 = 移动玩家/AOI，让 presence 出现；
- 一旦 presence 出现，剩下的就是“如何快速击杀”，这部分方案A 的批量思路仍可优化。

所以方案A 并没有完全作废，只是它的“创建实体”必须退化成方案B 的 AOI 驱动；真正能独立优化的是**加载后的批量击杀**。

---

## 8. 协议 dump：没有 C→S 生成请求

用 `cabbird.unity.dump` 对类名包含 `Spawn / CreateMonster / Monster` 的类做完整 dump：

```text
dump Spawn          done classes=4 fields=14
dump CreateMonster  done classes=0
dump Monster        done classes=0
```

`Spawn` 只匹配到 Unity/Live2D 的 `ModelSpawner`、`CubeSpawner`、`VFXSpawner`，没有任何 `Protocal.Cs` 的生成请求消息。

结论：**协议层没有“客户端请求服务器按 objectId 生成怪物”的入口。**

---

## 9. “伪造 AOI 进入区域”可行吗

你提出的方向本质上是：

```text
不移动玩家，只让服务器以为玩家/AOI 进入了目标区域
  -> 服务器下发 presence
  -> 客户端 AOI 创建 EnemyUnit / Entity
```

这就是当前方案B 的 `WorldAOIMgr.UpdateAOI(pos)` 在做的事：

- 它移动 AOI 流式中心，让客户端请求该区域的场景/对象；
- 服务器 presence 是否下发，取决于该区域是否进入玩家/AOI 的服务器视野；
- 实测 `UpdateAOI` + AOI 扫描确实能加载并击杀远处奇波，说明 presence 会被触发。

但有两个硬限制：

1. **无法只“伪造 presence”而不加载 3D**：presence 触发后，客户端 AOI 仍要加载对应场景/实体资源；`UpdateAOI` 本身就会移动流式加载窗口。
2. **无法绕过服务器校验**：如果只发一个“我在某区域”的假位置包，而不真正移动玩家/AOI，服务器可能拒绝或不同步；插件 ABI 也没有直接发协议包的能力。

可以尝试的优化是：

- `WorldAOIMgr.SetAllDisable` / `SetCheckTypeDisable` 关闭部分 AOI 类型的可见性/渲染，只保留 entity 创建；
- 降低画质/加载优先级，减少 3D 资源开销；
- 但“完全不加载 3D 就拿到 presence”在当前客户端架构里做不到。

所以“伪造 AOI”不是一条独立新路，它已经包含在方案B 的 AOI 扫描里；能优化的是**加载开销**，不是跳过加载。
