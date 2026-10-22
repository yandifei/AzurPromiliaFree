> **⚠ 本文结论已被后续实证推翻，仅作历史记录。**
> 2026-12-31 用 method hook + self→entityId 反查确认：团子走的是
> `AddLockHpData(lower=100, upper=0→10000, total=true)`，且实测把目标压在
> `664/66302 = 1.0015%`；按同参数"只补不删"实现在普通奇波上 5/5 成功。
> 当时"total 锁不住、必须 per-bar"的判断，真正原因是**锁被 Remove 后重建的空档**
> 和**探针跟错目标**，不是 total 通道的问题。
> 现行实现见 [友爱团子锁血链路实现](友爱团子锁血链路实现.md) 第 5 节。
# 模块一实测结论与锁血模式修正（per-bar）

版本：0.0.1（作者 laoyb114514 / yandifei）
日期：2026-12-30
实测日志：`[DUMPLING]`（DumplingChain 探针）+ `element lock applied`（KeepOneHp）。

## 1. 实测时间线（铁鬃霸主 id=227374，hpCount=2）

```text
lock=0/10000/0   rows=0 elem=0 alive=0 dead=0   ← 未加锁
lock=0/10000/500 rows=1 elem=0 alive=0 dead=0   ← KeepOneHp 加锁（total 模式）
hp=7043/7043  tot=19368/19368 idx=0/2 lockTotal=500   ← 血被压到约 5%
hp=155/12325  tot=155/19368  idx=1/2 lockTotal=500   ← 换阶段后当前条低于下限，未被 clamp
hp=0/12325    tot=0        idx=1/2 lock=0/10000/0 rows=0 alive=2 dead=1  ← 死亡，锁被清空
```

## 2. 两个事实

1. **本轮没有走到 Inject 按钮**：日志只有 `act=2`(LockHp 对照，实体已消失返回 0)
   与 `act=3`(释放)，`act=1` 计数为 0。开局的锁来自 KeepOneHp（它被重新启用）。
   所以"InjectElement 注入链路"本轮**未被真正测试**，不能据此否定它。
2. **total 模式锁不住 BOSS**：锁在（`rows=1 lockTotal=500`）但 BOSS 仍死。
   原因：`total=true` 只写 `lockTotalHpPercent`，`lockHpPercent=0`；
   而 `ChangeHP` 逐条扣血读的是 `lockHpPercent`（当前血条），当前条不被 clamp，
   换阶段后 `hp=155` 直接穿底、最终 `hp=0` 死亡。

## 3. 修正（模块二）

友爱团子锁的是**当前血条（per-bar）**。BOSS 保持存活必须让 `lockHpPercent>0`。

- KeepOneHp：`const bool total = false;`（所有目标统一 per-bar）。
  per-bar 锁使当前条停在 5%，条不空、阶段不推进、不会死亡。
- DumplingChain：`SetLockPercent(500,10000,false)`、`LockHp(...,false)` 同步改 per-bar。

> 旧注释"多段血必须锁 total"对**保持存活**是错的：total 锁只影响总量显示/结算，
> 不 clamp 当前条。该结论已被本轮时间线证伪。

## 4. 仍待验证

- per-bar 后 BOSS 是否稳定停 5% 不死（KeepOneHp 直接测）。
- 若仍死：说明服务器侧不认客户端锁，需测 **Inject 按钮**（AliveElementSystem.InjectElement，
  可能带服务器同步）是否 `elem=1` 且存活；那是模块一未完成的对照。
- 关闭插件后 per-bar 锁是否被正确释放。

## 5. 判读

| 观察 | 含义 |
| --- | --- |
| `lock` 第一个数=500 且 hp 停 5%、dead=0 | per-bar 生效 |
| `lock` 第一个数=0 | 仍走 total，修正未生效 |
| lock 在但 dead=1 | 服务器不认客户端锁，转 Inject 对照 |
