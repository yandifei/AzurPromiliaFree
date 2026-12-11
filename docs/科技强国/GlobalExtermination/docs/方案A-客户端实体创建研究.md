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
