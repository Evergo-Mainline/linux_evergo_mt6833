.. SPDX-License-Identifier: GPL-2.0

=================================================
MT6833 (evergo) camera bring-up: what was learned
=================================================

This is a bring-up log, not documentation of a finished driver.  It records
what was established about the MT6833 camera path so that the next person does
not have to rediscover it.  Everything below was measured on a Redmi Note 11T
5G (MT6833P, "evergo") running this tree, cross-checked against a live
register dump taken from the vendor kernel with the stock camera streaming.

The short version
=================

There are two MIPI virtual channels coming out of the S5KJN1, and they go to
two different consumers::

  S5KJN1 --+-- VC0 / data type 0x2B (RAW10) / 4080x3072 --> SENINF mux0
           |                                               --> CAM_A (ISP), needs the CQ engine
           |
           +-- VC1 / data type 0x30 / 636x3056 (640 B lines) --> SENINF mux1
                                                             --> cammux5 --> CAMSV3

CAMSV3 therefore does *not* carry the main image.  It carries the sensor's
second stream, which by data type (MIPI "User Defined 8-bit") and geometry is
phase-detection / metadata rather than a picture.  Any attempt to point CAMSV
at the 4080x3072 stream is off-design.

This tree drives CAMSV, so ``mtk_seninf_mt6833_start()`` departs from the
vendor routing in exactly one place: cammux5 is pointed at whichever mux the
driver started, and its option word and check window are rewritten for VC0 /
RAW10 at the requested geometry.  That is an experiment, not the vendor
configuration.  It does not currently receive data either; see "What is still
missing" below.

Register map of CAMSV 3.0
=========================

The driver maps one 0x1000 window through three base pointers.  The offsets
below are absolute, i.e. exactly what ``evcam peek 0x1a092000`` shows::

  regs      = base + 0x010   MODULE_EN 0x010  FMT_SEL 0x014  INT_EN 0x018
                             INT_STATUS 0x01c  SW_CTL 0x020
                             CLK_EN 0x030  PAK 0x04c
  regs_tg   = base + 0x120   TG_SEN_MODE 0x130  TG_VF_CON 0x134
                             TG_GRAB_PXL 0x138  TG_GRAB_LIN 0x13c
                             TG_PATH_CFG 0x140  TG_INTER_ST 0x16c
  regs_img0 = base + 0x420   BASE 0x420  XSIZE 0x430  YSIZE 0x434
                             STRIDE 0x438  CON 0x43c  CON2 0x440
                             CON3 0x444

Two traps live here:

* The IMG0 window sits at +0x10..+0x24 *inside* the bank, not at
  +0x08..+0x18 as on MT8183.  Using the MT8183 offsets writes every window
  register eight bytes early, feeding a stride where the hardware expects a
  width; the DMA then raises IMGO_ERR on every frame.
* ``SW_CTL`` is ``regs + 0x010``, i.e. 0x020 absolute, which is also what the
  vendor's ``CAMSV_REG_SW_CTL`` says.  0x040 is not SW_CTL at all: writing the
  IMGO reset trigger there leaves the real register untouched, so the reset
  never starts and the poll times out -- which reads like a wedged block
  rather than a wrong offset.

Values confirmed against the vendor dump
----------------------------------------

===================================  ==================================
Register                             Vendor live value
===================================  ==================================
MODULE_EN (0x010)                    0x40000015
FMT_SEL (0x014)                      0x00000000
INT_EN (0x018)                       0x00031871
PAK (0x04c)                          0x00000048
TG_SEN_MODE (0x130)                  0x00012001
TG_VF_CON (0x134)                    0x00000001
TG_GRAB_PXL / TG_GRAB_LIN            0x027c0000 / 0x0bf00000
TG_PATH_CFG (0x140)                  0x00000000
IMGO XSIZE / YSIZE / STRIDE          0x0000027f / 0x00000bef / 0x08070280
IMGO CON / CON2 / CON3               0x80000080 / 0x00400030 / 0x00200010
===================================  ==================================

XSIZE is ``bytes-per-line - 1``: 640-1 here, 8160-1 for the main stream.

Bit 29 versus bit 30 of MODULE_EN matters.  0x20000015 raises an IMGO_ERR
storm of roughly 230000 interrupts per second, which is enough to starve the
SPI bus and take the touchscreen down with it; 0x40000015 does not.

CAMSYS clock gates
==================

``CAMSYS_MAIN + 0x00`` (``CG_CON``) reads 0x0003ea3a on this board while the
vendor kernel leaves 0x0003da3a, so two bits differ and in opposite
directions: bit 13 is set only here, bit 12 only there.  Bit 13 gates the
CAMSV block, and while it is set the CAMSV interrupt line never moves at all
-- it stays at whatever the boot sequence left it at -- even though the
register block is perfectly reachable and writable through the bus clock.
The driver therefore clears bit 13 by writing ``BIT(13)`` to ``CAMSYS + 0x08``
(``CG_CLR``), which lands CG_CON on 0x0003ca3a.  Bit 12 is deliberately left
alone: the vendor's CCU driver calls it ``CCU_CGPDN`` and CCU is not part of
this path.

SENINF routing
==============

The vendor CAM_MUX crossbar word at ``0x1a004404`` is 0x07060104, i.e. cammux5
selects SENINF mux1.  Each cammux also has an option word at
``0x0420 + 4 * n`` and a window at ``0x0500 + 0x10 * n``; for cammux5 those
are 0x00300103 (VC 1, data type 0x30) and 0x0bf0027c (3056 x 636).

The mux blocks are at 0xd00 and 0x1d00.  The vendor dump shows mux0 carrying
the main 4080x3072 stream and mux1 the 636x3056 one::

  mux0   0xd04=0x001f0208  0xd20=0x0c000ff0  0xd28=0x01fd0000
  mux1   0x1d04=0x001f0209  0x1d20=0x0bf0027c  0x1d28=0x004f0000

Note mux1 is not described anywhere in the golden snapshot the driver carries,
so it has to be programmed explicitly; leaving it alone is why cammux5
originally pointed at an mux that had never been configured and the TG sat
there with no sync at all.

What is still missing
=====================

Everything on the SENINF side now matches the vendor snapshot byte for byte,
and the receive path is measurably alive:

* ``SENINF_mux0 + 0x34`` reads 0x08a206b8 while streaming, i.e. 0x08a2 = 2210
  of 3072 lines received with 1720 pixels into the current line.  VC0 / RAW10
  really does arrive at mux0.
* ``SENINF_mux1 + 0x34`` reads 0x0000027b, i.e. one full 636-byte VC1 line.
  ``SRC_SEL`` 9 does select the sensor's second virtual channel.
* The CSI-2 packet header at ``0x1a006ad4`` shows both streams interleaved::

    0x13ec002b   5100 bytes, data type 0x2b (RAW10), VC 0
    0x027b0130    635 bytes, data type 0x30,        VC 1
    0x00030101   short packet (frame start / end)

Neither capture engine completes a frame, though.

CAMSV raises ``SV_VS1_ST | SV_SOF_INT_ST`` (INT_STATUS 0x41) at about 22/s and
never raises PASS1_DON.  That is true for every combination that can be
expressed with registers:

* cammux5 <- mux0, VC0 / RAW10, 4080x3072 (the configuration this tree ships)
* the same with the vendor's 10-bit line packing: XSIZE 5103, stride 5104,
  ``IMGO_CON`` 0x80000600
* cammux5 <- mux1, VC1 / data type 0x30, 636x3056, with the vendor's exact
  option word, check window, ``FMT_SEL``, ``PAK`` and ``TG_PATH_CFG``
* ``FMT_SEL`` 0 and 1, ``PAK`` 0x6 and 0x48, ``TG_PATH_CFG`` 0x1000 and 0x1430

On CAM_A the picture is now better than "no sync at all" but still no frame:

* ``TG_INTER_ST`` (0x1f3c) does advance while the sensor streams
  (``...0203`` -> ``...0403``, bit 0 set), ``TG_SEN_MODE`` 0x00016001 and
  ``TG_VF_CON`` 0x00000001, so TG/VF are running, not merely powered.
* ``CTL_EN`` 0x0516ffef, ``CTL_EN2`` 0x3a3ffd88, ``CTL_EN3`` 0x01ebb01e,
  ``DMA_EN`` 0x000bf785 (IMGO bit 0 set) -- everything the vendor enables is on.
* ``IMGO_BASE_ADDR`` 0xfe000000 (the driver's own 24 MiB coherent block),
  ``YSIZE`` 0x0bff (3072-1), ``CON`` 0x80000600, ``DRS`` 0x84000400.
* The HAL snapshot's ``IMGO_XSIZE`` is 0xa27 (2600 bytes/line).  Rewriting it
  to 0x13eb (the measured 5100-byte packed RAW10 line minus one) changes
  nothing: still no frame, still no PASS1_DON.  So the wrong XSIZE was not the
  blocker -- do not re-run that experiment.
* ``CTL_RAW_INT_EN`` (0x0100) reads 0x00877c73, i.e. ``HW_PASS1_DON_ST``
  (bit 14, 0x4000) *is* enabled, and the interrupt simply never fires.
* Clearing bit 31 of ``IMGO_CON`` (0x80000600 -> 0x00000600), in case that bit
  meant "take the base address from the CQ each frame", also changes nothing.
  Restored afterwards.
* Reading IMGO and the neighbouring window with ``regdump`` shows
  0x4050..0x407c all reading 0xffff0000.  That block is unimplemented, so
  ``imgo_err`` is meaningless as a health signal and has misled several
  sessions; use ``cqcnt``/``frame`` instead.

Useful tools added to the CAM_A driver for this work (all under
``/sys/kernel/debug/camraw/``): ``regdump`` takes ``<offset> <words>`` and
prints a read-only window (``poke`` always writes first, so it cannot observe
a register without disturbing it).  Both ``regdump`` and ``camsys`` had to read
their private data through ``file->private_data`` -> ``struct seq_file`` ->
``.private``: with ``single_open()`` the driver pointer is *not* in
``file->private_data``, and ``camsys`` had silently never worked at all.

Things already ruled out, so they do not have to be re-checked
=============================================================

* **SMI / LARB is not the missing piece.**  ``mt6833.dtsi`` already carries
  ``smi_common@14002000`` plus ``smi_larb13/14/16/17`` (mt6779 compatible) and
  ``CONFIG_MTK_SMI=y``.  grep ``mt6833-xiaomi-evergo.dts`` alone shows
  nothing because the nodes live in the included dtsi.
* **The VF-on step is just** ``TG_VF_CON |= 1``; the adjacent
  ``CAM_REG_DBG_SET = 0x007c0000`` in the vendor path is a debug selector,
  not a handshake.  CAM_A already reads ``0x00000001``.
* **SCQ has no register block of its own.**  ``cam_regs.h`` contains no
  ``SCQ`` symbol at all; ``CAMCQ_CQ_EN`` (0x200) bit 20 is only a mode flag
  ("SCQ does not support CQ recovery"), and the same ``CQ_THR*`` registers are
  used either way.  This board boots with 0x200 = 0x00100010 (bit 4 + bit 20);
  clearing bit 20 works and does not hang, but changes nothing.
* **The ISP path genuinely needs the CQ engine** -- the per-frame
  ``IMGO_BASE_ADDR`` comes from a CQ descriptor, so a non-executing CQ means no
  capture no matter how correct the static registers are.  That is the single
  remaining blocker.
* **Five descriptor encodings have now been tried and all fail.**  With the
  ring programmed correctly (``SIZE``/``BASEADDR``/``CTL`` all verified by
  reading them back), and touching ``CTL_START`` (0x074) bit 0, none of these
  ever wrote the target register:

  1. ``{value, absolute_addr}``
  2. ``{value | 1<<27, absolute_addr}``
  3. ``{value | 2<<27, absolute_addr}``
  4. ``{value | 3<<27, absolute_addr}``
  5. ``{addr | 2<<27, data_ptr}`` -- the "indirect/virtual" form suggested by
     the HAL enum name and by ``word1`` pointing inside the block
  6. the indirect form followed by an explicit ``{0, 0}`` terminator
  7. the direct form followed by an explicit ``{0, 0}`` terminator

  ``cqcnt`` (0x40ac) stays 0 and ``CQ_THR0_CTL`` keeps whatever was written to
  it, i.e. nothing consumes the ring.

* **The vendor's own success criterion confirms CQ never ran.**  In
  ``CQ_Recover_start`` the vendor checks, after triggering, that
  ``CQ_THR0_BASEADDR`` has *changed* (``if (g_cqBaseAddr - BASEADDR) == 0 ->
  fail``).  Ours stays at the value ``cqsched`` wrote, forever.  Note also
  that ``CTL_START_ST`` (0x0078) reading 0 is *not* evidence of anything --
  the vendor's wait loop exits when that bit *clears*; the real signal is the
  CQ-done interrupt, and we get no interrupt at all.

* **Clock gating is ruled out.**  ``CAMSYS CG_CON`` was walked from
  ``000fff3a`` all the way to ``00000000`` (every gated bit released, via
  ``CG_CLR`` in three safe steps, bit groups 8-11 / 12-15 / 16-19 / 1,3,4,5)
  and CQ still did not run.  Writing 0 to ``CAMSYS_SW_RST`` (0x1a00000c,
  "release everything") also changed nothing.

* **Power domains are already correct in DT.**  ``camraw`` carries
  ``power-domains = <CAM_RAWA>, <CAM_RAWB>`` and ``iommus = <&iommu 0x200>,
  <&iommu 0x202>`` (0x202 is the CQ descriptor ring); ``camsys_rawa`` carries
  its own ``power-domains``, and the driver's ``clk_bulk_prepare_enable``
  brings them up.  Declaring them was never the problem.

* **Likely reason: SCQ needs secure-world setup.**  The block boots with
  ``CAMCQ_CQ_EN`` (0x200) = ``0x00100010``, i.e. bit 20 set, which the vendor
  source documents as SCQ mode ("SCQ does not support CQ recovery"), and the
  vendor tree also carries a CCU driver whose clock-gate bit is called
  ``CCU_CGPDN``.  ``IspDrvImp::setSCQMode()`` in libcamdrv_isp.so turned out to
  be a pure software setter (``str w1, [x0, #0x44]``, no register write), so
  the mode is established elsewhere -- most plausibly by a secure-world agent
  that mainline cannot reproduce.  Clearing bit 20 is harmless but insufficient.

**Bottom line: everything reachable by writing registers has been tried.**  The
only remaining avenues are (a) port the vendor's GPL ``camera_isp.c`` CQ path
to sit on top of this driver the way MT6895-Mainline imported ``mtk-isp``, or
(b) accept that CAM_A capture is not reachable on mainline for this SoC.

### The vendor's own CQ sequence, recovered from its HAL trace

An ispdbg trace of the vendor kernel with the stock camera running contains the
exact CQ programming HAL does (``ispcap/rec-cq-1121-235842.txt``):

```
cam_a 01a030200=00000112     CQ_EN       = 0x112
cam_a 01a030210=00000010     THR0_CTL    = 0x10    EN=0, MODE=1
cam_a 01a030214=f8d3b000     THR0_BASE   = IOVA
cam_a 01a030218=00000db8     THR0_SIZE   = 0xDB8 (3512 = the whole ring)
cam_a 01a030210=00000011     THR0_CTL    = 0x11    EN=1, MODE=1 (immediate)
cam_a 01a030214=fa769000     ...then a new BASEADDR per frame
cam_a 01a030210=00000021     THR0_CTL    = 0x21    EN=1, MODE=2 (continuous)
```

Two things this corrected in the earlier attempts: ``0x200`` **is** written
blindly by the vendor (0x112), and ``SIZE`` is the **ring size 0xDB8**, not the
byte length of the descriptors being submitted.

Replaying this sequence verbatim -- with ``CTL_EN`` = 0x0516ffef (the full
1397-register CAM_A config pushed first), ``0x200=0x112``, ``0x210=0x10``,
``0x214=fe000000``, ``0x218=0xdb8``, ``0x210=0x11`` -- still does **not**
execute anything: ``CQ_THR0_BASEADDR`` never advances, no interrupt arrives,
and none of the three descriptor layouts (``{value,addr}``, ``{addr,value}``,
indirect ``{addr|2<<27, data_ptr}``) ever touches the target register.

So the configuration is reproducible from the vendor's own trace and the engine
still stays idle.  Combined with everything above (correct clocks, correct
reset, correct power, no content consumed, no interrupt ever), the only
remaining explanation is that the CQ block requires an initialisation that does
not happen through the AP's register window -- consistent with the SCQ /
secure-world hypothesis.

### How MT6895-Mainline solved it, and why it does not transfer

MT6895-Mainline/linux imports MTK's own driver tree wholesale instead of
reimplementing it::

    drivers/media/platform/mtk-isp/
      Makefile          obj-y += camsys/ ; mtk-hcp/ ; imgsys/ ; mtk-ipesys-me/
      camsys/Makefile   -> include Kbuild            (MTK's own build wrapper)
      camsys/Kbuild     -> obj-y += isp7_1/
      isp7_1/Kbuild     -> obj-y += cam/
      isp7_1/cam/       mtk_cam.c (303K), mtk_cam-raw.c (275K), mtk_cam-sv.c ...

It works because ISP 7.1 has kernel-side CQ support to import.  Their
``initialize()`` in ``mtk_cam-raw.c`` shows the full MTK CQ model::

    val = readl(REG_CQ_EN);                       /* 0x200 equivalent */
    val |= SCQ_EN;   writel(val, REG_CQ_EN);
    writel(0xffffffff, REG_SCQ_START_PERIOD);     /* required with SCQ_EN */
    writel(CQ_THR0_MODE_IMMEDIATE | CQ_THR0_EN, REG_CQ_THR0_CTL);
    writel(CQ_THR0_MODE_IMMEDIATE | CQ_THR0_EN, REG_CQ_SUB_THR0_CTL);
    writel(CAMCTL_CQ_THR0_DONE_ST, REG_CTL_RAW_INT6_EN);

and CQ completion is reported in ``CTL_RAW_INT6_STATUS`` (bit 0 =
``CQ_THR0_DONE_ST``), not in the main DMA interrupt register.

Two of those three have no MT6833 counterpart at all: ``cam_regs.h`` defines
neither ``REG_SCQ_START_PERIOD`` nor ``CQ_SUB_THR0_CTL``.  The third one does
exist (``CTL_RAW_INT6_EN`` = 0x0150, ``STATUS`` = 0x0154) and was tested: it
read 0 before, was set to 1, and ``CQ_THR0_DONE_ST`` still never appeared and
the descriptor was still not executed.

So ISP 3.0 simply lacks the SCQ / sub-CQ machinery that makes CQ work on
ISP 7.1, and its userspace counterpart (``libccd.so`` semantics, "userspace
daemon composes the CQ descriptor table") is not available either.  Note also
that MT6895-Mainline themselves added a ``xaga_cq_skip`` module parameter to
*avoid* running the CQ for diagnostics, and that their CQ is executed by the
**GCE** reading a command stream ("GCE executes whatever it reads as
instructions") rather than by a standalone CQ engine as on MT6833.

### GCE submission was tested too, and does not help

``camraw`` already carries a ``gcepa`` node that writes registers through the
GCE with ``cmdq_pkt_write_pa()`` (physical-address mode, no subsys table
needed), and ``gce`` for subsys-based writes with ``CMDQ_SUBSYS_CAMSYS`` = 29.
Replaying the whole CQ sequence through GCE PA mode instead of AP writes --
0x200=0x112, 0x210=0x10, 0x214=iova, 0x218=0xdb8, 0x210=0x11 -- produces
exactly the same result: ``BASEADDR`` unchanged, ``CTL_RAW_INT6_STATUS``
(0x0154) still 0, target register untouched.  So the block does not
discriminate between AP and GCE writers; it is simply not running.

### Summary of everything tried (all fail, all recorded)

| Attempt | Result |
|---|---|
| 7 descriptor encodings | no execution |
| `0x200` SCQ bit cleared / bit 28 set | no change |
| `CG_CON` walked to 0x00000000 (all gated bits released) | no change |
| `CAMSYS_SW_RST` written 0 | no change |
| vendor HAL sequence replayed verbatim (0x112 / 0xdb8 / 0x11) | no execution |
| `CTL_RAW_INT6_EN` = 1 (CQ done interrupt) | no completion |
| GCE PA-mode submission of the same sequence | no execution |
| SCQ/SUB-CQ registers from ISP 7.1 | **do not exist on MT6833** |
| power domains / IOMMU / clocks | already correct |

  ``cqcnt`` (0x40ac) stays 0 and ``CQ_THR0_CTL`` keeps whatever was written to
  it, i.e. nothing consumes the ring.  Since the ring programming itself is
  verified, the missing piece is not the descriptor syntax but something the
  engine needs before it will run at all.

* **Likely reason: SCQ needs secure-world setup.**  The block boots with
  ``CAMCQ_CQ_EN`` (0x200) = ``0x00100010``, i.e. bit 20 set, which the vendor
  source documents as SCQ mode ("SCQ does not support CQ recovery"), and the
  vendor tree also carries a CCU driver whose clock-gate bit is called
  ``CCU_CGPDN``.  ``IspDrvImp::setSCQMode()`` in libcamdrv_isp.so turned out to
  be a pure software setter (``str w1, [x0, #0x44]``, no register write), so
  the mode is established elsewhere -- most plausibly by a secure-world agent
  that mainline cannot reproduce.  Clearing bit 20 is harmless but insufficient.

CAM_A is worse: ``/sys/kernel/debug/camraw/irqstats`` reports ``irq_count=0``
and ``TG_INTER_ST`` bit 0 (VS) is never set, so the full-ISP path does not even
see frame sync.

Two related observations worth keeping:

* ``CAMSV_SW_CTL`` (0x020) reads 0x00000002 -- ``IMGO_RST_ST`` -- and writing
  0 does not clear it, while the vendor kernel leaves the register at 0.
* The vendor's CQ rings cannot be recovered by reading ``CQ_THR0_BASEADDR``
  (0x1a030214): the address changes frame to frame and the buffer it pointed
  at has already been recycled, so what comes back is stream data, not
  descriptors.  Do not spend another session on that.

So the gap is not in SENINF register programming any more.  It is in the
handshake between the SENINF mux output and the capture engine, which the
vendor drives from the closed ``mtk-isp/camsys`` driver.  The MT6895 mainline
port solved the same class of problem by importing MTK's ``mtk-isp`` sources
wholesale instead of reimplementing them; see
``drivers/media/platform/mtk-isp/camsys/`` in MT6895-Mainline/linux.  MT6833 is
ISP 3.0 rather than 7.1, so the code is not reusable, but the approach is.

Method note for whoever continues: every CAMSV experiment has to be validated
against ``tg_vf_con`` before its ``don`` result means anything.  Poking
``TG_SEN_MODE`` (0x130) or ``TG_VF_CON`` (0x134) mid-stream disables the TG --
the written bit 0 reads back cleared -- and then an idle counter looks exactly
like a failed hypothesis.

Debugging tools
===============

``evcam peek <addr> [count] [stride]`` reads physical registers through
``/dev/mem``.  On this kernel it faults with SIGBUS for every camera address
(``CONFIG_STRICT_DEVMEM=y``), so treat it as unusable and read through the
drivers instead:

* ``/sys/kernel/debug/mtk-seninf/dump`` walks the whole 0xb000 SENINF window
  and prints ``<off> = <val>`` with offsets relative to 0x1a004000.  It is
  large, and ``dd if=... bs=256 skip=N count=1`` slices it -- ``skip`` is in
  units of 256 bytes and the file's seek offset *is* the register offset, so
  ``skip=13`` starts at 0xd00 (mux0) and ``skip=29`` at 0x1d00 (mux1).
* ``/sys/kernel/debug/mtk-seninf/poke`` (write ``<off> <val>``, both hex)
  and ``/sys/kernel/debug/mtk-camsv/poke`` (same, offsets absolute from the
  CAMSV base) let a suspect value be changed on a live stream, which is the
  only affordable way to iterate -- a kernel build costs a flash.
* ``/sys/kernel/debug/mtk-camsv/regs`` summarises the CAMSV state including
  the ``irqs=/don=`` counters that decide whether a frame ever completed.

``evcam cap`` writes a one-line summary of its buffers when it times out with
no frames.  A DMA that never ran and a DMA that ran but never signalled
completion look identical from userspace otherwise, and the difference decides
where to look next.

Camera work must not take the display down: the MM SMI common
=============================================================

The "MT6833 IOMMU/SMI, CAMSV, CAMRAW and PWM nodes" commit (195bbe26a) added
``smi_common: smi@14002000`` to ``mt6833.dtsi``.  That block is the **MM** SMI
common, and OVL0 -> RDMA0 fetch pixels through it.  Mainline mtk-drm never
takes an SMI larb (``grep -rn mtk_smi drivers/gpu/drm/mediatek`` is empty), so
nothing held the common on behalf of the display: the first camera larb that
probed and then went idle let it autosuspend, which runs
``mtk_smi_common_suspend() -> clk_bulk_disable_unprepare()`` and gates
``CLK_MM_SMI_COMMON`` / ``CLK_MM_SMI_GALS``.

Symptom (b508..b513): OVL0 raises ~16 frame-complete interrupts and then goes
silent for good, RDMA0 never completes a frame, every later commit dies in
``[CRTC:57:crtc-0] vblank wait timed out``, and the panel is left showing solid
colour blocks or nothing.  ``echo 0 > /sys/class/graphics/fb0/blank`` walks
``fb_blank_from_user -> drm_fb_helper_blank -> drm_client_modeset_dpms ->
commit_tail_rpm -> drm_atomic_helper_wait_for_vblanks`` and times out too.  The
timestamps name the culprit:

    [1.749687] evergo: ovl irq#17
    [1.760248] mtk-camraw 1a030000.camraw: enabled 10 clocks
    [1.775154] mtk-camraw 1a030000.camraw: cmdq client ready

Control: a build of 9b8da3d2 -- the distro builder's pinned "validated master
tip", before the camera merge, whose ``mt6833.dtsi`` has zero camera/SMI nodes
-- displays correctly.  That is what pointed at the merge rather than at
``drivers/gpu/drm/mediatek``, which is byte-identical between 9b8da3d2 and the
broken HEAD.

Fix (b516)
----------

The SMI common gets an opt-in DT property, so a bus whose consumers are not
modelled in Linux never powers itself down:

.. code-block:: dts

    smi_common: smi@14002000 {
            ...
            mediatek,pm-always-on;
    };

and ``mtk_smi_common_probe()`` honours it with ``pm_runtime_resume_and_get()``.

Ordering trap
-------------

``pm_runtime_resume_and_get()`` calls ``mtk_smi_common_resume()`` immediately,
and that begins with ``dev_get_drvdata(dev)``.  b515 placed the call *before*
``platform_set_drvdata(pdev, common)`` and took a NULL pointer dereference at
``common->plat`` (offset 0x18), from ``deferred_probe_work_func``:

    pc : mtk_smi_common_resume+0x28/0xe8
    NULL pointer dereference at virtual address 0000000000000018

Deferred probe is serial, so that single Oops stopped every later device from
probing: boot halted at ``random: crng init done``, no shell appeared on
ttyGS0, and the panel froze on the last frame it had -- which reads as
"display fine, console dead".  ``platform_set_drvdata()`` must come first.

Verified after b516:

    mtk-smi-common 14002000.smi: kept powered on (mediatek,pm-always-on)
    OVL keeps completing frames; no cut-here, no vblank/flip_done timeouts
    mtk-camraw still probes and takes its cmdq client

Rule for future camera work: any new SMI consumer on MT6833 must not let the MM
SMI common suspend, or it takes the display down with it.

Panel descriptor is still unresolved
------------------------------------

The unit reports CSOT through LK (``evergo: panel module: CSOT
(k16a_42_02_0b_vdo)``), but every configuration verified on hardware --
8bbf1230c (90 Hz timing), f69958615 (frame-done pipeline) and 9b8da3d2 -- drove
*both* modules with the Tianma descriptor, and 5da8a8d's CSOT override was never
verified.  b513 (forced Tianma) and b512 (CSOT with VSA 4/VBP 16, confirmed in
hardware by ``dsi-tmg: vsa=4 vbp=16``) fail identically, so the descriptor is
not what breaks the pipeline.  b516 still runs the Tianma descriptor because it
displays correctly; enabling ``k16a_trust_lk_lcm`` to get the CSOT DCS init back
is an open experiment, not a fix.


The "MT6895 approach" and why it does not transfer
=================================================

MT6895-Mainline/linux (branch ``7.3-mt6895-xiaomi-xaga``) does not extend
``drivers/media/platform/mediatek/`` with an ISP driver.  It imports a
separate tree, ``drivers/media/platform/mtk-isp/``, which is MediaTek's own
V4L2 camera stack: SENINF, CAMSYS, the CAM (ISP) block, the command queue
engine, per-frame buffer pools and the feature (M2M/stagger/mstream) layers,
181 files in total.  For MT6895 the platform back end is
``mtk-isp/camsys/isp7_1/`` (86 files) with ``mtk_cam-plat-mt6895.c`` holding
the SoC register tables.

That stack is worth having because the CQ handling -- which is the blocker
described above -- lives inside it (``mtk_cam-ctrl.c``, ``mtk_cam-raw.c``)
rather than in a userspace HAL.

It does not transfer to MT6833, though, because **MediaTek never wrote an
ISP6S back end for mtk-isp**:

* MT6895-Mainline has ``camsys/common`` + ``camsys/isp7_1`` only.
* The MT6833 6.6 vendor tree (``SantiPT007/kernel_xiaomi_mt6833``,
  ``camellia-6.6``) carries ``mtk-isp`` under
  ``kernel_device_modules-6.6/``, but its platforms are ``isp7s``,
  ``isp71`` and ``isp7sp`` -- again nothing for ISP6S.
* MT6833 belongs to the generation where the kernel only had
  ``camera_isp.c`` (register level ISP control) and everything above it --
  SENINF mux, CSI-2 receiver, D-PHY, CQ descriptor scheduling -- was
  programmed by the camera HAL from userspace through ``/dev/seninf`` and
  ``/dev/camera-isp``.  That is also why the vendor tree contains no
  SENINF driver at all.

So "port mtk-isp to MT6833" means writing an ``isp6s`` back end: CAMSYS and
SENINF programming, the CQ descriptor format and execution, CAM register
tables and per-frame buffer management.  That is a re-implementation of what
``camera_isp.c`` already does, which this tree already carries a port of
(``drivers/misc/mediatek/cameraisp/src/isp_6s/``).  In other words the
mtk-isp route and the ``isp_6s`` route converge on the same vendor code; the
difference is only which framework drives it.

Status of the mainline V4L2 path today
======================================

What works, measured on evergo:

* ``s5kjn1`` probes, reports chip id 0x38e1, powers up in the vendor rail
  order, streams, and its MIPI lane/PLL registers read back as programmed
  (``lanes=0301 lane_en=1002 pll300=0006 pll306=008c``).
* ``mtk-seninf`` binds it to SENINF port 0 and the media graph builds
  (s5kjn1 -> 1a004000.seninf -> 1a092000.camsv -> /dev/video0).
* The D-PHY registers match ``mt6833_phy_golden[]`` exactly.
* The MT6833 CSI-2 register offsets in ``mtk_seninf.c`` were wrong by
  0x2000 and are fixed; before that fix the misdirected writes also
  clobbered the SENINF mux enable at 0xd00.

What does not work: no packets reach either SENINF mux (``mux0 + 0x34`` and
``mux1 + 0x1d34`` both stay 0, and mux1 is not even enabled).  With the
sensor emitting and the PHY programmed, the remaining gap is in the SENINF
side of the path, and its reference implementation is the vendor HAL, which
is not in any tree we can read.

Practical next steps, in order of cost
======================================

1. Capture a live register dump of SENINF/CSI-2/PHY from the stock Android
   HAL while it is streaming (needs the stock ROM or a working HAL), and
   diff it against the golden tables.  This is how the existing golden
   tables were produced, so it is known to work -- it just needs the
   snapshot to be taken with the sensor actually streaming, which the
   earlier capture may not have been.
2. Reverse the SENINF sequence out of ``libcamdrv_isp.so``.
3. Write an ``isp6s`` back end for mtk-isp (or finish the ``isp_6s`` port)
   and have it drive SENINF directly.
