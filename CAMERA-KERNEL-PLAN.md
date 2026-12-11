# CAM_A 出帧：需求清单 与 内核/用户态分工

> 目的：回答两个问题 ——
> 1. 要跑通 CAM_A 出帧，到底"都需要些什么"？
> 2. 这些东西里，哪些可以固化进内核（编译期常量 / 开流常量），哪些必须每帧变，
>    哪些只能来自用户空间？
>
> 证据来源（全部已实测，不是推测）：
> - `golden_cama.bin`：Android 在同一台机器上**真流式时**的 0x8000 窗口快照
>   （`0x1a030000` 外层页，8192 × u32）
> - 厂商 4.14 内核 `drivers/misc/mediatek/cameraisp/src/mt6853/camera_isp.c`（ISP6S 同代）
> - ISP7.1 参考驱动 `mt6895-ref/drivers/media/platform/mtk-isp/camsys/isp7_1/cam/`
> - 本机实测：`CAMERA-CQ.md` §10 / §11（实验 A–AC）

---

## 0. 关键前提（2026-12-06 深夜实测，**优先级最高**）

在做任何 CAM_A 的工作之前，必须先承认这件事：

```
vid.py → /dev/video0 (1a092000.camsv)
cur : 4080x3072 BA10 size=25067520 bpl=8160 planes=1
buffers: 4
captured 0 frame(s)
```

每帧的 CAMSV 中断长这样：

```
csirq#6401 st=00000041 don=0 tg=ffff0203 mod=40000015 pak=00000006
        base=fc000000 seq=4294967295
```

- `st=0x41` → 只有 bit0(VS) + bit6(SOF)，**没有 bit11/12（P1_DONE）**
- `don=0` → DMA 一帧也没 done
- `seq=0xffffffff` → 帧序号从未推进

**CAM_A 那边是完全相同的症状**：`0x1F3C` 低位 `0x0203`（有 VS）、`0x1F78/0x1F7C`
在动，但 IMGO 从不写内存。

### 结论

> **这台设备上，任何一个前端都还没有成功交付过一帧。**
> "IMGO 不写"不是 CAM_A/CQ 的问题，而是**上游 CSI2 数据通路**的问题 ——
> VS/SOF 这类短包能到，像素长包没有到（或没被正确解出）。
> 在这条通路修好之前，所有 CQ/IMGO 的寄存器实验都只能得到 0 字节。

### 与本文其它部分的关系

§1–§6 的寄存器清单和分层**仍然有效**（它们描述的是"数据到了之后要怎么配"），
但**不再是当前关键路径**。当前关键路径见 §7。

### 已排除的解释（别回头）

| 假设 | 证据 |
|---|---|
| IMGO 窗口/常量写错 | gold 全对齐；补 `0x4840/0x4848/0x4898` 无用 |
| CQ 没执行 | mode 1 + `0x74` 触发**能**执行（`0x4820` 精确变哨兵） |
| IMGO 需要每帧写 base（kick） | 每帧重写 `0x4820`，仍 0 字节 |
| frame-header DMA 地址为 0 导致 IOMMU fault | `nofh=1` / `fh=1` 都无用；dmesg 无 IMGO 错误 |
| ISP 没产生中断 | `cam1_legacy` IRQ 20 秒内 +121 次 |
| `0x0104`(RAW_INT_STATUS)=0 说明没事件 | Android 快照里也**是 0**，ISR 会清 |
| TG 配置不完整 | `0x1f10/14/18/24/28/2c/64` 全部按 gold 写入且读回一致 |
| `0x7C` 软/硬复位没做 | 写了完全无效果（该寄存器读回恒定 `0x02`，不接受写入） |

---

## 1. 三层分工（结论先行）

| 层 | 内容 | 能否固化 |
|---|---|---|
| **T0 编译期常量** | 模块使能、中断使能、DMA 调优、TG 静态几何、CQ 静态配置 | ✅ 完全固化，写成 `static const` 表 |
| **T1 开流一次** | 由 sensor 模式 + 缓冲区推出的值（分辨率、stride、IMGO base、CQ 环） | ✅ 固化"结构"，值在 probe/stream_on 时算一次 |
| **T2 每帧** | 缓冲区轮转、帧头（FH spare）、CQ 重装 | ❌ 必须动态（但逻辑在内核里） |
| **T3 用户态** | sensor 出流、分辨率/格式、buffer 队列、最终取帧 | ❌ 不能固化，也不需要固化 |

**净结论：寄存器序列几乎全部可以固化进内核；用户态最后只需要"给我一帧"（V4L2 取流）。**
这也是厂商栈的分工方式 —— 见 §4 的对照。

---

## 2. T0：编译期常量表（可直接冻结）

全部取自 Android 真流式快照（`golden_cama.bin`），单位都是"外层页偏移"。

### 2.1 模块 / 中断使能

| 偏移 | 名称 | 值 | 备注 |
|---|---|---|---|
| `0x0004` | `CTL_EN` | `0x0516ffef` | 与当前 `winx2` 一致 |
| `0x0008` | `CTL_EN2` | `0x3a3ffd88` | 一致 |
| `0x000C` | `CTL_EN3` | `0x01ebb01e` | 一致 |
| `0x0100` | `CTL_RAW_INT_EN` | `0x00877c73` | 含 bit0(VS)/bit6(SOF)/bit14(HW_P1_DONE)/bit16(SW_P1_DONE) |
| `0x0110` | `CTL_RAW_INT2_EN` | `0x000bf785` | 一致 |
| `0x0120` | `CTL_RAW_INT3_EN` | `0x000003ff` | 一致 |
| `0x0130` | `CTL_RAW_INT4_EN` | `0x003fffff` | 一致 |
| `0x0140` | `CTL_RAW_INT5_EN` | `0x003fffff` | 一致 |
| `0x0150` | `CTL_RAW_INT6_EN` | `0`（流中）/ `1`（切换窗口内） | 见 §5.3，**我们从未写过** |
| `0x0058` | `CTL_CD_DONE_SEL` | `0` | 单 sensor 用不到 |

### 2.2 DMA 调优（厂商 `ISP_ConfigDMAControl()` 原文，camera_isp.c:3014）

```c
ISP_WR32(CAM_REG_IMGO_CON(module),  0x80000600);   /* 0x4838 */
ISP_WR32(CAM_REG_IMGO_CON2(module), 0x03000300);   /* 0x483C */
ISP_WR32(CAM_REG_IMGO_CON3(module), 0x01800180);   /* 0x4840 ← 我们漏写 */
ISP_WR32(CAM_REG_IMGO_DRS(module),  0x84000400);   /* 0x4828 */
```

快照里再加三个同块常量（驱动头里没有名字，但 Android 一定写）：

| 偏移 | 值 |
|---|---|
| `0x4848` | `0x03000300` |
| `0x4898` | `0x800c0011` |
| `0x489C` / `0x48A0` | `0x0000ffff` |

> 实测（实验 AC）：补齐这三个之后仍不出帧 —— 但它们是"零成本常量"，
> 写进内核没有副作用，属于 T0。

### 2.3 TG 静态几何（`winx2` 已覆盖 4 个，缺 5 个）

| 偏移 | 名称 | 值 | 状态 |
|---|---|---|---|
| `0x1F00` | `TG_SEN_MODE` | `0x00016001` | ✅ 已写 |
| `0x1F04` | `TG_VF_CON` | `0x00000001` | ✅ 已写（启动位） |
| `0x1F08` | `TG_GRAB_PXL` | `W << 16` | ✅ 按分辨率算（T1） |
| `0x1F0C` | `TG_GRAB_LIN` | `H << 16` | ✅ 按分辨率算（T1） |
| `0x1F10` | `TG_PATH_CFG` | `0x00008000` | ✅（`tgx=1`） |
| `0x1F14` | — | `0x00001430` | ❌ **缺** |
| `0x1F18` | — | `0x0ff00000` | ✅（`tgx=1`） |
| `0x1F24` | — | `0x00000010` | ❌ **缺** |
| `0x1F28` | — | `0x0fffffff` | ❌ **缺** |
| `0x1F2C` | — | `0x00000020` | ✅（`tgx=1`） |
| `0x1F30` | — | `0x008ef07c` | 由分辨率推（T1，gold 的 H=2296 与我们不同模式） |
| `0x1F38` | — | `(W<<16)|(H+1)` | 由分辨率推（T1） |
| `0x1F64` | — | `0x00000019` | ✅（`tgx=1`） |
| `0x1F68` | `TG_DCIF_CTL` | `0` | ✅ 默认即可 |
| `0x1F74` | `TG_SUB_PERIOD` | `0` | ✅ 默认即可 |

> `0x1F14 / 0x1F24 / 0x1F28` 三项从未试过，都是常量，建议直接并进 T0 一起验。

### 2.4 CQ 静态配置

| 偏移 | 名称 | Android 真值 | 我们的状态 |
|---|---|---|---|
| `0x0200` | `CQ_EN` | `0x112` | ✅ 已确认；bit0 决定"是否需显式 `0x74` 触发" |
| `0x0210` | `CQ_THR0_CTL` | `0x21`（bit0 EN + bit5 连续模式） | ✅ 但**只能在 `0x1F04` 之前写一次** |
| `0x0218` | `CQ_THR0_DESC_SIZE` | `0xdb8`（439 槽） | ⚠️ 写了但不进内层页（见 §5.2） |
| `0x0214` | `CQ_THR0_BASEADDR` | 环物理地址 | ✅ 可提交（T1/T2） |

**CQ 环内容本身也是可固化的**：一旦 IMGO 窗口固定，那套描述符（模块 ID = 槽号、
`w0 = reg | (n-1)<<16 | flags<<27`、`w1 = vpage_iova + reg`、NOP=`0x18004494`、
END=`0x06000000`）就是一张静态表，编译时生成、开机拷进 dma-buf 即可。
**唯一必须变的是"值页里 IMGO base 那一项"。**

---

## 3. T1 / T2：开流一次 vs 每帧

### T1（`stream_on()` 里算一次）

```
CTL_DMA_EN   = 0x000bf785            /* 或只开 IMGO 时 0x1，用于调试 */
TG_GRAB_PXL/LIN, 1F30, 1F38          ← 由 sensor 模式
IMGO BASE/XSIZE/YSIZE/STRIDE         ← 由缓冲区（注意 gold 里 YSIZE=0 是正常的）
CQ 环内容 + CQ 基址 + DESC_SIZE
CTL_MISC(0x54) 提交边沿（toggle_db）
TG_VF_CON(0x1F04) = 1                ← 最后一步开流
```

Android 的 IMGO 窗口真值（4080 宽 10-bit）：`XSIZE=0xa27, YSIZE=0, STRIDE=0x13f0`。
**YSIZE=0 不是 bug** —— Android 流式时它就是 0。

### T2（每帧，内核里做）

1. 换 `IMGO BASE`（多缓冲区轮转）
2. 写 FH spares：`0x4850..0x486C`、`0x4874`、`0x4878`
   （gold：`4878 = IMGO base` 的副本，`4850=0xa5`、`0x4854=0xa4` 是标志/序号）
3. 重装 / 触发 CQ（`0x74` bit0 = `CQ_THR0_START`）
4. 中断里把 buffer 交给上层

> 注意：`0x484C`(FH base)、`0x4874`、`0x4878`、`0x4808` 是**每帧**变化的地址类寄存器
> （gold 里 `0x4878` 恒等于 `0x4820`）。它们属于 T2，不属于 T0。

---

## 4. 厂商栈的真实分工（我们照抄的对象）

### 4.1 厂商内核**做**的事

| 位置 | 动作 |
|---|---|
| `ISP_ConfigDMAControl()`（3014，power-on 时由 6700 调用） | 写 IMGO/RRZO/… 的 CON/CON2/CON3/DRS —— **纯常量表** |
| `ISP_Irq_CAM()`（11909） | 按 `IrqStatus` 唤醒各 DMA 的等待队列；`SW_PASS1_DON_ST`→读 `DMA_CQ_COUNTER(0x40AC)`；`HW_PASS1_DON_ST` 且 CQ 计数吻合 → **停 TG** 并调度下半部 |
| `ISP_BH_Switch_Workqueue()`（13088） | 每帧/每次切换的 9 步：见 §5.3 |
| `ISP_ioctl` `NOTE_CQTHR0_BASE`（6010） | 收 HAL 传来的下一帧 CQ 基址 + 计数；必要时走 `immTrigger` |

### 4.2 厂商内核**不做**的事（⇒ 只能来自用户态 / 我们自己补）

| 寄存器 | 谁写 | 结论 |
|---|---|---|
| `IMGO_BASE_ADDR(0x4820)` | **只有读，无写**（camera_isp.c:10443、12615） | 每帧由 HAL 写 |
| `CTL_DMA_EN(0x0014)` | 只有读/加锁，无写 | HAL 写 |
| `CTL_START(0x74)` 触发 | 内核只在 `ISP_BH_Switch_Workqueue` 里写 | 内核可做 |
| CQ 环内容 | 内核不生成（`g_pKWTpipeBuffer` 是 `copy_from_user`） | 用户态/HAL 生成 |

**对我们的意义**：厂商把"每帧的 IMGO base + CQ 环"交给用户态，
是因为它要服务多缓冲/多请求的通用 HAL。我们只有一个固定缓冲区，
**完全可以把这个环做成编译期常量表，把 base 固定在 vb2 队列里**，
于是 T2 只剩"换 buffer + 触发"两件事。

---

## 5. 我们当前缺的东西（按优先级）

### 5.1 六个从未写过的常量寄存器

`0x1F14`、`0x1F24`、`0x1F28`、`0x4840`(IMGO_CON3)、`0x4848`、`0x4898`
—— 全都有 Android 真值，零成本，直接并入 T0。

### 5.2 `0x0218`(DESC_SIZE) 进不了内层页

`db2` 之后 `inn214` = 环基址（正确），`inn218` 恒为 `0x10`（外层写 `0xdb8`）。
`0x0214` 能提交、`0x0218` 不能 ⇒ 两者不在同一双缓冲组，或内层页该偏移映射的是别的字段。
**这是唯一一个"确认存在、尚未修好"的 bug。**

### 5.3 整套"TG 切换"流程我们一次都没做过

`ISP_BH_Switch_Workqueue()` 的 9 步（寄存器级别）：

```
1. CTL_MISC(0x54) &= ~0x10                      关双缓冲
2. CTL_RAW_INT6_EN(0x150) = 0x1                 只留 CQ0 done 中断
3. CTL_SW_CTL(0x7C) = 0 → 1(SW_RST_TRIG) → mdelay(1) → 4(HW_RST) → 0   ← ISP 软/硬复位
4. CQ_THR0_BASEADDR(0x214) = 本帧 CQ 基址
5. CTL_START(0x74) = 0 → CQ_THR0_START(bit0)     触发
   轮询 CTL_START_ST(0x78) bit0 清零 且 INT6_STATUS(0x154) 的 CQ_THR0_DONE_ST
6. 按曝光数调 TG_SEN_MODE / TG_PATH_CFG / TG_DCIF_CTL
7. CTL_RAW_INT6_EN = 0；CTL_MISC &= ~0x10 → |= 0x10   （toggle db）
8. TG_PATH_CFG(0x1F10) &= ~0x100                 放开 TG 双缓冲
9. TG_SEN_MODE |= 1；TG_VF_CON |= 1              重新开流
```

其中 **第 3 步（`0x7C` 的 ISP 软/硬复位）我们从来没做过**。这可能是"配置全对但帧从不结束"
的关键差异之一 —— 复位会把 ISP 内部所有状态机（含 P1 done 的产生逻辑）重新初始化。

### 5.4 PASS1_DONE 不可观测

`CTL_RAW_INT_STATUS(0x104)` 内外层读都是 0，但 Android 快照里**也是 0**
（驱动的 ISR 会清），所以这个寄存器在"没有 ISR"的主线内核上理论上应该累积 ——
它确实没累积。两种解释：（a）真的没有事件；（b）该状态是脉冲型、不可轮询。
**判定方法**：在主线内核里挂上 ISP 中断（`1a030000.isp` 的 IRQ），
用 ISR 计数直接观察 VS/SOF/P1_DONE 有没有来。这是下一步最有价值的仪表。

---

## 6. 建议的内核形态

```
platform driver (mt6833-camisp)
  ├─ probe: 取 reg 基址(outer/inner)、irq、M4U(IOMMU) 端口、clk/power
  ├─ T0 常量表：static const struct reg_val dma_tune[] / tg_static[] / cq_static[]
  ├─ stream_on():  T1 计算 → 提交边沿 → TG_VF_CON=1
  ├─ ISR:  读 INT_STATUS → 计数 VS/SOF/P1_DONE → 若 P1_DONE:
  │        · vb2_buffer_done(当前)        （T2 步骤 1/4）
  │        · IMGO base = 下一个 buffer
  │        · 触发 CQ（0x74 0→1）          （T2 步骤 3）
  └─ video_device: V4L2 + vb2，用户态只调 REQBUFS/QBUF/DQBUF/STREAMON(TRUE)
```

**能固化进内核的**：T0 全部、T1 全部、CQ 环模板、切换流程（§5.3）本身。
**必须留在用户态的**：sensor 出流（`/dev/video0` CAMSV 已经在用）、分辨率/像素格式、buffer 所有权。

---

## 7. 下一步（2026-12-06 修定：路径已转向）

**旧计划（挂 ISP 中断、补 `0x7C`、修 `0x0218`）已全部做完，结论见 §0：
问题在 CSI2 上游，不在 ISP 寄存器。** 现在按下面顺序走。

### 7.1 现状：CSI2 收包正常，sink 端拿不到像素（已实测）

> **方向更正（2026-12-06）**：树内 `Documentation/driver-api/media/mediatek-mt6833-camera.rst`
> 与上游 `docs/camera/BRINGUP.md` 都已明确：S5KJN1 出**两条虚拟通道**
>
> ```
> VC0 / DT 0x2b (RAW10) / 4080x3072  → SENINF mux0 → CAM_A（主图，需要 CQ）
> VC1 / DT 0x30 / 636x3056 (640B)    → SENINF mux1 → cammux5 → CAMSV3（PDAF 元数据）
> ```
>
> **CAMSV3 载的不是图像，把它指向 4080x3072 是 off-design。**
> 本节下面"先让 `/dev/video0` 抓到一帧"只能当作链路体检，不是目标；
> 真正的目标是 **cammux0 → CAM_A**。

上游仓库 `Evergo-Mainline/evergo-distro-builder` 的 `camera-test` 分支文档
（`docs/camera/BRINGUP.md`、`docs/camera/REGISTERS.md`）把阻塞点写成
"CSI2 → SENINF mux 像素未转发"，本次实测**完全复现并补上了仪表**。

**仪表（已存在，无需改内核）**：`/sys/kernel/debug/mtk-seninf/`
`dump`（读 `priv->base`）、`csi2`（按 `input->base` 读 CSI2 块）、`poke`（写任意偏移）、`stream`。

> 窗口映射：`input->base = priv->base + 0x1000 * seninf_id`。
> 本机 port0 的 `seninf_id = 2` ⇒ CSI2 块在 **`0x1a006000`**（＝ `priv + 0x2000`）。
> 因此 `poke` 要用 **`2a10` / `2a14` / `2ad4` / `2adc`**，用 `0a10` 会写到别的实例。

**实测证据（传感器在出流）：**

```
2ad4 = 13ec002b   ← 收到的包头：行长 0x13ec=5100 字节、DT 0x2b(RAW10)
2adc = 0x051d → 0x17f2 → 0x113d   ← 活动计数持续变化
```

⇒ **CSI2 确实收到了合法的 RAW10 像素长包**，sensor/PHY/CSI2 这一段是通的。

**但 sink 端：**

- CAMSV3 每次中断都是 `st=0x41`（VS+SOF）、`don=0`、`seq=0xffffffff`
- `/dev/video0` 一直 `captured 0 frame(s)`
- 把 CSI2 `INT_EN` 从 `0x106` 全开到 `0x71f` 后，`INT_STATUS` 仍是 `0x00000000`
  （Android 快照里也是 0，ISR 会清，所以这个寄存器不能单独用作判据）

**本次新定位的两个具体候选（都还没修好）：**

**① `0x0008`(SENINF_TOP_MUX_CTRL) 的路由被 golden 表覆盖。**
驱动 `mtk_seninf_top_mux_setup()` 先写 `nibble[mux_id] = seninf_id`
（mux0 ← 实例 2 ⇒ `0x32100002`），但随后 `mt6833_seninf_golden[]` 又把
`0x0008` 写成 **`0x32100000`**（mux0..4 ← 实例 0）。
即 mux0 被指到了**没有数据的 CSI2 实例 0**。
（实测 poke `0008 32100002` 能写进去，但单独改不够，见 ②。）

**② mux0 的 `SRC_SEL` = 0，而 vendor 用的是 9。**
`SENINF_MUX_CTRL(0xd00)` 的 bits[15:12] = `SENINF_SRC_SEL`。
golden 里 mux0 是 `0x00000001`（`SRC_SEL=0`），而代码注释明确写着
"stock 上喂 cammux5/CAMSV 的 mux 配的是 `SRC_SEL 9` 而不是 8"。
实测 poke `d00 80009000`（EN + SRC_SEL=9）配合 ①，`don` 仍为 0。

**已排除（本轮实测）**

| 假设 | 结果 |
|---|---|
| `cammux5` 指向错 mux | `0x0404 = 0x07060004` 已正确（cammux5 字段在 bits[11:8]，值 = mux0） |
| 把 `cammux5` 改指别的 mux | 无效 |
| mux0 缺 `MUX_EN`(bit31) | 补上无效 |
| CSI2 没收到包 | ✗ 已证明收到（`0x13ec002b`） |
| DTS `data-lanes`/`clock-lanes` 写错 | 主线 seninf **不解析**这两个属性，改它无效，别为它刷机 |
| sensor lane 数 | vendor `SENSOR_MIPI_4_LANE`，与我们 4 lane 一致 |

**③ `0x0008`(TOP_MUX) 把 mux0 指到了没有数据的 CSI2 实例（本轮最具体的一条）。**

`SENINF_TOP_MUX_CTRL` 的编码是 `nibble[mux_id] = seninf_id`
（见 `mtk_seninf_top_mux_setup()`：`val |= (seninf_id & 0xf) << (mux->mux_id * 4)`）。

- 本机 port0 的 `seninf_id = 2`（`input->base = priv->base + 0x1000 * seninf_id`
  ⇒ CSI2 块在 `0x1a006000`，也就是 `priv + 0x2000` 窗口）
- 驱动先写对了 `0x0008 nibble0 = 2`
- 但紧接着 `mt6833_seninf_golden[]` 又写 **`0x0008 = 0x32100000`**
  ⇒ `mux7←3, mux6←2, mux5←1, **mux0..4←0**`

**即 mux0 被指向 CSI2 实例 0，而真正收到 RAW10 包的是实例 2。**
这对上树内文档里那句 "no frame start reaches the TG from cammux0"。

实测：在流已启动后 poke `0008 32100002`（读回确认已生效）再启动 CAM_A TG，
`IMGO` 仍为 0 字节、`INT_STATUS` 仍 0。
⇒ 这条路由错配是**必要但不充分**的（也可能 nibble 语义与我假设不同，需厂商 dump 校准）。

**下一步**：需要 Android 运行态下 `0x1a004000` 窗口的
`0x0008` / `0x0d00` 块 / 实际收包的 CSI2 实例三者对照
（上游文档 §6 选项 A 的最小版本，只需这一个窗口，不需要刷回 Android 做全量），
或者 MT6833 SENINF 寄存器手册。在此之前继续用 poke 盲试收益很低。

### 7.2 之后的顺序

1. CAMSV 能出帧 → 记下可用的 `mux[]`/DMA 配置作为"已知良好基线"。
2. 把 SENINF 的 cam-mux 从 `cammux 5`(CAMSV) 切到 CAM_A，再验 CAM_A 出流。
3. 回到 §5 的 CQ/每帧切换：那时才有意义。
4. 最后才做 §6 的内核固化（T0/T1 常量、vb2 队列）。

---

*本文所有"Android 真值"均可从 `golden_cama.bin` 直接复现：*
`python3 -c "import struct;d=open('golden_cama.bin','rb').read();print(hex(struct.unpack_from('<I',d,0x4820)[0]))"`

---

## 8. b573 实测结果（2026-12-06，已刷入真机）

### 8.1 补丁本身有效

```
mt6833 top mux: 0x0008 <= 0x32100002 (mux0 <- seninf 2) reads 0x32100002
mt6833 start: port 0 intf 2 mux 0 cammux 5 csi2=0000000f
mux0 ctrl=0x00000001 ctrl1=0x001f0208 topmux=0x32100002
```

`/sys/kernel/debug/mtk-seninf/muxfix` 已出现，确认新内核在跑。
注意 `mtk_seninf_mt6833_start()` 会被调用**两次**（start + post-start），两次都会重写
`0x0008`，也都会重放 golden 表 —— 所以运行中 poke 的任何值都会在下次开流时被冲掉。

### 8.2 但 CAMSV 仍然没有 P1_DONE

每 45 ms 一次中断，2 分钟不变：

```
csirq#N st=00000041 don=0 tg=XX XX0203 mod=40000015 pak=00000006 base=fe000000 seq=4294967295
```

`st=0x41` = VS+SOF；**没有 bit4/5（TG_ERR/TG_GBERR），也没有 bit11/12（P1_DONE）**。
TG 不报错，只是"行/帧完成"这道门永不开。

### 8.3 muxfix 的 FIFO 假设是错的

写入 `muxfix=1` 后 `ctrl` 仍是 `1`（`0d00` 只接受 bit0），而
`ctrl1 = 0x001f0208` 的 bits[21:16] 已经是 `0x1f` —— **FIFO_PUSH_EN 在 `0x0d04`
而不是 `0x0d00`，而且 vendor 早就配好了**。强行改成 `0x3f` 也无变化。
（`muxfix` 保留但意义有限，真正有用的读数是 `ctrl1`。）

### 8.4 各寄存器的可写性（poke 回读实测）

| 偏移 | 写入 | 读回 | 结论 |
|---|---|---|---|
| `0x0008` | `32100002` | `32100002` | 全可写 |
| `0x0d00` | `0000f001` | `00000001` | **只有 bit0 可写** |
| `0x0d04` | `00ff0208` | `003f0208` | bits[21:16] 可写（掩码 0x3f） |
| `0x0d10` | `80009000` | `80000000` | **只有 bit31 可写** |
| `0x0140` | `00001000` | `00001000` | 可写，但见 §8.5 |

⇒ 0xd00 与 0xd10 可写掩码完全不同，说明它们不是同一类寄存器，
"0xd00 + 0x10*i 是 mux i 的 ctrl"这个假设本身需要修正。

### 8.5 CAMSV 整块寄存器与 vendor 逐项对比：只有两处差异

完整 dump（非零项）与 `docs/camera/REGISTERS.md` 的 vendor 值对比，
`010/014/018/04c/130/134/138/13c/420/430/434/43c/440/444` **全部一致**，只剩：

| 偏移 | vendor | 我们 | 实测结果 |
|---|---|---|---|
| `0x140` TG_PATH_CFG | `0x1000` | `0` | 写 `0x1000` 后 **CAMSV 中断直接停**（6 s 内 0 条），还原 `0` 后要重开流才恢复 ⇒ bit12 是"停双缓冲加载"类，不是缺的开关 |
| `0x438` STRIDE | `0x000b1fe0` | `0x08071fe0` | 低 16 位都是 `0x1fe0`(8160)；写成 vendor 值无变化 |

### 8.6 cammux 配置确认无误

```
0410 = 0000e021   /* cammux0 + cammux5 使能 */
0420 = 002b0003   /* cammux0: VC0, DT 0x2b */
0434 = 002b0003   /* cammux5: VC0, DT 0x2b（驱动已从 vendor 的 00300103 改写） */
0404 = 07060004   /* cammux5 字段(bits[15:8]) = 0 → mux0 */
```

### 8.7 结论：SENINF mux 不转发，且软件侧已无"明显没配"的项

CSI2 收包正常（`0x2ad4 = 0x13ec002b`，5100 字节 RAW10 行），
TOP mux 路由已正确指向实例 2，cammux 与 CAMSV 窗口/PAK/使能全部对齐 vendor，
`don` 仍为 0 ⇒ 剩下的是 **SENINF mux 内部的数据转发条件**，
它由 `0x0d00` 里我们写不进去的那些位（或一个尚未定位的使能/握手）控制。

继续盲试的性价比已经很低。需要的东西没变：
Android 运行态下 `SENINF` 窗口的对照 dump，或 MT6833 SENINF/CAM_MUX 寄存器手册。

---

## 9. 2026-12-06 下半场：厂商 seninf 寄存器语义 + 自查纠正

### 9.1 已做：`camraw` 的 CQ 环过滤

`camraw_cqgold_build()` 原来是整表无过滤重放，已加 `camraw_cqgold_skip()`：

- 状态 / 只读：`0x0104 0x0108 0x0154 0x0158 0x1f38 0x1f3c 0x4068 0x40a0 0x40a4 0x40ac 0x40b4`
- CQ 自身：`0x0074 0x0078 0x007c 0x0200 0x0204 0x0208 0x0210 0x0214 0x0218 0x021c`
- DMA / FH 地址：`0x4808 0x4820 0x484c 0x4878`

其中 `0x4878 = 0xec9fd000` 与被特意排除的 `0x4820` 是**同一个 vendor IOVA**，
配上 golden 里 `0x40bc` 打开的 frame-header DMA 就会打到未映射地址。
跳过后会打印 `cqgold: replayed N golden entries, skipped M ...`。

### 9.2 自查纠正：`0x0008` 不是 TOP mux

厂商 `imgsensor/src/common/v1_1/seninf.c: seninf_dump_reg()` 给出的权威映射：

```
SENINF_TOP_MUX_CTROL_0 = 0x0010     TOP_MUX_CTROL_1 = 0x0014
SENINF<i>_CTRL       = 0x0200       SENINF<i>_CSI2_CTRL = 0x0210
CSI2_EN  = 0x0A00   CSI2_IRQ_STATUS = 0x0AC8   PACKET_CNT = 0x0ADC
MUX_CTRL_0 = 0x0D00 MUX_IRQ_STATUS = 0x0D18    MUX_SIZE   = 0x0D30
```

⇒ **TOP mux 路由在 `0x0010`，而驱动本来就写 `0x0010 = 0x03020202`（mux0 ← 实例 2）。**
b573 里我给 `0x0008` 打的"路由修正"打在了厂商根本不 dump 的寄存器上，
**路由本来就是对的**，那条补丁应视为无效（无害，但不是修复）。

### 9.3 新仪表：`0x0AC8` CSI2_IRQ_STATUS

以前一直读 `0xa14`（主线头文件里叫 CSI2_INT_STATUS），厂商真正 dump 的是 `0x0AC8`：

```
流中: 0xac8 = 0x20fd0325     0xad4 = 0x13ec002b（行长 5100 / DT 0x2b）   0xadc 递增
清除: 写 0xffffffff → 立刻回到 0x325
```

`0x325`（bit0/2/5/8/9）是**恒定状态位**，不是累积计数；`0x20fd0325` 的高位才是可累积的事件。
⇒ CSI2 侧确实有状态/事件，但拿不到位定义，暂时无法判定是 ECC/CRC 还是普通通路状态。

### 9.4 其它两条确认

- **SENINF 窗口是别名镜像的**：`0x1a006a00` 与 `0x1a008a00` 内容逐项相同，
  所以驱动里 `ifb + 0x2a00` 那种"绝对偏移再叠加"的写法**没有写错地方**（虚惊）。
- **mux 行长改成实际值无效**：`0xd28` 原为 `0x01fd0000`(8144)，写 `0x13ec0000`(5100)
  读回 `0x03ec0000`（高 4 位被屏蔽），`don` 仍为 0。
- `0x0D18`(MUX_IRQ_STATUS) 恒为 `0xc`、不可写，不是活动计数器。

### 9.5 关于"拿 Android 的 SENINF dump"

`docs/camera/MATERIALS.md` 指的 `D:\evergo\android-camera-dump\`
（含 `final/live_regs.txt` 的 `SENINF_REG_ALL` 288 项）**在本机不存在**
（D 盘没有 `evergo` 目录，`/root` 无读权限）。两条路：

1. 去那台有 `D:\evergo\` 的机器上取 `final/live_regs.txt` 与 `camA.txt`（最省事）；
2. 否则只能刷回 Android 现场抓 —— 且只需**只读** `/dev/mem`，不必改任何 Android 内核。

在拿到之前，本地可用的替代就是厂商内核源码（本文 §9.2 即从中得出）。

---

# §10 2026-12-06 Android SENINF 实机 dump 与由此得到的结论

## 10.1 怎么拿到的（无需改 Android）

`/dev/seninf` 是厂商留下的字符设备，mmap 直接把 SENINF 窗口（`0x1a004000`，`0xa000`）
映射进用户态。静态小程序 `seninfdump`（`com-log/seninfdump.c`）以 root 打开它、
`mmap(NULL, 0xA000, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0x1A004000)`，把 40 KB 原样
写盘。在 stock Android 上直接可跑，不需要 `/dev/mem`。

两份快照存在 `camera-ref/`：

| 文件 | 场景 |
|---|---|
| `android-seninf-idle.bin` | 相机完全关闭 |
| `android-seninf-stream.bin` | 主摄预览中（S5KJN1 出流） |

`camera-ref/` 里的偏移都是**相对 `0x1a004000`**。

## 10.2 idle -> streaming 的关键变化（共 43 个字）

与我们逐项一致的部分（比对后无差异，即已正确）：

```
0x0010 = 0x03020202   TOP cam mux 路由
0x0400/0x0404/0x0408/0x040c           cammux 源选择（每 cammux 1 字节）
0x0410 = 0x0000e021                   cammux 使能（bit0 + bit5 + bit13..15）
0x0420 = 0x002b0003                   cammux0: VC0 / DT 0x2b (RAW10)
0x0434 = 0x00300103                   cammux5: VC1 / DT 0x30
0x0d00..0x0d30                        mux0（含 FIFO_PUSH_EN = 0x1f）
0x2a00..0x2a24                        CSI2 实例 2
0x2ac8 = 0x00000325                   CSI2 状态：**正常值**，不是错误
```

## 10.3 一个被推翻的结论

`0x0d40` 与 `0x0da0` 曾被当成"mux0 几何配置"，并按 Android 值写进 golden 表。
实测：`0x0d40` **写不进去**（写 `0x00020002` 读回 `0`），`0x0da0` 写完会被硬件改
（`0x40004000` -> `0xc40043f0`）。两个都是**运行期状态**，Android 上的
`0x00020002 / 0x40004000` 是数据流跑起来的结果，不是配置。b574 的这次"修正"因此
无效（无害）。同理 `0x0da4` 读出的是"每帧像素数"回显（4080x3072 = `0x00bf4000`）。

## 10.4 由此确认的三个真实驱动 bug（b575 修复）

1. **CSI2 块偏移算了两遍。** `ifb + MT6833_CSI2_BLOCK` 中 `ifb` 已经含
   `0x1000 * seninf_id`，而 `MT6833_CSI2_BLOCK` 又是实例 2 的绝对偏移 `0x2a00`
   -> 实际写到 **`0x4a00`（SENINF 实例 4）**。Android 流式 dump 里 `0x4000` 这一整
   页全 0，厂商从不碰。改为 `ifb + 0x0a00`（`MT6833_CSI2_OFF`）与
   `ifb + 0x210`（`MT6833_CSI2_CTRL_OFF`）。
2. **TOP mux 的手写回填是无意义的偏离。** `0x0008` 在主线头文件里是
   `SENINF_TOP_MUX_CTRL`，Android 流式时是 `0x32100000`（golden 表本来就写这个值），
   而手写逻辑把它改成 `0x32100002`。已删除。
3. **CAMSV 的 IMGO stride 高半部分硬编码 `0x0807`。** 那是 636x3056 PDAF 字节流快照
   的值；RAW10 应为 `sparams.imgo_stride = 0x000B0000`（厂商 4080x3072 RAW10 dump
   正好读 `0x000b1fe0`）。改为按像素格式取值。

## 10.5 b574/b575 之前已排除的因素（实测）

- 传感器两个虚拟通道**都在正常出包**：`0x2ad4` 在 `13ec002b`(VC0/RAW10, 5100 B 行)
  与 `027b0130`(VC1/DT0x30, 635 B 行) 之间切换，`0x2adc` 递增，`0x2ad0` 在 1..4
  的 DT 槽位间轮转。CSI2 收得很干净。
- 关掉 cammux5 使能位（`0x0410` bit5）后 CAMSV 中断**完全停止**，重新打开后帧计数从
  0 重新开始 —— 说明 VS/SOF 确实经由 cammux5 送达，通路是连通的。
- `st = 0x41` = VS + SOF，**从不出** bit4/5/16（TG_ERR/GBERR/IMGO_ERR），也从不出
  bit11/12（PASS1_DON）。
- DMA 缓冲区 **全 0**：`vid.py` 的 `VID_PEEK=1` 抽出 4 个 buffer 的头尾各 32 字节，
  全零 —— 一个像素都没落地。
- 因此当前状态是：**cammux 只转发了时序（短包），长包的像素负载没有到 CAMSV**。

## 10.6 下一步的关键缺口

SENINF 侧已经和 Android 逐字节对齐，嫌疑落到 **CAMSV 引擎自身**，而我们**没有
Android 的 CAMSV 参考 dump**。

可用的获取方法：`/dev/seninf` 的 mmap 很可能不校验长度/偏移（厂商常见写法），
用 `mmap(NULL, 0x93000, ..., fd, 0x1A004000)` 或直接请求更大长度，就有机会把
`0x1a092000`（camsv3）一起映射进来。若不行，再看 Android 上是否有
`/dev/camera-isp` 之类的节点可以 mmap CAM 窗口。

---

# 11. Android 侧参考数据的获取与结论（2026-12-06，root 可用后）

## 11.1 怎样读到 Android 的相机寄存器

`adb root` 可用后（KernelSU，`context=u:r:ksu:s0`）有两条路。

**`/dev/camera-isp` 的 mmap**（`cammap.c`）。`ISP_mmap()` 的白名单只有
`CAM_A/B/C_BASE_HW`、三个 `*_INNER_BASE_HW`、`CAMSV_0..7_BASE_HW`，命中后直接
`remap_pfn_range(vma, vma->vm_start, vma->vm_pgoff, len, prot)` —— 把调用者要求的
那个物理页交出去，不做任何其它检查。所以：

```
cammap <base> [len] [out]     # 打印字，并可把原始字节写到 out
```

`0x1a092000` 读出来的值和主线的预期**完全对得上**（`0x010=40000015`、
`0x018=00031871`、`0x130=00012001`），说明这条路是可靠的。

**`ISP_READ_REGISTER` ioctl 不可用**：`camdump scan` 对 0..23 全部报 `off`。原因
不是 ioctl 编错（错误的 ioctl 号会返回 `ENOTTY`，而这里返回的是 `EFAULT`，即
"该模块时钟关着" 那条分支），而是**厂商 HAL 从来不走 `ISP_POWER_CTRL`**：它直接
mmap 寄存器窗口自己写。内核里的 `G_u4EnableClockCount[]` 恒为 0。

**`/proc/isp_regs` 可以换窗口**（我加进去的 ISPDBG v3）：`write "m off n"` 选
module / 字节偏移 / u32 个数。用 root 校准了模块号：

```
mod4 = mod7 = CAM_A 内容（0x0516ffef…）    mod5 = mod8 = CAM_B 内容（0x05166bee…）
其余 mod 读 0（对应块未上电）
```

**DT 命名是 1-based**：`camsv3@1a092000`。所以 "CAMSV2"（0-based）在 DT 和
`/proc/interrupts` 里都叫 `camsv3`，两者不矛盾。

**读不到的东西**：`/dev/mem` 在 Android 侧不存在；`ISP_mmap` 白名单不含
`0x1a000000`(CAMSYS) 和 `0x1a00f000`(LARB/SMI)，所以时钟门控与 SMI 的
`MMU_EN` 目前没有观测手段。

## 11.2 CAM_A 是真正的 RAW 引擎

相机开/关各 dump 一次 CAM_A 前 0x400，差异 106/256 字 —— 开门时整套寄存器被写入，
关门时归零。关键值（`cam_regs.h` 的 `CAM_REG_*` 偏移）：

```
0x004 CTL_EN       = 0x0516ffef     0x008 CTL_EN2 = 0x3a3ffd88
0x00c CTL_EN3      = 0x01ebb01e     0x014 CTL_DMA_EN = 0x000bf785
0x018 CTL_DMA2_EN  = 0x00000308     0x048 CTL_FMT_SEL = 0x01081091
0x200 CAMCQ_CQ_EN  = 0x00000112
0x210 CQ_THR0_CTL  = 0x00000021     0x214 CQ_THR0_BASEADDR = <每次都不同>
0x218 (anon)       = 0x00000db8     0x21c CQ_THR1_CTL = 0（基址已设但未使能）
```

`0x074 CTL_START` 与 `0x078 CTL_START_ST` **在流式期间都是 0** —— 启动完全由 CQ
线程驱动，不是 CPU 写 CTL_START。

只有 **CAMSV2(0x1a092000)** 的 `MODULE_EN` 非零，其余 7 个 CAMSV 全为 0。即
Android 也只用了这一路 SV，做 636×3056 的 PDAF 元数据。

## 11.3 Android 的 CAMSV2 完整程序（权威参考）

`camera-ref/android-camsv2-stream.bin`（0x1000 字节，相机出流时）与
`android-camsv2-idle.bin`（关机时全 0）之差即厂商写的全部内容：

```
0x010 = 40000015  MODULE_EN        0x018 = 00031871  INT_EN
0x02c = 00000010                   0x030 = 00008005  CLK_EN
0x038 = 01000000                   0x03c = 00053c93
0x048 = 00000002                   0x04c = 00000048
0x130 = 00012001  TG_SEN_MODE      0x134 = 00000001  TG_VF_CON
0x138 = 027c0000  GRAB_PXL(636)    0x13c = 0bf00000  GRAB_LIN(3056)
0x144 = 00001430                   0x154 = 00000010
0x158 = 0fffffff                   0x160 = 001da83c
0x168 = 027c0bf1                   0x194 = 00000019
0x1b0 = 00000001                   0x2d0 = 000e0010   0x2e4 = 0000004a
0x418 = 61000000                   0x420 = <IMGO 基址>
0x42c = 00800080                   0x430 = 0000027f  XSIZE(639)
0x434 = 00000bef  YSIZE(3055)      0x438 = 08070280  STRIDE
0x43c = 80000080  CON              0x440 = 00400030   0x444 = 00200010
0x44c = 00800080                   0x51c/0x52c/0x530/0x534/0x53c = 第二组 DMA
0x800 = 00000001   0x804 = <CQ 基址>            <- CAMSV 也有自己的 CQ
0xa00 = 00008c00   0xa04 = 0002c6c8             <- FBC(压缩) 在 Android 上是开的
```

和我们 b575 的差异（按重要性）：

- `0x438 STRIDE`：Android `0807_0280`，我们 `000b_1fe0`。低半是我们自算的
  bytes/line（4080×RAW10 = 8160，几何不同所以可比性有限），但**高半 `0x000b`
  是主线 `fmt_to_sparams()` 自己发明的** —— 厂商树里根本没有 CAMSV 驱动，
  这个格式字段没有任何参考来源。
- `0x030 CLK_EN`：Android `0x8005`，我们 `0x8007`（多 bit1）。
- `0x04c`：Android `0x48`，我们 `0x6`。
- `0x048`：Android `2`。
- 我们完全没写的：`0x144 0x154 0x158 0x160 0x168 0x194 0x1b0 0x2d0 0x2e4
  0x418 0x42c 0x440 0x444 0x44c 0x800/0x804(CQ) 0xa00/0xa04(FBC)`。

## 11.4 golden 表是可信的（用户中途动过设备的修正）

用户反馈：取数期间动过设备 → 场景变了。用"相机不动、连拍三次"的办法把纯动态
寄存器分离出来（三份之间任一份不同即算动态，共 164 字），再从 golden 对比里
剔除，得到 55 处"非动态"差异，逐一检查后全部是查表/统计类：gamma LUT
（`0x14d0..0x14dc` 单调递增）、AE/AWB 统计（`0x1800..0x183c`）、crop 窗口
（`0x82c..0x83c` 与其 inner 别名 `0x3a00..0x3a54`）、LSC/噪声种子
（`0x13e0..0x13e8`）、增益表（`0x580..0x58c`、`0x5d0/0x5e0`）。

**结论：`mt6833_cam_a_golden.h` 回放的程序内容是对的**，不存在"golden 抓错模式"。
所以问题不在寄存器值本身。

## 11.5 /proc/isp_mem 读 CQ 描述符环失败（域选错）

`/proc/isp_mem`（我加的 ISPDBG v4）本可以按 IOVA 读内存，从而看到 HAL 组装的
CQ 描述符环 —— 那是**内核从没见过的用户态契约**，而主线 `camraw` 里的描述符
编码是猜的（`ctrl` 的 bit27..29 = `ADDR_HI = 3`）。

实测：
```
echo "t 7 fa9a4000 36e" > /proc/isp_mem     # THR0 基址，878 words
#mem mod=7 iova=00...fa9a4000 want=878 got=878 err=0 via=mtk_iommu
```
读到了 878 个字，两次读**完全一致**，但内容是乱码：按 8/12/16 字节步长去匹配
"`ctrl` 低 16 位是寄存器偏移且 bit27..29=3" 的结构，命中率只有 2~4%，不是描述符环。

原因：`ispdbg_mem_capture()` 先调 `mtk_iommu_find_domain_for_iova()`，它返回
**第一个能翻译该 IOVA 的域**。MTK 的多个 M4U 域共用同一段 IOVA 空间，
所以很容易命中别人的页表，稳定地读到另一个缓冲区。要修就得按 SMI larb 设备
取域（`iommu_get_domain_for_dev(larb_dev)`），这需要重编厂商内核。

## 11.6 下一步

1. **把 CAMSV 做成和 Android 完全一样**：636×3056、`STRIDE=0x08070280`、
   `XSIZE=0x027f`、`YSIZE=0x0bef`、补齐上表全部偏移（含 `0xa00/0xa04` FBC、
   `0x800/0x804` CQ、`0x2d0`、`0x144`、`0x160`、`0x168`、`0x1b0`、`0x418`、
   `0x42c`、`0x440`、`0x444`、`0x44c`），`CLK_EN` 改 `0x8005`，`0x04c` 改 `0x48`。
   这是唯一一路我们有**完整、已验证可工作**的 Android 参考的通路；成了就是第一个
   真正落地的帧，也就同时证明 SENINF→cammux→前端这条链是通的。
2. 若 CAMSV 对齐后仍无数据，则问题在 CAMSV 之外：时钟/SMI 的 `MMU_EN`/IOMMU 域。
   那时再重编厂商内核，给 `/proc/isp_mem` 修域选择，并给 `ISP_mmap` 白名单加
   `CAMSYS(0x1a000000)`、`LARB(0x1a00f000)`，直接读 Android 的门控与 `MMU_EN`。
3. 顺手清理 `mt6833_seninf_golden[]` 里 `0x0d40/0x0da0/0x0da4` 三项（只读运行时
   状态，写了没用），并在注释里写明原因。

---

# 12. b576：CAMSV 改成与 Android 逐位一致

## 12.1 做了什么

**`mtk_camsv30_hw.c`**

- 新增 `mtk_camsv30_abs_write/read()`：按**绝对块偏移**访问。原来的
  `mtk_camsv30_write(priv, 0x048, ...)` 实际落在 `0x058`，`0x04c` 落在 `0x05c`
  —— 这个文件里好几条注释就是踩这个坑留下的。
- 新增 `mt6833_pdaf_prog[]`：**39 个寄存器的权威表**，逐字抄自 Android 的
  CAMSV2（`0x1a092000`，DT `camsv3`）出流快照，只保留两次独立 dump（间隔一小时、
  跨一次息屏）**完全一致**的字。排除的全是驱动自己管或本身就动态的：
  `0x000/0x03c` 帧计数、`0x01c` INT_STATUS、`0x134` TG_VF_CON（流开关）、
  `0x16c` TG_INTER_ST、`0x1a8/0x1ac`、`0x400` DMA 状态、`0x420` IMGO 基址、
  `0x800/0x804` CAMSV 自己的 CQ、`0xa04` FBC_IMGO_CTL2（每次不同）。
- 对比 b575 的实际修正：`CLK_EN 0x8007→0x8005`、`PAK 0x6→0x48`、
  `FMT_SEL 0x1→0x0`、补上 **19 个从未写过的偏移**
  （`0x144 0x154 0x158 0x160 0x168 0x194 0x1b0 0x2d0 0x2e4 0x42c 0x440 0x444
  0x44c 0x51c 0x52c 0x530 0x534 0x53c 0x760 0x774 0x7b4 0x7bc 0x7c4 0xa00`）。
- `0x438` 的格式高半：8-bit Bayer 从 `0x000B` 改为 **`0x0807`**（Android 的唯一
  字节宽样本）。原来的 `0x000B` 是拿 10/12-bit 类比推的，厂商树里没有 CAMSV
  驱动，无任何参考。
- 几何量（`0x138/0x13c/0x430/0x434/0x438`）仍由协商格式算，`bpl` 上取整到 16
  —— 这样协商 636 时得到 `stride=640 / XSIZE=639`，与 Android 完全一致。
- `IMGO_FBC`（`0x02c`）从 `0x1` 改为 `0x10`（Android 值）。
- `MODULE_EN` 回放时先清掉 bit4（IMGO_EN）：`setup()` 在 REQBUFS 阶段跑，那时
  IMGO 基址还是 0，使能了会锁存一个永远清不掉的错误；`update_buffers_add()`
  在拿到缓冲后再置位。
- 开关：`mtk_camsv30_hw.camsv_vendor_exact=0`（默认 1），也可
  `echo 0 > /sys/module/mtk_camsv30_hw/parameters/camsv_vendor_exact`。

**`mtk_seninf.c`**

- 新增 `mt6833_pdaf_mux`（默认 1）。b575 把 cammux5 指到了 mux0/VC0；现在恢复
  Android 的路由并**把 mux1 打开**：

  ```
  mux1   1d00=00000001 1d04=001f0209 1d10=80000000 1d18=00000004
         1d20=0bf0027c 1d28=004f0000 1d30=0bf0027b 1d34=0000027b
  cammux 0404=07060104 (cammux5<-1)  0434=00300103 (VC1, DT 0x30)
         0550=00000002  0554=0bf0027c  0558=0bf0027c
  ```
  注意检查窗口是 `height<<16 | width`，所以 cammux5 是 `0x0bf0027c`、
  cammux0 是 `0x0c000ff0`。mux1 与 mux0 的唯一差别是源选择器 `0x09` vs `0x08`、
  多一个 `0x1d18=4`、窗口不同。

## 12.2 为什么选这条路

这是我们**唯一**拥有"完整且已验证能工作"的 Android 参考的通路。CAMSV 历史负面
结论是"DMA 引擎一个总线事务都不发"（把 IMGO 基址改成未映射的 `0xdeadb000`
跑 3 s 也没有任何 IOMMU fault）。如果补齐这 24 个偏移 + 修正 3 个错值之后仍然
一个字节都不写，嫌疑就可以干净地推到 CAMSV 之外（时钟 / SMI `MMU_EN` /
IOMMU 域），而不是继续在寄存器值上打转。

## 12.3 测试步骤

```
# 刷 b576 后，在 mainline 上（/tmp 每次重启会清空，重新推 vid.py）
python3 vid.py /dev/video0 grab 5 BA81 636 3056
dmesg | grep -E "vendor-exact|pdaf mux|csirq|IMGO armed"
```

要看的三个信号：

1. `vendor-exact CAMSV replay: 39 registers, 0x030=00008005 0x04c=00000048 0x438=08070280`
   —— 回放确实落到了硬件（三个值应与 Android 逐位相同）。
2. `mt6833 pdaf mux: mux1 on, cammux5 <- 1 (VC1/DT 0x30 636x3056), 0x1d04=001f0209`
   —— mux1 被接受（回读值等于写入值）。
3. `csirq#N ... don=<非 0>` —— PASS1_DON 第一次出现就是成功；缓冲区不再是全 0。

## 12.4 b576 产物

```
boot-b576.img  134217728 B  sha256=9b695ed5d749ca8b88c1ca56d41bd463a1798bba16bda57f6a4dc7e6a80a07e4
stamp=EVERGO366 build=b576 kernel=24065586 ramdisk=3928134 dtb=169925
Image.gz 23894914 B
```

---

# 13. b576 上机实测（2026-12-07）

## 13.1 回放确实生效

```
dmesg: vendor-exact CAMSV replay: 39 registers, 0x030=00008005 0x04c=00000048 0x438=08070280
```

三个探针值与 Android 快照**逐位相同**。出流期间 dump 整窗：

```
module_en=40000015 fmt_sel=00000000 int_en=00031871 int_st=00000000
sw_ctl=00000002 clk_en=00008005 pak=00000048
tg_sen_mode=00012001 tg_vf_con=00000001
tg_grab_pxl=027c0000 tg_grab_lin=0bf00000 tg_path=00000000
imgo_base=ff600000 imgo_xsize=0000027f imgo_ysize=00000bef
imgo_stride=08070280 imgo_con=80000080 tg_0x48=027c0bf1
irqs=110 don=0 last_st=00000041
```

对照 Android：**除 `sw_ctl`(2 vs 0) 外全部一致**。而 `0x020 bit1` 是硬件只读位
（写 0 回读仍是 2），`poke 020 0` 无效；`poke 014 0` 把 FMT_SEL 归零也无效。

**结论：CAMSV 块已经和 Android 一字不差，仍然 `don=0`、DMA 零事务。**

## 13.2 又排除三样

- **不是帧完成条件**：把 `TG_GRAB_LIN`/`TG_GRAB_PXL` 都改成 1 行，`don` 仍是 0。
- **不是 SMI/MMU_EN**：larb16 的 `0x380+n*4` 所有端口 `MMU_EN=1`。
- **不是 CAMSYS 门控**：`0x1a000000` 前 0x40 与 Android 逐字相同
  （`000=0003ca3a` vs `0003da3a` 仅差一个计数位，`010=0x1b 014=0xb24 018=0x14 01c=0xb24` 全等）。
  这也顺带确认了 `/proc/isp_regs` 的 **module 0 = 0x1a000000**。

同时确认 golden 表本身没问题：`0x0554/0x0558` 已是 `0x0bf0027c`（636x3056 的检查窗口），
且表里**没有** `0x1d00` 系列，所以 post-start 不会覆盖 mux1。

## 13.3 下一步的判定判据：mux1 的帧像素计数

`0x0da4` 是 mux0 的**只读帧像素数**，stock 出流时读到 `0x00bf4000` = 4080×3072，
证明 mux0 确实解析出了完整帧。mux1 的同名寄存器是 `0x1da4`：

```
python3 /tmp/cs.py 1a004da0 8 -a      # mux0：期望 0xda4 = 0x00bf4000
python3 /tmp/cs.py 1a005da0 8 -a      # mux1：期望 0x1da4 = 0x001da800 (636*3056)
```

- 若 `0x1da4` = 0x1da800 ⇒ mux1 完整收到 VC1，问题在 CAMSV／cammux5 之后
- 若 `0x1da4` = 0        ⇒ mux1 根本没收到 VC1 的长包，问题在 mux1 的源选择
  （`0x1d04 = 0x001f0209` 的 SRC_SEL=9）或 CSI2 的 VC 分流

顺带要读 `0x1a004d40` / `0x1a005d40`（mux 状态）、以及 `0x1a004554/0x1a005554`
（cammux 检查窗口是否被改）。

## 13.4 数据丢失事故

2026-12-07 设备从 USB 完全消失（`getportnames()` 只剩主板 COM1，adb 无设备，
无任何 MediaTek 端口），上一轮 mux 计数测量未能完成。需要重新上电/接线后继续。

---

# 14. mux1 判定结果 + CAMSYS 时钟门控 bug（b577）

## 14.1 VC1 的像素完整到达 mux1 —— SENINF 侧彻底清白

```
mux0  1a004d40 = 00020002  1a004da0 = 40004000  1a004da4 = 00bf4000
mux1  1a005d40 = 00010001  1a005da0 = 40000000  1a005da4 = 001d9c50
```

`0x00bf4000` = 4080×3072，mux0 的完整帧。而

**`0x001d9c50` = 1,940,560 = 3056 × 635**

3056 是行数、635 是每行字节数（与 CSI2 长包头 `0x027b` 一致）。也就是说 **VC1 的
3056 行像素一个不少地进了 mux1**，只是 mux1 的 `0x1d40` 是 `0x00010001`、
`0x1da0` 是 `0x40000000`（mux0 分别是 `0x00020002` / `0x40004000`，多一个 bit14）。

⇒ 上游（sensor / CSI2 / mux1 / cammux5 输入）全部正常，焦点收窄到 cammux5 之后。

## 14.2 CAMSYS 时钟门控：bit12 被关着（这是真 bug）

驱动启动时会打印 `camsys CG_CON`。实测：

```
我们   0003ca3a      （b427 清 bit13 之后）
Android 0003da3a     （出流快照）
```

`0x3ca3a ^ 0x3da3a = 0x1000`，只差 **bit12**。

`drivers/clk/mediatek/clk-mt6833-cam_m.c`：

```c
GATE_CAM_M(CLK_CAM_M_CAMSV3, "cam_m_camsv3", "cam_ck", 12),
```

**bit12 就是 `0x1a092000` 这个 CAMSV 自己的 CAMSYS 门控时钟。**

驱动 `mtk_camsv30_subsys_unhalt()` 的注释早就发现了 `0x3ea3a ^ 0x3da3a == 0x3000`
同时涉及 bit12/bit13，但结论做成了"清 bit13"，代码写的是 `CG_CLR(0x08) = BIT(13)`。
而 bit12 在 Android 是 **1**（ungated），需要的是 **`CG_SET(0x04) = BIT(12)`**。
之前那版"清 bit12 没反应"是因为 bit12 本来就是 0 —— 方向写反了，不是无所谓。

运行期实测确认：

```
python3 cs.py 1a000000 4 -w 4=1000     -> CG_CON = 0003da3a   （与 Android 相同）
```

**b577 把这一位修进驱动**（先 CLR bit13 保持 Android 的 bit13=0，再 SET bit12），
这样时钟在 `setup()` 写寄存器的**之前**就是开着的。运行期补开时钟无效是预期的：
CAMSV 的整套配置是在门控关闭状态下写进去的，时序不对。

⚠️ 注意另一个事实：驱动已经通过 `clk_bulk_prepare_enable()` 使能了 DT 里的
`camsys_camsv`（= `CLK_CAM_M_CAMSV3`），但硬件位仍然读 0 —— 说明 clock framework
为这个 id 算出来的门控位没有落到这颗硬件位上。这是需要单独查的问题。

## 14.3 其它运行时实验（均无效）

| 实验 | 结果 |
|---|---|
| `GRAB_PXL/LIN` 都改成 1 行 | `don` 仍 0 |
| 按实际 635 对齐 `XSIZE/STRIDE/GRAB_PXL` | `don` 仍 0 |
| cammux5 检查窗口 `0x0550 = 0`（关检查）、`0x0554 = 0x0bf0027b` | `don` 仍 0 |
| `0x0558` 写 `0x0bf0027b` | **读回仍是 `0x0bf0027c`，该寄存器不可写** |

## 14.4 仍未对齐的一项：CAMSV 自己的命令队列

Android 的 CAMSV2 有 `0x800 = 0x00000001`、`0x804 = <CQ 基址>`，我们**没有**启用。
CAM_A 的经验是启动完全由 CQ 驱动（`CTL_START` 读 0），CAMSV 很可能同理：
没有 CQ 就不会有 PASS1_DON。CAMSV 的 CQ 描述符编码同样没有任何参考，
而且把 `0x804` 指向无效地址有挂死总线的风险，所以没有盲目试。

## 14.5 b577 产物

```
boot-b577.img  134217728 B
sha256=f3c9258ce841f7480d6a2aace2700b0cbccd371ce55ede456648983493c3fcff
Image.gz 23896713 B
```

改动只有一处：`mtk_camsv30_subsys_unhalt()` 里 `CG_SET bit12`。

---

# 15. b577 实测：第一次证明"像素真的到了 CAMSV 内部"

## 15.1 CAMSYS 时钟修复生效

```
dmesg: camsys CG_CON=0003da3a (vendor 0003da3a)
```

b577 的 `CG_SET bit12` 生效，`CG_CON` 与 Android 逐位相同，且是在 `setup()`
写寄存器**之前**就开着的。

## 15.2 决定性证据：TG 完整接收了 636x3056

CAMSV 的 `0x1a8` / `0x1ac` 是帧尺寸统计，出流期间连读三次：

```
0x1a8: 00003718 -> 001da840 -> 001b29c4
0x1ac: 027c0017 -> 027c0bf0 -> 027c0af0
```

`0x001da840` = **1,943,616 = 636 x 3056（精确）**
`0x1ac = 0x027c0bf0` = `(636 << 16) | 3056`

⇒ **CAMSV 的 TG 已经把整帧 636x3056 完整接收并解析。**
这是本项目第一次证明像素确实到达了消费端**内部**，不再是"SENINF 只转发时序"。

## 15.3 于是问题被精确定位到 IMGO DMA

同一时刻：

```
VID_PEEK=1 vid.py ...        -> 4 个 buffer 全 0，captured 0 frame(s)
don=0  last_st=00000041      -> 只有 VS(bit0) + SOF(bit6)，无 PASS1_DON
imgo_base=ff600000  xsize=0000027f ysize=00000bef stride=08070280 con=80000080
```

**帧进来了、像素数对得上，但 IMGO 一个字节都不落内存。**

## 15.4 已排除（本轮新增）

| 实验 | 结果 |
|---|---|
| 只设 `0x804` = IMGO base（CQ 基址） | 不挂，无变化 |
| 再使能 `0x800 = 1`（CAMSV CQ） | 设备存活，`don` 仍 0 |
| 关闭 FBC（`0xa00 = 0`） | 缓冲区仍全 0 |
| `SW_CTL` 写 4 再写 0 | **`0x020` 整个寄存器只读**，恒为 `00000002` |
| `FMT_SEL` 写 0（现与 Android 一致） | `don` 仍 0 |

## 15.5 回放表的一个方法论错误（已确认，但单独修不完）

`mt6833_pdaf_prog[]` 是用 `gen_camsv_prog.py` 生成的，规则是"两次 dump 一致
**且非零**"。而 Android 的 `0x014 FMT_SEL = 0` 是**有效配置值**，被过滤器丢掉了，
所以这个寄存器从来没被写过，读回的 `0x100` 是硬件默认值。本轮已手工确认把它
写 0 之后与 Android 一致（但单独仍不足）。

⇒ 以后生成回放表必须**包含 0 值**，只排除白名单里的状态/驱动自有寄存器。

## 15.6 现在只剩一个与 Android 不同的值

```
我们   sw_ctl = 00000002
Android sw_ctl = 00000000
```

它是只读的，写 0/4 都不变。若 bit1 真是 `IMGO_RST_ST`（复位进行中），
IMGO DMA 不工作就是必然结果 —— 这是目前最有解释力的剩余假设。
需要 MT6833 CAMSV 的 `SW_CTL` 位定义来确认，vendor 树里没有。

## 15.7 b577 产物

```
boot-b577.img  134217728 B
sha256=f3c9258ce841f7480d6a2aace2700b0cbccd371ce55ede456648983493c3fcff
```

---

# 16. 找到 IMGO 停在复位的原因：我们自己加的 reset 序列（b578）

## 16.1 厂商树确认没有任何 CAMSV 代码

```
find . -ipath "*camsv*"     -> 空
grep -rln SW_CTL drivers/misc/mediatek/  -> 只有 PMIC 和 display
```
⇒ MT6833 的 CAMSV 内核侧一行都没有，全部由 HAL 从用户态经 mmap 写。

## 16.2 位定义在主线自己的头文件里

`drivers/media/platform/mediatek/isp/isp_30/camsv/mtk_camsv30_regs.h`：

```c
/* CAMSV_SW_CTL bits */
#define CAMSV_IMGO_RST_TRIG   BIT(0)
#define CAMSV_IMGO_RST_ST     BIT(1)
#define CAMSV_SW_RST          BIT(2)
```

**同一个文件里就写着我们的症状**（在讨论把 SW_CTL 错移到 0x0030 的那段注释里）：

> …IMGO_RST_ST then never appears, the reset poll times out,
> **IMGO stays in reset and the DMA writes nothing**.

`sw_ctl = 0x00000002` 正是 `IMGO_RST_ST` = **IMGO 停在复位态**。

## 16.3 实测证据链

在 b577 上（时钟已正确、CG_CON = vendor 值、流式运行）：

1. `dmesg | grep 'reset never reported'` → **空**，说明下面的 poll 确实到达 0x3，
   复位"完成"过。
2. 之后写 `SW_RST(0x4)` 再写 `0x0`，`0x020` 仍读回 `0x00000002`，且整个会话都是。
3. `poke 20 0` / `poke 20 4` / `poke 20 2` 全部无效 —— **bit1 是粘滞的**。
4. 而 stock 栈在流式时这个寄存器读 **`0x00000000`**。

⇒ 这个 `0x1 → poll → 0x4 → 0x0` 序列是我们自己按 `camera_isp.c` 的
`ISP_Reset()` 搬过来的，**厂商从来没有对 CAMSV 做过它**（它只对 ISP 主块做）。
它把 IMGO 的 DMA 引擎留在了复位态，于是出现："帧被完整接收
（`0x1a8 = 636*3056`）但 IMGO 一个字节都不写、`don=0`、无 IOMMU fault"。

## 16.4 b578 改动

`mtk_camsv30_setup()` 的 MT6833 分支默认**不再做这个复位**，只把 `SW_CTL` 写成 0
（与厂商一致）。原序列保留在参数后面便于 A/B：

```
mtk_camsv30_hw.camsv_imgo_rst=1      # 恢复旧行为
```

产物：

```
boot-b578.img  134217728 B
sha256=e012d75f4eda160d98d09a327d85049cfb40b1895418a6ecf317f6498707c77c
```

## 16.5 刷机后要看的

```
python3 /tmp/vid.py /dev/video0 grab 5 BA81 636 3056
cat /sys/kernel/debug/mtk-camsv/regs
```
判据：`sw_ctl = 00000000`（不再是 2）且 **`don > 0`**。

---

# 17. b578 结果：reset 假设被推翻；但发现 0x1a8 是帧内字节计数

## 17.1 跳过 reset 没有改变 SW_CTL

b578 默认不再执行 `IMGO_RST_TRIG → SW_RST` 序列，只把 `SW_CTL` 写 0。实测：

```
sw_ctl = 00000002        <- 仍然是 2
don = 0, captured 0 frame(s)
```

⇒ `0x020 bit1` **不是**我们那段 reset 序列造成的，它是硬件自己在某个时刻置上的
只读状态位。上一节"reset 把 IMGO 停在复位态"的推断**错误，予以撤回**。

## 17.2 但拿到了一个更有价值的观测

`0x1a8`（绝对地址 `0x1a0921a8`）连读六次：

```
000d6968 =   878,952
00084ea0 =   544,416
00027e7c =   163,452
001da840 = 1,943,616     <- 正好 636*3056
001da840 = 1,943,616
001aff88 = 1,768,328
```

在 0 到 1,943,616 之间**单调爬升、到达一帧大小后归零重来**。
`0x1ac` 同时是 `(636<<16) | 3056` 的形状。

⇒ 这是**当前帧已传输字节数**，且每帧正好 1,943,616 字节。
**数据确实在 CAMSV 内部流动，不是"只有时序没有像素"。**

## 17.3 它到底是输入还是输出？cache 假设也不成立

一度怀疑"数据写了但 CPU 因非一致性映射看不到"。但这个假设站不住：
`vb2-dma-sg` 的 `buf_prepare` 在 QBUF 时已经做过 `dma_sync_sg_for_device`，
会把对应 cache 行 invalidate，CPU 首次读本应直接穿透到内存看到 DMA 数据。
所以 `VID_PEEK` 读到全 0，很可能就是**物理内存真的是 0**，即
`0x1a8` 统计的是 **CAMSV 的输入**字节，IMGO 输出仍然没有落地。

## 17.4 b579：直接看物理内存

新增 `/sys/kernel/debug/mtk-camsv/peek`（0400）：

```
iova=<当前 IMGO IOVA>
pa=<iommu_iova_to_phys 的结果>
first64_nonzero=<前 64 字节里非零的个数>
head: xx xx xx ...
```

实现上抓住 `buf_list` 里第一个 buffer，把它的 IOVA 用
`iommu_iova_to_phys()` 翻成物理地址，再用 `memremap(..., MEMREMAP_WC)`
按**非 cache** 视图读第一页。这样彻底绕过 cache 一致性这个变量。

判据：
- `first64_nonzero > 0` ⇒ 数据在内存里，问题只在于 vb2 的 done 事件没建立
- `first64_nonzero = 0` 且 `pa` 有效 ⇒ DMA 确实没写过这块内存，`0x1a8` 是输入计数

同时把回放表漏掉的 `0x014 FMT_SEL = 0` 补上（生成脚本只保留非零字，
而硬件复位值是 `0x00000100`，所以这个寄存器此前从未被写过）。

```
boot-b579.img  134217728 B
sha256=6968bc5a36313656d4bf0e102d48bc20af980f4d3134fa66be09f1e0d67d0cdc
```

---

# 18. b579 结果：所有用户态读内存的路都堵死，且 IOMMU 链被确认是通的

## 18.1 peek 拿到了物理地址

```
=== peek ===
iova=0x00000000ff600000
pa=0x0000000109500000
memremap failed
```

**`iommu_iova_to_phys()` 成功把 IMGO 的 IOVA 翻成了物理地址
`0x1_0950_0000`** —— 这是一个很有价值的副产品：它证明
larb13/larb16 共享的 IOMMU 域里这张页表**确实覆盖了我们的 buffer**，
DMA 接口上的翻译链没有问题。IOMMU 这个变量可以彻底划掉。

## 18.2 四条用户态路径全部不可用

| 途径 | 结果 |
|---|---|
| `memremap(pa, PAGE_SIZE, MEMREMAP_WC)` | **失败** —— arm64 `ioremap()` 直接拒绝 RAM（`WARN_ON(pfn_valid)`） |
| `/dev/mem` + mmap | `PermissionError` —— `devmem_is_allowed()` 拒绝 System RAM |
| `/proc/kcore` | **不存在**（`CONFIG_PROC_KCORE` 未启用） |
| `VIDIOC_EXPBUF` → dma_buf + `DMA_BUF_IOCTL_SYNC` | `EINVAL` —— 该驱动的 `vb2_dma_sg_memops` 没挂 dmabuf ops |

也就是说，在这块板子上想从用户态看相机缓冲区的物理内容，
四个常规手段全部关闭，**只能在驱动内部读**。

## 18.3 b580：用 vb2 自己的 sg_table

`peek` 改为：

```c
sgt = vb2_dma_sg_plane_desc(&b->v4l2_buf.vb2_buf, 0);
dma_sync_sg_for_cpu(cam_dev->dev, sgt->sgl, sgt->nents, DMA_FROM_DEVICE);
p = sg_virt(sgt->sgl);
```

输出 `daddr` / `nents` / `first64_nonzero` / `head:` 64 字节 /
`page_nonzero_words=xx/1024`。这是唯一既能拿到正确地址、又能保证
cache 与引擎写入一致的做法。

```
boot-b580.img  134217728 B
sha256=ccb4fa94650050bb149438817f4ab4c70ac0ed2748a1ee3e56895c54e4f56991
```

## 18.4 判据

```
python3 /tmp/vid.py /dev/video0 grab 500 BA81 636 3056 &
sleep 4; cat /sys/kernel/debug/mtk-camsv/peek
```

- `page_nonzero_words` > 0 ⇒ **数据一直在内存里**，缺的只是 vb2 的 done
  事件，问题性质彻底改变（从"DMA 不工作"变成"完成通知没建立"）
- `page_nonzero_words` = 0 且 `nents` 正常 ⇒ DMA 确实没写过这块内存，
  `0x1a8` 统计的是 CAMSV 的输入，要继续攻 IMGO 的使能链路

---

# 19. b580 结果：vb2 路线触发内核 Oops，改用 coherent dummy buffer

## 19.1 vb2_plane_cookie 数据中止

```
Data abort: level 2 translation fault
pc : vb2_plane_cookie+0x0/0x58
lr : mtk_camsv30_dbg_peek_show+0x6c/0x22c
x21: fffffffffffffbd0
Internal error: Oops: 0000000096000006 [#1] SMP
```

从 `cam_dev->buf_list` 取一个 buffer 再调 `vb2_dma_sg_plane_desc()`，在
debugfs 读上下文里解引用了无效的 `vb2_buffer`。这条路不可靠，放弃。

## 19.2 b581：用驱动自己已经有的 coherent buffer

`mtk_camsv_video.c` 里 `mtk_cam_vb2_queue_setup()` 早就用
`dma_alloc_coherent()` 分配了 `cam_dev->dummy`：

```c
cam->dummy.fhaddr = (dma_addr_t)dma_alloc_coherent(cam->dev,
					cam->dummy_size,
					&cam->dummy.daddr, GFP_KERNEL);
```

所以 `dummy.fhaddr` **本身就是 CPU 地址**，coherent 内存既不需要
`dma_sync` 也不需要地址翻译 —— 前面踩的 all 坑（ioremap 拒绝 RAM、
/dev/mem 拒绝 RAM、没有 kcore、EXPBUF EINVAL、vb2 崩溃）一次性全绕开。

`peek` 改成读写双用：

```
write "1"   把 IMGO 指到 dummy 并使能
read        打印 dummy 的首 64 字节 + 首页非零字数
```

**顺带修掉一个越界隐患**：厂商窗口是 640 字节/行，
`640 * 3056 = 1,955,840`，比 `dummy_size`（1,943,616 = 636×3056）多 12 KiB。
写 `peek` 时把 `0x430`(XSIZE) 设成 635、`0x438`(STRIDE) 设成 `0x08070000|636`，
让引擎正好落在分配范围内。

```
boot-b581.img  134217728 B
sha256=c66c71f0fdd88fc610d6e0e800b4ba7ca6ab8c03bf6a49b02e4e119309771870
```

## 19.3 用法

```
python3 /tmp/vid.py /dev/video0 grab 500 BA81 636 3056 &
sleep 3
echo 1 > /sys/kernel/debug/mtk-camsv/peek     # IMGO -> dummy
sleep 2
cat  /sys/kernel/debug/mtk-camsv/peek
```

- `page_nonzero_words` > 0 ⇒ **DMA 一直在写内存**，只是 vb2 的完成通知
  没建立（此时 `don` 仍为 0，因为 IMGO 写的是 dummy 不是用户 buffer）
- `page_nonzero_words` = 0 且 `imgo_base` 确实是 dummy 的 IOVA ⇒
  DMA 引擎确实不发写事务，问题在 IMGO 使能链路本身

---

# 20. b581 结果：CAMSV IMGO 确认不写内存，寄存器层面已穷尽

## 20.1 coherent dummy buffer 依然全 0

```
=== before ===
dummy_iova=0x00000000fee00000 cpu=ffff800083abd000 size=1943616 used=0
imgo_base=ff600000 module_en=40000015
page_nonzero_words=0/1024

=== after (echo 1 > peek) ===
imgo_base=fee00000            <- 已确认指向 dummy
module_en=40000015
page_nonzero_words=0/1024     <- 3 秒后仍然全 0
```

这一次排除了所有中间层：coherent 内存不需要 `dma_sync`，`dummy.fhaddr` 是
直接 CPU 地址，`imgo_base` 回读确认已改到 `fee00000`，`MODULE_EN` 的 IMGO
位已置。**引擎仍然一个字节都不写。**

⇒ `0x1a8` 统计的是 **CAMSV 的输入**（从 cammux 进来的一帧字节数），
**不是 IMGO 输出**。之前把它当输出计数的推断作废。

## 20.2 MODULE_EN 全 32 位扫描无效

`scan.sh` 从 `0x40000015` 起逐位置 1，扫 bit5..31（bit0/2/4 本来已置），
每一位都等 0.3 s 再看 dummy 的非零字数：

```
baseline nz=0
SCAN_DONE last_nz=0
```

**没有任何一位能让 IMGO 开始写。** 所以模块使能位不是瓶颈。

## 20.3 至此 CAMSV 寄存器层面已穷尽

已确认正确且无效的全部条件：

- 时钟：`CG_CON = 0x0003da3a` = vendor（`CG_SET bit12`）
- 39 个寄存器：与 Android 逐位一致（`CLK_EN/PAK/FMT_SEL/STRIDE/...`）
- IMGO 窗口：`xsize/ysize/stride/con/con2/con3` 与 Android 一致
- IMGO 基址：可写、回读正确、IOMMU 可翻译（`pa=0x1_0950_0000`）
- 目标内存：coherent，无 cache 问题
- 模块使能：32 位全扫
- 帧：完整接收（`0x1a8 = 636*3056`，`0x1ac = (636<<16)|3056`）
- IOMMU/SMI：`MMU_EN` 全 1，页表可翻译，从无 fault

**唯一还没试的**：CAMSV 自己的命令队列（Android 的 `0x800=1` + `0x804`），
需要构造真实的描述符环。

## 20.4 需要重新评估的一个前提

有一条一直没被验证的假设：**"Android 的 CAMSV 会写内存"**。

支撑它的只有两点：stock 的 `0x420 IMGO_BASE_ADDR` 有值（`f80c4000` /
`f9c8b000`，HAL 确实分配了 buffer），以及 `camsv3` 中断在涨。但：
- 那些中断频率只有 **~7.7/s**，远低于 22 fps 的帧率，
- `0x1a8` 在 stock 上同样读到 `0x000b4328` / `0x00129810` 这类数值，
  看起来也是帧内的输入计数而非整数帧。

也就是说 **"CAMSV 是一路会出像素的通路"这件事本身没有被证实过**。
CAMSV 在 MT6833 上可能只做 PDAF 统计/转发，并不落内存。

## 20.5 建议：转向 CAM_A

本项目的目标是"相机能用"，而 CAMSV 只是 PDAF 元数据通路。真正的图像通路是
`mux0 → cammux0 → CAM_A(0x1a030000)`，而 mux0 的完整帧**已经被证明存在**：
`0x0da4 = 0x00bf4000` = 4080×3072。

CAM_A 与 CAMSV 的处境不同：

1. 它是 RAW 主通路，stock 上 CAM_A 的 `CTL_EN = 0x0516ffef`、`CQ_EN = 0x112`
   都在工作，`mt6833_cam_a_golden.h` 已有 2463 条完整回放表（已验证忠实于 stock）。
2. `camraw` 驱动已经实现了 golden 回放、CQ 描述符构造、CMDQ 触发，
   而 CQ 编码现在有 ground truth 背书（`mt6895-ref` 的 `mtk_cam-raw.h`）。
3. CAM_A 的故障排查手段更多：TG 的 `GRAB_PXL/LIN` 一写就能让 `INTER_ST`
   按 22 fps 递增（历史上做到过），说明链路是活的。

CAMSV 若还要继续，唯一剩下的动作是构造真实 CQ 环，而这条路一旦失败就没有
下一个可查的点了。

---

# 21. 复核 CQ 历史材料：抓包无效，但逆向里留了一个从未试过的 flags

## 21.1 之前确实抓过 CQ 数据

`/home/local/mt6833-port/ispcap/cqs-1121-235808.txt`（4101 行，由 `camrec_mod` 的 `cqs`
接口抓取），配合 `analyze_cq_desc.py` 分析。四个快照：

```
#S0 thr=0 base=fd10a000 ctl=00000010 n=2048
#S1 thr=1 base=fd0a4000 ctl=00000000 n=2048
#S2 thr=0 base=fd0f9000 ctl=00000021 n=2048
#S3 thr=0 base=fd0e8000 ctl=00000010 n=2048
```

**但这份数据不能用**：

- `S2`（唯一 `ctl=0x21`，即真正使能的线程）有 512 条非零，内容形如
  `fff6528a fff6548b` / `fffe517c fffe517b` —— 连续渐变的 16-bit 数值，
  **是 RAW 图像数据，不是描述符**。说明那个 `base` 取到的是图像缓冲而不是 CQ 环。
- `S0`（`ctl=0x10`，未使能）虽有 962/1024 条非零，但偏移分布混乱
  （`0x4` 重复 122 次），是回收后的残值。

⇒ **没有拿到可用的 CQ 描述符 ground truth。**

## 21.2 但 `CAMERA-CQ.md` 的逆向留下了一个空白

§3 已经确定：`CQ_THR0_CTL = 0x11`（`CQ_MODE = 1`，immediate）才是正确模式，
`0x21`（`CQ_MODE = 2`）完全无声；`0x11` 下会得到 `CQ_CODE_ERR`(bit10)。

§5 列出的六种编码**全部** `CQ_CODE_ERR`：

| w0 | w1 |
|---|---|
| `(3<<27)｜0x1f64` | magic |
| `(3<<27)｜0x4820` | `0xdeadb000` |
| `(0/1/2<<27)｜offset` | magic |
| `0x1a030004`（完整物理地址） | `0x0516ffef` |
| `0x1f10`（裸偏移） | magic |
| 值在前 | 反转形式 |

**注意这张表里没有 `4<<27`。**

## 21.3 从 `CQ_SetContent` 反推，flags 应该是 4

§7.1 的汇编：

```asm
297f0  add  w28, w9, #0x10, lsl #12      ; w28 = (w24 + 1) << 16
29800  ldr  x26, [x19, #88]              ; CQ 对象 +88，64 位基址
29884  add  w9, w22, w26                 ; w22 = 输入表的 Addr
2988c  str  w9, [x8, #4]                 ; word1 = Addr + base
29898  lsr  w9, w8, #16
2989c  and  w8, w8, #0xffff
298a4  bfi  w8, w9, #27, #5              ; word0[31:27] = ((Addr + w28) >> 16) & 0x1f
```

所以 `flags = ((Addr + ((w24+1)<<16)) >> 16) & 0x1f`。
CAM_A 的地址空间是 `0x1a03xxxx`，`(0x1a03 & 0x1f) = 3`：

$$\text{flags} = 3 + w_{24} + 1 = w_{24} + 4$$

- `w24 = 0` → **flags = 4 → `w0 = (4<<27) | off = 0x20000000 | off`**
- 已知 `END = 0x06000000`（flags = 12）、`NOP = 0x18004494`（flags = 3）

**`flags = 4` 这个组合从未被测过。** 它是唯一一个既有公式支撑、又不在 §5 失败清单里的候选。

## 21.4 但 word1 的语义仍未定

`CQ_SetContent` 里 `word1 = Addr + [x19+88]`，而 `ISP_DRV_REG_IO_STRUCT` 的
第三个字段 `Val`（@+8）**在这段代码里根本没被读取**。也就是说这个函数生成的是
"寄存器 + 地址"型描述符（APB 模式），而 immediate 模式应当由另一条路径产生
"寄存器 + 值"型描述符 —— 那条路径还没找到。

⇒ 即便 flags=4 让 `CQ_CODE_ERR` 消失，`word1` 该放值还是放地址仍需实测区分：
两个变体各试一次（`w1 = magic` 与 `w1 = 0x1a030000+off`），用 `0x0004`(CTL_EN)
作 oracle（§6.1 已确认它全可写、不像 TG 段那样半只读）。

## 21.5 建议的下一步

在 CAM_A 上做一次**最小矩阵**（4 个组合，都是单进程单编码、带 `<0>` kmsg 标记）：

| # | w0 | w1 |
|---|---|---|
| 1 | `(4<<27)｜0x0004` | `0x0516ffef` |
| 2 | `(4<<27)｜0x0004` | `0x1a030004` |
| 3 | `(5<<27)｜0x0004` | `0x0516ffef` |
| 4 | `(6<<27)｜0x0004` | `0x0516ffef` |

判据：`0x0004` 读回 `0x0516ffef` ⇒ 编码正确，CQ 通了。
（`CQ_MODE` 保持 §3 确定的 `0x11`。）

---

# 22. 复核：CQ 早已跑通，真正的卡点是"帧永不结束"

## 22.1 我之前读错了 `CAMERA-CQ.md`

我在 §21 引用的 §7.3（"flags=3 正是 NOP，所以那些描述符全是空操作"）是
**2026-12-06 早期被推翻的错误归因**。同一份文档的 §8.0 已经用真机数据更正：

> **`flags = 3` 就是正常的"写"操作码**（`0x18000004` 的 bit[31:27] = 3，写入成功）。
> 我此前说"flags 3 = NOP、我们一直在塞空操作"是**错误归因**。
> 失败的真正原因自始至终只有一个：**`word1` 是地址不是值**。

`0x18004494` 之所以是 NOP，只是因为 `reg = 0x4494` 是哑寄存器。

## 22.2 被硬件验证过的 CQ 配置（§8.0，`cqhal` 实验）

```
CQ_EN(0x200)       = 0x112        (Android 真值；不是 0x113)
CQ_THR0_CTL(0x210) = 0x11         (immediate)
DESC_SIZE(0x218)   = 0xdb8        (439 个 8 字节槽位)

w0 = (reg & 0xffff) | ((count-1) << 16) | (flags << 27)   // flags = 3
w1 = 虚拟寄存器页地址 + reg                                 // 地址，不是值
值本身放在 vpage[reg]
NOP = 0x18004494，END = 0x06000000（w1 都填 vpage 基址）
```

对照实验 t45（不触发）证明"值不是自己变的"，**引擎确实执行了我们构造的描述符**。

**⇒ `camraw` 用 12 字节 `{ctrl, iova}` 结构，格式从根上就是错的**，
这是它"有环不执行"的真正原因。它必须在下面几处一起改：
1. 描述符 8 字节，`{w0, w1}`；
2. `w1` 指向**虚拟寄存器页**里该寄存器的槽位，值先写进页里；
3. 虚拟页要**独立分配**，不能和任何 DMA 目标共用（§8.0.2 的 bug 1：
   `CTL_DMA_EN=0xbf785` 会打开 RRZO/AAO/AAHO，它们残留窗口会踩虚拟页）；
4. `0x214/0x218` 必须**直接写进内层页**（§8.0.2 bug 2），且 `toggle_db` 在 arm CQ 之后。

## 22.3 两个引擎的同一个病：帧从不结束

CAMSV（本次实测）：`st = 0x41` 只有 VS(bit0)+SOF(bit6)，从无 bit11/12(PASS1_DON)。

CAM_A（`CAMERA-CQ.md` §11.4）：`inter` 高半 22 fps 递增，但帧从不结束；
IMGO 只在 TG 中止时溢出约 4 KB（`4100 4000 4000…` 真 10-bit Bayer，stride 0x1fe0
= 8160，所以 4000 B 只有半行）。

**⇒ 同一根因。** 而 §11.3 明确指出那 4 KB 不是"某一帧被写出来"，
是 FIFO 残余在 TG 中止时被冲刷，且**连这个冲刷都不确定**（S/Y/Z 同样条件为 0）。

## 22.4 从 ISP7.1 `stream_on()` 里发现两个从未配过的东西

```c
writel_relaxed(CQ_THR0_MODE_IMMEDIATE | CQ_THR0_EN, dev->base + REG_CQ_SUB_THR0_CTL);
writel_relaxed(CAMCTL_CQ_THR0_DONE_ST,              dev->base + REG_CTL_RAW_INT6_EN);
writel_relaxed(BIT(10),                             dev->base + REG_CTL_RAW_INT7_EN);
```

**`CQ_SUB_THR0_CTL`（SUB 线程）以及 `RAW_INT6/INT7` 的使能，我们从来没有写过。**
ISP7.1 的每帧寄存器改动正是走 SUB 表下发的（`mtk_cam-raw.c:195`：
"REG_CTL_SW_PASS1_DONE (raw_base + 0xc8) written by the per-frame SUB table"）。

⇒ **"每帧提交"很可能是 SUB 线程负责的，而不是主线程。** 主线程只做一次性配置。
这可以解释为什么主线程 CQ 能写寄存器（`cqhal` 成功）却带不来每帧行为。

## 22.5 下一步

1. **把 camraw 的 CQ 改成正确的 8 字节格式 + 独立虚拟页**（§22.2 的四条）。
2. **补上 `CQ_SUB_THR0_CTL` 与 `RAW_INT6/INT7` 使能**，看 SUB 线程能否带来每帧提交。
3. 找"帧结束"的产生条件：`REG_CTL_SW_PASS1_DONE(0xc8)` 的 `SW_DONE_SAMPLE_EN`
   位，以及 ISP7.1 里 `HW_PASS1_DONE` 的硬件路径（`mtk_cam-raw.c:3370`
   `P1_DONE_OVER_SOF_INT_ST`）。

---

# 23. 「帧永不结束」已结案：根因是几何不匹配（2026-12-08）

## 23.1 根因

CAMSV 的 TG 几何来自 V4L2 协商（`mtk_camsv_video.c` 的 `sizeimage`），
即 s5kjn1 的 **4080x3072**。而 `mt6833_pdaf_mux` 默认为 `true` 时，
`cammux5` 指向 `mux1` —— S5KJN1 的 **VC1 / DT 0x30 / 636x3056** PDAF 流。

两者行宽差 **6.4 倍**。TG 按 4080 配置，实际每行只来 636，
**永远凑不满一行，于是永远不完成一帧，也就永远不发出 PASS1_DONE**。
IMGO 因此从不 flush、从不发总线事务 —— 这正是 `CAMERA-CQ.md` §11.4 记的
"帧从不结束"，也是 HANDOFF §5.1 那两条"决定性负面实验"的真正来源：
它们测到的是"TG 根本没在完成帧"，而不是"DMA 有问题"。

## 23.2 实测（b583，活流，`VID_SECS=900`）

**修复前**（`cammux5 <- mux1`）：

```
138 = 0ff00000   GRAB_PXL = 4080<<16
13c = 0c000000   GRAB_LIN = 3072<<16
1a8 = 001da840   = 1,943,616 = 636x3056   ← 只收到 PDAF 的字节数
1ac = 027c0bf0   = (636<<16)|3056         ← TG 解析出 636 宽
```

`0x1a8` 到 1,943,616 就冻结，不循环。

**修复后**（`mtk_seninf.mt6833_pdaf_mux=0`，即 `cammux5 <- mux0`）：

```
1a8 = 00bf4000   = 12,533,760 = 4080 x 3072   ← 整帧到齐
1ac = 0ff00c00   = (4080<<16)|3072            ← 主图尺寸
1a8 = 001e8160                                 ← 归零，下一帧开始
1a8 = 00bf4000  →  归零  →  00bf4000  →  ...
```

**周期性归零 —— 这个移植第一次出现真正的帧节奏。**

注意 `0x1a8` 是**输入计数**（§17 已证），它只证明"TG 收完整帧"，
**不证明 IMGO 写过内存**，不要拿它当出图判据。

## 23.3 已固化

`mtk_seninf.c`：`mt6833_pdaf_mux` 默认值 `true -> false`（**b584**）。

`CAMERA-BRINGUP.md` §5.1 那条"CAMSV 零写入不完全是 bug，因为 VC1 是 PDAF 流"
需要更新：在 `cammux5 <- mux0` 下 CAMSV 完全能承载 4080x3072 主图，
实测帧周期完美。CAMSV 直采（K50 那条路）对本 SoC 是可行的。

## 23.4 同轮排除的 11 个假设（全部实测，非推断）

| # | 假设 | 判据 |
|---|---|---|
| 1 | CAM_A IOVA `0xff000000` 未映射 | `iova_to_phys -> 0x1_0930_0000` MAPPED |
| 2 | CAMSV IOVA `0xfc000000` 未映射 | MAPPED |
| 3 | vb2 的 25MB 映射不全 | `0xfd7e7000`（末页）MAPPED，`0xfd7e8000` 恰好越界 ⇒ 完整 |
| 4 | vb2 用 dma-sg（物理分散） | 错：驱动用的是 `vb2_dma_contig_memops`（CMA，物理连续） |
| 5 | camsys_main 时钟缺失 | 带流 `CG_CON = 0x0003da3a`，与 Android 逐位一致 |
| 6 | `cam_ra_larbx` 时钟关闭 | 手动开到 `0x7` 无变化 |
| 7 | larb16/13 的 `F_MMU_EN` | port0-3 全 `0x1` |
| 8 | XSIZE/STRIDE 与实际不符 | 改成 4079/8160 均无变化 |
| 9 | `0x400 = 0x7f` 是错误状态 | 只读；写 `0x7f`/`0x0`/`0x408` soft reset 均不变 ⇒ 是正常状态 |
| 10 | 空 CQ（`0x800 = 0x7f`）干扰 | 清零无变化 |
| 11 | `0x020` IMGO_RST_TRIG 缺失 | 触发后 `sw_ctl = 0x3`，`don` 仍 0 |

## 23.5 新增的两个仪器（保留）

- `mtk-camsv/iovachk`（b583）—— 写任意 IOVA，读 `iommu_iova_to_phys` 结果。
  用来验证映射覆盖范围，比读 `/sys/kernel/debug/m4u/buffer` 可靠（后者主线没有）。
- `mtk-camsv/regs` 里的 `irqs= don= last_st=` —— **`don` 是 PASS1_DON 的正确判据**
  （`BIT(11)|BIT(12)`），`last_st=0x41` 只表示 VS+SOF。
  不要用 `0x1a8` 判断出图。

## 23.6 仍然未解决

CAMSV 与 CAM_A 的 IMGO **都**零写入，而帧周期、时钟、IOVA、larb、窗口全部正确。

当前最好的一条未验证线索：`ispd.py tga imgo dma=1` 显示 `INT1 = 0x00000247`
（VS + TG_INT1 + TG_INT2 + SOF + bit9），**没有 bit14 `HW_PASS1_DON`**。
即 TG 完成了帧（`1a8` 走到整帧并回卷），但硬件 PASS1_DONE 不产生。
按 ISP7.1 的注释，PASS1_DONE 与 IMGO 的输出完成是同一个事件，
所以剩余可能性收敛为：**IMGO 的 DMA 启动需要一个我们从未发出的事件**，
或者两者的完成信号被某个 mask/联动位屏蔽。
