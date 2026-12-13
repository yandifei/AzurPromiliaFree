# 网络移动包、presence 与 hook 记录

> 作者：yandifei
> 日期：2026-12-14
> 适用插件：Global Extermination
> 目的：记录移动包结构、发包入口、presence 接管代码、hook 细节、频率统计方法与已知结论。

---

## 1. 发包入口

### 1.1 已确认签名

```text
Azur.Gameplay.Core.Net.NetManager.SendMsg(
    NetMsgData message,
    Lens.Framework.Managers.NetChannel channel
) -> System.Void   // static
```

```text
Azur.Gameplay.Core.Net.NetManager.SendMessage(
    Protocal.ProtoID.CSProtoIDType id,
    ProtoBuf.IExtensible data,
    Azur.Gameplay.Core.Net.OnNetMsgCallback callback,
    System.Boolean mask,
    Lens.Framework.Managers.NetChannel channel
) -> System.Void   // static
```

`NetChannel.Main` 用于普通游戏消息。

### 1.2 移动包构造链

```text
NetMsgData
  <msgId>        UInt16
  protoData      IExtensible

StateUpdate
  <moveMsg>      MoveMsg

MoveMsg
  <moves>        List<MoveItem>
  <mapId>        Nullable<UInt32>

MoveItem
  <info>         MoveInfo
  __pbn__uuid    Nullable<UInt64>

MoveInfo
  <pos>          Position
  moveStatus     Nullable<UInt32>
  angle          Nullable<UInt32>
  areaId         Nullable<UInt32>
  dirX/Y/Z       Nullable<Int32>
  isGround       Nullable<UInt32>
  <velocity>     Position
  timestamp      Nullable<UInt64>
  pitch          Nullable<UInt32>
  axisX/Y        Nullable<Int32>

Position
  __pbn__x       Nullable<Int32>
  __pbn__y       Nullable<Int32>
  __pbn__z       Nullable<Int32>
```

`Nullable<T>` 的内存布局：

```text
+0   hasValue (1 byte)
+4   value    (T，按对齐)
```

`Position` 的 x/y/z 三个 Nullable 在对象内连续，偏移约：

```text
x: 0
y: 8
z: 16
```

实际偏移由 IL2CPP 字段动态读取，不硬编码。

---

## 2. 已确认的 IL2CPP 字段偏移来源

安装 hook 时使用：

```text
il2cpp_class_get_field_from_name
il2cpp_field_get_type
il2cpp_field_get_offset
```

解析字段：

```text
NetMsgData.<msgId>k__BackingField
NetMsgData.protoData
StateUpdate.<moveMsg>k__BackingField
MoveMsg.<moves>k__BackingField
MoveItem.<info>k__BackingField
MoveItem.__pbn__uuid
MoveInfo.<pos>k__BackingField
Position.__pbn__x/y/z
```

如果动态解析失败，回退到 SpecialKiboMarkers 已验证的 profile：

```text
msgId=2
protoData=8
stateMove=8
moves=8
itemUuid=16
itemInfo=8
pos=8
axes=0/8/16
```

---

## 3. Hook 代码结构

### 3.1 注册

```cpp
CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
request.method = {
    sizeof(request.method),
    CABBIRD_UNITY_METHOD_V1_STATIC,
    StringView("GameAssembly.dll"),
    StringView("Azur.Gameplay.Core.Net.NetManager"),
    StringView("SendMsg"),
    StringView("System.Void"),
    args, 2
};
request.detour = &PresenceDetour;
request.passthrough = &presenceHook.original;
request.label = "global-extermination-presence";
hooks->create(hooks->user, &request, &presenceHook);
```

参数：

```text
NetMsgData
Lens.Framework.Managers.NetChannel
```

### 3.2 Detour

```cpp
void __fastcall PresenceDetour(void* message, int channel, const Method* method) {
    auto* c = g_context.load();
    if (!c) return;

    // 所有 SendMsg 调用
    c->netSendCalls++;

    // 每个 callback 必须取 lease
    CabbirdGenerationHandleV1 lease{};
    bool leased = hooks->begin_callback(hooks->user, presenceHook.handle, &lease);

    if (leased && presenceTargetValid && message) {
        // 只处理 StateUpdate
        // 读 NetMsgData.msgId / protoData
        // 校验 protoData 的 class == StateUpdate
        // 读 StateUpdate.moveMsg
        // 读 MoveMsg.moves
        // 遍历 MoveItem
        // 找 uuid == 自己
        // 读 MoveItem.info.pos
        // 写 Position.__pbn__x/y/z 的 value
    }

    original(message, channel, method);

    if (leased) hooks->end_callback(lease);
}
```

### 3.3 发包计数

```text
netSendCalls       每次 SendMsg
stateUpdatePackets 其中 class == StateUpdate
presencePackets    其中 presenceTargetValid 为真
presenceRewrites   实际写入坐标的次数
```

每秒日志：

```text
net send calls=N stateUpdates=M rewrites=R
```

### 3.4 为什么不会发两份包

hook 只修改游戏已经构造好的 `MoveInfo.pos`，然后调用 `original` 放行同一个对象：

```text
游戏构造一个 StateUpdate
  -> hook 改 pos
  -> original 发送这个对象
```

没有额外 `SendMessage`，所以服务器只会收到一份被修改的包。

---

## 4. 触发游戏发包

### 4.1 已验证可用的方式（SpecialKiboMarkers）

```text
MoveNetwork.MarkDirty()
ServiceProxy.get_Instance()
ServiceProxy.m_ServiceData[StateUpdateService]
ServiceProxy.RequestUpdate(service)
```

### 4.2 不可用的方式

```text
MoveNetwork.ForceSyncMove()
```

实测 0.15.7：

```text
presence done packets=0 rewrites=0
```

说明 `ForceSyncMove` 没有触发 `SendMsg`。

### 4.3 当前实现

```text
StartPresence
  -> SetPresenceTarget
  -> PulsePresence:
       MarkDirty
       RequestUpdate(StateUpdateService)
```

`TickSettle` / `TickKill` 每 100ms `HoldPresence`，保持改写直到 `NextVisit`。

---

## 5. 发包频率

### 5.1 当前状态

0.16.1 只加入了计数，还没有实际频率日志。

需要观察：

```text
net send calls=N stateUpdates=M rewrites=R
```

### 5.2 判断方法

- `calls` 每秒增长：游戏持续发包；
- `stateUpdates` 每秒增长：位置包周期性发送；
- `rewrites` 与 `stateUpdates` 同步：hook 接管每个位置包；
- `stateUpdates=0`：idle 不发位置包，单次改包必然被下一次真实包覆盖。

### 5.3 待补充

测试后把以下数据写入本文件：

```text
空闲时 stateUpdates / 秒
移动时 stateUpdates / 秒
战斗时 stateUpdates / 秒
timestamp 间隔
MoveInfo 是否每包都有 pos/velocity
```

---

## 6. 已知结论

1. 服务器只按最新移动包位置判断 presence；
2. 单次改包会被下一次真实位置包覆盖；
3. 要维持 presence，必须在整个挑战期间改写每一个位置包；
4. 当前 hook 是“同一个包改 pos 后放行”，不会双包；
5. `ForceSyncMove` 不触发 SendMsg；
6. `MarkDirty + RequestUpdate` 是下一个验证点；
7. 传送玩家仍是目前唯一已验证能稳定触发挑战并扣次数的方式。

---

## 7. 风险

- 持续改写位置可能导致服务器速度/位移校验异常；
- 客户端输入与服务端位置长期不一致；
- 战斗中的技能/脱战判定可能异常；
- 服务器可能判定异常移动并踢线；
- 只应在单人/私服环境测试。

---

## 8. 自动网络探针（0.16.2）

插件加载后 120 秒内，不需要开始循环也会每秒打印：

```text
net probe calls=N stateUpdates=M rewrites=R
```

用途：

- 判断空闲时游戏是否持续发送 StateUpdate；
- 判断 hook 是否真正看到包；
- 不依赖开始循环，避免路线干扰。

判断：

```text
calls 每秒 +N
stateUpdates 每秒 +M
```

如果 `stateUpdates` 每秒稳定增长，说明：

- 游戏确实有线程持续上报位置；
- 单次改包会被下一包覆盖；
- 必须持续改写每一个包。

如果 `stateUpdates` 长时间为 0：

- idle 时没有位置包；
- 单次 presence 无法维持；
- 无传送方案在 idle 状态下不可行。

### 待补充真实数据

测试后把以下值填入本节：

```text
空闲：stateUpdates/秒 = ?
移动：stateUpdates/秒 = ?
战斗：stateUpdates/秒 = ?
timestamp 间隔 = ?
```

---

## 9. 2026-12-14 30 秒空闲实测

日志：

```text
20:31:33 death event hook unavailable, using aliveState fallback
20:31:33 presence hook unavailable
20:32:30 net probe calls=0 stateUpdates=0 rewrites=0
...
20:33:30 net probe calls=0 stateUpdates=0 rewrites=0
```

关键：**hook 根本没装上**。

```text
calls=0 表示 detour 一次都没进入
不是“游戏没发包”
```

所以这次数据不能用来判断发包频率。

### 0.16.3 修复

- 启动时安装失败后，每 5 秒重试 death hook 和 presence hook；
- 日志：
  ```text
  death event hook active (retry)
  presence hook active (retry)
  ```
- 只有看到 `presence hook active`，`net probe calls` 才有意义。

### 结论

- 目前仍没有真实发包频率数据；
- 必须先确认 hook 装上，再测 30 秒空闲；
- 没有 hook 时 `calls=0` 是假阴性。

---

## 10. 运行时网络探针按钮（0.16.4）

不要求重启游戏（前提是插件被宿主热重载）：

```text
设置页底部「Network probe (120s)」
```

点击后：

```text
probeRequested = true
Tick:
  netProbeUntil = now + 120s
  InstallDeathHook
  InstallPresenceHook
  Log "network probe requested: death=1 presence=1"
```

然后每秒：

```text
net probe calls=... stateUpdates=... rewrites=...
```

用途：

- 不需要点开始循环；
- 可以在当前游戏进程里重新装 hook；
- 如果 hook 之前 unavailable，点一次会重新尝试；
- 如果 `death=0 presence=0`，hook 仍然装不上，抓包无效。

---

## 11. 20:40 实测：hook 装上但 detour 从未进入

日志：

```text
network probe requested: death=1 presence=1
net probe calls=0 stateUpdates=0 rewrites=0
（持续 1 分钟）
```

说明：

- hook 安装成功；
- 但 `NetManager.SendMsg(NetMsgData, NetChannel)` 这个函数**没有被调用**；
- `calls=0` 不是游戏没发包，而是 hook 挂在了错误的发送路径上。

可能原因：

1. 当前游戏版本实际使用 `NetManager.Send` / `SendMessage` / 实例方法；
2. `SendMsg` 是旧入口，已被绕过；
3. hook 的签名匹配到了另一个重载。

### 下一步

dump `Azur.Gameplay.Core.Net.NetManager` 的全部方法，确认真正被调用的发送函数，再改 hook 目标。

`cabbird.unity.dump` 只能导类型/方法/字段，不能抓包；必须选对方法后 hook 才能计数。

---

## 12. 0.16.5 为什么没有 probe_NetManager.txt

0.16.5 加载后日志仍是：

```text
dump EnemyUnit start
dump WorldAOIMgr start
```

说明 dump 过滤器没有被替换成功，仍然导出了旧的 presence 类，没有导出 NetManager。

0.16.6 已修正：

```cpp
kDumpFilters = {"NetManager"}
```

重启后应生成：

```text
C:\probe_NetManager.txt
```

### 当前确定事实

- `network probe requested: death=1 presence=1`：hook 安装函数返回成功；
- `net probe calls=0`：detour 一次都没执行；
- 只能说明 `SendMsg` 不是实际发送路径，不能说明游戏不发包；
- 需要 NetManager 方法列表来选正确 hook 目标。

---

## 13. NetManager dump 结论与 SendMessage hook

`probe_NetManager.txt` 确认：

```text
private static void SendMsg(NetMsgData, NetChannel)
public  static void SendMessage(CSProtoIDType, IExtensible, OnNetMsgCallback, Boolean, NetChannel)
```

`SendMsg` 是 private，当前版本游戏没有调用它，所以 hook 后 `calls=0`。

0.16.7 改 hook：

```text
Azur.Gameplay.Core.Net.NetManager.SendMessage(
  Protocal.ProtoID.CSProtoIDType,
  ProtoBuf.IExtensible,
  Azur.Gameplay.Core.Net.OnNetMsgCallback,
  System.Boolean,
  Lens.Framework.Managers.NetChannel
)
```

detour 直接从 `IExtensible data` 判断是否为 `StateUpdate`，再改 `MoveInfo.pos`。

日志：

```text
net probe calls=... stateUpdates=... rewrites=...
```

如果 `calls` 增长，说明抓到真实发送路径。

---

## 14. 0.16.8：修正计数器归属 + 30 秒移动探针

### 0.16.7 的 calls 是假数据

`netSendCalls++` 被错误地插到了 `DeathDetour`，所以：

```text
net probe calls=84...
```

统计的是死亡事件，不是发送包。已删除。

现在 `netSendCalls` 只在真正的 `NetManager.SendMessage` detour 中增加：

```text
calls        SendMessage 调用次数
protocol     最后一次协议的 CSProtoIDType
stateUpdates 其中 data 类是 StateUpdate 的数量
rewrites     实际改写 pos 的次数
```

### 30 秒移动探针

按钮改为：

```text
Network probe (30s)
```

点击后 30 秒窗口，期间移动角色，日志每秒：

```text
net probe calls=N stateUpdates=M rewrites=R protocol=P
```

用途：

- `calls` 增长：SendMessage 路径正确；
- `protocol` 变化：看到移动包真实协议 ID；
- `stateUpdates` 仍为 0：说明 StateUpdate 类判断/偏移不对，需要按 protocol 再查。

### 热重载

已确认 Cabbird 能在游戏运行中重新加载插件 DLL，不需要重启游戏；之前要求重启两次是错误流程，后续优先热重载。

---

## 15. 2026-12-14 20:55 真实抓包数据

0.16.8 运行中热重载成功，点击 30 秒探针后：

```text
20:55:18 network probe requested: death=1 presence=1
20:55:18 net probe calls=105 stateUpdates=1 rewrites=0 protocol=504
20:55:20 calls=111 stateUpdates=3 protocol=11102
20:55:30 calls=163 stateUpdates=13 protocol=9120
20:55:47 calls=257 stateUpdates=30 protocol=504
```

### 频率

- 30 秒内 `calls` 约 +150，平均约 **5 包/秒**（包含所有协议）；
- `stateUpdates` 30 秒 +30，平均约 **1 次/秒**；
- 说明游戏确实周期性上报 `StateUpdate`，约 1Hz。

### 协议 ID 观察

探针里出现多个协议：

```text
504
9120
9193
10705
10785
10900
11102
11234
11237
```

`stateUpdates` 只在 `data` 类是 `StateUpdate` 时增加，所以这 1Hz 的包是位置包。

### 关键结论

```text
单人空闲/移动时，StateUpdate 约 1 秒 1 次
```

所以：

- 单次改包只能维持约 1 秒；
- 下一次 StateUpdate 会把服务器位置拉回真实位置；
- 要维持 presence，必须在每 1 秒的位置包上持续改写；
- 当前 `HoldPresence` 每 100ms 尝试一次，实际只有游戏发包时才会 rewrite，预计约 1 次/秒。

### 为什么 rewrites=0

这次探针没有开始首领路线，`presenceTargetValid=false`，所以 hook 只计数不写坐标。

开始首领路线后应看到：

```text
stateUpdates 增长
rewrites 同步增长
```

如果 `stateUpdates` 增长但 `rewrites=0`，说明存在 UUID/字段偏移问题，而不是没有发包。
