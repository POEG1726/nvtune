# 核心偏移上限 BIOS override：机制调查（需求 03）

日期 2026-12-04。对应 调用方的需求 03。

**结论：暂停，不写写入代码，等用户决定。** 原因有两点（见第 4 节）：
1. 实现所需的注册表值名和数据格式在任何公开资料里都没有。mVolt+ 的二进制里也没有明文，只能靠反汇编 mVolt+ 才能拿到。
2. 写入的内容是 VBIOS 数据：要么是一份完整的 VBIOS 镜像，要么是 VBIOS 表的补丁。驱动在 GPU 初始化时加载它，代替卡上 ROM 里的值。

## 1. 调查方法

- **只做静态分析**：读 `mVolt+.exe` v0.50.13 文件里的字符串和导入表（SHA-256 `b92735bf3d9bf891392c1b3bf4626fbcbaf1d43f8e2bdf5c4436174a71841552`，和需求里的一致）。没有运行它，没有反汇编，也没有反编译。
- **mVolt+ 公开文档**：`github.com/b00nz/mVolt` 的 `docs/guide.md`，“BIOS override”一节。
- **NVIDIA open-gpu-kernel-modules** 的 `src/nvidia/interface/nvrm_registry.h`（main 分支，3837 行）。

## 2. 查到的事实

| 证据 | 来源 | 说明 |
|---|---|---|
| 导入 `SetupDiOpenDevRegKey`、`RegSetValueExW`、`RegDeleteValueW`、`RegFlushKey` | 导入表 | 打开设备的注册表键写值、删值。用 `SetupDiOpenDevRegKey` 打开的通常是驱动键 `HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\00xx`，nvlddmkm 启动时会读这个键 |
| 字符串 `\pnputil.exe` 和 `" /restart-device "` | 字符串 | “Restart GPU”就是 `pnputil /restart-device <实例 ID>`，让驱动重新初始化这块卡 |
| “Direct (default): stores only the changed limits. No BIOS file is needed.” | 字符串 | Direct 方式只存改动过的上下限 |
| “BIOS file: stores a complete BIOS copy with your limits.”，“Needs driver 616 or newer.” | 字符串 | BIOS file 方式存一份完整的 VBIOS 镜像，需要驱动 616 以上，说明这是驱动新增的加载镜像能力 |
| “Removes the saved BIOS copy. After a restart the GPU uses its own BIOS and original limits again.” | 字符串 | 撤回就是删掉存下的数据，再重启 GPU |
| “Allowed clock offset range declared by this BIOS before mVolt+ overrides” | 字符串 | 核心偏移的 ±1000 来自 VBIOS 表，override 改的就是这张表里的值 |
| “Registry override: absent / present”，并列显示的来源有 “VBIOS”、“Driver” | 字符串 | 状态页会区分某个值是来自 VBIOS、驱动，还是注册表 override |
| `--remove-bios-override`、`--recover-limits RECORD_ID` | 字符串 | 两个命令行恢复入口。删除成功后提示 “The BIOS override is removed. Restart Windows to complete removal.” |
| `ProgramData\mVolt+\NativeLimits\<64 位十六进制>`，导入 BCrypt 哈希函数 | 字符串和导入表 | 恢复记录的目录名是 64 个十六进制字符，大概率是 SHA-256。这只是 mVolt+ 自己的备份，删掉它不会撤销 override（文档原话） |
| 值名、数据格式 | 无 | 字符串里没有任何像注册表值名的明文（没有 `RM…`、`Rm…` 这类名字）。推测是编码后存放的 |
| `nvrm_registry.h` | NVIDIA 开源头文件 | 没有任何“加载 VBIOS 镜像”或“覆盖时钟偏移范围”的键。Windows 驱动的这个功能没有公开文档 |

## 3. 机制（推断，可信度中等）

- **改了什么**：在这块卡的驱动注册表键（Class `{4d36e968…}\00xx`）下写一个或几个值。Direct 方式的内容是“改过的上下限”，很可能是对 VBIOS 某张表的补丁；BIOS file 方式的内容是完整的 VBIOS 镜像。
- **什么时候生效**：nvlddmkm 初始化这块卡时读这些值，用它们代替 ROM 里的对应数据，再交给 GPU 上的固件（GSP/PMU）执行。所以要 Restart GPU 或重启 Windows 才生效。卡上的 EEPROM 不会被改写。
- **持久性**：值留在注册表里，每次重启都会生效，直到被删除。推断：用 DDU 之类的工具清理驱动会删掉 `00xx` 子键，也就顺带去掉 override；驱动升级是否保留这个子键不确定。
- **撤回**：删掉这些值，再重启 GPU。这条路不依赖 NVIDIA 驱动初始化：驱动起不来（Code 43）时，可以在安全模式或 WinRE 里用 `reg delete`，也可以挂载离线的 SYSTEM hive 来删。mVolt+ 的 `--remove-bios-override` 应该就是做这件事，它的提示是删完后重启 Windows。
- **风险**：
  - 数据格式写错、VBIOS 校验不过，或者表的位置理解错了：GPU 起不来（Code 43），只能用上面的离线方法撤回。
  - 补丁写错位置：可能误改电压、功耗或电流上限。需求明确禁止碰这些，可格式不明时无法保证不碰到。
  - 驱动版本变化：值名或格式可能跟着变，mVolt+ 自己也要求驱动 616 以上。
  - 生效的上限放宽以后，+1000 以上的偏移会真的生效，实际电压和频率怎么变、是否稳定，只能上机测。

## 4. 为什么暂停

1. **值名和格式拿不到。** 公开资料里没有；mVolt+ 文件里没有明文；NVIDIA 的开源头文件里也没有。剩下唯一的来源是反汇编 mVolt+，找出编码后的值名和数据结构。最初的 prompt 规定“mVolt+ 闭源，只能当功能规格参考，不能拷贝其代码”，mVolt+ 仓库里也没有授权反向工程的许可文件。照着反汇编结果重写一份数据格式和写入逻辑，等于把它的实现搬过来。这一步要不要做，应该由用户明确决定，不是我或 调用方能定的。
2. **写入内容是 VBIOS 数据。** 需求 03 说“如果查下来只能靠刷 VBIOS 或者改固件，就停下来”。这个机制不刷写 EEPROM，但 GPU 固件读到的 VBIOS 表会被换掉：BIOS file 方式换的是整份镜像，Direct 方式换的是表里的值。算不算“改固件”，需要用户来判断。

## 5. 可选方案

| 方案 | nvtune 做什么 | 用户做什么 | 评价 |
|---|---|---|---|
| A. 不做 | 不变，生效上限维持 +1000 | 无 | 最安全；+1420 这样的降压点做不到 |
| B. 用 mVolt+ 设一次（推荐） | 加一个只读的 `override status`：报告 NVML P0 核心范围和来源，与这张卡的原厂值（±1000）对比，判断有没有 override。nvtune 的点偏移范围本来就跟着 NVML 走，override 生效后自动放到 +2000，不用改代码 | 在 mVolt+ 界面里点一次 Clocks → Core max 2000 → Save → Restart GPU。override 会持久保存，只需做一次。撤回用 `mVolt+.exe --remove-bios-override`（命令行、管理员）或者在界面里点 | 只需手动操作一次；nvtune 不碰 VBIOS 数据；撤回走 mVolt+ 自己验证过的路径 |
| C. 授权反汇编 mVolt+，由 nvtune 自己写 | 实现 `override set/remove` | 明确授权反向工程，并接受上面的风险 | 不推荐：违反最初的约束，格式没有文档，一旦出错可能导致 GPU 起不来；驱动更新后可能失效 |

方案 B 里，`override status` 只能看到效果，也就是 NVML 范围变了没有，看不到注册表里具体的值，因为不知道值名。不过这已经足够判断 override 是否生效、是否已撤回。
