# 《蓝色星原：旅谣》Windows 注册表与反作弊调查

**注册表、签名及服务状态的采样日期为 2026 年 11 月 27 日（UTC+8）。** 样本来自一台 Windows 11 专业版 25H2 x64 电脑上当时安装的 PC 客户端。安装位置为 `A:\AzurPromilia`，启动器版本为 `1.0.1.1`，游戏包内部版本为 `1.0.0.30`，显示版本为 `1.0.0`。账号、机器及安装标识已脱敏。

## 结论

**本机现装 PC 客户端集成的是腾讯游戏安全 ACE（Anti-Cheat Expert）。本机存在 ACE 内核驱动，采样时有三个处于运行状态。** 现装游戏目录内的 ACE 文件有有效数字签名，其中两个核心驱动及服务程序的 SHA-256 与系统中的对应文件一致。ACE 卸载条目还保留了一条已失效的 B 站渠道路径。现装组件的归属可通过下文的签名和文件哈希单独复核。 [腾讯游戏安全 ACE 官方说明](https://anticheatexpert.com/resource-center/content-90.html)

11 月 28 日直接观察到游戏主进程启动及 SDK 选择 C000 缓存根。该次复核关注启动链和目录访问，没有对 ACE 驱动从加载到退出的过程取样。7 时启动器跟踪和 12 时游戏冷启动的时段与覆盖范围见文件分布调查。 [Windows 游戏文件分布与用户数据](Windows%20游戏文件分布与用户数据.md)

## 游戏与启动器注册表

`HKLM` 指计算机级注册表 `HKEY_LOCAL_MACHINE`，`HKCU` 指当前 Windows 用户的 `HKEY_CURRENT_USER`。括号中的 `REG_*` 表示注册表值类型。

### 安装、卸载和版本

**`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\AzurPromilia_35_C000`** 是本机 64 位注册表视图中的游戏卸载条目。

| 值名 | 类型 | 本机记录 |
| --- | --- | --- |
| `DisplayName` | `REG_SZ` | 蓝色星原：旅谣 |
| `Publisher` | `REG_SZ` | 上海蛮奈网络科技有限公司 |
| `DisplayVersion` | `REG_SZ` | `1.0.1.1`，与启动器文件版本一致 |
| `InstallLocation` | `REG_SZ` | `A:\AzurPromilia` |
| `DisplayIcon` | `REG_SZ` | `A:\AzurPromilia\1.0.1.1\launcher.exe` |
| `ExeName` | `REG_SZ` | `launcher.exe` |
| `UninstallString` | `REG_SZ` | `"A:\AzurPromilia\1.0.1.1\uninstall.exe" source=3` |
| `EstimatedSize` | `REG_DWORD` | `0x5d596`，卸载条目里的估算字段 |
| `InstallUUID` | `REG_SZ` | 安装标识，值已脱敏 |

**`HKCU\Software\AzurPromilia\35_C000`** 有四个 `REG_SZ` 值。`Exe` 为 `AzurPromilia.exe`，`Path` 为 `A:\AzurPromilia\AzurPromilia_Game`，`Version` 为 `1.0.0.30`，`VersionName` 为 `1.0.0`。两个版本值均与游戏目录的 `_index\version` 文件一致。卸载条目记录启动器版本，当前用户的这一项记录游戏包版本。资源清单编号另行更新。11 月 27 日内置清单为 `2868078`、热更清单为 `3271113`，11 月 30 日复验记录的热更清单已变为 `3292500`，游戏包内部版本仍为 `1.0.0.30`。 [国服资源解包覆盖率与复验结论](国服资源解包覆盖率与复验结论.md)

本机 `launcher.exe` 与 `AzurPromilia.exe` 的 Authenticode 校验均返回 `Valid`，签名主体均为上海蛮奈网络科技有限公司。启动器目录同时有 `resources\app.asar`、Electron 许可证和 Chromium 资源，符合 Electron 应用的发行目录结构。游戏目录则有 `UnityPlayer.dll` 和 `GameAssembly.dll`。

### 当前用户的游戏设置与标识

| 注册表路径 | 本机记录 |
| --- | --- |
| `HKCU\Software\AzurPromilia` | 父项无直接值，包含 `35_C000` 与 `Game_35_C000_SC000`。 |
| `HKCU\Software\AzurPromilia\Game_35_C000_SC000` | 有 `uuid`（`REG_SZ`），值已脱敏。 |
| `HKCU\Software\manjuu` | 父项无直接值，包含 `AzurPromilia` 与 `Identifiers`。 |
| `HKCU\Software\manjuu\AzurPromilia` | 11 月 27 日采样时有 4,724 个值，其中 4,464 个 `REG_BINARY`、260 个 `REG_DWORD`。包括 `Screenmanager*` 显示设置、`unity.*` 会话相关字段、`local_package_version*`、服务器选择相关字段、红点和其他游戏状态。部分值名本身就含有账号或游戏对象标识，因此按用途归类。 |
| `HKCU\Software\manjuu\Identifiers` | 有 `MachineId`（`REG_SZ`），值已脱敏。 |
| `HKCU\Software\Manjuu_Game` | 有 `device_id`（`REG_SZ`），值已脱敏。 |

`HKCU\Software\manjuu\AzurPromilia` 的路径和字段命名与 Unity 在 Windows 上的 PlayerPrefs 存储方式吻合。同一位置也出现名称含有旧测试版本的字段，表明该项内可以同时保留多个版本留下的设置。 [Unity 2022.3 PlayerPrefs 文档](https://docs.unity3d.com/2022.3/Documentation/ScriptReference/PlayerPrefs.html)

### Windows 生成的痕迹与防火墙规则

| 注册表路径 | 本机记录 |
| --- | --- |
| `HKCU\Software\Classes\Local Settings\Software\Microsoft\Windows\Shell\MuiCache` | 5 条匹配值名。当前安装器与启动器各有 `FriendlyAppName` 和 `ApplicationCompany` 记录，游戏主程序有 `FriendlyAppName` 记录。 |
| `HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\FeatureUsage\AppSwitched` | 3 条匹配值名，分别对应当前安装器、当前游戏主程序和旧 B 站渠道路径下的游戏主程序。 |
| `HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\FeatureUsage\ShowJumpView` | 1 条匹配值名，对应旧 B 站渠道路径下的游戏主程序。 |
| `HKCU\Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Compatibility Assistant\Store` | 2 条匹配值名，对应当前安装器和启动器。 |
| `HKLM\SYSTEM\CurrentControlSet\Services\SharedAccess\Parameters\FirewallPolicy\FirewallRules` | 6 条同名规则，显示名为 `manjuu_sdk_browser CefViewWing Net`，应用指向现装游戏目录下的 `AzurPromilia_Data\Plugins\mj_sdk\CefView\CefViewWing.exe`。采样时，注册表中的这 6 条规则均为启用的入站允许规则。 |

这些记录分别来自 Windows Shell 缓存、兼容性历史和防火墙配置。防火墙条目的应用路径指向蛮啾 SDK 的浏览器组件，ACE 的归属由下一节的证据确认。

## ACE 注册表与运行状态

### 卸载条目

**`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\AntiCheatExpert`** 出现在本机 64 位注册表视图。

| 值名 | 本机记录 |
| --- | --- |
| `DisplayName` | `AntiCheatExpert` |
| `DisplayVersion` | `22.2.2507.707`，卸载条目登记的版本 |
| `InstallLocation` | `C:\Program Files\AntiCheatExpert` |
| `DisplayIcon` | `A:\AzurPromilia bilibili\AzurPromilia_Game\AntiCheatExpert\ACE-Setup64.exe`，采样时该路径已不存在 |
| `UninstallString` | `C:\Program Files\AntiCheatExpert\Uninstaller.exe` |
| `NoModify`、`NoRepair` | 均为 `REG_DWORD` `1` |

卸载条目中的 `22.2.2507.707` 与现存 ACE 文件的版本不同。结合已失效的 `DisplayIcon`，这个登记值可能来自此前的安装。下文分别记录现存组件的文件版本。

### 服务与内核驱动

以下键名均位于 **`HKLM\SYSTEM\CurrentControlSet\Services`**。表中的文件路径取自 `ImagePath`，省略了 Windows 内核路径前缀和服务参数。

| 键名 | `ImagePath` 对应文件 | `Type` | `Start` | 采样状态 |
| --- | --- | --- | --- | --- |
| `ACE-ADVT` | `C:\Windows\System32\drivers\ACE-ADVT.sys` | `0x1` | `0x3` | `Running` |
| `ACE-CORE106010062` | `C:\Program Files\AntiCheatExpert\ACE-CORE106010062.sys` | `0x1` | `0x3` | `Running` |
| `ACE-CORE206010062` | `C:\Program Files\AntiCheatExpert\ACE-CORE206010062.sys` | `0x1` | `0x3` | `Running` |
| `AntiCheatExpert Protection` | `C:\Program Files\AntiCheatExpert\ACE-Service64.exe` | `0x110` | `0x3` | 未确认，`sc.exe query` 返回访问被拒绝 |

四项的 `ErrorControl` 均为 `1`。用户态服务的 `ObjectName` 为 `LocalSystem`，`ImagePath` 带有 `-autorun` 参数。`Type=0x1` 在 Windows 中表示内核驱动。`0x110` 由 Win32 独立进程服务标志 `0x10` 与交互服务标志 `0x100` 组成。四项登记的启动类型 `0x3` 均为按需启动。 [Microsoft 服务注册表文档](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/hklm-system-currentcontrolset-services-registry-tree) · [Microsoft CreateService 文档](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/nf-winsvc-createservicea)

`Win32_SystemDriver` 报告三个驱动均为 `Running`、`Manual`。11 月 27 日的同次查询还看到 `AzurPromilia.exe` 和 `manjuu_sdk_browser.exe` 进程，当时的权限下未返回它们的可执行文件路径。Windows 系统日志里，服务控制管理器事件 `7045` 显示，指向上述三个驱动及用户态服务的安装事件集中出现在 **2026 年 11 月 24 日 23:04（UTC+8）**。事件和快照都没有给出是哪个进程触发安装或加载。`ACE-BASE.sys` 在磁盘上也有副本，本机采样时未见同名服务键。

## 为什么判断为腾讯 ACE

1. **现装游戏目录直接携带 ACE 组件。** `A:\AzurPromilia\AzurPromilia_Game\AntiCheatExpert` 中可见 `ACE-Setup64.exe`、`ACE-Service64.exe`、`ACE-Base64.dll`、`ACE-IDS64.dll`、`ACE-BASE.sys` 和两个核心驱动文件。核验的用户态组件签名状态均为 `Valid`，证书主体为 `ACEVILLE PTE LTD`。核验的驱动签名状态均为 `Valid`，证书主体为 `Microsoft Windows Hardware Compatibility Publisher`。这些文件的产品名为 `Anti-Cheat Expert`，公司字段为 `ANTICHEATEXPERT.COM`。微软签名主体反映驱动签名，组件产品归属由文件元数据和厂商资料交叉确认。
2. **现装客户端与系统级副本相符。** 下表每行的两份文件具有相同的 SHA-256，包含已登记且观察到运行的两个核心驱动。即使旧安装的卸载图标路径失效，仍可用现装文件和驱动注册路径下的磁盘副本相互印证。
3. **厂商资料确认产品身份，游戏公告确认公平运营政策。** 腾讯官网将 Anti-Cheat Expert 定义为腾讯游戏安全 ACE，并有端游反外挂产品说明。游戏官方公平运营声明说明后台监控、玩家举报和违规处理，但该公告未披露客户端供应商。ACE 的本机归属由上述文件、签名和服务证据确认。 [腾讯 ACE 品牌说明](https://anticheatexpert.com/resource-center/content-90.html) · [ACE 端游反外挂](https://www.anticheatexpert.com/products/anti-cheat-pc) · [游戏官方公平运营声明](https://www.taptap.cn/moment/874001843280152587?group_id=742423)

| 现装游戏目录 `AntiCheatExpert` 内文件 | `C:\Program Files\AntiCheatExpert` 内文件 | 游戏目录文件版本 | 两份文件的 SHA-256 |
| --- | --- | --- | --- |
| `ACE-Setup64.exe` | `Uninstaller.exe` | `29.8.2609.294` | `8a95696db37a6738f9d11df5a6d7b0d11d1d9fb9c9e40bb76919b942724b7a05` |
| `ACE-Service64.exe` | `ACE-Service64.exe` | `29.8.2609.246` | `4fe3613687c0497cfe8c6e7a509179210b46c12649b4a40fa0e71a5b1df6e5c6` |
| `ACE-BASE.sys` | `ACE-BASE.sys` | `1.0.2603.17210` | `dc2456422cc6e75f8c375ac3c9d630531b88a2ad2f8bd17191a62c5de9170615` |
| `ACE-CORE.sys` | `ACE-CORE106010062.sys` | `29.8.2609.445` | `2a8e8928de766d3c6ef1912d7da6d37e2f7509b5b7331805d45bce1dd9cb6f60` |
| `ACE-CORE.sys2` | `ACE-CORE206010062.sys` | `29.8.2609.445` | `0947350b55fec8d23094ab12cce80e11a14cc3454e2a342d7e19e24741bcb2ae` |

## 覆盖范围与复核

- 卸载项检查了 `HKLM` 和 `HKCU` 的 32 位、64 位视图。上述两个相关卸载项仅在 `HKLM` 64 位视图匹配。当前用户及本机的 `Run`、`RunOnce`、`App Paths`、`AppCompatFlags\Layers` 和相关文件关联分支按游戏及 ACE 名称筛查，未发现匹配项。
- 注册表覆盖当前可读的应用分支、系统服务和常见 Windows 痕迹。本次没有逐一挂载其他用户的注册表。读不到的键或服务状态按未确认处理。
- 本次读取了注册表、文件元数据、数字签名、哈希和已有 Windows 事件，并采样现有进程和驱动状态。客户端实际启用的检测策略、数据上报、特定输入与违规判定、启动及退出时的驱动生命周期均未实测。结论限于上述本机样本和采样时点。官方公告也将 PC 和其他平台、官方服和渠道服区分说明。 [游戏公测 FAQ](https://www.taptap.cn/moment/874014969908169043?group_id=742423)

下面的 PowerShell 命令可复核关键点。它们仅查询游戏路径和版本、统计设置值、读取驱动快照并比较文件哈希。

```powershell
$game = Get-ItemProperty -LiteralPath 'HKCU:\Software\AzurPromilia\35_C000'
$game | Format-List Exe, Path, Version, VersionName
$settings = Get-Item -LiteralPath 'HKCU:\Software\manjuu\AzurPromilia'
$settings.GetValueNames() |
    Group-Object { $settings.GetValueKind($_) } |
    Format-Table Name, Count -AutoSize

Get-CimInstance Win32_SystemDriver |
    Where-Object Name -Match '^ACE-(ADVT|CORE)' |
    Format-Table Name, State, StartMode -AutoSize

$source = Join-Path $game.Path 'AntiCheatExpert'
$systemAce = Join-Path $env:ProgramFiles 'AntiCheatExpert'
$paths = @(
    (Join-Path $source 'ACE-Service64.exe')
    (Join-Path $systemAce 'ACE-Service64.exe')
)
Get-AuthenticodeSignature -LiteralPath $paths |
    Select-Object Path, Status, @{ Name = 'Signer'; Expression = { $_.SignerCertificate.GetNameInfo('SimpleName', $false) } } |
    Format-List
Get-FileHash -LiteralPath $paths -Algorithm SHA256 | Format-List Path, Hash
```
