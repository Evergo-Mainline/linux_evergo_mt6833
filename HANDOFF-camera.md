# MT6833P evergo 相机 bring-up — HANDOFF

最后更新：2026-12-05

> **文档地图**（均在内核源码根目录；本文件是**权威版本**，其余若有冲突以本文件为准）：
>
> | 文件 | 定位 |
> |---|---|
> | `HANDOFF-camera.md` | **本文**。当前状态 + 操作手册（最新） |
> | `CAMERA-ULTRAWIDE.md` | **超广角 IMX355 专题**：MCLK/gate 修复、stock 逐字对比、PHY 窗口与致命操作 |
> | `CAMERA-CQ.md` | **CQ（命令队列）专题**：为什么 CQ 不跑、`CQ_MODE` 开关、已试过的编码、下一步 |
> | `CAMERA-HANDOFF.md` | 英文版交接，含硬件拓扑与 SMI/IOMMU 分析（已在顶部同步状态） |
> | `CAMERA-BRINGUP.md` | 早期硬件拓扑调研（已过时，卡点已推进到 DMA） |
> | `CAMERA-ISP-PLAN.md` | ISP + libcamera 方案（已过时，基于纯源码分析） |
> | `CAMERA-SENINF-PLAN.md` | SENINF/CSI-2 计划（**该部分已完成并验证**） |
> | `CAMERA-MODEM.md` | 摄像头与基带支持分析（摄像头部分已大幅推进） |
> | `Documentation/driver-api/media/mediatek-mt6833-camera.rst` | 内核树内的 bring-up 长文 |

---

## 1. 目标与现状

**目标**：在主线内核上让 Redmi Note 11T 5G（MT6833P，代号 evergo）的主摄出图。

**现状**（2026-12-06 重大更正 —— 先说结论：**TG 一直在正常工作，之前的“停住 / TG_ERR”
全部是测量假象**，见 §6.7 的四格对照）：

> ⚠️ 以下几条是 2026-12-05 的判断，其中“停住位置确定”“故障在 TG 自身或上游”**已被推翻**，
> 保留仅作历史记录。

- ✅ **CAM_A 的 TG 确实收到了 VS，并且产生了 SOF。** INT1 `STATUSX` 实测命中
  `VS(bit0) / TG_INT1(bit1) / TG_INT2(bit2) / SOF(bit6)`。**“连 VS 都没到 TG”这条旧结论是错的。**
- ❌ **但 SOF 之后约 2.07–2.09 ms，TG 自己报 `TG_ERR`（INT1 bit4 = `0x10`），然后停住。**
  停住位置**每次完全一样**（第 149 行、行内第 3056 像素），与有没有 DMA sink、
  用哪套 IMGO 窗口值、SOF 出现的绝对时刻全都无关（§4.5）。
- ❌ **IMGO 依然一个字节都没写出去，但 IMGO 自己从未报错**：
  `IMGO_ERR_STAT(0x4068)` 在所有 run 里恒为 `0xffff0000`。
- **`FRMSIZE_ST=0x0ff00c01` 仍然不可信**：它恰好等于 `GRAB_PXL=4080` / `GRAB_LIN+1=3073`
  的回显，是配置镜像而不是测量；toggle 一次 TG 之后它读 0 并一直为 0。
  `INTER_ST` 单用同样不可信，见 §5.3。
- **当前定位**：故障在 **TG 自身或 TG 上游**，且**与数据通路（DMA / IMGO 窗口）无关**。
  继续盲扫寄存器收益已趋零，下一步需要换手段（硬件 trace / 芯片侧参考），见 §6.6。

**当前运行镜像**：b572（`/mnt/c/Users/Administrator/Desktop/evergo-img/boot-b572.img`）。

**本轮修掉的两个真 bug（必读）**：

1. CAM_A 的 `GRAB_PXL(0x1F08)/GRAB_LIN(0x1F0C)` **从来没被写过**，一直是复位哨兵
   `0x7fff0000`/`0x3fff0000` ⇒ TG 永远凑不满一帧。
2. `CTL_DMA_EN` 在 **0x0014**，不是 0x0008（0x0008 是 `CTL_EN2`）。之前一直把
   `CTL_EN2`（golden `0x3a3ffd88`）破坏成 1，而真正的 DMA_EN 从未写过。

---

## 2. 环境

| 项 | 值 |
|---|---|
| 设备 | Redmi Note 11T 5G / MT6833P "evergo" |
| 厂商源码 | `/home/local/kernel_xiaomi_mt6833`（4.14.357） |
| 主线源码 | `/home/local/linux`（7.3.0-rc4-g00734c0441d3-dirty） |
| 构建/打包 | `/home/local/mt6833-port/build/build_all.sh` → `build_boot.py` → `sed`+`pack_bNNN.py` |
| 镜像输出 | `/mnt/c/Users/Administrator/Desktop/evergo-img/boot-bNNN.img`（128MB） |
| 刷机 | fastboot 刷 **boot_a 和 boot_b 两个槽位** |
| 串口 | COM24 @115200，登录 `root`/`alpine`，提示符 `evergo:~#` |
| 串口脚本 | `/mnt/c/Users/Administrator/com-log/`：`run.ps1 -Cmd/-Login/-Ms`、`pushfile.ps1` |

**刷机后 `/tmp` 会清空**，设备侧工具全部要重推。

---

## 3. 两条相机路径

### 3.1 主线 V4L2（`/dev/video0`）

```
s5kjn1 (drivers/media/i2c/s5kjn1.c, CONFIG_VIDEO_S5KJN1=y)
   ↓  I2C 6-0010
isp_30/seninf/mtk_seninf.c   (1500+ 行；注意别和 118 行的
   ↓                          drivers/media/platform/mediatek/seninf/ 实验壳搞混)
mtk-camsv-isp30 (isp_30/camsv/) → /dev/video0 (multi-planar, 10-bit Bayer)
```

### 3.2 厂商 ISP6S（`/dev/camera-isp`）— **Android 实际走这条**

```
cam1_legacy@1a030000 (CAM_A)  ← CONFIG_MTK_CAMERA_ISP_RAW_SUPPORT=y
drivers/misc/mediatek/cameraisp/src/isp_6s/camera_isp.c
```

模块索引：`0=camsys_config`、`1/2/3=camsys_raw a/b/c`、`4/5/6=cam a/b/c **inner**`、
`7/8/9=cam a/b/c`、`10..17=camsv0..7`。

---

## 4. 已验证的事实

### 4.1 传感器

- S5KJN1 **只有两个模式**：`4080x3072@30` 和 `8160x6144@10`。**没有 1920×1080**。
- 实测（`i2ct.py` 在出流状态下读）：chip id `38e1`、`CTRL_MODE=0x01`、`LANE_MODE=0x0301`、
  VTS `0x10c0`(4288)、HTS `0x1706`(5894)。
- 按 700MHz×2×4/10 = 560Mpixel/s ÷ (5894×4288) = **22.2fps**，与观测到的 45ms 中断间隔吻合。

### 4.2 主线 V4L2

- 完整链路可开流，dmesg：`s1 verify_format=0  s2 pipeline_start=0  s3 s_stream=0`。
- 传感器日志：`s5kjn1 6-0010: streaming on: ctrl_mode=0001 chip=38e1 lanes=0301 ret=0`。
- CSI-2 寄存器（`/sys/kernel/debug/mtk-seninf/csi2`，b570 新增）：`int_st = 0`（无错误）。

### 4.3 CAM_A

- **必须先用 V4L2 让传感器出流**，否则 CAM_A 什么都收不到。
- 正确顺序（`CTL_EN` 必须最先写，它会把 TG 位清掉）：

  ```
  pwr 7 1
  wr 7 4    0516ffef     # CTL_EN
  wr 7 8    3a3ffd88     # CTL_EN2  ← 不是 DMA_EN！
  wr 7 c    01ebb01e     # CTL_EN3
  wr 7 100  00877c73     # RAW_INT_EN     ┐
  wr 7 110  000bf785     # INT2_EN        │ 不写这五个
  wr 7 120  000003ff     # INT3_EN        │ 就完全没有中断
  wr 7 130  003fffff     # INT4_EN        │
  wr 7 140  003fffff     # INT5_EN        ┘
  wr 7 1f00 00016001     # TG_SEN_MODE CMOS_EN
  wr 7 1f04 00000001     # TG_VF_CON VFDATA_EN
  wr 7 1f08 0ff00000     # GRAB_PXL = W<<16  ← 缺了它 TG 不出帧
  wr 7 1f0c 0c000000     # GRAB_LIN = H<<16
  wr 7 14   000bf785     # CTL_DMA_EN，bit0 = _IMGO_R1_EN_
  ```

- 厂商 `cam_regs.h`（mt6853）权威偏移：
  `CTL_EN 0x0004 / CTL_EN2 0x0008 / CTL_EN3 0x000C / CTL_DMA_EN 0x0014`；
  `TG_SEN_MODE 0x1F00 / TG_VF_CON 0x1F04`；
  `IMGO_BASE 0x4820 / DRS 0x4828 / XSIZE 0x482C / YSIZE 0x4830 / STRIDE 0x4834 /
  CON 0x4838 / CON2 0x483C / CON3 0x4840`；`IMGO_ERR_STAT 0x4068`。
  DMA_EN 位：`_IMGO_R1_EN_=bit0`、`_RRZO_R1_EN_=bit2`、`_AAO_R1_EN_=bit8`、`_AAHO_R1_EN_=bit9`…
  ⚠️ **`0x000bf785` 是 golden 的“四引擎全开”值**（IMGO+RRZO+AAO+AAHO）。
  **只测 IMGO 时必须写 `0x00000001`**：否则 RRZO/AAO/AAHO 会带着未配置的垃圾寄存器一起上线，
  立刻报 `DMA_ERR`（INT1 bit23 / `0x800000`），把 IMGO 的真实结论整个盖掉（§8.16 踩过一次）。
- **Android 的 `1f10 / 1f18 / 1f2c` 实测值**：`0x00008000 / 0x0ff00000 / 0x00000020`。
  这三个影响 mux0 的背压（见 §4.5），且**下电后不清、跨进程保持**。
- **`ISP_POWER_CTRL` 按 fd 引用计数**：进程一退，CAM_A 的 `CMOS_EN`/`VFDATA_EN` 就被清。
  ⇒ 每次测试必须在**同一个进程内**完成 power + 写入 + 读取，`ispd.py` 的复合命令
  （`cama`/`cainit`/`cairq`/`cagold`/`cq2`/`cq3`）正是为此写的。
- `camsys_rawa_legacy` 已绑 `smi_larb16`（dmesg: `gets larb_id=16`）。
- `CAMSYS CG_CON(0x1a000000)=0x0003ca3a`；`CAMSYS_RAWA CG_CON(0x1a04f000)=0x00000000`（门控全开）。

### 4.4 已排除的假设（本轮新增大量实测依据）

| 假设 | 排除依据 |
|---|---|
| 寄存器范围/偏移错 | b567 修 `regBase < ISP_CAMSV0_BASE` 指针比较 bug |
| inner 页不可访问 | b568 加 inner 模块；也可用 `ISP_mmap` 绕开 |
| 我们手工配的寄存器不全 | golden replay 8152 项后仍不出图 |
| IOMMU 没建立映射 | `isp_map_pa()` attach 到 CAM_A 设备本身 |
| IMGO 第二基址 `0x4878` 指向厂商地址 | 已同步指向本地 IOVA，无效 |
| 残留 CQ 干扰 | 先写 `0x210=0,0x200=0`，`CQ_CODE_ERR` 消失，仍不出图 |
| camsys_rawa 没绑 larb | 已绑 larb16，仍不出图 |
| RAWA 门控关死 | `CG_CON=0`，全开 |
| **camera sub-common 未上电** | `0x1a00c000/0x1a00d000` 是 **cam_smi_subcom**（SMI 的 QoS/monitor，非数据开关），mainline 也已上电且写入了值 |
| **larb 非安全通路没开** | 逐值对比 Android：larb14 的 MMU_EN 完全相同；差异只有 bank-sel(`0xaa01` vs `0x1`)、outstanding(`0x3f3f` vs 各自值)；补上 `0x040=1`/`0x078=0x8000`/larb13 `0x0dc` 后仍无 fault |
| **SENINF/CAMMUX 路由错** | 与 Android 快照逐值一致：`0x410=0xe021`（cammux0+cammux5 使能）、`0x420=0x002b0003`（VC0/RAW10）、`0x500/504/508` 窗口 4080×3072 |
| **CSI-2 接收有问题** | `ctl=0x0000000f`（4 lane，与 DT 一致）、`int_st=0` 无 ECC/CRC；且 CAMSYS `0x6adc` 计数器在涨（~2800/s） |
| **CAMSV 寄存器块里还有没写的使能位** | `module_en` 全 32 位单bit试过、`FMT_SEL`/`PAK`/`CLK_EN`/窗口值、`0x400-0x41c`/`0x424-0x460`/`0x140-0x180`/`0xa00-0xa40` **整段置 0xffffffff**，均无反应 |
| **CAMMUX 尺寸检查在丢包** | CHK0/CHK1 清零、改值、全部关掉，均无反应 |
| **CTL_EN 里缺 RAW 通路位** | golden `0x0516ffef` 逐位再加 32 位，无一能让 IMGO 落地 |
| **SENINF pixel mode 不对** | 五次独立进程，`mux0+0x04` 的 bits[9:8] = 2/0/1/3/2，每次回读确认，且开 TG 前 camsv3 都是 ~22.3/s；`cam1_legacy` **全部只有 0.3/s** |
| **“没有 sink 所以 TG 报错”** | 无 sink / IMGO-only 两种状态，`TG_ERR` 出现时刻（SOF+2.07~2.09 ms）与停住位置**完全相同**（§4.5） |
| **IMGO 窗口值算错（打包 vs 非打包）** | 窗口 A（golden 逐字照抄，`YSIZE=0x00000000`）与 B（`0x1fdf/0xbff/0x1fe0`）在 IMGO-only 下结果一致，`0x4068` 全程 `0xffff0000` |
| **`CTL_MISC` 的 shadow-load（DB_EN 清→置 / bit5 强装）** | 试过，无变化。但**顺序可能与参考不一致**，需按 §6.7 的规范序列重做。真正暴露的是内页 `CTL_MISC` 恒 `0x00000070`，Android 内页是 `0x00360074` —— 外层 `0x00360000` 那几位从未拷过去，属**另一个独立缺陷** |
| **`1f10`/`1f18`/`1f2c` 逐个 bisect** | **未定论（两种观测手段互相矛盾）**。mask 中断后轮询时，只有 `1f10` 置位才在 STATUSX 看到 `TG_ERR`；而 3 秒 ISR 跑法下三个**各自单独**都恰好记录 1 次 `raw_int_err:0x10`。三种条件下的停住位置完全相同。另：`INTER_ST` 在 `1f10` 置位与否时读到过 `0x105` / `0x205`（差 bit9），说明 `1f10` **确实影响 TG 状态域** |

### 4.5 `TG_ERR` 的停住位置是确定性的（STEP 1 结论，本轮收官）

**实验设计**：先 mask 掉两个页的所有 `INT_EN`（不让 ISR 跑、不让它清状态），再轮询 INT1
`STATUSX`，在命中 `TG_ERR(bit4)` **或** `DMA_ERR(bit23)` 的第一刻抓现场。窗口跑两套：
A = golden 逐字照抄（`XSIZE=0x0a27 / YSIZE=0x00000000 / STRIDE=0x13f0`），
B = 16-bit 非打包猜测（`XSIZE=0x1fdf / YSIZE=0xbff / STRIDE=0x1fe0`）。

**结果**（`CTL_DMA_EN = 0x00000001`，只开 IMGO）：

| run | SOF 时刻 | TG_ERR 时刻 | 间隔 | 停住位置 |
|---|---|---|---|---|
| A（golden 窗口，IMGO only） | +40.53 ms | +42.61 ms | 2.08 ms | `1f78=0x000952a0` `1f7c=0x0bf00095` |
| B（非打包窗口，IMGO only） | +31.80 ms | +33.89 ms | 2.09 ms | 同上 |
| 无 sink（更早一轮） | — | — | 2.07 ms | 同上 |

**7 次读数完全一致**，与 sink 有无、窗口取值、SOF 绝对时刻全都无关。

**位置解码**（推测，未获芯片侧文档证实，但算术自洽）：

- `1f7c = (x << 16) | y` → `x = 3056`、`y = 149`
- `1f78 = y * W + x` → `149 × 4080 + 3056 = 610976 = 0x000952a0` ✓
  （一个随机 20 位值恰好这样分解的概率约 1/4080，所以“第 149 行、行内第 3056 像素”基本可信）
- `2.09 ms ÷ 149 行 ≈ 14 µs/行`，与 22 fps / 4288 VTS 的 ~10.5 µs/行 **同一量级**
  ⇒ 停住时刻对应的是**真实像素在按行推进**，不是某个固定延时后触发的

**附带：`1f10 / 1f18 / 1f2c` 的作用（A/B 干净对照，两页均回读确认）**

| 这三个寄存器 | 开 TG 时 camsv3 | cam1_legacy | TG_ERR |
|---|---|---|---|
| 全 0 | 0.7 /s | 0.3 /s | 每轮 1 次 |
| Android 值（`0x00008000 / 0x0ff00000 / 0x00000020`） | **22.1 /s** | 1.0 /s | **每轮仍 1 次** |

⇒ 它们只影响 mux0 的背压，**不能消除 `TG_ERR`**；且 camsv3 掉到 0.7/s 需要
**同时**满足“cammux5 耦合到 mux0”**和**“这三个为 0”两个条件（早先归因于单一耦合是不完整的）。
这三个寄存器**未做逐个 bisect**。

**关于 0x1F78 / 0x1F7C 的命名**：厂商 `isp_6s`（mt6853）的 `cam_regs.h` 里 TG 段只登记了
`TG_SEN_MODE 0x1F00`、`TG_VF_CON 0x1F04`、**`TG_PATH_CFG 0x1F10`**、`TG_INTER_ST 0x1F3C`、
`TG_DCIF_CTL 0x1F68`、`TG_SUB_PERIOD 0x1F74` —— **`0x1F78/0x1F7C` 没有任何名字**。
（顺带确认了 `0x1F10` 就是 `TG_PATH_CFG`，与 MT6891 参考的 `0x710` 对应关系一致。）
所以上面那套解码只能靠算术自洽来支撑，没有文档背书 —— 这也是为什么必须换手段。

**结论**：sink 独立性 + 窗口独立性 + 报错瞬间 mux0/cammux0 与 Android 逐值一致
⇒ 按预设判据，故障在 **TG 自身或 TG 上游**。**寄存器级排查到此为止。**

---

## 5. 未解问题

**两条路径的 IMGO 都是零写入，且没有任何错误中断。**

### 5.1 两个决定性的负面实验（分清“没写入”和“根本没试”）

1. **把 IMGO 基址改成未映射的 `0xdeadb000`**，继续出流 3 秒（~67 帧）
   → `dmesg` 里 **一条 IOMMU fault 都没有**（IRQ 138 `14016000.iommu` 计数恒 0）。
   ⇒ DMA 引擎**根本没有发出任何总线事务**，不是地址问题。
2. **把 IMGO 指向自己 mmap 的 dma-heap 缓冲**（IOVA `0xf5800000`）再从用户态读回
   → **0 字节**。

CAM_A 和 CAMSV 都是一样的结论。

> ✅ **前提已补齐（2026-12-05）**：TG 被证实**确实收到 VS 并产生 SOF**（INT1 STATUSX bits 0/1/2/6），
> 所以“把基址指到未映射 IOVA 也不产生 IOMMU fault”这条不再是伪结论 —— TG 在跑，而 DMA 引擎
> 一个事务都没发。**但要注意时标**：SOF 之后约 2 ms TG 就报 `TG_ERR` 停住了，真正流进去的只有
> 约 149 行（§4.5），所以“DMA 没动作”也可能只是“还没轮到”。这条仍不算闭环。

> **关于 CAMSV 路径的定性（重要）**：`CAMERA-HANDOFF.md` / 内核 rst 早已记录——
> S5KJN1 的 **VC1 / DT 0x30 / 636×3056** 是相位对焦/元数据流，CAMSV3 在硬件上接的是
> `cammux5`，本来就**不承载主图**。当前驱动把 cammux5 重指到 mux0/VC0 属于**实验配置**，
> 不是 vendor 配置。所以 CAMSV 零写入不完全是 bug，**主线出图应走 CAM_A**。
> 这也解释了为什么 CAMSV 只收到 VS/SOF 而收不到像素。

### 5.2 CQ 引擎根本不启动

用“**描述符写 magic `0xca5ec0de` 到空闲寄存器 `0x1F64` 再回读**”做判据
（`0x40AC` **不能**用作判据 —— golden 里它本身就是常数 `0xa5`）。
已逐一试过 11 种形态，**magic 始终读回 0**：

- 单 THR0：`CQ_EN = 0x111/0x112/0x113` × `desc size = 0x18/0x30/0xdb8`
- 多线程（golden 的 `(ctl=0x21, base, size=0x30)` 步长 `0xC` 布局）：
  `0x27c` 单处 / `0x288` 单处 / 两处都填 / `0x27c..0x2a0` 全填，`CQ_EN=0x112` 与 `0x113`

⇒ 需要 ISP6S 真正的 CQ 描述符编码才能继续这条路。

### 5.3 观测手段的坑（都踩过，务必注意）

1. **`TG_INTER_ST(0x1F3C)` 写 `0xffffffff` 清不掉** —— 写完立即回读仍是 `0x203`。
   所以任何"清除→看重现"的判定都**无效**。
2. `dev_info` 限流会骗人：`mtk_camsv30_hw.c` 里 `static int dbg_n; if (dbg_n < 40 ...)` 开机
   40 次后永不再打印，"没有日志"≠"没有中断"。
3. `dev_info_once`（如 `IMGO armed`）只打印一次，重跑看不到不代表没执行。
4. **`sw_ctl = 0x2` 是正常的**：vendor 复位序列 `0x0→0x1→poll(0x3)→0x4→0x0` 收尾后
   bit1（`IMGO_RST_ST`）本就为 1，是只读状态位，**不是“卡在复位”**。
5. **`vid.py /dev/video0 grab N` 会自己退出**（日志固定打印 `captured 0 frame(s)`）。
   流一停，CAM_A 的 `INTER_ST` 会冻结在 `0x0105`、帧数为 0。这种状态下测到的 `dirty`
   **全部无意义** —— 每轮必须先确认 `INTER_ST` 或 camsv 中断计数在前进。
6. **外层页的 `STATUSX` 是读清零（read-to-clear）**：实测读到 `0x245`，21 µs 后同一地址读回 `0`。
   所以“`0x247` 里没有 bit4”只是因为那次采样比 `TG_ERR` 早约 2 ms，**不是“状态是粘滞拷贝”**。
   **只有 ISR 打印的 `raw_int_err` 那一行是可靠的错误记录。**
7. **绝对不能用“轮询 + 累加”的方式判定事件**：按 100 ms 周期扫 `STATUSX` 会漏掉 2 ms 内的
   瞬时位（`TG_ERR` 正是这种）。要抓瞬时事件必须 mask `INT_EN` 后高频轮询，或用 ISR。
8. **IRQ 速率必须设上限**：曾用“≥15/s 即算 TG 在喂数”的判据，把一场 **222000/s** 的
   `IMGO_ERR` 风暴判成“TG fed: True”，整轮 pixel mode 扫描全部作废。
   门禁写成“>1000/s 判为风暴 → 关中断、停 TG、重来”。
9. **一个进程只能开一次 TG**：CAM_A 一旦经过一次 TG-on 周期就会锁住粘滞状态，
   TG off + cammux flush 都清不掉，只有释放 fd（掉 `ISP_POWER_CTRL` 引用计数）才复位。
10. **`1f10 / 1f18 / 1f2c` 跨进程保持**（下电不清），所以做 A/B 前**必须打印回读值**，
    不能假设“新进程 = 干净基线”。
11. **判定成功用错误位，不要用中断速率**：`TG_ERR(INT1 bit4)` / `DMA_ERR(bit23)` /
    `IMGO_ERR(INT5 bit0)`。速率只能当“有没有在动”的粗筛。
12. **轮询与 ISR 会给出相反结论**：ISR 记录的 `raw_int_err` 更可信，但如果 `INT_EN` 已 mask
    而 `STATUSX`（raw）仍看不到某位，那本身就是异常 —— 两者矛盾时先查**时间戳**
    （那条 `raw_int_err` 是 SOF+2 ms，还是停机时才出现？），不要直接拿“次数”比。
13. **只回读外层页等于只检查了 staging**。参考实现用**内层页回读**（`readx_poll_timeout` 等
    内层变成刚写的值）来验证装载；见 §6.7。

---

## 6. 参考仓库（`/home/local/mt6895-ref`）与下一步

分支 `7.3-mt6895-xiaomi-xaga`，相机在
`drivers/media/platform/mtk-isp/camsys/isp7_1/cam/`（`mtk_cam-raw.c`，8705 行）。
**它走 CAM/RAW + CQ 驱动，不是 CAMSV。** 两个关键设计：

1. 内核侧**只手工抬两个位**：`TG_SEN_MODE |= CMOS_EN`、`TG_VF_CON |= VFDATA_EN`，
   而且**同时写 `dev->base` 和 `dev->base_inner` 两个页**。
2. 其余一切（TG GRAB/crop、CTL 模块使能、IMGO 基址/xsize/ysize）**全在 CQ 描述符表里**。

它的注释直接描述了我们遇到的同一个症状：

> the sensor streams, **seninf forwards vsync, but the TG never starts a frame**, so `sof count` stays 0
>
> **without GRAB/framesize the TG never produces valid frames**

ISP7.1 TG 偏移（供映射参考）：`SEN_MODE 0x700 / VF_CON 0x704 / GRAB_PXL 0x708 /
GRAB_LIN 0x70C / PATH_CFG 0x710 / FRMSIZE_ST 0x738 / INTER_ST 0x73C /
DCIF_CTL 0x75C（TG_DCIF_EN = BIT16）`。
MT6833 上 CAM_A 的 TG 基址是 `0x1F00`（`FRMSIZE_ST 0x1F38`、`INTER_ST 0x1F3C` 已实测对上）。

> **教训**：这一轮之前之所以卡住，就是因为只抄了 TG 使能位而没抄 GRAB。

### 6.1 硬件路径

```
sensor --MIPI--> CSI-2 PHY --> SENINF
                                ├─ TOP MUX   （选哪个 PHY / 端口）
                                ├─ MUX       （VC/DT 过滤 + FIFO，pixel mode 在这一级）
                                └─ CAMMUX    （选送往哪个消费者：CAM_A / CAMSV）
                                       |
                                       v
                                   CAM TG --> RAW 流水线 --> DMA (IMGO/...)
```

**CAMMUX 是最后一跳。TG 拿不到 `VS`（帧起始），后面的一切都不会动。**

### 6.2 MT6895 的三段分工（关键设计）

| 段 | 谁配 | 怎么配 |
|---|---|---|
| **SENINF**（TOP MUX / VC-DT MUX / CAMMUX） | **不是 cam 驱动** | 通过 `mtk_cam_seninf_set_camtg()` / `set_pixelmode()` 通知独立的 seninf 驱动 |
| **CAM 的 TG 使能位** | cam 驱动直接写 | 而且**外页 `base` 与内页 `base_inner` 都写** |
| **其余全部**（TG 的 GRAB/crop、CTL 模块使能、IMGO 基址/xsize/ysize） | **CQ 描述符表** | 内核不直接写，靠 CQ 装载 |

### 6.3 完整启动时序（代码级）

**第 1 步 `apply_cq(initial = 1)`：**

```
1. TG_SEN_MODE |= CMOS_EN     -> 外页 + 内页
2. TG_VF_CON   |= VFDATA_EN   -> 外页 + 内页
3. 写 CQ_THR0_BASEADDR / CQ_THR0_DESC_SIZE
4. CTL_START = CTL_CQ_THR0_START        <- 触发 CQ
```

**第 2 步 `stream_on(on = 1)`：**

```
1. CQ_THR0_CTL = CQ_THR0_MODE_CONTINUOUS | CQ_THR0_EN   <- 连续模式
2. CQ_EN       = CQ_DB_EN | CQ_DB_LOAD_MODE
3. enable_tg_db(0)   // TG_PATH_CFG |=  TG_DB_LOAD_DIS
4. enable_tg_db(1)   // TG_PATH_CFG &= ~TG_DB_LOAD_DIS
5. toggle_db()       // CTL_MISC 的 DB_EN：先清 -> 再置   ★ 强制影子装载
6. TG_VF_CON |= VFDATA_EN
```

`toggle_db()` 的实现（核心）：

```c
value = readl(REG_CTL_MISC);
writel(value & ~CTL_DB_EN, REG_CTL_MISC);  wmb();
writel(value |  CTL_DB_EN, REG_CTL_MISC);  wmb();
/* 然后用 base_inner 回读 TG_PATH_CFG / TG_DCIF_CTL / TG_SEN_MODE 做验证 */
```

**它自己就是用“清 -> 置 DB_EN”把外层影子推进内层的。**

**第 3 步 pixel mode**：`tgo_pxl_mode = 1`（2 pixel / clock）。
参考里的注释：**“1 pixel per clock starves the raw TG of VS”** —— 与我们的症状高度吻合。

### 6.4 厂商 ISP6S（本 SoC）的等价序列

`cameraisp/src/isp_6s/camera_isp.c` 里有一段带编号的真实启动/恢复流程：

| 步 | 动作 | 寄存器 |
|---|---|---|
| 2 | **先关** TG | `TG_VF_CON &= ~1`，`TG_SEN_MODE &= ~1` |
| 3 | **关**双缓冲 + 开 CQ-done 中断 | `CTL_MISC &= ~0x10`，`CTL_RAW_INT6_EN = 0xFFFFFFFF` |
| 9 | **CQ 设连续模式** | `CQ_THR0_CTL.CQ_MODE = 2` -> `0x21`（仅当 `CQ_EN` 已置） |
| 10 | 关 CQ-done 中断、**开**双缓冲 | `CTL_RAW_INT6_EN = 0`，`CTL_MISC \|= 0x10` |
| 11 | **最后**才开 TG | `TG_SEN_MODE \|= 1`，`TG_VF_CON \|= 1` |

CAM_A 绝对偏移与位：

| 名字 | 偏移 | 位 |
|---|---|---|
| `CTL_MISC` | **`0x0054`** | bit4 = **双缓冲使能**，bit5 = **强制装载**（`CTL_DB_LOAD_FORCE`） |
| `CQ_THR0_CTL` | `0x0210` | bit0 = EN，bits[5:4] = MODE（2 = 连续） |
| `CQ_EN` | `0x0200` | — |
| `CTL_START` | `0x0074` | bit0 = CQ_THR0_START |
| `CTL_RAW_INT6_EN` | `0x0150` | — |
| `TG_PATH_CFG` | `0x1F10` | bit8 = `DB_LOAD_DIS` |

### 6.5 逐条对比：我们漏了什么

| 步骤 | MT6895 | 厂商 ISP6S | 我们 | 结论 |
|---|---|---|---|---|
| TG 先关干净再开 | 是 | 是 | 直接置位 | **没做** |
| CQ 连续模式 `0x210=0x21` | 是 | 是 | 是（`cama`） | 一致 |
| CQ 触发 `0x74=1` | 是 | 是 | 是 | 一致 |
| `CTL_RAW_INT6_EN=0` | — | 是 | 否 | **没做**（默认 0，影响小） |
| **`CTL_MISC` bit4 清->置（DB_EN toggle）** | `toggle_db()` | `\|=0x10` | **从未做过** | **最可能的关键缺口** |
| `TG_PATH_CFG` bit8 处理 | `enable_tg_db` | — | 否 | 没做 |
| 内页也写 | 是 | 是 | 试过（无变化） | 已试 |
| TG 的 GRAB | 必须 | 必须 | 已补 | 一致 |
| **pixel mode = 2** | 是（注释：1 pixel/clock 饿死 VS） | 由 HAL 配 | 未找到该寄存器 | **高度可疑** |

### 6.6 结论与优先级（2026-12-05 收官后重写）

**以下三条旧结论已被实测推翻，保留作历史：**

- ~~pixel mode 是头号嫌疑（1 pixel/clock 饿死 VS）~~ → **已排除**，五次独立进程实测（§4.4）。
- ~~`CTL_MISC` 的 DB_EN 清→置是唯一没做过的动作~~ → 做了，无变化。真正暴露的是内页
  `CTL_MISC` 恒 `0x70`（Android 内页 `0x00360074`），外层 `0x00360000` 从未拷过去 —— 这是
  **另一个独立缺陷**，与 `TG_ERR` 无关，值得单独记一笔。
- ~~连 VS 都没到 TG~~ → **错**。VS 到了，SOF 也出来了。

**当前结论（详见 §4.5）：**

1. TG 收到 VS → 产生 SOF → 约 2 ms 后 `TG_ERR` 停住，停住位置确定（第 149 行 / 行内 3056 像素）。
2. 与 sink 无关（无 sink / IMGO-only 结果相同），与 IMGO 窗口取值无关（golden 与非打包一致），
   `IMGO_ERR_STAT` 全程 `0xffff0000` ⇒ **IMGO 本身是干净的**。
3. 报错瞬间 mux0 / cammux0 与 Android 逐值一致（仅 `0x4404` 是我们故意的 cammux5 重指，
   以及 `0x4d18` / `0x4d34` 两个未记录的状态锁存有差异）。
4. ⇒ 故障在 **TG 自身或 TG 上游**。

**要继续，需要换武器（按性价比排序）：**

1. **硬件 trace**：抓 TG/SENINF 侧的 VS/HS/DE 时序，这是唯一能分清“TG 自己判据不满足”
   和“输入时序本身就不对”的手段。
2. **芯片侧文档或 MT6833 原厂 `mtk_cam`（CAM_RAW）实现**：`isp_6s` 只覆盖 CAMSV；CAM_A 的
   TG 语义在 Android 上是 HAL 在配，内核里看不到。
3. **换输入源做对照**：若 MT6833 的 TG 支持内部 test pattern 源（先确认 ISP6S 头文件里
   `TG_SEN_MODE` 有对应取值），可以把“上游 SENINF/CSI 语义”与“TG 自身配置”彻底切开。
   这条**不需要新硬件**，是停车后唯一还值得一试的便宜实验。
4. **让 CQ 跑起来**（需要 ISP6S 真正的描述符编码）以便把 §6.3 的 MVF 序列真正跑一遍；
   但它同样依赖 TG 能出帧，优先级低于上面三条。

**可信的“TG 在出帧”判据（本轮已建立）**：`TG_ERR` / `DMA_ERR` / `IMGO_ERR` 错误位的出现与否，
配合 `1f78/1f7c` 位置对（`1f78 = y*W + x`）。`FRMSIZE_ST` 与 `INTER_ST` 仍不能单用。

### 6.7 配置到底怎么“真正落地”：DB load 与内层页回读（关键机制）

MT6895 参考里有一组我们**从未按正确顺序做过**的动作。TG 和 CTL 寄存器都是**双缓冲
（double buffer）**的：写外层页只是写进 staging，要等一次 load 事件才拷到内层（真正生效的那份）。

**寄存器语义**（`mtk_cam-regs.h`，ISP7.1）。我们的 TG 段是它的**固定平移 +0x1800**：
`0x700→0x1F00`、`0x704→0x1F04`、`0x710→0x1F10`、`0x73C→0x1F3C`、`0x768→0x1F68`、
`0x774→0x1F74` 全部对得上，所以位语义可以**谨慎沿用**（未在 ISP6S 头文件里核实，该头只有偏移）：

| 寄存器 | 位 | 含义 |
|---|---|---|
| `TG_PATH_CFG`（MT6895 `0x0710` / 我们 `0x1F10`） | `BIT(8)` = `TG_DB_LOAD_DIS` | **置 1 = 关掉 TG 双缓冲**（写立即生效）；清 0 = 开 |
| `CTL_MISC`（MT6895 `0x0060` / 我们 `0x0054`） | `BIT(4)` = `CTL_DB_EN` | 双缓冲使能 |
| `CTL_MISC` | `BIT(5)` = `CTL_DB_LOAD_FORCE` | 强制装载一次 |

**三个函数**

```c
/* 关/开 TG 双缓冲：只写外层页 */
void enable_tg_db(dev, en) {              /* en=0 => 关 */
        value = readl(base_inner + REG_TG_PATH_CFG);
        if (!en) writel(value |  TG_DB_LOAD_DIS, base + REG_TG_PATH_CFG);
        else     writel(value & ~TG_DB_LOAD_DIS, base + REG_TG_PATH_CFG);
        wmb();
}

/* 真正触发一次装载：外层 CTL_MISC bit4 清→置，然后读内层打日志证明装载发生 */
void toggle_db(dev) {
        value = readl(base + REG_CTL_MISC);
        writel(value & ~CTL_DB_EN, base + REG_CTL_MISC);  wmb();
        writel(value |  CTL_DB_EN, base + REG_CTL_MISC);  wmb();
        /* 装载完立刻读 base_inner 的 TG_PATH_CFG / TG_DCIF_CTL / TG_SEN_MODE */
}

/* 另一种强制装载：bit5 同时写外层和内层 */
void dbload_force(dev) {
        val = readl(base + REG_CTL_MISC);
        writel(val | CTL_DB_LOAD_FORCE, base + REG_CTL_MISC);
        writel(val | CTL_DB_LOAD_FORCE, base_inner + REG_CTL_MISC);
        wmb();
}
```

**`stream_on()` 开 VFDATA 之前的完整尾部**（`mtk_cam-raw.c:2830-2850`）：

```
CQ_THR0_CTL = CQ_THR0_MODE_CONTINUOUS | CQ_THR0_EN    /* 0x21 */
CQ_EN       = CQ_DB_EN | CQ_DB_LOAD_MODE
wmb()
enable_tg_db(dev, 0);        /* 0x1F10 |= 0x100   关双缓冲 */
enable_tg_db(dev, 1);        /* 0x1F10 &= ~0x100  开双缓冲 */
toggle_db(dev);              /* CTL_MISC bit4 清→置 —— 这一下才让配置真正落地 */
TG_VF_CON |= TG_VFDATA_EN;   /* 最后才开 VFDATA */
wmb()
```

**`immediate_stream_off()` 是它的镜像**，而且里面有一句最能说明问题的话：写完外层后立刻
`readx_poll_timeout(readl(base_inner + offset), chk_val, chk_val == cfg_val, ...)`
—— **等内层页变成外层页刚写的值**。也就是说 MT6895 驱动**用内层页回读来验证装载**。
我们做过的所有实验都只回读外层页，等价于只检查了 staging。

**⇒ 下一个实验（比 RRZO sink 便宜，而且直接打在症状上）**

1. 全部配置写**外层**页（`CTL_*` / `TG_*` / IMGO 窗口）
2. `0x1F10 |= 0x100`（关 TG 双缓冲），wmb
3. `0x054` 读 → 写 `v & ~0x10` → wmb → 写 `v | 0x10` → wmb（`toggle_db`）
   （或直接 `0x054 |= 0x20` **同时写外层和内层** —— `dbload_force`）
4. **读内层页 `0x1a038000`** 的 `0x1F00 / 0x1F04 / 0x1F10 / 0x1F68 / 0x054 / 0x004 / 0x014 / 0x4820`，
   与外层逐项对比
5. 确认落地之后，才 `0x1F04 |= 1`（`VFDATA_EN`）

判定：

- **内层 == 外层** ⇒ 装载是通的，这个方向死掉，`TG_ERR` 另有原因
- **内层 ≠ 外层** ⇒ 找到机制了：之前所有“写了但没用”的现象（`FRMSIZE_ST` 只回显、
  IMGO 不动、内层 `CTL_MISC` 恒 `0x70`）都能用这一条解释

#### 已实测（2026-12-06，`ispd.py dbref`）

两个进程、两次独立跑（第二次多加了脏页时间序列），结论一致：

| 步骤 | 外层 vs 内层复制数 | 差异寄存器 |
|---|---|---|
| T0 刚上电 | 15/18 | `0054 1f08 1f0c` |
| T1 只写外层（VFDATA 关） | 12/18 | `0014 0054 4820 482c 4830 4834` |
| **T2a `0x54 &= ~0x10`（清 `CTL_DB_EN`）** | **18/18** | **（无）** |
| T2b `0x54 |= 0x10` | 17/18 | `0054` |
| T3/T4/T5/T6/T7 | 17/18 | `0054` |

⇒ **两条不同规则（关键）**

1. **TG 段（`0x1F00/04/08/0C/10/18/2C/38/3C`）会自己送到内层页**，与 `CTL_DB_EN` 无关。
   所以我们之前所有的 TG 配置都是**真正生效**的。
2. **`CTL_DMA_EN(0x0014)` 和整个 IMGO 窗口（`0x4820/2C/30/34`）在 `CTL_DB_EN` 置位时
   不会送到内层页**；只有把 `0x54` 的 bit4 清掉（或等一次真正的 DB load）才会一起丢过去 ——
   T2a 一次性全部到位（18/18）。

**这条直接改写了历史结论**：过去每一轮“IMGO 零写入”的实验，`CTL_DMA_EN` 根本
**没进过内层页**，也就是说 **DMA 引擎很可能从未真正使能过**，那个结果不能当证据用。

**本轮是第一次真正使能 DMA 的 IMGO 实验**（已证实内层 `0x14=1`、`0x4820=0xf5800000`、
`0x482c/30/34 = 0x0a27 / 0 / 0x13f0` 全部到位），结果：

- IMGO **依旧零字节**（两次跑：第一次读到 1 个脏页，第二次重复后为 0，见 §8.21 假阳性）
- `IMGO_ERR_STAT(0x4068)` 两个页都恒为 `0xffff0000`
- 停住位置依旧 `1f78=0x000952a0 / 1f7c=0x0bf00095`，且从第一个采样点就已经是这个值，
  之后 2 秒不变

⇒ **“与 sink 无关”这条结论现在才真正成立**（上一轮它是在 DMA 可能没使能的前提下得出的）。
`TG_ERR` 归因于 TG 自身或其上游的证据反而变硬了。

**另一个发现**：`CTL_MISC` 的 **bit31** 只在外层有（`0x80000070`），内层是 `0x00000070`；
清掉 bit4 之后内层也变成 `0x80000060`。也就是说 bit31 同样是被 staging 住的，含义未知。

#### 传播语义实测（`ispd.py prop`，2026-12-06）

单进程、无流、三次连续写：

```
T0 power on     54 out=80000070 inn=00000070   14 out=00000001 inn=00000001
wr 0x14=1       14 out=00000001 inn=00000001      ← 没进
wr 0x14=3       14 out=00000003 inn=00000001      ← 没进
wr 0x14=0xbf785 14 out=000bf785 inn=00000001      ← 没进（等 50 ms 也不进）
0x54 &= ~0x10   54 out=80000060 inn=80000060   14 out=000bf785 inn=000bf785  ← 全部进
0x54 |= 0x10    54 out=80000070 inn=00000070   14 out=000bf785 inn=000bf785
wr 0x14=1       14 out=00000001 inn=000bf785      ← 又进不去了
```

⇒ **`CTL_DB_EN`=1 时 CTL/DMA 写永远不落地（不是慢，是不会）；清 bit4 那一刻批量提交，重新置 1 后又回到不落地。**
**TG 段不受此限，随时生效。**

#### 窗口 A/B 在“真正使能 DMA”下的重测（`ispd.py winx`）

前提（本次翻车过一次，务必照做）：**`vid.py` 自己会退出，流一死整套 A/B 就变成空测。**
每次跑前必须 `grep 1a092000.camsv /proc/interrupts` 隔 2 秒看两次是否在涨。

每轮都打印内层页确认窗口真的落地，例如 `482c=00000a27 4830=00000000 4834=000013f0`。

| 条件 | 内层页 | INTER_ST | 停住位置 | `0x4068` | IMGO |
|---|---|---|---|---|---|
| A（golden `0x0a27/0/0x13f0`）+ DMA 全开 | 已落地 | `102`→`105` 后冻结 | `149 行 / 3056 px` | `ffff0000` | 0（另两次残到 ~1.2 KB 垃圾，不可复现） |
| B（非打包 `0x1fdf/bff/0x1fe0`）+ DMA 全开 | 已落地 | `102`→`105` 后冻结 | 同上 | `ffff0000` | 0 |

⇒ **在 DMA 确实使能的前提下，两套窗口仍然完全一致** —— 上一轮那个 A/B 结论这次才算站得住。

**但有一个必须记录的例外**：有**一次**在有流的状态下看到 `INTER_ST`
`05050203 → 0b0b0403 → 10100203 → 16160203 → 1b1b0203 → 21210203`，
即高半字按 **~24/s** 递增（≈ 帧率），**说明 TG 确实能连续出帧**。
该现象未能复现；其余有流跑法都是 `102`→`105` 后冻住。

#### TG 什么时候真的在出帧 —— 四格对照（2026-12-06，已复现）

前置条件：`vid.py` 活着（`1a092000.camsv` 隔 2 s 两次在涨）。
判据：`INTER_ST(0x1F3C)` 高半字是否按 ~24/s 递增。

| 跑法 | `cq` 组¹ | `CTL_DB_EN` 清→置² | 结果 |
|---|---|---|---|
| `cama` / `winx cq nocommit` | 有 | 无 | **跑起来了** `05050203 → 32320203`（~24–28/s） |
| `winx cq` | 有 | 有 | 冻在 `0x105` |
| `winx nocommit` | 无 | 无 | 冻在 `0x105` |
| `dbref` / `dbrun` / `winx` | 无 | 有 | 冻在 `0x105` |

¹ `0x218=16`、`0x214=<ring>`、`0x210=0x21`、`0x200=0x113`，再 `0x74=1`（环必须先用
`0x06000000` END 描述符填满，否则会跑飞）。
² 即本文之前叫“commit 边沿”的那个动作（`0x54` bit4 清 `wmb` 再置）。

⇒ **两条独立的因果，都是本轮实测的：**

1. **`CQ_EN` / `CQ_THR0_CTL` / `0x74=1` 这组写入是 TG 进入连续帧循环的必要条件。**
   注意这**不**代表 CQ 环真的在执行（`0x40AC` 仍旧 `0`、magic 依旧读不回），
   但“让 TG 跑起来”确实卡在这一步。
2. **`CTL_DB_EN` 清→置在 VFDATA 已开时会把帧循环打死。** 它确实是 CTL/DMA 寄存器的提交动作
   （§6.7 实测 18/18），**但不能放在开流之后** —— 参考实现的 `toggle_db()` 也是在
   `TG_VFDATA_EN` 之前做的。

⇒ 因此 **“停住位置 149 行 / 3056 px”和“`TG_ERR`”这两个结论全部作废**：它们都来自
TG 根本没在跑的状态，`1f78/1f7c` 在当时是残留值而不是实时位置。
真正跑起来时 `1f7c` 读到 `0x0ff00c00`（= `(4080<<16)|3072`，帧尺寸而非坐标），
且 `1f78/1f7c` **每个采样都在变**。

**⇒ 现今唯一剩下的谜题：TG 在 ~24 fps 连续出帧、`CTL_DMA_EN=0xbf785` 已在
内层页、窗口也已落地（`0x0a27/0/0x13f0`）、`0x4068=ffff0000` 无错，IMGO 仍然一个字节都不写。**
问题已经彻底收敛到 IMGO/DMA 通路本身，与 TG、与上游都无关。

#### 可靠配方：`winx2`（顺序要紧，实测 4/4 成功）

```
power(7,1)
  → CTL_EN / CTL_EN2 / CTL_EN3 / INT_EN×5
  → heap + ion（拿到 IOVA）→ memset 缓冲为 0，立刻回读确认全零
  → 写 IMGO 窗口 + CTL_DMA_EN（**外层**）
  → CTL_MISC bit4 清→置（提交，**此时 TG 还没开**）→ 回读内层页确认已落地
  → 用 0x06000000 填满 CQ 环 → 0x218=16, 0x214=<ring>, 0x210=0x21, 0x200=0x113
  → TG_SEN_MODE / GRAB_PXL / GRAB_LIN → TG_VFDATA_EN  → 0x74=1
```

关键：**CQ 必须在 VFDATA 之前武装、提交边沿也必须在 VFDATA 之前**。
之前所有“冻在 `0x105`”的跑法都是 VFDATA 先开、CQ 后开，或边沿在开流之后。

`winx cq nocommit` 那个组合（VFDATA 先开 + 后武装 CQ）**不稳定**：两次跑一次计数、一次冻结。
不要用它当基准。

#### 在可靠配方下的窗口 A/B（最终答案）

两套窗口各跑两次，每次均确认内层页已落地、`INTER_ST` 从 `05050203` 递增到 `3333…`：

| 窗口 | 内层页 | `INTER_ST` | 缓冲 |
|---|---|---|---|
| A `0x0a27 / 0 / 0x13f0` | 已落地 | 递增（~24–28/s） | **0 字节** |
| B `0x1fdf / 0xbff / 0x1fe0` | 已落地 | 递增（~24–28/s） | **0 字节** |

⇒ **窗口值确定无关。IMGO 在 TG 真出帧的前提下就是不写。**

**CQ 环本身仍未执行**：`0x4828` 全程停在 `84000400`，描述符要写的 marker `0xdeadbe01`
从未出现。所以“写 CQ 寄存器让 TG 跑起来”和“CQ 环在执行”是两件事，别搞混。

#### 运行态全景（`dbg2`，2026-12-06）

TG 真在跑（`inter=0c0c0203`）时双页 dump 的结论：

- **CTL / IMGO / TG 三块寄存器外层页与内层页逐字相同** ——
  `CTL_EN=0516ffef`、`DMA_EN=000bf785`、`BASE=ff000000`、`DRS=84000400`、
  `XSIZE=0a27`、`YSIZE=0`、`STRIDE=13f0`、`CON=80000600`、`CON2=03000300`。
  ⇒ **“配置没落地”这条路完全封死。**
- **TG 寄存器需要一次 VS 才会装进内层页**：流已死时外层 `1f04=1/1f08=0ff00000`、
  内层却是 `0/0/0`；流活着时两边一致。这解释了本轮大量的“时好时坏”。
- `MOD_REQ_STAT(0x340)` / `MOD_RDY_STAT(0x360)` 整段读 0，但**这两个名字在 ISP6S 厂商头文件里
  根本没有定义**（只有 MT6895 的），偏移未必对得上 —— **当弱证据看，不要当结论**。
- DMA 状态段 `0x4000-0x407c` 在 TG 跑与不跑时完全一样（`4000=2fffffff`、`400c=3187e000`、
  `4020-407c` 全是 `ffff0000`）。⇒ `0x4068=ffff0000` 是**静态复位形态**，不是“无错误”的证据。

#### 与 Android 快照的对比：双活态（`cadiff2`，2026-12-06）

前置：流活；`LIVE=True`（`1f3c` 低半字 `0203`）；`inter` 从 `05050203` 递增到 `21210203`；
`frm=0ff00c01`（= 4080 × 3073，即**整帧已完成**）。Android 快照也是流活时抓的，
所以这一次两边都是活的。

关键区间差异从 34 降到 **28**（总差异 3069/8192）。按性质分三类：

**(a) 预期差异，不用管**

| 偏移 | Android | 我们 | 原因 |
|---|---|---|---|
| `1F0C` | `08f80000` | `0c000000` | Android 跑 2296 行，我们 3072 |
| `1F38` | `0ff008f9` | `0ff00c01` | `(W<<16)|(行数+1)`，两边都是整帧 |
| `1F3C` | `a2a20203` | `21210203` | 低半字都是 `0203`（都在跑），高半字只是计数不同 |
| `4820` | `fd2677e0` | `ff000000` | 缓冲地址不同 |
| `1F30` | `008ef07c` | `00bf3ffc` | **现在看清楚了：这是随帧递增的像素计数**（我们 = `W*H-4`），不是配置寄存器 |

**(b) 需要 CQ 执行才会出现的值（不是我们能直接写的）**

`4850-486C`（Android: `a5 a4 6 1 9 2 1 1`，我们全 0）、`40A4`/`40AC`（`0xa5`）、
`40BC`（`0217ff00`，`DMA_FRAME_HEADER_EN1`）、`1F64`（`0x19`）——
这些看着都是**每帧由 CQ / frame header 机制写下去的**。

**(c) 真正可疑的**

| 偏移 | Android | 我们 | 备注 |
|---|---|---|---|
| `484C` | `fd136400` | `00000000` | 一个地址，没设 |
| `4874` | `00010ff0` | `00000000` | 可能是尺寸/步长 |
| `4878` | `fd2677e0` | `00000000` | IMGO 第二基址（旧记录说“指向本地 IOVA 试过无效”） |
| `4808` | `fd64ff00` | `00000000` | 也是地址 |
| `40A0` | `0000011a` | `ffffffff` | 我们这里是垃圾 |
| `40A8` | `00000000` | `ffffffff` | 同上 |
| `40B4` | `00000000` | `00030303` | 同上 |

⇒ **结论**：TG、CTL、IMGO 窗口都已经确认无问题，剩下的差异集中在 **(b) 需要 CQ 才能产生的每帧状态**
和 **(c) 几个我们从未写过的 IMGO 块内寄存器**。
现实地说，这条线要再往下走，就必须真正解开 ISP6S 的 CQ 描述符格式 ——
因为 Android 的 IMGO 基址、`CON/CON2/CON3`、frame header 全是每帧由 CQ 下发的。

#### CQ 终于开始执行了：`CQ_MODE` 才是开关（2026-12-06）

**之前所有 CQ 尝试都写错了模式。** `CQ_THR0_CTL(0x0210)` 的位域（厂商
`union CAMCQ_CQ_CTL_`，`inc/cam_regs.h:793`）：

| 位 | 名字 |
|---|---|
| bit0 | `CAMCQ_CQ_EN` |
| **bits[5:4]** | **`CAMCQ_CQ_MODE`（2 位）** |
| bit8 | `CAMCQ_CQ_DONE_SEL` |

厂商驱动在 `CTL_START` 触发前会调 `Set_CQ_immediate()`，它把 `CQ_MODE` 置成 **1**。
我们一直写 `0x21` → `CQ_MODE = 0b10 = 2`。实测对比：

| `CQ_THR0_CTL` | `CQ_MODE` | `INT1_STATUSX` | 含义 |
|---|---|---|---|
| `0x21` | 2 | `0x00000000` | **完全无声**，引擎连试都不试 |
| **`0x11`** | **1（immediate）** | **`0x00000400`** | bit10 = **`CQ_CODE_ERR`** —— 引擎执行了，但描述符被拒 |

⇒ **这是整条 CQ 线第一个真正的信号。** 之前所谓的“magic 读不回、无错误”，
根因是模式错了，而不是环形状错了。

**新增三个可用仪器**（以后都以它们为判据）：

- `CTL_START(0x0074)` bit0 = `CQ_THR0_START`（触发）
- `CTL_START_ST(0x0078)` bit0 = `CQ_THR0_DONE_ST`（线程完成）
- `DMA_CQ_COUNTER(0x40AC)`（Android 是 `0xa5`，我们恒 0）
- `INT1_STATUSX` bit10 `CQ_CODE_ERR` / bit11 `CQ_DB_LOAD_ERR` / bit12 `CQ_VS_ERR`

**两个已排除的死路**（本轮验证，别再重试）：

1. **`ISP_NOTE_CQTHR0_BASE` 不会让 CQ 跑起来。** 它的 handler 只把地址存进
   `g_cqBaseAddr[][]`，而这个数组在整个驱动里**没有任何地方读**（只有 ISR 的 recover
   路径反向回填）。纯记账。
2. **CQ 寄存器不是被 shadow 的那一半。** 实测 `0x1a038000` 内层页的
   `0x200/0x210/0x214/0x218` 与写入值一致（且在提交边沿之前就已同步），
   不需要特殊顺序。

**下一步**：用 `CQ_CODE_ERR` 当 oracle 扫描述符编码。当前用的
`(flags<<27) | reg` + 内联 32 位值是从 `cama` 猜的，没有依据。
值得试的方向：8 字节 `{完整物理地址, 值}`（MTK `cmdq` 家族的形式）、
`{offset, value}` 裸偏移形式、以及 `flags` 取 0/1/2。

#### 扫描述符编码：已试的都还是错的，而且盲扫有风险（2026-12-06）

已试：

| 编码 | `CQ_CODE_ERR` | magic | 结论 |
|---|---|---|---|
| `w0=(3<<27)|0x1f64, w1=MAGIC` | 置 | miss | 错 |
| `w0=0x1a030004, w1=0x0516ffef`（完整物理地址） | 置 | — | 错 |

⇒ **“完整物理地址”这个猜测也是错的。** 之前报过 `INT1_STATUSX bit10=0` 的那几轮
都是 `CQ_MODE=2`，根本没执行，所以那些“无错”不值一分钱。

**两个必须知道的实测事实：**

1. **TG 段寄存器是半只读的。** `0x1f10 <- 0x0000c0de` 读回 `0x0000c096`；
   `0x1f18 <- 0x0a5ec0de` 读回 `0x0a5e00de`；`0x1f2c <- 0x0000c0de` 读回 `0x0000001e`。
   ⇒ **magic oracle 绝对不能放在 TG 段**（这也很可能就是早期 magic 测试失败的原因之一）。
   可写的 oracle：`0x0004`（CTL_EN，逐字可写）、`0x4820`（IMGO BASE）。
2. **盲扫会让 ISP 硬挂、看门狗重启设备**（本轮踩了 3 次，每次 `/tmp` 全清）。
   说明 CQ 确实在认真执行我们的描述符，而某些编码会让它去碰非法地址。
   ⇒ 以后扫编码必须：**一次进程只试一种** + 每步写 `<0>` 级别的
   `/dev/kmsg` 标记（注意：把 `printk` 压到 1 之后，默认级别的 kmsg **不会**
   进 `pmsg-ramoops`，必须用 `<0>` 前缀）。

#### 描述符格式：内核树里确定不存在（零风险挖掘结论，2026-12-06）

从四个独立方向确认了同一件事：**CQ/TPIPE 描述符的编码完全在用户态**，厂商内核树里
只有“环在哪里”和“何时触发”，没有“内容长什么样”。

1. `ISP_NOTE_CQTHR0_BASE` / `ISP_CQ_SW_PATCH` 都只做
   `ISP_WR32(CQ_THR0_BASEADDR, addr)` —— 从不解释内容。
   `struct ISP_MULTI_RAW_CONFIG` 里只有 `cq_base_pAddr`。
2. DIP 侧的 `g_pKWTpipeBuffer` 是 **`copy_from_user` 进来的**，内核不生成。
3. 四个老平台（`mt6765` / `mt6768` / `isp_50` / `mt6785`）里搜不到任何描述符构造代码。
4. **`0x06000000` 这个“END 描述符”在整个 cameraisp 树里零命中 —— 它是我们自己造的。**

⇒ 这一条很重要：**我们环里的终止符是凭空发明的**。某些写法下它本身就可能就是
`CQ_CODE_ERR` 的来源，而不是那份“写寄存器”描述符。

**挖到的三个新事实：**

1. **厂商自己的默认值就是 `CQ_THR0_CTL = 0x11`**。
   `dip/isp_50/camera_dip.c` 的出厂表：`{0x0204, 0x11}, //CQ_THR0_CTL`，
   与我们从 `Set_CQ_immediate()` 反推的一致 —— immediate 模式得到了独立印证。
2. **`DESC_SIZE` 的出厂默认是 `0x308`**（同一张表：`{0x020C, 0x308}`），
   而我们一直写 16。这一项之前从没核对过。
3. **`CTL_CD_DONE_SEL(0x0058)` 存在且厂商在用**（twin 模式写 bit16），
   我们从来没碰过。它的名字与 `CQ_THR0_CTL` 的 `CQ_DONE_SEL`（bit8）同源，
   可能关系到 CQ 线程的完成信号。

**关于“CQ 是不是缺的那一块”（纠正一个流行说法）**

MT6895 参考里 `REG_CTL_EN` / `REG_CTL_DMA_EN` **从来没有被直接写过**（`mtk_cam-raw.c` 里只有
一行被注释掉的 `//writel_relaxed(val, dev->base_inner + REG_CTL_EN);`），模块使能和 DMA 窗口
全部由 **userspace 的 libcamera composer 生成 CQ 描述符表** 下发（见 `MT6895-Mainline/libcamera`
的 `pipeline/xaga/composer/`，描述符 12 字节：`reg | (n-1)<<16 | flags<<27` + 64 位地址）。

但 **TG 段是直接写的**（`TG_SEN_MODE` / `TG_VF_CON` / `TG_PATH_CFG` / `TG_DCIF_CTL` 均
`writel` 到外层页 + DB load）。所以：

- **`TG_ERR` 不能归因于“缺 CQ”** —— TG 在参考实现里本来就是直接写的。
- **IMGO 落地确实可能卡在 `CTL_DMA_EN`** —— 但先试“写内层页”这条捷径（参考里那行注释掉的
  代码说明作者也考虑过），跑不通再谈 CQ。
- 厂商 ISP6S **内核树里没有 CQ 描述符编码**：`camera_isp.c` 只有 `ISP_NOTE_CQTHR0_BASE` /
  `ISP_SET_VIR_CQCNT` 这类“告诉内核环在哪”的 ioctl，描述符内容是 Android HAL（用户态、
  不可得）生成的。⇒ 想复刻 CQ 必须先逆向 ISP6S 编码，成本远高于上面两个实验。
- 我们的 `CQ_THR0_CTL = 0x21` 与参考一致（`MODE_CONTINUOUS|EN`），这一项不用改。

### 下一步建议

0. **先建立"TG 是否真的在出帧"的可信判据**（见 §6.6）。在这个判据成立之前，任何
   `dirty=0` / "无 IOMMU fault" 的结果都不能用。
1. **查 pixel mode**（最高优先）：参考实现明确说 1 pixel/clock 会饿死 TG 的 VS。
   之前扫 `0xd00 bit8` / `0xd3c bit4` 都不锁存，需按 `SENINF_MUX_CTRL` 的
   `PIX_SEL` / `PIX_SEL_EXT` 定义重新定位 MT6833 上的字段。
2. **补 DB toggle**：开 TG 之前对 `CTL_MISC(0x0054)` 做一次 bit4 清→置
   （或试 bit5 `CTL_DB_LOAD_FORCE`），并用**内页 `0x1a038000` 回读**验证是否真的装载了。
3. **TG 用干净切换**：先 `TG_VF_CON &= ~1` / `TG_SEN_MODE &= ~1`，再走 §6.4 的第 9-11 步。
4. **测试流程门禁**：任何实验前先确认 `vid.py` 还活着（它会自己退出）。
5. **CQ 先搁置**，等拿到 ISP6S 真正的描述符编码（建议找 MT6853 的厂商 `mtk_cam`）。
6. 若继续对 Android 快照：CAM_A 现在只剩 3078 处差异，其中与 IMGO 真正相关的集中在
   `0x4000-0x4100`（每个 DMA 的错误/状态帧）、`0x4800-0x48C0`（IMGO 帧）、
   `0x1F00-0x1F70`（TG）。`ispd.py cadiff` 已内置范围过滤。

---

## 7. 设备侧工具

全部在 `/mnt/c/Users/Administrator/com-log/`，用 `pushfile.ps1` 传（base64 + heredoc，
**每写一行必须清空串口回显**，否则 `Write()` 报 semaphore timeout）。

| 文件 | 用途 |
|---|---|
| `ispd.py` | `/dev/camera-isp` 客户端。基础：`pwr/reset/rd/wr/heap/import/map/mm/mw/mr/desc/fill/dump`；<br>复合（同一进程内完成 power+写+读，**测试必用这些**）：`cama/cainit/catest/cagold/cq2/cq3/cairq/cabad/casweep/csprobe/cssweep`；<br>诊断：`csum/cdump/cdiff/cadiff/iovachk/replay/vsstop/mon/sleep` |
| `pk.py` | `/dev/mem` 任意物理窗口读写：`pk.py <base> <len> [-a] [-w off=val ...]`（mmap 偏移自动按页对齐） |
| `vid.py` | V4L2 multi-planar 抓帧：`vid.py /dev/video0 info` / `grab N BA10 4080 3072` |
| `i2ct.py` | 裸 I2C：`rd BUS ADDR REG [LEN]` / `wr BUS ADDR REG VAL` / `scan BUS` |
| `golden_cama.bin` | 厂商 CAM_A 快照，8192×u32；`cadiff`/`cagold`/`cq2`/`cq3` 需要它先在设备的 `/tmp/golden_cama.bin` |
| `pushfile.ps1` | 串口传文件 |
| `run.ps1` | 串口执行命令（`-Login 1` 自动登录） |

### 常用命令

```sh
# 传感器出流（后台）——注意它会自己退出，下一轮前要重新拉起并确认存活
(python3 -u /tmp/vid.py /dev/video0 grab 12000 BA10 4080 3072 > /tmp/v.log 2>&1 &)

# 流存活门禁：INTER_ST 必须在涨，camsv 中断计数也必须在涨
python3 /tmp/ispd.py cdiff 1a030000 8000 1500

# CAM_A 一键测试（依次：出帧 -> 中断 -> golden 对齐 -> 窗口扫描）
python3 /tmp/ispd.py cama            # 最基本的 bring-up + IMGO + CQ
test -f /tmp/golden_cama.bin || echo 'need gc.b64 pushed to /tmp/golden_cama.bin'
python3 /tmp/ispd.py cairq           # 补中断使能（IRQ 217 应从 0 开始涨）
python3 /tmp/ispd.py cairq gold      # 中断 + golden 的 DMA/IMGO 段
python3 /tmp/ispd.py cadiff 200      # 与 golden 逐值对比（只看关系到 IMGO 的三段）
python3 /tmp/ispd.py cagold sweep    # golden DMA 段 + IMGO 窗口扫描
python3 /tmp/ispd.py cq2 111         # CQ 是否执行（magic 判据）
python3 /tmp/ispd.py cq3             # 11 种 CQ 形态全扫

# 读 CAMSYS 整窗 / 非零寄存器 / 动态寄存器
python3 /tmp/ispd.py csum
python3 /tmp/ispd.py cdump 1a000000 1000 3000   # larb13 / larb14
python3 /tmp/ispd.py cdiff 1a000000 10000 1500  # 整个 CAMSYS（含 SENINF mux / CSI-2）

# 物理地址直接读 CAMSV 窗口（/dev/mem）
python3 /tmp/pk.py 1a092000 1000

# CAMSV 寄存器（驱动自带 debugfs）
cat /sys/kernel/debug/mtk-camsv/regs

# 读传感器寄存器
python3 /tmp/i2ct.py rd 6 10 0340 2
```

---

## 8. 踩过的坑（复现时最容易再犯）

1. **`cam_dev->regs = base + 0x10`**（camsv）。按 `base+0` 算偏移会全错 0x10，
   曾据此得出"CAMSV DMA 没使能"的错误结论。
2. **`v4l2_format` 的 union 是 8 字节对齐**，pix 字段从偏移 **8** 开始，`num_planes` 在 188。
   按 4 算会读到垃圾（表现为 h=16512）。
3. **`/dev/video0` 是 multi-planar**（`V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE=9`），单平面 G_FMT 返回 EINVAL。
4. **QUERYBUF 之后必须 QBUF 再 STREAMON**；`open` 要用 `O_NONBLOCK` + `select`，否则 DQBUF 卡死。
5. **`ISP_mmap` 白名单是物理地址常量**；`ISP_CAMSYS_RAWA_CONFIG_BASE` 是 ioremap 句柄，不能直接比。
6. **编辑 `.dtsi` 时容易吃掉相邻节点头**（曾把 `cam2_legacy` 删掉，dtc 报 `Duplicate property name`）。
7. **CQ 环里不能用 0 填充**：全 0 描述符 = 往寄存器 0 写、从 IOVA 0 取值，CQ 跑飞会把设备硬挂重启。
   安全做法是整环先填满 END 描述符（`ctrl=0x06000000`）。
8. **统计 DMA 缓冲区非零字节前必须先清零**，且 CQ 环要放在与 IMGO 目标不重叠的偏移，
   否则统计到的是自己的填充值（曾误得 131080 字节的假结果）。
9. 设备 panic 重启后有概率抓不到日志（pstore 会被下次启动覆盖），且 `/tmp` 全清。
10. **`pushfile.ps1` 的 `-Dst` 就是“解码后的最终路径”**（脚本内部已执行 `base64 -d > $Dst`）。
    再额外 `base64 -d` 一次会双重解码得到垃圾 —— 这个坑踩过两次。
11. **`CTL_DMA_EN` 在 `0x0014`，不是 `0x0008`**。`0x0008` 是 `CTL_EN2`，往那里写 1 会把
    golden 的 `0x3a3ffd88` 破坏掉，而且真正的 DMA 使能位依旧是 0 —— 症状就是“TG 出帧、
    DMA 不动、无错误中断”。
12. **`TG_SEN_GRAB_PXL/LIN` 不写就等于不工作**：复位值是 `0x7fff0000`/`0x3fff0000` 哨兵，
    TG 永远凑不满一帧。
13. **不要用 `0x40AC` 判断 CQ 进度**。golden 里它本身就是常数 `0xa5`，而且我们曾把
    golden 的 `0x4000-0x40C0` 段写进去，把自己的写入当成“计数器在涨”的证据。
    正确判据：描述符写 magic 值到空闲寄存器再回读。
14. **`/dev/mem` 的 mmap 偏移必须页对齐**，非对齐会 `EINVAL`（`pk.py` 已自动处理）。
15. **CAM_A 与 CAMSV 的寄存器窗口不能当成同一个偏移体系**：CAMSV 是 `cam_dev->regs = base + 0x10`，
    而 ISP7.1 参考里的 TG 是 `0x700`、MT6833 的 CAM_A 是 `0x1F00` —— 不要混用表格。
16. **`CTL_DMA_EN` 写 golden 的 `0x000bf785` 会把没配过的引擎一起打开**：它同时使能
    IMGO(bit0)+RRZO(bit2)+AAO(bit8)+AAHO(bit9)。那三个带着垃圾寄存器上线会立刻报 `DMA_ERR`，
    看起来像“IMGO 出错了”，实际是**自己造出来的假象**。只测 IMGO 就写 `0x00000001`。
17. **外层页 `STATUSX` 读清零**：同一地址连续两次读，第二次就是 0。想累积事件不能用轮询。
18. **别拿中断速率当成功判据，更不要不设上限**：一次 222000/s 的 `IMGO_ERR` 风暴被
    “≥15/s”的判据判成了“TG 在喂数”，整轮扫描作废。上限写 1000/s。
19. **一个进程只能开一次 TG**：TG 一旦报错就锁住，TG off + cammux flush 清不掉，
    只能关 fd（掉 `ISP_POWER_CTRL` 引用计数）重来。每次条件用新进程。
20. **`1f10/1f18/1f2c` 下电不清、跨进程保持**，新进程不等于干净基线 —— A/B 前必须打印回读。
21. **IMGO 脏页统计会出现 1 页的假阳性**：同一条件连跑两次，第一次读到 1 个非零页
    （head 是 `4f004b004f004c`），第二次从头到尾 0 页、全零。
    ⇒ 必须看**脏页数的时间序列**（它应当逐帧增长），并重复一次；单次“非零”不能当帧。
22. **只回读外层页会得出完全错误的结论**：`CTL_DMA_EN` 和 IMGO 窗口在 `CTL_DB_EN` 置位时
    **不会进内层页**，外层回读却是对的。见 §6.7，本轮就是以这个方式推翻了好几个旧结论。
23. **`CTL_MISC` bit31 也是个未解之谜**：外层恒 `0x80000070`、内层 `0x00000070`，
    清 bit4 后内层也变 `0x80000060`。不要把它当有效位解读。
24. **`vid.py` 自己退出 → 整轮实验变成空测**（本轮就因为这个白跑了 4 次）。
    它死掉后 `INTER_ST` 冻在 `0x102`、`1f78/1f7c` 读 0、TG 什么都不做。
    每次跑前：`grep 1a092000.camsv /proc/interrupts`，隔 2 秒两次对比必须在上涌。
25. **在 `dma_heap` 缓冲上看到零星非零字节，先想“不是 IMGO 写的”**。✅ 已追查完：
    ① memset 后立刻回读确认全零；② 那几次非零全部发生在 TG 冻结（`inter=0x105`）的跑法里，
    DMA 不可能在搬像素；③ 用可靠配方跑 4 次，memset 后与结束时都是 0；
    ④ 产生过 3200 字节的那组配置重跑一次变 0，不复现。
    最可能的解释：IOVA 被重复分配（每次都是 `0xff000000`），而 `CTL_DMA_EN=0xbf785` 会把
    **AAO/AAHO/AFO 等统计引擎一并打开**，它们的窗口还是上一次残留的地址 —— 正好指向当前缓冲，
    于是丢了几 KB 统计块进来。所以它是别人的垃圾，不是 IMGO 的像素。
    ⇒ **判 IMGO 有没有出数据，只看 `0x4068`、`0x4828 DRS` 和 `INTER_ST`，不看字节统计。**

---

## 9. 设备侧当前状态（2026-12-05 本轮结束时）

这是**上一次测试遗留的非 golden 状态**，下次开工前先认清：

| 项 | 当前值 | 说明 |
|---|---|---|
| `CTL_DMA_EN(0x0014)` | `0x00000001` | 最后一次 IMGO-only run 留下的，**不是** golden `0x000bf785` |
| `CTL_MISC(0x0054)` 外层 / 内层 | `0x80000070` / `0x00000070` | bit31 只在外层，含义未知（§6.7） |
| IMGO 窗口 | `0x4820=0xf5800000 0x482c=0x00000a27 0x4830=0x00000000 0x4834=0x000013f0` | 本轮已确实送进内层页 |
| `INT_EN` 五组 | golden 值 | 已恢复 |
| TG | 关 | `1f3c` 冻结在 `0x105` |
| `1f10/1f18/1f2c` | Android 值 | `0x00008000 / 0x0ff00000 / 0x00000020` |
| `ovl`（display overlay IRQ） | 933 → 933 | 显示未被扰动 |
| 是否重启过 | 否 | 无 panic、无看门狗 |
