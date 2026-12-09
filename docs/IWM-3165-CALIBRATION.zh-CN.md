# Intel Wireless-AC 3165 真机校准步骤（iwm 骨架）

[返回兼容性列表](COMPATIBILITY.zh-CN.md)

> **目的**：在 3165 真机上抓取一次**只读**的 CSR 寄存器快照，用来核对 Phase 4 假定的 7000 系列寄存器偏移是否正确。抓完立即把网卡还给原厂驱动。整个过程**不启动 radio 管道、不发送任何帧**。

## 推荐做法：双击 BAT（不用敲命令）

所有命令都已经做成可双击运行的批处理，位于 `scripts\iwm-calibrate\`。**按顺序双击即可**，每个脚本会自动申请管理员权限（UAC 弹窗点「是」），并暂停显示结果：

| 顺序 | 文件 | 作用 |
|---|---|---|
| 0 | `第0步-自检.bat` | 检查脚本是否正常（免管理员、不碰硬件） |
| 1 | `第1步-查看状态.bat` | 查看网卡当前驱动，把窗口内容发回 |
| 1.5 | `第1.5步-安装本分支驱动.bat` | **只做一次**：安装含 3165 驱动的专用安装包，装完按提示重启 |
| 2 | `第2步-绑定网卡.bat` | 确认网线/USB 共享后，临时切换网卡 |
| 3 | `第3步-抓取CSR日志.bat` | 抓取日志到桌面 `iwm-probe.log`，把窗口内容发回 |
| 4 | `第4步-还原网卡.bat` | **务必执行**，把网卡还给 Intel 驱动，恢复 Wi-Fi |

同一文件夹里的 `先看我-双击顺序.txt` 是纯文字版快速说明。
下面各节是这些 BAT 背后的命令与预期输出，供排查时对照。

> 注意：不要单独移动 BAT 文件，它们依赖上一级的 `scripts\iwm-bind.ps1` 和 `installer\report.ps1`。

### Stage 3 继续流程（SRAM/DMA 校准，2026-12-09 新增）

上一轮已完成 CSR 偏移校准（见第 5 节）。要继续校准 **SRAM alive 握手和 DMA**，探测程序还需要「锁定内存页」(`SeLockMemoryPrivilege`) 权限。该权限已通过系统策略授予当前账号，但 Windows 只在**登录时**把它写入访问令牌——因此必须**注销并重新登录一次**（重启也可以）。

重新登录、保持以太网插好后，双击一次下面这个文件即可完成全流程：

| 文件 | 作用 |
|---|---|
| `一键校准-重新登录后双击.bat` | 自动：权限自检 → 绑定网卡 → 抓取 CSR+SRAM+DMA 日志 → **还原网卡**（try/finally 保证即使出错也还原），日志存桌面 `iwm-probe.log`。把黑窗口整段输出发回即可。 |

脚本内置两道安全闸：
- 若权限不在当前会话（未重新登录），在**绑定之前**就停止（exit 2），不碰网卡；
- 无论探测成功或失败，`finally` 都会把网卡还给 Intel 原厂驱动。

分步 BAT（第 0–4 步）仍然保留，适合逐阶段排查；一键脚本只是把它们串起来。

---

## 0. 开始前先准备

| 准备项 | 说明 |
|---|---|
| 备用网络 | 执行绑定后这台电脑的 Wi-Fi 会中断（网卡离开 NDIS 栈）。请提前插好网线，或用手机 USB 网络共享。 |
| 管理员权限 | 绑定、还原、探测都需要管理员。用 BAT 时会自动弹 UAC，点「是」即可，不用手动右键。 |
| 本分支的安装包 | 官方发布版的 `winawdl_regproxy.inf` **没有** `PCI\VEN_8086&DEV_3165`，绑定脚本会拒绝。必须先安装由 `feat/iwm-3165-skeleton` 分支构建的安装包（桌面上的 `nekodrop-2.9.4-IWM3165-setup.exe`），装完按提示重启。双击 `第1.5步-安装本分支驱动.bat` 即可启动它。 |
| 网卡在位 | 设备管理器里确认 Intel AC 3165 没有被禁用。 |

先做一次脚本自检（**不需要管理员，也不碰硬件**）：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\iwm-bind.ps1 -SelfTest
```

最后一行出现 `iwm-bind self-test: ok` 即可。

---

## 1. 确认网卡与当前驱动状态

在仓库根目录，用管理员 PowerShell 执行：

```powershell
powershell -ExecutionPolicy Bypass -File installer\report.ps1
powershell -ExecutionPolicy Bypass -File scripts\iwm-bind.ps1 -Action Status
```

`Status` 预期输出：

```text
card:      Intel(R) Wireless-AC 3165
instance:  PCI\VEN_8086&DEV_3165&SUBSYS_40108086&REV_81\...
status:    OK (problem 0)
service:   Netwtw10
driver:    oemNN.inf
bound to:  vendor driver (not ready for --hw-probe)
no saved vendor driver (-Bind has not been run).
```

看到 `bound to: vendor driver` 说明还在 Intel 原厂驱动上，可以继续。
如果已经显示 `bound to: register proxy`，说明之前绑定过，请直接跳到 **步骤 3**。

---

## 2. 临时绑定到寄存器代理

> ⚠️ **这一步会让这台电脑的 Wi-Fi 掉线。** 请确认网线/USB 网络共享已经可用。

```powershell
powershell -ExecutionPolicy Bypass -File scripts\iwm-bind.ps1 -Action Bind
```

脚本会自动做三件事：

1. 把当前原厂驱动的 INF、服务名和网卡 InstanceId 保存到 `%ProgramData%\nekodrop\iwm-bind-state.json`（还原点）；
2. 强制把 3165 切到 `winawdl_regproxy.inf`；
3. 等待 3 秒后重新打印状态。

成功标志：

```text
bound to:  register proxy (--hw-probe can use it)
Next: nekodrop-radio-iwm.exe --hw-probe   (then -Restore).
```

如果提示 Windows 请求重启，请重启后重新执行 `-Action Status`，确认仍然显示 `register proxy`。

---

## 3. 抓取 CSR 快照（只读探测）

> **关键**：日志输出到**标准错误 stderr**，重定向必须用 `2>`，不能用 `>`。
> 另外，守护进程的第一个参数必须是信道号，所以命令里那个 `6` 不能省。

```powershell
& "C:\Program Files\nekodrop\radio\nekodrop-radio-iwm.exe" 6 --hw-probe 2> "$env:USERPROFILE\Desktop\iwm-probe.log"
```

> 如果你的安装目录不是默认的 `C:\Program Files\nekodrop`，把路径换成实际的 `{安装目录}\radio\nekodrop-radio-iwm.exe`。

预期输出（节选）：

```text
[iwm-radio] hw-probe: opening register proxy (driver must be bound to the card)
[iwm-radio] hw-probe: card vendor=0x00008086 device=0x00003165 BAR0 bytes=8192
[iwm-radio] hw-probe: CSR register dump (calibration input):
  HW_IF_CONFIG   [0x000] = 0x00800000
  INT_COALESCING [0x004] = 0x00000000
  INT            [0x008] = 0x00000000
  ... （共 16 行，直到 DRAM_INT_TBL）
```

> 上面是 2026-12-09 在一台 3165 上的真实读数。BAR0 是 **8192 字节（0x2000）**，正好覆盖 FH 寄存器区（0x1000–0x2000）；这一点很关键——若只有 4096 字节，FH 映射会越界。

几种**正常**情况，不用中断：

- 出现 `DMA pool unavailable` / `skipping SRAM alive handshake`：说明本机没有锁页权限，但 **CSR 快照已经完整**，照样把日志发回即可。
- 出现 `locked N pages` / `ring layout` / `alive/ready` 相关行：说明连 DMA 窗口和握手也跑通了，更好，一并发回。

需要排查的情况：

- `hw-probe: regproxy open failed`：多半是步骤 2 没成功或还没重启。回到 `-Action Status` 复查。
- `card vendor=... device=...` 不是 `8086` / `3165`：说明绑定到了别的卡，先 `-Action Restore` 再重来。

---

## 4. 把日志发回

把桌面上的 `iwm-probe.log` **全文**贴回，包括开头的 vendor/device/BAR0 三行和全部 16 行寄存器值。

这是校准的唯一输入。内容只是寄存器数值，不含个人信息，无需脱敏。

---

## 5. 校准结果（2026-12-09 实测，已通过）

在一台 AC 3165（`PCI\VEN_8086&DEV_3165`）上抓到的真实 CSR dump，与 Phase 4 假定的 7000 系列寄存器表逐条核对，**16 个偏移全部命中合理值，校准通过**。这组值已作为 golden sample 写进 `iwmradio/tests/selftest.cpp`，以后任何人改动偏移表，CI 都会自动比对失败。

```text
card vendor=0x00008086 device=0x00003165 BAR0 bytes=8192
HW_IF_CONFIG   [0x000] = 0x00800000
INT_COALESCING [0x004] = 0x00000000
INT            [0x008] = 0x00000000
INT_MASK       [0x00C] = 0x00000000
FH_INT_STATUS  [0x010] = 0x00000000
GPIO_IN        [0x018] = 0x00000000
RESET          [0x020] = 0x00000001
GP_CNTRL       [0x024] = 0x080003D0
HW_REV         [0x028] = 0x00000210
EEPROM_REG     [0x02C] = 0xD55555D5
OTP_GP_REG     [0x034] = 0xD55555D5
GP_UCODE       [0x048] = 0x00000000
UCODE_DRV_GP1  [0x054] = 0x00000000
MBOX_SET       [0x088] = 0x00000000
LED            [0x094] = 0x00000018
DRAM_INT_TBL   [0x0A0] = 0x00000000
```

逐条核对要点：

| 寄存器 | 实测 | 结论 |
|---|---|---|
| `HW_REV` @0x028 | `0x00000210` | 非 0、非全 F，是有效硅版本号；握手前的卡片在位检查可据此通过。 |
| `HW_IF_CONFIG` @0x000 | `0x00800000` | 非零且合理。Stage 3 曾误把它当 0x048，而 0x048 (`GP_UCODE`) 实测为 0——**直接反证了偏移修正**。 |
| `GP_CNTRL` @0x024 | `0x080003D0` | bit0 (MAC_CLOCK_READY)、bit2 (INIT_DONE) 为 0：固件尚未加载，属正常；`0x08000000` 是 RFKILL 状态位。握手要等固件起来后才满足 clock/init 条件。 |
| `EEPROM_REG`/`OTP_GP_REG` | `0xD55555D5` | 两处一致的哨兵值，表示配置由片上 OTP 提供、不由主机读 EEPROM——3165 的典型表现。 |
| `RESET` @0x020 | `0x00000001` | MASTER_DISABLED (0x4)/SW_RESET (0x800) 均为 0，总线主控可用，与 regproxy 能读 BAR0 一致。 |
| `LED` @0x094 | `0x00000018` | 非零默认值，偏移合理。 |
| `INT`/`INT_MASK`/`FH_INT_STATUS`/`DRAM_INT_TBL` | 0 | 固件未加载、中断全关、DRAM 表未建立——符合只读探测的预期。 |
| `BAR0` | 8192 B | 覆盖 FH 区 0x1000–0x2000，DMA 规划所需寄存器全在范围内。 |

**未覆盖的部分**：首次抓取时本机未授予「锁定内存页」(`SeLockMemoryPrivilege`) 权限，跳过了 SRAM alive 握手和 DMA 窗口测试（`DMA pool unavailable`）。CSR 偏移校准已完成；alive/ready 时序和 DMA 收发仍停留在离线镜像自检阶段。

### 5.2 带「锁定内存页」权限的复测（2026-12-09 晚，重启后）

授予账号 `SeLockMemoryPrivilege` 并**重启使权限进入令牌**后，用「一键校准」脚本复测，拿到新的关键数据（此前几轮都因缺权限跳过）：

```text
[OK] 锁定内存页权限在令牌中："SeLockMemoryPrivilege","锁定内存页","已禁用"
     （状态为「已禁用」即可：探测程序 enable_lock_memory() 会自行
       LookupPrivilegeValue + AdjustTokenPrivileges 启用它）
hw-probe: CSR register dump ...               # 16 个值与上表 golden sample 逐字节一致
hw-probe: locked 266 pages, longest contiguous run=2
hw-probe: ring mapping failed: no 8-page contiguous run below 4 GiB for tx-ring
```

结论：

| 项 | 结果 | 意义 |
|---|---|---|
| 权限生效 | `locked 266 pages` | 重启确实把 `SeLockMemoryPrivilege` 写入了令牌；锁页路径已跑通，这是此前从未达到的。 |
| CSR 偏移 | 16/16 与 golden sample 一致 | 二次真机复现，寄存器表稳定可靠。 |
| 物理连续性 | `longest contiguous run=2` | **用户态 AWE (`AllocateUserPhysicalPages`) 拿到的页不保证物理连续**；TX ring 要求 8 页连续物理内存，本环境最长只有 2 页，映射失败。 |
| SRAM alive | 未执行到 | `main.cpp` 把 `pool.map()` 失败当作致命错误直接 `return 1`，挡在了 alive 握手之前；且 `GP_CNTRL` 的 MAC_CLOCK_READY/INIT_DONE 均为 0（固件未加载），即便映射成功，握手也会在时钟等待处超时。 |

**工程判断**：本机已拿到当前阶段可获取的全部数据。用户态 AWE 无法提供 8 页连续物理内存，意味着正式 DMA 收发必须改走内核态驱动（或把 TX ring 改为 scatter-gather / 多段布局），这不是校准脚本能解决的。因此 **3165 profile 继续保持 `Active:false`**，不提前激活。下一阶段的真正工作是固件加载 + 内核态/分段 DMA，属于独立的 bring-up 工程，而非再抓一次日志。

> 复测中发现两处可修的小问题（本次已修脚本、C++ 待后续提交）：① 一键脚本的权限门禁原写死「必须已启用」，会误拦「已禁用但可自行启用」的正常情况，已放宽为「令牌中存在即可」；② PowerShell 5.1 在 `$ErrorActionPreference='Stop'` 下把探测程序写往 stderr 的报告经 `2>&1` 合并后当成终止错误，导致日志未落盘，已改为直接 `2> log` 重定向。

### 5.1 启动参数回归检查（add-wifi-card 技能要求）

按仓库自带的 `add-wifi-card` 技能要求，对比了加入 3165 profile **前后** `NekoDropService --dump-radio-launches` 的完整输出（基线 commit `1f607d0` vs 当前分支）：

| 指标 | 结果 |
|---|---|
| 基线 active profiles | 33 |
| 当前 active profiles | 33（未变） |
| 当前总 profiles | 34（新增 1 个 inactive 3165） |
| `--selftest`（前 / 后） | 均通过 |
| launch 矩阵 diff | **删除/修改 0 行**；新增 1537 行，全部属于 `8086:3165` / `nekodrop-radio-iwm.exe` |
| diff hunk 数 | 1（纯追加 `50721a50722,52258`） |

结论：加入 3165 **没有改变任何已有网卡的启动参数**，逐字节满足技能的回归要求。

---

## 6. 还原网卡（务必执行）

```powershell
powershell -ExecutionPolicy Bypass -File scripts\iwm-bind.ps1 -Action Restore
```

脚本会核对保存的 InstanceId 与当前网卡完全一致后，把原厂 INF 绑回去，然后清掉还原点。成功后 `-Action Status` 应显示：

```text
bound to:  vendor driver (not ready for --hw-probe)
no saved vendor driver (-Bind has not been run).
```

Wi-Fi 恢复。如果提示 Windows 请求重启，重启后再 `Status` 确认一次。

---

## 7. 出错对照表

| 现象 | 原因 / 处理 |
|---|---|
| `Register-proxy INF not in the driver store` | 没装过本分支的安装包。先装一遍，再绑定。 |
| `... does not list PCI\VEN_8086&DEV_3165` | 驱动库里的 INF 是旧版。用本分支重新构建 driver 包并安装。 |
| `Administrator rights required for -Bind` | 右键 PowerShell → 以管理员身份运行。 |
| `No present Intel AC 3165 found` | 网卡被禁用或不在位。设备管理器启用后重试。 |
| `current driver ... does not look like a vendor driver` | 脚本拒绝覆盖还原点。先 `-Action Restore`，或手动重装 Intel 驱动。 |
| `Restore` 报 `card mismatch` | **不要强绑。** 把保存的 InstanceId 和当前的 InstanceId 一起发回。 |
| `Restore` 报 saved vendor INF not found | 原厂驱动文件已不在。手动重装 Intel 驱动。 |
| 绑定后 Wi-Fi 没恢复 | 先跑 `-Action Status`；仍不对就按上面几项排查，必要时重启。 |

---

## 8. 安全说明

- `iwm-bind.ps1` 只接受 `PCI\VEN_8086&DEV_3165` 全 ID，会拒绝 AX201 (`43F0`)、3168 和 USB 仿冒 ID；还原时还会校验 InstanceId，不会把原厂驱动绑到别的卡上。
- `--hw-probe` 是**只读**诊断：不启动 radio 管道、不发包。驱动会在进程退出时重放 close-ops 关掉 DMA。
- 状态文件：`%ProgramData%\nekodrop\iwm-bind-state.json`
- 运行日志：`%ProgramData%\nekodrop\iwm-bind.log`
- 想在不碰硬件的情况下验证脚本逻辑，随时可以跑 `-SelfTest`（无需管理员）。
