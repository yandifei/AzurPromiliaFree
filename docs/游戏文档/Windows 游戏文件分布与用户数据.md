# 《蓝色星原：旅谣》Windows 文件分布与用户数据

**11 月 27 日的文件快照显示，客户端安装在 A 盘，用户数据和缓存也写入 C 盘。** 当天 `A:\AzurPromilia` 有 **43,149 个文件，97.37 GiB**。安装根之外，当前 Windows 用户目录中能按产品名或 SDK 进程名归属的文件有 **3,313 个，2.64 GiB**。其中 **2.35 GiB** 是 `%TEMP%\manjuu\AzurPromilia\ShaderProgramCodeCache` 的着色器缓存，采样当天仍有文件写入。两个较早目录（QtWebEngine 和 C001）中的文件最后写入于 **2026-04-10**。11 月 28 日 07:05 启动器冷启动时，可归属的文件事件对两处旧目录均为零。12:05 游戏冷启动后，SDK 明确选择了 C000 缓存根。此时文件跟踪已经结束，无法确认游戏主进程是否短暂读取过旧目录。

文件分布采样于 **2026-11-27 深夜（UTC+8，用户缓存统计至 23:52）**，启动器版本为 `1.0.1.1`，游戏包版本为 `1.0.0.30`。以下容量为文件逻辑长度，1 GiB = 1,073,741,824 字节。CSV 按路径列出用途、文件数、精确字节数和最近写入时间，各行范围互不重叠，可按“统计组”汇总。 [游戏文件存放清单（CSV）](游戏文件存放清单.csv)

## 11 月 27 日的 A 盘安装目录

| `A:\AzurPromilia` 的一级内容 | 文件数 | 逻辑大小 | 用途 |
| --- | ---: | ---: | --- |
| `AzurPromilia_Game\` | 42,955 | 96.97 GiB | 游戏程序、Unity 资源、更新数据、SDK、反作弊组件和运行日志 |
| `1.0.1.1\` | 81 | 373.40 MiB | 版本化启动器，包括 `launcher.exe`、`uninstall.exe`、`resources\app.asar`、本地化文件与 Electron 运行库 |
| `AppData\` | 111 | 33.53 MiB | 启动器在安装根下维护的设置、日志、浏览器状态和媒体缓存 |
| 两个直属 `.lnk` | 2 | 1,721 B | 游戏入口和卸载入口 |
| **合计** | **43,149** | **104,546,448,503 B** | |

**占空间最多的是两棵资源目录。** 它们合占安装根的 97.86%。两处都能看到 `default_package` 等五组同名资源包，但目录布局和版本清单有区别，这也是把它们分别归为内置资源和更新资源的依据。

| `AzurPromilia_Game\` 下的位置 | 文件数 | 逻辑大小 | 现场依据 |
| --- | ---: | ---: | --- |
| `AzurPromilia_Data\StreamingAssets\.res\` | 40,164 | 77.56 GiB | 内有 `BuildinCatalog.json`、`BuildinCatalog.bytes` 和版本清单，`default_package` 的内置清单编号为 `2868078` |
| `AzurPromilia_Data\.res\` | 2,269 | 17.72 GiB | 内有 `BundleFiles`、`ManifestFiles`、`TempFiles` 和 `UnpackManifestFiles`，`default_package` 的清单编号为 `3271113`，布局符合更新资源 |
| `AzurPromilia_Data\Plugins\` | 456 | 847.96 MiB | 包括 `x86_64` 和 `mj_sdk` 原生插件。Windows 错误报告里的 SDK 浏览器指向这里 |
| 游戏目录直属文件 | 12 | 395.61 MiB | 包括 `AzurPromilia.exe`、`UnityPlayer.dll`、`GameAssembly.dll` 和 SDK 日志等 |
| `PersistentDataPath\Log\` | 6 | 216.64 MiB | 六个游戏日志文件。本机另有一套位于个人目录的 Unity Player 日志 |
| `AntiCheatExpert\` | 12 | 105.78 MiB | 随客户端分发的 ACE 文件，另有系统级部署副本 |
| `_index\` | 3 | 14.33 MiB | `1.0.0.30`、`paths`、`version`。`version` 中的内部版本为 `1.0.0.30`、显示版本为 `1.0.0` |
| `CrashSightLog\` | 6 | 12.27 MiB | 六个 CrashSight 诊断日志 |
| `mj_sdk\` | 1 | 1,984 B | SDK 配套资源，主体原生插件在上面的 `AzurPromilia_Data\Plugins\mj_sdk\` |

`AzurPromilia_Data` 整树有 42,915 个文件，另含 `Resources`、`il2cpp_data`、`boot.config`、`app.info` 等。11 月 27 日按物理路径统计，安装目录内共有 **42,390 个 `.r`，102,182,242,300 字节**，已包含在上述 43,149 个安装文件中。

11 月 30 日按相同的物理文件粒度复验，两个资源目录共 **42,395 个 `.r`，102,182,342,367 字节**。内置清单仍为 `2868078`，热更清单已变为 `3292500`。两次快照的 `.r` 总数相差 5 个，逻辑长度相差 100,067 字节。跨日总数无法识别具体新增、删除或被替换的文件。解包报告中的子包数、节点数和展开字节数按各层单独计量。 [11 月 30 日国服资源解包覆盖率与复验结论](国服资源解包覆盖率与复验结论.md)

**启动器设置在安装根也有一份。** `A:\AzurPromilia\AppData\data\setting.json` 包含 `closeToTray` 设置。相邻的 `cache.json` 含背景、Logo、视频的名称及地址字段。`MediaCache` 与 `Cache` 分别有约 15.87 MiB 和 12.31 MiB，另外还有 `logs`、`Local Storage`、`Session Storage`、`Network`。整个 `AppData` 同时承载设置和缓存。本机的 `%APPDATA%` 则展开为用户目录下的 `AppData\Roaming`，详见下表。

## 11 月 27 日的当前用户目录

| 位置 | 文件数 / 逻辑大小 | 内容、归属和时点 |
| --- | ---: | --- |
| `%TEMP%\manjuu\AzurPromilia\ShaderProgramCodeCache` | 1,826 / **2.35 GiB** | 全部为 `.spcb`，最近写入为 11 月 27 日 23:52。它是安装根以外最大的游戏目录 |
| `%USERPROFILE%\AppData\LocalLow\manjuu\AzurPromilia` | 843 / **156.27 MiB** | Unity 用户目录。游戏安装包的 `AzurPromilia_Data\app.info` 中两行分别为 `manjuu` 和 `AzurPromilia`，与路径完全对应 |
| `%APPDATA%\AzurPromilia` | 619 / **102.26 MiB** | `Game_35_C000_SC000` 内有 `agreement.json`、`history.dat`、`pcsdk.ini` 和 `cef_cache`。仅 `cef_cache` 就有 615 个文件、107,222,907 B。`Launcher_35_C000_SC000\data.json` 为单独的启动器数据 |
| `%LOCALAPPDATA%\CrashDumps\manjuu_sdk_browser.exe.*.dmp` | 5 / **35.33 MiB** | SDK 浏览器崩溃转储。另有 Windows 错误报告明确记录了现装 SDK 浏览器的路径 |
| `%LOCALAPPDATA%\AzurPromilia\QtWebEngine\Default` | 20 / **690,506 B** | 含 `GPUCache`、`Session Storage`、`user_prefs.json` 和 `Visited Links`。文件写入集中在 4 月 3 至 10 日。11 月 28 日对该目录的运行时观察见下文 |
| `%TEMP%\AzurPromilia\35_C000\installer-sentry-native` | **0 个文件** | 临时安装器目录仍存在，采样时为空 |
| **上述产品及进程名匹配项** | **3,313 / 2,830,128,740 B** | 只汇总上述六行，快捷方式、官网浏览记录和厂商级候选另计 |

在 Unity 用户目录中，`Vuplex.WebView` 有 691 个文件、124,990,712 B，`HTTPCache` 有 78 个文件、16,749,580 B。根部有 `Player.log` 和 `Player-prev.log`，子目录另见 `Cookies`、`Unity`、`Manjuu\GameData` 和 `RestartRequests`。需要排查网页界面或启动问题时，可以按这些位置区分浏览器状态、HTTP 缓存与游戏日志。

**`LocalLow\manjuu\AzurPromilia\photo` 下的 62 张 PNG 有明确的分类。** `announcement` 有 35 张，`gachaInfoRoleV2` 有 3 张，`head` 有 24 张，合计 21,131,012 B。目录名称支持“公告、角色信息和头像图片”的判断。本次没有定位到可明确归属玩家的独立截图或角色存档目录。

### 厂商共享及较早渠道数据

| 位置 | 文件数 / 字节 | 归属依据 |
| --- | ---: | --- |
| `%LOCALAPPDATA%\Manjuu\GameData` | 6 / 1,701 | 5 个 JSON 的名称含 `private_chat`，另有 `p3GameVoice.dat`。可能包含私聊或语音相关状态，仅核对名称。11 月 27 日仍有文件写入，厂商目录可能服务于多个产品 |
| `%APPDATA%\Manjuu\Game_35_C001_SC010` | 2 / 1,781 | 有 `agreement.json` 和 `pcsdk.ini`。渠道代码区别于现装 `C000`，最后写入为 4 月 10 日。可归为较早渠道的 SDK 数据，具体发行渠道未证实 |

将这两行也纳入口径后，用户侧共 3,321 个文件、2,830,132,222 B。4 月数据的时间与 11 月现装启动器分布不同。文件的最后写入时间能帮助判断年代，无法单独证明卸载经过或最近一次读取时间。

### 11 月 28 日运行时复核

**11 月 28 日凌晨复核时，SDK 浏览器日志中的六条既有启动记录指定的缓存根均为 `%APPDATA%\AzurPromilia\Game_35_C000_SC000`。** 现装 `AzurPromilia_Game\sdkbrowser.txt` 的六条 `browser process` 启动记录均通过 `--sdk-cache-path` 传入该路径。11 月 24 日、26 日、27 日各两条，最近一条为 11 月 27 日 14:16:18，与凌晨观察窗口中仍在运行的 SDK 浏览器进程创建时间吻合。两个 4 月旧目录均未被这六条启动参数选为缓存根。

11 月 28 日（UTC+8），对下列六处启用递归目录变更通知。两个观察窗口开始和结束时，游戏、启动器、SDK 浏览器及 CEF 子进程均在，进程标识和创建时间一致。进程在第一个窗口开始前已经启动，两个窗口之间有观测空档。

| 观察窗口 | 旧 Qt | 旧 C001 | 当前 C000 | 启动器 AppData | 游戏日志 | 着色器缓存 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 00:02:28–00:05:28 | 0 | 0 | 0 | 6 | 1 | 8 |
| 05:41:26–05:42:36 | 0 | 0 | 2 | 2 | 1 | 4 |

表中为 `Changed` 通知次数，一次文件操作可能引发多条通知。监测也订阅了创建、删除、重命名及错误事件，两次均未收到这些事件。旧 Qt 目录 20 个文件、690,506 B，最新文件写入时间为 4 月 10 日 22:54:07。旧 C001 目录 2 个文件、1,781 B，最新写入时间为同日 22:54:24。两处文件的相对路径、长度、最后写入时间在四次快照中一致。 [Windows 目录变更通知](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-readdirectorychangesw)

Windows Restart Manager 在 00:02 和 05:42 分别检查旧 Qt 的全部 20 个文件及旧 C001 的全部 2 个文件，两次都返回 0 个使用进程。同期对照中，当前 C000 的 `cef_cache` 取 32 个文件，均按组查到 4 个 SDK 浏览器和 CEF 进程。启动器 `A:\AzurPromilia\AppData` 取 11 个文件，两次组查询均命中 2 个启动器进程。该接口报告查询瞬间占用所登记文件的进程。 [Microsoft Restart Manager 文档](https://learn.microsoft.com/en-us/windows/win32/api/restartmanager/nf-restartmanager-rmgetlist)

旧 Qt 和旧 C001 可以确认是 4 月留下、在两个窗口内未观察到写入的历史数据。现版 SDK 的活动缓存有启动参数、运行时占用和目录变化三项证据。凌晨的两个窗口无法判定短暂读取。本机当时禁用了 NTFS 最后访问时间更新，普通用户权限下启动内核文件 I/O 跟踪的尝试收到拒绝访问。随后 07:02 开始的文件跟踪覆盖了启动器冷启动，结果见下表。

### 11 月 28 日 07:05 启动器冷启动

07:01:42（UTC+8）确认启动器、游戏和 SDK 浏览器均已退出。07:02:21–07:07:22 使用 Windows 内核文件事件提供程序 `Microsoft-Windows-Kernel-File` 采集，启动器于 07:05:12 通过已安装的游戏快捷方式启动。快捷方式的目标是 `A:\AzurPromilia\1.0.1.1\launcher.exe`，参数为 `source=2`，工作目录为同级版本目录。解析时按完整目录边界匹配路径，并将读写请求与文件对象或文件键关联。

| 启动器及其子进程的目标目录 | 打开或创建请求 | 读取请求 | 写入请求 |
| --- | ---: | ---: | ---: |
| `%LOCALAPPDATA%\AzurPromilia\QtWebEngine\Default` | 0 | 0 | 0 |
| `%APPDATA%\Manjuu\Game_35_C001_SC010` | 0 | 0 | 0 |
| `%APPDATA%\AzurPromilia\Launcher_35_C000_SC000` | 7 | 13 | 0 |
| `A:\AzurPromilia\AppData` | 422 | 478 | 576 |

这次记录包含 1,238,555 条所选提供程序的事件，Windows 报告丢失事件数为 0。首尾两次对独立测试文件的打开和读取均被识别。上述计数取自本次启动器进程组，属于 I/O 请求次数。全机有部分读写请求无法关联到所列目录，因此零值表示在可归属的事件中没有命中。

### 11 月 28 日 12:05 游戏冷启动

12:05:48.909，启动器创建了新的 `AzurPromilia.exe`。12:06:03.633，游戏进程创建了 `manjuu_sdk_browser.exe`。07:01 的 `sdkbrowser.txt` 基线为 51,319 字节、739 行。基线末尾之后，12:06:04.822 的新增记录把 `--parent-pid` 指向此次游戏进程，并把 `--sdk-cache-path` 指向 `%APPDATA%\AzurPromilia\Game_35_C000_SC000`。12:06:05.810 的 `QCefManager::Init` 记录再次出现同一渠道名。

上午的文件跟踪已于 07:07:22 结束。系统既有 ETL 在 12:05:45–12:06:20 保留了 2,707 条映像事件，其中 217 条事件头属于游戏主进程，能辨认出 `UnityPlayer.dll` 和 `GameAssembly.dll`。该提供程序记录映像加载与卸载，普通缓存文件的打开和读写不在其覆盖范围内。因此可以确认此次游戏冷启动选中了 C000，旧 Qt 与旧 C001 在这个阶段的访问情况仍无法判定。 [Microsoft 映像事件说明](https://learn.microsoft.com/en-us/windows/win32/etw/image)

## 系统目录及历史痕迹

| 位置 | 本机发现 |
| --- | --- |
| `%ProgramFiles%\AntiCheatExpert` | 5 个文件、15,536,504 B。服务程序、两个 CORE 驱动、BASE 驱动及卸载程序，分别与游戏目录中的对应文件匹配 SHA-256 |
| `%WINDIR%\System32\drivers\ACE-ADVT.sys`、`%ProgramData%\AntiCheatExpert\ace-drc.dat` | 分别为 1,168,048 B 和 579,562 B。连同上一行，系统级 ACE 文件共 7 个、16.48 MiB。这些位置属于共享组件，DAT 的具体用途未确认 |
| `%ProgramData%\Microsoft\Windows\WER\ReportArchive\AppCrash_manjuu_sdk_brows_*\Report.wer` | 可读取的 5 份报告共 491,418 B。五份的 `AppPath` 全部指向现装 `AzurPromilia_Data\Plugins\mj_sdk\manjuu_sdk_browser.exe`。报告目录的其他附件未能完整枚举，此数是已核实的下限 |
| 当前用户桌面与开始菜单 | 各有一份 811 B 的 `蓝色星原：旅谣.lnk`，两者目标均为现装 `1.0.1.1\launcher.exe`。当前用户的 `Recent` 中另有 3 份快捷方式指向现装根、`AppData\data` 和 `setting.json`，合计 1,913 B |
| Chrome 当前用户配置的 `IndexedDB\https_azurpromilia.manjuu.com_0.indexeddb.leveldb` | 9 个文件、7,947 B。域名表明这是访问游戏官网留下的网站存储，单列为浏览器数据 |
| 旧 `A:\AzurPromilia bilibili` | 该目录已不存在。当前用户在 A 盘回收站中有一条 110 B 的删除索引，记载了 4 月 3 日在旧路径下删除的文本文件，配对文件内容未找到。这与上次注册表调查中的旧渠道路径相互印证 |

11 月 27 日核对了 ACE 服务和驱动登记路径、对应文件签名，以及系统副本与游戏目录的哈希。 [Windows 注册表与反作弊调查](Windows%20注册表与反作弊调查.md)

## 按用途整理与查找

| 需要查找的内容 | 对应位置及整理方式 |
| --- | --- |
| 客户端或资源版本 | 将 `1.0.1.1`、`AzurPromilia_Game`、两棵 `.res` 和 `_index` 作为安装器管理的整体。定位资源版本时同时查看内置目录和更新清单 |
| 个人设置与 SDK 状态 | 重点看安装根的 `AppData\data`、Roaming 的 `Game_…` / `Launcher_…` 和 Unity 的 `LocalLow`。部分显示及游戏状态还在 `HKCU\Software\manjuu\AzurPromilia`。整理备份时保留来源路径，浏览器会话和私聊候选数据按个人资料处理 |
| 磁盘占用与缓存 | 安装体积主要来自两棵资源目录，个人目录占用主要来自 `ShaderProgramCodeCache`。按具体子目录统计，才能区分资源包、启动器缓存与同级设置文件。本次未做删除后的重建测试 |
| 启动、运行或崩溃诊断 | 启动器查安装根 `AppData\logs`。游戏运行查 `PersistentDataPath\Log` 和 LocalLow 的 `Player*.log`。崩溃查 `CrashSightLog`、`CrashDumps` 及 Windows 的 `Report.wer`，可按各自时间戳对照同一事件 |
| 较早安装的痕迹 | 可用 4 月写入时间和 `C001_SC010` 分支识别较早的 SDK 数据。旧 B 站安装路径另有注册表和回收站索引佐证，现有证据无法将其与 C001 对应。厂商共享目录与系统 ACE 单列管理 |

## 核查范围与局限

- 安装根含隐藏项目，按普通文件的逻辑字节递归汇总，跳过重解析点。安装根与已计数的普通目录树均无枚举错误。按路径计数，未折算 NTFS 压缩、簇分配或硬链接对物理占用的影响。运行中的日志和缓存会继续变化。
- 当前用户检查了 `Local`、`LocalLow`、`Roaming`、`Temp`、`Packages`、`VirtualStore`、崩溃目录、桌面、开始菜单，以及文档、下载、图片、视频、Saved Games、OneDrive 等常见位置。`Packages` 可读的 2,311 个子目录中没有产品名命中。用户目录以产品名、厂商名、渠道名和可确认的目标路径筛查，部分广搜路径有访问错误。开发工具内的同名项目记录已排除。
- 公共区域检查了 Program Files、ProgramData、公共桌面、菜单和公共媒体目录的相关位置，并核查 Windows 错误报告、目标驱动和当前用户的回收站索引。A、B、C、D 盘根的常见下载或游戏目录向下两层以及已知下载位置未找到名称可归属的独立安装包。F 盘采样时未就绪。
- 没有枚举其他 Windows 账号的私有数据。Windows Prefetch 无法读取。通用文件名、无产品标识的系统图形缓存、手动改名的截图或备份，都可能落在命名检索之外。调查与整理均为只读，CSV 和本文仅收录路径、汇总元数据及归属证据。
