# 前摄 OV16A1Q 调通记录（evergo）

b667 起，前摄（cam1）进入主内核的 mainline V4L2 通路：
`ov16a1q -> seninf -> camsv3 -> /dev/video0`（与两颗后摄分时复用）。

## 1. 电气/厂商事实（来自 kernel_xiaomi_mt6833）

| 项 | 值 | 来源 |
|---|---|---|
| 传感器 | OV16A1Q：OFILM chip id `0x1641` / QTECH `0x1642` | `kd_imgsensor.h`、`imgsensor_hw_register_info.c` |
| I2C | `i2c4`，8 位写地址 `0x20` ⇒ DT reg = 7 位 `0x10` | `.i2c_addr_table = {0x20, 0xff}`、`.i2c_write_id = 0x20` |
| MCLK | **CMMCLK3**（GPIO52），时钟源 **camtg4**（"编号偏移 1"规律：camtg→CMMCLK0…camtg4→CMMCLK3） | `cust_evergo_camera.dtsi camera_pins_cam1_mclk_*` |
| reset | GPIO60，低有效 | `camera_pins_cam1_rst_*` |
| 电源 | DOVDD 1.8V / DVDD 1.2V / AVDD 2.8V；与超广角**共用** WL2866D LDO2 轨 | `imgsensor_pwr_seq.c` + 板级注释 |
| 上电顺序 | RST low → DOVDD → DVDD → AVDD → MCLK → RST high | `imgsensor_pwr_seq.c` |
| chip id 寄存器 | `0x300B << 8 | 0x300C` | `return_sensor_id()` |
| 尺寸 | 全阵列 4656×3496；preview 2×2 binning 到 **2304×1728@30** | `imgsensor_info` / winsize |
| 时序 | HTS 900（单位 8 像素，真实 7200）、VTS 3704 | `imgsensor_info.pre` |
| 曝光 | 20 bit：`0x3500/01/02`，min 8 | `set_shutter()` |
| 增益 | `0x3508/09`，寄存器值 = gain×4（BASEGAIN=0x40，gain 64..1024，寄存器钳位 256..3968） | `gain2reg()` |
| VTS/HTS | `0x380e/0x380f`、`0x380c/0x380d` | `set_dummy()` |
| stream on/off | `0x0100` = 1 / 0 | `open/close` |
| 表 | init 553 项、preview 95 项（cap/normal_video/slim/custom2 同 preview） | `ov16a1qofilmmipiraw_Sensor.h` |
| MIPI | 4 lane，RAW_B（首像素 B → SBGGR10） | `imgsensor_info` |

> 早期计划（对照实验）里"前摄=PHY 端口 3 / 0x11c86000 / TOP 选择器 0x70"的
> 猜测已由 stock ANA dump 推翻：前摄是 **端口 0 @ 0x11c80000**，TOP 选择器
> `0x60`，SENINF 实例 0（`1a004000` 基址 + 0x0000）。

## 2. 主内核改动（b667）

* **`drivers/media/i2c/ov16a1q.c`（新）**：精简 bring-up 驱动，建模自 `imx355.c`。
  电源域 + CAMSYS 门控时钟；init 表在 power_on 写、preview 表在
  start_streaming 写；曝光/增益/VBLANK 控件；chip id 两种都接受。
  link-frequencies 暂用 378000000（mipi_pixel_rate 302.4M × 10bpp / 4 lane），
  本通路无消费者，仅元数据。
* **PHY（`phy-mtk-mipi-csi-0-5.c`）**：`mediatek,mt6833-phy-port` 三路化；
  新增 `mt6833_front_phy_golden[]`（109 项）与 `mt6833_main_phy_golden[]`
  （106 项），分别从 `ana_stock_front.bin[0x0000..0x3fff]` 与
  `ana_stock_cam0.bin[0x4000..0x7fff]` 的非零 dword 提取。
* **DTS**：
  * `mipi_csi_rx3: phy@11c80000`（前摄，port 0）；主摄 `mipi_csi_rx` 挪到
    0x11c84000（port 1）并把整窗基址让给前摄；超广角保持 0x11c88000。
  * seninf `port@2` 接 `&mipi_csi_rx3`，endpoint 远端 `&ov16a1q_out`。
  * 板级 `&i2c4` 加 `ov16a1q: camera@10`（7 位地址 = 厂商 8 位 0x20 右移一位）：`orientation = <2>`（FRONT）、
    `camera_pins_cam1_mclk_2ma / camera_pins_cam1_rst_1`（新加到
    `mt6833-evergo-camera.dtsi`）、CMMCLK3→camtg4 时钟链。
* **SENINF**：`mt6833_cams[2]` = 前摄（`seninf_id=0, phy_port=0`）；
  开流选路走 `mtk_seninf_linked_input()`（见 CAMERA-ULTRAWIDE.md §9.6）。

## 3. 已用 stock dump 对齐 / 剩余风险

`seninf_cam1.bin`（前摄预览时抓的 40 KB SENINF 窗）其实一直在
`mt6833-port/dump/android-cam-dumps/` 里，b667 已按它修正 `mt6833_cams[2]`：

* **PHY dig 与主摄完全一致**：`0x9400=0x280`、`0x9c00=0x280`、`0x8430=0x315`、
  `0x8c40=1` ⇒ 早期"抄主摄"的猜测被证实。
* **mux 窗口**：`0x0d20=0x06c00900`（1728<<16|2304）、**`0x0d28=0`**、
  **`0x0d30=0x011f0000`**（第三窗口不再是 cammux_chk，驱动为此加了 `mux_win3` 字段）。
* **TOP mux**：stock 前摄 `0x0010=0`；我们写 `0x03020200`（mux1/2 指向未开流的实例 2，
  无害）。
* **CSI2 DT/VC**：`0x0ad0/0x0ad4` 是包状态（两次抓取不同），与实例 4 同理
  `skip_csi2_opt=true` ✓。

### 8-bit 通路（b674，实测决定性）

* b673 的 sample probe 实测：前摄 10-bit 通路（mbus SBGGR10、PAK=0x6）输出的
  16 位样本是 **RAW10 左移 6 位**（0x1000/0x1040/0x0fc0 ⇒ >>6 = 64/65/63）。
  软 ISP 的 10-bit 统计按低 10 位解析 → `SwStatsCpu::statsBGGR10Line0` 直方图
  OOB（`std::array<u32,64>` 断言）→ gst 每开必崩。
* 主摄/超广从不踩雷：**s5kjn1 只声明 8-bit mbus codes**，libcamera 一直协商
  8-bit 字节通路（`mbus=0x3002`、PAK=0x48、1 字节/像素，样本=双 8 位对
  `1413 1313…`）。
* **b674 解法**：`ov16a1q` 同样只声明 `MEDIA_BUS_FMT_SBGGR8_1X8`，走主摄同款
  8-bit 通路（RAW10 取高 8 位，图像质量与主摄一致）。

### CAMSV 停流竞态（b673 引入守卫，b675/b676 定稿）

* 前摄测试导致内核 480s 处 UAF 式崩溃（`osq_lock`/`queued_spin_lock` Oops ×2 +
  "Attempted to kill init" panic）：TG 关断后引擎仍排空在途帧的 16 字节猝发尾巴，
  而 gst abort → fd 关闭 → vb2 立即释放缓冲页，DMA 尾巴写进已释放页。
* b673 的 IRQ 入口 `!streaming` 守卫**只返回不清状态** → 中断线持续拉高 →
  处理器无限重入中断 → **整机硬死**（b674 实测：前摄第一个流关闭后桌面卡死、
  SSH 断连、无 panic 无日志）。
* **b676 定稿**：守卫内回写清 `CAMSV_INT_STATUS` 后返回（不碰缓冲区链表，
  杜绝 UAF；也不屏蔽 `INT_EN`——b675 曾屏蔽，结果被流启动窗口
  （VF 已使能、`streaming` 未置位）的早到 VSYNC 误触发，整流零中断）。
* 其余三道防御保留：① 每缓冲 +4KB 尾留白（`sizeimage += SZ_4K`）；
  ② 前摄 `orientation = <0>`（FRONT）。
* 厂商树（evergo）无 CAMSV 驱动可抄；ISP7.1 参考（mt6895）`immediate_stream_off()`
  的"先断源（vf_en/CQ/IRQ）再拆缓冲"与上述做法同构。

### UW 的 8-bit 切换（b677）

* b676 实测：超广（imx355 原声明 10-bit 码型）踩了与 b672 前摄完全相同的
  `statsBGGR10Line0` 直方图断言——CAMSV 10-bit 通路输出 RAW10<<6，软 ISP
  10-bit 统计按低 10 位解析 → OOB。
* b677：`imx355` 四种翻转组合全部改声明 8-bit（`SRGGB8/SGRBG8/SGBRG8/
  SBGGR8`），默认码 `SRGGB8_1X8 (0x3014)`，与主摄同一条 PAK=0x48 通路。

## 4. 验证（b677 全部通过）

```sh
# 设备：
ssh root@169.254.42.1
systemctl --user -M evergo@.host mask --runtime --now wireplumber.service pipewire.service pipewire.socket
fuser -k /dev/video0
gst-launch-1.0 libcamerasrc camera-name="/base/soc/i2c@11d22000/camera@10" ! video/x-raw ! fakesink
```

b677 实测结果：

| 相机 | camera-name | setup mbus | 结果 |
|---|---|---|---|
| 主摄 | `/base/soc/i2c@11d21000/camera@10` | 0x3002 (SGBRG8) | 30 帧/1.59s，无断言 |
| 超广 | `/base/soc/i2c@11d22000/camera@1a` | 0x3014 (SRGGB8) | 30 帧/1.28s，无断言 |
| 前摄 | `/base/soc/i2c@11d22000/camera@10` | 0x3001 (SBGGR8) | 30 帧/0.72s，无冻结 |

* 8 轮三摄轮流开/关压测：零断言、零 Oops、`uptime` 连续。
* 另注：`mtk-iommu ... iova=0x12 ... larb=0 port=6` 写故障在相机工作之前就
  已存在（panfrost/EGL 去马赛克负载下出现，主摄负载最重时 20 次/次），
  与 CAMSV 无关，按既有问题处理。


桌面（libcamera）确认前摄被枚举（Location=Front）后可用 `libcamerasrc` 预览；
pipewire/Snapshot 的前摄朝向由 `orientation = <0>` 决定。

