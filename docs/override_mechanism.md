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

## 4. nvtune 的实现方案（等确认后再写）

- `override status`（只读）：
  - 驱动键里有哪些值（`vbios` 的大小和 sha256，以及从中解析出的 GPC 范围；`romOverrideNN`；`EnableGpuFirmware`；nvtune 自己的标记）；
  - 正在运行的镜像的 GPC 范围和 sha256（经 NvAPI 读取），以及是否等于注册表里存的那份；
  - NVML P0 的核心范围；
  - 判定 override 来源：无、nvtune、mVolt+ 或其他工具。
- `override set --core-max-mhz N`（N ≤ 2000，`--core-min-mhz` 可选，必须 ≤ 0），步骤如下：
  1. 设备校验沿用现有规则：5090、子系统 176119DA、VBIOS 98.02.2E.00.B1、驱动 617.42。如果驱动键里已经有不是 nvtune 写的 `vbios` 或 `romOverride*`，**拒绝**，并提示先用 mVolt+ 撤回。
  2. 用 NvAPI 读正在运行的镜像。如果镜像链超出 1,024,000 字节，就要求用户用 `--rom FILE` 提供自己卡的 ROM（用 nvflash `--save` 或 GPU-Z 导出，这两种都是只读操作）；前 1,024,000 字节必须和读到的一致。
  3. 写之前对原镜像做全套完整性检查：所有对象的哈希、目录摘要、各镜像校验和。时钟表结构必须完全符合第 3 节，否则拒绝。
  4. 只改 GPC 行 +5（以及可选的 +3）这几个字节，然后修复哈希、摘要和校验和。再做一次全量校验，并确认除这些字节外**没有任何其他字节变化**；电压、功耗、风扇这些表连读都不读。
  5. 备份：原镜像、驱动键里相关值的原样（类型加数据），以及一份离线用的 `.reg` 撤回文件，存在 `%ProgramData%\nvtune\override\<时间>\`。
  6. 写 `vbios`，flush，读回逐字节比较。`EnableGpuFirmware` 不动。
  7. 输出 `restart_required`。重启以后用 `override verify` 检查两件事：NVML 范围是否等于目标值；NvAPI 读到的镜像是否等于存进去的那份。任一项不对，就自动执行 remove 并返回非 0；这时还需要再重启一次 Windows 才能完全回到原样。如果处在 GSP 模式，可以加 `--restart-gpu`，由 nvtune 调 `pnputil /restart-device` 并在同一进程里核对。
- `override remove`：按备份恢复驱动键（删掉 `vbios`，或恢复到之前的值），读回确认，提示重启 Windows。加 `--offline` 时完全不碰 NVML 和 NvAPI，只依赖注册表和备份文件，安全模式里也能用。另外还有 `.reg` 文件作为最后的退路。

## 5. 风险

- 5090 / 617.42 / 默认模式没有公开测试记录。可能的情况有三种：驱动不认这份 override（此时卡照常运行原厂 VBIOS，`verify` 会报告出来）、GPU 起不来（Code 43，按离线路径撤回）、或者正常生效。
- 驱动升级可能改掉或去掉这个机制，所以每次升级后都要跑 `override status`。
- 生效以后，+1000 以上的偏移会真的作用到频率上。稳定性和温度要自己扫；电压上限不变（REL、ALT、OV 都没动）。
- 如果 Windows 开着快速启动，“关机再开机”不会让改动生效或撤回，必须选“重启”。

## 6. 开工前需要在目标机上只读确认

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
