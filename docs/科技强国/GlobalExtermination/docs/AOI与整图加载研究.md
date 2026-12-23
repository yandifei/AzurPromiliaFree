# AOI、整图加载与攻击链研究（0.2.2）

> 针对问题：客户端有没有整图快照？能不能一次加载全图奇波？能不能 hook 死亡函数直接判死？GM 验证是什么？第三级补漏能否落地？
> 数据来源：本插件 IL2CPP 探针（1739 行导出）+ 现有插件源码（CameraTools / RarityScan / CombatTools）。

> **当前版本 0.41.3**：普通阶段已回退 0.4.9 的 45 点/120m、8 倍 AOI、500ms/5s、
> 无位置接管、无补漏路径，并修正 0.41.0 遗留的击杀过滤和点位候选过滤。0.40.x 的
> AOI 半径主路线、15 秒流式等待、位置接管和存活组补漏作为研究成果保留，当前普通阶段
> 不执行。0.40.2 实测见第 26 节，0.41.0 实测与 0.41.1 修正见第 26.3 节。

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

## 7. 给后端工程师的通俗解释

### 7.1 GM 是什么

游戏里每次造成伤害，客户端都要给这次伤害附一张「来源证明」：

- 普通技能：证明 = 技能 ID + 施法者 + 目标，客户端会检查冷却、距离、目标是否合法；
- `SkillVerifyTypeGM`：证明 = 「这是 GM 授权的伤害」，客户端跳过上述检查。

它不是服务器管理员账号，只是一个**校验类型枚举**。战斗工具的杀戮光环就是伪造这张 GM 证明，把伤害交给游戏自己的结算逻辑，所以能打任意已加载的奇波。

用 Python 伪代码理解：

```python
target = entity_manager.get_entity(entity_id)      # 拿到实体
damage = DamageElement(config, source, verify=GM)  # 造一次 GM 伤害
damage.formula = FormulaUtility.calculate(...)     # 估算伤害/段数
target.execute(damage)                             # 走游戏自己的扣血、死亡、掉落、事件
```

死亡后游戏会调用 `EntityManager.OnEntityDead(id, server)`，我们 hook 这个函数做击杀计数。

### 7.2 AOI 是什么

**AOI = Area of Interest（兴趣区域）**。

游戏不会把整张地图的怪物、宝箱、地形都放进内存，而是以玩家（或相机）为中心维护一个「窗口」：窗口内的对象才创建（实例化），窗口外的卸载。相当于后端的「分页/懒加载 + LRU 缓存」，只不过缓存的是 3D 对象。

`WorldAOIMgr` 就是这个窗口的管理器：

| 方法 | 作用 |
| --- | --- |
| `UpdateAOI(Vector3)` | 移动窗口中心（CameraTools 自由相机就是每帧把中心移到相机） |
| `get/set_AOIRangeScale(float)` | 缩放窗口半径（0.2.2 的倍率滑条） |
| `SetDefaultVisibleRange(int)` | 设置窗口可见距离 |
| `IsAllLoadDone()` | 本窗口是否加载完成 |
| `ForceCompleteLoadingAOI()` | 强制完成加载 |
| `CreateEnemy(...)` / `CreateEnemyEntity(int)` | 在窗口里创建敌人实体 |

所以「未加载的奇波打不了」不是伤害距离限制，而是**它根本不在 `EntityManager` 的列表里**，没有 `EntityHandle` 可以交给 `Execute`。

客户端有地图的「配置表 + 服务器状态」（`MapService.GetObjectsIdByType` 像一次数据库查询，返回整图对象 id），但没有对应的「对象实例」；实例由 AOI 按窗口创建。

## 8. 0.3.0 的三个最小验证（一次测试全覆盖）

打开全图路线，设置区底部新增三项：

### 8.1 AOI 加载倍率（滑条 1–5）

- 开始循环时日志：`AOI range scale 1 -> 2`；
- 对比 `route scene 100 ... visits=N`、击杀数和帧率；
- 停止/卸载自动恢复：`AOI range scale restored to 1`。

预期：倍率越高，单个传送点加载范围越大、传送点越少；如果日志显示倍率变了但 visits 不变，说明创建半径被服务器/AOI 质量策略钳制，下一步改用 `SetDefaultVisibleRange`。

### 8.2 AOI 中心扫描（不传送）

- 勾选后不再传送玩家，而是每个点调用 `UpdateAOI(point)` 移动加载窗口；
- 日志：`AOI scan moved to x,z`，然后照常 `spot kills +N`；
- 风险：玩家离开 AOI 可能掉地形/被服务器拉回；远处实体伤害可能被服务器拒绝；
- 收益：如果服务器接受，传送时间完全省掉，是最大的提速。

### 8.3 按地图快照创建实体（采样）

- 勾选后首次扫描会执行：
  - `MapService.GetObjectsIdByType(scene, FixedEnemies/RandomEnemies/AffixBoss)` 打印整图对象数量；
  - 采样 3 个对象：id、是否有坐标、是否有服务器数据；
  - 取第一个对象尝试 `WorldAOIMgr.CreateEnemeyEntity(id)`，打印 `monsters before -> after`。
- 日志关键字：`snapshot FixedEnemies count=N`、`snapshot sample ...`、`snapshot create id=... monsters X -> Y`。
- 如果 `before -> after` 增加，说明「按快照 + 游戏创建函数加载远处实体」可行；如果不变或报 exception，说明这个入口需要更多参数（`CreateEnemy` 的 `EnemyUnitKey` 等），再换下一个入口。

## 9. 测试顺序建议

1. 先只开「AOI 加载倍率 2」，跑全图路线，确认不崩、帧率可接受、visits 是否下降；
2. 再单独开「AOI 中心扫描」，观察玩家是否掉地形、击杀数是否增长（远端伤害是否生效）；
3. 最后开「按地图快照创建实体」，只看日志的 before/after，不要求真的杀怪；
4. 三项日志都拿到后，再决定产品化路线（AOI 中心扫描 or 快照创建 or 只保留倍率）。

## 10. 0.3.0 实测与 0.3.4 修正

### 10.1 0.3.0 结果

- `AOIRangeScale 1 -> 2.01` 生效，但场景 100 传送点仍 49 个（说明创建半径没有明显放大，或被服务器/AOI 质量钳制）；
- AOI 中心扫描：移动后只加载到保护物种 500220，普通奇波没有出现；`UpdateAOI` 只移动流式中心，不会自动把远处敌人实例化；
- 快照：`FixedEnemies 478`、`RandomEnemies 68`，样本都有坐标和服务器数据；
- 直接 `CreateEnemeyEntity(worldMapId)` 不创建实体（`monsters 9 -> 9`），参数不是 worldMapId。

### 10.2 0.3.4 正确创建链（字段来自 dump）

```text
AOIBaseInfo{ pos, logicType=Enemy, createSource=WorldMap, aoiRange=50, ignoreHeight=true, ignoreView=true }
AOIWorldMapCreateData{ worldMapId=objectId, isFromServerSync=true }
  -> CreateBriefItem(info, createData) -> itemId
  -> CreateEnemeyEntity(itemId)
```

字段偏移全部来自 `probe_AOIBaseInfo.txt` / `probe_AOIWorldMapCreateData.txt`，不再猜测参数类型。

### 10.3 待验证

- brief item 创建后实体是否真的出现；出现后能否被 `Strike` 打死、服务器是否回滚；
- AOI 中心扫描需要配合 `ForceCompleteLoadingAOI()`（已加）；若仍无效，再试 `CalcImmediately(int)` / `SetNeedRefreshPos`。

## 11. 常见疑问（0.3.9 实测后）

### 11.1 AOI 加载倍率到底改了什么

`AOIRangeScale` 是一个**全局倍率**，AOI 计算「某个物体该不该创建」时，会把配置里的创建半径乘以它。

- 倍率 1：默认半径；
- 倍率 3：大约把创建窗口放大到 3 倍半径，远处更多怪物/物件被实例化；
- 它不是「视野」，也不是「相机」；移动窗口中心是 `UpdateAOI(pos)`，缩放窗口大小是 `AOIRangeScale`。

所以你的理解接近但不完全：不是把视角交给程序，而是**把 AOI 流式加载窗口的中心交给程序移动**，玩家和相机都没动。

为什么之前传送方案调倍率 2 没效果：传送方案本来就落在每个刷新点，AOI 已经覆盖目标；倍率只影响「一个点能覆盖多大范围」，所以传送点数不变。AOI 中心扫描方案里，倍率直接决定每个扫描点能带出多少实体——这次倍率 3 + 每 0.5 秒刷新中心，才出现 5 分钟 1103 杀的效果。

### 11.2 MapService 的快照里有什么

`MapService.GetObjectsIdByType(scene, EWorldObjectType)` 返回的是**地图配置对象**（TDWorldmap 里的对象 id），按类型分组，包括：

- 敌人刷新组（FixedEnemies / RandomEnemies / AffixBoss）
- 宝箱、采集物、解谜、传送点、NPC、可交互物件等所有世界对象

对每个 objectId 还能查：

- `GetDynamicData(objectId)` / `GetRemoteDynamicData(scene, id)`：配置（worldMapId、mapId、pos、rot、spawnerId、expandId）
- `GetServerData(objectId)` / `GetRemoteServerData`：服务器状态（`objectId`、`active`、`complete`、`bornPosition`、`presenceAgents`、`syncData`、`objIndex`、`version`）
- `IsObjectActive` / `IsObjectComplete` / `IsObjectNeedCreate`

它**不记录生命值、也不直接记录某只奇波是否死亡**。`active/complete` 是服务器对象状态（是否还存在/是否已完成交互），不是 HP。活体、HP、死亡都是 AOI 实例化之后 `Entity` 上的运行时数据。

### 11.3 另外两个方案现在怎么样

**一次性创建全图实体 + hook 死亡函数击杀**：

- `CreateBriefItem(AOIBaseInfo, AOIWorldMapCreateData)` 已经成功（`brief item id=114088`），说明 AOI 条目能凭空造出来；
- 但 `CreateEnemeyEntity(itemId)` 没有实例化实体（`IsEntityCreated=false`、`monsters 8 -> 8`）；
- 下一条候选是 `CreateEnemy(EnemyUnitKey, ...)`，需要服务器的 `EnemyUnitKey/ObjIndex/presence` 和 `WorldMapObjCfgData.expandId`；即使造出来，服务器不认的话伤害/掉落会被回滚；
- hook 死亡函数只能作用于已存在实体，不能替代创建。
- 结论：可继续验证，但优先级低于 AOI 扫描，因为 AOI 扫描已经达到「人不动、批量加载、批量击杀」。

**扩大 AOI 到全图**：

- 就是 `AOIRangeScale` / `SetDefaultVisibleRange`；倍率 3 已有效，继续调高受性能/AOI 质量策略限制；
- 全图一个窗口不现实，实际做法就是现在的「AOI 中心网格扫描 + 倍率」。

### 11.4 日志里的 still-alive 是什么

0.3.9 起每个点结束打印：

```text
spot end still-alive=N gone=M
```

- `still-alive`：本点打过、但 `aliveState` 仍是命中前基线的实体数（可能是伤害没生效/服务器不接受/还在死亡动画）；
- `gone`：句柄已经消失的实体数；
- 如果长期 `still-alive` 很高，就说明远端伤害不被服务器接受，需要改回传送或缩短距离。

## 12. AOI 倍率与“瞬间全图移动”的误区

### 12.1 8 倍饱和的意义

`AOIRangeScale` 放大的是**客户端** AOI 创建半径，不是服务器 presence 半径。

- 服务器只对“当前 AOI 中心附近”下发 presence；
- 客户端半径再大，也只能实例化服务器已经批准的这些对象；
- 当客户端半径超过服务器 presence 窗口后，可实例化的对象数量不再增加，这就是 8 倍饱和（8→37、9→27、10→31）。

所以倍率的意义是：**在同一个中心点，尽量把服务器已经批准的实体都实例化出来，减少中心点数量**；它不能扩大服务器批准的范围。

### 12.2 UpdateAOI 瞬间全图移动能拿到所有 presence 吗

不能。原因：

1. **presence 是异步的**：`UpdateAOI` 只是移动请求中心，服务器 presence 要经过一次网络往返才回来；
2. **实体创建是逐帧的**：AOI 线程按帧计算、加载资源，瞬间移动会跳过大部分区域；
3. **AOI 会卸载旧区域**：中心移走后，前一个区域的实体被卸载，不会累积在内存里；
4. **服务器有自己的兴趣范围**：它不会因为客户端快速扫过就一次性下发整图 presence。

所以“瞬间全图移动”通常只会得到**最后一个区域**的实体，中间区域既没有 presence，也没有加载。

### 12.3 正确的全图扫描

必须**逐点停留**：

```text
UpdateAOI(point) -> 等 presence + 资源加载 -> 击杀 -> 下一个点
```

当前实现每点约 5 秒（500ms settle + 最多 5 秒等待），45 点/图，两图 9 分 19 秒。

可以尝试把每点停留降到 3–4 秒，但不能再“瞬间全图”，否则会漏掉中间区域。

## 13. 0.27.0：补漏等于第二次全图，已移除

0.26.0/0.26.1 的普通阶段在首次 AOI 路线结束后又调用
`BuildSnapshotVerifyRoute`：读取整图 `FixedEnemies/RandomEnemies` 对象，按
`GetServerData.active && !complete` 筛出“还需处理”的对象，再为每个剩余对象生成一个
`Stage::Verify` 的 AOI 中心，逐个移动 AOI 后灭杀。AOI 模式特意把旧的 60 米跳过改成
0，所以它不是只对少量失败点复核，而是一张覆盖剩余 active 对象的第二张全图路线。

0.26.1 的 16 倍实测证据：

```text
route snapshot sweep scene 101 positions=636 coverage=896 radius=896 visits=4
FixedEnemies objects=627 alive=95 visits=80
RandomEnemies objects=21 alive=21 visits=14
verify route from map snapshot visits=94
```

随后 94 个 verify 点几乎全部 `spot kills=0`，只有一次 +5（总击杀从 43 到 48）；同一次
测试中 4 个主路线点已经清掉 43 个。也就是说补漏既耗时，又几乎打不到东西。服务器
`active` 是对象状态，不是“此刻在 AOI 内且可被伤害的活体清单”，把它当补漏依据会生成
大量空点。

0.27.0 的修正：

1. 删除 `BuildVerifyRoute`、`BuildSnapshotVerifyRoute` 和普通阶段的 verify 分支；
   首次路线清完直接进入小首领阶段。
2. `BuildSnapshotSweepRoute` 一开始就只收集服务器同步且未完成的整图对象
   （`active && !complete`），再用 `GetWorldMapCreatePos` 取坐标；不再先对 636 个
   全部对象规划、事后再补 active 对象。
3. 新增 AOI 实际范围探针：`GetWorldAOIDebugVisibleRange`、`GetCurCreateCount`、
   `GetIgnoreCount`、`m_LoadDist`，并在每个落点记录已加载怪物到中心的 `farthestXZ`。

因此当前设计是“每条路线只走一遍”。是否能只留 2 个点取决于 8 倍下真实加载范围；
`GetCreateRange(OtherMonster)=56`、`coverage=base*scale` 只是当前规划公式，实际加载
范围以 `farthestXZ` 和 `debugVisible/loadDist` 日志为准。

## 14. 0.27.1–0.27.7 的新实测

### 14.1 8/16 倍路线产出

场景 101：

```text
8x:  14 点 -> 93 杀（第一轮）
     13 点 -> 127 杀（第二轮；界面累计 220）
16x: 5 点 -> 149 杀（重新开始的一轮）
```

两个 8 倍轮次里只有 5 个点有击杀，其余 8–9 个点是空点；16 倍 5 个点里 4 个有击杀。
路线点数随倍率从 13–14 降到 5，但单轮击杀并不是随倍率成倍增长。

### 14.2 MapManager 没有普通敌人节点

场景 101 探针得到：

```text
GetAllNpcNode=59, GetAllCollectionNode=17,
GetAllSpecialPetNode=0, GetAllMythicalPetNode=0,
GetAllEnemyNode/GetAllMonsterNode missing,
kiboHabitat/kiboGroup/specialPet 等 mapSievingType 分类 count=0,
MapStore.m_specialPets=0
```

因此“用 MapManager 节点列出整图普通奇波活体”在当前版本不可实现；MapManager 只提供
UI 地图节点。普通奇波整图对象仍来自 MapService 的 FixedEnemies/RandomEnemies。

### 14.3 AOI 范围 API 不直接给出倍率结果

```text
GetCreateRange(OtherMonster)=56
GetAOIVisibleRange=80, GetEnemyVisibleRange=30, GetEnemyInvisibleDist=5
```

这些值在 1/6/8/16/18 倍下都不变，说明它们是基础配置，不是 AOIRangeScale 后的最终
流式半径。`coverage=base*scale` 仍是规划公式，下一步必须用
`EnemyGroupManager.GetAllCreateEnemyGroupUnits()` 的实际组位置距离来测真实范围。

### 14.4 下一步

静态 648 个刷新组里只有一部分会变成当前活体，不能把 active 数量当奇波数。下一步路线
要用实时敌人组来剔除空点，并验证远程动态对象缓存是否能提供整图同步的当前对象。

## 15. 0.29.0–0.33.0：敌人组列表的最终结论

`EnemyGroupManager.GetAllCreateEnemyGroupUnits()` 在场景 100 有时返回 534 个组、938
个单位；组 `get_ObjID()` 与静态对象 id 对齐（Fixed 471/478，Random 60/68）。
最终结论：它是**整图已创建敌人组**，不是 AOI 局部窗口；但创建有滞后，地图刚进入
时只有 15 组/19 单位，稍后才变成 324 组/533 单位。0.32.11 在同一位置把它开到 1 倍
和 8 倍，组数分别为 264/267、最远 1043m，超过 56m/448m AOI 窗口，直接否定了
“AOI 局部组”的说法。0.29/0.30 的错误是拿开局不完整的已创建清单过滤整图候选；
0.31.0 已恢复用整图静态刷新组做初始候选，组列表只用于落点范围内的空组剔除。

游戏在路线外仍有大量没被旧循环处理的目标：

- 旧循环每个 AOI 点最多 40 轮，按玩家距离只打最近的 4–7 个目标；
- 最近几个目标若一直不死，会反复占据名额；
- 18:46–18:49 的一个 16 倍场景 100 测试里，单个点 `targets=265`、`loaded=307`，
  但只杀了 54 个。

0.29.0 曾用已创建组过滤候选；0.30.0 已取消每轮目标数和轮数两项限制，每轮提交当前 AOI
内全部合法目标；0.31.0 修复“新芽山谷首图只有 1 个点”——初始路线恢复整图静态候选，
并修复动态路线重建后游标被多 `++` 一次导致跳过/提前结束的 bug。

## 16. 0.32.0：曾按 1600m 规划，0.32.1 已撤回并改探针

0.31.0 实测 8 倍：

```text
scene 100 farthestXZ=1087 localFarthestXZ=1243
scene 101 farthestXZ=1336/1489 localFarthestXZ=1631
```

当时把 1.6km 的整图组/已加载实体距离当成 AOI 窗口，得到 200m 基础、8 倍 1600m 的
错误推断。0.32.1 已撤回 200m 写死，随后探针证明：`GetCreateRange(OtherMonster)=56`
就是敌人窗口的基础，8 倍为 448m；1.6km 只是整图已创建组或已加载实体的最远距离。

## 17. 0.33.0：AOI 敌人窗口实测 56m / 448m

用 `AzurWorld.get_AOI()` 取 `WorldAOIMgr`，遍历 `GetCreateItemDict()` 的
`AOIItemBase`，按 `m_IsInRange` 过滤、按 `GetCheckType()==OtherMonster` 分组，读
`m_Dist2D`。同一位置结果：

```text
1 倍：other=20，最大 m_Dist2D=55m
8 倍：other=187，最大 m_Dist2D=447m
56 * 8 = 448m
```

`GetWorldAOIDebugDesc(OtherMonster)` 的 count 20/187 与过滤数量一致；`GetPos` 会出现
更大的值（1 倍 598）是因为字典中还有范围检查项/大包围盒，必须用 `m_IsInRange`。
`EntityManager` 与 `EnemyGroupManager` 的整图距离在 1 倍/8 倍几乎相同（1043/1043、
598/434），不能用于 AOI 覆盖。

## 18. 0.35.5：16/18 倍实测 829m 平台

这是 IL2CPP 实际探针，不是按倍率外推。玩家固定在场景 100 野图，同一个 AOI 中心，
`WorldAOIMgr.set_AOIRangeScale` 依次设 1/16/18，读取 `AOIItemBase.m_IsInRange` +
`m_Dist2D` 并按 `GetCheckType()==OtherMonster` 过滤：

```text
1 倍:  other=3/52/52
16 倍: other=181/829/829
18 倍: other=185/829/829

格式: 数量 / 最大 m_Dist2D / 最大 GetPos
```

16 倍本地覆盖 896m、18 倍本地覆盖 1008m，但 16/18 倍最远普通敌人都停在 829m；18 倍
只多 4 个组，距离不增。结论：**16 倍下普通敌人的最远加载距离实测约 829m，继续升高
本地倍率没有距离收益**。这个 829m 是从本地 `AOIItemBase` 读数得到的平台；它不能单独
证明服务端 AOI 常数，也不能用来推断服务端 AOI 是否跟随玩家。

当前版本的规划覆盖：

```text
coverage = min(56 × 倍率, 829)
```

16 倍本地 896m 已超过平台，18 倍为 0 距离收益；16 倍是足够打到实测平台的倍率。
这里的 829m 是本次受控样本观察到的上限；16 倍 829m 与 18 倍 829m 的重复平台是直接
证据，若要更精确常数需要在更多位置重复同法。

## 19. 实体加载时间与路线规划

0.35.3 在玩家中心做了 20 秒逐秒跟踪：

```text
1 倍: loadedMonsters 稳定 1；整图组列表 535 不变
16 倍:
  elapsed 0..11 loaded=1
  elapsed 12 loaded=54
  elapsed 13 loaded=89
  elapsed 14 loaded=92
  elapsed 15 loaded=92
  elapsed 17..19 loaded=94
```

这说明本次样本里整图组列表是完整的，组创建滞后不是主因；实体流式加载在切换 AOI
倍率后约 12 秒开始、15 秒基本稳定。0.34 每点停留约 8–10 秒会漏掉后面的实体。

固定点 4m 去重（排除 5 个 protected/boss/weekly）地图几何：

```text
场景 100: 451 点，最大点对距离约 1797m，最小包围圆半径约 899m
场景 101: 587 点，最大点对距离约 2651m，最小包围圆半径约 1326m
```

单 AOI 覆盖整图所需倍率（base52）：100 约 17.3 倍、101 约 25.5 倍；即使开到最大
18 倍也只能覆盖 100，不能覆盖 101；再叠加服务端 829m 上限，单 AOI 覆盖 100 的 899m
也不成立，因此必须多中心。

0.36.0 曾把路线规划改为 **radius-829m 的贪心集合覆盖**（每步选覆盖未覆盖静态候选
最多的候选点作为中心，而不是 farthest-first）。按固定点数据模拟：

```text
场景 100: 829m 半径约 2 个中心
场景 101: 829m 半径约 4 个中心
```

0.36.0 实测 scene 100 用 2 个集合覆盖中心只击杀了 60：

```text
scene 100: routes=2，first pass 60；second pass 0；
           remainingCandidateGroups=494
```

而 22:35 的 0.35.6 探针在同一张图读到：

```text
enemy groups static match FixedEnemies total=478 live=467
enemy groups static match RandomEnemies total=68 live=60
```

也就是说，0.36.0 测试前约半小时 scene 100 仍有约 527 个存活单位；60 不能解释成
“整图已经清空”。0.36.0 的 2 个中心明显没有加载到这张图的大部分存活单位。
现有证据只能确认“2 个中心的结果远低于整图存活量”，还不足以单独证明集合覆盖或
远端 AOI 流式加载中的哪一环是唯一根因，因此不把 0.37.0 的“服务端 AOI 跟随玩家”
当作结论。

0.37.1 的处理是恢复已验证的普通阶段路线方向：保留 16 倍、829m 平台、15 秒加载等待、
最多 5 遍和剩余候选组审计；中心算法回退为 **farthest-first**。同一批固定点模拟：

```text
0.36.0 集合覆盖: 约 2/4 个中心
0.37.1 farthest-first: 约 4/5 个中心
```

同时新增 `groupMgrAlive`（存活单位数）和 `player`/`centerDist` 日志，用来区分
“已加载实体数”“已创建组数”“整图存活单位数”三个指标。是否能够用更少的中心
达到同样的清图量，需要用户实测对比，不再用一次 probe 的本地半径直接替代整图行为。

10 分钟计划：

```text
倍率 16
有效半径 829m
中心数 100/101 约 4/5，共 9 个（farthest-first）
每点等待 15 秒（实测 12 秒开始、15 秒稳定）
每遍纯等待约 135 秒；两遍约 270 秒
加击杀/20 轮零进展保护，两遍约 8–10 分钟
```

要“10 分钟全清”，目标应是在前 2 遍后 `remainingCandidateGroups=0`；如果还要第 3 遍，
时间会超过上限。829m 平台和 12–15 秒实体加载是已观测约束，继续提高本地倍率不能减少
这两项。

## 20. 0.37.0 的错误结论与 0.37.1 撤回

0.37.0 根据 0.36.0 首图 60 的结果，写下了以下结论并改了实现：

```text
服务端 AOI/实体存在围绕玩家
只移动本地 AOI 窗口拿不到远端实体
普通阶段每个中心都必须真实传送玩家
```

这个推断没有独立的服务端探针支持，而且与之前已经确认的行为冲突：

- 0.19.0 明确记录：首领路线恢复传送，**普通奇波继续 AOI**；
- 0.20.0 的首领实验只证明 AOI 不传送对首领挑战不可行，没有证明普通奇波必须传送；
- 0.36.0 的两个中心确实加载并击杀了目标，scene 101 的 4 个中心累计击杀 537，
  不是“远端中心完全没有实体”；
- 0.37.1 已在 0.37.0 未实测前撤回该改动，恢复普通阶段 AOI 中心扫描不传送。

0.36.0 首图 60 的真正原因还没有定论。当前日志能确认的事实是：

```text
0.36.0 scene 100: 2 个中心，60 杀，remainingCandidateGroups=494
0.36.0 scene 101: 4 个中心，477 杀，remainingCandidateGroups=393
22:35 scene 100 探针: FixedEnemies live=467/478, RandomEnemies live=60/68
```

所以不能把 60 解释成整图已清空，也不能只凭“玩家未传送”就断定服务端 AOI 没跟随。
0.37.1 先恢复已确认的路线方向，并把中心算法从集合覆盖回退到 farthest-first，
同时增加 `groupMgrAlive`、`player`、`centerDist` 诊断，等待下一轮实测区分：

```text
已加载实体数 loaded
已创建组数 groupMgrGroups / groupMgrUnits
整图存活单位数 groupMgrAlive
玩家到当前中心的距离 centerDist
```

## 21. 0.37.1 实测：只移动本地 AOI 窗口不够

0.37.1 在 16 倍、普通奇波、`AOI 中心扫描 不传送` 下的实测：

```text
scene 100: routes=3，passes=44+8+0，累计 52
scene 101: routes=4，passes=20+70+0，累计 90
两图累计 142
```

日志同时给出：

```text
scene 100 player=-220.01,-611.86
center 207.20,168.60  centerDist 879m  targets=41 loaded=41 groupMgrAlive=883
center -97.09,-970.79 centerDist 383m  targets=2  loaded=2  groupMgrAlive=866
center -751.52,8.44   centerDist 798m  targets=2  loaded=2  groupMgrAlive=861

scene 101 player=-250.18,1036.90
center -65.95,247.50   centerDist 781m  targets=0 loaded=0 groupMgrAlive=1117
center 1532.46,1482.41 centerDist 1799m targets=3 loaded=3 groupMgrAlive=1117
center 254.35,1474.82  centerDist 597m  targets=3 loaded=3 groupMgrAlive=1146
center 1056.67,229.55  centerDist 1493m targets=4 loaded=4 groupMgrAlive=1126
```

确认：

- 路线中心数量不是瓶颈，3/4 个中心都执行了；
- 目标过滤不是瓶颈，`groupMgrAlive` 还剩 861–1146；
- 玩家到远端中心 383–1799m 时，远端中心只加载到 0–4 个目标；
- 只移动客户端 AOI 窗口，服务端不会把远端实体同步下来。

## 22. 0.38.0：复用 SpecialKiboMarkers 的无传送位置接管

现成插件 SpecialKiboMarkers 已经验证：

```text
MoveNetwork.MarkDirty()
ServiceProxy.RequestUpdate(StateUpdateService)
  -> 游戏生成 StateUpdate
  -> hook 改写 MoveItem.info.pos
  -> 玩家 Transform 不动
```

它能在 6–9 秒内完成地图 100/101 的 72/97 个区域扫描。2026-12-16 23:46:53–23:47:03
它扫描地图 101 期间，本插件已有的 `MainChannel.Send` hook 看到 `stateUpdates` 从
11 增长到 110，说明强制发出的 StateUpdate 也经过本插件的 hook。

0.38.0 因此对普通阶段的每个 AOI 中心执行：

```text
SetPresenceTarget(center)
PulsePresence()               // MarkDirty + StateUpdateService.RequestUpdate
MoveAoi(center)               // 本地 AOI 窗口
等待 15 秒
清除 target + PulsePresence()  // 发回真实位置
```

整个过程不改玩家 Transform；首领阶段仍然真实传送。位置接管的 hook 字段来自
IL2CPP 运行时元数据，失败时使用 SpecialKiboMarkers 已验证的 profile 兜底。

## 23. 0.40.0：AOI 半径主路线 + 存活组补漏

### 23.1 0.38.0 的效率问题

2026-12-16 0:05:09–0:13:39（16 倍，位置接管已开启）：

```text
scene 101: 0:05:09–0:09:02，3m53s，392 杀
  pass1 0:06:39  90s  203 杀
  pass2 0:07:59  80s  189 杀
  pass3 0:09:02  63s    0 杀
scene 100: 0:09:16–0:13:39，4m23s，80 杀
  pass1 0:10:22  66s   75 杀
  pass2 0:11:28  66s    4 杀
  pass3 0:12:33  65s    1 杀
  pass4 0:13:39  66s    0 杀
两张图一轮 = 8m30s，472 杀
```

日志中目标多在中心建立后 0–4 秒出现，个别 11–15 秒，但 0.38.0 每点固定等 15 秒，
每个 pass 3 个中心就是 45 秒纯等待，4 个 pass 超过 3 分钟；5 遍静态路线重复又进一步
拉长。这是效率回退的直接原因。

### 23.2 0.18.7 的普通 AOI 代码

commit `08049c9`（0.18.7）：

```text
BuildSnapshotSweepRoute(..., 120.0)
  FixedEnemies + RandomEnemies 顺序
  120m 去重，最多 45 个中心

TickTravel:
  settleAt       = now + 500ms
  settleDeadline = now + 5000ms

TickSettle:
  targets > 0 立即进入 Kill
  没有 15 秒固定等待

TickKill:
  每轮 4–7 个目标，最多 40 轮

路线:
  单遍，没有多遍审计
```

0.4.9 的同类 45 点/120m 路线（8 倍）实测：

```text
scene 100: 4m42s，515 杀，still-alive=0
scene 101: 4m19s，787 杀，still-alive=0
两图合计 9m19s
```

0.18.7 有两个已知问题：

1. 固定 120m 间距，不使用 AOI 倍率/覆盖半径；把倍率从 8 改成 16 不会减少点位；
2. 每轮只提交 4–7 个目标，40 轮上限；AOI 内目标很多时会重复选前面的目标，后面的
   目标轮不到。

### 23.3 0.40.0 初版设计（5 秒方案已失败，见第 24 节）

保留 0.38.0 已修的：

- 位置接管（MarkDirty + StateUpdateService.RequestUpdate，玩家 Transform 不动）；
- 全量目标提交，不再每轮 4–7 个；
- 特殊奇波保护（见 [特殊奇波保护审计](特殊奇波保护审计.md)）。

从 0.18.7 借用并修正：

- 起手 500ms，`targets > 0` 立即进入 Kill；空点 5 秒超时；
- 单遍主路线，不再固定等待 15 秒或重复 5 遍；
- 主路线仍按 AOI 范围 `min(56×倍率, 829)` 做 farthest-first，不用固定 120m；
- 主路线结束后读取 `GetAllCreateEnemyGroupUnits` 的存活候选组（objectId 在
  `aoiCandidates` 且 `aliveUnits>0`），按同一 AOI 半径重新选中心逐点补漏；
- 每次补漏选覆盖存活组最多的中心；最多 45 个补漏中心；连续 3 个零击杀中心停止；
- 补漏使用 0.38.0 的位置接管和击杀管线，不使用真实传送。

关键区别：

```text
0.18.7: 45 个固定点/120m，单遍，每轮 4–7 目标
0.38.0: AOI 半径 3/4 个主中心，15 秒等待，最多 5 遍
0.40.0: AOI 半径主路线 + 基于存活组的逐点补漏；500ms/5s；全量目标
```

## 24. 0.40.0 的 5 秒实测失败与 0.40.1 修复

### 24.1 0.40.0 实测

16 倍短跑（0:52:50 scene 100）：

```text
coverage=829 visits=3
center 207.20,168.60: targets=6 → kills +10
center -97.09,-970.79: kills 0
center -751.52,8.44: targets=6 → kills +82
AOI static sweep pass=1 kills=92
```

8 倍长跑（0:53:35，截图状态）：

```text
scene 100:
  coverage=448 visits=8
  pass1 kills=0, supplement 3 centers kills=0
scene 101:
  coverage=448 visits=11
  pass1 kills=8, supplement +40,0,0
  累计击杀 48
```

中心日志：

```text
AOI visit ... center=207.20,168.60 settleMs=15000
AOI target appeared ... targets=3 loaded=3 groupMgrAlive=842
presence scan restore rewrites=3 retries=0
spot end still-alive=3 gone=0
```

### 24.2 核对

```text
AOI 移动：AOI scan moved 到 route center，和玩家位置不同，已确认
AOI 倍率：8x coverage=448，16x coverage=829，route visits 8/11 和 3/4，已生效
位置接管：presence scan hook=active，rewrites 增加，targetValid=1，已生效
实体/击杀：每个中心只有 1–3 个 target，scene 100 主路线 0 杀，未生效
```

根因：0.40.0 将每点等待从 15 秒改成 500ms 起手/5 秒超时，中心在 2–7 秒内结束。
0.35.3 在 16 倍同一路径实测 12 秒才开始加载、15 秒稳定；提前结束导致后续实体
永远不会进入 AOI，补漏也连续零击杀。`AOI visit ... settleMs=15000` 只是旧日志
字符串，实际等待 5 秒。

### 24.3 0.40.1

```text
aoiLoadUntil = now + 15s
settleDeadline = 15s
每 3 秒：AOI settle progress center=... elapsedMs=... entities=... targets=... rewrites=...
```

主路线、存活组补漏、位置接管、全量目标、特殊奇波保护不变。8 倍 coverage 只有 448m，
16 倍才是实测 829m；下一次测试应同时观察 `AOI settle progress` 的 3/6/9/12/15 秒
目标增长，确认 15 秒是否足够，而不是只看最终击杀数。

## 25. 0.40.1 慢尾与 0.40.2 主路线中心数

### 25.1 0.40.1 每图每轮

2026-12-16 1:05:34–1:22:46，16 倍：

```text
scene 100:
  1:05:34 开始
  主路线 3 个中心 1:06:41 完成，318 杀，67 秒
  补漏 25 个中心 1:15:52 结束，+70 杀，9 分 11 秒
  地图耗时 10 分 18 秒，388 杀

切图 12 秒

scene 101:
  1:16:04 开始
  主路线 4 个中心 1:17:32 完成，34 杀，88 秒
  补漏 14 个中心 1:22:46 结束，+162 杀，5 分 14 秒
  地图耗时 6 分 42 秒，196 杀

两图一轮 17 分 12 秒，584 杀
```

用户截图里的 `新芽山谷 388` 是 scene 100 结束、切图时的累计值。

关键对比：

```text
scene 100 主路线：3 个中心 × 15 秒 = 45 秒等待，318 杀
scene 100 补漏： 25 个中心 × 约 22 秒 = 9 分 11 秒，70 杀
```

补漏的每个中心只有 1–6 个 wanted target，部分中心 0 杀；这部分是慢尾。

### 25.2 历史最好数据

```text
0.4.9 (8 倍, 45 点/120m, 5 秒, 无位置接管):
  scene 100: 4m42s，515 杀
  scene 101: 4m19s，787 杀
  两图 9m19s，1302 杀

0.34.0 (8 倍, 固定路线两遍):
  scene 100: 1m24s，126 杀
  scene 101: 2m11s，273 杀
  两图 3m46s，399 杀

0.38.0 (16 倍, 15 秒, 最多 5 遍):
  scene 101: 3m53s，392 杀
  scene 100: 4m23s，80 杀
  两图 8m30s，472 杀

0.40.1 (16 倍, 15 秒, 主路线 + 补漏):
  两图 17m12s，584 杀
```

不同版本的击杀口径和地图状态不同；0.4.9 仍是记录中的最佳两图时间/击杀。

### 25.3 0.40.2 只改主路线点位

0.40.1 的 3/4 个 829m 中心是覆盖模型的最少点数，但每个中心只能加载一部分实体，
剩余 315/600 个存活候选组进入补漏，补漏单点产出 1–6 个目标，导致 9 分钟慢尾。
0.40.2 不修改等待、击杀、位置接管或补漏逻辑，只改主路线中心数量：

```text
reference: 0.18.7 的 45 个中心 / 8 倍 (448m)
target = clamp(round(45 * (448 / coverage)^2), 1, 45)

16 倍 coverage=829 -> 13 个中心
8 倍 coverage=448  -> 45 个中心
```

继续用 farthest-first：覆盖半径未能用完目标中心数时，继续选距离已有中心最远的
未使用候选点，直到达到目标数。补漏逻辑暂不变，等新一轮日志确认主路线增加后是否
能把慢尾压下去。

## 26. 0.40.2 实测与 0.41.0 回退（结案）

### 26.1 0.40.2 实测

2026-12-16，16 倍，主路线 13 个中心、每点 15 秒、保留补漏：

```text
第一轮:
  scene 100 1:52:25–1:56:55  4m30s  227 杀
  主路线 13 中心 1:52:25–1:56:09 3m44s 227 杀
  补漏 3 中心 1:56:09–1:56:55 46s 0 杀

  scene 101 1:57:07–2:03:59  6m52s  158 杀
  主路线 13 中心 1:57:07–2:00:55 3m48s 106 杀
  补漏 11 中心 2:00:55–2:03:59 3m04s +52 杀

两图 11m34s，385 杀
```

第二轮（未完成两图，用户停止）：

```text
scene 100 2:04:14–2:13:38  9m24s  723 杀
  主路线 13 中心 4m52s 425 杀
  补漏 12 中心 4m32s +298 杀
2:13:54 开始 scene 101，2:16:27 停止
```

对比 0.4.9（8 倍，45 点/120m，5 秒，无位置接管，无补漏）：

```text
scene 100 4m42s/515，scene 101 4m19s/787，两图 9m19s/1302
```

0.40.2 没有在时间或数量上超越 0.4.9。截图中的 `击杀 861` 是第二轮 scene 100
补漏阶段的中点状态。

### 26.2 0.41.0 普通阶段回退

```text
BuildFixedSpacingRoute: 45 points, 120m
AOI scale: min(设置, 8)   // 0.4.9 最好成绩是 8 倍
settle: 500ms
empty timeout: 5s
presence: off
supplement: off
route: single pass
kill loop: 每轮最近 16 目标; maxHits 不随机; killInterval 原值; 普通绝对 40 轮上限
```

保留：特殊奇波保护、死亡钩子、首领/小首领/每周阶段、界面、配置持久化。
0.4.9 的 16 目标分块已恢复；0.40.x 的全量目标路径保留在 `kLegacyOrdinarySweep=false`
的源码分支中。保护层仍保留。

源码保留 0.40.x 路径：`BuildAoiCenters`、`PlannedAoiCenterCount`、
`BuildAoiSupplementCenter` 等；`kLegacyOrdinarySweep=false` 可重新启用 0.40.2 的
13 中心 + 补漏实验路径。0.41.0 普通阶段日志应看到：

```text
legacy ordinary AOI scale=8 (setting capped from 16)
route snapshot sweep scene ... coverage=448 targetCenters=45 visits=45
AOI visit ... settleMs=5000
legacy ordinary sweep done ...
```

不应看到 0.40.x 的 `AOI static sweep pass=1` 或 `AOI supplement`。

### 26.3 0.41.0 实测与 0.41.1 补齐

2026-12-16 17:18–17:33 本地时间，0.41.0：

```text
第 1 轮：9m10s，607 杀
  scene 100 4m12s / 108
  scene 101 4m47s / 499
第 2 轮：scene 100 4m45s / +310，未完成停止
```

0.4.9 基准 9m19s / 1302，0.41.0 未超越。日志显示两处 0.4.9 后的行为残留：

1. 普通阶段 `Wanted` 仍把 `Category::Elite` 作为目标（小首领开关关闭也打）；
   日志出现大量 `specials=500024` 单目标和 20 次 40 轮上限，单点约 14 秒。
2. AOI 点位候选仍调用 `NearBossPoint` / `SnapshotTargetAllowed`，日志
   `positions=532 objects=546`，比 0.4.9 的“全部对象”少 14 个。

0.41.1 修正：

```text
Wanted(ordinary): Enabled(s, info.category)       // 严格按开关，0.4.9
route candidates: all FixedEnemies/RandomEnemies   // 不按目标类别过滤
```

0.41.1 已部署并在 9:37:42 加载；待下一轮实测。AOI 范围本身在 0.41.0 已正确为
8 倍/448m，问题在点位候选和击杀过滤，不在移动范围。
