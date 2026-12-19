# 超广角 IMX355 bring-up — 状态与证据

最后更新：2026-12-11

本文记录第二颗后摄（超广角，IMX355 / Ofilm 模组）接进主线内核的过程。
主摄（S5KJN1）与 libcamera 软 ISP 的现状见 `HANDOFF-camera.md`，本文只写超广角。

**一句话状态**：电气与时钟全部打通、传感器确认进入 streaming，但 **MIPI 接收端一个包都没收到**。

---

## 1. 硬件画像

| 项目 | 值 | 来源 |
|---|---|---|
| 型号 | IMX355，模组 `imx355ofilm_mipi_raw` / `imx355sunny_mipi_raw` | `cust_evergo_camera.dtsi:320` |
| I2C | `&i2c4` = `i2c@11d22000`，7 位地址 `0x1a`（厂商表存 8 位 `0x34`） | 实测 probe |
| 供电 | `wl2866d_avdd2` (2.8V) + `wl2866d_dvdd2` (1.2V) + `mt6359_vcamio` (1.8V) | stock `reg_cam2b.txt` |
| 复位 | GPIO58，低有效 | 厂商 dtsi |
| MCLK | **`CLK_TOP_CAMTG3_SEL`** → CMMCLK2 = GPIO51（`PINMUX_GPIO51__FUNC_CMMCLK2`） | stock `clk_cam2b.txt` |
| lane | 4 data + 1 clock，link 2880 Mb/s（360 MHz link freq） | 传感器回读 |
| 输出模式 | 3280×2464 / 3264×2448，RAW10 | stock mux 尺寸 / 驱动模式表 |

### 1.1 MTK 的 camtg 编号是错位的

`camtg` → CMMCLK0(GPIO49)、`camtg2` → CMMCLK1(GPIO50)、**`camtg3` → CMMCLK2(GPIO51)**、
`camtg4` → CMMCLK3(GPIO52)、`camtg5` → CMMCLK4。

所以 dts 里写 `CLK_TOP_CAMTG2_SEL` 时 GPIO51 永远不会翻转。这是最早"两路 CSI 都没数据"的真因之一。
本次已在 `mt6833-xiaomi-evergo.dts` 改为 `CLK_TOP_CAMTG3_SEL`。

### 1.2 必须自己打开 CAMSYS 门控

顶层 mux（`camtg3_sel`）**只是选择器**，CMMCLK 焊盘后面还有两个 CAMSYS gate：
`CLK_CAM_M_CAMTG`、`CLK_CAM_M_SENINF`。`s5kjn1.c` 显式打开了它们，而上游 `imx355.c`
只做 `clk_prepare_enable(clk)`，于是 MCLK 不出、传感器收不到时钟、一个 MIPI 包都不会发
（I2C 不需要 MCLK，所以 probe 正常，症状极具迷惑性）。

修复：`imx355.c` 增加 `devm_clk_get_optional("camsys_camtg")` /
`"camsys_seninf"`，在 `power_on` 打开、`power_off` 关闭。

实测日志：

```
imx355 8-001a: power_on: xclk 24000000 Hz, gates ok(624000000 Hz)/ok(624000000 Hz)
```

（stock 上 `cam_m_camtg` 读到 546 MHz，我们是 624 MHz —— 父时钟选择不同，无影响。）

---

## 2. Stock MIUI 抓到的权威配置

工具链：`mt6833-port/dump/android-cam-dumps/`（adb root + `/dev/seninf` mmap）。
三种状态各抓一次：相机全关 / 主摄预览 / 0.6x 超广角预览。

| 项 | 主摄 S5KJN1 | **超广角 IMX355** |
|---|---|---|
| MCLK 时钟源 | `camtg_sel` | **`camtg3_sel`** |
| SENINF 实例（CSI2 块） | 2（`0x2a00`） | **4（`0x4a00`）** |
| TOP PHY 选择器 `0x60+4*port` | `0x0064=1`（port 1） | **`0x0068=1`（port 2）** |
| `0x0010` TOP mux | `0x03020202`（mux0←实例2） | **`0x03020104`（mux0←实例4）** |
| mux0 `0x0d20`/`0x0d30` | `0x0c000ff0` (3072×4080) | **`0x09a00cd0` (2464×3280)** |
| mux0 `0x0d28` | `0x01fd0000` | **`0x01990000`** |
| `0x0da4` mux0 帧像素 | `0x00bf4000` | **`0x007b5200`** |
| CSI2 `0x4a20/0x4a24` (DT/VC) | `0x002b0011`/`0x00300111` | **0（无 DT/VC 过滤）** |
| CAMMUX 使能 `0x0410` | `0xe021`（cammux0+cammux5） | `0xe001`（只 cammux0，走 CAM_A） |

`0x0da4 = 3280×2464` 说明 stock 上 mux0 确实收到了完整帧，所以上面这张表是可信的。

### 2.1 mux 窗口必须按相机配

这是我们踩过的真 bug：`0x0d20`/`0x0d30` 曾经对所有相机都写主摄的 4080×3072。
mux 靠它划分行/帧边界，窗口比实际帧大就会一直等永远不会来的像素 ⇒ 不出 VS/SOF ⇒ CAMSV 零中断。
现在 `mt6833_cams[]` 里带 `cammux_chk`（= `0x0d20`/`0x0d30`）和 `mux_win2`（= `0x0d28`），按端口取。

`0x0d30` 写入后回读恒为 0 —— 它是 **MUX_SIZE 状态寄存器**，由硬件回填，不能写。

---

## 3. 与 stock 的逐字对比结果

开流 200 ms 后 dump CSI2 实例 4 与 mux0，与 stock dump 对比：

| 寄存器 | stock cam2 | 我们 |
|---|---|---|
| `0x00/0x04/0x10/0x60..0x6c/0x80..0xb4/0xc0/0xe0/0xf8/0xfc` | — | **逐字相同** |
| `0x0ac8` CSI2 IRQ_STATUS | 有活动 | **0** |
| `0x0adc` CSI2 PACKET_CNT_STATUS | `0x09a209a2` | **0** |
| `0x0c8` | `0x00000324` | 0 |
| `0x0ad0/0x0ad4/0x0adc` | 运行期值（两次抓取不同） | 0 |

`0x0ac8` / `0x0adc` 的名字来自厂商 `imgsensor/src/common/v1_1/seninf.c` 的
`seninf_dump_reg()`：

```c
"seninf%d_csi2: SENINF%d_CSI2_EN(0x%x) ... IRQ_STATUS(0x%x) ... PACKET_CNT_STATUS(0x%x)\n",
        ... base[i] + 0x0A00, base[i] + 0x0AC8, base[i] + 0x0ADC);
```

两者都是 0 意味着**连 ECC/CRC 错误都没有**，即接收器完全没检测到 lane 活动。
所以问题不在 SENINF 配置（已与 stock 一致），而在物理链路或传感器本身。

### 3.1 完整差异：超广角出流时整个 SENINF 窗口只动了 21 个寄存器

把 `seninf_idle.bin` 与 `seninf_cam2b.bin` 在完整 0xa000 窗口做逐字 diff，只有 21 处不同：

```
00010  03020100 -> 03020104   TOP mux：mux0 <- 实例4            ✅ 已实现
00068  00000000 -> 00000001   TOP PHY 选择器 port 2             ✅ 已实现
00410  0000ffff -> 0000e001   CAMMUX 使能                       （我们写 0xe021 以接 CAMSV）
00504  00000000 -> 09a00cd0   cammux0 检查窗口                    —（CAM_A 用）
00508  00000000 -> 09a00cd0                                      —
00d00  00000000 -> 00000001   mux0 使能                          ✅
00d04  001f0200 -> 001f0208   mux0 SRC_SEL                       ✅
00d20  00000000 -> 09a00cd0   mux0 帧尺寸 2464<<16|3280           ✅
00d28  00000000 -> 01990000   mux0 第二尺寸                       ✅
00d30  00000000 -> 09a00cd0   MUX_SIZE（只读，硬件回填）           —
00d40  00000000 -> 00020002   （动态）                            —
00da4  00000000 -> 007b5200   mux0 帧像素计数（只读）              —
04200  00000000 -> 00000001   实例4 SENINF_CTRL bit0              ✅ 已写
04210  00000000 -> 00000001   实例4 CSI2_CTRL                     ✅ 已写
04a00  00000000 -> 0000000f   实例4 CSI2 lane 使能                ✅
04a10  00000006 -> 00000106   实例4 INT_EN                        ✅
04ac8  00000000 -> 00000324   CSI2_IRQ_STATUS（只读，累积位）       —
04ad0  00000000 -> 003d0000   运行期状态                           —
04ad4  00000000 -> 003d0001   运行期状态                           —
04adc  00000000 -> 09a209a2   PACKET_CNT_STATUS（只读）            —
04ae0  00000000 -> 00020000   （golden 表已覆盖）                  ✅
```

**除只读状态寄存器外，所有配置项我们都已复现。** 也就是说 SENINF/CSI2/CAMMUX 侧已经没有遗漏，
剩下的问题必然在 SENINF 窗口之外——即 CSI PHY 的模拟前端，或者传感器根本没发。

### 3.2 关键推断：厂商内核从不动 ANA 窗口
`drivers/misc/mediatek/imgsensor/src/common/v1_1/seninf.c` 里：

```c
preg->seninf.map_addr = SENINF_MAP_BASE_REG;   /* 0x1A004000, 长度 0xA000 */
preg->ana.map_addr    = SENINF_MAP_BASE_ANA;   /* 0x11C80000, 长度 0x10000 */
```

`ana` 窗口被 map 出来了，但**整个厂商内核里没有任何一处向它写入**。
stock Android 三颗相机都能出图 ⇒ **CSI PHY 的模拟前端是引导程序（LK）配好的**，
Linux 侧从来不碰。

这有两层含义：

1. 我们往 ANA 里写的 282 条 golden 值，来源只是 mainline 早期自己抓的一次快照，
   对超广角那一片很可能既不是必需、又会覆盖掉 LK 已经配好的正确状态。
2. 反过来也解释了为什么主摄"写错了也照样能用"——它的模拟前端本来就已经对了。

所以 b643 把超广角这一路改成 **完全不碰 ANA**（`mediatek,no-ana-init`），
让 LK 的状态原样生效，作为一次干净的对照实验。


---

## 4. 传感器侧：它认为自己在发

驱动打印（`imx355.c` 探针，`MODE_SELECT=1` 后 20 ms 回读）：

```
start_streaming: sel=1 fll=2615 llp=3672 lanes=3 inck=0x1800 ivtpck=5 sysdiv=1 mul=60 bitrate=2880 ret=0
```

| 字段 | 含义 | 判定 |
|---|---|---|
| `sel=1` | 0x0100 = 1 | 已进 streaming |
| `lanes=3` | 0x0114 = 3 | 4 lane |
| `inck=0x1800` | 0x0136 | 24 MHz |
| `mul=60` / `sysdiv=1` | 0x030e / 0x0303 | link = 24×60/(2×2) = 360 MHz |
| `bitrate=2880` | 0x0820 | 2880 Mb/s 总码率 |
| `fll=2615` / `llp=3672` | 0x0340 / 0x0342 | 帧长/行长达标 |

参数自洽，`link-frequencies = <360000000>` 也在 dts 里对上了（写 351 MHz 会
`no matching link frequencies`）。

---

## 5. PHY 窗口与致命操作

厂商 `imgsensor/src/mt6853/seninf_mt6833/seninf_cfg.h`：

```c
#define SENINF_MAP_BASE_ANA   0x11C80000
#define SENINF_MAP_LENGTH_ANA 0x10000
```

即所有 CSI PHY 的模拟前端都在同一个 64 KiB 窗口里，每路占 `0x2000`
（`CSIXB_OFFSET = 0x1000`：ANA A 在 `+0x0000`、ANA B 在 `+0x1000`）。
同族 MT6785 的 dts 印证：`csi0a@0x11c80000 / csi0b@0x11c81000 / csi1a@0x11c82000 / …`。

- 早先写的 `mipi_csi_rx2 @ 0x11c90000` **在窗口外一个字节**，整窗 golden 回放全部打到空气里。
- 两个 PHY 节点必须映射**重叠**区域（golden 表是整窗 282 条），所以
  `devm_platform_ioremap_resource()`（独占申请）会 `-EBUSY`，已改 `devm_ioremap()`。

### 5.1 ⚠ 读未上电 PHY 的寄存器会让整机静默挂死

`mtk_phy_update_field()` 是**读-改-写**。对没有上电的 slice 做这件事（例如为了"全试一遍"
而对 `+0x2000` / `+0x4000` 各跑一遍上电序列）会让 SoC 无 panic 重启，dmesg 没有任何线索。
同类现象：流式期间读 `/sys/kernel/debug/clk/clk_summary`、`mtk-seninf/dump`（一次 0xb000 字节，
覆盖 PHY 区）也会静默挂死。

**只写不读**（golden 回放的 `writel`）是安全的。所有诊断打印必须放在驱动内部、
且只读已上电窗口的寄存器。

---

## 6. 驱动改动清单

### `drivers/media/i2c/imx355.c`
- 新增可选时钟 `camsys_camtg` / `camsys_seninf`，`power_on` 打开、`power_off` 关闭。
- 新增调试打印：`power_on` 打印 xclk 与两个 gate 的实际频率；`start_streaming` 回读
  `0x0100 / 0x0340 / 0x0342 / 0x0114 / 0x0136 / 0x0301 / 0x0303 / 0x030e / 0x0820`。

### `drivers/media/platform/mediatek/isp/isp_30/seninf/mtk_seninf.c`
- `mt6833_cams[]`：按 DT 端口给出 `seninf_id` / `phy_port` / D-PHY dig / TOP mux / cammux 窗口。
  端口 0 = 主摄（实例 2，PHY port 1），端口 1 = 超广角（实例 4，PHY port 2）。
- 新增 `mtk_seninf_input_for_sink_pad()`。
  `seninf_init_state()` 的 routing 是写死的 1:1（`sink i ↔ source nb_inputs+i`），
  唯一接 CAMSV 的 source pad 4 永远对应 sink 0；超广角在 sink 1，于是
  `input->base` 为 NULL，`mtk_seninf_mt6833_start()` 在 `writel(1, ifb + 0x210)` 处
  NULL 解引用崩机。修复：绑定的 input 缺失时回退到唯一已绑定的那个。
  顺带说明为什么 `inputs[0].base` 会是 NULL：`fwnode_graph_get_endpoint_by_id()` 默认带
  `enabled_only`，主摄节点 `status = "disabled"` 时它的端点会被**跳过**，`inputs[0]` 从不初始化。
- mux 窗口按相机配置（见 §2.1）；超广角跳过 `0x4ad0/0x4ad4`（运行期状态，不能写）。
- 新增开流后探针：CSI2 `st/en/ctl/dgb`、`mux_pix`(`0x0da4`)、`mux_en`，以及 CSI2 与 mux0 全量 dump。

### dts
- `mt6833.dtsi`：`mipi_csi_rx2` 改为 `reg = <0 0x11c82000 0 0xe000>`；
  `seninf` `port@1` 用 `phys = <&mipi_csi_rx2>`；`port@0` 仍指向主摄。
- `mt6833-evergo-camera.dtsi`：`camera_pins_cam2_mclk_2ma`(GPIO51/CMMCLK2)、`camera_pins_cam2_rst_0/1`(GPIO58)。
- `mt6833-xiaomi-evergo.dts`：`imx355` 节点用 `CLK_TOP_CAMTG3_SEL` + CAMSYS gates、
  `link-frequencies = <360000000>`、`orientation = <1>`。

---

## 7. 仍未解决

1. **超广角 0 包**。SENINF/CSI2 配置已与 stock 逐字一致，传感器自报在流，但接收器毫无活动。
2. 已经排除的（每一顶都有实测依据）：
   - `b643` 完全不碰 ANA 窗口（`mediatek,no-ana-init`）→ 仍然 0 包 ⇒ ANA 写入不是病因。
   - `b644` 把 TOP PHY 端口使能修成 stock 值（`0x68 = 1`，回读确认）→ 仍然 0 包。
   - `b645`/`b646` **板级 MIPI lane 切换器**（GPIO43）两档电平都试过（`mipi_sel` 模块参数，
     同一次开机内 A/B）：`pin 43: 8-001a ... group GPIO43` 已确认被驱动接管，
     `sel=0` 与 `sel=1` 都是 0 包。
   - `b648` **TOP PHY 端口选择器改成 stock 的互斥语义**（`0x60..0x74` 先全清再只置一位，
     回读 `0x60=0 0x64=0 0x68=1 0x6c=0`，与 stock cam2 完全一致）→ 仍然 0 包；
     随后又把 `mipi_sel` 翻成 1 组合复测，依旧 0 包。
     这一条很关键：它说明**整个 SENINF 窗口（包括 0x60..0x74）现在与 stock 逐位一致**。
   - 时钟链全部已开（缓存计数，安全读取）：
     `camtg3_sel` 1/1、父 `univpll_192m_d8` 1/1、`cam_m_camtg` 2/2、`cam_m_seninf` 2/2，
     `camtg3_sel` 速率 24000000。
   - 引脚已经归属驱动：`pin 51 (GPIO51): 8-001a ... function func1 group GPIO51`。
   - 传感器：`MODE_SELECT=1`、4 lane、PLL 参数自洽（见 §4）。
3. 剩下的只能是硬件层面：
   - **MCLK 是否真的到达焊盘**（`clk_get_rate` 只说明时钟树配置；需要示波器/逻辑分析仪测 GPIO51）。
   - **MIPI 时钟/data lane 是否有波形**（同上）。
   - 传感器模块是否真的在输出（上游 IMX355 驱动的模式表与厂商 `imx355ofilm` 的不一定一致）。
4. 2026-12-11 收尾：`b655` 恢复主摄（`s5kjn1` okay、`imx355` disabled），超广角的全部
   驱动/DT 代码保留待用。下一步必须先做硬件测量：
   - 逻辑分析仪测 **GPIO51 (CMMCLK2)** 开流时是否有 24 MHz 方波；
   - 再测 MIPI clock lane 是否有 HS 突发；
   - 若都有，则怀疑模块的 lane 顺序与 PHY 固定映射不符（`data-lanes`/`clock-lanes`
     在 mt6833 路径上被忽略，主摄靠巧合匹配）。

### 7.1 整窗逐字对比的最终结果（b654 之后）

用驱动内探针把 **整个 SENINF 窗口 0x0000–0x9ffc（10240 个寄存器）**
倒出来，还原成二进制后与 `seninf_cam2b.bin` 逐字对比，只剩 **13 处差异**：

| 偏移 | stock | ours | 性质 |
|---|---|---|---|
| `0x00404` | `07060504` | `07060004` | 我们有意图地改：cammux5 ← mux0 |
| `0x00410` | `0000e001` | `0000e021` | 有意图地使能 cammux5 |
| `0x00420` | 0 | `002b0003` | cammux0 的 option（可去掉）|
| `0x00434` | 0 | `002b0003` | cammux5 的 VC0/RAW10 option |
| `0x00508` / `0x00554` | | | cammux0 窗口 vs cammux5 窗口 |
| `0x00d30` | `09a00cd0` | 0 | MUX_SIZE，只读（无帧所以 0）|
| `0x00d40` | `00020002` | 0 | 动态 |
| `0x00da4` | `007b5200` | 0 | mux 帧像素数，只读 |
| `0x04ac8/4ad0/4ad4/4adc` | | 0 | CSI2 运行期状态，只读 |

也就是说：**所有配置类寄存器现在与 stock 逐位一致**，剩下的全是「我们故意改的 CAMSV 路由」
和「因为没收到包所以为 0 的只读状态」。

在此之前还修掉了两处真实差异（都是靠这次全量 dump 才发现的）：

- **D-PHY digital 值**（`0x8100/0x8244/0x8300/0x8444`，在 0x8000/0x8800/0x9000/0x9800
  四个块里重复）在 stock 三种状态下完全相同，属于静态校准；我们之前一直是复位值。
  b654 已按 stock 写入。
- **golden 表污染主摄的 CSI2 接收器**：`mt6833_seninf_golden[]` 带着实例 2 的 CSI2 配置，
  跑超广角时把它也打开了。b654 加了按实例过滤。

即便如此，`0x0adc`（PACKET_CNT_STATUS）仍然恒 0 ⇒ **物理链路上没有任何电平活动**，
问题已不在 SoC 配置侧。

### 7.2 之后又排除掉的两条路（b655–b660）

**lane 排列（b655）**：把 PHY 的六根物理 lane 的时钟/数据模式、采样沿，以及 SENINF 的
`MIPI_RX_CON24_CSI0` 数据 lane 交换，全部做成运行时参数，一次刷机扫了 19 种组合
（6 种时钟位置 × 2 种 CKSEL，外加 7 种 data lane 排列）。**全部 `pkt=00000000`**。

顺带确认了两条反向证据：

- stock 三种状态（idle / 主摄出流 / 超广角出流）下 `0x0824` 与 `0x4824` **全是 0**；
- `mtk_seninf_input_setup_csi2_rx()`（真正按 DT `data-lanes` 编这个寄存器的函数）
  在 mt6833 路径上从未被调用，`data-lanes` 被完全忽略，
  主摄与超广角 DT 里写的都是 `<1 2 3 4>`。

**CSI PHY 模拟前端（b656–b660）**：这是目前唯一还没解释清楚的部分。

| 尝试 | 结果 |
|---|---|
| b656 `ana_dump` 倒出 `0x11c82000` 的 A/B 各 0x80 | 除 `ANA00` 外**每个寄存器都与 golden 表的 0x2xxx/0x3xxx 块逐位一致**，唯独 `A00 = B00 = 0`；主摄是 `0x00070010` |
| b657 `ana_init=1` 跑完整上电时序 | `A00` 只粘住 bit9/11，`BG_CORE_EN`/`BG_LPF_EN` **写不进去** |
| b658 把 `port->base` 改成窗口基址 `0x11c80000` | 静默重启（RMW 读未上电的 slice） |
| b660 同上但只做 golden 纯写回放（`ana_init=2`） | **整机卡死约 2 分钟**，不重启、无日志、`timeout` 杀不掉 |

由此得出两条硬结论：

1. **对未上电的 ANA slice，`writel` 和 `readl` 一样会把 SoC 卡死。**
   之前"纯写安全"只在 slice 已上电（主摄）时成立。
2. **超广角那片 PHY 从 Linux 侧无法上电。** 存在某个使能机制，但既不在 SENINF 窗口
   （已与 stock 逐位一致），也不在 LK 里。

### 7.3 LK 里没有 CSI PHY

`lk_a.img`（2 MB raw）逐常量扫描：

- `0x11C80000` 只出现 2 次（`0x8ca02` / `0x93226`），都在 **pinmux 描述符表**里；
- `0x11C81000`…`0x11C84000`、`0x1A004000`（SENINF 基址）**一次都没有**；
- MIPI 相关字符串全部是 DSI（`mipi_tx_config@11e50000`），**没有 CSI RX PHY 驱动**；
- 从 LK 内嵌的 DTB（FDT magic `@0x15a010`，size `0x29785`）里，相机相关的节点只有
  `seninf1..6@1a004000..1a009000`、`seninf_top@1a004000`、`kd_camera_hw1`（imgsensor）。

⇒ **「LK 传入 ANA 地址」不存在。** ANA 地址只来自厂商内核硬编码的
`SENINF_MAP_BASE_ANA = 0x11C80000` / `LENGTH = 0x10000`（一整个 64 KiB 窗口）。

### 7.4 golden 表的块分布（推断 PHY 布局）

282 条、最大偏移 `0xb134`，按 0x1000 块统计：

| 块 | 条数 | 块 | 条数 |
|---|---|---|---|
| `0x0000` | 11 | `0x6000` | 52 |
| `0x1000` | 11 | `0x7000` | 17 |
| `0x2000` | 49 | `0x8000` | 11 |
| `0x3000` | 17 | `0x9000` | 11 |
| `0x4000` | 19 | `0xa000` | 49 |
| `0x5000` | 18 | `0xb000` | 17 |

六个 A/B 对、0x2000 步进，正好对应 TOP 的六个端口选择器 `0x60..0x74`。
主摄之所以能工作，很可能**完全靠整窗 golden 回放**（一次覆盖所有 PHY），
`power_on_base()` 往 `base+0x0000` 写的那一点点其实无关紧要。

### 7.5 运行时调试开关一览

都在 `/sys/module/phy_mtk_mipi_csi_0_5/parameters/`（除最后一项在 `mtk_seninf`），
**默认全部关闭**，因此对日常使用没有影响：

| 参数 | 默认 | 作用 |
|---|---|---|
| `phy_lanes` | `DDCDDD` | 六根物理 lane 的 C/D 模式 |
| `phy_cksel` | `0x3f` | 每根 lane 的 `*_CKSEL` |
| `ana_init` | `-1` | `-1` 跟随 DT、`0` 跳过、`1` 完整上电时序、`2` 只做 golden 纯写 |
| `ana_dump` | `0` | 倒出本端口 ANA 的 A/B 各 0x80 |
| `ana_force` | 关 | 直接写 A/B 的 `ANA00` |
| `ana_probe` / `ana_probe_wr` | 关 | 对任意绝对基址读 / 写试 |
| `ana_sweep` | `0` | **只读**扫 8 个 slice 的 `ANA00`，读前先打印地址 |
| `mt6833_lane_mux` (`mtk_seninf`) | 关 | 覆盖 `MIPI_RX_CON24_CSI0` |

### 7.6 下一步只能是硬件

~~软件侧已经穷尽。要往下走必须先回答「传感器到底有没有在发」：~~

**2026-12-12 已解决，不需要硬件测量。** 根因是 **CSI PHY 地址错了**：

- 三个 PHY 以 **0x4000 步进**排布：前摄 `0x11c80000`、主摄 `0x11c84000`、
  **超广角 `0x11c88000`**（不是此前假设的 0x2000 步进）。
- 证据：在 stock MIUI 上开三个相机分别 dump 了整窗 ANA（`dump_ana` 工具，
  复用厂商 `/dev/seninf` 的 mmap）。每个相机的 PHY 块在其出流时 ANA00 变为
  `0x00074713`，其余为 `0x00074710`——"活跃签名"跟着相机走，直接标出地址。
- 我们一直把超广角映到 `0x11c82000`：那不是 PHY，读是 0、写被丢。
  主摄能工作纯属 golden 整窗回放覆盖了它真正的块 `0x4000`。

**b665 修复**（已实测通过）：
- `mipi_csi_rx2` reg → `0x11c88000`（0x4000），加 `mediatek,uw-phy`
- PHY 驱动新增 `mt6833_uw_phy_golden[]`（106 条 = stock 出流时该块的完整快照），
  按 `uw_phy` 标志在 power_on 时回放

实测（b665）：`ana golden done: A00=00074713`，`csi2 inst4: irqst=00000324
pkt=026a0067`，gst 90 帧 1.4 s 收完 `rc=0`。**超广角出图。**

b666 恢复主摄配置（超广角修复保留在树里，DT 一行切换）。

### 7.7 剩余工作
1. **共存**：SENINF routing 仍硬编码 sink 0 → 主摄；要让两摄同开，需按
   §9 方案 C 实施（cammux 分派、路由按端口）。
2. **前摄 OV16A1Q**：PHY = `0x11c80000`（已确认），按 `CAMERA-FRONT.md` 移植驱动。
3. 主摄的 PHY 映射其实也该从 `0x11c80000` 改成 `0x11c84000`（现在靠整窗回放
   兜底），一并做能同时解放前摄的 `0x11c80000`。

---

## 8. 调试环境备忘

- 设备 `ssh root@169.254.42.1`；`/root/capfps W H N` 直连 libcamera 测帧率。
- 掉电也能保留的内核日志：`/root/klogd.sh` 每秒 `dmesg -c >> /root/klog.txt` 并 `sync`。
  刷机后要重新部署这个脚本。
- **不要**在用户态读 `clk_summary` / `mtk-seninf/dump`，见 §5.1。
- 停 pipewire 必须连 `pipewire.socket` 一起 mask，否则 socket 激活会重新占用 `/dev/video0`。

---

## 9. 多种模式 / 多相机共存方案

"共存"有两个层次，需要分开设计：

* **同传感器多模式**（4080×3072、1920×1080…）：已经实现，见 `HANDOFF-camera.md`
  （`S5KJN1_NUM_MODES`、libcamera 的模式枚举、SPA 白名单）。
* **两颗后摄共存**：目前做不到，本节给方案。

### 9.1 现状为什么只能二选一

| 环节 | 现状 | 后果 |
|---|---|---|
| SENINF routing | `seninf_init_state()` 写死 1:1：`sink i ↔ source nb_inputs+i`（4 in / 4 out，源 pad 4…7） | 源 pad 4 永远绑 sink 0 |
| 媒体链路 | 只有 `seninf port@4` → `camsv@1a092000` | 只有一个 `/dev/video*` |
| CAMSV 实例 | dtsi 里只有 `camsv3@1a092000`（IRQ 327） | 同时只能跑一颗 |
| MUX | 所有相机都用 **mux0**（stock 也是如此），窗口/TOP mux 是 mux0 的寄存器 | mux0 是共享资源，切换即重编程 |
| CAMMUX | `MT6833_CAMSV_CAMMUX = 5` 是常量 | 只驱动 cammux5 |
| TOP mux | `writel(cam->top_mux, 0x0010)` 整字覆盖 | 后启动的相机会踩掉前一颗的字节 |
| mux1 清零 | `if (!mt6833_pdaf_mux) writel(0, 0x1d00)` | 启动 mux0 时会把 mux1 关掉 |

另外 `mtk_seninf_input_for_sink_pad()` 的回退逻辑是"唯一已绑定的 input"，
两颗都绑上之后它会永远选主摄——这条必须随方案一起改。

### 9.2 三个可选方案

| | 方案 | 工作量 | 用户态可见 | 能同时出流 |
|---|---|---|---|---|
| A | DT 二选一（**现状**） | 0 | 1 颗 | 否 |
| B | 单 CAMSV + 运行时切换 | 小（~60 行） | 1 颗（`/dev/video0` 复用） | 否 |
| C | 双 CAMSV 并行（**推荐**） | 中（DT + 常量参数化） | **2 颗** | 是（受限） |

**B** 的做法：`seninf_set_fmt()` 记住最后一次被配置的 sink pad，`seninf_s_stream()` 用它选 input
（替换"唯一已绑定"回退），启动时按该相机的 `mt6833_cams[]` 重编程 mux0 窗口与 TOP mux。
用户态只有一颗相机可选，靠我们选 DT 决定显示哪颗——**只适合"能用就行"**。

**C** 的做法（推荐）：让两颗各占一个 CAMSV，各自独立出 `/dev/video*`，libcamera 能同时枚举到
两个 camera，应用可以随意切换（和真机行为一致）。

### 9.3 方案 C 的实施清单

**DT（`mt6833.dtsi` + 板级 dts）**

1. 新增第二实例（厂商 `mt6833.dts` 给出中断号，线性递增）：

   ```dts
   camsv4: camsv@1a093000 {
           compatible = "mediatek,mt6833-camsv";
           reg = <0 0x1a093000 0 0x1000>;
           interrupts = <GIC_SPI 328 IRQ_TYPE_LEVEL_HIGH>;   /* camsv4 */
           /* clocks / clock-names / mediatek,camsys / power-domains 与 camsv3 相同 */
           iommus = <&iommu 0x200>;        /* 先照抄，若有 IOMMU fault 再查 larb14 端口 */
           status = "okay";
           ports { port@0 { reg = <0>; camsv4_in: endpoint {
                   remote-endpoint = <&seninf_out5>; }; }; };
   };
   ```

2. `seninf` 增加源端口端点（`port@5` 现在是空壳）：

   ```dts
   port@5 { reg = <5>; seninf_out5: endpoint { remote-endpoint = <&camsv4_in>; }; };
   ```

3. 主摄/超广角节点同时 `status = "okay"`。

**驱动（`mtk_seninf.c`）**

| # | 改动 | 原因 |
|---|---|---|
| 1 | `mt6833_cams[]` 增加 `u32 cammux`（主摄 5、超广角 6）；`k` 由常量改为 `cam->cammux` | 每个 CAMSV 在交叉开关里的编号不同。stock 证据：关掉 `0x0410` bit5 后 `1a092000.camsv` 中断停止 ⇒ cammux 序号 = CAMSV 实例序号 |
| 2 | CAMMUX 选源改为按 nibble 读改写：`0x0400 + 4*(k/4)` 的第 `k%4` 个字节 ← `mux_id` | 现在整字写 `0x07060004`，会顺手清掉 cammux6/7 |
| 3 | `0x0410` 使能改为读改写 `|= BIT(0) \| BIT(k)` | 现在整字写 `0xe021`，会清掉别的 cammux 使能 |
| 4 | TOP mux 改为按字节读改写：`0x0010` 的第 `mux_id` 字节 ← `cam->seninf_id` | 现在整字覆盖，后启动的相机会踩掉前一颗 |
| 5 | 删掉 `writel(0, 0x1d00)` 的 mux1 清零 | 启动 mux0 时会关掉 mux1 |
| 6 | `mtk_seninf_input_for_sink_pad()` 的回退只在"恰好一个已绑定"时生效；两个都绑定时严格按 routing 走 | 否则永远选主摄 |
| 7 | `mt6833_seninf_golden[]` 里带 `0x064 = 1`（PHY port 1 使能）——两颗都要使能时这是对的；但若只想开一颗，应把这条从 golden 表里摘出去，改为按 `cam->phy_port` 显式写 1 | 见 §3.2 的 0x202 bug |

**CAMSV 驱动**：`mtk_camsv.c` 里没有 cammux/larb 硬编码（已经查过），加节点即可用。

**libcamera / SPA**：不需要改——两个 `/dev/video*` 会自然暴露成两个 camera。
每个相机的 `sizes` 仍由各自 sensor 的模式表决定。

### 9.4 已知风险

* **两路共用 mux0 还是各用 mux1**：stock 两颗后摄都用 mux0（TOP mux 一次只指一颗），
  说明厂商是分时复用的。若 CAMSV 走 mux1，TOP mux 的第 1 字节要指向超广角的 SENINF 实例
  （4），而 mux1 的窗口寄存器（`0x1d00/0x1d04/0x1d20/0x1d28/0x1d30`）也要按 2464×3280 配，
  且 `0x1d04` 的 SRC_SEL 要试 8 还是 9（stock 的 mux1 用的是 9，那是给 VC1/PDAF 用的）。
* **IOMMU 端口**：`camsv4` 的 `iommus` 端口号未经验证，先用 `0x200` 试。
* **带宽/功耗**：两路 RAW10 @ 3280×2464 同时进内存不现实（CAMSV 是 1 字节/像素的
  bypass 通路，约 8 MB/帧 ×2）。真要并行，建议把超广角限制在低分辨率模式。

### 9.5 建议顺序

1. **先把超广角单独跑通**（当前卡点，见 §7）。
2. 再做方案 C 的 DT 与 §9.3 表里 1–5 项（都是机械改动，可一次提交）。
3. 用 `capfps` 分别验证两个 `/dev/video*` 独立出流，再验证同时开流。
4. 最后处理 §9.4 的 mux1 SRC_SEL 与 IOMMU 端口。

### 9.6 实施状态（b667 起，b677 三摄全部验证通过）

§9.3 的**驱动侧全部条目（2–7）**已完成，外加前摄 OV16A1Q 支持，三颗相机
**分时复用**同一个 `camsv3`：

| # | 状态 | 说明 |
|---|---|---|
| 1 | ⏳ 未做 | `cammux` 仍取常量 `MT6833_CAMSV_CAMMUX = 5`。单 CAMSV 分时模式下三颗都用 cammux5，不需要它；做双 CAMSV（camsv4）时再补字段并把 `k` 参数化 |
| 2 | ✅ | CAMMUX 选源按**字节**读改写：4 个 cammux/字，字索引 `k/4`、字节索引 `k%4`（cammux5 → `0x0404` 字节 1） |
| 3 | ✅ | `0x0410` 使能改为读改写 `|= BIT(0) \| BIT(k)` |
| 4 | ✅ | TOP mux `0x0010` 改为按字节读改写：第 `mux_id` 字节 ← `cam->seninf_id` |
| 5 | ✅ | 删掉 `writel(0, 0x1d00)` 的 mux1 清零 |
| 6 | ✅ | `mtk_seninf_input_for_sink_pad()` 回退只在"恰好一个已绑定"时生效 |
| 7 | ✅ | golden 表摘除 `{0x064, 1}`，PHY port 使能已由 `0x60+4*port` 全组清-单点置逻辑覆盖 |

额外的共存关键改动（比 §9.3 更进一步）：

* **`mtk_seninf_linked_input()`**：开流时扫描 SENINF 实体的媒体链路，选"传感器侧
  link 被使能"的那个 sink。libcamera 的 simple pipeline 只使能当前相机的链路，
  这是三颗相机都在 DTS 里 `okay` 之后唯一可靠的选路依据（routing 表是静态 1:1）。
* **`priv->stream_input`**：开流时记录实际选中的 input，关流时按记录关——
  关流时 libcamera 可能已先把 link 拆掉，靠 link 再找一次会关错相机。
* **前摄** `mt6833_cams[2]`：`seninf_id=0, phy_port=0`，phy_dig/phy_8430 暂抄主摄
  （没有 stock 的 front SENINF dump 可对齐），`skip_csi2_opt=true`，
  窗口按 2304×1728 配 `0x06c00900`。详见 `CAMERA-FRONT.md`。
* **PHY 驱动三路化**：`mediatek,mt6833-phy-port`（0 前 / 1 主 / 2 超广）选择
  各自从 stock dump 提取的 per-port ANA 表；主摄从"0x11c80000 整窗回放"迁移到
  自己的 0x11c84000 块，把窗口基址让给前摄（`mipi_csi_rx3`）。

验证时按顺序：主摄回归 → 超广角 → 前摄，三颗各自单独开流后再试交替开流。

### 9.7 b677 三摄实测（全部通过）

| 相机 | mbus（setup） | 通路 | 结果 |
|---|---|---|---|
| 主摄 s5kjn1 | 0x3002 (SGBRG8) | PAK=0x48 | 30 帧/1.59s |
| 超广 imx355 | 0x3014 (SRGGB8) | PAK=0x48 | 30 帧/1.28s |
| 前摄 ov16a1q | 0x3001 (SBGGR8) | PAK=0x48 | 30 帧/0.72s |

* 8 轮三摄轮流开/关压测零断言、零 Oops。
* 超广 3264x2448 连续流 **20 分钟**（b677）：零断言、零 sequence 错误、
  无 irq storm / Oops / panic，csirq 持续增长，设备 uptime 连续 —— DMA 16 字节
  对齐与停流守卫两处修复均通过长稳验收。
* 超广从 b667 起的 10-bit 通路（PAK=0x6，RAW10<<6）在 b676 暴露 soft-ISP
  `yHistogram[64]` OOB 断言；b677 把 `imx355` 改声明 8-bit 码型后统一到
  PAK=0x48 通路。
* 停流竞态修复见 `CAMERA-FRONT.md` §3（IRQ 守卫清状态，不清会整机硬死）。

## 10. 运行时 lane 实验开关（b655）

软件配置已经与 stock 逐位一致（§7.1），剩下的唯一怀疑是 **物理 lane 排布**：
哪根线是时钟、哪根线对应逻辑 data lane 0..3。为了不靠反复刷机去试，b655 把它们
做成了运行时参数 —— 一次刷机，之后所有排列都能在设备上试完。

### 10.1 `phy_lanes` / `phy_cksel`：哪根物理线是时钟

文件：`drivers/phy/mediatek/phy-mtk-mipi-csi-0-5.c`
路径：`/sys/module/phy_mtk_mipi_csi_0_5/parameters/`

```
phy_lanes = CSIXA_L0 CSIXA_L1 CSIXA_L2 CSIXB_L0 CSIXB_L1 CSIXB_L2
            'D' 数据 lane   'C' 时钟 lane   '-' 不动
phy_cksel = 每根 lane 的 *_CKSEL 位图，bit0 = CSIXA_L0 … bit5 = CSIXB_L2
```

默认 `DDCDDD` / `0x3f`，与原来写死的取值 **逐位等价**。

- 六个 lane 的模式位（`*_CKMODE_EN`）和采样沿位（`*_CKSEL`）都在
  `MIPI_RX_ANA00_CSIXA`（A 半边）+ 同寄存器的 +0x1000（B 半边）里。
- 上游一直把 **CSIXA_L2** 当时钟，其余当数据线。
- 带 `mediatek,no-ana-init` 的端口（超广角）默认整个 ANA 都不碰；但只要
  `phy_lanes` / `phy_cksel` 任一项被改成非默认值，`power_on` 就会 **只做 lane 这一部分**
  的读改写并打印 `lane override: ...`，golden 表依然不回放。
- 参数在每次开流时生效，所以改完直接重开流即可，不用重载驱动。

### 10.2 `mt6833_lane_mux`：逻辑 data lane 换线

文件：`drivers/media/platform/mediatek/isp/isp_30/seninf/mtk_seninf.c`
路径：`/sys/module/mtk_seninf/parameters/mt6833_lane_mux`

`MIPI_RX_CON24_CSI0`（实例窗口内 0x0824）的四个 nibble 选择逻辑 data lane 0..3
分别接哪根物理 lane：

```
bit 25:24 -> LN0 mux      bit 29:28 -> LN2 mux
bit 27:26 -> LN1 mux      bit 31:30 -> LN3 mux
```

默认 `0xffffffff` = 不碰。

> ⚠ 需要说清楚：这个寄存器在 **stock 的三种状态（idle / 主摄出流 / 超广角出流）
> 全部是 0**，所以硬件是用复位值工作的，这个开关大概率不是解法。
>
> 它之所以存在，是因为 `mtk_seninf_input_setup_csi2_rx()`（真正按 DT 的
> `data-lanes` 编这个寄存器的函数）在 MT6833 路径上 **从来没有被调用过** ——
> `mtk_seninf_start()` 先 early-return 进了 `mtk_seninf_mt6833_start()`。
> 也就是说 DT 里的 `data-lanes` 目前完全被忽略，主摄写的是 `<1 2 3 4>`，
> 超广角也是 `<1 2 3 4>`，两颗一模一样 —— 这是个 **反向证据**：
> lane 顺序不太可能是原因。

### 10.3 一次性扫完

`mt6833-port/dump/lanesweep.sh` 会把 6 种时钟 lane 位置 × 2 种 CKSEL 以及 7 种
data lane 排列依次跑一遍，每次开流 8 帧，用驱动自己在开流 200 ms 后打印的
`csi2 inst4: ... pkt=xxxxxxxx` 判断链路是否活：

```
scp mt6833-port/dump/lanesweep.sh root@169.254.42.1:/root/
ssh root@169.254.42.1 'sh /root/lanesweep.sh'
# 结果在设备上的 /root/lanesweep.txt
```

`pkt=00000000` 全程不变 ⇒ 物理链路仍然没有信号，此时只剩硬件测量（§7 第 4 条）。


