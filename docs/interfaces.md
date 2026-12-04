# nvtune 用到的驱动接口

本文列出 `nvtune` 调用的每一个 NVML / NVAPI 函数、私有函数 ID、结构体布局、结构体版本号，以及出处。凡是没有在目标机（RTX 5090 / 驱动 617.42）上验证过的内容，都在最后的“未确认”一节里列出，代码里也按“可能不成立”处理。

- 代码位置：NVAPI 定义在 [src/win/nvapi_private.h](../src/win/nvapi_private.h)，NVML 定义在 [src/win/nvml_min.h](../src/win/nvml_min.h)，调用在 [src/win/real_backend.cpp](../src/win/real_backend.cpp)。
- 结构体布局都有 `static_assert` 校验字节数和关键字段偏移，布局一改编译就会失败。
- 两个 DLL 都在运行时用 `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)` 加载，只从 `System32` 取，不搜 PATH 或当前目录。`main` 一开始就调用 `SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32)`。只有在 System32 里找不到 `nvml.dll` 时，才回退到 `%ProgramW6432%\NVIDIA Corporation\NVSMI\nvml.dll`（老驱动的位置）。

## 1. 参考项目核实结果

检索日期：2026-12-04。“提交”指本文引用时的 HEAD。

| 项目 | 存在 | 许可证 | 提交 | 对 Blackwell 的覆盖 | 本工具怎么用它 |
|---|---|---|---|---|---|
| [NVIDIA/nvapi](https://github.com/NVIDIA/nvapi)（NVAPI SDK 公开部分） | 是 | MIT（`License.txt`） | `51e5aae4bc40c3ccd3fb7d4dfd94256e7bfc496e` | 只有公开 API，没有 V/F 曲线 | 公开函数 ID（`nvapi_interface.h`）、状态码、`MAKE_NVAPI_VERSION`（`nvapi_lite_common.h`） |
| NVML 头文件，取自 [NVIDIA/go-nvml](https://github.com/NVIDIA/go-nvml) 的 `gen/nvml/nvml.h` | 是 | Apache-2.0（仓库）；`nvml.h` 原样来自 NVIDIA | `bf0799ebabf332cb33757486c3cbffeeeb26ac47` | 公开 API，`nvmlDeviceGetClockOffsets` 等对 Maxwell 及以后都适用 | 函数原型、结构体、常量（只重新声明了用到的那部分，构建不依赖 CUDA Toolkit） |
| [NVIDIA/open-gpu-kernel-modules](https://github.com/NVIDIA/open-gpu-kernel-modules) | 是 | MIT / GPL-2.0 双许可（GitHub 显示 “Other”） | `f6913565e860631c94879f463d0f3e0a7e7da9e2` | 支持 Blackwell | 只作对照：`src/common/sdk/nvidia/inc/ctrl/ctrl2080/ctrl2080clk.h` 等公开的 RM 控制头文件里**没有** VF point 相关控制（检索 `VF_POINT` 0 条命中），因此无法用它核对私有结构体 |
| [falahati/NvAPIWrapper](https://github.com/falahati/NvAPIWrapper)（C#） | 是 | LGPL-3.0 | `2a41eb4d6b1bceff5dbb33a3b5ea70bd582214a7`（最后提交 2020-12） | 无（早于 Blackwell） | 私有函数 ID 的旧名字和结构体总字节数作为第三方印证；只用数字，不拷代码 |
| [ilya-zlobintsev/LACT](https://github.com/ilya-zlobintsev/LACT)（Linux） | 是 | MIT | `0e88b69dad2557f797052f7268ab04265702607e` | 有：显式处理 Blackwell（如 Blackwell 热点寄存器），V/F 曲线通过 Linux 版 NVAPI（`libnvidia-api.so.1`）读写 | 私有函数的现代命名（`ClockClientClkVfPoints*`）、逐字段布局、Status V3、读写顺序、可编辑点判定 |
| [aufkrawall/green-curve](https://github.com/aufkrawall/green-curve)（“Green Curve”，Windows + Linux） | 是 | MIT | `32271cc556f9346493bfcc5ea687eee951767a82` | 有：Windows x64 上用 Blackwell（RTX 5070、驱动 621.24）实机验证过曲线写入 | Windows 侧 Blackwell 的结构体大小 / 版本 / 偏移表、客户端锁表布局、实测记录（见“未确认”一节） |
| [SHANAjam/rtx5090-xbar-control](https://github.com/SHANAjam/rtx5090-xbar-control)（“RTX5090 XBAR Control”） | 是 | MIT | `3db3a51b3af42e04dac5b247b313b05a43461f98` | RTX 5090 | 第一期不用（XBAR 属第二期） |
| mVolt+ v0.50.13 | — | 闭源 | — | — | 只当功能规格和范围的参照，没有用它的任何代码 |

三个独立项目（NvAPIWrapper、LACT、Green Curve）给出的私有函数 ID **完全一致**，结构体总字节数也一致（见第 3 节）。本工具只取用其中的事实（数字、大小、字段顺序），没有拷贝代码。

## 2. NVML（`nvml.dll`，公开 API）

出处：`nvml.h` @ go-nvml `bf0799e`（下文简称 nvml.h）。nvtune 调用的函数全部是驱动 R555 以前就有的接口（`nvmlDeviceGetClockOffsets` / `SetClockOffsets` 是其中最新的一对）。

| 函数 | 读/写 | 用途 | 备注 |
|---|---|---|---|
| `nvmlInit_v2` / `nvmlShutdown` / `nvmlErrorString` | — | 初始化、关闭、错误文本 | |
| `nvmlSystemGetDriverVersion` | 读 | 驱动版本 | 缓冲区 `NVML_SYSTEM_DRIVER_VERSION_BUFFER_SIZE` = 80 |
| `nvmlDeviceGetCount_v2` / `nvmlDeviceGetHandleByIndex_v2` | 读 | 枚举设备 | |
| `nvmlDeviceGetName` | 读 | 名称 | 缓冲区 96 |
| `nvmlDeviceGetPciInfo_v3` | 读 | PCI ID、子系统 ID、总线号 | `nvmlPciInfo_t`，68 字节，见下 |
| `nvmlDeviceGetVbiosVersion` | 读 | VBIOS 版本 | 缓冲区 32 |
| `nvmlDeviceGetPowerManagementLimit` | 读 | 当前功耗墙（mW） | |
| `nvmlDeviceGetPowerManagementDefaultLimit` | 读 | 默认功耗墙（mW），百分比的基准 | |
| `nvmlDeviceGetPowerManagementLimitConstraints` | 读 | 允许范围（mW） | |
| `nvmlDeviceGetEnforcedPowerLimit` | 读 | 实际生效的功耗墙（只展示） | 可选，缺失时不报错 |
| **`nvmlDeviceSetPowerManagementLimit`** | **写** | 设功耗墙 | 需要管理员权限（nvml.h 注释 “Requires root/admin permissions”） |
| `nvmlDeviceGetSupportedPerformanceStates` | 读 | 支持的 P-state 列表 | `size` 参数按**字节**传（nvml.h 原文），数组长度 `NVML_MAX_GPU_PERF_PSTATES` = 16 |
| `nvmlDeviceGetClockOffsets` | 读 | 当前全局偏移和允许范围（按 P-state、按时钟域） | `nvmlClockOffset_v1_t`，见下 |
| **`nvmlDeviceSetClockOffsets`** | **写** | 设核心 / 显存全局偏移 | “Requires privileged user”，超范围返回 `NVML_ERROR_INVALID_ARGUMENT` |
| `nvmlDeviceGetMinMaxClockOfPState` | 读 | 锁频下限（取所有 P-state 里最低的图形时钟） | |
| `nvmlDeviceGetMaxClockInfo(NVML_CLOCK_GRAPHICS)` | 读 | 锁频上限 | 是否等于 mVolt+ 的 3090 MHz 待确认 |
| **`nvmlDeviceSetGpuLockedClocks`** / **`nvmlDeviceResetGpuLockedClocks`** | **写** | 锁核心频率 / 释放 | Volta 及以后，需要管理员权限。NVML **没有**读锁频的函数，读回改用 NVAPI 锁表（见 3.6） |
| `nvmlDeviceGetPerformanceState` | 读 | 当前 P-state | |
| `nvmlDeviceGetClockInfo(GRAPHICS / MEM)` | 读 | 核心 / 显存实时频率 | |
| `nvmlDeviceGetPowerUsage` | 读 | 实时功耗（mW） | |
| `nvmlDeviceGetTemperature(NVML_TEMPERATURE_GPU)` | 读 | 核心温度 | 新版 nvml.h 标记为 deprecated(13.0)，但 617.42 仍导出；只读 |
| `nvmlDeviceGetCurrentClocksEventReasons`（回退到 `...ThrottleReasons`） | 读 | 降频原因位掩码 | 位定义见下 |

### 2.1 结构体与常量

```c
// nvml.h: nvmlClockOffset_v1_t — 24 字节
typedef struct {
    unsigned int version;     // NVML_STRUCT_VERSION(ClockOffset, 1) = sizeof | (1 << 24) = 0x01000018
    nvmlClockType_t type;     // NVML_CLOCK_GRAPHICS = 0, NVML_CLOCK_MEM = 2
    nvmlPstates_t pstate;     // NVML_PSTATE_0 = 0 ... 15
    int clockOffsetMHz;
    int minClockOffsetMHz;
    int maxClockOffsetMHz;
} nvmlClockOffset_v1_t;

// nvml.h: nvmlPciInfo_t — 68 字节
typedef struct nvmlPciInfo_st {
    char busIdLegacy[16];     // NVML_DEVICE_PCI_BUS_ID_BUFFER_V2_SIZE
    unsigned int domain, bus, device;
    unsigned int pciDeviceId;     // device << 16 | vendor，RTX 5090 = 0x2B8510DE
    unsigned int pciSubSystemId;  // Zotac Solid = 0x176119DA
    char busId[32];               // NVML_DEVICE_PCI_BUS_ID_BUFFER_SIZE
} nvmlPciInfo_t;
```

降频原因位（nvml.h `nvmlClocksEventReason*` / `nvmlClocksThrottleReason*`），nvtune 把它们解码成名字：`0x1 gpu_idle`、`0x2 applications_clocks_setting`、`0x4 sw_power_cap`、`0x8 hw_slowdown`、`0x10 sync_boost`、`0x20 sw_thermal_slowdown`、`0x40 hw_thermal_slowdown`、`0x80 hw_power_brake_slowdown`、`0x100 display_clock_setting`、`0x200 board_limit`、`0x400 reliability`。其他位输出为 `unknown_bit_N`。

**显存偏移单位**：NVML 读写的显存偏移是“等效频率”，数值是 mVolt+ / Afterburner 显示值的 2 倍（prompt 里的观测：mVolt+ 的 −1000..+3000 对应 NVML 的 −2000..+6000；Green Curve 的 `llm-wiki/gpu-backend.md`“Memory-offset units”一节记录了同样的结论）。nvtune 的 `--mem` 和 apply 文件里的 `mem_mhz` 用 mVolt+ 刻度（内部乘 2）；`--mem-nvml` / `mem_nvml_mhz` 直接用 NVML 刻度。输出里两种刻度都给。

## 3. NVAPI（`nvapi64.dll`）

`nvapi64.dll` 只导出一个函数 `nvapi_QueryInterface(NvU32 id)`，其余函数都要按 32 位 ID 取函数指针。私有函数的签名都是 `NvAPI_Status f(NvPhysicalGpuHandle, T* data)`；`data->version` = `MAKE_NVAPI_VERSION(T, ver)` = `sizeof(T) | (ver << 16)`（`nvapi_lite_common.h` 第 248 行）。

### 3.1 公开函数

出处：`nvapi_interface.h` @ NVIDIA/nvapi `51e5aae`。

| 函数 | ID | 用途 |
|---|---|---|
| `NvAPI_Initialize` | `0x0150E828` | 初始化 |
| `NvAPI_Unload` | `0xD22BDD7E` | 退出时卸载 |
| `NvAPI_GetErrorMessage` | `0x6C2D048C` | 状态码转文本（`char[NVAPI_SHORT_STRING_MAX=64]`） |
| `NvAPI_EnumPhysicalGPUs` | `0xE5AC921F` | 枚举物理 GPU（最多 `NVAPI_MAX_PHYSICAL_GPUS` = 64 个） |
| `NvAPI_GPU_GetBusId` | `0x1BE0B8E5` | 用 PCI 总线号把 NVAPI 句柄和 NVML 设备对上 |
| `NvAPI_GPU_GetPCIIdentifiers` | `0x2DDFB66E` | 再核对一次 PCI ID（`deviceId` 和 NVML 的 `pciDeviceId` 格式相同） |

用到的状态码（`nvapi_lite_common.h`）：`NVAPI_OK 0`、`NVAPI_INCOMPATIBLE_STRUCT_VERSION -9`、`NVAPI_NOT_SUPPORTED -104`、`NVAPI_INVALID_USER_PRIVILEGE -137`（映射到退出码 3）。

### 3.2 私有函数 ID

| 用途 | ID | LACT 名称（`nvapi.rs` 第 32–38 行） | NvAPIWrapper 名称（`FunctionId.cs`） | Green Curve | nvtune 中 |
|---|---|---|---|---|---|
| 曲线点信息（哪些点存在、类型） | `0x507B4B59` | `CLOCK_CLIENT_CLK_VF_POINTS_GET_INFO` | `NvAPI_GPU_GetClockBoostMask` | `getInfoId`（`vf_backends.cpp`） | 只读 |
| 曲线点状态（电压、生效频率、原厂基准） | `0x21537AD4` | `..._GET_STATUS` | `NvAPI_GPU_GetVFPCurve` | `getStatusId` | 只读 |
| 曲线点控制（每点偏移）读 | `0x23F1B133` | `..._GET_CONTROL` | `NvAPI_GPU_GetClockBoostTable` | `getControlId` | 只读 |
| 曲线点控制（每点偏移）写 | `0x0733E009` | `..._SET_CONTROL` | `NvAPI_GPU_SetClockBoostTable` | `setControlId` | **nvtune 唯一的私有写调用** |
| 电压轨状态（核心电压） | `0x465F9BCF` | `CLIENT_VOLT_RAILS_GET_STATUS` | `NvAPI_GPU_GetCurrentVoltage` | `llm-wiki/gpu-backend.md`（版本 `0x0001004C`） | 只读 |
| 客户端锁表（谁锁了频率 / 电压） | `0xE440B867` | — | `NvAPI_GPU_GetClockBoostLock` | `source/nvapi_client_lock_table.h` | 只读；对应的 setter（NvAPIWrapper 里的 `0x39442CFB`）**不用** |

文件链接：
- LACT：[nvapi.rs](https://github.com/ilya-zlobintsev/LACT/blob/0e88b69dad2557f797052f7268ab04265702607e/lact-daemon/src/server/gpu_controller/nvidia/nvapi.rs)、[nvidia.rs](https://github.com/ilya-zlobintsev/LACT/blob/0e88b69dad2557f797052f7268ab04265702607e/lact-daemon/src/server/gpu_controller/nvidia.rs)（`get_vf_curve`、`build_curve_control`、`vf_curve_point_is_editable`）
- Green Curve：[source/vf_backends.cpp](https://github.com/aufkrawall/green-curve/blob/32271cc556f9346493bfcc5ea687eee951767a82/source/vf_backends.cpp)、[source/nvapi_client_lock_table.h](https://github.com/aufkrawall/green-curve/blob/32271cc556f9346493bfcc5ea687eee951767a82/source/nvapi_client_lock_table.h)、[llm-wiki/gpu-backend.md](https://github.com/aufkrawall/green-curve/blob/32271cc556f9346493bfcc5ea687eee951767a82/llm-wiki/gpu-backend.md)
- NvAPIWrapper：[FunctionId.cs](https://github.com/falahati/NvAPIWrapper/blob/2a41eb4d6b1bceff5dbb33a3b5ea70bd582214a7/NvAPIWrapper/Native/Helpers/FunctionId.cs)、[Native/GPU/Structures/](https://github.com/falahati/NvAPIWrapper/tree/2a41eb4d6b1bceff5dbb33a3b5ea70bd582214a7/NvAPIWrapper/Native/GPU/Structures)（`PrivateClockBoostMasksV1.cs`、`PrivateVFPCurveV1.cs`、`PrivateClockBoostTableV1.cs`、`PrivateVoltageStatusV1.cs`、`PrivateClockBoostLockV2.cs`）

### 3.3 曲线点信息 `VfPointsInfoV1`：0x182C 字节，版本 1，version 字 `0x0001182C`

```c
struct VfPointInfoV1 {        // 24 字节（21 字节 + 补齐到 4）
    uint32_t type;            // 0 = PROG（可编程）
    uint8_t  voltageBased;    // bVoltageBased
    uint8_t  rsvd[16];
};
struct VfPointsInfoV1 {       // 4 + 32 + 32 + 255*24 = 6188 = 0x182C
    uint32_t version;
    uint32_t mask[8];         // 256 位：第 i 位为 1 表示第 i 个点存在（输出）
    uint8_t  rsvd[32];
    VfPointInfoV1 points[255];
};
```
印证：LACT `ClockClientClkVfPointsInfoV1`；Green Curve `infoBufferSize 0x182C, infoVersion 1, infoMaskOffset 0x04`；NvAPIWrapper `PrivateClockBoostMasksV1` 总长同为 6188 字节（它把数组解释成 103 个 24 字节条目 + 填充，总长相同）。

可编辑点的判定沿用 LACT 的 `vf_curve_point_is_editable`：`type == 0 && voltageBased == 1`。

### 3.4 曲线点状态：优先 V3，被拒时回退 V1

**`VfPointsStatusV3`**（LACT `ClockClientClkVfPointsStatusV3`），88844 字节，version 字 = `88844 | (3 << 16)` = `0x00035B0C`（尺寸超过 16 位，和 LACT 的 `make_version` 算法一致）：

```c
struct VfTupleV1 { uint32_t freqKhz; uint32_t voltageUv; uint8_t rsvd[32]; };   // 40 字节
struct VfPointStatusV3 {      // 348 字节
    uint32_t type;
    uint32_t freqKhz;         // 生效频率
    uint32_t voltageUv;       // 点电压
    VfTupleV1 base;           // 原厂基准（bVfTupleBaseSupported 时有效）
    VfTupleV1 offset;         // 名为“偏移”，617.42 实测读数等于生效 (freq, voltage)，见 §5
    uint8_t  rsvd[256];
};
struct VfPointsStatusV3 {     // 偏移 104 处开始 points
    uint32_t version;
    uint32_t mask[8];         // 输入：用 Info 返回的 mask
    uint8_t  baseSupported;   // bVfTupleBaseSupported
    uint8_t  rsvd[64];
    VfPointStatusV3 points[255];
};
```

**`VfPointsStatusV1`**，0x1C28 字节，version 字 `0x00011C28`：

```c
struct VfPointStatusV1 { uint32_t unknown0; uint32_t freqKhz; uint32_t voltageUv; uint8_t rsvd[16]; };  // 0x1C
struct VfPointsStatusV1 {     // 4 + 32 + 32 + 255*28 = 7208 = 0x1C28
    uint32_t version; uint32_t mask[8]; uint8_t rsvd[32];
    VfPointStatusV1 points[255];   // 从 0x44 开始
};
```
印证：Green Curve 在 Blackwell 上用的就是这个（`statusBufferSize 0x1C28, statusVersion 1, statusMaskOffset 0x04, statusEntriesOffset 0x48, statusEntryStride 0x1C`；0x48 是第 0 个条目里频率字段的位置，即条目从 0x44 开始、前面有一个 u32）；NvAPIWrapper `PrivateVFPCurveV1`，7208 字节，条目为 `{u32, 频率 kHz, 电压 µV, 4×u32}`。

调用顺序（与 LACT 相同）：GetInfo → GetStatus(mask) → GetControl(mask)。nvtune 先发 V3，驱动拒绝（通常是 `NVAPI_INCOMPATIBLE_STRUCT_VERSION`；权限错误除外）就改用 V1，并在输出里标 `status_layout` 和 `status_note`。用 V1 时没有原厂基准，“原厂频率”只能按 LACT 对 Turing 的做法推算：`freq − 点偏移`。目标机（617.42）接受 V3，所以实际用的是 V3 的原厂基准（§5 第 1 条）。

### 3.5 曲线点控制 `VfPointsControlV1`：0x2420 字节，版本 1，version 字 `0x00012420`（读写同一结构）

```c
struct VfPointControlV1 {     // 0x24 = 36 字节
    uint32_t type;
    uint8_t  rsvd[16];
    int32_t  freqOffsetKhz;   // 偏移 0x14：data.prog.freqOffsetKhz（16 字节 union 的第一个成员）
    uint8_t  rsvd2[12];
};
struct VfPointsControlV1 {    // 4 + 32 + 32 + 255*36 = 9248 = 0x2420
    uint32_t version;
    uint32_t mask[8];         // 输入：用 Info 返回的 mask
    uint8_t  rsvd[32];
    VfPointControlV1 points[255];  // 从 0x44 开始
};
```
印证：LACT `ClockClientClkVfPointsControlV1` / `ClockClientClkVfPointControlProgV1 { freq_offset_khz: NvS32 }`；Green Curve `controlBufferSize 0x2420, controlVersion 1, controlMaskOffset 0x04, controlEntryBaseOffset 0x44, controlEntryStride 0x24, controlEntryDeltaOffset 0x14, graphicsFrequencyScale 1`（Blackwell 为 1，只有 Pascal 为 2，即 Pascal 上原始值是 MHz 的 2 倍）；NvAPIWrapper `PrivateClockBoostTableV1`，9248 字节，偏移在 5 个 u32 之后。

写法（读-改-写，与 LACT `apply_vf_curve` 相同）：GetInfo → GetControl(mask) → 只改目标点的 `freqOffsetKhz` → SetControl。其他点原样写回。

### 3.6 只读辅助结构

**电压轨 `VoltRailsStatusV1`**：76 字节，version 字 `0x0001004C`

```c
struct VoltRailStatusV1  { uint32_t railId; uint32_t currentVoltageUv; uint8_t rsvd[32]; };  // 40
struct VoltRailsStatusV1 { uint32_t version; uint8_t rsvd[32]; VoltRailStatusV1 rails[1]; }; // 76
```
出处：LACT `ClientVoltRailsStatusV1`（取 `rails[0].current_voltage_uv`）；Green Curve 文档“`0x465F9BCFu`, version `0x0001004Cu`”。

**客户端锁表 `ClientLockTableV1`**：0x30C 字节，version 字 `0x0001030C`

```c
struct ClientLockEntry   { uint32_t index, unknown1, mode, unknown3, value, unknown5; };   // 24
struct ClientLockTableV1 { uint32_t version, flags, count; ClientLockEntry entries[32]; }; // 0x30C
// mode: 0 无, 2 频率(kHz), 3 电压(µV)
// entries[0] = 图形时钟上限, entries[1] = 下限（0 表示无下限）, entries[6] = V/F 电压锁
```
出处：Green Curve `source/nvapi_client_lock_table.h`（作者在 RTX 5070、驱动 621.24 上验证：NVML 锁 1500/1500 → 条目 0 和 1 为 mode 2、值 1500000；NVML 锁 0/1500 → 条目 1 值为 0；其他工具的 925 mV 点锁 → 条目 6 为 mode 3、值 925000）。nvtune 的解码规则和它一样保守：版本不符、`count > 32`、`index != i`、出现未见过的 mode/条目、数值不合理，都判为“未知”（`known:false`），不做猜测。读不到锁表时，锁频写入的结果标为 `verified:false` 并给出警告，不算失败。

## 4. 写入路径一览（审计用）

整个程序里能改变显卡状态的调用只有下面这些，都经过 `IGpuBackend` 接口（[src/core/backend.h](../src/core/backend.h)）：

| 接口方法 | 实际调用 |
|---|---|
| `setPowerLimit` | `nvmlDeviceSetPowerManagementLimit` |
| `setClockOffset` | `nvmlDeviceSetClockOffsets`（图形或显存，指定 P-state） |
| `setLockedClocks` / `resetLockedClocks` | `nvmlDeviceSetGpuLockedClocks` / `nvmlDeviceResetGpuLockedClocks` |
| `setCurveOffsets` | NVAPI `0x0733E009`（ClkVfPointsSetControl） |
| `writeFabricBlock` | NVAPI `0xD14B69CF`（ClkDomainsSetControl，0.4.0 起）、`0xEF3D20EA`（PropRelsSetControl，0.4.1 起）；PropRels 信息块只读，真实后端拒绝写 |

可以用下面的命令自查，结果应当只有上表这几处（NVML 的 3 个 setter、1 个 reset，NVAPI 的曲线 SetControl 和 fabric 的两个 SetControl；fabric 的 ID 定义在 `src/core/fabric.h`）：

```powershell
Select-String -Path src\win\*.cpp -Pattern '"nvml[A-Za-z]*(Set|Reset)[A-Za-z]*"|ID_[A-Za-z]*Set[A-Za-z]*'
```

电压边界、OCP、风扇、Video 时钟、显存锁频、电压锁（`0x39442CFB`）都没有写入路径。VBIOS override 只写注册表（override_mechanism.md）。fabric 只改 ClkDomains 块里两个频率字段和三个标定过的电压需求字段，以及 PropRels 控制块里的一个比例字段（§7）；同一块里的其他字段不写，写入后核对它们没变。上面这些调用都只改驱动的运行时状态，不写固件或注册表（曲线控制是否在重启后保留，见“未确认”第 5 条）。

## 5. 目标机实测已确认（feedback_01，2026-12-04）

来源：调用方在目标机（RTX 5090 / 617.42，管理员 SSH）上用 nvtune 0.1.0（SHA-256 `864b1423…dbd66`）跑的 `status` 和 `curve get`。当时 mVolt+ 正在跑扫描（全局 +850 MHz，锁频上限 2950 MHz）。以下各条我已对照原始 JSON 复核过。

1. **Status V3 在 617.42 上被接受**，`base_tuple_supported=true`，不会回退 V1。（原“未确认”第 1 条）
2. **点数与电压**：132 个点，127 个可编辑（type 0、voltage-based），电压 450–1240 mV；相邻可编辑点的电压步长是 5 mV（94 处）或 10 mV（32 处），不是严格 5 mV。另外 5 个不可编辑点（index 127–131，type 1/0、非 voltage-based，频率 405 / 810 / 7001 / 13801 / 14001 MHz）是显存等其他时钟域，nvtune 不会写它们。（原第 2 条）
3. **频率网格**：生效频率落在 15 MHz 网格上，相位 7 MHz（1027、1822、1897、1987 … 4012 MHz）。实测 `freq` 等于 `base + 点偏移` 向下取整到网格，所以 `residual_khz` 落在 −3 到 −10 MHz（83 个点 −3、44 个点 −10），不是叠加或截断。`analysis.stacking` 因此按 ±15 MHz（严格小于一档）的容差比较。（原第 5 条的一部分：取整发生在生效频率上；控制块里保存的点偏移值是否原样保留，仍待写入验证）
4. **全局偏移即逐点偏移**：mVolt+ 的全局 +850 在 GetControl 里表现为全部 127 个可编辑点 `offset_khz=850000`，NVML `GetClockOffsets` 同时读到 850；生效频率只比原厂高约 850 MHz（不是 1700）。结论：在这台机器上，全局核心偏移和逐点偏移是**同一份数据**，不是两层叠加。`curve get` 对这种情况给出 `verdict: "global_is_per_point"`。（原第 4 条的“是否叠加”部分；“总和是否截在 +1000”在单层模型下变成“点偏移本身能否超过 +1000”，见下面第 6 条）
   - 尚未区分的两种可能：(a) NVML 设全局偏移时驱动把值写进每个点；(b) mVolt+ 自己同时写了 NVML 和每个点，而 NVML 的值并不作用于曲线。两种情况下 nvtune 的处理一样（见下面“对 nvtune 的影响”）。区分方法见 target_validation.md 第 6 节。
5. **V3 的 `offset` 元组**：`tuple_offset_freq_khz` / `tuple_offset_voltage_uv` 的读数等于该点的生效频率和电压，不是差值。nvtune 原样输出，没有逻辑依赖它。
6. **锁表**在 617.42 上能解码，读到上限 2950 MHz，与 mVolt+ 一致。（原第 6 条）
7. **电压轨 V1** 能读，0.910 V，与 HWiNFO 一致。（原第 7 条）
8. **锁频范围** 180–3090 MHz，与 mVolt+ 一致。（原第 10 条）

**对 nvtune 的影响（0.2.0 起）：**

- 同一个请求里不能既改全局核心偏移又改曲线点（`apply` 文件里同时有 `offsets.core_mhz` 和 `curve`），否则后写的会覆盖先写的，回滚时也会互相覆盖。这种请求在写入前被拒（退出码 4）。唯一例外是 `reset-stock` 的形状：核心偏移全部归 0、曲线全部归 0，两种顺序结果都一样。
- 多步请求在全部步骤完成后会把每一步重新读回一次（`final_check`）。如果某一步的结果被后面的步骤改掉了，整个请求回滚并报 `readback_mismatch`（退出码 5）。
- `curve reset` 把每个点归 0，在这台机器上等同于把全局核心偏移清掉；但 NVML 读数不会跟着变成 0（feedback_02，见 §5a 第 1 条）。
- 点偏移是**绝对值**。在全局 +850 的状态下执行 `curve set --from-uv … --offset-khz 120000`，区段内的点会从 +850 MHz 降到 +120 MHz；区段下面仍是 +850 的点会比区段高，单调性检查会拒绝。分段扫描应当从 `curve reset`（或 `reset-stock`）后的零基线开始，或者把整条曲线都写成逐点值。

## 5a. 目标机写入验证已确认（feedback_02，2026-12-04）

来源：调用方在目标机上用 nvtune 0.2.0（SHA-256 `4c2b24d6…baeb0`）在空载下跑了 target_validation.md 的写入步骤。以下我已对照日志复核。

1. **写入方向**：`offset --core 100` 之后，127 个点都读到 `offset_khz=100000`，mVolt+ 也显示 +100。所以是 NVML 设全局偏移时由驱动写进每个点（§5 第 4 条的 (a)）。反过来不成立：区段写入和 `curve reset` 之后，NVML P0 仍读 100，要等 `offset --core 0` 才变回 0。**NVML 的全局读数只是“最近一次全局写入的值”**，不代表当前曲线。（原 §6 第 3 条）
2. **点偏移的生效上限是 +1000 MHz**：用 `--point-range-khz` 放宽后，驱动接受 +1100 / +1500 / +2000 和 −1500 / −2000 / −2500，控制块原样读回。但生效频率只加到 +1000：点 0（base 180）写 +1500，freq 1177（+997）；点 70（base 1830）写 +1200，freq 2827（+997）。负向（0.2.1 复查，`log_021.jsonl`）：点 0 写 −1500，freq 7000 kHz（网格最低一档），生效偏移 −173 MHz，即负向被截在频率约等于 0 处，而不是截在某个固定的偏移值。（原 §6 第 1 条）
3. **显存 2 倍关系成立**：mVolt+ 显示 +500，NVML 读到 1000，`mem_p0` 从 14001 变成 14501。（原 §6 第 9 条）
4. 范围校验、单调性拒绝、同一请求里全局 + 曲线被拒、超范围 apply 被拒、dry-run 不写、`reset-stock`，都和模拟后端上的行为一致。

**对 nvtune 的影响（0.2.1 起）：**

- 曲线写入后的读回不再只比较控制块。凡是这次写过的点，还要比较生效频率：`freq − base` 和点偏移的差必须小于一档（15 MHz）。如果驱动叠加全局偏移，差值也可以等于全局偏移。不满足的点列在 `steps[].readback.clamped_points`（含 `effective_offset_khz`），整个请求撤回，退出码 5。撤回本身只比较控制块，因为原来的曲线里可能本来就有不生效的值。
- `--point-range-khz` 放宽到 NVML 核心偏移范围以外时，写入前给出警告（dry-run 也会给）：驱动会存，但不会生效。
- `curve get` 的 `analysis.stacking`：
  - 每个点在需要时标 `clamped: true`，并新增 `points_clamped`、`clamped_points`。
  - verdict 只用没被截断的点来判断。
  - 新增 `global_reading_matches_points`；只要 NVML 读数和点偏移不一致，就不会判为 `global_is_per_point`。
- `status`：
  - `offsets.core_note` 说明 NVML 核心偏移是“最近一次全局写入”。
  - `curve` 下新增 `offset_khz_min/max` 和 `points_not_at_base_plus_offset`。
- 点偏移范围的默认值维持“等于 NVML P0 核心偏移范围（±1000 MHz）”。正向上限已经实测确认。

## 6. 未确认

下面这些仍没有在目标机（RTX 5090 / 驱动 617.42 / VBIOS 98.02.2e.00.b1）上验证。代码按“可能不成立”处理，[target_validation.md](target_validation.md) 里有对应的验证步骤。

1. **点偏移范围在 BIOS override 之后是否跟着 NVML 范围变。**（617.42 默认状态下已确认：正向生效封在 +1000，负向截在频率约等于 0 处，见 §5a 第 2 条。nvtune 的默认点范围和写入前的警告都直接用 NVML 当前报告的范围，没有写死 ±1000；写入后的生效校验本身不用阈值。下面是原文。）点偏移本身的允许范围： 没有任何驱动接口报告逐点范围。Green Curve 的结论（`gpu-backend.md`“Per-point VF negative offset floor decoupling”一节）：NVML 和 Pstates20 都只给全局（标量）范围；在 Blackwell 上，驱动接受过 −2045 MHz 的点偏移，而全局下限是 −1000 MHz。正向上限没有资料。nvtune 默认把全局 P0 核心偏移范围当作点范围（与 LACT 一致，输出 `source: assumed_equal_to_nvml_core_offset_range_p0`），可以用 `--point-range-khz MIN,MAX` 显式放宽，以便在目标机上探测真实范围。由于全局即逐点（§5 第 4 条），“全局 + 点偏移总和是否截在 +1000”的问题变成“单个点偏移能否超过 +1000”。
2. **点偏移的保存粒度。** 生效频率按 15 MHz 取整已确认（§5 第 3 条）；控制块里写入的任意 kHz 值是否原样读回未知。nvtune 读回后严格比对：驱动若改动了数值，就报 `readback_mismatch` 并撤回。这本身也是一种探测手段。
3. ~~NVML 全局偏移与逐点偏移的写入方向。~~ 已确认，见 §5a 第 1 条：全局写入会改写每个点，逐点写入不会更新 NVML 读数。
4. **私有曲线接口是否需要管理员权限才能读。** 目标机反馈是在管理员 SSH 下跑的，非管理员时的行为没测。Green Curve 的 README 要求在管理员权限下运行只读自检，“so the private VF surface is readable”。非管理员时读取若返回 `NVAPI_INVALID_USER_PRIVILEGE`，nvtune 报退出码 3。
5. **曲线点偏移是否持久化。** 推测只是运行时状态（Green Curve 在每次登录时重新应用；驱动重启应当清除），未验证。
6. **Afterburner 写的偏移在 NVML 里读成 0 的现象。** 一个可能的解释是 Afterburner 走的是 NVAPI Pstates20 路径（`SetPstates20`，ID `0x0F4DAE6B`，见 [Skyworks-Neo/nvoc 的 oc-surface-audit.md](https://github.com/Skyworks-Neo/nvoc/blob/f1fdd6a292a3f97700125bfcb2cb8428dd1eb433/docs/reverse-engineering/nvapi/oc-surface-audit.md)，Apache-2.0），而 NVML 的 `GetClockOffsets` 读不到它。这只是假设。nvtune 不读也不写 Pstates20，所以 `reset-stock` **清不掉** Afterburner 那条路径写入的偏移；判断是否回到原厂仍要看实测频率，必要时重启驱动。
7. **曲线写入时机。** Green Curve 记录过 Blackwell 上一次驱动崩溃（`gpu-backend.md`，2026-09-13 条目），当时在 3D 负载下写曲线，曲线读数是 3637 MHz，而 GPU 实际跑在 2925 MHz。之后他们改成先锁上限、再写曲线。nvtune 的执行顺序也是“先设新的锁频上限 → 写曲线 → 写全局偏移 → 最后释放锁”，但仍建议**只在空载时写曲线**。
8. **原厂基准会漂移。** LACT 的注释说 base 曲线随负载、温度变化，只适合展示和校验。所以单调性检查和区段写入的“抬高”计算用的都是写入当时的快照。目标机上低压段（450 mV 起的约 50 个点）的 base 都是 180 MHz，是被夹在下限的平台。
9. ~~显存偏移的 2 倍关系。~~ 已确认，见 §5a 第 3 条。

## 7. Fabric：XBAR / SYS 时钟、电压需求、MSVDD 时钟比例（0.4.0 / 0.4.1，request_04）

代码：[src/core/fabric.h](../src/core/fabric.h)（常量和出处）、[src/core/fabric.cpp](../src/core/fabric.cpp)（布局检查、写入步骤），真实调用在 [src/win/real_backend.cpp](../src/win/real_backend.cpp)。mVolt+ 只作功能参照（它的文档说明了每项的含义）和标定时的对照（§7.6），没有反编译。

### 7.1 出处

| 项目 | 许可 | 版本 | 用到的事实 |
|---|---|---|---|
| [aufkrawall/green-curve](https://github.com/aufkrawall/green-curve) `docs/gpu_backend.md` “XBAR/SYS ClkDomains”一节、`source/gpu_backend_xbar.h` | MIT | 文档为 `32271cc` 时的版本，头文件为 main | ID、V2 版本字、项的起点 / 步长、标记 `0x0F`、频率字段 `+0x114`（kHz）；第 1 项 = XBAR、第 3 项 = SYS、第 4 项 = Video，是在 RTX 5070 / 610.88 上用差分写入加 `CLK_MEASURE` 确认的；写入要求管理员权限（否则 −137）；写入方式是“读整块，只改自己的字段，整块写回，读回核对” |
| [SHANAjam/rtx5090-xbar-control](https://github.com/SHANAjam/rtx5090-xbar-control) | MIT | `3db3a51b` | 同样的 ID 和几何（RTX 5090，572–610 驱动）；PropRels 的三个 ID 和版本字；`CLK_MEASURE` 请求格式（版本字 `0x0001000C`，`+4` 域位，`+8` kHz；GPC `0x1`、XBAR `0x2`、SYS `0x4`）；原厂比例 `0xE660` |
| [ilya-zlobintsev/LACT](https://github.com/ilya-zlobintsev/LACT) issue #1147 / #1159、PR #1158（已关闭） | MIT | — | 同样的结构在 Linux RM 里的样子：每个域有频率偏移，另有按电压轨排列的电压偏移数组（轨 0 = NVVDD，轨 1 = MSVDD）；PropRels 比例是 U16.16，原厂 `0xE660` = 0.8999，GPC→XBAR 关系要从 GET_INFO 里按“类型 3、源 0、目标 1、双向”找，不能假定是第 0 个；实测 0.8999→1.2 时 XBAR 2237→2411 MHz |
| mVolt+ 用户指南（[b00nz/mVolt](https://github.com/b00nz/mVolt) 的文档） | 闭源，只读文档 | v0.50.13 | 每项的含义：`--xbar-offset` / `--sys-offset` 是域的全局时钟偏移；`--core/--xbar/--sys-vdemand` 是“域的电压需求”，正值要更高电压、负值要更低；`--msvdd-clock-ratio` 是 fabric 时钟需求相对核心的比例，不直接改电压 |
| nvtune 自己的 VBIOS 解析 | — | — | 目标机 ROM 的时钟表行序是 GPC 0、XBAR 1、DRAM 2、SYS 3、VID 4，与 ClkDomains 的项号一致；XBAR / SYS 的范围是 −1000..+1000 MHz |

### 7.2 ClkDomains 控制块（读 `0xF58938F5`，写 `0xD14B69CF`）

| 位置 | 内容 |
|---|---|
| `+0x00` | 版本字 `0x000261A4`（版本 2，0x61A4 字节）。响应里不是这个值就拒绝 |
| `+0x08` | 域掩码，请求时写 `0xFF` |
| `+0x124 + i × 0x304` | 第 i 项。开头的 u32 在 Blackwell 上是 `0x0F`；nvtune 要求第 0、1、3 项都是 |
| 项内 `+0x114` | s32，该域的时钟偏移，kHz。**XBAR = 第 1 项（`0x53C`），SYS = 第 3 项（`0xB44`）**。目标机标定确认（§7.6） |
| 项内 `+0x118` | s32，µV，轨 0（NVVDD）的电压需求。**core vdemand = 第 0 项的 `+0x118`（`0x23C`）**。目标机标定确认 |
| 项内 `+0x11C` | s32，µV，轨 1（MSVDD）的电压需求。**xbar vdemand = 第 1 项的 `+0x11C`（`0x544`），sys vdemand = 第 3 项的 `+0x11C`（`0xB4C`）**。目标机标定确认 |

三个参考资料原先的说法：Green Curve 写第 0 项的 `+0x118` 被驱动接受、写第 1 项的 `+0x11C` 被拒（状态 −1，RTX 5070 / 610.88；目标机上 mVolt+ 写同一字段成功）；rtx5090-xbar-control 把第 1 项的 `+0x11C` 当作 XBAR 的 MSVDD 偏移；LACT 在 RM 结构里按“轨 0 / 轨 1”排列。标定结果和 LACT 的轨序一致。注意 core 在 `+0x118`，不是 `+0x11C`。nvtune 不写的另外三个电压字段（第 0 项 `+0x11C`、第 1 / 3 项 `+0x118`）在所有 dump 里都是 0。

请求缓冲区清零、大小 0x20000（比声明的大，和两个参考实现一样）。读不需要管理员，写需要。

### 7.3 PropRels（GET_INFO `0xE826E4F0`，读 `0xCBFF71D0`，写 `0xEF3D20EA`）

- GET_INFO 版本字 `0x00015798`；控制块版本字 `0x0001075C`，掩码在 `+0x04`，请求 `0xFF`。
- 比例是 U16.16，原厂 `0xE660`（0.89990234375；mVolt+ 显示 0.8999）。
- GET_INFO 块（只读）：`+0x04` = `0xF`，`+0x08` = `0x3FFF`。第 0 条记录在 `0x8E8`：u32 类型 0，然后字节 源 0（GPC）、目标 1（XBAR）、双向 1、填充 0；`0x8F0` 是默认比例 `0xE660`，`0x8F4` 是它的倒数 `0x11C79`。整块里 `0xE660` 只出现在 `0x8F0`。LACT 说 GPC→XBAR 关系的类型是 3，目标机上读到的是 0；nvtune 按目标机实测检查，不对就拒绝。
- 控制块：`+0x04` 掩码 `0xFF`；关系 0 从 `0x64` 开始（u32 0），**比例在 `0x68`**（与 rtx5090-xbar-control 的“起点 0x64、项内 +4”一致）。目标机标定确认（§7.6）。
- 写入（0.4.1）：读控制块，只改 `0x68`，整块写回，读回核对 `0x68`、块里其他字、信息块、ClkDomains 块和核心曲线都没变。请求值与信息块默认值相差不到 0.00005 时写默认值本身（0.8999 → `0xE660`），否则写 `round(R × 65536)`。`reset-stock` 恢复成信息块里的默认值。

### 7.4 `CLK_MEASURE`（`0x527FC458`，只读）

12 字节：`{版本字 0x0001000C, 域位, kHz}`。nvtune 读 GPC（`0x1`）、XBAR（`0x2`）、SYS（`0x4`）的实际频率，放在 `fabric status` 和写入的读回里，只作参考。两份资料对“哪一位是 XBAR”有一处说法不同（LACT #1147 的 RM 命令号里 XBAR 是域 2），Windows NvAPI 这边两份 Windows 实现一致，按 `0x2` = XBAR。目标机上以 §10 的实测为准。

### 7.5 未确认 / 已确认

1. ~~617.42 是否接受这些版本字。~~ 已确认：三个块的读取和 ClkDomains 写入在目标机上都成功（target_validation.md §10.5）。PropRels 的写入 mVolt+ 在目标机上做过；nvtune 0.4.1 的写入待 §11 确认。
2. ~~vdemand 的字段、MSVDD 比例的字段。~~ 已标定，见 §7.6。
3. ~~写入 ClkDomains 块时驱动会不会改写曲线。~~ 目标机上 nvtune 0.4.0 写 XBAR −15 MHz 后曲线点偏移不变（§10.3）。
4. XBAR 偏移对实际频率的作用：空载时 XBAR 可能不动，要在负载下看 `measured.xbar_khz`。仍未在负载下测。
5. vdemand 和比例写入后实际电压 / 频率的变化：nvtune 只核对字段读回，不核对效果；效果由 gpuctl 那边的测量判断。

### 7.6 目标机标定（2026-12-04 15:34–15:35，空载）

用户同意后做的一次性标定（target_validation.md §10.2）：mVolt+ 每次只设一项，nvtune 0.4.0 用 `fabric dump` 只读存下三个块，再设回原厂。我把每个 dump 和第 0 步逐字比较过，结果是每项只改了一个字：

| 步 | mVolt+ 设置 | 改动的位置 | 值 |
|---|---|---|---|
| 1 | `--xbar-offset -15` | ClkDomains `0x53C`（第 1 项 `+0x114`） | 0 → −15000 |
| 2 | `--sys-offset -30` | ClkDomains `0xB44`（第 3 项 `+0x114`） | 0 → −30000 |
| 3 | `--core-vdemand -10` | ClkDomains `0x23C`（第 0 项 `+0x118`） | 0 → −10000 |
| 4 | `--xbar-vdemand -20` | ClkDomains `0x544`（第 1 项 `+0x11C`） | 0 → −20000 |
| 5 | `--sys-vdemand -30` | ClkDomains `0xB4C`（第 3 项 `+0x11C`） | 0 → −30000 |
| 6 | `--msvdd-clock-ratio 0.85` | PropRels 控制块 `0x68` | 58976（`0xE660`）→ 55706 |
| 7 | 全部回原厂（比例设 `0.8999`） | 无 | 三个块与第 0 步逐字节相同 |

PropRels 信息块在所有步骤里都没变。mVolt+ 同时报告的 `msvdd_clock_ratio` 是 0.85001（= 55706 / 65536），`voltage_demand_rail_domains` 是 Core 1、Xbar 3、SYS 3。之后 nvtune 0.4.0 写 XBAR −15 MHz 得到的 ClkDomains 块与第 1 步 mVolt+ 写出的逐字节相同（SHA-256 前缀 `1e0111c3d528`）。

## 8. 显存偏移连带重写核心曲线（0.4.0 实测，0.4.1 处理）

目标机上一个 apply 文件同时有功耗、锁频 180..2722、127 点曲线（`reset_others`）和 `offsets.mem_mhz: 0` 时，曲线那一步写完读回正常，显存偏移那一步之后最后复查发现 127 个点都不等于请求值，整体撤回，退出码 5。分开成两个事务（先显存，再曲线）就正常。说明 P0 显存偏移的写入（`nvmlDeviceSetClockOffsets`，显存域）会连带把核心逐点偏移按全局核心偏移重写一遍（§5a 第 1 条：全局核心偏移就存在逐点偏移里）。

0.4.1 的处理（`src/core/core.cpp` 的 `setMemOffsetKeepingCurve`）：写显存偏移前读下所有可编辑点的偏移，写完再读，变了的点用 `setCurveOffsets` 写回；读回时核对曲线与写入前一致（`readback.curve_points_restored` 是写回的点数）。撤回显存偏移时同样处理。同一请求里核心偏移排在显存偏移之前。模拟后端用 `memOffsetRewritesCurve` 模拟这个行为并有单元测试；真实效果待 target_validation.md §11 确认。
