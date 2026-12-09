# 赌狗的命 · API / 方法参考

本文件记录调查过的类、方法、签名、字段与实体入口，供后续版本直接查用，避免重复探针。
状态说明：`✅ 已验证可用`、`⚠️ 可调用但结果待定`、`❌ 实测失败/不可用`、`🧪 仅探针签名`。

## 1. 世界与服务入口

### `Lens.Gameplay.Modules.Azur.AzurWorld`

| 成员 | 签名 | 说明 | 状态 |
| --- | --- | --- | --- |
| `get_Instance` | `static AzurWorld get_Instance()` | 世界单例 | ✅ |
| `get_service` | `static SceneService get_service()` | 场景服务 | ✅ |
| `get_MapMgr` | `MapManager get_MapMgr()` | MapStore 所在管理器（静态/实例均尝试） | ✅ |
| `get_WorldMapMgr` | `WorldMapMgr get_WorldMapMgr()` | 世界位置/单位管理器 | ✅ |
| `get_CurWorldId` | `int get_CurWorldId()` | 当前地图 ID（实测 100） | ✅ |
| `get_SpecialMonsterHudManager` | `static SpecialMonsterHudManager` | 原生特殊奇波 HUD | ✅ |
| `get_EnemyGroupMgr` | `static EnemyGroupManager` | 怪物组管理 | ✅ |
| `get_WorldUnitGroupManager` | `static WorldUnitGroupManager` | 世界单位组 | ✅ |

### `Azur.Gameplay.World.Service.SceneService`

| 成员 | 类型 | 说明 |
| --- | --- | --- |
| `map` | `Azur.Gameplay.World.Service.Map.MapService` | 地图服务 |

### `Azur.Gameplay.World.Service.Map.MapService`

| 成员 | 签名 | 说明 | 状态 |
| --- | --- | --- | --- |
| `m_Server` | `ServerMap` 字段 | 服务端地图数据 | ✅ |
| `m_Local` | `LocalMap` 字段 | 本地地图数据 | ⚠️ |
| `GetObjectsIdByType` | `List<int> GetObjectsIdByType(int mapId, EWorldObjectType type)` | 静态刷怪对象 ID | ❌ 实测 null |
| `GetObjectsIdByTypeFromRebornPos` | `List<int> GetObjectsIdByTypeFromRebornPos(EWorldObjectType type)` | 重生点对象 ID | ❌ 实测空 |
| `GetWorldMapCreatePos` | 在 `WorldMapMgr` 上 | 世界坐标 | ✅ |
| `RefreshMapObjectState` | `void RefreshMapObjectState(int, ObjectServerData, bool, bool, ulong)` | 单对象刷新 | ⚠️ 数量不变 |
| `RefreshMapInfo` | `void RefreshMapInfo(WorldMap, WorldMapCmdType)` | 整图同步 | 🧪 |
| `RequestRemoteDynamicObjects` | `void RequestRemoteDynamicObjects(int, Action<int>)` | 请求动态对象 | ⚠️ |
| `RequestDynamicMapObjectIds` | `void RequestDynamicMapObjectIds(int, EWorldObjectType, Action<List<int>>)` | 请求整类 ID | ⚠️ 可能触发同步 |
| `ApplyDynamicWorldObject` | `void ApplyDynamicWorldObject(WorldObj)` | 应用动态对象 | 🧪 |
| `get_IsScenePrepared` | `bool` | 场景是否准备 | ✅ |

### `Azur.Gameplay.World.Service.Map.ServerMap`

| 成员 | 签名 | 说明 | 状态 |
| --- | --- | --- | --- |
| `UpdateObjectRefreshTime` | `void UpdateObjectRefreshTime()` | 本地刷新时间重算 | ❌ 数量不变 |
| `ResetObjectServerData` | `void ResetObjectServerData(int objectId)` | 清对象服务端数据 | ⚠️ 可调用 |
| `CreateServerData` | `ObjectServerData CreateServerData(int objectId)` | 新建服务端数据 | ✅ |

### `Azur.Gameplay.World.WorldMapMgr`

| 成员 | 签名 | 说明 | 状态 |
| --- | --- | --- | --- |
| `RefreshAllMapObjectState` | `void RefreshAllMapObjectState()` | 全图本地重建 | ❌ 单独无效；疑为同步入口之一 |
| `GetWorldMapCreatePos` | `bool GetWorldMapCreatePos(int objectId, out Vector3)` | 对象创建坐标 | ✅ |
| `CreateUnit` | `void CreateUnit(AOIWorldMapCreateData)` | 创建单位 | 🧪 |
| `CreateDynamicUnit` | `void CreateDynamicUnit(AOIWorldMapCreateData)` | 创建动态单位 | 🧪 |
| `GetAllEnemyGroupWorldUnitInfoForDebug` | `WorldUnit GetAllEnemyGroupWorldUnitInfoForDebug(int)` | 怪物组单位调试信息 | 🧪 |

## 2. 特殊奇波数据与 HUD

### `Lens.Gameplay.UI.MapStore`

| 成员 | 类型/签名 | 说明 | 状态 |
| --- | --- | --- | --- |
| `m_specialPets` | `List<Protocal.Cs.WorldSpecialMonster>` | 特殊奇波列表（服务器下发） | ✅ 可读；常为 0 条 |
| `m_specialPets_sunc` | 同上 | 同步列表 | ✅ 可读 |
| `get_specialMonsters` | 返回列表 | 备用入口 | ✅ |
| `SetSpecialMonsterPos` | `void SetSpecialMonsterPos(WorldSpecialMonster, Vector3)` | 设置标记位置 | ⚠️ |
| `SyncMarkInfosSpecial` | `void SyncMarkInfosSpecial(CSWorldMapMark)` | 同步服务器标记 | 🧪 |
| `UpsertSpecialMonsterFromMail` | `void UpsertSpecialMonsterFromMail(uint, uint, uint, uint, Vector3)` | 本地插入 | 🧪 |
| `ReqWorldMapMarkAdd` | `void ReqWorldMapMarkAdd(MapMarkInfo, Action<MapMarkInfo>, Action)` | 请求地图标记 | 🧪 |
| `SyncMarkInfos` | `void SyncMarkInfos(CSWorldMapMark)` | 标记同步 | 🧪 |

### `Protocal.Cs.WorldSpecialMonster`

setter/getter：`mapId`、`objId`、`specialType`、`expireTime`、`index`、`init`、`isRandomMonster`、`groupId`、`petId`、`pos`（`Protocal.Cs.Position`）。

### `Lens.Gameplay.Modules.Azur.WorldHud.SpecialMonsterHudManager`

| 成员 | 签名 | 说明 | 状态 |
| --- | --- | --- | --- |
| `m_MainScreenOuterDistanceSqr` | `float` 字段 | 外圈显示平方距离 | ✅ 已用于超视距 |
| `m_MainScreenHudDistanceSqr` | `float` 字段 | HUD 显示平方距离 | ✅ |
| `OnSpecialMonsterDataAdd` | `void OnSpecialMonsterDataAdd(EWorldEvent, VarList)` | HUD 添加回调 | 🧪 |
| `OnSpecialMonsterDataRemove` | `void OnSpecialMonsterDataRemove(EWorldEvent, VarList)` | HUD 移除回调 | 🧪 |
| `OnKibossMonsterRefreshPos` | `void OnKibossMonsterRefreshPos(EWorldEvent, VarList)` | 刷新位置 | 🧪 |
| `TriggerHud` | `bool TriggerHud()` | 刷新 HUD（实测返回 true） | ✅ |
| `TryBindEntity` | `bool TryBindEntity(MainScreenTipsTarget)` | 绑定实体 | 🧪 |
| `RefreshTargetPosition` | `void RefreshTargetPosition(MainScreenTipsTarget)` | 刷新目标位置 | 🧪 |

## 3. 实体与伤害

### `Lens.Gameplay.Modules.BigWorld.EntityManager`

| 成员 | 签名 | 说明 | 状态 |
| --- | --- | --- | --- |
| `GetAllMonsters` | `static List<EntityHandle> GetAllMonsters()` | 全部怪物句柄 | ✅ |
| `CreateKiBoEntity` | `int CreateKiBoEntity(CreateKiBoEntityData, Action<EntityHandle>)` | 客户端造奇波 | 🧪 未使用 |
| `CreateSummonKiBoMonsterEntity` | `int CreateSummonKiBoMonsterEntity(CreateKiBoMonsterSummonData, Action<EntityHandle>, ELoadMode, Action<KiBoMonsterData>)` | 造召唤怪 | 🧪 |
| `OnServerSyncMonster` | `void OnServerSyncMonster(EntityHandle, BattleFieldData)` | 服务器同步怪物 | 🧪 |

### 伤害与血量

| 方法 | 签名 | 说明 |
| --- | --- | --- |
| `SkillConfigManager.GetElement` | `DamageElement GetElement(int elementId)` | 取伤害元素 |
| `DamageElement.Parse` | `IElement Parse()` | 解析元素 |
| `Entity.Execute` | `void Execute(IElement)` | 执行伤害 |
| `AliveProperty.AddLockHpData` | `int AddLockHpData(int lower, int upper, bool lockTotal)` | 锁血（1/10000） |
| `AliveProperty.RemoveLockHpData` | `void RemoveLockHpData(int id)` | 解锁 |

## 4. 怪物组

### `Lens.Gameplay.Modules.Azur.EnemyGroupManager`

| 成员 | 签名 | 状态 |
| --- | --- | --- |
| `CreateEnemyGroupUnit` | `EnemyGroupUnit CreateEnemyGroupUnit(EnemyGroupCreateArgs)` | 🧪 |
| `CreateDynamicEmenyGroupUnit` | `void CreateDynamicEmenyGroupUnit(ObjAppearIndexData, int)` | 🧪 |
| `AddServerDataDynamic` | `bool AddServerDataDynamic(ObjAppearIndexData, ulong, SCObjAppear)` | 🧪 |
| `ServerAddUnit` | `void ServerAddUnit(ObjAppearData, ulong, SCObjAppear)` | 🧪 |
| `GetAllCreateEnemyGroupUnits` | `List<EnemyGroupUnit>` | ⚠️ |

## 5. 数据表（静态点位/物种）

| 表 | 方法/字段 | 说明 |
| --- | --- | --- |
| `Azur.Gameplay.Table.TDWorldmapTable` | `TDWorldmap GetData(int mapId, int objectId)` | 地图对象配置 |
| `Azur.Gameplay.Table.TDWorldmap` | `get_spawnerId() -> int`、`get_Position() -> Vector3` | 刷怪点 |
| `Azur.Gameplay.Table.TDEnemyTable` / `TDEnemy` | `get_petId() -> int` | 敌人 → 宠物 ID |
| `Azur.Gameplay.Table.TDPetTable` / `TDPet` | `petrare` | 宠物稀有度（1–10 量级，8 会误判普通） |

## 6. 枚举

| 枚举 | 值 | 说明 |
| --- | --- | --- |
| `Lens.Gameplay.Modules.Azur.EWorldObjectType` | `FixedEnemies`、`RandomEnemies` | 地图对象类型 |
| `EWorldEvent` | 由 `OnSpecialMonsterDataAdd` 使用 | HUD 事件 |
| `WorldMapCmdType` | 由 `RefreshMapInfo` 使用 | 地图同步命令 |

## 7. 注入 / HUD 事件（1.15.0 探针）

### 探针输出速查

| 日志前缀 | 来源 | 内容 |
| --- | --- | --- |
| `probe <类>(<类型>):` | `ProbeApis` | 按关键字筛出的方法列表（`名字/参数数`） |
| `sig <类>.<方法>(参数) -> 返回` | `ProbeSignatures` | 目标方法的完整签名 |
| `varlist <方法>/<参数数>` | `ProbeInjectApi` | `Azur.Gameplay.Core.VarList` 的方法列表 |
| `eworld <名称>=<值>` / `missing` | `ProbeInjectApi` | `EWorldEvent` 候选事件枚举值 |

### HUD 添加回调

```
SpecialMonsterHudManager.OnSpecialMonsterDataAdd(EWorldEvent, VarList)
```

已确认：

- `m_specialPets` 的插入/改位置不会触发 HUD 渲染
- 真正添加需要这个事件；参数 `EWorldEvent` 的值与 `VarList` 的结构待探针确认

### 候选事件名

`SpecialMonsterDataAdd`、`SpecialMonsterAdd`、`AddSpecialMonster`、`SpecialMonsterUpdate`、
`SpecialMonsterRemove`、`SpecialMonsterDataRemove`、`SpecialMonsterRefresh`
（`ProbeInjectApi` 会逐个尝试，存在的输出枚举值，不存在的输出 `missing`）

### 本地插入相关方法（已验证/待验证）

| 方法 | 现状 |
| --- | --- |
| `MapStore.UpsertSpecialMonsterFromMail(uint,uint,uint,uint,Vector3)` | ✅ 能插入列表；C 顺序 `(mapId,petId,specialType,0,pos)` 有效 |
| `MapStore.SetSpecialMonsterPos(WorldSpecialMonster, Vector3)` | ✅ 可调用，需条目有真实 `objId` 才会被超视距保留 |
| `SpecialMonsterHudManager.TriggerHud() -> bool` | ✅ 返回 true，但不负责添加条目 |
| `SpecialMonsterHudManager.OnSpecialMonsterDataAdd(EWorldEvent, VarList)` | 🧪 待探针后调用 |
| `MapStore.SyncMarkInfosSpecial(CSWorldMapMark)` | 🧪 未使用 |

### 条目过滤规则（`ScanMapSpecials`）

- 读取 `objId`、`specialType`、`petId`
- `objId=0` 的条目会在 `GetWorldMapCreatePos(0)` 失败后被丢弃
- 列表有数据但全被过滤时日志：`special entries filtered: raw=N`

## 8. 使用注意

- 所有 IL2CPP 方法调用都需在游戏线程（`with_runtime_v2`）内执行。
- `GetObjectsIdByType` 实测返回 null，暂不作为可靠数据源。
- `RefreshAllMapObjectState` + `RequestDynamicMapObjectIds` 周期调用会导致实体累积卡死；只可一次性执行。
- `m_specialPets` 为空时，原生 HUD 距离扩展没有内容可显示；数据来自服务器下发。
