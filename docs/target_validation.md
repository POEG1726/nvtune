# 目标机验证清单

适用对象：RTX 5090（`10DE:2B85`，子系统 `176119DA`，VBIOS `98.02.2e.00.b1`），Windows 11 x64，驱动 617.42。

nvtune 只在模拟后端上测过。本清单的目的有两个：一是确认 [interfaces.md](interfaces.md)“未确认”一节里的每一项；二是回答 prompt 里的三个关键问题（点偏移和全局偏移是否叠加、叠加后是否截在 +1000 MHz、点偏移本身的范围）。

每一步都给出命令、要看的字段和通过标准。请把输出原样存档（建议每条命令都 `| Tee-Object` 到日志），不通过时附上完整 JSON。

## 0. 约定与准备

- 所有写命令都要在**管理员** PowerShell 里运行。nvtune 不会自己提权，权限不够时退出码为 3。
- 退出码：`0` 成功；`2` 命令行或 apply 文件有误；`3` 权限不足；`4` 校验拒绝（超范围、不单调、点不存在），**这种情况下一次都没写**；`5` 读回不一致，已全部撤回；`6` **撤回失败，状态不是原样**，立即停下，用 `status` 和 mVolt+ 查看；`7` 驱动调用失败（已撤回）；`8` GPU 选择问题。
- 下文用 `$nv = "C:\path\to\nvtune.exe"`。每条命令只输出一行 JSON；要格式化查看可以 `& $nv status | ConvertFrom-Json | ConvertTo-Json -Depth 20`。
- 测试期间**关闭 Afterburner**，以及其他会写频率、曲线的工具（包括 mVolt+ 的后台常驻部分，如果有的话）。Afterburner 写的偏移 NVML 读不到（见 interfaces.md“未确认”第 11 条），会污染所有结论。
- 开始前先**重启一次驱动**（设备管理器禁用再启用，或 `pnputil /restart-device`），让状态干净。
- 曲线写入**只在空载时进行**（Green Curve 记录过负载下写曲线导致驱动崩溃，见 interfaces.md“未确认”第 12 条）。需要负载的步骤都是先写好、再加负载。
- 负载用你平时的稳定负载（固定场景、固定分辨率），保证前后可比。监控命令：

```powershell
nvidia-smi --query-gpu=timestamp,pstate,clocks.gr,clocks.mem,power.draw,temperature.gpu,clocks_event_reasons.active --format=csv -lms 500
```

核心电压 nvidia-smi 不显示。用 `& $nv status` 的 `telemetry.core_voltage_uv`，并与 mVolt+ / HWiNFO 对照。

## 1. 只读检查

### 1.1 设备与范围

```powershell
& $nv list
& $nv status
& $nv curve get
mVolt+ --status          # 同一时刻的对照
```

| 检查项 | 字段 | 期望 |
|---|---|---|
| 设备 | `device.pci_device_id` / `pci_subsystem_id` / `vbios` / `driver_version` | `0x2B8510DE` / `0x176119DA` / `98.02.2E.00.B1` / `617.42` |
| 功耗墙 | `power.default_mw`、`min_percent`、`max_percent` | 575000、69、104（和 mVolt+ 一致） |
| 核心偏移范围 | `offsets.pstates[pstate=0].core.min_mhz/max_mhz` | −1000 / 1000 |
| 显存偏移范围 | `offsets.pstates[0].mem.nvml_min_mhz/nvml_max_mhz` 和 `min_mhz/max_mhz` | −2000/6000 和 −1000/3000 |
| 其他 P-state | `offsets.pstates[*]` | 记录哪些 P-state 能读、范围是多少（或给出什么错误） |
| 锁频范围 | `lock.range.max_mhz` | 记录；与 mVolt+ 的 3090 MHz 比较（未确认第 10 条） |
| 锁表 | `lock.state.known` | 记录 `true` 还是 `false` 加 `detail`（未确认第 6 条） |
| 曲线结构 | `curve get` 的 `status_layout`、`base_tuple_supported` | 记录用的是 V3 还是 V1（未确认第 1 条） |
| 点数 | `point_count`、`editable_count` | 记录（未确认第 2 条） |
| 电压 | 可编辑点的 `voltage_uv` 序列 | 相邻点的电压差（推断 5 mV）；可编辑范围是否覆盖 800–1035 mV |
| 单调 | `analysis.monotonic` | 原厂曲线应为 `true`；如果为 `false`，记录 `monotonic_violations` |
| 实时读数 | `telemetry.*` | 每一项都有值；有 `errors` 的话记录下来（未确认第 7 条） |

### 1.2 权限

在**非管理员** PowerShell 里再跑一次 `& $nv status` 和 `& $nv curve get`。记录哪些项目读不出来、各自的错误（未确认第 8 条）。写命令在非管理员下应当立即返回退出码 3，且不做任何写入：

```powershell
& $nv power --percent 100      # 非管理员：期望退出码 3，error.kind = "permission"
```

### 1.3 dry-run

```powershell
& $nv --dry-run power --percent 90
& $nv --dry-run offset --core 100 --mem 500
& $nv --dry-run lock --core 1500,2500
& $nv --dry-run curve set --point 850000=15000
& $nv --dry-run reset-stock --power-default
```

通过标准：每条退出码 0，`writes_performed = 0`，`steps[*].status = "planned"`，`before` 与 `status` 里的当前值一致。之后再跑一次 `status`，确认什么都没变。

## 2. 全局偏移

### 2.1 核心

```powershell
& $nv curve get > curve_g0.json         # 基线
& $nv offset --core 100
& $nv status
& $nv curve get > curve_g100.json
```

- 退出码 0，`steps[0].readback.mhz = 100`，`verified = true`。
- `status` 里 P0 的 `core.mhz = 100`；mVolt+ 也显示 +100。
- 记录其他 P-state 的 `core.mhz` 是否随之变化（nvtune 只写 P0）。
- `curve_g100.json` 和基线比较：可编辑点的 `freq_khz` 是否整体 +100000；`offset_khz` 是否仍为 0；`analysis.stacking.interpretation` 的结论。
- 加负载，用 nvidia-smi 记录 `clocks.gr`，和偏移为 0 时同一负载的读数比较（在功耗和温度不限制的前提下，应约高 100 MHz）。

恢复：`& $nv offset --core 0`，再用 `status` 确认。

### 2.2 显存

```powershell
& $nv offset --mem 500          # mVolt+ 刻度，NVML 写入 1000
& $nv status
```

- `readback.nvml_mhz = 1000`、`readback.mhz = 500`。
- **mVolt+ 应显示 +500**，用来确认 2 倍关系（未确认第 14 条）。如果 mVolt+ 显示 +1000，说明关系相反，立即反馈。
- 负载下 `clocks.mem` 的变化：记录 nvidia-smi 显示的增量是 500 还是 1000。

恢复：`& $nv offset --mem 0`。

## 3. 曲线点

### 3.1 写一个点并读回

从 `curve_g0.json` 里选一个中段的可编辑点，例如电压最接近 850 mV 的点，记下它的 `index`、`voltage_uv`、`base_freq_khz`（V1 下用 `freq_khz`）。下文记作 `V`、`I`。

**先说单调性**：真实曲线上相邻点之间往往只差一个频率档（Green Curve 记录的 Blackwell 档位是 15 MHz），或者干脆相等。所以单独抬高一个中间点，几乎一定会高过它上面那个点，nvtune 会拒绝（退出码 4），这是预期行为。要保持单调，做法是把 I **及其以上所有点**一起加同样的偏移（整段尾部平移）。下面的片段从 `curve get` 生成这个点列表：

```powershell
function Get-TailPoints($nv, [int]$fromIndex, [int]$offsetKhz) {
    $c = & $nv curve get | ConvertFrom-Json
    ($c.points | Where-Object { $_.editable -and $_.index -ge $fromIndex } |
        ForEach-Object { "$($_.index)=$offsetKhz" }) -join ','
}
& $nv curve set --index (Get-TailPoints $nv I 15000)
& $nv curve get > curve_p15.json
```

- 退出码 0，`steps[0].readback` 写着“all N editable points match”。
- `curve_p15.json` 里，第 I 个点及以上：`offset_khz = 15000`，`freq_khz` 比基线高 15000；I 以下各点不变。
- 如果退出码是 5：说明驱动没按原值保存。看 `error.detail.steps[0].readback` 里驱动实际存的值（未确认第 5 条），并确认 `rollback.ok = true`、曲线已恢复。

另外确认单点抬高会被拒绝：`& $nv curve set --point V=15000`，期望退出码 4（如果 I 和 I+1 之间的间隔大于 15 MHz，则会成功，两种结果都记录下来）。

### 3.2 粒度探测（可选，空载、只读回）

```powershell
& $nv curve set --point V=7500 --allow-nonmonotonic     # 不是 15 MHz 的整数倍
& $nv curve set --point V=1000 --allow-nonmonotonic     # 1 MHz
& $nv curve reset
```

单点小幅偏移可能违反单调，所以这里显式放行；只看读回，不加负载，做完立即 `curve reset`。退出码 0 表示驱动原样保存；退出码 5 表示被取整，`readback_offset_khz` 就是取整后的值（此时已自动撤回）。

### 3.3 锁到该点的频率，加负载

记 F = 第 I 个点当前的 `freq_khz / 1000`（取整到 MHz）。

```powershell
& $nv lock --core F,F
& $nv status            # lock.state 应为 min=max=F（锁表可读时）
# 加负载，记录 30 秒的 clocks.gr，以及 telemetry.core_voltage_uv（每 2 秒跑一次 status）
& $nv lock --release
```

- 写锁的退出码为 0；`verified = true`（锁表可读时）或带警告的 `false`。
- 负载下 `clocks.gr` ≈ F（允许差一个频率档），电压 ≈ V。
- 对比实验：`& $nv curve reset`，锁同样的 F，再加负载。这次的电压应当**高于** V（因为原厂曲线要到更高的电压才达到 F）。两次的电压差，就是这段偏移带来的降压效果。
- 结束后：`& $nv lock --release`，`& $nv curve reset`。

### 3.4 单调性和撤回

```powershell
& $nv curve set --index I=-200000          # 在 I 处制造一个凹坑
```

期望：退出码 4，`error.message` 里含“non-monotonic”，`status` 确认什么都没写。加上 `--allow-nonmonotonic` 可以绕过检查，但这一步不必实际执行。

### 3.5 点偏移范围探测

点偏移的真实范围没有接口可读（未确认第 3 条）。请在**空载**下用 `--point-range-khz` 放宽 nvtune 自己的校验，让驱动来回答。每次写完都会自动读回，不一致就自动撤回；驱动拒绝时退出码为 7，同样已撤回。

负向（选**最低电压**的可编辑点 `I0`，避免影响高频段）：

```powershell
& $nv --point-range-khz -3000000,1000000 curve set --index I0=-1500000
& $nv --point-range-khz -3000000,1000000 curve set --index I0=-2000000
& $nv --point-range-khz -3000000,1000000 curve set --index I0=-2500000
& $nv curve reset
```

正向（同样用 `I0`，它的频率最低，正偏移最安全）：

```powershell
& $nv --point-range-khz -1000000,3000000 curve set --index I0=1000000 --allow-nonmonotonic
& $nv --point-range-khz -1000000,3000000 curve set --index I0=1500000 --allow-nonmonotonic
& $nv curve reset
```

每次记录退出码和读回值：0 表示驱动接受；5 表示被驱动截断（读回值就是截断值）；7 表示被驱动拒绝。正向测试会让 I0 高于后面的点，所以必须加 `--allow-nonmonotonic`。只读回、不加负载。

## 4. 叠加测试（全局 +1000，再给一个点 +100）

**风险提示**：+1000 MHz 全局偏移在负载下几乎一定会崩溃。下面的“读回”部分在空载下做；“实测”部分只用**锁到低频**的轻负载，由你决定是否执行。

```powershell
& $nv offset --core 1000
& $nv curve set --index (Get-TailPoints $nv I 100000)    # I 为 3.1 选的中段点，I 及以上整体 +100 MHz
& $nv curve get > curve_stack.json
```

（只抬单个点会被单调性检查拒绝，所以这里用 3.1 的整段平移。）

在 `curve_stack.json` 里读：

| 问题 | 看什么 |
|---|---|
| 是否叠加 | 第 I 个点的 `residual_khz`：等于 1000000 表示全局偏移也作用在曲线上（叠加）；等于 0 表示曲线状态里看不到全局偏移 |
| 总和是否被截在 +1000 MHz | 第 I 个点的 `total_offset_khz`：1100000 表示没被截；1000000 表示被截 |
| 汇总 | `analysis.stacking`：`residual_khz_min/max`、`max_total_offset_khz`、`interpretation` |
| 写入是否被拒 | `curve set` 若返回 5 或 7，记录 `error.detail`（驱动可能因为总和超限而截断或拒绝点偏移） |

实测（可选，轻负载）：锁到一个低频 `& $nv lock --core 1200,1200`，加轻负载，记录 `core_voltage_uv`。然后依次去掉点偏移（`curve reset`）、去掉全局偏移（`offset --core 0`），每次都记录电压。三次的电压能说明驱动实际按哪条曲线选电压。

恢复：

```powershell
& $nv lock --release
& $nv reset-stock --power-default
```

## 5. 多项写入和整体撤回（apply）

`examples/apply_example.json` 是一个合法的配置。这里先用一个**故意超范围**的文件，确认整份文件被拒、什么都没写：

```powershell
'{"nvtune_apply":1,"power":{"percent":90},"offsets":{"core_mhz":1500}}' | Set-Content bad.json
& $nv apply bad.json            # 期望退出码 4；功耗墙仍为原值
& $nv status
```

然后跑一个合法的组合（数值换成你的实际配置），确认每一步都 `applied`、`verified`：

```powershell
& $nv --dry-run apply examples\apply_example.json
& $nv apply examples\apply_example.json
```

## 6. reset-stock

先把几项都改掉（功耗墙 90 %、核心 +100、显存 +500、按 3.1 把一段尾部 +15000、锁频 1500–2500），然后：

```powershell
& $nv reset-stock --power-default
& $nv status
& $nv curve get > curve_after_reset.json
mVolt+ --status
```

通过标准：
- 退出码 0；`steps` 依次为 `power`、`curve`、`offset_core_p0`、`offset_mem_p0`（以及其他非零 P-state 的偏移）、`lock_release`，全部 `applied`。
- `status`：功耗墙 = 默认值（100 %）；所有 P-state 的核心和显存偏移为 0；`curve.nonzero_offset_points = 0`；`lock.state` 中没有 `max_mhz` / `min_mhz`。
- mVolt+ 显示同样的原厂值。
- `curve_after_reset.json` 和 `curve_g0.json` 比较：各点 `offset_khz` 都为 0，`freq_khz` 与基线一致（允许随温度有一档以内的漂移，见未确认第 13 条）。
- 空载和负载下的频率与测试前的基线一致。
- 最后重启一次驱动，再跑 `curve get`，确认曲线偏移没有在重启后残留（未确认第 9 条）。

## 7. 记录表

| # | 项目 | 结果 | 备注 |
|---|---|---|---|
| 1.1 | `status_layout`（V3 / V1） | | |
| 1.1 | 点数 / 可编辑点数 / 电压步长 / 可编辑电压范围 | | |
| 1.1 | 锁频范围（min / max） | | 对比 mVolt+ 3090 |
| 1.1 | 锁表可读（known） | | |
| 1.2 | 非管理员下读不出的项目 | | |
| 2.1 | 全局 +100 是否反映到 `curve get` 的 `freq_khz` | | |
| 2.2 | 显存 2 倍关系（mVolt+ 显示值） | | |
| 3.1 | 单点写入读回 | | |
| 3.2 | 偏移粒度 | | |
| 3.3 | 锁频负载下的频率 / 电压（有点偏移 vs 无点偏移） | | |
| 3.5 | 点偏移负向极限 / 正向极限（驱动行为：接受、截断、拒绝） | | |
| 4 | `residual_khz`（是否叠加） | | |
| 4 | `total_offset_khz`（是否截在 +1000 MHz） | | |
| 6 | reset-stock 后与基线一致 | | |
| 6 | 驱动重启后曲线偏移是否残留 | | |

这些结果回填到 interfaces.md 的“未确认”一节之后，再决定是否把点偏移范围的默认值从“等于全局范围”改成实测值。
