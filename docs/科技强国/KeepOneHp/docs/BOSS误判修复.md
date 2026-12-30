# BOSS 误判修复：为什么插件没认出「铁鬃霸主」

版本：0.0.1（作者 laoyb114514 / yandifei）
日期：2026-12-30

## 结论

旧插件（以及本次重构的第一版）用 `EEntityType.KiBoBoss` 判定 BOSS，
但野外 BOSS「铁鬃霸主」的 `EEntityType` 是 `Monster`，BOSS 标记在
`MonsterData.monsterType == EMonsterType.BOSS` 上。

**判定用错了字段，BOSS 从头到尾没有被识别，自然没有加锁。**

实测证据：

```
GetKiBoList(KiBoBoss)  -> 0 个
GetKiBoBoss()          -> null
monsterType scan       -> BOSS(id=91032)
```

修正后首次加锁日志：

```
element lock applied: entity=91032 unique=8596480118422833695 lock=2
```

## 1. 现象

用户开启插件并击杀 BOSS，日志中没有任何 `element lock applied`，
也没有 `元素锁不可用` 的回退告警。说明元素锁**从未被创建**，
而不是创建后被服务器覆盖。

## 2. 排查过程

### 2.1 确认探针本身能跑

早期 `LockHpDiag` 探针没有任何输出。逐步加日志后确认：

| 阶段 | 日志 | 结论 |
| --- | --- | --- |
| 插件加载 | `ABI v1 plugin started: yandifei.lockhp-diag` | 已加载 |
| 首帧 | `[LOCKHP-DIAG] first update tick` | `Update` 被调用 |
| Game 域 | `[LOCKHP-DIAG] diagnose pass entered` | `with_runtime_v2` 正常 |
| 枚举 | `boss enum=2 alive enum=0` | `KiBoBoss=2`，`Alive=0` |
| 列表 | `GetAllMonsters returned` | 调用成功 |

### 2.2 发现类型不匹配

`GetAllMonsters` 返回 8 只怪，`entityType` 全部是 **14**：

```
monster kind=14 id=91027
monster kind=14 id=91025
...
scan finished scanned=8 reportLen=0
```

按 `EEntityType` 声明顺序数：

| 序号 | 名称 | 值 |
| --- | --- | --- |
| 0 | None | 0 |
| 1 | Hero | 1 |
| 2 | KiBoBoss | 2 |
| … | … | … |
| 12 | Monster | 12 |
| 14 | BigWorldPet | 14 |

`kind=14` 是 `BigWorldPet`，不是 BOSS。

### 2.3 尝试 BOSS 专用入口

| API | 结果 |
| --- | --- |
| `EntityManager.GetKiBoBoss()` | 返回 `null` |
| `EntityManager.GetKiBoList(EEntityType.KiBoBoss)` | 返回 0 个 |

说明当前场景里**不存在 `KiBoBoss` 类型实体**。

### 2.4 找到真正的 BOSS 标记

`MonsterData` 有独立字段：

```csharp
private EMonsterType <monsterType>k__BackingField;  // 0x4B8
private TDEnemy <config>k__BackingField;            // 0x4BC
private MultipleHpInfoHandler <MultipleHpInfoHandler>k__BackingField;  // 0x558
```

`EMonsterType` 定义：

| 名称 | 含义 |
| --- | --- |
| NONE | 无 |
| BOSS | BOSS |
| Elite | 精英 |
| Normal | 普通 |

扫描结果：

```
monsterType scan: BOSS(id=91032)
```

「铁鬃霸主」是 `EEntityType.Monster` + `EMonsterType.BOSS`。

## 3. 修复

`CategoryOf` 改为同时接受两种 BOSS 标记：

```cpp
Category CategoryOf(const State& state, std::int32_t kind, std::int32_t special,
    std::int32_t monster_type) {
    if (kind == state.boss || monster_type == state.monster_boss) return Category::Boss;
    return special == state.rarity.normal ? Category::Normal : Category::Special;
}
```

`ResolveEnums` 增加：

```cpp
state.monster_boss = r.Enum(kMonsterType, "BOSS");
```

扫描循环在 `entityType` 过滤前先放行 `EMonsterType.BOSS`，
否则野怪 BOSS 会被 `state.kinds` 提前过滤掉。

## 4. 三条链的最终判定

| 类别 | 判定条件 | 下限 | 主通道 |
| --- | --- | --- | --- |
| BOSS | `EEntityType.KiBoBoss` **或** `EMonsterType.BOSS` | 5% | `LockHpElement`（per-bar） |
| 特殊奇波 | `SpecialTypeParam != Normal` | 1 | `LockHpElement` + 原生兜底 |
| 普通奇波 | 其余敌对奇波 | 1 | 原生 `AddLockHpData` |

## 5. 经验

1. **实体类型字段不等于玩法分类**。`EEntityType` 描述实体种类，
   `EMonsterType` 描述怪物玩法定位，BOSS 属于后者。
2. **"没有日志"也是证据**。既没有成功日志也没有回退日志，
   说明代码路径根本没走到，应优先怀疑"目标没被识别"。
3. **探针要有分级日志**。加载 → 首帧 → Game 域 → 枚举 → 列表 → 条目，
   每一级都打一行，才能定位断点。
4. **`defaultEnabled: false`**。宿主默认关闭新插件，
   调试探针必须在 `config/plugin-enablement.json` 里显式启用。

## 6. 待验证

- 元素锁在 BOSS 阶段切换（`hpIndex` 变化）后是否仍然保持；
- 关闭插件后元素锁是否被正确释放（`OnReset_Internal`）。
