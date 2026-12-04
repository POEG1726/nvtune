# 核心偏移上限 BIOS override：机制和格式（需求 03）

日期 2026-12-04。对应 调用方的需求 03。

**结论：开源实现已经把机制和格式讲清楚了，不需要反编译 mVolt+。** 这是一条有公开文档的路径：把**完整的 VBIOS 镜像**写进显卡驱动注册表键的 `vbios` 值，驱动初始化时会用它代替卡上的 ROM。核心偏移范围就存在镜像里的时钟表中（每个时钟域一个 s16 的最小值和最大值，单位是 MHz，和 NVML 同一刻度）。改完这两个字节后，要重算对象的 SHA-384、目录摘要和镜像校验和。卡上的 EEPROM 不会被写。

## 1. 来源

| 来源 | 许可证 | 用途 |
|---|---|---|
| [Panchovix/nvidia-windows-vbios-vix-loader](https://github.com/Panchovix/nvidia-windows-vbios-vix-loader) @ `6f944f5`（2026-11-10） | GPL-3.0-or-later | 注册表值、生效方式、撤回、读出正在运行的镜像 |
| [Panchovix/nvidia-vbios-vix-editor](https://github.com/Panchovix/nvidia-vbios-vix-editor) @ `703b123`（2026-12-02） | GPL-3.0-or-later | GB20x 镜像结构、时钟偏移范围表、完整性修复 |
| mVolt+ 0.50.13 的字符串和导入表（只读，没有反编译） | 闭源 | 交叉印证：同样用 `SetupDiOpenDevRegKey` 和 `RegSetValueExW`，同样用 pnputil 重启设备 |

两个仓库都只做了浅克隆，放在 scratchpad 里阅读，没有运行。nvtune 只采用其中记录的**格式事实**（偏移、字段宽度、算法），自己用 C++ 实现，不复制它们的代码，所以 GPL 不会传到 nvtune。这两个项目自己也是这样对待 @pantsoftime 的研究的。

## 2. 注册表：写什么、写在哪里

键：`HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\NNNN`。这是该 GPU 的驱动键，通过 `SetupDiOpenDevRegKey(…, DIREG_DRV, …)` 打开，`DriverDesc` 是显卡名。

| 值 | 类型 | 含义 |
|---|---|---|
| `vbios` | REG_BINARY | 完整的镜像链：从 legacy 镜像开头，到最后一个镜像（PCIR/NPDS 的 last 标志，加上 NPDE 扩展长度）的末尾。前面的 flash 前缀和后面的空白都不存。驱动初始化时用它代替 ROM。**mVolt+ 的 “BIOS file” 方式写的也是这个值。** |
| `romOverride00`…`romOverrideFF` | ？ | mVolt+ 的另一种记录，推测是它的 “Direct” 方式（只存改动过的上下限）。格式没有公开资料，Vix loader 只负责删除它们。**nvtune 不写这些值**，只检测和报告。 |
| `EnableGpuFirmware` | REG_DWORD | `0x11` 打开驱动的 GSP 固件模式。mVolt+ 和 Vix loader 0.3.2 及以前的版本会把它设成 `0x11`。Vix loader 0.4.0 以后不再改它，在驱动默认模式下驱动自己也会读 override。**nvtune 不改这个值**，只报告。 |

生效方式：
- 驱动默认模式（`EnableGpuFirmware` 不存在或为 `0x12`）：要**重启 Windows**；只重启 GPU 不够，驱动会一直用已缓存的镜像，直到 Windows 重启。开着快速启动时，关机再开机不算重启。
- GSP 模式（`0x11`）：Vix loader 0.3.2 在 RTX 5070 / 617.42 上测过，重启 GPU（`pnputil /restart-device`）就能生效。
- 实测覆盖：Vix loader 在 617.42 上只测过 GSP 模式（0.3.2 及以前）；默认模式只在 621.01 上测过。**5090 / 617.42 / 默认模式这个组合没有公开测试记录。**

撤回：删掉 `vbios`（如果之前有别的值，就恢复成原样），然后重启 Windows。这完全是注册表操作，不依赖 NVIDIA 驱动：
- 安全模式里不加载 NVIDIA 驱动，可以在那里跑 nvtune 的离线撤回。
- 或者用 `.reg` 文件、`reg delete`、regedit。
- WinRE 里可以加载离线的 SYSTEM hive 来删。

持久性：重启后一直有效，直到被删除。全新安装驱动或升级驱动可能会重建驱动键，override 就随之消失，所以**每次升级驱动后都要重新检查一次**。

读出正在运行的镜像：调用 `NvAPI_GPU_GetVbiosImage`，`nvapi_QueryInterface` ID 为 `0xFC13EE11`。参数结构 `{u32 version = 0x00020010, u32 size, void* buffer}`，缓冲区固定 `0xFA000` 字节（1,024,000 字节）。617.42 有这个函数。默认模式下读到的是驱动自己的那份拷贝，GSP 模式下读到的是 GSP 的工作拷贝。override 被接受时，读到的就是 override。所以这个函数可以用来：
- 取原始镜像作为修改的底稿，不需要用户提供 ROM 文件，前提是镜像链不超过 1,024,000 字节；
- 写完重启后确认驱动确实在跑 nvtune 写的镜像。

## 3. 镜像格式（GB20x，只列核心偏移范围用到的部分）

1. **镜像链**：从 0 开始每 512 字节找一次签名 `55 AA`（PCIR）或 `VN`（NPDS）。头指针在 +0x18。镜像大小 = 头 +0x10 处的 u16 × 512，类型在头 +0x14，last 标志是头 +0x15 的 bit7。GB20x 的顺序是：legacy（类型 0，10DE:2B85）→ EFI（类型 3）→ 签名数据镜像（类型 0xE0，PCIR）→ 扩展数据镜像（类型 0xE0，NPDS，带 last 标志）。
2. **BIT**：在 legacy 镜像里找 `FF B8 'B' 'I' 'T' 00`。头 +8、+9、+10 分别是头长、令牌长、令牌数；头的字节和必须为 0（mod 256）。每个令牌是 `<u8 id, u8 version, u16 size, u16 pointer>`，数据地址 = legacy 起点 + pointer。
3. **时钟偏移表**：令牌 `'C'`（version 2），取数据 +8 处的 u32 指针 `p`。实际地址 = legacy 起点 + p；如果 p ≥ legacy 镜像大小，还要再加上 EFI 镜像大小（内部地址不含 EFI）。表头字节 0 = `0x50`，接着依次是头长 13、行长 15、行数 9、子项数 3、子项长 2（或 1）；行跨度 = 15 + 3 × 子项长。第 i 行从 `表 + 13 + 跨度 × i` 开始，行字节 0 = 2，+9 处的 u16 是域描述符（GPC 行是 `0x43`），+1..+2 是域索引布局（GB202 第 0 行是 `(13,13)`），**+3 是 s16 的最小值，+5 是 s16 的最大值**（MHz）。第 0 行是 GPC。GPC 的表值等于 NVML 的值：表里 −1000..1000，NVML 就读 −1000..1000。
4. **完整性**（不修复的话，驱动或固件会拒绝这份镜像）：
   - 对象目录：在签名数据镜像里，从起点到 PCIR 之间找 `<u32 3, u32 16>`，后面是 `count`、`device`；条目 60 字节，格式为 `<u32 id, u32 offset, u32 size>` 加 48 字节 SHA-384；数据基址 = 目录 + 头长 + count × 60；条目 0、1 的 id 是 `0xFB`、`0xBE`。时钟表必须**完整落在 id 为 3 的对象里**。
   - 修改后要做三件事：重算覆盖了改动字节的每个对象的 SHA-384，写回该条目 +12 处；重算目录 SHA-384（范围是目录头到数据基址），写到签名数据镜像起点 + 0x209；修正每个改动过的镜像区段末字节的加法校验和，使整个区段的字节和为 0（mod 256）。
   - 签名数据镜像本身的密码学签名没有重做（Vix Editor 也标着 `cryptographic_signature: "not verified"`）。实测驱动在 override 路径上接受这样的镜像：RTX 50 上测过 `gpc_offset_max_mhz`，RTX 4090 上测过 +1200。

## 4. nvtune 的实现（0.3.0）

代码：`src/core/vbios.*`（解析、完整性、修改，纯字节操作）、`src/core/hash.*`（SHA-256 / SHA-384）、`src/core/override.*`（命令逻辑）、`src/core/override_host.h`（系统接口）、`src/win/override_host_win.cpp`（SetupAPI + 注册表 + 文件）、`src/mock/mock_override_host.*`（内存实现，`--mock` 和单元测试都用它，**`--mock` 不会碰真实注册表**）。

nvtune 只写两个注册表值：
- `vbios`（REG_BINARY）：修改后的完整镜像链；
- `NvtuneVbiosOverride`（REG_SZ，JSON）：nvtune 的所有权标记，记录写入镜像的 sha256 和大小、新旧 GPC 范围、底稿的 sha256、写入时间、当时的 BootId 和开机时间、备份目录。它和 `vbios` 在同一个只有管理员能写的键里。

`romOverrideNN` 和 `EnableGpuFirmware` 只读取、报告，从不写、不删。

### 4.1 命令

| 命令 | 写什么 | 说明 |
|---|---|---|
| `override dump [--out FILE]` | 只写一个文件 | 用 NvAPI 读正在运行的镜像，报告大小、镜像链、各镜像、GPC 和其他时钟域的范围、完整性；原样存盘。默认存到 `%ProgramData%\nvtune\override\dumps\`。不覆盖已有文件。 |
| `override status [--offline]` | 无 | 注册表里的值（`vbios` 的大小、sha256、解析出的 GPC 范围、归属）、正在运行的镜像、NVML P0 核心范围、当前 BootId，以及判定 `state`。`--offline` 只看注册表。 |
| `override set --core-max-mhz N [--core-min-mhz M] [--rom FILE] [--dry-run]` | `NvtuneVbiosOverride`、`vbios` | N 为 0..2000，M 为 −2000..0（默认保持原值）。需要管理员（`--dry-run` 除外）。 |
| `override verify` | 只在需要撤回时删除上面两个值 | 重启后核对，需要管理员。 |
| `override remove [--offline] [--instance ID] [--dry-run]` | 删除上面两个值 | `--offline` 不加载 NVML / NvAPI，按硬件 ID 找显卡，安全模式里也能用。 |

`state` 的取值：`none`（无 override）、`pending_restart`（已写入，尚未重启）、`active`（重启后正在运行，NVML 范围也对）、`not_applied`（重启后驱动没在跑它）、`stored`（离线模式下只能看到已存储）、`incomplete`（只剩标记，`remove` 可清掉）、`foreign_override`（`vbios` 或 `romOverride*` 不是 nvtune 写的）。

### 4.2 `override set` 的步骤

1. 设备必须严格是 10DE:2B85、子系统 176119DA、VBIOS 98.02.2E.00.B1、驱动 617.42，否则退出码 8。
2. 通过 SetupAPI 找到同一总线号、同一硬件 ID 的显示适配器和它的驱动键。
3. 驱动键里已经有 `vbios`、`romOverride*` 或 nvtune 标记时拒绝（退出码 4），要先撤回并重启；有 `EnableGpuFirmware` 时也拒绝（不是驱动默认模式，nvtune 没有为它做准备）。
4. 用 NvAPI 读正在运行的镜像，取出镜像链。若读出的数据填满 1,024,000 字节而链还没结束，要求 `--rom FILE`，且文件里的镜像链必须和读到的字节逐字节一致（读到多少比多少）；没有截断时，`--rom` 必须和整条链完全相同。
5. 严格按 §3 解析；任何一处不符就拒绝。底稿必须通过全部完整性检查。
6. 底稿里的 GPC 范围必须等于 NVML P0 的核心偏移范围，否则说明有改动在等重启，或者这张表不是 NVML 用的那张，拒绝。
7. 修改 GPC 行的 s16 最大值（和可选的最小值），修复对象哈希、目录摘要和两个数据区的校验和；再从头解析一遍、做全量完整性检查，并确认**除了这些字节以外没有任何字节变化**、其他时钟域的范围不变。
8. `--dry-run` 到这里为止，输出计划，不写任何东西。
9. 备份到 `%ProgramData%\nvtune\override\<UTC 时间>\`：`original.rom`（底稿）、`override.rom`（写入的镜像）、`nvapi-image.bin`（NvAPI 原始读出）、`restore.reg`（删除这两个值）、`manifest.json`。备份失败就停下，注册表不动（退出码 1，`kind: backup`）。
10. 先写标记，再写 `vbios`，每次写后 `RegFlushKey`；然后逐字节读回。写失败或读回不一致：删掉两个值，读回确认已删除，退出码 5；连删除都失败则退出码 6，并给出手动删除的命令。
11. 输出 `restart_required: true`。

### 4.3 `override verify`

- 标记里的 BootId 和当前 BootId 相同（取不到 BootId 时，用开机时间是否晚于写入时间判断）：说明还没重启，输出 `pending_restart`，什么都不做。
- 已重启：读 NVML P0 核心范围和 NvAPI 镜像。两项都对（范围等于目标，正在运行的镜像等于存进去的那份），输出 `active`。
- 任何一项不对：删除两个值，读回确认，退出码 5（`kind: override_not_applied`），并提示再重启一次 Windows 才能回到原厂镜像；删除失败则退出码 6。

### 4.4 撤回为什么只删除，不恢复

`set` 只在 `vbios`、`romOverride*`、标记都不存在时才写，所以原状态就是“这两个值不存在”，撤回只需删除，不需要读任何备份文件。`%ProgramData%` 下的子目录普通用户也可能写得进去，nvtune 不信任那里的文件，备份只给人看、给人手动用。`remove` 只删 sha256 和标记一致的 `vbios`；如果 `vbios` 被别的工具改过或没有标记，nvtune 拒绝删除，交给写入它的工具。

离线撤回的几条路（都不需要 NVIDIA 驱动）：
- `nvtune override remove --offline`（安全模式可用）；
- 双击备份目录里的 `restore.reg`；
- `reg delete "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0000" /v vbios /f`，标记同理；
- WinRE 里加载离线 SYSTEM hive 删除（注意离线 hive 里是 `ControlSet001`，不是 `CurrentControlSet`）。

### 4.5 和最初方案的差别

- 没有做 `--restart-gpu`：目标机是驱动默认模式（没有 `EnableGpuFirmware`），只能重启 Windows。
- 显存范围以后再加：`patchGpcRange` 之外，解析结果里已经有全部 9 行（GPC、XBAR、DRAM、SYS、VID……）的范围和偏移，加 DRAM 只需要同样的修改和校验流程。

## 4a. 目标机读出（0.3.0 第 9.1 节，2026-12-04）

`override dump` 在目标机上读到 458,240 字节（sha256 `71507fdf…4ed7`）。解析结果（本机用 0.3.1 离线解析读出文件）：

| 镜像 | 起止 | PCI ID | 说明 |
|---|---|---|---|
| legacy | 0x0 – 0xFA00 | 10DE:2B85 | BIT 在 0xDF0，令牌 'C' 指向时钟表 |
| EFI | 0xFA00 – 0x27A00 | 0000:0000 | PCIR 的 last 位置位，但 NPDE（版本 0x100）的 last 字节为 0，所以链继续，和 loader 的规则一致 |
| 签名数据 | 0x27A00 – 0x37400 | 10DE:2B80 | 对象目录在 0x27E5A，107 个对象，摘要正确 |
| 扩展数据（NPDS） | 0x37400 – 0xD5C00 | 10DE:2B80 | 声明 0x4F4 块（648,704 字节），读出只到 0x6FE00 |

- 时钟表在 0x59953（对象 3），GPC −1000..1000、XBAR −1000..1000、DRAM −1000..3000，与 NVML 一致。
- 读出里的 102 个对象哈希全部正确，目录摘要正确，legacy、EFI、签名数据三个镜像的校验和为 0。
- 读出在对象 0x36 中间结束（0x6FDA0 开始）；0x36、0x87、0x88、0x9E、0x54 五个对象（约 410 KB，到 0xD5A49）不在读出里。

结论：NvAPI 返回的是驱动保留的那部分镜像，不是整条链。`vbios` 值必须是整条链（Vix loader 也是这么要求的），所以底稿只能来自完整的 ROM 导出，nvtune 不会自己补齐缺的对象。0.3.1 的处理：
- `dump` / `status` 按“不完整读出”解析并报告（`chain.complete: false`、`integrity.partial: true`、`objects_not_in_readout`）。
- `set` 没有 `--rom` 时退出码 4，`kind: rom_required`。有 `--rom` 时，读出必须至少覆盖到签名数据镜像末尾和时钟表所在对象的末尾（目标机是 367,133 字节，读出有 458,240），并且和文件逐字节相同；文件还要通过全部完整性检查。因为读出里的对象目录带着每个对象的 SHA-384，文件里读出之外的对象也都和正在运行的卡绑定，只有对象之外的填充字节（目标机约 440 字节）和最后一个校验和字节没有绑定。输出的 `base_image.rom_check` 会列出这些数字。
- `verify` 同样按前缀比对：重启后驱动返回的如果还是不完整的拷贝，要求它是写入镜像的前缀，并覆盖签名数据和时钟表（其中包含修改过的字节、对象 3 的哈希和目录摘要）；NVML 范围仍然必须等于目标。
- 新增 `override inspect --rom FILE [--core-max-mhz N]`：只读，不加载驱动，不碰注册表，用来在 `set` 之前检查 ROM 文件、预览修改。

## 4b. 目标机实测（0.3.1，2026-12-04）

- 用 TechPowerUp 273696 的整片 ROM 做底稿（链在 0x38000，前 458,240 字节与驱动读出相同），`set --core-max-mhz 2000 --rom` 写入，重启 Windows。
- 重启后 `verify` 通过：NVML 所有 P 状态的核心范围都是 −1000..2000，显存不变；NvAPI 这次返回完整的 875,520 字节，就是写入的那份（驱动对 override 保留整条链，对卡上 ROM 只保留一部分）。
- 0.2.1 发现的 +1000 生效上限随之移走：+1200、+1500 的点偏移和 +1200 的全局偏移都按 base + offset 运行。
- **5090 / 617.42 / 驱动默认模式这个组合由此有了一次成功记录。** 升级驱动后要重新跑 `override status`。

## 5. 风险

- 5090 / 617.42 / 默认模式没有公开测试记录。可能的情况有三种：驱动不认这份 override（此时卡照常运行原厂 VBIOS，`verify` 会报告出来）、GPU 起不来（Code 43，按离线路径撤回）、或者正常生效。
- 驱动升级可能改掉或去掉这个机制，所以每次升级后都要跑 `override status`。
- 生效以后，+1000 以上的偏移会真的作用到频率上。稳定性和温度要自己扫；电压上限不变（REL、ALT、OV 都没动）。
- 如果 Windows 开着快速启动，“关机再开机”不会让改动生效或撤回，必须选“重启”。

## 6. 开工前在目标机上的只读确认（12-04 12:10 已完成）

结果：驱动键是 `...\0000`；没有 `vbios`、`romOverride*`、`EnableGpuFirmware`（驱动默认模式，mVolt+ 没在这台机器上存过 override）；快速启动关闭。正在运行的镜像大小未知，用 0.3.0 的 `override dump` 读出。

原始清单：

1. 驱动键里现在有哪些值：
   ```powershell
   reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\NNNN"
   ```
   重点看值名和类型，以及 `vbios` 的大小，不需要贴出内容。特别要看有没有 `vbios`、`romOverride*`、`EnableGpuFirmware`：mVolt+ 之前有没有在这台机器上存过 override。
2. 正在运行的镜像大小：NvAPI 读回的 `size`，或者 GPU-Z 导出 ROM 的大小。这决定 nvtune 能不能直接用 NvAPI 读到的镜像当底稿。
3. Windows 快速启动是否开着：
   ```powershell
   powercfg /a
   ```
   或者看注册表 `HiberbootEnabled`。
