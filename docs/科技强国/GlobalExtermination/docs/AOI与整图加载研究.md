# AOI、整图加载与攻击链研究（0.2.2）

> 针对问题：客户端有没有整图快照？能不能一次加载全图奇波？能不能 hook 死亡函数直接判死？GM 验证是什么？第三级补漏能否落地？
> 数据来源：本插件 IL2CPP 探针（1739 行导出）+ 现有插件源码（CameraTools / RarityScan / CombatTools）。

## 1. 结论先行

| 设想 | 结论 |
| --- | --- |
| 客户端有整张地图的快照 | **有配置/对象快照，没有活体实体**。`MapService.GetObjectsIdByType(scene, type)` 能列出整图对象 id，`GetServerData/IsObjectComplete` 能查服务器状态；但未加载区域没有 `Entity`、没有 HP |
| 扩大 AOI 一次加载更多实体 | **可行**。`WorldAOIMgr.AOIRangeScale` 是静态 float，`set_AOIRangeScale` 可直接调；0.2.2 已加「AOI 加载倍率」滑条 |
| 把 AOI 中心移到远处加载、人不传送 | **理论可行、需实测**。`WorldAOIMgr.UpdateAOI(Vector3)` 就是 CameraTools 自由相机用的流式中心；风险是玩家离开 AOI、远端伤害被服务器拒绝 |
| 一次创建全图奇波实体 | **不建议**。`CreateEnemy/CreateMonsterEntity` 需要服务器下发的 `EnemyUnitKey/CreateMonsterData/presence state`；客户端伪造会不同步、无掉落、可能被服务器重置，数千实体也会拖垮帧率 |
| hook 死亡函数直接判死 | **不能解决根本问题**。死亡函数只能作用于已存在的实体；未加载实体在进程里不存在，hook 也拿不到 |
| 第三级补漏（普通奇波） | **可以落地**。用 `MapService.GetObjectsIdByType` + `GetServerData/IsObjectActive/Complete` + `GetWorldMapCreatePos` 就能得到「整图对象 + 存活状态」，下一步实现 |

## 2. GM 验证与攻击链

### 2.1 GM 是什么

`SkillVerifyTypeGM` 里的 GM 是 **GameMaster（游戏管理员）**。战斗工具伪造一次伤害时，会构造 `CustomBattleVerifyInfo`，把 `skillVerifyType` 设为 `SkillVerifyTypeGM`，等于告诉客户端战斗系统「这次伤害已由 GM 授权」，从而跳过普通技能的目标/冷却/合法性检查。它只是**客户端校验类型**，不是服务器 GM 账号。

### 2.2 攻击链

```
读取目标 EntityHandle
  -> MonsterData / AliveProperty
  -> DamageElement.Parse(元素配置, SkillSourceStruct.s_default, CustomBattleVerifyInfo{GM})
  -> FormulaUtility.Calculate(...) 估算伤害/段数
  -> Entity.Execute(IElement)
  -> AliveProperty / AliveData (hp、aliveState、IsBeKill)
  -> 死亡：EntityManager.OnEntityDead(id, server)
  -> 死亡事件 / 任务条件 / 掉落 / 服务器同步
```

`Strike` 只需要实体 id 和有效的 `EntityHandle`，**不做距离检查**；但实体必须先被 AOI 创建出来。所以「光环没有半径扩大」不是距离限制，而是「未加载实体不存在」。

## 3. 客户端地图数据（探针结果）

`Azur.Gameplay.World.Service.Map.MapService` 的关键方法：

```text
GetObjectsIdByType(System.Int32 scene, EWorldObjectType type) -> List<Int32>
GetObjectsIdByType(scene, type, Int32[] areaIds) -> List<Int32>
GetObjectsIdByTypeFromRebornPos(EWorldObjectType)
GetDynamicData(objectId) -> WorldMapObjCfgData
GetServerData(objectId) -> ObjectServerData
IsObjectActive(objectId) / IsLocalObjectActive(objectId)
IsObjectComplete(objectId) / GetObjectCompleteState(objectId)
IsObjectNeedCreate(objectId) / IsServerObjectNeedCreate(objectId)
QueryRemoteDynamicObjectsIdByType(scene, type) -> List<Int32>
GetRemoteDynamicObjectsIdByType(scene, type, Action<List<Int32>>)
RequestRemoteDynamicObjects(scene, Action<Int32>)
GetRemoteServerData(scene, objectId)
```

含义：

- `GetObjectsIdByType` 是客户端基于 `TDWorldmap` 表的整图对象列表（可按区域过滤），**这就是你说的「客户端一定有一份地图快照」**；
- `GetServerData` / `IsObjectComplete` / `IsObjectActive` 是该对象的服务器状态（是否已交互/完成/还存在）；
- 位置可以走 `MapManager.GetWorldMapCreatePos(objectId)` 或 `TDWorldmap.Position`；
- `MapStore`（`Lens.Gameplay.UI.MapStore`）只是 UI 地图仓库（`m_specialPets` 特殊奇波、`m_markInfoDic` 标记、解锁状态），**不是**普通野怪实体清单。

所以：**整图点位/状态有，整图活体没有**。活体只在 AOI 范围内由 `WorldAOIMgr` 创建。

## 4. AOI 系统（探针结果）

`Lens.Gameplay.Modules.Azur.WorldAOIMgr` 的关键成员：

```text
get_AOIRangeScale() / set_AOIRangeScale(System.Single)     static
SetDefaultVisibleRange(System.Int32)
SetDefSpecialRange(System.Int32)
SetDefaultVisibleParam(AOIQualityAgent)
UpdateAOI(UnityEngine.Vector3)                              // 移动流式中心
UpdateAOI(System.Single)                                    // 每帧更新
GetCreateRange(EAOICheckType) / GetCreateHeight(...)
IsAllLoadDone() / IsAllForceLoadDone()
ForceCompleteLoadingAOI()
CalcImmediately(System.Int32)
AddExcludeRange(...) / RemoveExcludeRange(...)
SetAllDisable(bool, ...) / SetCheckTypeDisable(...)
CreateEnemy(...) / CreateEnemyEntity(...) / CreateWorldEntity(...)
IsEntityCreated(System.Int32)
```

`CameraTools` 的自由相机就是每帧把 `UpdateAOI(cameraPos)` 调过去，让场景围绕相机加载/卸载；退出时恢复为玩家位置。这说明 **移动流式中心不需要移动玩家**。

### 4.1 路线 A：AOI 倍率（0.2.2 已实现）

- 0.2.2 增加「AOI 加载倍率」滑条（1–5），开始时 `set_AOIRangeScale(倍数)`，停止时恢复原值。
- 预期效果：同一个传送点加载范围变大，一次清掉更多组，传送点数下降。
- 风险：创建数量受服务器/AOI 质量策略限制；过高倍率可能掉帧或触发保护。

### 4.2 路线 B：AOI 中心扫描（未实现）

- 保持玩家原地，把 `UpdateAOI(gridPoint)` 移到每个区块，等 `IsAllLoadDone()`，再 `Strike` 该区域加载出来的奇波。
- 优点：完全不需要玩家传送，理论速度最快。
- 风险：
  1. 玩家离开 AOI，可能掉出地形/被服务器拉回；
  2. 远端实体伤害是否被服务器接受未验证；
  3. AOI 移动会卸载玩家周围场景，恢复要时间。
- 结论：作为下一阶段实验，先做单点最小验证，再决定是否产品化。

### 4.3 路线 C：一次创建全图实体（不建议）

- `CreateEnemy` 需要 `EnemyUnitKey`、`CreateMonsterData`、`ESvrObjPresenceState` 等服务器数据；`CreateMonsterEntity` 是服务器同步驱动的创建路径。
- 即使伪造成功，服务器不认这些实体：伤害可能被回滚、没有掉落、每日次数不结算，还有数千实体的性能问题。
- `AliveData.SetAliveState` / `IsBeKill` 只改本地状态，服务器仍认为存活。
- 结论：技术上能写，工程上不可维护，放弃。

### 4.4 路线 D：hook 死亡函数（不解决根本问题）

- 死亡函数 `EntityManager.OnEntityDead` 只能对**已存在**的实体生效；未加载实体没有 `Entity`/`Handle`，hook 拿不到。
- 对已加载实体我们已经在用；把它改成「一击必死」只能省掉多段伤害的几帧，省不掉传送。
- 结论：适合用来做击杀计数（0.1.6 已做），不适合用来扩大覆盖。

## 5. 第三级补漏的落地方案

下次实现（不需要再猜）：

1. `MapService.GetObjectsIdByType(scene, EWorldObjectType.FixedEnemies / RandomEnemies / AffixBoss)` 取整图对象 id；
2. 对每个 id：`GetServerData(id)` 或 `IsObjectComplete/IsObjectActive` 判断是否还存在/未完成；
3. `MapManager.GetWorldMapCreatePos(id)` 或 `TDWorldmap.Position` 取坐标；
4. 与已扫点位比对，生成补漏路线；
5. 若需要「向服务器请求最新动态对象」，用 `QueryRemoteDynamicObjectsIdByType` / `GetRemoteDynamicObjectsIdByType(scene, type, callback)`。

这套数据完全来自客户端已有快照 + 服务器状态，不需要伪造实体。

## 6. 0.2.2 交付

- 新增「AOI 加载倍率」设置（1–5），开始应用、停止恢复，日志 `AOI range scale X -> Y` / `AOI range scale restored to X`。
- 探针扩展：导出 `WorldAOIMgr`、`MapService/LocalMap/ServerMap`、`ExternalManager`、`CreateMonsterData` 的方法签名（开发者模式）。
- 本文档记录全部结论，供后续实现第三级补漏 / AOI 中心扫描时直接使用。
