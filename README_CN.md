# AMDRyzenCPUPowerManagement — 通用 MSR CPPC2 增强版（中文说明）

本分支基于上游 [trulyspinach/SMCAMDProcessor](https://github.com/trulyspinach/SMCAMDProcessor)（`0.7.2 @ 029ef3a`），在保持与原版 `SMCAMDProcessor.kext`（VirtualSMC 插件）及 `AMD Power Gadget.app` **100% 二进制 ABI 与版本号兼容**的前提下，为 `AMDRyzenCPUPowerManagement.kext` 实现了通用的 **AMD 硬件 MSR 版 CPPC2（Collaborative Processor Performance Control）自治调频**、Preferred Core 调度提示、S3 睡眠唤醒自动恢复以及运行时 EPP / 性能上限热调节接口。

实机验证平台：**联想 Yoga 14s ACH 2021**（Ryzen 7 5800H / Cezanne，`Family 19h / Model 50h`，BIOS `GZCN27WW`，NootedRed，macOS Tahoe `26.7.3`）。

---

## 1. 起因：从 60W 供电下频率抽风说起

### 1.1 实机遇到的现象

在 Yoga 14s ACH 2021 上使用原版 `AMDRyzenCPUPowerManagement 0.7.2` 时，出现了一个反直觉的现象：**拔电用电池时 CPU 频率比较平稳，插上单口 60W USB-C PD 电源后反而忽高忽低，而且几乎充不进电。**

通过实时抓取硬件遥测定位到了完整链条：
- **原版调频策略过于粗暴**：源码（`pmAMDRyzen.c`）开机直接将硬件 P1 篡改为 `0.80 × P0`（由原厂 `1300 MHz` 改写为 `2557 MHz`），且默认 `PSTATE_LIMIT = 1` 永不进入 P2（`1200 MHz`）；从 P0 回落 P1 需连续 `16 + hpcpus × 5` 个 150 ms 空闲窗口（**2.4–14 秒**）。
- **插电放开 CPB + 60W 总功耗上限形成拉锯**：用电池时 EC / SMU 会压低功耗和睿频幅度，频率被限制在窄区间内；插上单口 60W 电源后，插电信号放开了 CPB 冲刺（直冲 `4.0+ GHz`），叠加 macOS `WindowServer` 与 `NootedRed` 核显的脉冲负载，APU 封装功耗（含核显）长期悬在 **`21.5–29.8 W`**（叠加 2.8K 90Hz 屏幕与主板逼近 60W 上限），于是陷入**「冲 3.9–4.1 GHz → 撞墙 → SMU 全核同步按死到 1.6 GHz → 再冲高」**的剧烈锯齿循环；同时联想 EC 为保整机供电，把电池充入电流压到了 **`+179 mA`（2.7 W）甚至 `0 mA`**。

### 1.2 台式机桌面 CPU 与笔记本移动 APU 的需求场景差异

原版 `SMCAMDProcessor` 诞生于 **2020 年初**，最初面向 **Zen 1 / Zen 2 桌面台式机**（如 Ryzen 3000 系列）设计，这决定了两类平台在电源管理上的核心需求截然不同：

| 维度 | 台式机 / 桌面 CPU 场景 | 笔记本 / 移动 APU 场景 |
| --- | --- | --- |
| **供电与热设计** | ATX 电源几百瓦余量充足、散热器规模大，基本不存在“整机抢电”问题 | 电池容量与轻薄机身散热受限；外出常使用 **60W / 65W PD 充电器**或扩展坞供电，CPU 必须和核显、屏幕、充电共用有限功率预算 |
| **核显耦合** | 多配独立显卡（如 RX 6000），CPU 封装功耗墙（PPT）只给 CPU 用 | 核显与 CPU 同硅片（如 Cezanne + `NootedRed`），**共享同一套封装功耗墙（STAPM / PPT）**，CPU 无意义冲频会直接挤压核显与充电余量 |
| **轻载降频诉求** | 桌面用户不在意多几瓦待机功耗，原版刻意把 P1 拉高到 80% P0 并延迟降档以换取响应 | 笔记本极度依赖轻载快速降频降压（下探至 `1.0–1.5 GHz` 甚至更低），否则风扇起飞、续航骤降、小功率电源无法正常充电 |
| **调频方式与硬件代际** | Zen 1 / Zen 2 与早期桌面 Zen 3（Vermeer）缺乏快速 CPPC MSR（`CPUID 0x80000008 EBX[27] = 0`），只能走复杂的 ACPI `_CPC` + PCC 共享内存，因此当年只能写 `MSR_PSTATE_CTL` 做粗颗粒切档 | Zen 3 移动/带核显 APU（Cezanne / Barcelo）、Zen 3+（Rembrandt）、Zen 4、Zen 5 普遍原生支持 **MSR 版 CPPC2（`0xC00102B0`–`0xC00102B4`）**，可由 SMU 在微秒级以 25 MHz 细粒度自治调频，并通过 `EPP` 与 `maxPerf` 精准权衡性能与能效 |

简言之：**台式机追求的是“别降频影响响应、能读温度功耗就行”；笔记本 APU 追求的是“轻载下得去、中载稳得住、小功率供电不撞墙、大功率供电放得开”**。补齐通用 MSR CPPC2 正是为了解决现代 AMD（尤其是笔记本 APU）在 macOS 下的这一代际缺口。

---

## 2. 排查与实现经过

### 2.1 硬件能力核验与社区方案评估

1. **硬件与固件确认**：在 5800H 上验证 `CPUID 0x80000008 EBX[27] = 1`，确认原生支持快速 CPPC MSR，无需折腾高复杂度、高延迟的 ACPI PCC 共享内存通道。
2. **评估社区 Fork**：排查了上游已基本停更的现状以及若干活跃社区 Fork（如面向桌面 Tahoe 的 `DrogaBox/SMCAMDProcessor-personal`、专注旧路径加固的 `htmambo/SMCAMDProcessor` 等）：
   - 发现桌面重改分支存在多处不适合笔记本 APU 的问题：CPPC 写入逻辑实际未启用、`CAP1` 位域误取低 8 位（把 `LOWEST_PERF` 当成 `HIGHEST_PERF`）、内置 `AMDGPU` 轮询会无跨驱动锁抢占 Cezanne 核显 BAR5 的 `PCIE_INDEX2/DATA2` 寄存器与 `NootedRed` 产生竞态风险、Zen 3+ 被设为 telemetry-only 却仍篡改 P1 且改用浅睡 `sti;hlt`，且版本号变更导致现有 `AMD Power Gadget` 拒绝启动。
   - 因此最终决定：**基于原版 `0.7.2` 做最小化、干净可控的通用 MSR CPPC2 实现**，并顺手吸收 3 处有价值的基础安全修复（修正 `cpuModel` 解码、移除多处 MSR 读取失败 `panic()`、修正 RAPL 32-bit 能量回绕与除零保护）。

### 2.2 核心实现内容

改动仅涉及 5 个核心源码文件（外加独立构建脚本与用户态测试工具），不修改 `SMCAMDProcessor.kext` 与 `AMD Power Gadget.app`：

- **[AMDRyzenCPUPowerManagement.hpp](AMDRyzenCPUPowerManagement/AMDRyzenCPUPowerManagement.hpp) / [AMDRyzenCPUPowerManagement.cpp](AMDRyzenCPUPowerManagement/AMDRyzenCPUPowerManagement.cpp)**：
  - 新增 AMD CPPC2 MSR 常量（`0xC00102B0`–`0xC00102B4`）与通用探测：检查 `CPUID 0x80000008 EBX[27]`，在 `pmRyzen_init` 之前用 `rdmsr_carefully` 对全部逻辑核只读探测 `CAP1`，并严格校验 `highest >= nominal >= lowestNonlinear >= lowest > 0`；
  - 仅在带 `-amdcppc` 启动参数（或运行时通过 UserClient selector `23` 显式开启）且全核 `CAP1` 合法时，写入 `MSR_AMD_CPPC_ENABLE = 1` 与按核钳位后的 `MSR_AMD_CPPC_REQ`（默认 `DES_PERF = 0` 硬件自治模式、`EPP = 0x80`、`min = lowest`、`max = per-core highest`）；不支持的 CPU 或 BIOS 未开启 CPPC 时自动无感回退原版 Legacy P-State；
  - 复用 `initWorkLoop()` 唤醒后的全核 `mp_rendezvous_no_intrs` 同步块，在 **S3 睡眠唤醒后清零 `MSR_PSTATE_CTL`、重写 `CPPC_ENABLE` 与 `CPPC_REQ`，并在唤醒 2000 ms 后通过非阻塞定时器状态机对 `HWCR.CpbDis` 执行 150 ms 宽度的 `1 → 0` 复位**（Cezanne 等 APU 的 CPU 与核显共用 MP1 SMU，长睡唤醒时核显驱动 `ATY,RadeonFramebuffer` 耗时可达 500–600 ms，延迟 2000 ms 可避开核显复位覆盖；150 ms 保持则确保毫秒级轮询的 SMU 稳定采到边沿，重新激活 S3 唤醒后的硬件睿频）；同时在 `resumeWorkLoop()` 显式重设定时器、在 `stopWorkLoop()` 防止 150 ms 窗口被二次睡眠打断，并通过 IORegistry 导出 `CPPCWakeRestoreCount` 计数便于核验；
  - `selector 20` 实时回读硬件 `MSR_AMD_CPPC_ENABLE` / `STATUS` 而非返回开机缓存；
  - 将 CPPC 状态与 `CAP1`/`REQ` 导出为 IORegistry 属性（`CPPCSupported`、`CPPCCapValid`、`CPPCActive`、`CPPCEPP`、`CPPCMaxPerf` 等）；
  - 放行 Zen 5（Family `0x1A`）识别与 12-bit FID 频率解码；修正 `cpuModel` 解码（`((eax >> 16 & 0xf) << 4) | (eax >> 4 & 0xf)`）与 L1 缓存解码；去掉全部 MSR 读取失败 `panic()`；修复 `updatePackageEnergy()` 32-bit 回绕与时间戳漂移；
  - 兼容 `AMD Power Gadget` 的 LPM 开关：CPPC2 激活时，LPM 开映射为 `EPP = 0xC0 + maxPerf = nominal`，LPM 关恢复默认 `EPP` 与不限频。
- **[pmAMDRyzen.h](AMDRyzenCPUPowerManagement/pmAMDRyzen.h) / [pmAMDRyzen.c](AMDRyzenCPUPowerManagement/pmAMDRyzen.c)**：
  - CPPC2 激活时跳过 `pmRyzen_init_PState()`（**不再篡改硬件 P1**）以及 `set_PState()` 对 `MSR_PSTATE_CTL` 的写入，保留 `PMRYZEN_IDLE_IO_CSTATE`（`inw $0xf2`）硬件 C-State 休眠与负载统计；
  - 在 `pmRyzen_choose_cpu()` 中增加基于每核 `CAP1.HIGHEST_PERF` 的 **Preferred Core** 调度提示（保留 `preferredCPU` 缓存亲和，仅在目标核休眠时优先挑选高频体质核）。
- **[AMDRyzenCPUPMUserClient.cpp](AMDRyzenCPUPowerManagement/AMDRyzenCPUPMUserClient.cpp)**：
  - 保持原 selector `0–19`、`90–97` 完全兼容；新增带缓冲区长度校验的 selector `20–23`（状态查询、每核 `CAP1` 读取、热调 `EPP/max/min/des`、运行时启用）。
- **[build_standalone_kext.py](build_standalone_kext.py)** 与 **[tools/cppc_ctl.py](tools/cppc_ctl.py)**：
  - 无需完整 Xcode，使用 CommandLineTools `clang` + `MacKernelSDK` + `Lilu` 头文件直接编出 Release 版 kext；提供免重启查询和热调 CPPC2 的 CLI 工具。

### 2.3 开发中踩过的关键 ABI 坑

首次编译上机重启时，系统在 `SMCAMDProcessor::start + 0x25`（`movq (%rax), %rsi`）发生 Page Fault 五国。通过 OpenCore `ApplePanic` 日志迅速定位到两处与 CPPC 逻辑无关的 C++ ABI 问题：
1. **符号可见性错误**：独立构建脚本最初套用了 `-fvisibility=hidden`，隐藏了 `AMDRyzenCPUPowerManagement::metaClass`（`__ZN26AMDRyzenCPUPowerManagement9metaClassE`），导致依赖它的 `SMCAMDProcessor.kext` 在 `OSDynamicCast` 处预链接解引用失效。
2. **类成员偏移变化**：新增的 CPPC 字段最初插在类定义中部，改变了 `uniPackageEnergy` 等后续字段的字节偏移，会影响 `SMCAMDProcessor.kext` 的直接成员访问。

**修复与验证**：去掉 `-fvisibility=hidden` 恢复标准导出，并将全部新增 CPPC 成员变量追加到 `class AMDRyzenCPUPowerManagement` 末尾（`wentToSleep` 之后）。重新编译后核对：
- `SMCAMDProcessor.kext` 所需导入符号缺失数为 `0`；
- 反汇编确认 `PACKAGE_TEMPERATURE_perPackage`（`0x230`）与 `uniPackageEnergy`（`0xef8`）偏移与原版 `0.7.2` **逐字节一致**；
- 未定义内核 KPI 符号对比原版零新增（还移除了 `_panic` 和 `_pow`）。

---

## 3. 实机验证结果

### 3.1 硬件探测与原厂 P-State 保护
- `Family 0x19 / Model 0x50` 正确识别，原版 `SMCAMDProcessor.kext` 与 VirtualSMC 温度键（`TC0P/TC0E/TC0F`）及 `AMD Power Gadget.app` 全部无缝工作。
- 成功读取本机 5800H 全 16 线程 `CAP1`：`lowest = 15`（~400 MHz）、`lowestNL = 41`（~1.1 GHz）、`nominal = 119`（3.2 GHz）、`highest = 166 ~ 196`（Core 0 / Core 1 为 196 双金核）。
- 带 `-amdcppc` 开机后，原厂 P-State 表保持 **`[3200.0, 1300.0, 1200.0] MHz`** 完好无损（不再被篡改为 `2557 MHz`）。

### 3.2 调频、功耗、温度与 60W 充电实测对比（CPB 全程开启）

| 场景 / 策略 | 全核平均频率 | APU 封装功耗 | CPU 温度 | 60W 电源充电表现 |
| --- | --- | --- | --- | --- |
| **原版 `0.7.2`（Legacy P-State，60W 插电）** | `1.60 ↔ 4.09 GHz`（反复全核暴跌撞墙） | `21.5 – 29.8 W` | `58.8 – 66.8 °C` | 仅 `+179 ~ +462 mA`（`2.7 – 7 W`，10 分钟不涨电） |
| **CPPC2 + 均衡（`EPP=0xA0 / max=135`，60W 插电）** | **`2.16 – 3.56 GHz`**（精准封顶 ~3.6 GHz，零撞墙暴跌） | **`12.6 W`**（高载时 `19.9 – 32.1 W`） | **`48.0 °C`** | 恢复 **`+1070 mA`（+16.4 W）** 正常充电 |
| **CPPC2 + 安静（`EPP=0xC0 / max=119`，60W 插电）** | **`1.40 – 1.67 GHz`**（直线级平稳） | **`9.9 – 10.0 W`** | **`47.1 – 47.3 °C`** | 正常充电，风扇极安静 |
| **CPPC2 + 性能（`EPP=0x00 / max=auto`）** | 轻载可降频，重载双金核直冲 **`4.25 GHz`** | 最高 `37.5 W` | 视负载而定 | 建议搭配 95W/100W 满血电源使用 |
| **S3 睡眠唤醒后（电池 + 均衡 `EPP=0xA0 / max=135`）** | **`1.73 – 2.17 GHz`**（单核下探至 **`1.45 GHz`**） | **`6.9 – 8.2 W`** | **`47.4 °C`** | 累计 2 次完整 S3 睡眠唤醒，`CPPC_ENABLE = 0x1` 与 `CPPC_REQ` 全部自动恢复 |

---

## 4. 通用性与支持范围

本实现不写死任何型号、频率或核数，完全依据 AMD 架构标准在运行时动态探测：

- **原生支持 MSR CPPC2（自动生效）**：所有 `CPUID 0x80000008 EBX[27] == 1` 且 BIOS 已开启 CPPC 的平台，包括：
  - Zen 3 移动 / 带核显桌面 APU（Cezanne / Barcelo，如 Ryzen 5000H / 5000U / 5000G）
  - Zen 3+ 移动 APU（Rembrandt，Ryzen 6000 / 7x35）
  - Zen 4 全系（Raphael / Phoenix / Hawk Point 等，Ryzen 7000 / 8000）
  - Zen 5 全系（Granite Ridge / Strix Point 等，Ryzen 9000 / AI 300）
- **自动回退原版 Legacy P-State（安全兼容）**：
  - Zen / Zen+ / Zen 2 及不含快速 CPPC MSR 的桌面 Zen 3（Vermeer，`EBX[27] = 0`）；
  - 主板 BIOS 关闭了 CPPC（`CAP1` 校验无效）的机器；
  - 未添加 `-amdcppc` 启动参数的机器（仅做只读 `CAP1` 探测并导出 IORegistry 属性）。

---

## 5. 使用说明

### 5.1 启动参数（`boot-args`）

| 参数 | 说明 |
| --- | --- |
| `-amdcppc` | 开机启用 CPPC2 硬件自治调频（**必需开关**；不加时保持原版 0.7.2 行为，仅只读探测 `CAP1`） |
| `amdcppc_epp=<0..255>` | 可选，指定初始 EPP（默认 `0x80` 均衡；`0x00` 性能 / `0x80` 均衡 / `0xC0` 省电 / `0xFF` 极限省电） |
| `amdcppc_max=<0..255>` | 可选，指定初始性能上限（默认 `0` 表示按每核 `highest_perf` 不限频） |
| `amdcppc_min=<0..255>` | 可选，指定初始性能下限（默认 `0` 表示按每核 `lowest_perf`） |
| `amdcppc_des=<0..255>` | 可选，指定期望性能（默认 `0` 表示硬件自治 Active EPP 模式） |

### 5.2 状态核对与 CLI 热调（免重启）

```sh
# 1. 通过 IORegistry 快速核对
ioreg -rw0 -c AMDRyzenCPUPowerManagement | grep CPPC

# 2. 查看 CPPC2 状态与全核 Preferred Core 排序
python3 tools/cppc_ctl.py status

# 3. 实时调节 EPP（示例：0x00 性能 / 0x80 均衡 / 0xA0 偏稳 / 0xC0 省电）
python3 tools/cppc_ctl.py epp 0xA0

# 4. 同时设置 epp / maxPerf / minPerf / desPerf（0 表示自动）
python3 tools/cppc_ctl.py set 0xA0 135 0 0

# 5. 若开机未带 -amdcppc，也可先验证 CAP1 后在运行时热启用试跑
python3 tools/cppc_ctl.py enable
```

### 5.3 UserClient 新增接口（Selector `20–23`）

在保留原版 `0–19`、`90–97` 的基础上扩展：
- **`20`（GetCPPCStatus）**：输出 8×`uint64_t`（`supported, capValid, active, cap1[0], req[0], enableRaw, statusRaw, packedPolicy`）。
- **`21`（GetCPPCCapsPerCore）**：`scalarOutput[0] = numLogicalCores`，结构体输出各逻辑核原始 `CAP1`。
- **`22`（SetCPPCReq）**：入参 1 个标量 `[epp]` 或 4 个标量 `[epp, maxPerf, minPerf, desPerf]`（均限制 `0..255`），全核热更新并刷新 IORegistry 属性。
- **`23`（EnableCPPC）**：运行时启用 CPPC2（先复位 P0 并屏蔽旧 P-State 切档，再全核写 `CPPC_ENABLE` 与 `CPPC_REQ`）。

> 配套工具 [YogaControl](https://github.com/HiMetre/YogaControl) 已实现自动探测 `"CPPCActive" == true` 的无感降级联动：切换联想 DYTC 的「安静 / 均衡 / 性能」时自动按 `nominal` 相对比例下发对应的 `EPP` 与 `maxPerf`；在原版 `0.7.2` 或未启用 CPPC2 的机器上自动隐藏且零副作用。

### 5.4 本地编译（无需完整 Xcode）

确保上级目录或配置路径中存在 `MacKernelSDK` 与 `Lilu` 头文件后直接运行：

```sh
python3 build_standalone_kext.py
```

产物输出至 `build/Release/AMDRyzenCPUPowerManagement.kext`。替换 EFI 前请务必做好原 EFI 备份并保留可用的恢复引导盘。

---

## 6. 致谢

- 原始项目与框架：[trulyspinach/SMCAMDProcessor](https://github.com/trulyspinach/SMCAMDProcessor) 及全体上游贡献者。
- AMD CPPC2 寄存器规范参考：AMD64 Architecture Programmer's Manual 与 Linux 内核 `amd-pstate` 驱动。
