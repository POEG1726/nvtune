# nvtune

一个小而可审计的 RTX 5090 调参命令行工具，用来替代闭源的 mVolt+ 完成 `gpuctl` 脚本需要的那部分写入：功耗墙、核心/显存全局偏移、核心锁频、**核心逐点 V/F 曲线偏移**，（0.3.0 起）**核心偏移范围的 VBIOS override**，以及（0.4.0 起）**XBAR / SYS 时钟偏移**、（0.4.1 起）**core / xbar / sys 电压需求（vdemand，只降）和 MSVDD 时钟比例**。每次写入都会读回校验，不一致就撤回；所有输出都是一行 JSON。

- 版本 0.4.1。0.1.0 的只读命令（feedback_01）、0.2.0 的写入命令（feedback_02）和 0.2.1 的复查都已在目标机上空载跑通，结果见 interfaces.md §5 / §5a。0.3.1 的 override 已在目标机上生效（核心偏移范围 −1000..+2000，override_mechanism.md §4b）。0.4.0 的 XBAR / SYS 写入、reset-stock 和锁频下限 180 已在目标机上空载跑通（target_validation.md §10.5）。0.4.1 新开放的 vdemand 和比例写入只在模拟后端上测过。上机步骤见 [docs/target_validation.md](docs/target_validation.md)（override 见 §9，fabric 见 §10，0.4.1 见 §11）。
- 0.4.0 的改动（request_04）：新增 `fabric status / dump / set`，`apply` 增加 `fabric` 一节，`reset-stock` 把 XBAR / SYS 偏移归零，`status` 增加 `fabric` 一节。0.4.0 只写 XBAR / SYS 时钟偏移。
- 0.4.1 的改动：
  - 按目标机上的标定（target_validation.md §10.2，mVolt+ 每次只改一项，nvtune 只读对比原始块）固定了 vdemand 和 MSVDD 比例的字段，开放写入：core vdemand 在 ClkDomains 第 0 项 `+0x118`（绝对偏移 `0x23C`），xbar / sys vdemand 在第 1 / 3 项 `+0x11C`（`0x544` / `0xB4C`），单位 µV；比例在 PropRels 控制块 `0x68`，U16.16。详见 interfaces.md §7。
  - `reset-stock` 也把 vdemand 归零、把比例恢复成驱动默认值；`status` 的 `fabric` 一节增加 vdemand 和比例。
  - 修正 0.4.0 在目标机上发现的问题：同一个请求里有曲线又有显存偏移时，显存偏移的写入会把核心曲线的逐点偏移全部冲掉（驱动行为），导致最后复查失败、整体撤回。0.4.1 写显存偏移时会先记下曲线，写完把被改动的点写回去（安全规则第 6 条）。
- 0.3.0 的改动（request_03）：新增 `override dump / status / set / verify / remove`，把核心偏移范围（例如 +2000）写进驱动读取的 VBIOS override。机制、格式和设计见 [docs/override_mechanism.md](docs/override_mechanism.md)。其他命令的行为不变。
- 0.3.1 的改动（override 9.1 的结果）：目标机上 NvAPI 返回的是驱动自己的那份拷贝，只有镜像链的前 458,240 / 875,520 字节，缺最后 5 个固件对象。0.3.1 能解析这种不完整的读出（报告 GPC 范围和已有部分的完整性），`set` 改为要求用 `--rom` 提供完整 ROM，并用读出的前缀加对象哈希核对这份文件；新增只读的 `override inspect --rom FILE`。
- 0.2.0 的改动（根据 feedback_01）：叠加分析加 15 MHz 容差和 `global_is_per_point` 判定；新增按电压区段写曲线（自动抬高区段以上的点保持单调）；同一请求里不能既改全局核心偏移又改曲线；多步请求最后统一复查（`final_check`）。
- 0.2.1 的改动（根据 feedback_02）：曲线写入后还要比较生效频率，驱动存下了但没生效的偏移（实测超过 +1000 MHz 的点）会被撤回，退出码 5；`curve get` 单独列出被截断的点；`status` 和叠加判定说明 NVML 全局读数只是“最近一次全局写入”，不跟随曲线。
- 用到的每个驱动接口、私有函数 ID、结构体布局和出处，以及尚未确认的事项：[docs/interfaces.md](docs/interfaces.md)。
- 单元测试输出：[docs/unit_test_output.txt](docs/unit_test_output.txt)。

## 范围

| 功能 | 读 | 写 | 接口 |
|---|---|---|---|
| 设备信息（名称、PCI ID、VBIOS、驱动版本） | ✓ | | NVML |
| 功耗墙（百分比或 mW，含默认值和范围） | ✓ | ✓ | NVML |
| 核心 / 显存全局偏移（按 P-state，含范围） | ✓ | ✓ | NVML `Get/SetClockOffsets` |
| 核心锁频（min, max）/ 释放 | ✓（NVAPI 锁表） | ✓ | NVML |
| 核心逐点 V/F 曲线 | ✓ | ✓ | NVAPI 私有 `ClockClientClkVfPoints*` |
| 实时状态（P-state、频率、电压、功耗、温度、降频原因） | ✓ | | NVML + NVAPI |
| 一键恢复原厂 | | ✓ | 以上各项 |

**不做**：电压边界（REL/ALT/OP/OV/VMIN）、OCP、XOC、风扇、VBIOS、BIOS override、XBAR/SYS/Video 时钟、任何写固件或注册表的操作、联网、GUI。代码里这些功能**连写入路径都没有**，可写的驱动调用一共只有 5 个，清单见 interfaces.md 第 4 节。程序不发任何网络请求。

## 编译

选用 **MSVC**（Visual Studio 2022，x64）+ CMake + Ninja。CRT 静态链接（`/MT`），生成的 `nvtune.exe` 只依赖 `KERNEL32.dll` 和 `ADVAPI32.dll`，不需要安装 VC++ 运行库。`nvml.dll` 和 `nvapi64.dll` 在运行时从 `System32` 加载，不需要 NVIDIA 的 SDK 或 CUDA Toolkit。

需要：
- Visual Studio 2022（或 Build Tools），勾选“使用 C++ 的桌面开发”（含 Windows SDK）
- CMake ≥ 3.20 和 Ninja（VS 自带的也可以；也可以 `pip install cmake ninja`）

一键编译并跑测试：

```powershell
.\build.bat
```

或者在 “x64 Native Tools Command Prompt for VS 2022” 里手动执行：

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

产物：`build\nvtune.exe`（程序）、`build\nvtune_tests.exe`（单元测试，只用模拟后端）。编译选项：`/W4 /WX /permissive- /sdl /guard:cf`，链接 `/CETCOMPAT /DYNAMICBASE /NXCOMPAT`。

本仓库附带的 [bin/nvtune.exe](bin/nvtune.exe) 是用 MSVC 19.44（VS 2022 17.14）按上面的步骤编译的 Release 版。

## 用法

```
nvtune [--gpu INDEX|BUS_ID] [--dry-run] [--mock] <命令>

nvtune list                                   # 列出所有 NVIDIA GPU（只读，不受 2B85 限制）
nvtune status                                 # 设备、范围、当前设置、实时读数
nvtune curve get                              # 全部曲线点 + 叠加分析
nvtune curve set --point V_UV=OFFSET_KHZ[,...] [--index I=OFFSET_KHZ[,...]] [--allow-nonmonotonic]
nvtune curve set --from-uv V1 --to-uv V2 --offset-khz X [--no-raise-above]   # 区段写入
nvtune curve reset                            # 所有可编辑点偏移清零
nvtune offset [--core MHZ] [--mem MHZ | --mem-nvml MHZ] [--pstate N]
nvtune lock --core MIN,MAX | --release
nvtune power --percent P | --mw MW | --default
nvtune reset-stock --power-percent P | --power-mw MW | --power-default
nvtune apply FILE.json

nvtune override dump [--out FILE]             # 读出正在运行的 VBIOS（只读），报告 GPC 范围和完整性并存盘
nvtune override inspect --rom FILE [--core-max-mhz N]   # 检查一份 ROM 文件并预览修改（只读，不加载驱动，不碰注册表）
nvtune override status [--offline]            # 注册表里的 override、正在运行的镜像、NVML 范围（只读）
nvtune override set --core-max-mhz N [--core-min-mhz M] [--rom FILE] [--dry-run]   # N ≤ 2000；重启 Windows 后生效
nvtune override verify                        # 重启后核对；不对就自动撤回
nvtune override remove [--offline] [--instance ID] [--dry-run]   # --offline 不需要 NVIDIA 驱动

nvtune fabric status                          # XBAR/SYS 偏移和范围、vdemand、比例、各项原始字段、实测 GPC/XBAR/SYS 频率（只读）
nvtune fabric dump [--out DIR]                # 把 ClkDomains / PropRels 的原始数据块存盘，列出非零字（只读）
nvtune fabric set [--xbar-mhz N] [--sys-mhz N]
                  [--core-vdemand-mv MV] [--xbar-vdemand-mv MV] [--sys-vdemand-mv MV]   # -300..0，只降
                  [--msvdd-clock-ratio R]     # 0.5..1.3，原厂 0.8999
                  [--dry-run]
```

全局选项：

| 选项 | 说明 |
|---|---|
| `--dry-run` | 读当前值、做全部校验，输出每一步的 `before` / `target`，**不写**（`writes_performed: 0`）。不需要管理员权限 |
| `--gpu SEL` | 按 NVML 序号（`0`）或总线号（`01:00.0` 或完整的 `00000000:01:00.0`）选卡。有多张 NVIDIA 卡时**必须**指定 |
| `--allow-unsupported-device` | 允许操作 `10DE:2B85` 以外的卡（默认拒绝，读写都拒绝） |
| `--point-range-khz MIN,MAX` | 覆盖默认的点偏移范围（默认取 NVML P0 核心偏移范围，因为驱动不报告逐点范围）。只用于在目标机上探测范围。注意：超过 ±1000 MHz 的值驱动会存下，但**不会生效**（617.42 实测生效封在 +1000），nvtune 会给出警告，写入后因生效频率不符而撤回（退出码 5） |
| `--mock` | 使用内存模拟后端（不加载任何驱动库），输出里 `backend` 为 `"mock"` |

单位：
- 曲线点用电压 **µV** 选择（必须和 `curve get` 里某个可编辑点的 `voltage_uv` 完全相等），或用 `--index` 按序号选择；偏移单位是 **kHz**。
- 区段写入：`--from-uv V1 --to-uv V2 --offset-khz X` 把电压在 [V1, V2]（含两端）内的每个可编辑点都设为 X。区段以上的点如果按“基准 + 偏移”预测会低于前面的最高频率，就自动抬到这个频率（只抬不降，列在输出的 `curve_auto_raised` 里，同时给一条警告）；区段以下的点不动。加 `--no-raise-above` 关闭自动抬高（这时不单调的请求会被拒绝）。可以和 `--point` / `--index` 一起用，但同一个点不能既被点名又落在区段里。
- **点偏移是绝对值**，不是在当前值上累加。目标机上全局核心偏移就是逐点偏移（interfaces.md §5），在全局 +850 的状态下写区段 +120 MHz，区段内的点会降到 +120。
- `--core` 是 MHz。`--mem` 用 **mVolt+ / Afterburner 刻度**（NVML 值的一半）；`--mem-nvml` 直接用 NVML 刻度。
- 功耗墙百分比以驱动报告的**默认功耗墙**为 100 %。

### 安全规则（代码里强制执行）

1. **先校验，再写**：所有值按驱动读到的允许范围校验，超范围直接拒绝，不截断。一个请求里只要有一项不合格，就一项都不写（退出码 4）。
2. **单调性**：写曲线前，按电压排序检查“写入后的频率不随电压升高而下降”（基准频率 + 新偏移）。涉及本次改动的违例会被拒绝，除非加 `--allow-nonmonotonic`。曲线里原本就有、且与本次改动无关的违例只给警告。注意：单独抬高曲线中间的一个点通常会违反单调性，用区段写入（自动抬高上方的点）或整段平移。
3. **读回校验**：每一步写完立即读回比对。曲线除了比较控制块里的偏移，还比较这次写过的点的生效频率（`freq − base` 与偏移相差须小于 15 MHz）。驱动存下了但没生效的点列在 `readback.clamped_points`，按读回不一致处理。驱动不支持读回的项目（锁表不可读时的锁频）标为 `verified: false` 并给出警告。
4. **整体撤回**：某一步写入失败或读回不一致时，把这一步和之前所有步骤按相反顺序恢复到写入前读到的值，并再读回确认。撤回成功时退出码为 5（读回不一致）或 7（驱动调用失败）；撤回本身失败时退出码为 **6**，此时显卡状态**不是**原样。
5. **写入顺序**：功耗墙 → 设新的锁频 → 曲线 → 全局偏移（核心在显存之前）→ XBAR / SYS 偏移和 vdemand（同一个 ClkDomains 块，一次写入）→ MSVDD 比例 → 释放锁频。这样一来，新的频率上限总是在曲线和偏移改变之前就设好，锁频的释放则放在最后。
6. **全局核心偏移和曲线不同时写**：目标机上两者是同一份数据，后写的会覆盖先写的，所以同一个请求里同时出现核心偏移和曲线改动会被拒绝（退出码 4）。唯一例外是两者都归 0（`reset-stock`）。显存偏移可以和曲线同时写，但目标机上（0.4.0 实测）显存偏移的写入会连带把逐点偏移按全局核心偏移重写一遍；所以 0.4.1 写显存偏移前先读下曲线，写完把变了的点写回去，再核对曲线和写入前一致（读回里的 `curve_points_restored` 是写回的点数）。撤回显存偏移时同样处理。
7. **最后复查**：多步请求全部写完后，把每一步再读回一次（输出里的 `final_check`）。某一步的结果被后面的步骤改掉时，整个请求撤回，退出码 5。
8. **权限**：写命令在非管理员进程里一律拒绝（退出码 3），程序不会自己提权。
9. **设备**：默认只操作 `10DE:2B85`；有多张卡时必须用 `--gpu`。
10. **DLL 加载**：只从 `System32` 加载 `nvml.dll` 和 `nvapi64.dll`（找不到 nvml.dll 时，回退到 NVSMI 目录下的完整路径）。

### VBIOS override（核心偏移范围）

NVML 报告的核心偏移范围（目标机上是 −1000..+1000 MHz）来自 VBIOS 里的时钟偏移表。驱动启动时如果在显卡驱动键里找到 REG_BINARY 值 `vbios`，就用它代替卡上的 ROM。`override set` 读出正在运行的镜像，只改 GPC 行的上下限，修复所有哈希和校验和，写进这个值。**不刷 EEPROM，不改驱动文件，不碰电压、功耗、电流、风扇。**

典型流程（管理员 PowerShell）：

```
nvtune override dump                                   # 只读：看镜像能不能解析、GPC 范围、完整性
nvtune override inspect --rom card.rom --core-max-mhz 2000   # 只读：检查 ROM 文件、预览修改
nvtune override set --core-max-mhz 2000 --rom card.rom --dry-run   # 只读：和正在运行的镜像核对，看会改哪些字节、写哪些值
nvtune override set --core-max-mhz 2000 --rom card.rom # 备份 + 写注册表；输出 restart_required
# 重启 Windows（开着快速启动时要选“重启”，不能“关机再开”）
nvtune override verify                                 # NVML 范围 = 目标且驱动在跑这份镜像 → active；否则自动删除，退出码 5
nvtune override remove                                 # 撤回；再重启一次 Windows 生效
```

- override 必须是完整的镜像链。NvAPI 读出完整时可以直接用它做底稿；读出不完整（目标机就是这样）时要用 `--rom` 提供这张卡的完整 ROM 导出（GPU-Z “Save BIOS” 或 `nvflash --save`）。nvtune 要求读出的前缀（至少覆盖签名数据镜像和时钟表所在的对象）和文件逐字节相同，文件本身要通过全部完整性检查：读出里的对象目录记录着每个对象的 SHA-384，所以文件里每个对象都和正在运行的卡绑定。
- `set` 只在 10DE:2B85 / 子系统 176119DA / VBIOS 98.02.2E.00.B1 / 驱动 617.42 上执行，驱动键里已有 `vbios`、`romOverride*`、nvtune 标记或 `EnableGpuFirmware` 时拒绝。
- 写入的只有 `vbios` 和 nvtune 自己的标记 `NvtuneVbiosOverride`；写前备份到 `%ProgramData%\nvtune\override\<时间>\`（含 `restore.reg`），写后逐字节读回。
- 显卡起不来（Code 43）时：进安全模式运行 `nvtune override remove --offline`，或双击备份里的 `restore.reg`，或 `reg delete`（命令在 `set` 的输出里），然后重启。
- `remove` 只删除 nvtune 自己写的、sha256 与标记一致的 `vbios`；别的工具写的不动。
- 超过 +1000 MHz 的偏移能否真正生效，要以 override 生效后的实测为准；0.2.1 的生效频率校验仍然有效，没生效的写入照样撤回。

### 输出

每条命令只向 stdout 写一行 JSON，不写其他内容。

成功时：

```json
{"ok":true,"tool":"nvtune","version":"0.3.0","command":"curve set","backend":"nvml+nvapi","device":{...},
 "dry_run":false,"steps":[{"name":"curve","before":[...],"target":[...],"readback":"...","verified":true,"status":"applied"}],
 "writes_performed":1,"warnings":[]}
```

失败时（退出码非 0）：

```json
{"ok":false,"tool":"nvtune","version":"0.3.0","command":"offset",
 "error":{"kind":"validation","message":"...","exit_code":4,"detail":{"problems":["..."]}}}
```

`error.kind` 的取值：`usage`、`permission`、`validation`、`readback_mismatch`、`write_failed`、`rollback_failed`、`driver`、`device`、`internal`。写入失败时，`error.detail` 里有每一步的记录（`steps`）和撤回结果（`rollback.ok`、`rollback.steps`）。

| 退出码 | 含义 |
|---|---|
| 0 | 成功 |
| 1 | 内部错误 |
| 2 | 命令行或 apply 文件有误 |
| 3 | 权限不足（需要管理员） |
| 4 | 校验拒绝，**没有写入任何东西** |
| 5 | 读回不一致，已全部撤回 |
| 6 | **撤回失败，状态不是原样** |
| 7 | 驱动库缺失或驱动调用失败（写入时失败的话已撤回） |
| 8 | 选卡问题（没有卡、多卡未指定、不是 5090） |

`curve get` 的每个点：`index`、`voltage_uv`、`base_freq_khz`（原厂频率，需要驱动支持 Status V3）、`offset_khz`（点偏移）、`freq_khz`（生效频率）、`editable`，以及 V3 的原始字段。`analysis.stacking` 用来回答“点偏移和全局偏移是否叠加”：`residual_khz = freq − base − 点偏移`。生效频率在 Blackwell 上按 15 MHz 一档取整，所以比较时容差是严格小于 15 MHz（`residual_tolerance_khz`）。`verdict` 取值：`global_is_per_point`（每个点的偏移都等于 NVML 全局读数，且 freq ≈ base + 点偏移：两者是同一份数据，目标机就是这种情况）、`additive`（residual ≈ 全局偏移：两层叠加）、`point_only`（residual ≈ 0，但点偏移不等于全局读数）、`global_zero`、`global_unknown`、`mixed`。`interpretation` 是对应的文字说明。

生效频率不等于 base + 点偏移（也不等于 base + 点偏移 + 全局偏移）的点会被标为 `clamped: true`，汇总在 `stacking.points_clamped` / `clamped_points`，并给出实际生效的 `effective_offset_khz`。verdict 只用没被截断的点判断。`global_reading_matches_points` 表示 NVML 全局读数是否等于每个点的偏移。在 617.42 上，NVML 读数是“最近一次全局写入的值”，曲线写入不会更新它，所以 `curve reset` 之后它仍可能读 100；这时 verdict 是 `point_only`，不是 `global_is_per_point`。`status` 里的 `offsets.core_note` 也有同样的说明，`curve.offset_khz_min/max` 才是当前曲线的实际偏移。

### apply 文件格式

```json
{
  "nvtune_apply": 1,
  "comment": "可选，任意文字",
  "power":   { "percent": 95 },
  "offsets": { "mem_mhz": 500, "pstate": 0 },
  "lock":    { "min_mhz": 1500, "max_mhz": 2700 },
  "curve": {
    "reset_others": false,
    "allow_nonmonotonic": false,
    "raise_above": true,
    "points": [
      { "voltage_uv": 1240000, "offset_khz": 75000 }
    ],
    "ranges": [
      { "from_uv": 850000, "to_uv": 900000, "offset_khz": 60000 }
    ]
  }
}
```

- `nvtune_apply: 1` 必须有。各节都可以省略，但至少要有一节。**未知的键一律报错**，防止拼写错误被静默忽略。
- `power`：`percent`、`mw`、`default: true` 三选一。
- `offsets`：`core_mhz`、`mem_mhz`（mVolt+ 刻度）、`mem_nvml_mhz`（NVML 刻度；不能和 `mem_mhz` 同时出现）、`pstate`（默认 0）。`core_mhz` 不能和 `curve` 出现在同一个文件里（都归 0 的情况除外），见安全规则第 6 条。
- `lock`：`{min_mhz, max_mhz}` 或字符串 `"release"`。`min_mhz` 不能低于 `status.lock.range.min_mhz`（目标机 180）。
- `fabric`：`xbar_mhz`、`sys_mhz`（整数 MHz）；`core_vdemand_mv`、`xbar_vdemand_mv`、`sys_vdemand_mv`（整数 mV，−300..0）；`msvdd_clock_ratio`（数字，0.5..1.3）。示例：[examples/apply_fabric_example.json](examples/apply_fabric_example.json)。
- `curve.points[]`：每项 `voltage_uv` 和 `index` 二选一，外加 `offset_khz`。
- `curve.ranges[]`：每项 `from_uv`、`to_uv`、`offset_khz` 都必须有，含义同命令行的区段写入。`raise_above`（默认 `true`，只能和 `ranges` 一起出现）控制是否自动抬高区段以上的点。
- `reset_others: true` 表示没列出的可编辑点全部归零（即整条曲线由这份文件完整描述）；自动抬高在归零之前计算，所以被抬高的点不会被归零。
- 整个文件是一个事务：先整体校验，再按上面的顺序写入；任何一步失败，就撤回已经写入的全部项目。

示例：[examples/apply_example.json](examples/apply_example.json)、[examples/apply_range_example.json](examples/apply_range_example.json)（数值只是占位）。

### Fabric（XBAR / SYS 偏移、vdemand、MSVDD 比例）

- XBAR / SYS 偏移和 vdemand 都在 NVAPI 私有的 ClkDomains 控制块里（`0xF58938F5` 读、`0xD14B69CF` 写，版本字 `0x000261A4`）。第 0 项是 GPC，第 1 项是 XBAR，第 3 项是 SYS。

  | 设置 | 字段 | 绝对偏移 | 单位 |
  |---|---|---|---|
  | XBAR 偏移 | 第 1 项 `+0x114` | `0x53C` | kHz |
  | SYS 偏移 | 第 3 项 `+0x114` | `0xB44` | kHz |
  | core vdemand | 第 0 项 `+0x118`（NVVDD 轨） | `0x23C` | µV |
  | xbar vdemand | 第 1 项 `+0x11C`（MSVDD 轨） | `0x544` | µV |
  | sys vdemand | 第 3 项 `+0x11C`（MSVDD 轨） | `0xB4C` | µV |

  注意 core 用的是 `+0x118`，不是 `+0x11C`。每一行都由目标机标定确认（interfaces.md §7.2）。
- MSVDD 时钟比例是 PropRels 控制块（`0xCBFF71D0` 读、`0xEF3D20EA` 写，版本字 `0x0001075C`）`0x68` 处的 U16.16 数（GPC→XBAR 关系 0 的比例）。驱动默认值取自 PropRels 信息块（只读）第 0 条记录的 `0x8F0`，目标机是 `0xE660`。请求值与默认值相差不到 0.00005 时写默认值本身，所以 `0.8999` 写的是 `0xE660`（与 mVolt+ 一致）；其他值写 `round(R × 65536)`，例如 0.85 → 55706。
- 写之前检查：ClkDomains 的版本字和这几项开头的标记 `0x0F`；正在运行的 VBIOS 时钟表里 XBAR 在第 1 行、SYS 在第 3 行；PropRels 两个块的版本字、信息块第 0 条记录是 GPC(0)→XBAR(1) 双向、默认比例在 0.5..1.3、控制块关系 0 的开头是 0。不对就拒绝，一个字节也不写。
- 允许范围：XBAR / SYS 偏移取自正在运行的 VBIOS 时钟表（目标机 −1000..+1000 MHz；读不到 VBIOS 时用原厂表的 −1000..+1000，并给出警告）；vdemand −300..0 mV（只允许降）；比例 0.5..1.3。
- 写法：读出整块，只改要改的字，整块写回，再读回。读回时这些字必须等于目标，**块里其他任何字都不能变**，另外两个 fabric 块和核心曲线的点偏移也不能变，否则撤回，退出码 5。撤回时把整块写回写入前的样子（被连带改动的另一个块也一起写回）。
- ClkDomains 的几项（偏移和 vdemand）是一步 `fabric_clocks`，比例是另一步 `fabric_ratio`。
- 输出里的 `readback.measured` 是 `CLK_MEASURE`（`0x527FC458`）读到的实际 GPC / XBAR / SYS 频率，只作参考（空载时 XBAR 不一定变）。

锁频下限：`lock` 的 `min_mhz` 不能写 0（允许范围的下限是驱动报告的最低 P-state 频率，目标机是 180 MHz，见 `status.lock.range.min_mhz`），超范围照例拒绝、不截断。要“只限上限、空闲照样降频”，写 `min_mhz: 180`。目标机上已验证：`lock --core 180,2722` 之后空载照样降到 P8 / 180 MHz / 0.80 V（target_validation.md §10.4）。

### reset-stock

依次执行：功耗墙回到指定值（`--power-percent` / `--power-mw` / `--power-default`）→ 所有可编辑曲线点偏移清零 → P0 的核心和显存偏移清零（其他 P-state 中读出非零的也清零）→ XBAR / SYS 偏移和三个 vdemand 归零（读出非零时才写）→ MSVDD 比例恢复成驱动默认值（与默认值不同时才写）→ 释放锁频。同样是一个事务。ClkDomains 或 PropRels 读不出、布局不认识时跳过那一块，写进 `reset_notes`。nvtune 不拥有的另外三个电压字段（第 0 项 `+0x11C`、第 1 / 3 项 `+0x118`）读出非零时只在 `reset_notes` 里提示，不改。

注意：Afterburner 走的写入路径 NVML 读不到（见 interfaces.md §6 第 6 条），`reset-stock` 也清不掉。是否真的回到原厂，以读回加实测频率为准，必要时重启驱动。

## 代码结构

```
src/core/backend.h      硬件后端接口（唯一能接触驱动的入口）
src/core/core.cpp       选卡、范围校验、单调性检查、写入-读回-撤回的事务执行器、status / curve 报告
src/core/app.cpp        命令行解析和命令分发（与平台无关，单元测试直接驱动它）
src/core/json.cpp       极简 JSON 解析/输出（不引入第三方库）
src/core/vbios.cpp      GB20x VBIOS 解析、完整性检查、GPC 范围修改（纯字节操作）
src/core/hash.cpp       SHA-256 / SHA-384（FIPS 180-4）
src/core/override.cpp   override 命令逻辑；系统接口见 override_host.h
src/core/fabric.cpp     XBAR / SYS：ClkDomains 布局检查、范围、写入步骤、status / dump
src/mock/               模拟后端（模拟一张 5090，可注入各种故障）、合成 VBIOS、内存版注册表（--mock 不碰真实注册表）
src/win/nvml_min.h      用到的 NVML 声明（带出处）
src/win/nvapi_private.h NVAPI 函数 ID 和私有结构体（每项都注明出处，用 static_assert 校验布局）
src/win/real_backend.cpp 真实后端
src/win/override_host_win.cpp  SetupAPI + 驱动键注册表 + 备份文件
src/main.cpp            入口：UTF-16 参数转 UTF-8，输出一行 JSON
tests/test_main.cpp     单元测试（92 项）
```

## 单元测试覆盖

全部用模拟后端，不碰显卡：范围校验（功耗、全局偏移、显存刻度、锁频、点偏移、点选择）、单调性（拒绝、放行、整体平移）、区段写入（自动抬高、关闭抬高、超范围、无点、重叠、抬高超限）、叠加判定（容差、`global_is_per_point`、截断点单独列出、NVML 读数过时）、曲线写入后的生效频率校验（存下但不生效时撤回）、全局核心偏移与曲线同请求被拒、多步请求的最后复查、读回不一致时撤回（曲线、功耗、锁频、多步 apply 按逆序全部恢复、写入失败、撤回本身失败）、dry-run 不写（所有写命令）、无管理员权限时拒绝写、多卡与非 5090 的处理、reset-stock、apply 文件的严格解析、命令行错误。override：SHA 标准向量；合成 GB20x 镜像的解析、完整性（篡改检测）、GPC 修改（只改声明过的字节、可逆）、未知布局拒绝；`dump`；`set` 的各种拒绝（已有 override、GSP 模式、设备不符、无权限、范围、NVML 与镜像不符、镜像不完整、找不到适配器）都不写注册表；dry-run；写失败和读回不一致时撤回；备份失败不写；重启前后的 `verify`（未重启不动、生效、NVML 不对或镜像不对时撤回、撤回失败退出码 6）；`remove`（离线不加载驱动、按实例选择、拒删别人的值、清理残留标记、幂等）；NvAPI 读出不完整（在最后一个镜像中间结束，或填满缓冲区）时能解析、`set` 要求 `--rom` 并做前缀比对，前缀太短时拒绝；`inspect` 只读。fabric：布局识别（版本字、标记）、范围来自 VBIOS 时钟表或回退值、XBAR / SYS 写入和读回、驱动截断时撤回、块里别的字被改或核心曲线被改时撤回、写入失败、dry-run 和权限、vdemand 写到标定的字段（`0x23C` / `0x544` / `0xB4C`，其他电压字段不动）、vdemand 只降和范围、vdemand 被驱动截断时撤回、比例写入（0.85 → 55706，0.8999 → `0xE660`，0.9 → 58982）、比例的范围和布局检查、比例被截断 / 连带改动 ClkDomains / 改动块里别的字 / 写入失败时撤回、apply 里的 `fabric` 节（后面的步骤失败时一起撤回）、reset-stock 归零 vdemand 并恢复比例、读不出时跳过、`fabric dump` 只读存盘。显存偏移连带重写曲线时（模拟目标机 0.4.0 的行为）曲线被写回、撤回后曲线回到原样。设置环境变量 `NVTUNE_REAL_ROM` 指向一份读出文件时，还会解析这份真实读出（目标机 9.1 的读出可以解析：GPC −1000..1000，已有部分完整性一致）。

## 许可证

GPL-3.0，全文见 [LICENSE](LICENSE)。参考过的第三方资料和各自的许可证列在 [docs/interfaces.md](docs/interfaces.md) 和 [docs/override_mechanism.md](docs/override_mechanism.md)；nvtune 只采用其中记录的接口和格式事实，代码是自己写的。

## 提交历史

v0.4.1 及之前的提交是按开发会话的记录逐步回放重建的：每个提交的文件树和当时交付的源码一致，提交时间是交付的时间。当时每次构建生成的 `docs/unit_test_output.txt` 没有留下，只有最新一份。
