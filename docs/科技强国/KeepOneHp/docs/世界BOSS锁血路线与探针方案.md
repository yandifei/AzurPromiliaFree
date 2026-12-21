# 世界 BOSS 锁血：路线、实施与探针方案

> 版本 0.0.1 · 2026-12-31 · 本文件只写有实测/反汇编证据的结论，未验证的一律标注为「待验证」。

## 1. 先看 04:06 那轮的真实数据

用户击杀 BOSS（entity=90833）时的日志：

```text
04:06:33 damage diag: records=10 guardedHits=10 flagged=4 lastLockBlood=1 lastExpectedHpChange=0 lastRealDamage=0
04:06:33 dead diag: calls=1 guards=15 hit=1 mainCalls=0 mainHit=-1 remote=0 check=4 status=4 statusHit=1 emDead=0 emDeadLast=-1
04:06:33 A2: wrote hp back to floor for entity 90833
04:06:34 boss lost: entity=90833 (data gone)
```

逐条读：

| 观测 | 含义 | 排除掉的假设 |
| --- | --- | --- |
| `guardedHits=10` | 伤害钩子确实命中打在锁血 BOSS 上的记录 | 「钩子没命中」 |
| `lastExpectedHpChange=0` | 客户端上报给服务器的血量变化是 **0** | 「服务器按我们上报的伤害结算致死」 |
| `lastLockBlood=1` | 发给服务器的 `HurtInfo.hpLocked` 是 true | 「锁血标志没发出去」 |
| `flagged=4` | 有 4 条记录原本 `IsLockBlood=0`，被我们置 1 | 之前确实漏发过标志 |
| `hit=1` | `AliveStateNetwork.Dead` 被拦截 | 「本地死亡入口没拦住」 |
| `emDead=0` | `EntityManager.OnEntityDead` **一次都没调用** | 「游戏把它当死亡处理」 |
| `boss lost` 在 A2 写回后 1 秒 | HP 曾被写到 0，移除流程已经提交，事后写回无效 | 「A2 写回能救回来」 |

**核心结论：这不是「服务器不认锁血」那么简单。客户端血量曾经真的掉到 0，一旦掉到 0，实体移除就不可逆；我们事后的写回只是改了个数字。**

## 2. 根因（按可能性排序）

### 根因 A（最可能）：每次 pass 先删锁再加锁，制造了每秒 20 次的「裸窗」

旧代码（`plugin.cpp` 的 raw 兜底分支）：

```cpp
if (held.lock > 0) { RemoveLock(r, property, held.lock); held.lock = 0; }
// …紧接着…
AddLockHpData(lower, kCeiling, true);
```

而锁 pass 的间隔被 A2 压到了 **≤50 ms**（`plugin.cpp` 里 `std::min(ClampInterval(...), 50u)`）。

`AliveProperty.ChangeHP` 只有在 `m_lockHpDataDic`（偏移 0xC0）里查得到行时才会 clamp。
行被删掉的那一瞬间，伤害原样结算 —— 每秒 20 次机会。

时间线完全吻合：

```text
03:55:07  hp=1339/14876  tot=1339  lock=0/10000/100  dead=0     ← 锁在，压到了 1%
03:55:09  tot=0                                                 ← 某一击穿过去了
03:55:10  hp=149/14876   tot=149                                ← A2 写回
03:55:11  boss lost: entity=90620 (data gone)                   ← 移除已提交
```

旁证：

- 代码注释里早就写过这条教训：「remove+add 会开窗，团子从不 remove」——后来为了修 `rows` 增长又把它加回来了。
- DumplingChain 记录 `rows` 从 578 涨到 734（约 +14/秒），与 50 ms pass 同频。
- 团子的 `LockHpElement` 只在 `OnReset_Internal` 时才移除锁，运行期间从不删。

### 根因 B（待验证）：多血条 BOSS 换条时锁不继承

BOSS 是 2 条血（`idx=0/2 → 1/2`，`tot` 从 29752 掉到 0）。
`AliveProperty` 的锁字段是 `lockHpPercent(0xCC)`、`lockHpFullPercent(0xD0)`、`lockTotalHpPercent(0xD4)`；
DumplingChain 实测我们加的是 **total 锁**（`lockTotalHpPercent=100` = 1%），而 `lockHpPercent=0`（没有 per-bar 锁）。

换条时如果按 per-bar 百分比算，total 锁可能不覆盖当前条 —— 这一条**没有直接证据**，需要探针确认。

### 已明确排除

| 假设 | 否证 |
| --- | --- |
| 服务器无视客户端血量、按自己模型结算 | 客户端上报的 hpChange 已经是 0 |
| `Dead` 没拦住 | `hit=1` |
| 走 `OnEntityDead` 移除 | `emDead=0`，从未调用 |
| 走 `RemoteEntityDead` | `remote=0` |

## 3. 本轮已实施的两道防线

### 3.1 不再删锁（根因 A 的直接修复）

`EnsureLock` 的 raw 分支改成：

```cpp
std::int32_t current = Get<std::int32_t>(r, property, "lockTotalHpPercent", kInt);
if (!(current > 0 && current <= lower)) {        // 已锁且不比我们宽松 → 跳过
    AddLockHpData(lower, kCeiling, true);        // 否则只加一次
}
```

- 不删 → 没有裸窗
- 用 `lockTotalHpPercent` 判断是否已锁 → 不会无限堆行（旧 `rows` 增长的根因也一起解决）
- 换条/属性重建导致锁丢失时，下一次 pass（≤50 ms）会补上

### 3.2 包级兜底（`DamageService.AddDamageData` detour）

在伤害记录被序列化成 `HurtInfo` **之前**做最后一道闸。

为什么这一层必须有：04:15 的日志里，打在锁血目标上的记录是
`nonzero=5 lastExpectedHpChange=-27 lastLockBlood=0` —— **非 0 伤害、且 `IsLockBlood` 为 0
时就已经在往外发了**。只靠客户端 clamp 不够。

判定用两路独立信号，任一命中就钳制：

```cpp
// 信号一：记录自带的 hpBefore/hpAfter（可能还没填）
if (hpBefore > 0 && hpAfter <= 0) { hpAfter = hpBefore; allowed = 0; lethal = true; }
// 信号二：插件上一轮 pass 缓存的当前血量与地板（1% × maxHp）
else if (expect < 0 && hp + expect < floor) {
    allowed = max(0, floor - hp);   // 只允许掉到地板
    hpAfter = hp + allowed;
    lethal  = true;
}
if (lethal) { expect = allowed; real = 0; }   // 写进 HurtInfo.hpChange / realDamage
```

缓存（`hp`、`floor`）每轮 pass 刷新，并带 `tick`；超过 40 轮未刷新视为过期、不再参与钳制——
避免实体地址被复用后误锁到别的怪。

只对**本插件正在锁血的目标**生效；普通怪、队友、场景物一个字节都不动。

`DamageRecord` 布局（dump 确认，均为引用类型 / 标量）：

| 偏移 | 字段 |
| --- | --- |
| 0x60 | `TargetEntity`（EntityHandle） |
| 0x68 | `IsLockBlood` |
| 0x6C | `RealDamage` |
| 0x70 | `ExpectedHpChange` |
| 0xB8 / 0xBC | `hpBefore` / `hpAfter` |

## 4. 探针设计（一次测试即可判定）

KeepOneHp 已内置，日志：

```text
damage diag: records=R guardedHits=G flagged=F nonzero=N cancelled=C
             lastLockBlood=.. lastExpectedHpChange=.. lastRealDamage=..
             expectedMin=.. expectedMax=..
```

| 字段 | 读法 |
| --- | --- |
| `guardedHits` | 命中锁血目标的伤害记录数；不涨 = 匹配失败（`EntityHandle.entity` 映射错） |
| `nonzero` | 上报血量变化 ≠ 0 的记录数；一直涨说明锁没 clamp 住 |
| `cancelled` | 被包级兜底拦下的致死记录数 |
| `expectedMin/Max` | 上报伤害的区间；`Max` 若是很大的正数 = 在给 BOSS 回血，负数才是伤害 |

注意：`nonzero` **正常就应该涨**（说明伤害确实在往外发），关键看 `cancelled` 有没有在血量接近地板时增长，
以及 BOSS 有没有活下来。

配合 DumplingChain 的实体时间线（保持开启）：

```text
id=.. hp=../.. tot=../.. idx=../.. lock=<hp%>/<full%>/<total%> rows=.. dead=..
```

**判定表**

| 测试后看到 | 结论 | 下一步 |
| --- | --- | --- |
| BOSS 存活，`cancelled>0` | 裸窗确实是死因，包级兜底生效 | 收尾：更新 UI 文案、降日志噪音 |
| BOSS 存活，`cancelled=0` | 只靠「不删锁」就够了 | 同上 |
| BOSS 仍死，`cancelled>0` | 服务器不看客户端 HP，按自己的模型结算 | 转路线 C/D/E（见下） |
| BOSS 仍死，`guardedHits` 不涨 | 伤害记录没命中我们的目标 | 改用 `handle` 指针直接匹配，不绕 `entity` |
| BOSS 仍死，`guardedHits>0, cancelled=0` | 致死伤害不是从 `AddDamageData` 走的 | 查 `SyncHurt` / `HurtInfoNtf` 另一条同步路径 |

## 5. 若本轮仍失败的后续路线（已排好，不需要再猜）

### C. 换条（phase）路线 —— 针对根因 B

- 钩 `AliveProperty.SetHpIndex/SetHpCount`（标量参数，安全），换条瞬间立刻补锁
- 或钩 `AliveEntity.OnDying()`（无参），在掉血到 0 之前抢先写回

### D. 移除路线 —— 定位「谁把实体删了」

已验证存在的入口（dump RVA）：

| 方法 | RVA | 参数 |
| --- | --- | --- |
| `AliveEntity.WaitDelete()` | 0x17E3D80 | 无参 |
| `EntityManager.RemoveBattleField(Int32)` | 0x1CECF40 | 标量 |
| `EntityManager.TriggerDead(Int32)` | 0x1CF36F0 | 标量 |
| `EntityManager.OnEntityDead(Int32,Boolean)` | 0x1CE52D0 | 已挂，实测 0 次 |

全部是标量/无参，可以安全 hook，用来确认移除的真正调用者。

### E. 入站包路线 —— 服务器下发移除时直接丢弃

`MainChannel.OnReceiveMsg` 已挂（SendProbe）。缺的是 **msgId 语义**：

- 用 IL2CPP 反射 `Protocal.ProtoID.CSProtoIDType` 枚举，把 `18216 / 17653 / 18215` 翻译成名字
  （`System.Enum.GetName(Type, object)`，参数是 `Type` + 装箱 `Int32`，安全）
- 确认哪个是「实体移除 / 战斗结束」后，对 BOSS id 直接吞掉该包

## 6. 工具现状

| 工具 | 状态 | 用途 |
| --- | --- | --- |
| KeepOneHp | 开启 | 锁血 + `damage diag` / `dead diag` |
| DumplingChain | 建议开启 | 实体时间线（hp/tot/idx/lock/rows） |
| SendProbe | 关闭 | Send/OnReceiveMsg、元素链、死亡钩子 |

## 7. 下一步（按顺序）

1. 开 KeepOneHp + DumplingChain，打一次 BOSS（20–30 秒）
2. 按第 4 节判定表读 `damage diag` + DumplingChain 时间线
3. 命中「存活」→ 收尾；命中「仍死」→ 直接进路线 C/D/E，不再新增诊断字段
