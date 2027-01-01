# 保留一滴血 · 文档

插件 id `laoyb114514.keep-one-hp`，当前版本 `1.0.0`，作者 `laoyb114514 / yandifei`。

---

## 文档索引

| 文档 | 内容 |
| --- | --- |
| [友爱团子锁血链路实现与锁血机制解析](友爱团子锁血链路实现与锁血机制解析.md) | **唯一权威实现说明**：锁血机制、锁/unlock 实现、分类、被推翻的旧结论 |
| [探针与验证](探针与验证.md) | 锁血/解锁的反汇编代码、字段偏移、函数方法、探针工具与验证清单 |
| [实体扫描与定位方法](实体扫描与定位方法.md) | 扫描/定位/BOSS 判定/稀有物种识别/注入入口的可靠方法清单 |
| [tools](tools/) | `rva_disasm.py`、`find_callers.py`，均以本机 dump 为输入 |

---

## 结论速记（以 `plugin.cpp` 为准）

- **锁血已完成（BOSS / 普通奇波 / 特殊奇波 / 稀有物种均可按开关锁血与解锁）**。
- 锁元素 configId = **`601500101`**（`LockHpElement`），**直接注入到目标实体**，
  不再给自己/玩家上 buff，不再依赖 `300000/601500100/601500103/600087/705283762`。
- 地板：BOSS = `100`（1%）、普通/特殊奇波 = `1`（万分之一）。
- 上锁：`InjectElement(601500101, 0, entity, entity, …)` + `SetLockPercent(floor, 10000, true)` + `Execute()`。
- 解锁：读 `LockHpElement.m_lockHpId`(偏移 `0x240`) → `AliveProperty.RemoveLockHpData(lockId)`；
  `FreeElementByConfigID` 只对玩家有效，对怪物目标无效。
- 死亡/移除拦截、血量写回补丁全部关闭（它们只会造成幽灵/双 Boss/血条蹦迪/一击必杀）。

详见 [友爱团子锁血链路实现与锁血机制解析](友爱团子锁血链路实现与锁血机制解析.md)。

---

## 构建与部署

本机没有安装 CabbirdSDK 的 CMake 包，开发期直接用 MSVC 编译单文件插件：

```powershell
call "A:\Microsoft Visual Studio\Microsoft Visual Studio\VC\Auxiliary\Build\vcvars64.bat"
cl /nologo /std:c++20 /utf-8 /EHsc /O2 /LD `
   /I "B:\Cabbird\include" `
   /I "B:\AzurPromiliaFree\docs\科技强国\.temp\deps" `
   "B:\AzurPromiliaFree\docs\科技强国\KeepOneHp\plugin.cpp" `
   /Fe:plugin.dll
```

> **必须加 `/utf-8`**：源码含中文注释，GBK 编码下 MSVC 会把部分中文尾字节当反斜杠，
> 吞掉后续代码导致常量未定义。

产物与 `manifest.json`、`locales/` 一起放到
`A:\AzurPromilia\Cabbird-runtime\Cabbird\plugins\KeepOneHp\`，宿主会按文件监听热重载。
