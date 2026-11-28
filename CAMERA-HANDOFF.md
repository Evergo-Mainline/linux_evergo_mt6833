# MT6833 (evergo) camera: hand-off notes

Status as of 2026-11-22, branch `evergo-mainline-dbg`.

This document is the entry point for anyone taking over the camera work on
this device. Everything here was measured on real hardware (Redmi Note 11T 5G,
MT6833P, "evergo"), not inferred from vendor source. The long-form bring-up
log with the full reasoning lives in
`Documentation/driver-api/media/mediatek-mt6833-camera.rst`; this file is the
short version plus the operational details (build, test, debugfs) that the
log does not spell out.

**Read the "Landmine" section before you change anything under
`drivers/media/platform/mediatek/`.** Camera changes on this SoC can silently
take the display down, and the failure mode looks like something completely
different.

---

## 1. Where this stands

| Area | State |
|---|---|
| MIPI CSI-2 receive (PHY + SENINF mux) | **Works.** Both virtual channels are confirmed arriving. |
| SENINF crossbar routing | **Works**, byte-identical to the vendor snapshot. |
| CAMSV 3.0 register programming | **Correct.** Down to the last known vendor value. |
| CAMSV frame completion | **Never completes.** Raises VS/SOF, never `PASS1_DON`. |
| CAM_A (full ISP) capture | **Does not complete.** Blocked on the CQ engine. |
| CQ command engine | **Never executes anything.** Transport ruled out by measurement; the engine itself will not start. |
| Display (unrelated, but coupled) | **Works**, protected by `mediatek,pm-always-on`. |

The honest summary: the receive path is measurably alive and the capture
engines are configured correctly, but neither will start a frame. The SMI/IOMMU
transport was suspected, implemented against, and then **measured and cleared**
(7b) — the ports are translated and the CQ still refuses to consume its ring.
So the remaining gap is back to being a hardware-level initialisation that does
not appear to be reachable from the AP's register window. Everything reachable
by poking registers has been tried and has failed, now with the transport
verified good.

---

## 2. Hardware topology

The sensor emits **two** MIPI virtual channels, and they go to different
consumers:

```
S5KJN1 ──┬── VC0 / DT 0x2b (RAW10) / 4080x3072 ──> SENINF mux0 ──> CAM_A (ISP)
         │                                                          needs the CQ engine
         │
         └── VC1 / DT 0x30 / 636x3056 (640-byte lines) ──> SENINF mux1
                                                        ──> cammux5 ──> CAMSV3
```

**CAMSV3 does not carry the main image.** By data type (MIPI "User Defined
8-bit") and geometry, VC1 is phase-detection / metadata, not a picture.
Pointing CAMSV at the 4080x3072 stream is off-design — it was tried anyway, and
it does not work either.

Evidence that both streams really arrive:

```
SENINF mux0 + 0x34 = 0x08a206b8   -> 2210 of 3072 lines, 1720 px into the line
SENINF mux1 + 0x34 = 0x0000027b   -> one full 636-byte VC1 line
CSI-2 packet headers at 0x1a006ad4, interleaved:
    0x13ec002b   5100 bytes, DT 0x2b (RAW10), VC0
    0x027b0130    635 bytes, DT 0x30,        VC1
    0x00030101   short packet (frame start/end)
```

---

## 3. Code map

All camera code is **out-of-tree**. Upstream Linux (verified against this
tree's `origin/master`, 7.3.0-rc4) has no MediaTek ISP, SENINF or CAMSV driver
at all — `drivers/media/platform/mediatek/Kconfig` only sources `jpeg`,
`mdp`, `vcodec`, `vpu`, `mdp3`. Everything below came in with the
`origin/camera-test` branch, derived from the vendor 4.19 BSP.

### Files

| File | Kconfig | Role |
|---|---|---|
| `drivers/media/platform/mediatek/isp/isp_30/seninf/mtk_seninf.c` | `MTK_SENINF` | MIPI CSI-2 receiver, crossbar programming, 10 subdevs |
| `drivers/media/platform/mediatek/isp/isp_30/camsv/mtk_camsv30_hw.c` | `MTK_CAMSV30` | CAMSV 3.0 hardware layer |
| `drivers/media/platform/mediatek/isp/isp_30/camsv/mtk_camsv30_regs.h` | `MTK_CAMSV30` | register map |
| `drivers/media/platform/mediatek/isp/isp_30/camsv/mtk_camsv_video.c` | `MTK_CAMSV30` | V4L2 capture node |
| `drivers/media/platform/mediatek/isp/isp_30/camraw/mtk_camraw.c` | `MTK_CAMRAW` | CAM_A raw capture + CQ engine + debugfs |
| `drivers/media/i2c/s5kjn1.c` | `VIDEO_S5KJN1` | Samsung S5KJN1 sensor |
| `arch/arm64/boot/dts/mediatek/mt6833.dtsi` | — | sensor bus, SENINF, CAMSV3, CAM_A, larbs, SMI common |
| `arch/arm64/boot/dts/mediatek/mt6833-xiaomi-evergo.dts` | — | enables `seninf` / `camsv3` / `camraw` |

Note the directory split: `seninf/` and `camsv/` and `camraw/` live under
`isp/isp_30/`, but there is **also** a stale
`drivers/media/platform/mediatek/seninf/mtk-seninf.c` from an earlier attempt.
See the warning in section 4.

### DTS nodes (all in `mt6833.dtsi`)

| Node | Address | Compatible | Notes |
|---|---|---|---|
| `smi_common` | `0x14002000` | `mediatek,mt6779-smi-common` | **MM** SMI common — see landmine |
| `smi_larb13/14` | `0x1a001000` / `0x1a002000` | `mediatek,mt6779-smi-larb` | SENINF/CAMSV |
| `smi_larb16/17` | `0x1a00f000` / `0x1a010000` | `mediatek,mt6779-smi-larb` | CAM_A raw |
| `camsys_main` | `0x1a000000` | `mediatek,mt6833-camsys-main` | clock gates |
| `camsys_rawa` / `rawb` | `0x1a04f000` / `0x1a06f000` | `mediatek,mt6833-camsys-raw{a,b}` | |
| `seninf` | `0x1a004000` | `mediatek,mt6833-seninf` | +0xa000 window |
| `mipi_csi_rx` | `0x11c80000` | `mediatek,mt6833-csi-rx` | 4 lanes, D-PHY |
| `camsv3` | `0x1a092000` | `mediatek,mt6833-camsv` | IRQ SPI 327 |
| `camraw` | `0x1a030000` | `mediatek,mt6833-camraw` | IRQ SPI 320, mbox GCE 12 |

Sensor is on **i2c2**; the `seninf` port@0 endpoint declares
`clock-lanes = <2>; data-lanes = <1 3 0 4>;` — 4-lane D-PHY.

---

## 4. Build configuration

Camera options are appended **by the build script**, not set in
`evergo_defconfig`. `build_all.sh` runs `make defconfig` and then echoes config
lines into `.config`, so editing `arch/arm64/configs/evergo_defconfig` for these
symbols has no effect. The block is around line 181 of
`/home/local/mt6833-port/build/build_all.sh`:

```
CONFIG_MTK_SENINF=y
CONFIG_MTK_CAMSV30=y
CONFIG_MTK_CAMRAW=y
CONFIG_VIDEO_S5KJN1=y
CONFIG_PHY_MTK_MIPI_CSI_0_5=y
```

They must be `=y`, not `=m`: the initramfs is a single static init, there is no
module loading.

### ⚠️ Do not enable `CONFIG_VIDEO_MTK_SENINF`

That symbol builds the **stale** `drivers/media/platform/mediatek/seninf/mtk-seninf.c`.
Its `platform_driver.name` is also `"mtk-seninf"` and it matches the same DT
node (`mediatek,mt6833-seninf`). Building both means one of them fails to
register:

```
Error: Driver 'mtk-seninf' is already registered, aborting...
```

On the build tested, the stale one lost — but link order can flip that, and if
the real driver loses, the entire camera subsystem silently stops probing with
an identical error message. `MTK_CAMSV30` already `select`s `MTK_SENINF`, so
you never need to set it by hand.

Dependencies already satisfied by `arm64 defconfig`: `MEDIA_SUPPORT`,
`MEDIA_CONTROLLER`, `VIDEO_V4L2_SUBDEV_API`, `VIDEOBUF2_VMALLOC`,
`VIDEOBUF2_DMA_CONTIG`, `IOMMU_DMA`, `V4L2_CCI_I2C`.

**Enabling the drivers is not enough** — the `seninf` / `camsv3` / `camraw` /
`s5kjn1` DT nodes came from the same branch. Miss one and the pipeline silently
does not probe.

### Build and flash

The tree is built in-place (`/home/local/linux`), no `O=`:

```
cd /home/local/mt6833-port/build && bash build_all.sh    # must print "done"
cd /home/local/mt6833-port && python3 build/build_boot.py
sed 's/bNNN/bMMM/g; s/EVERGOxxx/EVERGOyyy/' pack_bNNN.py > pack_bMMM.py
python3 pack_bMMM.py
```

Output lands in `/mnt/c/Users/Administrator/Desktop/evergo-img/boot-bMMM.img`
plus a `.txt` sidecar. Sanity-check the sidecar line
`kernel 字段前 N 字节 == Image.gz: True` before flashing.

Single-object iteration without a full kernel build:

```
make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- \
     drivers/media/platform/mediatek/isp/isp_30/camsv/mtk_camsv30_hw.o
```

---

## 5. Testing

### `evcam`

Pure-C, dependency-free static binary, so it fits in the initramfs. Source:
`/home/local/mt6833-port/build/tools/evcam.c`, installed as
`/home/local/initramfs/root/bin/evcam`. (`v4l2-ctl` is C++ and the build host
has no aarch64 g++, so it is not an option. `media-ctl` builds but cannot
capture.)

```
evcam info [media-dev]     # dump the media graph and every current format
evcam cap -d videoN -o out.raw -n 1 -W 4080 -H 3072 -f <FOURCC>
```

Two facts the tool depends on, worth knowing if you write your own:

- The media links SENINF creates are `MEDIA_LNK_FL_IMMUTABLE | ENABLED` —
  nothing needs enabling, only formats need agreeing on.
- CAMSV is a **multi-planar** capture node (`v4l2_pix_format_mplane`), so every
  buffer ioctl carries a plane array even though there is one plane.

`evcam cap` prints a one-line buffer summary on timeout. Without it, "DMA never
ran" and "DMA ran but never signalled completion" look identical from
userspace — and that difference decides where to look next.

### debugfs

```
/sys/kernel/debug/mtk-seninf/dump      (0400)  whole 0xb000 window, "<off> = <val>"
                                               offsets relative to 0x1a004000
/sys/kernel/debug/mtk-seninf/poke      (0200)  write "<off> <val>", both hex
/sys/kernel/debug/mtk-seninf/stream    (0200)
/sys/kernel/debug/mtk-camsv/regs       (0400)  summary incl. irqs= / don= counters
/sys/kernel/debug/mtk-camsv/win        (0200)  live XSIZE/YSIZE/STRIDE/CON override
/sys/kernel/debug/mtk-camsv/poke       (0200)  offsets absolute from the CAMSV base
/sys/kernel/debug/camraw/regdump       (0644)  "<offset> <words>" read-only window
/sys/kernel/debug/camraw/camsys        (0644)  CAMSYS CG_CON read / write
/sys/kernel/debug/camraw/larb          (0444)  larb16 NONSEC_CON + mmu_en, IOVA vs phys
/sys/kernel/debug/camraw/poke          (0200)
/sys/kernel/debug/camraw/cqreset       (0200)
/sys/kernel/debug/camraw/cqfill        (0200)
/sys/kernel/debug/camraw/cqsize        (0200)
/sys/kernel/debug/camraw/cqdump        (0444)
/sys/kernel/debug/camraw/cqsched       (0200)
/sys/kernel/debug/camraw/gce           (0200)  subsys-based GCE write
/sys/kernel/debug/camraw/gcepa         (0200)  GCE physical-address write
/sys/kernel/debug/camraw/frame         (0644)
/sys/kernel/debug/camraw/size          (0444)
/sys/kernel/debug/camraw/irqstats      (0444)
/sys/kernel/debug/camraw/physbuf       (0644)
/sys/kernel/debug/camraw/physaddr      (0444)
```

Two gotchas that cost sessions:

- `poke` always **writes first**, so it cannot observe a register without
  disturbing it. Use `regdump` for reads.
- With `single_open()`, the driver pointer is *not* in `file->private_data`.
  You need `file->private_data` → `struct seq_file` → `.private`. `camsys` had
  silently never worked at all because of this.
- `evcam peek` (via `/dev/mem`) is **unusable** — `CONFIG_STRICT_DEVMEM=y`
  makes every camera address SIGBUS. Read through the drivers.

### `dump` slicing

`dump` is large; `dd if=... bs=256 skip=N count=1` slices it. `skip` is in
256-byte units and the file's seek offset *is* the register offset, so:
`skip=13` → `0xd00` (mux0), `skip=29` → `0x1d00` (mux1).

---

## 6. Register reference

### CAMSV 3.0

One 0x1000 window, three base pointers. Offsets below are **absolute**, i.e.
what you see from `camsv poke`.

```
regs      = base + 0x010   MODULE_EN 0x010  FMT_SEL 0x014  INT_EN 0x018
                           INT_STATUS 0x01c  SW_CTL 0x020
                           CLK_EN 0x030  PAK 0x04c
regs_tg   = base + 0x120   TG_SEN_MODE 0x130  TG_VF_CON 0x134
                           TG_GRAB_PXL 0x138  TG_GRAB_LIN 0x13c
                           TG_PATH_CFG 0x140  TG_INTER_ST 0x16c
regs_img0 = base + 0x420   BASE 0x420  XSIZE 0x430  YSIZE 0x434
                           STRIDE 0x438  CON 0x43c  CON2 0x440
                           CON3 0x444
```

Two traps:

- IMG0 sits at `+0x10..+0x24` inside its bank, **not** at `+0x08..+0x18` as on
  MT8183. Using MT8183 offsets writes every window register eight bytes early —
  a stride lands where width belongs, and the DMA raises `IMGO_ERR` every frame.
- `SW_CTL` is `regs + 0x010` = **0x020 absolute**. `0x040` is not SW_CTL;
  writing the IMGO reset trigger there leaves the real register untouched, so
  the reset never starts and the poll times out — which reads like a wedged
  block, not a wrong offset.

Values confirmed against a live vendor dump:

| Register | Vendor value |
|---|---|
| MODULE_EN (0x010) | `0x40000015` |
| FMT_SEL (0x014) | `0x00000000` |
| INT_EN (0x018) | `0x00031871` |
| PAK (0x04c) | `0x00000048` |
| TG_SEN_MODE (0x130) | `0x00012001` |
| TG_VF_CON (0x134) | `0x00000001` |
| TG_GRAB_PXL / TG_GRAB_LIN | `0x027c0000` / `0x0bf00000` |
| TG_PATH_CFG (0x140) | `0x00000000` |
| IMGO XSIZE / YSIZE / STRIDE | `0x0000027f` / `0x00000bef` / `0x08070280` |
| IMGO CON / CON2 / CON3 | `0x80000080` / `0x00400030` / `0x00200010` |

`XSIZE` is `bytes-per-line - 1` (640-1 here, 8160-1 for the main stream).
`STRIDE` carries `0x08070000 | bpl`.

**MODULE_EN bit 29 vs bit 30 matters.** `0x20000015` raises an `IMGO_ERR`
storm of ~230 000 interrupts/second, enough to starve the SPI bus and take the
touchscreen down with it. `0x40000015` does not.

### CAMSYS clock gates

`camsys_main + 0x00` (`CG_CON`) reads `0x0003ea3a` on this board; the vendor
kernel leaves `0x0003da3a`. Bit 13 is set only here, bit 12 only there.
**Bit 13 gates the CAMSV block** — while it is set the CAMSV interrupt line
never moves, even though the register block is perfectly reachable through the
bus clock. The driver clears it by writing `BIT(13)` to `camsys + 0x08`
(`CG_CLR`), landing `CG_CON` on `0x0003ca3a`.

Bit 12 is deliberately left alone: the vendor CCU driver calls it `CCU_CGPDN`,
and CCU is not part of this path.

### SENINF crossbar

`0x1a004404` = `0x07060104` in the vendor tree, i.e. **cammux5 ← SENINF mux1**.
Each cammux also has an option word at `0x0420 + 4*n` and a window at
`0x0500 + 0x10*n`. For cammux5: `0x00300103` (VC 1, DT 0x30) and
`0x0bf0027c` (3056 x 636).

Mux blocks are at `0xd00` and `0x1d00`:

```
mux0   0xd04=0x001f0208  0xd20=0x0c000ff0  0xd28=0x01fd0000
mux1   0x1d04=0x001f0209  0x1d20=0x0bf0027c  0x1d28=0x004f0000
```

**mux1 is not in the golden register snapshot the driver carries.** It has to
be programmed explicitly. Leaving it alone is why cammux5 originally pointed at
a mux that had never been configured, and the TG sat there with no sync at all.

---

## 7. The two blockers

### 7a. CAMSV: VS and SOF fire, `PASS1_DON` never does

CAMSV raises `SV_VS1_ST | SV_SOF_INT_ST` (INT_STATUS `0x41`) at about 22/s and
never raises `PASS1_DON`. That holds for every combination expressible through
registers:

- cammux5 ← mux0, VC0/RAW10, 4080x3072 (what the tree ships)
- the same with vendor 10-bit packing: XSIZE 5103, stride 5104, `IMGO_CON` `0x80000600`
- cammux5 ← mux1, VC1/DT 0x30, 636x3056, with the vendor's exact option word,
  check window, `FMT_SEL`, `PAK` and `TG_PATH_CFG`
- `FMT_SEL` 0 and 1, `PAK` 0x6 and 0x48, `TG_PATH_CFG` 0x1000 and 0x1430

**The `SW_CTL` reading was misdiagnosed, and it is the most likely reason
`PASS1_DON` never fires.** `CAMSV_SW_CTL` (0x020) reads `0x00000002`
(`IMGO_RST_ST`) and writing 0 does not clear it. Because the generic camsv path
in this driver does `SW_RST → 0 → IMGO_RST_TRIG → poll → 0`, and a session that
ran it never came back out of the reset (stuck at 0x2), the MT6833 branch was
changed to just write 0 and skip the reset entirely — on the theory that the
vendor never triggers it.

The vendor source says otherwise. `ISP_Reset()` in
`cameraisp/src/mt6853/camera_isp.c` resets CAMSV with a **different order from
the generic block**:

```c
CAMSV_REG_SW_CTL = 0x1;                       /* IMGO_RST_TRIG */
while ((SW_CTL & 0x3) != 0x3) ;               /* poll IMGO_RST_ST */
CAMSV_REG_SW_CTL = 0x4;                       /* SW_RST */
CAMSV_REG_SW_CTL = 0x0;                       /* clear */
```

Trigger **first**, then `SW_RST`, then clear. The wedge that made triggering
look fatal was caused by running the generic order (SW_RST first) on this
silicon, not by the trigger. `SW_CTL = 0x2` is simply the settled post-reset
value with `SW_RST`/`TRIG` cleared.

b519 implements the vendor order with a bounded poll and a warning if the done
bit never appears.

**Measured on b519: not the blocker.** The handshake runs, no "never reported
done" warning appears, `SW_CTL` settles at `0x2` either way, and `don` stays 0.
The reset order is now correct but it changed nothing observable.

### What the b519 run did establish

With `evcam cap -d /dev/video0 -n 1 -W 4080 -H 3072` the chain is observably
alive all the way to the MUX:

```
s5kjn1 6-0010: streaming on: ctrl_mode=0001 chip=38e1 read_ret=0
mtk-seninf: mt6833 start: port 0 intf 2 mux 0 cammux 5 csi2=0000000f
mtk-camsv-isp30: IMGO armed at 0x00000000fc000000

camsv   module_en=40000015  tg_sen_mode=00012001  tg_vf_con=00000001
        tg_inter_st=5c5c0203   (advancing)
        imgo_xsize=00001fdf  imgo_ysize=00000bff  imgo_stride=08071fe0
        irqs=118  don=0  last_st=00000041        (VS | SOF, no PASS1_DON)

seninf crossbar  0404=07060004  0410=0000e021  0420=002b0003  0434=002b0003
seninf mux0      0d20=0c000ff0  0d28=01fd0000  ** 0d34=00000000 **
```

Routing and geometry are correct everywhere, but **`mux0 + 0x34` — the received
line/pixel counter — reads 0**, so the MUX FIFO receives nothing. That is now
the earliest broken point; everything before it (CSI-2 receiver, top mux,
cammux) and everything after it (CAMSV TG) is configured and running.

Two observations that point at the MUX setup:

- `mux0 0xd00 = 0x00000000` and `0xd04 = 0x0000000f` while streaming, but both
the golden table and `mtk_seninf_mt6833_start()` should leave `0x00000001` and
`0x001f0208` there. Writing those values by hand with `mtk-seninf poke` **does**
stick, during and after the stream, so nothing clears them afterwards.
- The six mux writes mixed two offset conventions: `MT6833_MUX_CTRL` /
  `MT6833_MUX_CTRL_1` are absolute (`0x0d00` / `0x0d04`) but added to
  `mux->base`, while the other four used bare `0x10 / 0x20 / 0x28 / 0x30`.
  For mux 0 that lands them on the TOP MUX control (`0x0010 = 0x03020202`), the
  CSI2 region and the timer at `0x0028` — clobbering the routing the golden
  table had just established. The golden table puts them at
  `0x0d10 / 0x0d20 / 0x0d28 / 0x0d30`.

**b520** writes all six as absolute offsets from `priv->base` and logs
`mux_id`, `mux->base - priv->base` and every write's readback, which settles
the "who wrote 0xd00/0xd04" question either way. Success criterion: `0xd34`
becomes non-zero, then CAMSV `don` follows.

**Measured on b520: the MUX is fixed and data flows.**

```
mt6833 mux cfg: mux_id=0 base_off=0x0
  mux[0x0d00] <= 0x00000001 reads 0x00000001
  mux[0x0d04] <= 0x001f0208 reads 0x001f0208
  mux[0x0d10] <= 0x80000000 reads 0x80000000
  mux[0x0d20] <= 0x0c000ff0 reads 0x0c000ff0
  mux[0x0d28] <= 0x01fd0000 reads 0x01fd0000
  mux[0x0d30] <= 0x0c000ff0 reads 0x0c000ff0
```

`base_off=0x0` — so `mux->base` was never the problem; the four relative
writes clobbering `0x0010/0x0020/0x0028/0x0030` were. And the consequence is
directly visible:

```
mux0 0xd34 = 0x094001c8, then 0x0ab20d40     <- counting, previously 0
cammux5 window 0554/0558 = 0x0c000ff0        <- rewritten to 4080x3072
camsv tg_inter_st advancing per frame, irqs growing 263 -> 330 -> 505
camsv don = 0                                <- still no PASS1_DON
```

So the receive path is now correct end to end: CSI-2 receiver → top mux →
MUX FIFO (counting) → cam mux → CAMSV TG (per-frame `tg_inter_st`). **CAMSV's
IMGO DMA remains the only broken link**, with every static register correct
(`module_en=40000015`, `imgo_xsize=1fdf`, `imgo_ysize=bff`,
`imgo_stride=08071fe0`, `imgo_con=80000080`, `clk_en=00008005`).

Next candidates for that last gap, in order of cheapness:

1. **Is CAMSV's DMA master really larb16 port 0?** The DT claims
   `iommus = <&iommu 0x200>`, and the vendor port table has no CAMSV3 entry.
   `imgo_base = 0xfc000000` is an IOVA, so if the port is not translated the
   writes go nowhere silently. A build that writes a *physical* address into
   `imgo_base` (via `mtk-camsv poke`) is the cheap discriminator.
2. `pak=0x00000006` with `fmt_sel=0x00000001` — there is no recorded vendor
   reference for this engine carrying 4080x3072 RAW10, because the vendor sends
   that stream to CAM_A instead. Try the vendor's `PAK` values (0x6 / 0x48 /
   0x381) with the rest held constant.
3. `int_en=0x00031871` has bits 11 and 12 (`HW_PASS1_DON`, `SW_PASS1_DON`) but
   not bit 10; if the engine only raises bit 10 for this configuration the
   interrupt will never be seen. Re-check against a vendor dump of the same
   engine, not the 636x3056 one.

### All three were tried on b520 and all three failed

- **Physical address.** Zeroed `camraw/physbuf` (a real 64 KiB
  `__get_free_pages` block, readable back through its debugfs file), took its
  physical address from `camraw/physaddr` (`0x79560000`), shrank the window to
  4 lines (`poke 0x434 = 3`) and pointed IMGO at it (`poke 0x420 = 79560000`).
  The registers took (`imgo_base=79560000 imgo_ysize=00000003`, `irqs` kept
  climbing to 662) and **`physbuf` stayed all zeros**. Caveat: the base was
  changed mid-stream, so the engine may latch it at frame start; this is strong
  evidence but not conclusive.
- **`int_en` bit 10.** `poke 0x018 = 0x00031c71` → register took, `don` stayed 0
  while `irqs` climbed 735 → 802. So PASS1_DON is genuinely not being raised,
  not merely masked.
- **`PAK = 0x48`.** Register took (`pak=00000048`), `don` stayed 0, `irqs`
  climbed to 824.

**What this means.** The register-level search space for CAMSV is now also
exhausted, and the evidence points back at the original structural conclusion in
section 2: **the vendor never sends the 4080x3072 main stream to CAMSV.** VC1
(636x3056, DT 0x30) is what CAMSV3 is built to carry. So the open question is no
longer "why does the DMA not run" but "does CAMSV run at all on the stream it
was designed for" — which is a testable and much more informative experiment:

  route `cammux5 ← mux1`, program mux1 (`0x1d00 = 1`, `0x1d04 = 0x001f0209`),
  cammux5 option `0x0434 = 0x00300103`, window `0x0554/0x0558 = 0x0bf0027c`,
  and CAMSV `xsize = 0x27f`, `ysize = 0xbef`, `stride = 0x08070280`, then look
  for `don`.

If that completes frames, CAMSV hardware is fine and the main-stream attempt was
off-design from the start. If it does not, CAMSV on mainline is missing
something structural and CAM_A (CQ) is the only remaining path.

**It does not.** Run on b520 with `evcam cap -W 640 -H 3056`, then the routing
poked in while the TG was confirmed running:

```
tg_sen_mode=00012001  tg_vf_con=00000001        <- TG running
tg_grab_pxl=02800000  tg_grab_lin=0bf00000      <- 640 x 3056
imgo_xsize=000004ff   imgo_ysize=00000bef  imgo_stride=08070500
seninf 0404 = 07060104                          <- cammux5 <- mux1
seninf 0554 = 0bf0027c                          <- cammux5 window 3056x636
seninf 1d34 = 0bf0027b                          <- mux1 got a full VC1 frame
camsv  irqs=1126  don=0
```

So CAMSV receives a complete frame **on the stream it was designed for**, with
correct geometry, routing, window, reset order, `int_en`, `PAK` and MMU, and
still never raises `PASS1_DON`.

### Conclusion for CAMSV

Every AP-reachable variable has been exercised and none of them moves `don`:
reset order, `SW_CTL`, `MODULE_EN`, `FMT_SEL`, `PAK`, `TG_PATH_CFG`, the IMGO
window, a physical output address, `int_en` bits 10/11/12, and finally the VC1
stream it exists to carry. The remaining gap is structural — something the
closed driver does that mainline cannot express — and the effort to close it is
larger than the one to simply drive CAM_A instead.

**State of the art after all of this:** MIPI receive, SENINF routing and the MUX
FIFOs work and are now correctly programmed. Both capture engines are configured
correctly and neither will complete a frame. `CAM_A` is blocked on the CQ engine
(8a), `CAMSV` on the structural gap above.

---

## 8b. The CQ dead end, closed with evidence

The last open question was whether the CQ engine was simply being programmed
wrongly, which porting the vendor driver would fix. That is now answered: **it
is not the programming.**

`camcap2/cam_a_cqreg.txt` is a live vendor register snapshot of the CQ block
taken with the stock camera streaming. Replaying it exactly on b520 — every
value, in the vendor's own order — reproduces the block bit for bit:

```
vendor               ours (after the replay)
0x200 = 00000112     0x200 = 00000112
0x210 = 00000021     0x210 = 00000021
0x214 = ff2d1000     0x214 = fe000000      (different IOVA, as expected)
0x218 = 00000db8     0x218 = 00000db8
0x21c = 00000000     0x21c = 00000000
0x220 = ff2cf000     0x220 = fe000000
0x224 = 00000db8     0x224 = 00000db8
0x228 = 00000010     0x228 = 00000010
```

`cqcnt` stays 0 and no interrupt arrives. Note the two things that were wrong
before and are now right: `0x200` must be `0x112` (**bit 20 clear**, bits 1/4/8
set — the SCQ bit is *not* part of the working state) and `0x218` must be the
**ring size 0xdb8**, not the length of the descriptors submitted.

Combining that with the full CTL block in the same pass
(`0x004 = 0516ffef`, `0x008 = 3a3ffd88`, `0x014 = 0bf785`, `0x018 = 308`,
`0x040 = 06072d90`, `0x044 = 3`, `0x048 = 01081091`, `0x1f08/0x1f0c/0x1f10`
TG geometry, `0x1f18/0x1f28/0x1f38/0x1f7c/0x1f80`) still gives `cqcnt = 0`.
Those two halves had only ever been tested separately.

**So porting `camera_isp.c` cannot help.** It is also the wrong file to port:
`grep 'ISP_WR32(CAM_REG_CAMCQ_CQ_EN'` over
`cameraisp/src/mt6853/camera_isp.c` finds only two hits, both a read-modify-write
of **bit 28** inside a debug dump routine. The vendor kernel never enables the
CQ engine — **the HAL does it through an mmap of the register window**, which is
exactly what `ispcap/isp-*.txt` recorded.

The only thing left that differs from the vendor is the **content of the
descriptor ring**, and the only source for that is
`hal/libcamdrv_isp.so`. It is stripped but keeps C++ dynamic symbols, and the
builders are named: `ISP_DRV_CAM::cqAddModule`, `cqNopModule`, `cqDelModule`,
`cqApbModule`, `CQ_SetContent`, `dumpCQTable`, `dumpCQRingTable`. Disassembling
them shows they are thin wrappers that load the vtable slot at `+0x320` and tail
branch into it (`ldr x4, [x8, #320] ; br x4`), passing `w2 = 0x19` as an opcode —
so recovering the real descriptor packer means following the subclass vtable
built by `createInstance`, not reading `cqAddModule`.

That is a real, bounded reverse-engineering project, and it is the only avenue
that remains. Everything reachable by writing registers has been shown, with
evidence, not to move the needle.

---

## 8c. CAM_A re-tested with a working MUX — the CQ is not the blocker

Every earlier CAM_A measurement was taken while the SENINF MUX block was
mis-programmed (section 8a): `0x0d10/0x0d20/0x0d28/0x0d30` were landing on
`0x0010/0x0020/0x0028/0x0030`, and `0x0010` is the **TOP MUX control**. So
CAM_A's TG was running behind a broken front end. After the b520 fix the test
was repeated with a *static* IMGO base and no CQ involvement at all:

```
CTL     004=0516ffef 008=3a3ffd88 00c=01ebb01e 014=0bf785 018=308
        040=06072d90 044=3        048=01081091
TG      1f00=00016001 1f04=1 1f08=0ff00000 1f0c=0c000000 1f10=00008000
        1f18=0ff00000 1f28=0fffffff 1f38=0ff00c01 1f7c=0ff00c00 1f80=1
IMGO    4820=<physical camraw/physbuf> 4828=84000400 482c=13eb
        4830=3 4834=13f0 4838=80000600 4840=01800180

result  tg_inter_st = 42420203   <- TG running and advancing per frame
        irq_count   = 0          <- CAM_A raises no interrupt at all
        physbuf     = all zero   <- IMGO wrote nothing
```

Two things follow, and the first one changes the story:

1. **The MUX fix did help CAM_A.** `tg_inter_st` advances frame by frame
   (`0x42420203` versus `0x00000102` when idle), where before it barely moved.
   So the receive path really was the broken part, and it is now good for both
   engines.
2. **The CQ is not why IMGO is silent.** With a static base address the DMA does
   not need the CQ for the first frame — and it still writes nothing, and CAM_A
   produces no interrupt whatsoever. Section 7b's framing ("the per-frame base
   comes from a CQ descriptor, so a non-executing CQ means no capture") is true
   but not the whole story: the DMA never starts, so it never reaches the point
   where it would consume a CQ-provided base.

**The unifying observation is now this:** on *both* engines the TG side works —
frame sync arrives and `tg_inter_st`/`tg_vf_con` are healthy — while the **DMA
side never starts**. Two different engines, two different DMA front-ends, the
same symptom. Whatever is missing is common to the DMA path and is not:
CQ execution, CQ register programming, IOMMU translation (`F_MMU_EN = 1`),
physical vs IOVA addressing (both tried), clocks (`clk_en = 8005`), module
enable, `int_en` bits, reset order, or window/PAK/geometry.

The next thing worth looking at is therefore **what starts an ISP/CAMSV DMA on
this SoC at all** — `CTL_START` (0x074) semantics, the CAMSYS-side DMA gates, or
a trigger the closed stack issues that has no register footprint we have found.
That is a different question from the one section 8b closes, and it is the one
the next person should pick up.

### What the DMA-start investigation found

`camcap2/cam_a_top.txt` covers **0x000-0x7fc**, and only 0x000-0x0fc had ever
been compared. Diffing all 512 entries against a fully-programmed, streaming
CAM_A gives 132 differences, and two of them matter:

**1. The whole interrupt-enable block was never programmed.** `0x100`
(`CTL_RAW_INT_EN`) reads `0x00877c73` in the vendor and **0** in ours — that
alone explains `irq_count = 0`. The vendor also populates `0x110` (= DMA_EN
value), `0x120`, `0x128` (= DMA2_EN value), `0x130`, `0x138`, `0x140`, `0x148`,
`0x158`, `0x180`, `0x188`, `0x1a8`. None of these were ever written by either
the driver or any experiment. Writing them all takes effect (readback matches)
and changes nothing: `irq_count` stays 0, `raw_int` stays `0x00000000`, the
output buffer stays zero.

**2. `0x0d8` mirrors `CTL_DMA_EN` and never follows it.** In the vendor,
`0x0d8 = 0x000bf785`, exactly the value in `0x014`. Ours writes `0x014` fine
(readback `0x000bf785`) but `0x0d8` stays `0`. `0x0c8`, `0x0cc`, `0x0d0`,
`0x0d8` and `0x0dc` are **read-only** — writes to them are dropped. **So the
hardware is refusing to latch the DMA enable, and the gate is above `0x014`.**

**3. The vendor runs about ten CQ threads, not two.** `0x244/0x250/0x25c/0x268/
0x310` carry `CTL = 0x21` with `SIZE = 0x38`, and `0x27c/0x288/0x294/0x2a0/0x2b8/
0x2dc` carry `CTL = 0x21` with `SIZE = 0x30`. Those are 6-7 descriptor rings, not
the 0xdb8 ring that THR0 uses. Any future attempt that only drives THR0 is
working against a different shape than the vendor's.

### The whole diff has now been replayed — and it changes nothing

All 82 writable, non-CQ vendor-only values were then pushed in one shot **while
a capture was live** (`for p in 020:ffffff73 024:fe37d5cf ...; do echo "${p%:*} ${p#*:}" > $DB/poke; done`,
one line, so the whole batch lands in a few milliseconds instead of 20 s of
serial). Everything sticks on readback. Result:

```
0d8 = 00000000        <- still refuses to mirror 0x014 = 000bf785
tg  = d5d50203        <- frame counter in the high half, climbing
raw_int = 00000000    <- status register still reads 0 on every entry
frame (IMGO buf) = unchanged poison
```

Two corrections to what the earlier notes in this file claimed:

**The interrupt block was not the reason `irq_count` was 0.** After the replay
the `mtk-camraw` line in `/proc/interrupts` does climb (1280+ entries during a
handful of captures), but the handler reads `CTL_RAW_INT_STATUS (0x104)` and
`CTL_RAW_INT6_STATUSX (0x158)` as **0 every single time**. An interrupt that
asserts with no status bit visible is not the TG/VS path we think it is, and it
gives the ISR nothing to act on. `raw_int` being 0 with `irq_count` climbing is
the actual signature to chase, not a missing enable.

**Both address spaces have now been tried since the MUX fix.**
`camraw` has `iommus = <&iommu 0x200>, <&iommu 0x202>` and larb16 ports 0-3 all
read `mmu_en = 1`, so translation is definitely in the path. The driver's
`dma_alloc_coherent` buffer is IOVA **`0xfe000000`**; `physbuf` is the raw page
at physical **`0x79560000`**. Pointing `IMGO_BASE_ADDR` at either one, with the
window and stride set to match, writes nothing — the buffer keeps its old
`deadbe..` poison. So this is *not* a "wrong address space" problem.

**And there is no IOMMU fault to explain the silence.** `dmesg` is readable
(2738 lines) and contains no `iommu`/`larb`/`smi` line at all, and the
`14016000.iommu` interrupt count stays 0. A dropped or refused translation would
have logged something. **The DMA engine is not issuing a transaction.**

Blocks that are byte-identical to the vendor and therefore not the problem:
`TG` (`1f14=00001430`, `1f24=00000010`, `1f28=0fffffff`, `1f30=00bf3ffc`,
`1f38=0ff00c01`) and `IMGO` (`4828=84000400`, `4834=000013f0` stride,
`4838=80000600`, `483c=03000300`, `4840=01800180`, `4848=03000300`).

Read `tg_inter_st` correctly: the **high 16 bits are the frame counter** and
the low half is `0x0203` when idle / `0x0403` while the sensor is actually
producing. `0xcfcf0203` and `0xeaea0403` are the same kind of value at
different frame counts, not two different states.

**Where this leaves the DMA question.** The gate is not `CTL_EN`,
`CTL_DMA_EN`, `CTL_DMA2_EN`, any interrupt enable, the reset order, the clocks
we clear, the IMGO/TG geometry, or the IOVA/physical choice. Every register in
`0x000-0x7fc` that we can write is now at the vendor's value. Two things are
still completely unexamined, and both live **above** CAM_A:

1. **`CAMSYS_REG_HALT1..4_EN` (`0x1a000350..0x36c`) and `HALT4_3RD_EN`
   (`0x1a0003bc`).** The vendor's `ISP_Config()` writes
   `HALT1/2/3_EN = 1`, `HALT4_EN = 0x8001`, the same values into the `_SEC_EN`
   mirrors, and `HALT4_3RD_EN = 0x8001`. We have **never read or written these**.
2. **The per-block clock gates.** `CAMSYS_REG_CG_CON/SET/CLR` at
   `0x1a000000/4/8` are handled, but the vendor also has separate
   `CAMSYS_RAWA/RAWB/RAWC_REG_CG_CON/SET/CLR` bases. Only the main one was ever
   cleared.

Both need a CAMSYS-side readback the current debugfs does not provide
(`camraw/poke` is CAM_A-relative and `camraw/camsys` is write-only), so the next
step is a small driver change: give `camraw/camsys` a read path, or add a
`camsysdump` knob that dumps `0x1a000000-0x1a0003fc`.

One more diagnostic worth adding at the same time: `0x0c8-0x0dc` never
populates in our system (`0x0c8 = 0x00020000`, everything else 0) while the
vendor's carries `00027a00 / 3a25bc80 / 010a1000 / 000bf785 / 00000008`. That
block is read-only status and looks like a shadow of the CTL enables, so
watching it is the cheapest "is this CTL bank actually live" probe there is.

### Reading CAMSYS from userspace (b521)

`camraw` grew three debugfs files so the blocks above CAM_A stop being blind
spots. All three are in `mtk_camraw.c`; the two dump files use the same window
protocol as `regdump` (write `"<hex off> <count>"`, then read).

| file | direction | what it reaches |
| --- | --- | --- |
| `camsysdump` | r/w | `camsys_main`, `0x1a000000` — `CG_CON/SET/CLR` and the halt-enable mask at `+0x120` that `ISP_Halt_Mask()` drives in the vendor driver |
| `rawadump`   | r/w | **`camsys_rawa`, `0x1a04f000`** — CAM_A's own clock gates (`ra_cam`, `ra_camtg`, `ra_larbx`). This is a *different base* from `camsys_main`, so clearing `CG_CON` at `0x1a000000` never touched it |
| `rawa`       | r/w | write `"<hex off> <hex val>"` to `0x1a04f000+off`; reading prints `CG_CON` |

Base addresses, all from `arch/arm64/boot/dts/mediatek/mt6833.dtsi`:
`camsys_main = 0x1a000000`, `camsys_rawa = 0x1a04f000`, `camsys_rawb = 0x1a06f000`,
`larb16 = 0x1a00f000`, `camraw = 0x1a030000`.

Two of the three things those files were built to test are already answered
*without* them, because `camraw/camsys` (which writes `0x1a000000+off`) existed:

- **`0x1a000120 = 0` and `= 0xffffff4f` were both tried live and neither makes
  IMGO write.** So the halt-enable mask is not the gate either. Note the vendor
  stubs its own `ISP_WR32(CAMSYS + 0x120, 0xFFFFFF4F)` out behind
  `#if 1 /* ALSK TBD */` with the comment "To avoid ISP halt keep arise", i.e.
  the vendor's kernel driver is not what drives this path on a shipping device
  either — same conclusion as the CQ finding in 8b.
- **`CG_CON` reads `0x0003ca3a`.** The Android golden value is `0x0003da3a` and
  the only difference is **bit 12**, which Android leaves *set* (= gated) and we
  leave clear (= clocked). So `camsys_main` gating is not the gate; we are less
  gated than the working stack, not more.

What is left for b521 to answer is only `camsys_rawa`: nobody has ever looked at
CAM_A's own gate register.

### What b521 answered: CAMSYS is not the gate either

Read on the device with those three files.

- **`camsys_rawa CG_CON = 0`.** CAM_A's own clock gates are fully open. Not a
  gate problem. The rest of that block:
  `010=00000b24 014=00000014 018=0000001b 01c=00000b24 020=00000024 024=00000014`.
- **`camsys_main`**: `CG_CON=000fff3a` (idle, no capture), `100=0030eeef`,
  `0c4=00001100`, `120=00000000`, `398=00001100`, `1e0=00000001`.
- **The HALT group is `0xffffffff`, and the vendor programs `0x1` / `0x8001`.**
  The dump alternates `ffffffff` at `0x350/0x358/0x360/0x368` with `0` at
  `0x354/0x35c/0x364/0x36c`, i.e. the implemented registers are the even ones on
  a stride of 8 and the odd offsets are unimplemented. `camsys_rawa` has
  `320/324/328 = ffffffff`, `32c = 0000ffff`.
  Vendor `ISP_Config()` writes `HALT1/2/3_EN = 1`, `HALT4_EN = 0x8001` plus the
  same values into the `_SEC_EN` mirrors — 31 of 32 halt-mask bits differ.
  **Tested live anyway: clearing every one of them (plus `3b0/3b4/3b8` and the
  RAW A copies) while streaming changes nothing.** Halt is ruled out.

### A measurement bug that has been lying to this document

`irqstats` prints `raw_int` by **re-reading `0x104` at dump time**, not by
reporting what the ISR saw — and the ISR acks with W1C whenever the status is
non-zero. So a dump taken after the fact always shows zero. Worse,
`status_seen[]` is `kzalloc`ed to zero and the ISR treats a repeat as "already
reported", so a status of `0` is never logged either. The two bugs together mean
**"`raw_int = 0`" never actually meant "the ISR sees nothing"**, and it has been
read that way for several sessions.

b522 fixes both: the ISR now records `last_st` / `last_st2` / `last_noack`, the
`status_seen` table starts at `0xffffffff`, and `irqstats` prints
`noack=`, `last_st=`, `last_st2=`, `seen_n=` and the eight `seen[]` slots.

### Practical notes picked up while testing b521

- `/dev/video0` is **CAMSV**, not CAM_A. `camraw` exposes no V4L2 node, so
  starting a capture does *not* configure CAM_A — its 159-register bring-up
  sequence has to be poked in first, otherwise `tg_inter_st` sits at `00000102`
  and it looks as if the stream failed.
- `evcam` lives in the initramfs, and the initramfs is replaced when root
  switches to the Alpine ext4 root. After every reboot it is gone from `/`, so
  it has been copied to `/usr/local/bin/evcam` on the root filesystem.
- Reading it back out of a boot image: ANDROID! header at 0, `kernel_size` at
  `+0x08`, ramdisk at `align(2048 + kernel_size, 2048)`; `dd bs=2048 skip=N`
  with `N = (2048 + kernel_size) / 2048`.

## 8d. Section 8b was wrong about one thing: the CQ payload *was* captured

`mt6833-port/ispcap/rec-cq-1121-235842.txt` is not a snapshot — it is a
**recording of the vendor HAL's CQ descriptor stream**. 2361 records separated
by `s t=<timestamp>` lines, 124356 `cam_a 0x1a03xxxx=xxxxxxxx` writes in total.
Section 8b concluded the descriptor contents were unobtainable because they get
recycled immediately; they were on disk the whole time.

**Structure.** One giant init record (record 451, 3159 descriptors: it writes
`0004=00100401`, `0020..0034` masks, `0200=000112`, `0210=00000010`,
`0214=<base>`, `0218=db8`, then whole tables at `0x4000`/`0x5000`/`0x6000`),
followed by per-frame records of ~52 to ~451 descriptors.

**A per-frame record (record 480), CTL page, verbatim:**

```
0054 = 00360075     CTL_MISC, written every frame
00c8 = 0002fa00
00cc = 3a2dbc80
00d0 = 010a1000
00d8 = 000bf785     <- the DMA enable
00dc = 00000008
0108 = 00000247     interrupt status ack
0214 = fd0f9000     IMGO_BASE_ADDR, rotates every frame
```

`0x0d8` cycles per frame as `0x000bf785` → `0x000bf385` → `0x00000000`, i.e. a
three-frame AEB sequence. This confirms, from the vendor's own data, that the
per-frame `IMGO_BASE_ADDR` comes from a descriptor — the thing 7b only inferred.

**`0x0c8-0x0dc` is a CQ-only register window.** Direct APB writes are dropped,
and selecting the other bank with `CTL_SW_CTL (0x07c) = 0x00000002` does not
open it (`0x07c` itself latches fine). That single fact explains every earlier
"the DMA enable is accepted but never latched" observation.

### And the CQ engine still does not execute

The vendor descriptors were then fed to our own thread verbatim through
`camraw/cqfill`, `0x218`/`0x214` programmed, and `0x210` swept through
`0x10 0x11 0x21 0x31 0x20 0x30 0x18`:

```
0210 = 00000010 .. 00000030   (each value latches)
40ac (cqcnt)   = 00000000     no matter which
0c8..0dc       = all zero
```

CAM_A survived (still streaming afterwards), so this is not a lock-up. The one
new piece of information is an interrupt status that had never been seen before:

```
st = 0x1041 = VS | SOF | bit12
```

bit12 is `CQ_VS_ERR_ST` in the vendor header. **The CQ subsystem is alive enough
to report a session VS error but never executes a descriptor.** So the blocker
is no longer "we do not know what to write" — we know exactly what the vendor
writes, and the engine still will not run.

### The complete interrupt picture from b522

With the `status_seen` bug fixed, the whole session's status vocabulary is:

| `st` | bits | meaning |
| --- | --- | --- |
| `0x0043` | VS, TG1, SOF | normal per-frame when the TG is lined up |
| `0x0041` | VS, SOF | same frame, TG1 already retired |
| `0x0002` | TG1 | TG-only tick |
| `0x1041` | VS, SOF, CQ_VS_ERR | only after arming a CQ thread |

`noack` stayed 0 throughout, so every interrupt carried a real status.
**`bit14` (`HW_PASS1_DON`) and `bit23` (`DMA_ERR`) never appeared once.** The TG
is healthy; the ISP pipeline between the TG and IMGO produces nothing, and it
never even reports an error trying.

## 8e. What is left, and how to capture it (the APB write trace)

**A was executed and is a clean null.** The vendor's own 275-descriptor CTL-page
init record (record 451 of the recording, with `0x0220` dropped and `0x0214`
rewritten to our own buffer) was loaded with `cqfill` — `cqdump` confirms
`count=275 size_bytes=2200` — and armed with `cqsched` while a capture was live
(`tg=90900203`, `irq_count=763`, `0x210` reads back `0x21` so the arm definitely
took). `cqcnt` stayed `0`, and `0x0c8..0x0dc` stayed zero.

So the CQ engine does not execute **even with the vendor's real payload**. The
one error it ever raises is `CQ_VS_ERR` (bit 12), which means the VS event the
thread is waiting for never arrives as far as the CQ block is concerned.

### What is still missing is write *order*, and that needs the APB trace

We have the register values (all 132 diffs replayed), and we have the CQ payload.
What no snapshot can show is the **sequence** in which the HAL writes the
start-up registers over mmap — `0x200`, `0x210`, `0x218`, `0x214`, `0x074`, and
anything in `0x0C0..0x0FF` — and that ordering is the only remaining difference
between the two stacks.

Four reasons a snapshot cannot answer it:

1. Transients. A value written and cleared within one frame is invisible at any
   sampling rate a userspace snapshotter can reach over `/dev/camera-isp`.
2. Ordering. `0x210` is documented in this driver to start the thread, so
   writing it before `BASEADDR`/`SIZE` would run against whatever was there.
3. Values that only appear once, at stream start, on one of the ~10 threads.
4. `0x0C0..0x0DC` is CQ-only, so it never appears in an APB snapshot even when
   it matters.

### Option 0 (try this before writing any new code): the recorder already exists

`mt6833-port/patch_isp_wr32_v2.py` already instruments the vendor kernel's
`ISP_WR32` macro and exposes the log at `/proc/isp_writes`:

```
python3 patch_isp_wr32_v2.py            # patch camera_isp.c in the vendor tree
python3 patch_isp_wr32_v2.py --revert   # restore from .orig
```

Interface: `cat /proc/isp_writes` prints `#ISPWR n=<count>` plus `#base <mod>
<va>` lines and then `mod offset value` rows; `echo c > /proc/isp_writes` clears,
`echo 0/1` pauses and resumes.

Procedure on Android:

```
echo c > /proc/isp_writes      # clear, camera not yet running
# ...open the camera app, wait for preview, take one shot...
cat  /proc/isp_writes > /data/local/tmp/wr.txt
```

The open question this answers in one shot: **do the HAL's streaming writes go
through `ISP_WR32` at all?** Two outcomes, both useful:

- If `0x074`, `0x200`, `0x210`, `0x218` and `0x214` show up in order, the trace is
  complete and the ordering question is answered without touching the kernel.
- If they do not, that confirms the HAL writes the window directly over `mmap`,
  and Options 1/2 below become necessary. The presence of the driver's own init
  writes in the same log is the control that tells the two cases apart.

`ispcap/isp-1121-*.txt` are already `/proc/isp_writes` dumps from an earlier
session, so the cost of this is one Android boot rather than a kernel project.

**A caveat worth knowing before relying on it.** Those dumps are in the v2
`<mod> <offset> <value>` format, and grepping the 5317-entry
`isp-1121-222831.txt` for the CQ start registers returns **zero** rows — no
`0x074`, no `0x200`, no `0x210`. Either the HAL's start writes never pass
through `ISP_WR32` (the expected answer, and the reason Options 1/2 exist), or
the offset encoding has to be decoded before that can be concluded. Decode the
encoding first (match `#base <mod> <va>` against `isp_devs[]`) or the negative
result will be misread.

### Option 1 (preferred): write-protect fault tracer

Patch the vendor kernel's `/dev/camera-isp` `mmap` handler so the register
window is mapped **read-only**, and add a fault handler that logs the write
before granting access.

```
camera_isp.c  ->  ISP_Mmap()
    after remap_pfn_range():
        vma->vm_flags &= ~VM_WRITE;
        vma->vm_ops = &isp_trace_vm_ops;      /* custom fault handler */

isp_trace_vm_ops.fault():
    /* vm_fault->address is the register being written */
    decode the store at regs->pc (arm64 str/strh/stp, x0..x30) to recover
    the value; log "isptrace pc addr value" via printk_ratelimited;
    then set VM_WRITE | VM_SHARED on the vma and return VM_FAULT_RETRY.
```

- The store immediately retries and succeeds, so the HAL does not notice.
- Faults repeat per page; keep a `bool seen[16]` bitmap if the log gets noisy,
  but for a start-up trace you want every write, not just the first per page.
- Instruction decoding is ~80 lines: `str wN,[xM,#imm]` and `str xN,[xM,#imm]`
  are the only forms the HAL uses for 32-bit register writes; `stp` shows up
  for paired writes to adjacent registers.
- Fallback if decoding gets hairy: log only the address, and take a snapshot
  immediately after each fault. The address sequence alone identifies which
  register the CQ start depends on.

### Option 2 (cheap, do this first): 1 ms differential snapshots at stream start

`ispcap` already takes full snapshots. Take one every ~1 ms for the first
200 ms after `start_streaming`, and diff consecutive snapshots:

- Persistent values show up directly (this is how `0x210 = 0x21`,
  `0x218 = 0xdb8`, `0x200 = 0x112` were found).
- Shorter transients may still be caught, because the ISP's own register file
  holds values for at least a few bus cycles.
- Cheap enough to run before committing to the kernel patch, and it costs one
  Android boot rather than a kernel build.

### What to look for in either trace

1. **`0x074` (`CTL_START`)** — is it written at all, with which bit, and before
   or after `0x210`?
2. **`0x200` / `0x210` / `0x218` / `0x214`** — exact order and whether `0x210`
   is written twice (once to arm, once to start).
3. **`0x0C0..0x0FF`** — anything written over APB here would contradict the
   "CQ-only" finding and would be the actual DMA gate.
4. **`0x0D8` vs `0x014`** — whether the HAL ever writes `0x014` at all while
   streaming.
5. **CAMSYS `0x1a00xxxx`** — the vendor's own `ISP_Halt_Mask()` stub means some
   of `CAMSYS+0x120` semantics are still guesswork; a trace shows whether the
   HAL (or anything else) writes it.

## 8f. The vendor start-up sequence, finally captured

`patch_isp_regs_v3.py` added a `/proc/isp_regs` node to the vendor kernel (read a
window of any `isp_devs[]` entry, or write one register through `ISP_WR32`).
With the window set to `mod 7` (= `cam1` = CAM_A) `off 0` `n 256` and a shell
loop `cat`-ing it while the camera app started, 400 snapshots at roughly 10 ms
spacing pin the transition down to one sample. Compressed timeline:

```
004: 00000000 x67 -> 00100401 x9  -> 0516ffef x324
014: 00000000 x76 -> 000bf785 x324
018: 00000000 x76 -> 00000308 x324
07c: 00000000 x67 -> 00000002 x333          <- never changes again
200: 00000000 x67 -> 00000012 x1 -> 00000112 x332
210: 00000000 x67 -> 00000010 x9 -> 00000021 x324
218: 00000000 x67 -> 00000db8 x333
214: rotates per frame among ff693000 / ff682000 / ff671000 / ff660000 / fa5fc000 / fa609000
0d8: cycles per frame   000bf785 / 000bf385 / 00000000 / 0000f781 / 000ae385 ...
```

Four things in there change the picture.

**1. The CQ is enabled in two steps, and we only ever wrote the second.**
`0x200` goes `0x12` first and becomes `0x112` one sample later; `0x210` sits at
`0x10` for nine samples before becoming `0x21`. Every experiment in this
document wrote `0x112`/`0x21` directly, which is the *running* state of a thread
that was never armed. That is a concrete, untested explanation for `cqcnt`
staying at zero.

**2. `0x074` (`CTL_START`) is never written at all** — not once, in 400
snapshots. The whole `CTL_START` line of investigation can be dropped.

**3. The order is opposite to ours.** `CTL_DMA_EN`/`CTL_DMA2_EN` appear **76
samples after** the CQ is up. We always enabled the DMAs first and then tried to
start the CQ.

**4. `0x07c` (`CTL_SW_CTL`) stays at `0x2` for the whole session.** Our bring-up
sequence writes `0 → 1 → 4 → 0` twice and therefore ends at **0**.

### `0x07c` and `0x0c8-0x0dc` are CQ-maintained, not statically writable

Writing `0x07c = 0` while streaming has no effect: it reads back as `2` within a
second and `0x0d8` keeps cycling. With the camera stopped, the whole
`0x0c8-0x0dc` block reads zero and a write to `0x0d8` does not stick either. So
these are per-frame state maintained by the CQ engine, not enable bits.

That also retires the long-standing "the DMA enable is accepted but never
latched" reading: `0x0d8` was never meant to be a latch. It is rewritten every
frame as part of the AEB cycle.

### The next experiment

On mainline, drive the CQ in the vendor's order instead of jumping to the end
state:

```
07c = 2                     CTL_SW_CTL
218 = 0xdb8                 THR0 size
214 = <base>                THR0 base
200 = 0x12, 210 = 0x10      arm
   ... one frame later ...
200 = 0x112, 210 = 0x21     run
014 = 0xbf785, 018 = 0x308  DMA enables, *after* the CQ is up
```

Then watch `cqcnt (0x40ac)`. If it moves, the ring will execute and the
per-frame program will start writing `0x0d8`, `0x214` and `0x054` on its own.

### The staged sequence was tried on b522 and does not help

Reproduced exactly, with the vendor's own 275 descriptors already in the ring:

```
07c = 2                 -> reads back 2                         ok
218 = 0xdb8, 214 = 0xfe000000                                   ok
200 = 0x12, 210 = 0x10  -> arm
   (1 s)
200 = 0x112, 210 = 0x21 -> run                                  ok, both latch
014 = 0xbf785, 018 = 0x308                                      ok
cqcnt (0x40ac) = 00000000                                        no
0c8..0dc = all zero                                              no
```

`cqdump` confirms `count=275 size_bytes=2200` in the coherent buffer,
`tg_inter_st = 0x75750203` confirms the TG is producing, and the interrupt
status set is the usual `0x43 / 0x41 / 0x02` — the TG is fine, the CQ never
raises `CQ_VS_ERR` this time either.

Two more variables were eliminated in the same session:

- **Clearing every CAMSYS clock gate** (`camraw/camsys` → `0x1a000000 = 0`,
  `CG_CON` goes `0003ca3a` → `00000000`) and repeating the staged sequence:
  `cqcnt` still 0. This is the fix that made CAMSV start delivering interrupts,
  so it was the best remaining candidate.
- **Every `0x210` encoding** with `0x200 = 0x112`: `0x01 0x09 0x05 0x00 0x41
  0x61`, plus the earlier `0x10 0x11 0x21 0x31 0x20 0x30 0x18`. All zero.

The CQ engine therefore does not execute on this tree for any combination of
descriptor payload, CTL encoding, `CTL_SW_CTL` value, clock-gate state or
programming order we can produce. Everything upstream of it — sensor, CSI2,
SENINF mux, cammux, TG — is demonstrably working, and the vendor's exact payload
is in the ring. Whatever is missing is not in the register file.

## 8g. The GCE path was never executing either

Section 8a listed "GCE subsystem writes are impossible in this tree because the
DT has no `mediatek,gce-subsys` table" as the reason to skip CMDQ. That reading
was too generous: it suggested the transport worked and only the address
translation was missing. It does not work at all.

Control experiment, against `IMGO_XSIZE (0x482c)` — a register that is
unambiguously writable:

```
echo "1a03482c 00001234 0" > $DB/gcepa     -> reads back 0x00000a27   (no effect)
echo "482c 00005678"        > $DB/poke      -> reads back 0x00005678   (works)
```

`camraw/gcepa` uses `cmdq_pkt_write_pa()`, which is a **physical-address** write
and needs no subsys table, so this is a real test of the transport. It fails.

The mailbox layer itself is fine — `/sys/kernel/debug/mailbox/10228000.mailbox`
shows `12: 1a030000.camraw`, so camraw does own GCE thread 12 (`mbox_xlate`
takes `args[0]` as the thread index and `args[1]` as priority, and the DT entry
is `<&gce 12 8 0>`). So the packet is handed to a real channel and simply never
runs — a clock, thread-start or completion problem inside the GCE block.

Two consequences:

- **Every earlier "GCE made no difference" observation is void**, including the
  0x0d8/0x0c8 GCE writes in this session. They proved nothing about the CAM_A
  register block; they only proved the GCE was asleep.
- Reading `dmesg` over this console is not workable for interactive debugging.
  `dmesg | wc -l` reports 1846 lines and `dmesg | grep … > file` writes 9, but
  neither `head` nor `tr` nor `od` can get the *contents* back out of the file.
  Kernel output is only visible live, during boot. Any new diagnostic has to
  expose its own readback.

b523 therefore adds `camraw/gcedbg` (0444): it reports whether the CMDQ client
exists, the last `mbox_send_message()` return value, the GCE thread 12
`en/st/cur/end` registers, and the CAM_A registers that matter
(`0x200/0x210/0x214/0x218`, `0x004/0x014/0x07c`, `cqcnt`, `0x0d8`) plus the
coherent buffer address — all readable straight from debugfs.

### What gcedbg shows: the packet runs, the write does not land

Baseline on b523 right after boot:

```
cmdq=present send_ret=0 gce_regs=mapped
th12 en=00000000 st=00000000 cur=dfffffff end=06e02e40
cam_a 200=00100010 210=00000010 214=00000000 218=00000000
cam_a 004=00000000 014=00000000 07c=00000002 cqcnt=00000000 0d8=00000000
```

Then `echo "1a03482c 00001234 0" > gcepa`:

```
cmdq=present send_ret=0 gce_regs=mapped
th12 en=00000000 st=00000000 cur=00000000 end=00000000     <- registers got cleared
cam_a ... unchanged
482c reads 00000000                                        <- the 0x1234 never landed
```

So: `mbox_send_message()` returns success, and the thread registers go from
uninitialised garbage to zero, i.e. **the packet really is consumed by the GCE**.
The register write inside it just goes somewhere else.

`cmdq_pkt_write_pa()` is implemented as `cmdq_pkt_assign(SPR0, HIGH(pa))` followed
by `cmdq_pkt_write_s_value(SPR0, LOW(off), val)`. If `CMDQ_CODE_ASSIGN` is not
supported by this GCE, SPR0 stays zero and the write goes to physical
`0x0000482c` instead of `0x1a03482c` — which fits the symptom exactly.

Sweeping the `subsys` operand of plain `cmdq_pkt_write()` across indices 0..31
and watching `0x482c` for a change found no match either, so the GCE's internal
subsys table (programmed by the secure bootloader, not by our DT) does not
expose CAMSYS at any low index we can guess.

**This does not matter for the camera.** GCE was only ever a possible way to
poke the `0x0c8-0x0dc` block, and 8f established that those are per-frame values
maintained by the CQ engine, not static enables. Writing them by any master
would not start anything. The CQ engine has to run, and it does not.

## 8h. MTK's own `camsys` module — the reference implementation, and it still does not start

`SantiPT007/kernel_xiaomi_mt6833` (branch `camellia-6.6`) is a 6.6 vendor tree
that carries `vendor/mediatek/kernel_modules/mtkcam/camsys/`. That is MTK's
CQ/ISP camera kernel module, which the 4.14 drop this port is based on does not
contain. It is the closest thing to a reference for how the CQ engine is
supposed to be driven, and it was not consulted until late.

It only has `isp7_1`, `isp7s`, `isp7sp` and `isp8` — no ISP 3.0 — so it can not
be transplanted. But the register map is isomorphic to ours with a constant
delta, and the programming sequence is generation-independent:

| ISP 7s (`mtk_cam-raw_regs.h`) | evergo / ISP 3.0 | delta |
| --- | --- | --- |
| `REG_CAMCQ_CQ_EN` 0x400 | 0x200 | -0x200 |
| `REG_CAMCQ_CQ_THR0_CTL` 0x410 | 0x210 | -0x200 |
| `REG_CAMCQ_CQ_THR0_BASEADDR` 0x414 | 0x214 | -0x200 |
| `REG_CAMCQ_CQ_THR0_DESC_SIZE` 0x41C | 0x218 | -0x200 |
| `REG_CAMCTL_START` 0xB0 | 0x074 | — |
| `REG_CAMCTL_MISC` 0x60 | 0x054 | — |

Bit definitions (`mtk_cam-mraw-regs.h`, `mtk_cam-raw_regs.h`):

```
CQ_DB_EN               BIT(4)   CQ_EN
CQ_DB_LOAD_MODE        BIT(8)   CQ_EN
CQ_THR0_EN             BIT(0)   CQ_THR0_CTL
CQ_THR0_MODE_IMMEDIATE BIT(4)   CQ_THR0_CTL
CQ_THR0_MODE_CONTINUOUS BIT(5)  CQ_THR0_CTL
CAMCTL_DB_EN           BIT(4)   CTL_MISC
CAMCTL_DB_LOAD_FORCE   BIT(5)   CTL_MISC
CAMCTL_CQ_THR0_START   BIT(0)   CTL_START
```

With those it is possible to decode, exactly, what the vendor stack does:

```
0x200: 0x12  -> 0x112      CQ_DB_EN, then CQ_DB_EN | CQ_DB_LOAD_MODE
0x210: 0x10  -> 0x21       CQ_THR0_MODE_IMMEDIATE, then CQ_THR0_EN | MODE_CONTINUOUS
0x054: 0x00360075          CAMCTL_DB_EN | CAMCTL_DB_LOAD_FORCE
```

**and `apply_cq()` shows the per-frame submission:**

```c
writel(dmaaddr_lsb(main), base + REG_CAMCQ_CQ_THR0_BASEADDR);
writel(dmaaddr_msb(main), base + REG_CAMCQ_CQ_THR0_BASEADDR_MSB);
writel(cq_size,           base + REG_CAMCQ_CQ_THR0_DESC_SIZE);
writel(FBIT(CAMCTL_CQ_THR0_START), base + REG_CAMCTL_START);
```

**`0x074` *is* the CQ start after all.** Section 8f concluded it was never used,
but that conclusion came from the CQ descriptor recording, and a descriptor can
not trigger its own engine — the write has to come over APB. It simply was not
in the recording because the recording only captures CQ payload.

Reproducing all of it on b523 — base, size, staged `CQ_EN`/`CQ_THR0_CTL`,
`0x074 = CQ_THR0_START` and the `CTL_MISC` double-buffer toggle, with the
vendor's 275 descriptors in the ring and a live stream — still leaves `cqcnt` at
zero, `0x0c8..0x0dc` at zero, and `CTL_EN` at our own value rather than the
`0x00100401` the descriptor would have written. **MTK's own published sequence
does not start the engine on this tree either.**

That is the strongest form the negative result can take: it is no longer "we
do not know how to program it". The remaining possibilities are that ISP 3.0
differs from ISP 7s in a way this delta cannot express, or that the engine needs
something the non-secure world cannot provide.

**Known nuisance:** running `grep` directly on
`/sys/kernel/debug/mtk-seninf/dump` prints the matching lines and then dieswith `Segmentation fault`. The dump is text, so slicing it with
`dd bs=256 skip=N` does *not* map to register offsets either (each line is
about 17 bytes) — `grep '^0554 ' dump` is the right way to read one register,
and the segfault afterwards is a driver bug worth fixing later.

`IMGO` and its neighbours at `0x4050..0x407c` read `0xffff0000` — the block is
unimplemented, so `imgo_err` is a meaningless health signal. It has misled
several sessions. Use `cqcnt` / `frame` instead.

**About CAMSV's `iommus`:** the node carries `iommus = <&iommu 0x200>`, and
`MTK_M4U_ID(larb, port) = (larb << 5) | port`, so `0x200` decodes to **larb16
port 0** — CAM_A's IMGO port, not a CAMSV port. That looks wrong, but the
vendor port table (`mt6833/include/mach/mt_iommu_port.h`) lists only
`L13_CAM_CAMSV4/5/6` at larb13 ports 6-8 and has **no CAMSV3 entry at all**, so
there is no documented correct value to change it to. Leave it alone until the
vendor's CAMSV3 DMA path is understood.

### 7b. CAM_A: the CQ engine never runs

This is the real wall, and it is fully documented in the `.rst`. Condensed:

- The ISP path genuinely needs the CQ engine: the per-frame `IMGO_BASE_ADDR`
  comes from a CQ descriptor. A non-executing CQ means no capture no matter how
  correct the static registers are.
- **Seven** descriptor encodings tried, all fail. `cqcnt` (0x40ac) stays 0 and
  `CQ_THR0_CTL` keeps whatever was written — nothing consumes the ring.
- The vendor's own HAL sequence was recovered from an ispdbg trace and replayed
  verbatim (`0x200=0x112`, `0x210=0x10`, `0x214=iova`, `0x218=0xdb8`,
  `0x210=0x11`, then `0x210=0x21` per frame). Still nothing executes.
- Clock gating ruled out: `CG_CON` walked from `0x000fff3a` all the way to
  `0x00000000`, plus `CAMSYS_SW_RST` written 0. No change.
- Power domains and IOMMU are already correct in DT (`power-domains`
  `<CAM_RAWA>, <CAM_RAWB>`, `iommus` `<&iommu 0x200>, <&iommu 0x202>`; 0x202 is
  the CQ descriptor ring).
- `CTL_RAW_INT_EN` (0x0100) = `0x00877c73`, so `HW_PASS1_DON_ST` (bit 14) *is*
  enabled — the interrupt simply never fires.
- GCE submission (both subsys and physical-address mode) gives identical
  results. The block does not discriminate between AP and GCE writers; it is
  simply not running.

**Leading hypothesis: the CQ engine is never started, and it is not the
transport.** The SMI/IOMMU path was investigated in detail (7b) and then
measured on hardware — it is **not** the blocker. The chain of register-level
facts that made it look plausible is kept in 7b so it does not get re-derived.

What is established instead (all measured on b518, 2026-11-22):

- `mtk_camraw.c` was missing runtime PM; adding it makes
  `pm_runtime_active(camraw)` true and larb16's `NONSEC_CON` readable.
- larb16 port 0 (`IMGO`) and port 2 (`CQI_R1`) then read `0x00000001`, i.e.
  `F_MMU_EN` set, bank 0 — matching `single_domain.iova_base = 0`.
- **But ports 1 and 3, which no driver ever configured, also read
  `0x00000001`.** So `F_MMU_EN` is a hardware/LK default, not something
  `mtk_smi_larb_resume()` established. The MMU was enabled all along.
- With the port confirmed translated, arming the CQ with the IOVA still gives
  `cqcnt = 0`, `irq_count = 0`, `int6x = 0`, and `0x214` keeps whatever was
  written. Same for a physical address, and same for the swapped word order.

So the ring is never consumed even when the transport is provably fine. The
engine is inert for a reason that is **not** address translation.

### 7b. The SMI/IOMMU suspicion, and why it is wrong

This was investigated hard enough to be worth writing down, because the
reasoning is sound and fails only on one hardware detail.

**The chain that made it plausible:**

1. The CQ engine reads its descriptors through **larb16 port 2** (`CQI_R1`);
   IMGO is larb16 port 0. The DT says so: `iommus = <&iommu 0x200>, <&iommu 0x202>`
   (`MTK_M4U_ID(larb, port) = (larb << 5) | port`).
2. `mtk_iommu_config()` sets `larb_mmu->mmu |= portid_msk` when a consumer
   attaches, and `mtk_iommu_of_xlate()` adds
   `device_link_add(consumer, larb, DL_FLAG_PM_RUNTIME | DL_FLAG_STATELESS)`.
3. `mtk_smi_larb_resume()` is the **only** caller of `config_port()`, and
   `config_port()` is the **only** thing that writes `F_MMU_EN` into
   `SMI_LARB_NONSEC_CON(id)` (`0x380 + id*4`, `F_MMU_EN = BIT(0)`).
4. `mtk_smi_larb_mt6779.larb_direct_to_common_mask = BIT(4) | BIT(6) |
   BIT(11) | BIT(12) | BIT(13)`: larb13 is in it (its `config_port` returns
   immediately), larb16/17 are not.
5. `mtk_camraw.c` had **no** runtime PM of its own — only the GCE client's. So
   nothing ever resumed larb16, so `config_port()` never ran.

**Where it breaks.** Runtime PM was added to camraw, and on b518:

```
consumer pm: active
port0 380 = 00000001  mmu_en=1
port1 384 = 00000001  mmu_en=1      <- never configured by any driver
port2 388 = 00000001  mmu_en=1      <- CQI, the one that matters
port3 38c = 00000001  mmu_en=1      <- never configured by any driver
```

`larb_mmu->mmu` for larb16 can only ever be `BIT(0) | BIT(2)` (camraw's two
`iommus`, plus camsv3's bogus `0x200` which is port 0 again), so ports 1 and 3
are outside the loop in `config_port()`. They cannot have been written by Linux
at all — yet they read `0x1` too. **`F_MMU_EN` is a default, not something
`config_port()` establishes.**

Where the default comes from: it is the boot chain. The vendor kernel's own SMI
driver under `drivers/misc/mediatek/smi/mt6833/` contains no `NONSEC_CON` or
`MMU_EN` write either, and there is no LK source in the tree — so LK/ATF sets
those bits before Linux starts. Practical consequence: **SMI port MMU enable is
not a mainline responsibility on this device**, and any effort spent modelling
it in `mtk-smi` is wasted.

And with the port provably translated, the CQ still does not execute:
`cqcnt = 0`, `irq_count = 0`, `int6x = 0`, `0x214` unchanged.

**Still true and still worth fixing** (they are real bugs even though they are
not the blocker): `camsv3`'s `iommus` points at larb16 port 0 instead of a
larb13 port, and larb16/17 are missing the `SCP_SYS_CAM_RAWA`-style clock that
the vendor DT provides. See 8a steps 3 and 4.

**Useful side effects of the investigation, keep them:**

- `mtk_camraw.c` now enables runtime PM, so larb16 is actually clocked while
  camraw does DMA. That is correct driver structure regardless of CQ.
- `/sys/kernel/debug/camraw/larb` prints the consumer PM state, larb16
  `NONSEC_CON` for ports 0..3 with the decoded `mmu_en` bit, and the IOVA and
  physical address side by side. That is what made the measurement above
  possible, and it took one flash.
- `0x700` **is** usable as a "did the CQ write" target after all: poking
  `0xdeadbe01` reads back `0x0ead0e01`, i.e. only bits 30 and 13 are masked,
  everything else sticks. The original value there is `0x03050298`, so the
  signal is unambiguous.

**Why the MT6895 mainline port still does not transfer.** `MT6895-Mainline/linux`
imports MTK's own driver tree wholesale instead of reimplementing it, and it
works because ISP 7.1 has kernel-side CQ support. Its `initialize()` needs
`REG_SCQ_START_PERIOD` and `CQ_SUB_THR0_CTL` — **neither exists in MT6833's
`cam_regs.h`**. Their CQ is also executed by the GCE. So the code is not
reusable even though the approach is.

**Bottom line:** every experiment below was run with the larb port in the same
unconfigured state (7b), so the register-level search space is exhausted but the
*transport* was never actually varied. Move to section 8a before porting
anything.

---

## 8. Do not re-run these

Every one of these was tested on hardware and failed. Re-testing them costs a
build and a flash each time.

| Attempt | Result |
|---|---|
| 7 CQ descriptor encodings | no execution |
| `0x200` SCQ bit cleared / bit 28 set | no change |
| `CG_CON` walked to `0x00000000` | no change |
| `CAMSYS_SW_RST` written 0 | no change |
| Vendor HAL CQ sequence replayed verbatim | no execution |
| `CTL_RAW_INT6_EN` = 1 | no completion |
| GCE PA-mode submission of the same sequence | no execution |
| ISP 7.1's SCQ / SUB-CQ registers | **do not exist on MT6833** |
| `IMGO_XSIZE` rewritten to the measured 5100-byte line | no change |
| `IMGO_CON` bit 31 cleared | no change |
| Clearing `CAMCQ_CQ_EN` bit 20 | harmless, insufficient |
| Reading the vendor's `CQ_THR0_BASEADDR` to recover its ring | buffer already recycled; you get stream data |
| CAMSV pointed at the 4080x3072 main stream | off-design, no data |
| VF-on extra handshake | `TG_VF_CON |= 1` is the whole step |

**Do not treat this table as proof that those mechanisms are sound.** Every row
was measured while larb16 was never runtime-resumed (7b). That turned out not
to matter, but it was not known at the time.

| ~~SMI / LARB as the missing piece~~ | **ruled out by measurement (2026-11-22)** — the nodes were in DT, runtime PM was added to camraw, larb16 ports read `F_MMU_EN = 1`, and the CQ still does not execute. See 7b. |

### Method warning

Every CAMSV experiment must be validated against `tg_vf_con` **before** its
`don` result means anything. Poking `TG_SEN_MODE` (0x130) or `TG_VF_CON`
(0x134) mid-stream disables the TG — the written bit 0 reads back cleared — and
then an idle counter looks exactly like a failed hypothesis.

---

## 8a. Where to go next

Steps 1 and 2 were **done and measured on b518 (2026-11-22)**. Their outcome
closed the SMI/IOMMU line of enquiry; steps 3 and 4 are still open, and neither
is expected to fix CQ.

### Closed: the transport

**Step 1 — no rebuild, done.** Armed the CQ with the physical address from
`physaddr` (ring written into `physbuf` through the `physbuf` debugfs file)
instead of the IOVA. Result: `cqcnt = 0`, `irq_count = 0`, no IOMMU fault in
`dmesg`. Same with the descriptor word order swapped.

**Step 2 — one build, done.** `mtk_camraw.c` now calls `pm_runtime_enable()`
plus `pm_runtime_resume_and_get()` in probe, after `platform_set_drvdata()`,
and puts/disables on remove, so the larb16 device link does fire
`mtk_smi_larb_resume()` → `config_port()`.

A read-only knob was added to observe the result:

```
/sys/kernel/debug/camraw/larb
```

It prints the consumer's runtime PM state, `NONSEC_CON` for larb16 ports 0..3
with the decoded `mmu_en` bit, then the IOVA and the physical address side by
side. Register encoding, for cross-checking by hand:
`SMI_LARB_NONSEC_CON(id) = 0x380 + id*4`, `F_MMU_EN = BIT(0)`, so larb16 port 0
is `0x1a00f380` and port 2 is `0x1a00f388`.

Measured on b518:

```
consumer pm: active
port0 380 = 00000001  mmu_en=1
port1 384 = 00000001  mmu_en=1      <- no driver ever configured this port
port2 388 = 00000001  mmu_en=1
port3 38c = 00000001  mmu_en=1      <- no driver ever configured this port
```

Ports 1 and 3 are outside `larb_mmu->mmu` for larb16 (only bits 0 and 2 are ever
set there), so they cannot have been written by Linux — **`F_MMU_EN` is a
default**. The MMU was enabled all along, and with it enabled the CQ still does
not execute. Conclusion: transport is not the blocker. See 7b.

### Still open

**Step 3 — `camsv3`'s `iommus`: do not touch it yet.** See the refutation under
Step 5 — the vendor port table has no CAMSV3 entry, so the obvious "fix" to
`0x1a6` would be CAMSV4's port. The current value (`0x200` = larb16 port 0,
`L16_CAM_IMGO_R1_A`) is unexplained rather than known-wrong.

**Step 4 — camera SMI sub-commons and larb clocks: partly impossible.** The two
sub-commons (`cam_smi_subcom@1a00c000` / `@1a00d000`, both
`mediatek,smi_common`-compatible, clocked from `SCP_SYS_CAM`) *can* be modelled —
`mediatek,mt8195-smi-sub-common` and `mtk_smi_sub_common_mt8195` in
`drivers/memory/mtk-smi.c` are the templates. The larb clock cannot: see the
refutation under Step 5. Neither change affects CQ.

Keep the section 9 rule throughout: the MM SMI common must stay
`pm-always-on`, and `grep ovl /proc/interrupts` must keep climbing.

**Step 5 — attempted, and it is now exhausted at the register level.** The
vendor's whole CAM_A bring-up was extracted from
`drivers/misc/mediatek/cameraisp/src/mt6853/camera_isp.c` and replayed on
hardware through the `poke`/`camsys` knobs, in one pass, with every write
verified by readback:

| Piece | Vendor source | Result |
|---|---|---|
| `ISP_Reset()` handshake | `CTL_SW_CTL` 0 → 1 → poll bit1 → 4 → 0 | runs; bit 1 is permanently 1, state unchanged |
| `CTL_EN/EN2/EN3` | 0x004 / 0x008 / 0x00C = `0516ffef` / `3a3ffd88` / `01ebb01e` | all stuck |
| `CTL_DMA_EN`, `CTL_DMA2_EN` | 0x014 = `0bf785`, 0x018 = `308` | stuck (both were 0 at boot) |
| `CQI_R1/R2` windows | 0x5448 `802a0022`, 0x5458 `80000040`, 0x545C `00200018`, 0x5460 `00100008`; same +0x30 for R2 | stuck |
| `CAMSYS HALT1-4_EN`, `HALT*_SEC_EN`, `HALT4_3RD_EN` | 0x350-0x36C, 0x3BC | stuck |
| descriptor ring + `CTL_START` (0x074) bit 0 | `CQ_THR0_CTL` = `0x21` | `ctnc` unchanged; `CTL_START` reads back 0 |

Still `cqcnt = 0`, `irq_count = 0`, `int6x = 0`, and `0x700` keeps its resting
value. So every register the vendor kernel touches on CAM_A has now been
written on this board, in the vendor's order, and the CQ thread still does not
consume its ring.

**Register-map corrections that came out of this** (the old notes had them
shifted by one): `CTL_EN` is **0x004**, `CTL_EN2` **0x008**, `CTL_EN3` **0x00C**;
`0x000` is not `CTL_EN` and only accepts bit 0. `CTL_TWIN_STATUS` is 0x00A8, so
a readback of `0x000000ff` from 0x0A8 is twin status, not a debug port.
`DBG_SET`/`DBG_PORT` (0x0A0/0x0A4) read back 0 and are not usable.
`CAM_REG_CAMCQ_CQ_CTL` bit layout: bit 0 `CQ_EN`, bits 4-5 `CQ_MODE`, bit 8
`CQ_DONE_SEL` — so `0x21` is EN + MODE 2 / continuous, which is what we send.
Also note the vendor kernel **never writes 0x218** (there is no SIZE macro in
`cam_regs.h`); only the HAL does, per the trace. Our SIZE write is therefore not
evidence of a mistake, just not something the kernel side does.

### Two proposed DT fixes that do not survive contact with the vendor tables

Both were suggested in review and both are wrong on inspection — recording them
so nobody applies them:

- **`camsv3`'s `iommus` → `0x1a6`?** `0x1a6` is larb13 port 6, which
  `mt6833/include/mach/mt_iommu_port.h` names `L13_CAM_CAMSV4`. The vendor port
  table has `L13_CAM_CAMSV4/5/6` at 13:6-8 and **no CAMSV3 entry at all**. So
  there is no known correct larb13 port for CAMSV3, and `0x200` (larb16 port 0,
  `L16_CAM_IMGO_R1_A`) cannot be "corrected" to a documented value. Leave it
  until the vendor's CAMSV3 DMA path is understood.
- **larb16/17 clocks.** The vendor lists `SCP_SYS_CAM_RAWA` as a *clock*; in
  mainline `scpsys` is `"mediatek,mt6833-scpsys", "syscon", "simple-mfd"` and
  its `spm` child has `#power-domain-cells` but **no `#clock-cells`**, and
  `mtk-scpsys.c` registers no clock provider for mt6833. So the vendor clock
  cannot be described here at all. The modelable equivalent, if anyone wants to
  pursue it, is `power-domains = <&spm MT6833_POWER_DOMAIN_CAM_RAWA>` on
  larb16 and `..._CAM_RAWB>` on larb17 — unverified, and it will not fix CQ.

### Levers confirmed working on b518

- `0x700` **is** a usable "did the CQ write anything" target: poking
  `0xdeadbe01` reads back `0x0ead0e01` (only bits 30 and 13 are masked) and the
  resting value is `0x03050298`, so a descriptor aimed there is unmistakable.
- `0x200` sits at `0x00100010` (bit 4 + SCQ bit 20) and nothing written to it
  so far changes the outcome.
- `CAMSYS CG_CON` reads `0x000fff3a` at probe on b518 — different from both the
  `0x3ea3a` this board was documented at and the vendor's `0x3da3a`. Treat the
  "clear bit 13" note in section 6 as conditional on that older value; with
  `0x000fff3a` every gate bit is already set.

---

## 9. Landmine: camera work can kill the display

**This is the single most important thing in this document.**

`smi_common@14002000` is the **MM** SMI common. `OVL0 -> RDMA0` fetch pixels
through it, and mainline mtk-drm never takes an SMI larb —
`grep -rn mtk_smi drivers/gpu/drm/mediatek` is empty. So nothing kept the
common powered on behalf of the display: the first camera larb that probed and
then went idle let it autosuspend, which runs
`mtk_smi_common_suspend() -> clk_bulk_disable_unprepare()` and gates
`CLK_MM_SMI_COMMON` / `CLK_MM_SMI_GALS`.

Symptom: OVL0 raises ~16 frame-complete interrupts and then goes silent for
good, RDMA0 never completes a frame, every later commit dies in
`[CRTC:57:crtc-0] vblank wait timed out`, and the panel shows solid colour
blocks or nothing. `echo 0 > /sys/class/graphics/fb0/blank` times out too, via
`fb_blank_from_user -> drm_fb_helper_blank -> drm_client_modeset_dpms ->
commit_tail_rpm -> drm_atomic_helper_wait_for_vblanks`.

The timestamps name the culprit:

```
[1.749687] evergo: ovl irq#17
[1.760248] mtk-camraw 1a030000.camraw: enabled 10 clocks
[1.775154] mtk-camraw 1a030000.camraw: cmdq client ready
```

`drivers/gpu/drm/mediatek` is **byte-identical** between the working and broken
builds. If the display breaks after a camera change, do not go looking there.

### The fix

A DT opt-in property, so a bus whose consumers are not modelled in Linux never
powers itself down:

```dts
smi_common: smi@14002000 {
        ...
        mediatek,pm-always-on;
};
```

`mtk_smi_common_probe()` honours it with `pm_runtime_resume_and_get()`.

### The ordering trap

`pm_runtime_resume_and_get()` calls `mtk_smi_common_resume()` immediately, and
that begins with `dev_get_drvdata(dev)`. Put it **before**
`platform_set_drvdata(pdev, common)` and you take a NULL dereference at
`common->plat` (offset 0x18) from `deferred_probe_work_func`:

```
pc : mtk_smi_common_resume+0x28/0xe8
NULL pointer dereference at virtual address 0000000000000018
```

Deferred probe is serial, so that single Oops stops every later device from
probing: boot halts at `random: crng init done`, no shell on ttyGS0, and the
panel freezes on its last frame. It reads as "display fine, console dead" —
which sends you hunting in entirely the wrong place.

**`platform_set_drvdata()` must come first.** The current code has a comment
saying exactly this; keep it.

### Rule

Any new SMI consumer on MT6833 must not let the MM SMI common suspend, or it
takes the display down with it.

---

## 10. Known-good state and bisect anchors

Verified working build (b517/b516): display correct, no artefacts, touch
working, camera probes cleanly.

```
evergo: panel module: CSOT (k16a_42_02_0b_vdo)
panel-k16a-vdo: dts says k16a_36_02_0a_vdo, the bootloader probed k16a_42_02_0b_vdo
dsi-tmg: vsa=4 vbp=16 vfp=54 vact=2400 size=09600438 hsa=00000004 hbp=0000002e hfp=00000096
mtk-smi-common 14002000.smi: kept powered on (mediatek,pm-always-on)
ovl: ~900 interrupts and rising;  rdma: 0 (expected on the OVL path)
```

Bisect anchors:

- `9b8da3d2` — the distro builder's pinned "validated master tip", **before**
  the camera merge. No camera/SMI nodes in `mt6833.dtsi`. Display works. Use
  this as the A/B control whenever you suspect the camera merge.
- `47b03e1bb` — the camera merge itself (`Merge origin/camera-test`).

To tell a healthy display from the landmine in section 9, watch the OVL
interrupt counter in `/proc/interrupts`:

```
grep ovl /proc/interrupts
139:      915  ...  14005000.ovl
```

The count must keep climbing. A number frozen near 16 is the signature of the
MM SMI common having suspended — see section 9. There is no debugfs counter for
this; `/proc/interrupts` is the whole story.

---

## 11. Commit list

The camera work is reorganised so that each commit builds and boots on its own,
and the display fix comes first so any bisect point can still show a picture.

```
1ddf6c712  docs: mediatek-mt6833-camera: record the CQ dead end and the SMI regression
9c96f8feb  media: camraw: order the CQ thread setup and expose what the CQ needs
dba082ace  media: camsv: add debugfs knobs for live register experiments
953c3e6f4  media: camsv: correct the CAMSV 3.0 register map and the stream setup
401523e0e  media: seninf: program the MT6833 crossbar from the vendor snapshot
f4b4c174f  media: seninf: stop the dump file writing past the caller's buffer
1de3c8965  drm: panel: k16a: select the module LK probed
989056f46  memory: mtk-smi: keep the MM SMI common powered when the DT asks
```

`dba082ace` and `9c96f8feb` are debug scaffolding — they can be reverted
wholesale without touching the functional fixes beneath them.

**Uncommitted work as of this revision:** `mtk_camraw.c` carries the runtime PM
addition described in 8a step 2, plus the new `/sys/kernel/debug/camraw/larb`
knob. It builds clean. It has not been flashed or tested on hardware yet, so
treat the 7b conclusion as a strong hypothesis, not a measurement.

Three claims in the *older* history were wrong and are corrected in the list
above; if you find them in an old commit message, ignore them:

| Old claim | Reality |
|---|---|
| `SW_CTL` is `0x040` | it is `0x020` absolute |
| `CG_CON` bit 12 gates CAMSV | it is bit **13** |
| scattergun crossbar writes | only cammux5 is changed, from the vendor snapshot |

---

## 12. Open items

Nothing here is blocking, but each is a real question:

1. **Panel descriptor.** The unit reports CSOT via LK but every
   hardware-verified configuration drove *both* modules with the Tianma
   descriptor. `k16a_trust_lk_lcm` is currently `true`. Enabling it to get the
   CSOT DCS init back is an open experiment, not a fix — the descriptor is
   demonstrably not what was breaking the pipeline.
2. **`flip_done timed out`** after power-button off/on. Separate from camera,
   but it is a live DRM bug on this port.
3. **CAMSV reset order** — addressed in b519; awaiting hardware confirmation.
   See 7a.
4. **VC1 semantics.** Confirmed to arrive, never decoded. If you find vendor
   code that consumes DT 0x30 on this sensor, that would settle whether CAMSV
   was ever the right consumer.

---

## 13. Ground truth and references

- This tree's `origin/master` = upstream 7.3.0-rc4. It has **no** MediaTek
  camera capture driver, no `isp/`, no `seninf/`. So there is no upstream
  implementation to compare against; the vendor 4.19 BSP is the only reference.
- `mt6833.dtsi` and `mt6833-xiaomi-evergo.dts` **are** upstream. Of 106
  MediaTek board DTS files in the tree, only evergo enables camera, and that is
  this branch's patch.
- The one camera piece that is genuinely upstream is the CSI RX PHY:
  `drivers/phy/mediatek/phy-mtk-mipi-csi-0-5.c`.
- MT6833 and MT8365 are the same generation for **CAMSV/SENINF** — the vendor
  driver is shared, and the `mt8365-camsv` / `mt8365-seninf` compatibles in
  this driver are not accidental. **That framing does not hold for CAM_A.**
  `CONFIG_MTK_PLATFORM="mt6853"` in the vendor `evergo_defconfig` means the
  vendor builds `drivers/misc/mediatek/cameraisp/src/mt6853/`, not `isp_50`
  and not an MT8365 variant. Use `mt6853/inc/cam_regs.h` as the register
  reference, and `mt6853/camera_isp.c` (12986 lines, GPL) as the behaviour
  reference.
- Vendor cross-check facts, all verified in this tree's vendor source:
  - `cam_regs.h` defines `CAM_REG_CTL_DMA2_EN(module) = regs + 0x0018`, and the
    vendor trace's value `0x308` is enabled there — `gen_cam_a_setup.py` does
    emit `(0x0018, 0x00000308)`. That enables the CQI_R1/R2 DMA.
  - The vendor CAM_A driver contains **zero** SMC / TEE / GenieZone calls.
  - Vendor `mt6833.dts` has two camera SMI sub-commons at `0x1a00c000` and
    `0x1a00d000` (`"mediatek,cam_smi_subcom", "mediatek,smi_common"`, clocked
    from `SCP_SYS_CAM`, `smi-id` 26/27) which this DT does not model.
  - Vendor larb16 clocks are `SCP_SYS_CAM_RAWA` + `CLK_CAM_RA_LARBX`; this
    tree's larb16 lists `CLK_CAM_RA_LARBX` twice and has no power domains.
- Full bring-up log, including the vendor register dumps and every failed
  experiment in narrative form:
  `Documentation/driver-api/media/mediatek-mt6833-camera.rst`
- Serial console: COM24, USB ID `0525:a4a7`. Close TeraTerm before running the
  capture scripts or you get 0-byte logs that look like a dead device.

## 8i. ISP6S's own register bit definitions, and the definitive CQ verdict

The reference tree `SantiPT007/kernel_xiaomi_mt6833`, branch `camellia-6.6`,
carries MTK's ISP6S driver at
`kernel_device_modules-6.6/drivers/misc/mediatek/cameraisp/src/isp_6s/`.
That is **our** ISP generation (mt6853/mt6833), so `inc/cam_regs.h` there is
an authoritative bit layout for the registers we have been poking blindly.

```c
union CAMCQ_CQ_CTL_ {          /* 0x1A030210 */
        unsigned int CAMCQ_CQ_EN         :  1;  /*  0.. 0 */
        unsigned int rsv_1               :  3;
        unsigned int CAMCQ_CQ_MODE       :  2;  /*  4.. 5 */
        unsigned int rsv_6               :  2;
        unsigned int CAMCQ_CQ_DONE_SEL   :  1;  /*  8.. 8 */
};
union CAMCTL_START_ {          /* 0x1A030074 */
        unsigned int CQ_THR0_START       :  1;  /*  0.. 0 */
        ...                                     /*  .. THR24 */
};
union CAMCTL_INT6_STATUS_ {    /* 0x1A030154 */
        unsigned int CQ_THR0_DONE_ST     :  1;  /*  0.. 0 */
        ...
};
```

Decoding what the vendor writes and what section 8f captured:

| reg | value | meaning |
|---|---|---|
| `0x210` | `0x10` | `EN=0`, `MODE=1` (immediate) |
| `0x210` | `0x21` | `EN=1`, `MODE=2` (continuous) |
| `0x200` | `0x12` | `EN=1`, bit4 = DB_EN |
| `0x200` | `0x112` | `EN=1`, DB_EN, bit8 = DB_LOAD_MODE |
| `0x054` | `0x00360075` | ... bit4 CAMCTL_DB_EN, bit5 DB_LOAD_FORCE |

### The one indicator we had never read

`0x154` `CAMCTL_INT6_STATUS`, bit0 `CQ_THR0_DONE_ST` — the raw status, which
sets whether or not the interrupt is enabled. b523 with a live stream
(`CTL_EN=0x0516ffef`) and the full MTK start sequence from 8h:

```
0150 00000000     INT6_EN      = 0
0154 00000000     INT6_STATUS  = 0   <-- CQ_THR0_DONE_ST never sets
0158 00000000     INT6_STATUSX = 0
40ac 00000000     CQ frame counter = 0
00c8 00000000     CQ-maintained state block = 0
```

`0x154` stays 0 no matter what we do. **The CQ thread has never completed a
single frame on this tree.** That is now a single-bit, unambiguous verdict, not
an inference from missing side effects.

The 6.6 driver does `ISP_WR32(CAM_REG_CTL_RAW_INT6_EN, 0xFFFFFFFF)`, so INT6
enable is not the gate either (a status bit sets regardless of its enable); and
the vendor's own 4.14 snapshot had `0x150 = 0` while its CQ demonstrably ran,
which agrees.

### Why SantiPT007 works and we do not

Every camera fix in that repo is buffer plumbing for MTK's Android userspace:

- `7850ba07` maps img/cam larb ports 9, 11, 13-20 into the CAM/MDP IOMMU
  domain (they defaulted to vdec and P1 DMA faulted) — same class of bug as our
  larb16 work, but reached from the vendor stack.
- `6e7ebb9e` restores `ENABLE_KEEP_ION_HANDLE` semantics with dma-buf refs,
  because 6.6 compiled the keep-handle code out and every frame's buffers
  failed the ioctl.
- `dea721a2` / `3e401f6a` map CCU buffers into the 0x2_4000_0000 CCU DDR window
  and remap pseudo-larbs 22/23, without which **the CCU asserts and AE never
  runs**.
- `7850ba07` also restores the 4.14 `CcuMemInfo` layout and skips the firmware
  signature check for Xiaomi's unsigned `lib3a.ccu`.

So their camera is the **complete vendor camera stack** — `imgsensor`
(ISP6S_MON), `camera_isp` (ISP6S), `ccu`, driven by the **vendor 3A HAL on
stock Android userspace** — running on a 6.6 kernel. They never wrote a
mainline V4L2 camera driver, and therefore never had to start a CQ from kernel
space. MTK's own kernel code, 4.14 and 6.6 alike, only ever *reads* `CQ_EN`
(for dumps) or toggles `CAMCQ_CQ_MODE` on a thread that userspace already
enabled. **Nobody starts the CQ from the kernel — it is a userspace
responsibility.** That is the wall, and it is architectural, not a bug.

## 8j. Second pass on the CQ start (b523): everything now eliminated

Chasing "why does CTL_START not latch", each of these was measured on the
device with a live stream, not inferred:

| Check | Result |
|---|---|
| `0x074` START latches | **No.** `poke 00074 = 00000001 (read 00000000)`, both with and without a preceding write of 0. |
| `0x078` `CTL_START_ST` | always 0 — the engine never acknowledges a start request. |
| `0x154` `CQ_THR0_DONE_ST` | always 0 — no thread ever completes. |
| `0x40AC` `DMA_CQ_COUNTER` | always 0. |
| CQ registers writable | **Yes.** `0x200=0x112`, `0x210=0x21`, `0x214=<iova>`, `0x218=0xdb8`, `0x054=0x00360075` all read back exactly. |
| Descriptor buffer filled | **Yes.** `cqdump` → `count=275 size_bytes=2200`, first entry `1a030004 00100401`, matching the vendor init record. |
| Descriptor address correct | **Was wrong, now fixed.** `physaddr` is `0x79560000`; earlier experiments wrote `0xfe000000`, which is not a buffer of ours at all. Retried with the real IOVA — same result. |
| Device behind an IOMMU | **Yes.** `platform 1a030000.camraw: Adding to iommu group 0`, bound to `mtk-iommu 14016000.iommu` along with `smi-larb` 1a001000/1a002000/1a00f000/1a010000. |
| Translation faults | **None.** `grep -aci fault` over dmesg gives 15 hits, all of them the substring "fault" inside "pinctrl ok: reset_low ... default=ok". No `mtk-iommu` fault line at all — the CQ is not failing reads, it is not issuing them. |
| CQI read channel (0x5448-0x5498) | **Already correct**: `0x5448=0x802a0022`, `0x5458=0x80000040`, `0x545c=0x00200018`, `0x5460=0x00100008`, `0x5468=0x00400040`, and the R2 twin identical. Matches MTK's own init values exactly. |
| MTK's own hardware diagnostic | `DBG_SET`(0xA0) / `DBG_PORT`(0xA4) / `DMA_DEBUG_SEL`(0x40B4) swept with the driver's selector list `114 115 480b..4f0b 20214 20215`, then `0x1B` (CQ thread) and `0x11B` (CQ state). **Every read is 0.** |

So the ISP accepts a complete, byte-identical configuration — correct CQI
DMA channels, correct descriptor block at a correctly IOMMU-mapped address,
correct CQ_EN/CTL/SIZE/MISC — acknowledges every write, raises VS/SOF/TG1
interrupts normally, and then reports nothing at all about the CQ: no start
ack, no done, no counter, no fault, no debug state.

That is not a configuration error we can find by reading registers. It is
consistent with a hardware enable outside the ISP register file (a CAMSYS
level gate, an SCQ/secure-mode strap, or a CQ ownership handshake) for which
we have no documentation.

### `CAM_REG_DMA_CQ_COUNTER` = 0x40AC, confirmed

MTK's ISP6S header names 0x40AC `CAM_REG_DMA_CQ_COUNTER`, so the `cqcnt` knob
has been reading the right register all along. It is not an artifact.

### Also confirmed from the ISP6S header

- 0x200 `CAMCQ_CQ_EN` has **no bitfield definition** in MTK's own header
  either; the 6.6 driver only ever read-modify-writes bit20 (SCQ mode) and
  bit28 (debug enable) on it. The vendor HAL's `0x12`/`0x112` bits 1/4/8
  remain undocumented.
- `CQ_THR0_CTL` 0x210, `CQ_THR0_BASEADDR` 0x214, thread stride 0x0C, so
  0x218 is THR0's third slot and is **never written by MTK's kernel** — the
  descriptor size is not programmed by the driver at all, only by the HAL.

## 8k. Driving the CQ through MTK's own driver: still does not start

Rather than keep poking registers from the mainline driver, the vendor ISP6S
driver itself was ported into this tree (see the commits for
`drivers/misc/mediatek/cameraisp`). That removes every excuse the earlier
attempts had, and the outcome is clean.

b533, one process, one open file (`ISP_release` drops the clocks, so the whole
sequence has to stay on the same fd):

```
pwr 7 1                          -> clocks on via MTK's ISP_EnableClock,
                                    incl. the CAMCTL_CCU_INTx_EN block
reset 7                          -> MTK's ISP_Reset runs for CAM_A
heap 20000                       -> /dev/dma_heap/system, 128 KiB
map 7 0                          -> ISP_CMD_ION_MAP_PA (implemented for this,
                                    the header declared it with no handler)
                                    pa=0xff7e0000 size=0x10000
fill 1b7 / desc 0..4             -> 439 slots, first 5 from the vendor's own
                                    init record
arm db8                          -> 0x218=0xdb8, 0x214=0xff7e0000, 0x210=0x21
```

Result:

```
0210 00000021     0x210 accepted (EN=1, MODE=2)
0154 00000000     CQ_THR0_DONE_ST: never set
40ac 00000000     DMA_CQ_COUNTER: never increments
00c8 00000000     CQ-maintained DMA state: untouched
00cc/00d0/00d4 0
```

So with MTK's own clock enable, MTK's own reset, and a descriptor ring at an
IOVA in the CAM IOMMU domain (0xff7e0000, the same range the HAL uses -
its recording shows 0xfd0f9000, 0xff693000, 0xff682000), the engine still does
not consume a single descriptor.

### What this rules out, now for good

- not the clock tree (MTK enabled it)
- not the CAMSYS power-on or init order (MTK did it)
- not the register values (each one reads back as written)
- not the descriptor address (real IOVA, real CAM domain, 34-bit mask)
- not the descriptor contents (the vendor's own first five commands)
- not the IOMMU (no fault, buffer attached to the module's device)

### The remaining asymmetry

The vendor HAL never uses `ISP_WRITE_REG` for the CQ. Per section 8f it
programs the CQ block by plain mmap, and `/dev/mem` is closed by
`CONFIG_STRICT_DEVMEM`, so it must be mapping some node this tree does not
expose. That is the one path we have never been able to observe or reproduce,
and MTK's kernel code demonstrably never starts a CQ thread itself.

Reaching the CQ from Linux therefore needs either that userspace HAL, or the
programming guide for the CAMCQ engine. Both are outside this tree.

## 8l. The end of the line: byte-identical to the vendor's working state

The last two unknowns were the access path and the descriptor contents. Both
were closed on b537.

`ISP_mmap()` (it exists on /dev/camera-isp and was never used before) remaps a
module's physical register aperture with pgprot_noncached, which is exactly how
the vendor HAL writes registers - it never uses ISP_WRITE_REG for the CQ.
Implementing that path in the client gives mmap reads identical to the ioctl
reads, so the window is right.

The descriptor ring was then filled from the vendor's own recording,
`ispcap/rec-cq-1121-235842.txt`: its init record holds 3159 commands, the first
439 of which is exactly what the vendor's own `0x218 = 0xdb8` describes.

Final run, everything on one open file:

```
pwr 7 1                 MTK's ISP_EnableClock, incl. the CAMCTL_CCU_INTx_EN block
reset 7                 MTK's ISP_Reset
heap 20000              /dev/dma_heap/system
map 7 0                 pa=0xff7e0000 (CAM IOMMU domain)
dblob 439 slots         the vendor's own first 439 commands
mm 1a030000             pgprot_noncached register window
wq 200 12               vendor's pre-arm value
armq db8                0x218=0xdb8, 0x214=0xff7e0000, 0x210=0x21 via mmap
wq 200 112              vendor's armed value
```

and the state afterwards:

```
0200 00000112     identical to the vendor's
0210 00000021     identical
0214 ff7e0000     a real descriptor ring in the CAM IOMMU domain
0154 00000000     CQ_THR0_DONE_ST: never set
40ac 00000000     DMA_CQ_COUNTER: never increments
00c8..00d4 0      the CQ-maintained DMA state block is never touched
```

There is no variable left on the Linux side. The CQ block is configured
byte-for-byte as it is configured on the device where it works, is written
through the same access path the working HAL uses, and is powered and reset by
MTK's own code - and it does not consume one descriptor.

### Verdict

Starting a CAMCQ thread on this SoC is not reproducible from Linux with the
information available. MTK's kernel never starts one; the HAL does something
this tree cannot observe or imitate. Anyone picking this up should not spend
more time on register sequences - the answer is not in the register file.

The reachable paths to an actual image are the ones already identified:
CAMSV (independent capture path, no CQ, driver already in this tree), or
running MTK's Android camera userspace on top of the vendor stack.

## 8m. THE ANSWER: the CQ descriptor format was wrong all along

Found in `MT6895-Mainline/linux`, branch `7.3-mt6895-xiaomi-xaga`, file
`drivers/media/platform/mtk-isp/camsys/isp7_1/cam/mtk_cam-raw.h`. They run a
mainline-style V4L2 CAMSYS driver on an Android Common Kernel and have the
descriptor format documented from a working Android capture trace.

```
Each descriptor is 12 bytes: { u32 ctrl; u64 values_iova; }
  ctrl[15:0]  = first CAM register address bits [15:0]
  ctrl[31:27] = register address bits [20:16]
  ctrl[26:16] = count - 1 (10 bits)
  values_iova = bus address of the first u32 value word.
The table ends with an END descriptor: ctrl = 0x06000000 + 8 zero bytes.
```

and a real one from their trace:

```
desc0 = 0x18040700, values_iova = 0x3_f380ff90
```

decodes to register 0x030700, five values, the values themselves living at
`values_iova`.

### Why this matters

Every CQ ring this tree has ever submitted was built from **8-byte
`{register, value}` pairs**, taken from the vendor register-write recording.
The engine never parsed one of them, because a descriptor is 12 bytes and the
second field is a *pointer to the values*, not a value. It follows that:

- `0x218 = 0xdb8` (3512) is not a whole number of 12-byte descriptors
  (292.67), which on its own should have been a warning
- nothing we could ever write into `0x200`/`0x210`/`0x214` was going to help
- every "the engine is idle" observation in 8h-8l was the engine correctly
  refusing to execute garbage

### Reopening the CQ question

This is not a dead end after all - 8l's conclusion was drawn with the wrong
descriptor format. What is needed now is a CQ generator that emits:

1. a descriptor table of 12-byte entries at the head of the ring,
2. the value words at the tail, with each `values_iova` pointing at them,
3. a terminating `ctrl = 0x06000000` END descriptor,
4. `0x218` = 12 * ndesc + trailing end, i.e. a multiple of 12.

The ISP6S variant may differ in details, but the CAMCQ block is the same
generation of hardware and the isp7_1 structure is the best reference
available.

## 8n. What MT6895-Mainline/linux actually did (read from its own commits)

Repo `MT6895-Mainline/linux`, branch `7.3-mt6895-xiaomi-xaga`, a Xiaomi MT6895
device. Cloned blobless and read every commit touching the camera paths.
Only three commits touch `drivers/media/platform/mtk-isp`, and the first of
them is the whole story.

### `83e3e1f65336` — "xaga: bring up the MediaTek ISP7.1 camera stack"

The subject line undersells it. The body lists the subsystems the camera
needed, and it is a direct answer to why this tree cannot get a frame:

- `media: mediatek:` **port the vendor camsys/imgsys stack** under
  `drivers/media/platform/mtk-isp` - raw and MRAW capture, SENINF routing,
  DIP/imgsys, the CQ/GCE paths, MT6895 platform data, and
  "the pipe/feature plumbing the vendor userspace composer expects".
  This is the vendor driver relocated, not a mainline driver written from
  scratch.
- `misc: mediatek:` **the vendor imgsensor framework** and the sensor
  drivers, "so the camera HAL can enumerate, power and stream the modules".
- `misc: mediatek:` **cam_cal EEPROM**, exposing `/dev/camera_eepromN`.
- `rpmsg/remoteproc:` **the CCD channel** - `mtk_ccd`, the CCD rpmsg
  transport, its shared-memory allocator, the uapi header and a CMDQ mailbox
  stub. The commit says plainly: **"The vendor camera composer (libccd) runs
  over this channel."**
- `dma-buf: heaps:` MTK heap aliases (`mtk_mm`, `mtk_mm-uncached`,
  `mtk_2d_fr_region`, `mtk_2d_fr_region-aligned`) plus `dma_heap_find()`
  and `dma_heap_buffer_alloc_dmabuf()` for the in-kernel HCP path.
- `iommu: mediatek:` **"Publish the identity DMA window the HAL programs
  against"** - a 16 GB window, 4K pages, stale-TLB and timeout fixes, and the
  memory/larb-port DT bindings the camera ports are described with.
- `gpu: mediatek:` the GED gralloc-extra store, `/proc/ged`, "the per-buffer
  property channel the camera HAL queries through libgralloc_extra".
- `interconnect: mediatek:` mmqos and EMI providers for the QoS votes imgsys
  issues.
- `regulator:` FAN53870 and MT6368 camera rails.
- `media: i2c:` DW9800V/DW9768 autofocus.

### `afbf9b0280e5` — the composer really does build the frames

"`isp_composer_create_session()` filled `msg_buf.ccd_fd` and size but left
`msg_buf.iova` zero, so the composer had no DMA address for the frame-param
buffer." So there is a userspace **composer** that creates sessions, owns the
frame-parameter buffers, and needs their DMA addresses. That is where the
command queue is assembled.

### `419bf3ced0d0` — they had to patch core V4L2 for the HAL

"MediaTek's camera HAL passes a media-request fd through
`v4l2_pix_format_mplane.reserved[]` so that `mtk_cam_vidioc_s_fmt()` can arm
a per-request format update (**SINK_FMT_UPDATE -> CAM_CMD_CONFIG**, and the
CAMSV TG geometry through `update_fparam()`). Clearing the field, as
`v4l_s_fmt()` does for multiplanar formats, makes every busy-path S_FMT fail
with -EINVAL." The vendor kernel does the same thing behind
`android_vh_clear_reserved_fmt_fields`.

So even the generic V4L2 ioctl path in this tree had to be changed before the
vendor HAL could configure a frame.

### `acc91b9ef627` — the granularity of the remaining work

A PDAF-on-a-shared-raw-ctx fix, with traces of seninf routes, camsv stream-on,
CQ/state-list guards and `MTKCAM_IPI_CAMSV_MAIN_OUT` handling. Verified on
device at 60.0 fps per path. This is the kind of detail that only comes from
having the userspace side working first.

### What this settles

1. **The CQ is built in userspace and shipped to the kernel.** The kernel
   side (`mtk_cam-ctrl.c`, `apply_cq()`) consumes "working buffers" that the
   userspace composer filled, over the CCD/rpmsg channel. Nothing in the
   kernel composes a command queue. That is precisely why every ring this
   tree assembled by hand did nothing, and it agrees with section 8h's
   observation that MTK's kernel code never starts a CQ thread.
2. **The descriptor format is 12-byte `{u32 ctrl; u64 values_iova;}` with a
   `0x06000000` END entry** (section 8m). Ours were 8-byte register/value
   pairs, which the engine could never have parsed.
3. **A working camera is not a driver port, it is an ecosystem port**: CCD
   rpmsg, imgsensor, cam_cal, MTK dma-heap aliases, an identity IOMMU window,
   GED gralloc-extra, mmqos, camera regulators, plus one patch to core V4L2.
   Section 8n's list is that ecosystem.
4. Their stack is the **vendor stack relocated into a newer tree**, driven by
   the **vendor userspace composer**. It is not a from-scratch mainline
   driver, and it does not avoid the HAL - it requires it.

### Consequence for this tree

Anything short of bringing over the composer (libccd) and the nine subsystems
above will not produce a frame through CAMSYS. The honest options remain
those in section 8l, with 8m's descriptor format now known for anyone who
does try: CAMSV (no CQ at all), or the vendor userspace stack.

## 8o. The full camera commit set, from 0b53d17b (their first MT6895 commit)

Browsed all 192 commits from `0b53d17b591a` ("pinctrl: mediatek: add MT6895
pinctrl driver", 2026-08-29) to HEAD. The camera work is not only the ISP
port - it is nine commits spread across drivers, remoteproc, leds and configs:

| commit | date | subject |
|---|---|---|
| `83e3e1f65336` | 10-21 | `xaga: bring up the MediaTek ISP7.1 camera stack` |
| `a67dda0b8bb4` | 10-24 | `xaga: ccd: add IOCTL_CCD_BUFFER_ALLOC for the composer` |
| `0e95119a1dc4` | 10-24 | `xaga: imgsensor: fix i2c batch writes and GC02M1 boot timing` |
| `afbf9b0280e5` | 10-24 | `xaga: isp: pass the message buffer iova to the CCD session` |
| `c62caedddd93` | 10-24 | `xaga: configs: build the OV02B10 sensor` |
| `208041989c8f` | 10-27 | `remoteproc: mtk_ccd: create /dev/mtk_ccd world-writable` |
| `dc329029e0a7` | 10-28 | `leds: flash: add Kinetic KTD2687 flashlight for xaga` |
| `f3e30f53b2d5` | 10-30 | `dts: mt6895: bound the GCE mailbox acquire timeout` |
| `419bf3ced0d0` | 11-18 | `media: v4l2-ioctl: keep fmt.pix_mp.reserved[]` |
| `acc91b9ef627` | 11-18 | `media: mtk-isp: support request-based PDAF` |

plus `9437a8638965` "configs: Enable DMA heaps", which the camera depends on.

### `a67dda0b8bb4` is the proof, in their own words

> "The CCD uapi only had the worker READ/WRITE ioctls, so a composer running in
> userspace had no way to obtain the shared buffer the CQ coefficient tables
> live in. Add `IOCTL_CCD_BUFFER_ALLOC`: allocate a CCD buffer of the
> requested size and return its iova and dma-buf fd, so **the composer can map
> it, fill the arena the ISP reads (LSCI at +0x7ec, coefficient tables at
> +0x9974) and point the CQ at it**."

This is exactly the mechanism this tree could never reproduce. The command
queue is pointed at a buffer that a userspace composer filled; the kernel only
hands out the iova and a dma-buf fd. It also confirms section 8m - a CQ "entry"
does not carry register values, it carries a `values_iova` - and the +0x7ec /
+0x9974 offsets say the arena is the ISP's coefficient / LSCI region, not the
CAM_A register block.

### `208041989c8f` says where the composer runs

> "The camera pipeline runs inside the desktop session and opens the CCD
> endpoint to answer the composer events."

So on that port the composer is a normal userspace process, not something in
the Android HAL proper. That is worth remembering: the requirement is "a
process holding the CCD endpoint", not "Android".

### Hardware quirks recorded there that we would hit too

- `0e95119a1dc4`: the MT65xx i2c controller on this family **returns -ENXIO
  for the first message of a multi-message `i2c_transfer()` batch**, so a
  200-register GC02M1 init table died on its first write. Their fix: one
  transfer per register and a single 20 ms retry.
- `c62caedddd93`: the second rear sensor is either a GC02M1 or an OV02B10
  depending on the module, and both must be built or sensor2 fails to probe.
- `dc329029e0a7`: the KTD2687 flashlight's current field is **7 bits and
  saturates at code 0x7f**; 377 levels is the cap because 378 overflows the
  field and turns the torch off. The Android HAL advertises exactly 377.
- `f3e30f53b2d5`: an unbounded GCE mailbox acquire (`0xffffffff`) lets one
  stuck consumer wedge the whole CMDQ pipeline; they use 3000 ms.

### Complete picture

Sections 8m, 8n and 8o together explain, with the other project's own evidence,
every dead end this tree hit:

1. the descriptor format was wrong (8m),
2. the CQ is composed in userspace and shipped over CCD (8n, 8o),
3. the kernel never starts a CQ thread (8h),
4. therefore a hand-built ring from the kernel cannot work, no matter how
   faithfully the registers are matched (8i-8l).

## 8p. The working CQ start sequence, in source

Two files in the MT6895 tree give the complete answer, and both are readable.

### userspace: `MT6895-Mainline/libcamera`, `pipeline/xaga/composer/cq.[ch]`

Their composer is a libcamera pipeline handler, not a closed HAL blob, and it
says in its own header that it was **reconstructed from `libccd.so`** via
Ghidra. The emitter is 116 lines:

```c
/* one descriptor is 12 bytes; descriptors grow up, values pack down */
hdr = (reg & 0xffff) | ((n - 1) << 16) | (flags << 27);   /* flags = reg >> 16 */
u64 iova = bus address of the first value word;
CQ_MAX_VALUES = 511;                       /* runs split at 511 values     */
cq_end(): hdr = 0x06000000, then 8 zero bytes
cq_append_pairs(): neighbouring registers (addr advancing by 4) coalesce
```

This confirms section 8m exactly, and our own generator matches it, so the
descriptor side is settled.

`pipeline/xaga/composer/` also carries `desc_table_*.h` and `sub_table_*.h`
per resolution (720p, 960, 1440, 1736, 2610, 4K, ultra-wide, macro, front,
and a `_first` variant of each for the first frame) - that is the actual
register programme, in source.

### kernel: `mtk_cam-raw.c`, `apply_cq()`

```c
/* main CQ */
writel(dmaaddr_lsb(main), base + REG_CQ_THR0_BASEADDR);
writel(dmaaddr_msb(main), base + REG_CQ_THR0_BASEADDR_MSB);
writel(cq_size,           base + REG_CQ_THR0_DESC_SIZE);
/* SUB CQ - the SCQ engine runs off this one */
writel(dmaaddr_lsb(sub),  base + REG_CQ_SUB_THR0_BASEADDR_2);
writel(dmaaddr_msb(sub),  base + REG_CQ_SUB_THR0_BASEADDR_MSB_2);
writel(sub_cq_size,       base + REG_CQ_SUB_THR0_DESC_SIZE_2);
/* break the chicken-and-egg: enable the TG directly */
writel(sen | TG_SEN_MODE_CMOS_EN, base + REG_TG_SEN_MODE);
writel(vf  | TG_VFDATA_EN,        base + REG_TG_VF_CON);
/* trigger */
if (trigger) writel(CTL_CQ_THR0_START, base + REG_CTL_START);
wmb();
/* prove execution */
p0 = readl(base + REG_CTL_MOD5_EN);   /* the probe table writes 0x155 */
```

### The three things this tree never did

1. **The CQ only executes at a TG frame start.** Their comment: *"the CQ table
   programs CMOS_EN/VF_CON, but the CQ only executes at a TG frame start -
   which never comes while the TG is dead."* So you must raise
   `TG_SEN_MODE_CMOS_EN` and `TG_VF_CON_TG_VFDATA_EN` yourself before the first
   trigger, on both `base` and `base_inner`. Every attempt in 8i-8l armed a CQ
   with no TG running at all, which on this hardware means it was never going
   to execute regardless of descriptor format.
2. **`REG_CQ_SUB_THR0_*`.** With `0x200` bit20 set (which is what the vendor
   reset leaves, see 8i), the engine is in SCQ mode and runs off the *sub* CQ.
   Programming only `CQ_THR0_*` addresses the wrong thread.
3. **A first trigger with zero CQI bases latches the engine stuck.** Their
   words: *"reset() leaves them enabled with zero bases: the first trigger
   faults on iova 0 and the engine latches stuck (later triggers are ignored)."*
   So a single bad first trigger is unrecoverable without a reset - which also
   explains why every attempt after the first in this tree behaved identically.

### A self-test they hand us

`REG_CTL_MOD5_EN` read back as `0x155` proves the table actually executed, and
`xaga_cq_iova` / `xaga_cq_size` are kept as globals for logging. That is a far
better success signal than `0x154` / `0x40ac`, which can stay quiet for reasons
unrelated to execution.

### What this changes

Section 8l closed the CQ question with the wrong descriptor format and no TG
running. Both mistakes are now identified, in source, with a working reference
implementation of every part. The remaining work is mechanical:

1. build the ring with the 12-byte format (8m/8p),
2. programme `CQ_THR0_*` **and** `CQ_SUB_THR0_*`,
3. raise `TG_SEN_MODE_CMOS_EN` + `TG_VF_CON_TG_VFDATA_EN` on base and inner
   **while a real sensor is streaming**,
4. trigger `CTL_CQ_THR0_START` exactly once,
5. read `CTL_MOD5_EN` back for `0x155`.

## 8q. Mapping 8p's sequence onto ISP6S: measured, partly unresolved

`mtk_cam-regs.h` in the MT6895 tree gives the ISP7.1 map, and the CQ block there
is offset by 0x200 from ours (their `REG_CQ_EN` 0x0400 is our 0x200, their
`REG_CQ_THR0_CTL` 0x0410 is our 0x210, their `REG_CQ_THR0_BASEADDR` 0x0414 is
our 0x214). The rest of it:

```
REG_CQ_THR0_BASEADDR_MSB     0x0418     ours would be 0x218
REG_CQ_THR0_DESC_SIZE        0x041C     ours would be 0x21C
REG_CQ_SUB_CQ_EN             0x06B0     ours would be 0x4B0
REG_CQ_SUB_THR0_CTL          0x06C0     ours would be 0x4C0
REG_CQ_SUB_THR0_BASEADDR_1   0x06C4     ours would be 0x4C4
REG_CQ_SUB_THR0_BASEADDR_2   0x06CC     ours would be 0x4CC
REG_CQ_SUB_THR0_DESC_SIZE_2  0x06D8     ours would be 0x4D8
```

**The plain -0x200 shift does not hold across the whole block.** ISP7.1 puts a
BASEADDR_MSB between BASEADDR and DESC_SIZE; ISP6S's own header has only three
slots per thread - `CQ_THR0_CTL` 0x210, `CQ_THR0_BASEADDR` 0x214, and 0x218 -
with `CQ_THR1_CTL` at 0x21C. So on ISP6S, 0x218 is the third slot (which the
vendor HAL writes as a size, 0xdb8) and there is no MSB. That matches the
vendor's own 6.6 ISP6S driver, which never writes a DESC_SIZE at all.

Measured on b538 after `pwr 7 1` + `reset 7`, reading through `ISP_mmap`:

```
0010 00000000        ISP7.1's REG_CTL_MOD5_EN is 0x0010 too; reads 0
04b0 00000000
04c0 0000000f        0x4C0..0x4D8 are not all zero
04c4 00000110
04c8 00000064
04cc 2ab10d00
04d0 2ab10d00
04d4 00000000
04d8 00000000
1f00 00000000        TG_SEN_MODE: TG is off, as expected after reset
1f04 00000000        TG_VF_CON:   ditto
1f08 7fff0000
1f0c 3fff0000
```

Two honest conclusions:

1. **`TG_SEN_MODE` (0x1F00) and `TG_VF_CON` (0x1F04) exist on ISP6S and read 0
   after reset**, and the vendor driver itself clears bit 0 of each when it
   stops a stream, so bit 0 is the enable. Section 8p's step 3 is therefore
   translatable: set bit 0 of both, on the CAM_A aperture, before the trigger.
2. **The sub-CQ location is unresolved.** 0x4C0=0xF, 0x4C4=0x110 and
   0x4CC/0x4D0=0x2ab10d00 are not what a just-reset sub-CQ block would hold,
   and they could equally be an unrelated block (the value 0x2ab10d00 looks
   like a counter, not an address). Applying the -0x200 shift here is an
   assumption, not a measurement, and it should not be acted on until the
   registers are shown to respond like a CQ thread - write a known base,
   read it back, and see whether DESC_SIZE takes a size.

### The precondition still missing

Even with the TG bits set, a TG produces no frame starts without a sensor
feeding CAM_A's SENINF path. In the mainline experiments (8b-8c) we saw
`0x0043` = VS|TG1|SOF in CAM_A's status, so the TG did run then - because the
mainline camraw driver and SENINF were both live. On b530-b538 the vendor
driver owns CAM_A and `&camraw` is disabled, so no sensor is routed there and
the TG stays dead. That is the difference between those two sets of runs, and
it is the thing to fix before any further CQ attempt.

## 8r. Step 1 measured: the TG bits stick, but the pipeline is still off

Ran on b538 through `ISP_mmap`, one process, `pwr 7 1` then `reset 7`:

```
before:  1f00 00000000   1f04 00000000   0004 00000000   0104 00000000
after:   1f00 00000001   1f04 00000001   0004 00000000   0104 00000000
         0154 00000000   40ac 00000000   0010 00000000
```

So:

- `TG_SEN_MODE` (0x1F00) and `TG_VF_CON` (0x1F04) accept bit 0 and hold it.
- **`CTL_EN` at 0x004 stays 0**, and `INT_STATUS` (0x104) never leaves 0 - no
  interrupt of any kind, which is consistent with the pipeline being disabled.
- `0x0010` (ISP7.1's `REG_CTL_MOD5_EN`) stays 0; nothing has written it.

The reason `0x004` is 0 is now clear from the sources: **the ISP6S vendor driver
never writes the pipeline-enable registers.** `inc/cam_regs.h` has no
`CAMCTL_EN` symbol at all. Enabling CAM_EN / TG_EN / IMGO and every other
engine is part of the **command queue table** - that is what libcamera's
`composer/desc_table_*.h` contains, and it is what the vendor `cqdump`
recording's 3159-entry init record was.

So the standalone TG test needs that value written by hand first. We already
have it from our own earlier work: the mainline runs used
**`0x004 = 0x0516ffef`**, recovered from that same recording.

Also noted from `mtk_cam-regs.h`, **but those are ISP7.1 offsets and only the
bit meanings transfer to ISP6S** - see 8s for the ISP6S map, which differs:

```
#define SCQ_EN              BIT(20)     /* ISP7.1 only - ISP6S has no SCQ */
#define CQ_THR0_EN          BIT(0)
#define CTL_DB_EN           BIT(4)
#define TG_SEN_MODE_CMOS_EN BIT(0)
#define TG_VFDATA_EN        BIT(0)
```

**Correction to what this section originally said:** ISP6S has no SCQ and no
sub-CQ at all (`grep -n 'CQ_SUB\|SUB_THR\|SCQ' inc/cam_regs.h` returns
nothing), so the `0x00100010` the vendor reset leaves is *not* SCQ mode, and
8p's sub-CQ discussion does not apply here. 8i's open question is answered by
the ISP6S map in 8s instead.

### Next concrete action

In one process: `pwr 7 1`, `reset 7`, `mm 1a030000`, write `0x004 = 0x0516ffef`,
set `0x1F04` bit 0 and `0x1F00` bit 0, then poll `0x104` for VS|TG1|SOF
(bits 0, 1 and 6 - that is the `0x0043` our mainline driver used to see).
If interrupts appear, the TG is running without a sensor and the CQ can be
tested against it; if they do not, a sensor has to be routed into CAM_A first
and that becomes the next task instead.

## 8s. The command queue cannot be made to run without a sensor

### The ISP6S register map, measured

Everything below is read from `inc/cam_regs.h` in this tree, whose example
addresses (`0x1A030210`, `0x1A030074`, `0x1A030154`) confirm that module 7's
register file starts at `0x1a030000` and that these are plain offsets:

```
CAM_REG_CTL_EN            0x0004      CAM_REG_CTL_EN2          0x0008
CAM_REG_CTL_EN3           0x000c      CAM_REG_CTL_DMA_EN       0x0014
CAM_REG_CTL_DMA2_EN       0x0018      CAM_REG_CTL_START        0x0074
CAM_REG_CAMCQ_CQ_EN       0x0200      CAM_REG_CQ_THRn_CTL      0x0210 + 12n
CAM_REG_CQ_THRn_BASEADDR  0x0214 + 12n (third word at 0x0218 + 12n)
CAM_REG_CTL_RAW_INT6_EN   0x0150      CAM_REG_CTL_RAW_INT6_STATUS 0x0154
CAM_REG_TG_SEN_MODE       0x1f00      CAM_REG_TG_VF_CON        0x1f04
CAM_REG_TG_INTER_ST       0x1f3c      CAM_REG_DMA_CQ_COUNTER   0x40ac
```

- Thread stride is **12 bytes**, i.e. `CTL / BASEADDR / <third word>` and no
  more: `CQ_THR1_CTL` is 0x21c and `CQ_THR24_CTL` is 0x330, both exactly
  0x210 + 12n. ISP6S therefore has **no separate DESC_SIZE and no MSB**.
- `CAMCQ_CQ_CTL` bit0 = EN, bits 4..5 = MODE field (1 = immediate, 2 =
  continuous), bit8 = DONE_SEL. `CAMCTL_START` bit0 = CQ_THR0_START.
- `CTL_EN` is at **0x0004 in ISP6S** (0x0008 is EN2). The ISP7.1 header used
  for earlier reasoning has it at 0x0000; that layout does not apply.

### What the vendor HAL actually does with the queue

From the CQ recording (126717 lines, `cam_a` prefixed writes):

```
0x004 = 0516ffef   0x008 = 3a3ffd88   0x00c = 01ebb01e
0x014 = 000bf785   0x018 = 00000308
0x200 = 00000112   (written once)
0x210 = 00000010, then 00000011, then 00000021   (EN + MODE transitions)
0x214 = <ring base>   written 305 times, 5 distinct rings
0x218 = 00000db8      written ONCE, immediately after the first 0x214
0x074 = never written at all
```

Two conclusions fall out of that:

- **0x218 is a size, not the base MSB.** It is written once while the base is
  rewritten 305 times, and every other buffer address in the recording
  (`0x4820` IMGO `e874d000`, `0x44a0` AAO `f8c46000`, ...) is a plain 32-bit
  address whose high word is 0. 3512 = 439 x 8 bytes.
- **The HAL never triggers the queue from software.** `CTL_START` does not
  appear. The ring base is simply re-pointed once per frame and the queue
  executes at the next VS - which is what `mtk_cam-raw.c` says in 8p.

### Six configurations measured, none executes

Tool `isp6s` at `8a955e5b`, image b541, one process per row, `CTL_EN` always
set to 0x0516ffef, ring = one descriptor writing a known pattern plus END:

| 0x200 | 0x210 | 0x218 | trigger | target reg | result |
|---|---|---|---|---|---|
| 00100010 | 11 | 0 | 0x074<-1 | 0x0a0 | unchanged |
| 00000112 | 11 | 0 | 0x074<-1 | 0x0a0 | unchanged |
| 00000112 | 11 | 24 | 0x074<-1 | 0x0a0 | unchanged |
| 00000112 | 21 | 0 | 0x074<-1 | 0x0a0 | unchanged |
| 00000010 | 01 | 0 | 0x074<-1 | 0x0a0 | unchanged |
| 00000112 | 11 | db8 | 0x074<-1 | 0x0a0 | unchanged |
| 00100010 | 11 | - | 0x074<-1 | 0x0060 | unchanged |
| 00100010 | 21 | - | none | 0x0060 | unchanged |
| 00000112 | 11 | - | 0x074<-1 x2 | 0x0060 | unchanged |

In every row the tool verified its own writes: `0x210`, `0x214` and `0x218`
read back exactly what was written, so this is not a failed write. `0x0150`
was set to 1 to unmask CQ_THR0_DONE, yet `0x0154` never shows bit 0 and
`0x40ac` (DMA_CQ_COUNTER) never leaves 0. `0x0060` was used as the target for
the last three rows specifically to rule out 0x0a0 being read-only; it is
writable - the vendor table writes 0x000b6005 there - and the queue still did
not touch it.

Also ruled out, by reading the source rather than by experiment:

- `EP_NO_CLKMGR` looked like it might be skipping the real clock enables, but
  it is defined inside `#ifdef EP_STAGE` and `EP_STAGE` is commented out, so
  `ISP_EnableClock()` takes the CCF branch and `Prepare_Enable_ccf_clock()`
  does `clk_prepare_enable()` on all 18 DTS clocks.
- `ISP_mmap` refuses module 0 (`mmap 0x1a000000 ...: Resource temporarily
  unavailable`), so the internal `CAMSYS_REG_CG_CON`/`CG_CLR` gates cannot be
  cleared from userspace yet. The value observed at close is 0x7de3a.

### The conclusion

The queue engine never fetches in any configuration reachable from
userspace. The one precondition we cannot supply is a **TG frame start**:
`0x210` mode 2 is continuous and is the mode the HAL uses, mode 1 (immediate)
plus a software `CTL_START` does nothing, and the vendor's own driver never
writes `CTL_START` either. A TG produces VS only when something feeds
SENINF/CAM_A, i.e. a real sensor - and no imgsensor driver exists in this
tree yet.

So the next step is not another register combination. It is either porting a
sensor driver so CAM_A's TG can be started, or accepting that the ISP can only
be exercised end-to-end once a sensor exists.

## 8t. Reading the ISP register file without flashing anything

`reboot bootloader` on the serial console does **not** reliably reach LK's
fastboot any more: three attempts rebooted straight back into Alpine, and so
did a `bootonce-bootloader` command written into the Android BCB at offset 0 of
`misc` (`/dev/sdc1`). That made every kernel tweak cost a physical power cycle,
so the work moved to a path that needs no boot image at all.

### rpoke

`mt6833-port/build/tools/rpoke.c` (plus `start.S`) is a 3144-byte static
aarch64 binary with **no libc** - it only issues raw syscalls. It is small
enough to push over the 115200 console:

```
stty -echo
: > /tmp/b64
printf %s <200 base64 chars> >> /tmp/b64      # repeated, 21 times
stty echo
base64 -d /tmp/b64 > /sbin/rpoke && chmod +x /sbin/rpoke
```

`/sbin/rpoke r PHYS [N]` dumps N words, `/sbin/rpoke w PHYS VAL` writes one.
It goes through **`/dev/mem` mmap**, not read(): `dd if=/dev/mem` returns
nothing for these windows even with `CONFIG_STRICT_DEVMEM=y` (which only
fences System RAM), but `mmap` works. Keep a copy in `/sbin`, not `/tmp` -
`/tmp` is tmpfs and the upload is lost on reboot.

### The CAMSYS window, measured

With `isp6s` holding the module open (`pwr 7 1` in the background), so the
CAMSYS bus clock is on:

```
0x1a000000  0007de3a     CAMSYS_REG_CG_CON    <- the exact value the vendor
                                                driver prints at close
0x1a000010  0000001b
0x1a000014  00000b24
0x1a000018  00000014
0x1a00001c  00000b24
0x1a004008  32100000     }
0x1a004010  03020100     } SENINF, readable and stable
0x1a004014  00000004     }
```

So the ISP6S CCF path really does leave the internal gates shut:
`ISP_EnableClock()` enables the 18 DT clocks but never writes `CG_CLR`,
because that only happens under `EP_NO_CLKMGR` (see 8s).

**Writing the gate register works, but only with the exact mask.** Writing
`0xffffffff` to `CG_CLR` (0x1a000008) put the block into a state where every
register read back 0 and `CG_CON` read `0x12345678`; it did not recover until
the next reboot. Writing the observed mask does what it should:

```
CG_CON  0x1a000000        = 0x0007de3a
w 0x1a000008 0x0007de3a
CG_CON  0x1a000000        = 0x00000000     <- all internal gates open
```

That gives userspace a way to open the internal gates that the driver's CCF
path leaves closed - without touching the kernel.

### The MT6833 SENINF has no TG at the ISP7.1 offset

`mtk_cam-seninf-hw_phy_3_0.c` puts the TG at `if_base + 0x0f00 + 0x1000*i`
(so 0x1a004f00 for the first interface, `TM_CTL` at +0x8). On MT6833 that
address is dead - writes do not stick even with the gates open:

```
w 0x1a004f08 0x00000001   -> reads back 00000000
w 0x1a004f0c 0x03e80fa0   -> reads back 00000000
```

Together with `grep -r TESTMDL` finding nothing in either the 4.14 or the 6.6
vendor tree, the ISP7.1-style **SENINF test-pattern generator does not look
like it exists on this part**. The VS generator to look for is the CAM's own
TG (`CAM_REG_TG_SEN_MODE` 0x1f00, `CAM_REG_TG_VF_CON` 0x1f04), which needs a
real MIPI stream from SENINF.

### Sensor sources are obtainable after all

`SantiPT007/kernel_xiaomi_mt6833` @ `camellia-6.6` contains
`kernel_device_modules-6.6/drivers/misc/mediatek/imgsensor/src/`, and with
`common/v1` checked out it ships real sensor subdrivers -
`aladdin_ov02b1b`, `aladdin_ov08d10`, `aladdin_ov50d40`, `atom_imx355`,
`atom_ov50d40`, `atom_s5k5e9yx04`, `gc05a2_mipi_raw`, `hi5022q_mipi_raw23618`.
That is the MT6833 sibling of the ISP6S driver this tree already carries, so
porting a sensor is a known quantity rather than a hope.

Ready-made SENINF offsets for this part, from
`imgsensor/src/isp6s/seninf/seninf_impl.c` and `mt6853/seninf/seninf_irq.c`:

```
SENINF_CAM_MUX_CTRL_0..3   0x0400 0x0404 0x0408 0x040c
SENINF_CAM_MUX0_OPT        0x0420
SENINF_CAM_MUX0_CHK_CTL_0  0x0500
SENINF_CAM_MUX0_CHK_CTL_1  0x0504
CSI2 / irq status          0x0ac8   (relative to each 0x1000 seninf instance)
```
