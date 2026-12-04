# 目标机验证清单

适用对象：RTX 5090（`10DE:2B85`，子系统 `176119DA`，VBIOS `98.02.2e.00.b1`），Windows 11 x64，驱动 617.42。

nvtune 的写入路径只在模拟后端上测过。本清单的目的有两个：一是确认 [interfaces.md](interfaces.md)“未确认”一节（§6）里的每一项；二是回答 prompt 里的关键问题（点偏移和全局偏移的关系、点偏移本身的范围）。

**已完成的部分（feedback_01，2026-12-04，0.1.0 只读）**：第 1.1 节的设备、曲线结构、点数、锁表、锁频范围、电压读数都已在目标机上确认，结果见 interfaces.md §5。最重要的发现是：mVolt+ 的全局 +850 在曲线控制块里表现为每个可编辑点 `offset_khz=850000`，即**全局偏移和逐点偏移是同一份数据**，不是两层叠加。原第 4 节“叠加测试”因此改成了“写入方向测试”（第 4 节）。

**已完成的部分（feedback_02，2026-12-04，0.2.0 写入）**：第 1.3、2.1、2.2、3.1、3.4、3.5、4、5、6 节已在空载下跑过，全部符合预期。另有两个发现，已在 0.2.1 处理：
- 点偏移超过 +1000 MHz 时，驱动照原值存下，但生效频率仍封在 +1000（第 3.5 节）。0.2.0 只比较控制块，所以报成功；0.2.1 写完还比较生效频率，这种情况撤回并返回 5。
- NVML 的全局核心偏移读数不跟随曲线：`curve reset` 后仍读 100（第 4 节 (3)）。

0.2.1 需要复查的只有第 3.1、3.5、4 节，见第 8 节。

每一步都给出命令、要看的字段和通过标准。请把输出原样存档（建议每条命令都 `| Tee-Object` 到日志），不通过时附上完整 JSON。

## 0. 约定与准备

- 所有写命令都要在**管理员** PowerShell 里运行。nvtune 不会自己提权，权限不够时退出码为 3。
- 退出码：`0` 成功；`2` 命令行或 apply 文件有误；`3` 权限不足；`4` 校验拒绝（超范围、不单调、点不存在、同一请求里既改全局核心偏移又改曲线），**这种情况下一次都没写**；`5` 读回不一致（包括多步请求最后的 `final_check` 发现前面的步骤被后面改掉），已全部撤回；`6` **撤回失败，状态不是原样**，立即停下，用 `status` 和 mVolt+ 查看；`7` 驱动调用失败（已撤回）；`8` GPU 选择问题。
- 下文用 `$nv = "C:\path\to\nvtune.exe"`。每条命令只输出一行 JSON；要格式化查看可以 `& $nv status | ConvertFrom-Json | ConvertTo-Json -Depth 20`。
- 测试期间**停掉 mVolt+ 的扫描**，并关闭 Afterburner 以及其他会写频率、曲线的工具。mVolt+ 写的全局偏移就是逐点偏移，会直接改掉 nvtune 写的曲线；Afterburner 写的偏移 NVML 读不到（见 interfaces.md §6 第 6 条），会污染所有结论。
- 开始前先**重启一次驱动**（设备管理器禁用再启用，或 `pnputil /restart-device`），或者至少跑一次 `reset-stock`，让曲线回到零基线。
- 曲线写入**只在空载时进行**（Green Curve 记录过负载下写曲线导致驱动崩溃，见 interfaces.md §6 第 7 条）。需要负载的步骤都是先写好、再加负载。
- 负载用你平时的稳定负载（固定场景、固定分辨率），保证前后可比。监控命令：

```powershell
nvidia-smi --query-gpu=timestamp,pstate,clocks.gr,clocks.mem,power.draw,temperature.gpu,clocks_event_reasons.active --format=csv -lms 500
```

核心电压 nvidia-smi 不显示。用 `& $nv status` 的 `telemetry.core_voltage_uv`，并与 mVolt+ / HWiNFO 对照。

**点偏移是绝对值。** `curve set` 写的是每个点的偏移本身，不是在现有值上加。在全局 +850 的状态下写区段 +120 MHz，区段内的点会从 +850 降到 +120，区段下面仍是 +850 的点会比区段高，单调性检查会拒绝。所以下面所有曲线测试都从零基线开始。

## 1. 只读检查

### 1.1 设备与范围（已由 feedback_01 确认，换版本后复查即可）

```powershell
& $nv list
& $nv status
& $nv curve get > curve_g0.json
mVolt+ --status          # 同一时刻的对照
```

| 检查项 | 字段 | 期望（括号里是 feedback_01 实测） |
|---|---|---|
| 设备 | `device.pci_device_id` / `pci_subsystem_id` / `vbios` / `driver_version` | `0x2B8510DE` / `0x176119DA` / `98.02.2E.00.B1` / `617.42` |
| 功耗墙 | `power.default_mw`、`min_percent`、`max_percent` | 575000、69、104（和 mVolt+ 一致） |
| 核心偏移范围 | `offsets.pstates[pstate=0].core.min_mhz/max_mhz` | −1000 / 1000 |
| 显存偏移范围 | `offsets.pstates[0].mem.nvml_min_mhz/nvml_max_mhz` 和 `min_mhz/max_mhz` | −2000/6000 和 −1000/3000 |
| 锁频范围 | `lock.range` | （180–3090，与 mVolt+ 一致） |
| 锁表 | `lock.state.known` | （`true`，读到 mVolt+ 的上限 2950） |
| 曲线结构 | `status_layout`、`base_tuple_supported` | （`status_v3`、`true`） |
| 点数 | `point_count`、`editable_count` | （132、127；电压 450–1240 mV，步长 5 或 10 mV） |
| 单调 | `analysis.monotonic` | 原厂曲线应为 `true` |
| 叠加判定 | `analysis.stacking.verdict` | 零基线时为 `global_zero`；有全局偏移时见第 4 节 |
| 实时读数 | `telemetry.*` | （电压轨 0.910 V，与 HWiNFO 一致） |

### 1.2 权限

在**非管理员** PowerShell 里再跑一次 `& $nv status` 和 `& $nv curve get`。记录哪些项目读不出来、各自的错误（interfaces.md §6 第 4 条）。写命令在非管理员下应当立即返回退出码 3，且不做任何写入：

```powershell
& $nv power --percent 100      # 非管理员：期望退出码 3，error.kind = "permission"
```

### 1.3 dry-run

```powershell
& $nv --dry-run power --percent 90
& $nv --dry-run offset --core 100 --mem 500
& $nv --dry-run lock --core 1500,2500
& $nv --dry-run curve set --point 850000=15000
& $nv --dry-run curve set --from-uv 850000 --to-uv 900000 --offset-khz 60000
& $nv --dry-run reset-stock --power-default
```

通过标准：每条退出码 0，`writes_performed = 0`，`steps[*].status = "planned"`，`before` 与 `status` 里的当前值一致。区段写入那条会额外给出 `curve_auto_raised`（被抬高的点）。之后再跑一次 `status`，确认什么都没变。

## 2. 全局偏移

### 2.1 核心

```powershell
& $nv reset-stock --power-default        # 零基线
& $nv curve get > curve_g0.json
& $nv offset --core 100
& $nv status
& $nv curve get > curve_g100.json
```

- 退出码 0，`steps[0].readback.mhz = 100`，`verified = true`。
- `status` 里 P0 的 `core.mhz = 100`；mVolt+ 也显示 +100。
- 记录其他 P-state 的 `core.mhz` 是否随之变化（nvtune 只写 P0）。
- `curve_g100.json`：每个可编辑点的 `offset_khz` 是否都变成 100000（区分 interfaces.md §5 第 4 条的 a/b：是 → NVML 写入会改写每个点）；对应地 `analysis.stacking.verdict` 为 `global_is_per_point`（a），或 `point_only`（b：点偏移仍为 0，NVML 的值不作用于曲线）。
- 加负载，用 nvidia-smi 记录 `clocks.gr`，和偏移为 0 时同一负载的读数比较（在功耗和温度不限制的前提下，应约高 100 MHz）。

恢复：`& $nv offset --core 0`，再用 `status` 和 `curve get` 确认点偏移也回到 0。

### 2.2 显存

```powershell
& $nv offset --mem 500          # mVolt+ 刻度，NVML 写入 1000
& $nv status
```

- `readback.nvml_mhz = 1000`、`readback.mhz = 500`。
- **mVolt+ 应显示 +500**，用来确认 2 倍关系（interfaces.md §6 第 9 条）。如果 mVolt+ 显示 +1000，说明关系相反，立即反馈。
- 负载下 `clocks.mem` 的变化：记录 nvidia-smi 显示的增量是 500 还是 1000。

恢复：`& $nv offset --mem 0`。

## 3. 曲线点

### 3.1 区段写入并读回

从 `curve_g0.json` 里选一个中段的可编辑点，例如电压 850 mV 的点，记下它的 `index`、`voltage_uv`、`base_freq_khz`。下文记作 `V`、`I`。

```powershell
& $nv curve set --from-uv 850000 --to-uv 900000 --offset-khz 60000
& $nv curve get > curve_r60.json
```

- 退出码 0，`steps[0].readback` 写着“all N editable points match; M written point(s) run at base + offset”（0.2.1 起，后半句表示写过的点生效频率也对得上）。
- 区段内（850–900 mV）各点 `offset_khz = 60000`，`freq_khz` 比基线高约 60 MHz（按 15 MHz 网格取整，`residual_khz` 在 −15000 到 0 之间）。
- 区段以上：`curve_auto_raised` 列出的点被抬到区段最高点的预测频率，其余点不变；区段以下各点不变。`analysis.monotonic = true`。
- 如果退出码是 5：要么驱动没按原值保存（`error.detail.steps[0].readback` 是不一致的点和驱动实际存的值，interfaces.md §6 第 2 条），要么存了但没按 base + offset 运行（readback 里有 `clamped_points`，列出每个点实际生效的 `effective_offset_khz`）。两种情况都确认 `rollback.ok = true`、曲线已恢复。
- 再跑 `status`，记录 P0 的 `core.mhz` 是否被这次逐点写入改变（§6 第 3 条）。

对照（关闭自动抬高）：

```powershell
& $nv curve reset
& $nv curve set --from-uv 850000 --to-uv 900000 --offset-khz 60000 --no-raise-above    # 期望 0
& $nv curve reset
& $nv curve set --from-uv 850000 --to-uv 900000 --offset-khz 120000 --no-raise-above   # 期望 4
& $nv --dry-run curve set --from-uv 850000 --to-uv 900000 --offset-khz 120000          # 期望 0，curve_auto_raised 含 910 mV 的点
```

`--no-raise-above` 只在区段上方的点会低于区段最高点时才拒绝。目标机原厂曲线 900 mV 是 2002 MHz，910 mV 是 2092 MHz：+60 后是 2062，仍低于 2092，所以接受是对的（feedback_02；0.2.0 的清单把这条写成了 4，是清单写错了）。+120 后是 2122，高于 2092，所以应当被拒（4，non-monotonic），什么都不写；不加 `--no-raise-above` 时，910 mV 的点会被抬到 +30 MHz。

单点写入同样要测一次：`& $nv curve set --point V=15000`。单独抬高一个中间点通常会高过它上面那个点，nvtune 会拒绝（退出码 4），这是预期行为；如果 I 和 I+1 之间的间隔大于 15 MHz，则会成功，两种结果都记录下来。

### 3.2 粒度探测（可选，空载、只读回）

```powershell
& $nv curve reset
& $nv curve set --point V=7500 --allow-nonmonotonic     # 不是 15 MHz 的整数倍
& $nv curve set --point V=1000 --allow-nonmonotonic     # 1 MHz
& $nv curve reset
```

单点小幅偏移可能违反单调，所以这里显式放行；只看读回，不加负载，做完立即 `curve reset`。退出码 0 表示控制块原样保存（生效频率仍会按 15 MHz 取整，这已确认）；退出码 5 表示控制块里的值也被取整，`readback_offset_khz` 就是取整后的值（此时已自动撤回）。

### 3.3 锁到该点的频率，加负载

记 F = 第 I 个点当前的 `freq_khz / 1000`（取整到 MHz）。

```powershell
& $nv lock --core F,F
& $nv status            # lock.state 应为 min=max=F
# 加负载，记录 30 秒的 clocks.gr，以及 telemetry.core_voltage_uv（每 2 秒跑一次 status）
& $nv lock --release
```

- 写锁的退出码为 0；`verified = true`。
- 负载下 `clocks.gr` ≈ F（允许差一个频率档），电压 ≈ V。
- 对比实验：`& $nv curve reset`，锁同样的 F，再加负载。这次的电压应当**高于** V（因为原厂曲线要到更高的电压才达到 F）。两次的电压差，就是这段偏移带来的降压效果。
- 结束后：`& $nv lock --release`，`& $nv curve reset`。

### 3.4 单调性和撤回

```powershell
& $nv curve set --index I=-200000          # 在 I 处制造一个凹坑
```

期望：退出码 4，`error.message` 里含“non-monotonic”，`status` 确认什么都没写。加上 `--allow-nonmonotonic` 可以绕过检查，但这一步不必实际执行。

### 3.5 点偏移范围探测（能否超过 +1000）

点偏移的真实范围没有接口可读（interfaces.md §6 第 1 条）。因为全局即逐点，“全局 + 点偏移总和是否截在 +1000”这个问题就变成“单个点能否超过 +1000”。请在**空载**下用 `--point-range-khz` 放宽 nvtune 自己的校验，让驱动来回答。每次写完都会自动读回，不一致就自动撤回；驱动拒绝时退出码为 7，同样已撤回。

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

每次记录退出码和读回值：0 表示驱动接受，并且这个点确实按 base + offset 运行；5 表示被驱动截断，已撤回。截断有两种：一种是控制块里存的值就被改了（readback 是驱动存的值）；另一种是值照原样存下，但生效频率没有跟上（readback 里有 `clamped_points`，`effective_offset_khz` 就是实际生效的偏移）。7 表示被驱动拒绝。正向测试会让 I0 高于后面的点，所以必须加 `--allow-nonmonotonic`。只读回、不加负载。

feedback_02 实测（0.2.0）：控制块里正负值都照原样存下；正向的生效偏移封在 +1000（点 0 写 +1500，生效 +997；点 70 写 +1200，生效 +997）。负向那三次没有读生效频率。点 0 的原厂频率只有 180 MHz，偏移 −1500 以后算出来是负数，0.2.1 很可能对这三次都返回 5，请记录各点的 `effective_offset_khz`。

`--point-range-khz` 只放宽 nvtune 自己的检查。超过 NVML 核心偏移范围（±1000 MHz）的值，驱动会存下，但不会生效。dry-run 时会给出警告，实际写入会被撤回（5）。

## 4. 写入方向测试（全局 ↔ 逐点）

feedback_01 已经确认两者是同一份数据（interfaces.md §5 第 4 条）。这一节确认谁会改写谁，全部在空载下做，只读回、不加负载。

```powershell
& $nv reset-stock --power-default
& $nv offset --core 100
& $nv curve get > dir_1.json          # (1) 各点 offset_khz 是否都 = 100000？
& $nv curve set --from-uv 850000 --to-uv 900000 --offset-khz 150000
& $nv status > dir_2.json             # (2) P0 core.mhz 还是 100 吗？
& $nv curve reset
& $nv status > dir_3.json             # (3) P0 core.mhz 变成 0 了吗？
& $nv offset --core 0
```

feedback_02 的结果：(1) 是；(2) 仍是 100；(3) **仍是 100**，要等 `offset --core 0` 才回到 0。所以 NVML 的全局读数只是“最近一次全局写入的值”，曲线写入不会更新它。0.2.1 起：
- `status` 的 `offsets.core_note` 写明了这一点，并在 `curve` 下给出 `offset_khz_min` / `offset_khz_max`。
- `curve get` 的 `analysis.stacking.global_reading_matches_points` 为 `false`。这种情况下 verdict 不会判为 `global_is_per_point`，而是 `point_only`，`interpretation` 会说明 NVML 读数已经过时。

另外确认 nvtune 会拒绝把两者放进同一个请求：

```powershell
'{"nvtune_apply":1,"offsets":{"core_mhz":100},"curve":{"points":[{"voltage_uv":850000,"offset_khz":15000}]}}' | Set-Content both.json
& $nv apply both.json      # 期望退出码 4，message 含 "same request"，什么都没写
```

## 5. 多项写入和整体撤回（apply）

`examples/apply_example.json` 和 `examples/apply_range_example.json` 是合法的配置（注意 apply 文件里 `offsets.core_mhz` 和 `curve` 不能同时出现）。这里先用一个**故意超范围**的文件，确认整份文件被拒、什么都没写：

```powershell
'{"nvtune_apply":1,"power":{"percent":90},"offsets":{"core_mhz":1500}}' | Set-Content bad.json
& $nv apply bad.json            # 期望退出码 4；功耗墙仍为原值
& $nv status
```

然后跑一个合法的组合（数值换成你的实际配置），确认每一步都 `applied`、`verified`，并且 `final_check` 里每一步都是 `ok`：

```powershell
& $nv --dry-run apply examples\apply_example.json
& $nv apply examples\apply_example.json
```

## 6. reset-stock

先把几项都改掉（功耗墙 90 %、核心 +100、显存 +500、锁频 1500–2500）。核心偏移和曲线不能一起改，所以曲线这一项用单独的命令按 3.1 写一段区段，或者直接用 mVolt+ 设一个全局偏移（它会表现为每个点的偏移）。然后：

```powershell
& $nv reset-stock --power-default
& $nv status
& $nv curve get > curve_after_reset.json
mVolt+ --status
```

通过标准：
- 退出码 0；`steps` 依次为 `power`、`curve`、`offset_core_p0`、`offset_mem_p0`（以及其他非零 P-state 的偏移）、`lock_release`，全部 `applied`；`final_check` 全部 `ok`。
- `status`：功耗墙 = 默认值（100 %）；所有 P-state 的核心和显存偏移为 0；`curve.nonzero_offset_points = 0`；`lock.state` 中没有 `max_mhz` / `min_mhz`。
- mVolt+ 显示同样的原厂值。
- `curve_after_reset.json` 和 `curve_g0.json` 比较：各点 `offset_khz` 都为 0，`freq_khz` 与基线一致（允许随温度有一档以内的漂移，见 interfaces.md §6 第 8 条）。
- 空载和负载下的频率与测试前的基线一致。
- 最后重启一次驱动，再跑 `curve get`，确认曲线偏移没有在重启后残留（§6 第 5 条）。

## 7. 记录表

| # | 项目 | 结果 | 备注 |
|---|---|---|---|
| 1.1 | 设备 / 范围 / 曲线结构 / 锁表 | 已确认（feedback_01） | 换驱动后复查 |
| 1.2 | 非管理员下读不出的项目 | | |
| 1.3 | dry-run 不写 | 通过（feedback_02） | |
| 2.1 | `offset --core 100` 后各点 `offset_khz` 是否都 = 100000 | 是（feedback_02） | |
| 2.2 | 显存 2 倍关系（mVolt+ 显示值） | 成立（feedback_02） | +500 显示，NVML 1000 |
| 3.1 | 区段写入读回、自动抬高的点数、写后 NVML P0 读数 | 通过（feedback_02） | 0.2.1 复查 readback 文字 |
| 3.1 | `--no-raise-above` +60 接受 / +120 拒绝 | +60 接受（feedback_02）；+120 拒绝（0.2.1） | |
| 3.1 | 单点写入（被拒 / 成功） | 成功（feedback_02） | |
| 3.2 | 控制块偏移粒度 | | |
| 3.3 | 锁频负载下的频率 / 电压（有点偏移 vs 无点偏移） | | |
| 3.4 | 制造凹坑被拒 | 通过（feedback_02） | |
| 3.5 | 正向极限 | 控制块照存，生效封在 +1000（feedback_02） | 0.2.1：+1500 / 点 70 +1200 都返回 5，生效 +997，已撤回 |
| 3.5 | 负向极限 | 控制块照存（feedback_02） | 0.2.1：−1500 返回 5，freq 7 MHz，生效 −173，已撤回 |
| 4 | 写入方向 (1)(2)(3) | 是 / 100 / 100（feedback_02） | NVML 读数不跟随曲线 |
| 4 | 全局 + 曲线同一请求被拒 | 通过（feedback_02） | |
| 5 | 超范围 apply 被拒 | 通过（feedback_02） | |
| 6 | reset-stock 后与基线一致 | 通过（feedback_02） | |
| 6 | 驱动重启后曲线偏移是否残留 | | |

这些结果回填到 interfaces.md §6 之后，再决定是否把点偏移范围的默认值从“等于全局范围”改成实测值。feedback_02 的结论是维持现状：+1000 就是生效上限。

## 8. 0.2.1 复查（空载，只读回）

已完成（2026-12-04，`log_021.jsonl`），全部符合预期。

```powershell
& $nv version                                                                     # 0.2.1
& $nv reset-stock --power-default
& $nv curve set --from-uv 850000 --to-uv 900000 --offset-khz 60000                  # 0；readback 含 "run at base + offset"
& $nv curve reset
& $nv curve set --from-uv 850000 --to-uv 900000 --offset-khz 120000 --no-raise-above   # 4
& $nv --point-range-khz -1000000,3000000 curve set --index I0=1000000 --allow-nonmonotonic   # 0
& $nv curve reset
& $nv --point-range-khz -1000000,3000000 --dry-run curve set --index I0=1500000 --allow-nonmonotonic   # 0，warnings 含 "NVML core offset range"
& $nv --point-range-khz -1000000,3000000 curve set --index I0=1500000 --allow-nonmonotonic   # 5，clamped_points[0].effective_offset_khz ≈ 997000，rollback.ok
& $nv --point-range-khz -3000000,1000000 curve set --index I0=-1500000              # 记录退出码和 effective_offset_khz
& $nv curve get                                                                   # I0 的 offset_khz 应已回到 0
& $nv offset --core 100
& $nv curve reset
& $nv curve get                 # stacking.verdict = point_only，global_reading_matches_points = false
& $nv status                    # offsets.core_note 存在；curve.offset_khz_max = 0
& $nv reset-stock --power-default
```

## 9. 0.3.0 VBIOS override（request_03）

程序文件名是 `nvtune-0.3.1.exe`（0.3.0 的 9.1 已跑过，见下），和扫描用的 `nvtune.exe`（0.2.1）分开放。下文用 `$nv3 = "C:\path\to\nvtune-0.3.1.exe"`。

**结果（2026-12-04）：override 已在目标机上生效**，核心偏移范围 −1000..2000，+1000 以上的点偏移实际生效，见 9.7。

**0.3.0 的 9.1 结果**：读出 458,240 字节，`parsed=false`（“the image at 0x37400 has an invalid length”）。原因是 NvAPI 返回的是驱动保留的那部分镜像，只到最后一个镜像（NPDS）的中间。0.3.1 能解析这种读出；但 override 必须是完整的镜像链，所以 `set` 需要 `--rom` 提供完整 ROM。详见 override_mechanism.md §4a。机制和设计见 [override_mechanism.md](override_mechanism.md)。

对扫描的影响：9.1、9.2 是只读的，随时可以跑（`dump` 只调用一次 NvAPI 读镜像，不写显卡）。9.3 只写注册表，**重启前对显卡没有任何影响**。9.4 需要重启 Windows，会打断扫描，重启前请先和用户确认。

### 9.1 只读：镜像能否解析（管理员 PowerShell）

```powershell
& $nv3 version                       # 0.3.0
& $nv3 override dump                 # 存到 %ProgramData%\nvtune\override\dumps\
& $nv3 override status
& $nv3 override status --offline
```

`dump` 要记录的字段：
- `image.size`、`image.possibly_cut_short`（为 true 说明读出填满了 1,024,000 字节，可能被截断）；
- `image.parsed`，为 false 时记下 `image.parse_error` 的原文；
- `image.chain.size`、`image.chain.trailing_bytes`、`image.images` 里四个镜像的起止和 PCI ID；
- `image.gpc_offset_range`（预期 −1000..1000，与 `status` 的 NVML P0 核心范围相同）、`image.clock_offset_ranges` 全部 9 行；
- `image.integrity.valid`（预期 true）、`bad_object_ids`、`directory_sha384_ok`、`image_checksums_ok`。

`status` 预期 `state: "none"`、`registry.override_owner: "none"`、`adapter.driver_key` 以 `\0000` 结尾；记下 `current_boot.boot_id`（为 null 时 nvtune 改用开机时间判断是否重启过）。`status --offline` 预期 `backend: "none"`，找到同一个适配器。

`parsed` 为 false、`integrity.valid` 为 false、或 GPC 范围与 NVML 不一致时**到此为止**，把 JSON 发给我。`set` 在这些情况下也会拒绝（退出码 4），不会写任何东西。

### 9.1a 0.3.1 复查读出（只读）

```powershell
& $nv3 override dump
& $nv3 override set --core-max-mhz 2000 --dry-run    # 预期退出码 4，kind = rom_required
```

`dump` 预期：`image.parsed = true`，`image.chain.complete = false`，`declared_size = 875520`，`gpc_offset_range` −1000..1000，`integrity.consistent_so_far = true`，`objects_not_in_readout = [54,135,136,158,84]`。

### 9.1b 取得完整 ROM（需要用户决定）

目标机上没有能导出完整 ROM 的工具。可选的办法（都只读显卡，但都要在目标机上新装或下载东西，所以要先问用户）：
- GPU-Z 的 “Save BIOS”（或 `nvflash --save card.rom`）；
- 或者从 TechPowerUp VBIOS 库下载同一块卡（子系统 176119DA）、同一版本 98.02.2E.00.B1 的 ROM。nvtune 会用正在运行的读出逐字节核对前 458,240 字节，并用读出里的对象哈希核对其余对象，不是这张卡的镜像会被拒绝。

拿到文件后先只读检查：

```powershell
& $nv3 override inspect --rom card.rom --core-max-mhz 2000
```

预期：`image.chain.complete = true`，`image.integrity.valid = true`，`gpc_offset_range` −1000..1000，`override_preview.gpc_offset_range` −1000..2000，`override_preview.integrity.valid = true`。

### 9.2 只读：dry-run

```powershell
& $nv3 override set --core-max-mhz 2000 --rom card.rom --dry-run
```

预期退出码 0，`dry_run: true`，并且：
- `base_image.source` 以 `rom_file` 开头；`base_image.rom_check.compared_with_running_bytes = 458240`，`objects_beyond_that_checked_by_sha384 = 5`，`bytes_beyond_that_outside_objects` 约 440；
- `base_image.gpc_offset_range` = −1000..1000，`override_image.gpc_offset_range` = −1000..2000；
- `override_image.changed_bytes` 约 100（2 字节范围 + 48 字节对象哈希 + 48 字节目录摘要 + 2 个校验和字节）；
- `override_image.repairs` 有一条 `object_sha384`、一条 `directory_sha384`、两条 `additive_checksum`；
- `override_image.integrity.valid = true`；
- `registry_writes` 只有 `NvtuneVbiosOverride` 和 `vbios` 两项；
- `restore` 里给出离线撤回命令。

### 9.3 写注册表（不影响正在运行的显卡）

```powershell
& $nv3 override set --core-max-mhz 2000 --rom card.rom
& $nv3 override status                   # state = pending_restart，restarted_since_write = false
& $nv3 override verify                   # 退出码 0，state = pending_restart，不删除任何东西
reg query "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0000" /v NvtuneVbiosOverride
Get-ChildItem "$env:ProgramData\nvtune\override" -Recurse | Select-Object FullName, Length
```

预期 `set` 退出码 0、`written: true`、`restart_required: true`；备份目录里有 `original.rom`、`override.rom`、`nvapi-image.bin`、`restore.reg`、`manifest.json`。记下 `backup_dir`。

到这里如果想放弃，直接 `& $nv3 override remove`。只要还没重启过 Windows，驱动就没读过这份镜像，删掉即可，不需要再重启。

### 9.4 重启 Windows（先和用户确认），然后核对

快速启动已关闭，关机再开机和重启都算完整启动。重启后：

```powershell
& $nv3 override verify
& $nv3 override status
& $nv3 status                            # ranges 里核心偏移范围
```

三种结果：
1. `verify` 退出码 0、`state: "active"`：`checks.nvml_range_matches` 和 `checks.running_image_matches_stored` 都是 true，NVML P0 核心范围是 −1000..2000。继续 9.5。
2. `verify` 退出码 5、`kind: "override_not_applied"`：驱动没有按预期运行这份镜像，nvtune 已经删掉两个值。记下 `error.detail.checks` 整段（尤其是 NVML 范围和 `running_image` 的 GPC 范围、sha256），再重启一次，`override status` 应为 `none`。
3. 显卡起不来（黑屏、设备管理器 Code 43、NVML 加载失败）：
   - 能进桌面：管理员 PowerShell 里 `& $nv3 override remove --offline`，然后重启；
   - 进不了桌面：在登录界面按住 Shift 点“重启”（或连续三次启动失败后自动进入恢复环境）→ 疑难解答 → 高级选项 → 启动设置 → 4，进入**安全模式**，同样运行 `override remove --offline`；或双击备份目录里的 `restore.reg`；或 `reg delete`（命令在 `set` 输出的 `restore` 里）；
   - 都不行：WinRE 命令提示符里 `reg load HKLM\OFF C:\Windows\System32\config\SYSTEM`，删 `HKLM\OFF\ControlSet001\Control\Class\{4d36e968-e325-11ce-bfc1-08002be10318}\0000` 下的 `vbios` 和 `NvtuneVbiosOverride`，再 `reg unload HKLM\OFF`。

### 9.5 生效测试（空载，短时间）

先确认 0.2.1 发现的 +1000 生效上限是否随 override 移动：

```powershell
& $nv3 reset-stock --power-default
& $nv3 curve set --from-uv 850000 --to-uv 900000 --offset-khz 1100000 --dry-run   # 范围现在应允许 +1100
& $nv3 curve set --from-uv 850000 --to-uv 900000 --offset-khz 1100000
& $nv3 curve get
& $nv3 curve reset
& $nv3 offset --core 1100
& $nv3 curve get
& $nv3 offset --core 0
```

记录：
- 区段写入的退出码。0 且 readback 写着 “run at base + offset”，说明 +1100 真的生效了；5 且 `clamped_points` 的 `effective_offset_khz` ≈ 1000000，说明生效上限还在 +1000；
- `offset --core 1100` 之后 `curve get` 里可编辑点的 `offset_khz` 和 `points_clamped`。

稳定性和温度由扫描负责，这里只确认机制。电压上限没有动。

### 9.6 撤回测试

```powershell
& $nv3 override remove --offline --dry-run   # 离线路径能找到适配器，would_remove 列出两个值
& $nv3 override remove
& $nv3 override status                       # registry 里两个值都没了；state = none
```

再重启一次 Windows，然后 `& $nv3 status`，NVML P0 核心范围应回到 −1000..1000。

### 9.7 记录表

| # | 项目 | 结果 | 备注 |
|---|---|---|---|
| 1 | `dump`：size / chain.complete / parsed / GPC 范围 / integrity | 0.3.0：458240，parsed=false（读出不完整） | 0.3.1 复查 |
| 1b | ROM 来源和 `inspect` 结果 | TechPowerUp 273696（整片 Flash，链从 0x38000 开始，前 458240 字节与读出相同）；inspect valid，预览改 100 字节 | |
| 2 | `status`：state / driver_key / boot_id | | |
| 3 | `set --dry-run`：changed_bytes / repairs / integrity | 100 / 4 处 / valid；rom_check 458240 + 5 个对象 + 439 字节 | |
| 4 | `set`：退出码 / backup_dir | 0 / 20261204-173957 | 12:39:57 |
| 5 | 重启后 `verify`：退出码 / state / NVML 范围 | 0 / active / 所有 P 状态核心 −1000..2000，显存不变 | boot_id 580→581；重启后读出是完整的 875520 字节（sha 5790263b…），与写入的一致 |
| 6 | +1000 以上的点偏移是否生效 | 生效：点 0 / 点 70 +1200、点 70 +1500 都 “run at base + offset”；全局 +1200 时 1 GHz 以上各点生效偏移 1200 | 用 0.2.1 测 |
| 7 | `remove` + 重启后 NVML 范围 | | |


## 10. 0.4.0 fabric（request_04）

程序文件名 `nvtune-0.4.0.exe`，下文用 `$nv4 = "C:\path\to\nvtune-0.4.0.exe"`。0.4.0 的其他命令和 0.3.1 相同，gpuctl 可以整体换成它；但请先跑完 10.1，因为 `status` 现在也会调用 ClkDomains 读接口和 `CLK_MEASURE`（不读 VBIOS，不调用 PropRels）。

这一版**只写 XBAR / SYS 时钟偏移**。vdemand 和 MSVDD 比例的写入要等 10.2 的标定结果，下一版再开放。机制和出处见 interfaces.md §7。

全部在空载下做，不打断正在跑的扫描（10.1 是只读的，随时可以跑）。

### 10.1 只读（管理员 PowerShell）

```powershell
& $nv4 version                 # 0.4.0
& $nv4 fabric status
& $nv4 fabric dump             # 存到 %ProgramData%\nvtune\override\fabric-dumps\<时间>\
& $nv4 status                  # 看新增的 fabric 一节；其余字段和 0.3.1 相同
```

`fabric status` 预期：
- `clk_domains.version_word = "0x000261A4"`，`layout = "v2 (pinned)"`（没有 `layout_error`）；
- `clk_domains.xbar.range` 和 `sys.range` 是 −1000..1000，`source` 是 “running VBIOS clock table, row 1 / row 3”；
- `entries` 8 项，`marker` 都是 `0x0000000F`；在没用过 mVolt+ 的 fabric 设置时，`freq_offset_khz`、`field_0x118`、`field_0x11c` 应当都是 0（不是 0 就记下来，可能是 mVolt+ 以前留下的）；
- `prop_rels.info.version_word = "0x00015798"`，`prop_rels.control.version_word = "0x0001075C"`，两边的 `stock_ratio_offsets` 各至少有一个位置；
- `measured.gpc_khz / xbar_khz / sys_khz` 是合理的频率（空载时都不高）。

任何一项调用报错（例如 `NVAPI_INCOMPATIBLE_STRUCT_VERSION`）或布局不对，到此为止，把 JSON 和 dump 目录发给我。这种情况下 `fabric set` 会拒绝，不会写。

### 10.2 标定：用 mVolt+ 作对照，找出 vdemand 和比例的字段（需要用户同意）

调用方的 gpuctl 已不再用 mVolt+。这里只是**一次性的空载标定**：让 mVolt+ 写一个已知的值，nvtune 只读，比较前后的原始块，就知道 mVolt+ 改的是哪个字段，不需要反编译。所有值都是“降”的方向，幅度很小，每项写完马上归零。是否做由你和用户决定；不做的话，vdemand 和比例这几项就先跳过。

顺序（每一步都是“mVolt+ 设一项 → `fabric dump --out` → mVolt+ 把这一项设回原厂”）：

| 步 | mVolt+ 设置 | dump 目录 |
|---|---|---|
| 0 | （不动，原厂） | `C:\fab\00_stock` |
| 1 | XBAR 偏移 −15 MHz | `C:\fab\01_xbar_off` |
| 2 | SYS 偏移 −30 MHz | `C:\fab\02_sys_off` |
| 3 | core vdemand −10 mV | `C:\fab\03_core_vd` |
| 4 | xbar vdemand −20 mV | `C:\fab\04_xbar_vd` |
| 5 | sys vdemand −30 mV | `C:\fab\05_sys_vd` |
| 6 | MSVDD 时钟比例 0.85 | `C:\fab\06_ratio` |
| 7 | 全部回原厂之后 | `C:\fab\07_stock_again` |

```powershell
& $nv4 fabric dump --out C:\fab\00_stock
# mVolt+ 设第 1 项，然后：
& $nv4 fabric dump --out C:\fab\01_xbar_off
# mVolt+ 把第 1 项设回 0，再做下一项……
```

mVolt+ 的命令行参数名（`--xbar-offset`、`--sys-offset`、`--core-vdemand`、`--xbar-vdemand`、`--sys-vdemand`、`--msvdd-clock-ratio`）以你手上的版本为准。每一步只改一项，这样差异只来自这一项。dump 目录必须是新的（nvtune 不覆盖已有文件）。

要发给我的：8 个 dump 目录（每个 3 个 `.bin`）和每一步 mVolt+ 的完整输出。预期第 1、2 步只有 `clk_domains_control.bin` 里第 1 / 3 项的 `+0x114` 变（`-15000` / `-30000`），这同时验证了 0.4.0 已经在写的字段；第 3–5 步告诉我 vdemand 在哪个字段、单位是什么；第 6 步告诉我比例在 `prop_rels_control.bin` 的哪个位置；第 7 步应当和第 0 步逐字节相同。

### 10.3 nvtune 写 XBAR / SYS（空载）

```powershell
& $nv4 --dry-run fabric set --xbar-mhz -15
& $nv4 fabric set --xbar-mhz -15             # 预期 0；steps[0].readback.xbar_khz = -15000
& $nv4 fabric dump --out C:\fab\11_nvtune_xbar
& $nv4 fabric set --xbar-mhz 0
& $nv4 fabric set --sys-mhz -30
& $nv4 fabric set --sys-mhz 0
& $nv4 curve get                             # 曲线点偏移和写入前相同
```

做过 10.2 的话，`11_nvtune_xbar\clk_domains_control.bin` 应当和 `01_xbar_off` 的同名文件 sha256 相同（nvtune 和 mVolt+ 写出的是同一块数据）。

退出码 5 时看 `error.detail.steps[0].readback`：`other_changed_dwords` 表示驱动改了块里别的字，`message` 里提到 curve 表示这次写入改动了核心曲线。两种情况都已经撤回，把 JSON 发给我。

可选（由你决定是否在负载下做）：锁住核心频率加轻负载，`fabric set --xbar-mhz 100`，看 `fabric status` 的 `measured.xbar_khz` 是否约高 100 MHz，然后设回 0。

### 10.4 reset-stock 和锁频下限

```powershell
& $nv4 fabric set --xbar-mhz -15
& $nv4 reset-stock --power-percent 90        # 输出里有 fabric_clocks 一步；之后 fabric status 的 xbar 为 0
& $nv4 lock --core 180,2722                  # 下限写最低值
& $nv4 status                                # lock.state：max 2722，min 180；空载 telemetry.core_mhz 应当照样降下来
& $nv4 lock --release
```

`lock --core 0,2722` 会因为低于允许范围（180）被拒绝，退出码 4，这是预期的。

### 10.5 记录表

结果来自 调用方在目标机上的空载测试（2026-12-04 15:34 前后）。标定的 dump 我逐字比较过。

| # | 项目 | 结果 | 备注 |
|---|---|---|---|
| 1 | `fabric status`：版本字 / layout / 范围 / 标记 / 电压字段 / 比例位置 / 实测频率 | 通过 | 三个块读取成功，版本字符合；`0xE660` 在信息块 `0x8F0`、控制块 `0x68`；原厂时电压字段都是 0 |
| 2 | `status` 的 fabric 一节 | 通过 | |
| 3 | 标定 1–2：XBAR / SYS 偏移改的字段 | 通过 | `0x53C` = −15000，`0xB44` = −30000（与 0.4.0 写的字段相同） |
| 4 | 标定 3–5：vdemand 改的字段和数值 | 已确定 | core `0x23C`（第 0 项 `+0x118`）= −10000；xbar `0x544`（第 1 项 `+0x11C`）= −20000；sys `0xB4C`（第 3 项 `+0x11C`）= −30000；单位 µV |
| 5 | 标定 6：比例改的位置和数值 | 已确定 | 控制块 `0x68`：58976 → 55706（0.85，U16.16）；信息块不变 |
| 6 | 标定 7 与 0 是否逐字节相同 | 是 | 三个块的 SHA-256 都相同 |
| 7 | 10.3 nvtune 写 XBAR / SYS：退出码 / 读回 / 曲线不变 / 与 mVolt+ 的块是否相同 | 通过 | 退出码 0，读回 −15000，曲线点偏移不变；`11_nvtune_xbar` 与 `01_xbar_off` 的 ClkDomains 块逐字节相同 |
| 8 | 10.4 reset-stock、锁频下限 180 时空载是否降频 | 通过 | reset-stock 把 fabric 归零，功耗墙 517.5 W；`lock --core 0,2722` 退出码 4（预期）；`lock --core 180,2722` 后空载 P8 / 180 MHz / 0.80 V；释放后 min / max 为 null |

另外在 gpuctl 的实际使用中发现：一个 apply 文件里同时有曲线和 `offsets.mem_mhz` 时，显存偏移的写入把 127 个曲线点都冲回去了，最后复查发现后整体撤回，退出码 5。0.4.1 已处理，见 interfaces.md §8 和下面的 11.4。

## 11. 0.4.1：vdemand、MSVDD 比例，以及显存偏移不再冲掉曲线

程序文件名 `nvtune-0.4.1.exe`，下文用 `$nv41 = "C:\path\to\nvtune-0.4.1.exe"`。和 0.4.0 相比：

- `fabric set` 和 apply 的 `fabric` 一节开放 `--core-vdemand-mv` / `--xbar-vdemand-mv` / `--sys-vdemand-mv`（`core_vdemand_mv` 等，−300..0）和 `--msvdd-clock-ratio`（`msvdd_clock_ratio`，0.5..1.3），写入 10.2 标定出的字段；
- `reset-stock` 也把 vdemand 归零、把比例恢复成驱动默认值；
- `status` 的 `fabric` 一节增加 `voltage_demand` 和 `msvdd_clock_ratio`；
- 显存偏移写入时，曲线被驱动连带改动的点会被写回。

其他命令和 0.4.0 相同。全部在空载下做；写入幅度都很小，写完马上归零。

### 11.1 只读（管理员 PowerShell）

```powershell
& $nv41 version                 # 0.4.1
& $nv41 fabric status
& $nv41 status
```

`fabric status` 预期：
- `voltage_demand.core.field = "0x0000023C"`，`xbar.field = "0x00000544"`，`sys.field = "0x00000B4C"`，三个 `uv` 都是 0；
- `msvdd_clock_ratio.raw = "0x0000E660"`，`value = 0.8999`，`default_raw = "0x0000E660"`，`is_default = true`；
- `prop_rels.info.record0`：`offset "0x000008E8"`，`type 0`，`src 0`，`dst 1`，`bidir 1`，`default_raw "0x0000E660"`，`inverse_raw "0x00011C79"`；
- 没有 `error` / `layout_error`。

`status` 的 `fabric` 一节有同样的 `voltage_demand`（只有 `mv` / `uv`）和 `msvdd_clock_ratio`。

任何一项报错或布局不对，到此为止，把 JSON 发给我。这种情况下对应的写入会被拒绝，不会写。

### 11.2 vdemand（空载）

```powershell
& $nv41 --dry-run fabric set --core-vdemand-mv -10 --xbar-vdemand-mv -20 --sys-vdemand-mv -30
& $nv41 fabric set --core-vdemand-mv -10 --xbar-vdemand-mv -20 --sys-vdemand-mv -30
#   预期 0；steps[0].name = "fabric_clocks"；readback：core_vdemand_uv -10000，xbar -20000，sys -30000
& $nv41 fabric dump --out C:\fab\21_nvtune_vd
& $nv41 fabric set --core-vdemand-mv 0 --xbar-vdemand-mv 0 --sys-vdemand-mv 0
& $nv41 fabric set --core-vdemand-mv 5         # 预期退出码 4（只允许降）
& $nv41 curve get                              # 曲线点偏移和写入前相同
```

可选（由你决定）：`21_nvtune_vd\clk_domains_control.bin` 里应当正好是 `0x23C`、`0x544`、`0xB4C` 三个字和原厂不同。写的同时可以用 mVolt+ 或 `status` 看 `telemetry.core_voltage_uv` 有没有变化（空载时核心电压可能被 P8 的下限夹住，看不出来不算失败）。

### 11.3 MSVDD 比例（空载）

```powershell
& $nv41 --dry-run fabric set --msvdd-clock-ratio 0.85
& $nv41 fabric set --msvdd-clock-ratio 0.85    # 预期 0；steps[0].name = "fabric_ratio"；readback.ratio_raw = "0x0000D99A"（55706）
& $nv41 fabric dump --out C:\fab\22_nvtune_ratio
& $nv41 fabric set --msvdd-clock-ratio 0.8999  # 回原厂；readback.ratio_raw = "0x0000E660"
& $nv41 fabric status                          # msvdd_clock_ratio.is_default = true
```

`22_nvtune_ratio\prop_rels_control.bin` 应当和 10.2 的 `06_ratio\prop_rels_control.bin` 的 SHA-256 相同（nvtune 和 mVolt+ 写出的是同一块数据）。

退出码 5 时看 `error.detail.steps[0].readback`：`other_changed_dwords` 是块里别的字变了，`changed_in_clk_domains` / `changed_in_prop_rels_info` 是另一个块被连带改了，`message` 里提到 curve 是核心曲线变了。都已经撤回，把 JSON 发给我。

### 11.4 曲线和显存偏移在同一个 apply 里（0.4.0 失败的那种组合）

用 0.4.0 失败时的同一份文件（功耗 90%、锁频 180..2722、127 点曲线、`offsets.mem_mhz: 0`）：

```powershell
& $nv41 --dry-run apply C:\path\to\that_file.json
& $nv41 apply C:\path\to\that_file.json
#   预期 0；offset_mem_p0 一步的 readback.curve_points_restored 是写回的点数（驱动冲掉了几个就是几个，可能是 127）；
#   final_check 全部 ok
& $nv41 curve get                              # 点偏移等于文件里的值
```

然后把 `mem_mhz` 换成 +100 再跑一次，确认显存偏移生效（`status` 里 `offsets.pstates[0].mem.nvml_mhz` 读到 200），曲线仍然等于文件里的值。最后 `reset-stock` 回原厂。

如果这一项失败（退出码 5 或 6），gpuctl 继续用拆成两个事务的办法，把 JSON 发给我。

### 11.5 reset-stock

```powershell
& $nv41 fabric set --xbar-mhz -15 --core-vdemand-mv -10 --msvdd-clock-ratio 0.85
& $nv41 reset-stock --power-percent 90
#   输出里有 fabric_clocks 和 fabric_ratio 两步；之后 fabric status：xbar 0，三个 vdemand 0，比例 is_default = true
```

### 11.6 记录表

| # | 项目 | 结果 | 备注 |
|---|---|---|---|
| 1 | 11.1 `fabric status` / `status`：vdemand 字段、比例、record0 | | |
| 2 | 11.2 vdemand 写入：退出码 / 读回 / 只有三个字变 / 曲线不变 / 升高被拒 | | |
| 3 | 11.3 比例写入：退出码 / 读回 55706 / 与 mVolt+ 的块是否相同 / 回原厂 | | |
| 4 | 11.4 曲线 + 显存偏移同一个 apply：退出码 / `curve_points_restored` / 曲线读回 / 显存 +100 生效 | | |
| 5 | 11.5 reset-stock 恢复 vdemand 和比例 | | |
