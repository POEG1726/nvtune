# nvtune

一个小而可审计的 RTX 5090 调参命令行工具，用来替代闭源的 mVolt+ 完成 `gpuctl` 脚本需要的那部分写入：功耗墙、核心/显存全局偏移、核心锁频、**核心逐点 V/F 曲线偏移**。每次写入都会读回校验，不一致就撤回；所有输出都是一行 JSON。

- 版本 0.1.0（第一期）。只在模拟后端上测试过，**还没有上过目标机**。上机步骤见 [docs/target_validation.md](docs/target_validation.md)。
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
nvtune curve reset                            # 所有可编辑点偏移清零
nvtune offset [--core MHZ] [--mem MHZ | --mem-nvml MHZ] [--pstate N]
nvtune lock --core MIN,MAX | --release
nvtune power --percent P | --mw MW | --default
nvtune reset-stock --power-percent P | --power-mw MW | --power-default
nvtune apply FILE.json
```

全局选项：

| 选项 | 说明 |
|---|---|
| `--dry-run` | 读当前值、做全部校验，输出每一步的 `before` / `target`，**不写**（`writes_performed: 0`）。不需要管理员权限 |
| `--gpu SEL` | 按 NVML 序号（`0`）或总线号（`01:00.0` 或完整的 `00000000:01:00.0`）选卡。有多张 NVIDIA 卡时**必须**指定 |
| `--allow-unsupported-device` | 允许操作 `10DE:2B85` 以外的卡（默认拒绝，读写都拒绝） |
| `--point-range-khz MIN,MAX` | 覆盖默认的点偏移范围（默认取 NVML P0 核心偏移范围，因为驱动不报告逐点范围）。只用于在目标机上探测范围 |
| `--mock` | 使用内存模拟后端（不加载任何驱动库），输出里 `backend` 为 `"mock"` |

单位：
- 曲线点用电压 **µV** 选择（必须和 `curve get` 里某个可编辑点的 `voltage_uv` 完全相等），或用 `--index` 按序号选择；偏移单位是 **kHz**。
- `--core` 是 MHz。`--mem` 用 **mVolt+ / Afterburner 刻度**（NVML 值的一半）；`--mem-nvml` 直接用 NVML 刻度。
- 功耗墙百分比以驱动报告的**默认功耗墙**为 100 %。

### 安全规则（代码里强制执行）

1. **先校验，再写**：所有值按驱动读到的允许范围校验，超范围直接拒绝，不截断。一个请求里只要有一项不合格，就一项都不写（退出码 4）。
2. **单调性**：写曲线前，按电压排序检查“写入后的频率不随电压升高而下降”（基准频率 + 新偏移）。涉及本次改动的违例会被拒绝，除非加 `--allow-nonmonotonic`。曲线里原本就有、且与本次改动无关的违例只给警告。注意：单独抬高曲线中间的一个点通常会违反单调性，要整段平移（见 target_validation.md 3.1）。
3. **读回校验**：每一步写完立即读回比对。驱动不支持读回的项目（锁表不可读时的锁频）标为 `verified: false` 并给出警告。
4. **整体撤回**：某一步写入失败或读回不一致时，把这一步和之前所有步骤按相反顺序恢复到写入前读到的值，并再读回确认。撤回成功时退出码为 5（读回不一致）或 7（驱动调用失败）；撤回本身失败时退出码为 **6**，此时显卡状态**不是**原样。
5. **写入顺序**：功耗墙 → 设新的锁频 → 曲线 → 全局偏移 → 释放锁频。这样一来，新的频率上限总是在曲线和偏移改变之前就设好，锁频的释放则放在最后。
6. **权限**：写命令在非管理员进程里一律拒绝（退出码 3），程序不会自己提权。
7. **设备**：默认只操作 `10DE:2B85`；有多张卡时必须用 `--gpu`。
8. **DLL 加载**：只从 `System32` 加载 `nvml.dll` 和 `nvapi64.dll`（找不到 nvml.dll 时，回退到 NVSMI 目录下的完整路径）。

### 输出

每条命令只向 stdout 写一行 JSON，不写其他内容。

成功时：

```json
{"ok":true,"tool":"nvtune","version":"0.1.0","command":"curve set","backend":"nvml+nvapi","device":{...},
 "dry_run":false,"steps":[{"name":"curve","before":[...],"target":[...],"readback":"...","verified":true,"status":"applied"}],
 "writes_performed":1,"warnings":[]}
```

失败时（退出码非 0）：

```json
{"ok":false,"tool":"nvtune","version":"0.1.0","command":"offset",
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

`curve get` 的每个点：`index`、`voltage_uv`、`base_freq_khz`（原厂频率，需要驱动支持 Status V3）、`offset_khz`（点偏移）、`freq_khz`（生效频率）、`editable`，以及 V3 的原始字段。`analysis.stacking` 用来回答“点偏移和全局偏移是否叠加”：`residual_khz = freq − base − 点偏移`，在叠加时应等于全局偏移。

### apply 文件格式

```json
{
  "nvtune_apply": 1,
  "comment": "可选，任意文字",
  "power":   { "percent": 95 },
  "offsets": { "core_mhz": 0, "mem_mhz": 500, "pstate": 0 },
  "lock":    { "min_mhz": 1500, "max_mhz": 2700 },
  "curve": {
    "reset_others": false,
    "allow_nonmonotonic": false,
    "points": [
      { "voltage_uv": 850000, "offset_khz": 15000 },
      { "index": 81, "offset_khz": 15000 }
    ]
  }
}
```

- `nvtune_apply: 1` 必须有。各节都可以省略，但至少要有一节。**未知的键一律报错**，防止拼写错误被静默忽略。
- `power`：`percent`、`mw`、`default: true` 三选一。
- `offsets`：`core_mhz`、`mem_mhz`（mVolt+ 刻度）、`mem_nvml_mhz`（NVML 刻度；不能和 `mem_mhz` 同时出现）、`pstate`（默认 0）。
- `lock`：`{min_mhz, max_mhz}` 或字符串 `"release"`。
- `curve.points[]`：每项 `voltage_uv` 和 `index` 二选一，外加 `offset_khz`。`reset_others: true` 表示没列出的可编辑点全部归零（即整条曲线由这份文件完整描述）。
- 整个文件是一个事务：先整体校验，再按上面的顺序写入；任何一步失败，就撤回已经写入的全部项目。

示例：[examples/apply_example.json](examples/apply_example.json)（数值只是占位）。

### reset-stock

依次执行：功耗墙回到指定值（`--power-percent` / `--power-mw` / `--power-default`）→ 所有可编辑曲线点偏移清零 → P0 的核心和显存偏移清零（其他 P-state 中读出非零的也清零）→ 释放锁频。同样是一个事务。

注意：Afterburner 走的写入路径 NVML 读不到（见 interfaces.md“未确认”第 11 条），`reset-stock` 也清不掉。是否真的回到原厂，以读回加实测频率为准，必要时重启驱动。

## 代码结构

```
src/core/backend.h      硬件后端接口（唯一能接触驱动的入口）
src/core/core.cpp       选卡、范围校验、单调性检查、写入-读回-撤回的事务执行器、status / curve 报告
src/core/app.cpp        命令行解析和命令分发（与平台无关，单元测试直接驱动它）
src/core/json.cpp       极简 JSON 解析/输出（不引入第三方库）
src/mock/               模拟后端（模拟一张 5090，可注入各种故障）
src/win/nvml_min.h      用到的 NVML 声明（带出处）
src/win/nvapi_private.h NVAPI 函数 ID 和私有结构体（每项都注明出处，用 static_assert 校验布局）
src/win/real_backend.cpp 真实后端
src/main.cpp            入口：UTF-16 参数转 UTF-8，输出一行 JSON
tests/test_main.cpp     单元测试（32 项）
```

## 单元测试覆盖

全部用模拟后端，不碰显卡：范围校验（功耗、全局偏移、显存刻度、锁频、点偏移、点选择）、单调性（拒绝、放行、整体平移）、读回不一致时撤回（曲线、功耗、锁频、多步 apply 按逆序全部恢复、写入失败、撤回本身失败）、dry-run 不写（所有写命令）、无管理员权限时拒绝写、多卡与非 5090 的处理、reset-stock、apply 文件的严格解析、命令行错误。
