# Camera Preview Rotation — Feature Requirement

**Status:** open, blocked on application support
**Date:** 2026-12-10
**Scope:** libcamera integration on the Xiaomi evergo (MT6833), preview path only

---

## 1. Problem

The phone is a portrait device but the S5KJN1 sensor is mounted rotated 90°
relative to it. Still capture is already correct: the software ISP debayer
applies `Transform::Rot270` and the saved JPEGs are upright.

**Preview is not.** GNOME Snapshot (Aperture) and any other camera client that
goes through PipeWire shows a sideways, cropped picture: the scene appears
rotated by 90° and only a horizontal band out of the middle of the frame is
visible.

## 2. Where rotation currently lives

| Layer | Behaviour |
|---|---|
| Sensor driver (`s5kjn1`) | readout is 4080x3072, landscape |
| libcamera `simple` pipeline | injects `properties::Rotation = 90` when the sensor reports none |
| `DebayerEGL` | `setTransform(Rot270)`, shader rotates in `bayer_unpacked.vert` |
| `DebayerEGL::sizes()` | when rotated, returns the **transposed** range, so libcamera advertises portrait sizes (max ≈ 3068x4072) |
| PipeWire SPA plugin (`libspa-libcamera`) | enumerates sizes to the application |
| Application (Aperture) | requests a frame and displays it |

Rotation itself is verified working. Requesting `3000x4000` succeeds while
`4000x3000` returns `not-negotiated` — only possible if the reported range is
transposed.

## 3. Root cause

`spa_libcamera_enum_format()` prefers libcamera's **discrete size list**:

```c
const auto& sizes = formats.sizes(format);
if (!sizes.empty() && port->size_index <= sizes.size()) {
        if (port->size_index == 0) {
                Size wanted = Size(640, 480);   /* hard-coded landscape ideal */
                ...pick the closest entry...
        }
}
```

Because libcamera supplies `sizes()`, the `formats.range()` branch — the only
one that accounts for rotation — is never reached. The plugin therefore
advertises `160x120 / 640x480 / 720x576 / …`, the application picks a landscape
size, and in the rotated coordinate space that request means "take a narrow
horizontal band out of the middle of a portrait scene".

Measured geometry for a `1920x1080` request:

```
scale = max(1920/3072, 1080/4080) = 0.625
→ width fills exactly, height keeps only 1728 of the original 4080 rows
```

The result keeps circles circular (no stretching) but the content is rotated,
which matches the observed symptom.

Additionally, Aperture never reads `properties::Rotation` — it only reads
`properties::Location`.

## 4. Approaches already tried

### A. Rewrite `cfg.size` inside libcamera `validate()` — **failed**
The SPA plugin keeps its own copy of the negotiated size and parses the buffer
with it. Symptom: image duplicated left/right. Reverted in `0ccd0abc1`.

### B. SPA plugin advertises portrait sizes only — **works, but reverted**
`enum_format()` was changed to skip the discrete list when rotated and offer
portrait sizes (`1152x1536 / 1152x2048 / 1536x2048 / 2112x2816`), each width a
multiple of 64. Verified: enumeration returned exactly those sizes, and
`libcamerasrc ! width=1152,height=1536` produced a correct upright portrait
frame.

Reverted because of the constraint in §5 — the mechanism is sound but the
safety envelope is not yet established. See §6 for what has to be proven
before it can be re-landed.

### C. Writing a self-contained pipeline handler — **rejected**
The xaga device does this because it drives the MediaTek hardware ISP
(ISP7.1 + CQ descriptors). Our CAMSV + software-ISP path is already covered by
the `simple` pipeline; a custom handler cannot change behaviour that lives
outside libcamera.

### D. IOVA-0 scratch mapping in `mtk_iommu` — **unrelated, harmful, reverted**
Not part of preview rotation. Recorded here only so nobody re-tries it: it
silenced the CAMSV `iova=0x12` fault but corrupted memory (§5.3).

## 5. Constraints and hard findings

### 5.1 Output stride must be 64-pixel aligned
`DebayerEGL::strideAndFrameSize()` aligns the output stride to **256 bytes**,
i.e. 64 RGBA pixels. A width such as 1080 gives an aligned stride wider than
the application's buffer, and the mismatch produces "WSI pitch too small" and a
duplicated image. Any size offered to an application must therefore have
`width % 64 == 0`.

### 5.2 Small sizes leave CAMSV half-initialised and corrupt memory
Measured on the same sensor, same debayer window, only the requested size
differing:

| Request | `MODULE_EN` | `PASS1_DON` | `Bad page map` |
|---|---|---|---|
| `576x768` | `0x20000005` — **bit 4 (IMGO_EN) never set**, DMA base stays 0 | never | **yes**, `pte:1213121312131213` |
| `1152x1536` | `0x20000015`, base `fa000000` | every frame | 0 |

Failure chain for the small size:

```
csirq#1..#7  mod=20000005 base=00000000
BUG: Bad page map in process sleep  pte:1213121312131213
Unable to handle kernel paging request at 00000a480b484c08
```

The engine runs with IMGO disabled and a NULL base address, and writes land
outside their buffers. The debayer configuration is not the cause:
`configure()` accepts both sizes and the `rotated()` branch computes the same
`window_` for both (it does not depend on the output size).

**Consequence: any size list offered to applications must be validated
individually. `>= 1152x1536` is known safe; `576x768` is known fatal.**

### 5.3 The CAMSV `iova=0x12` IOMMU fault is hardware behaviour
```
fault type=0x280 iova=0x12 pa=0x0 master=0x5000e98(larb=0 port=6) layer=0 write
```
`iova=0x12 & ~3 = 0x10` (bit 0 is `LAYER`, bit 1 is `WRITE`). It appears once
per frame only while pixels actually flow; CAMSV's `MODULE_EN` has no enable bit
for a second output port, and every register matches a known-good Android dump
field for field, including `0x410 = 0`.

The vendor IOMMU driver does **not** map IOVA 0 either — `mtk_get_sec_rsv_region()`
returns `base = 0, size = 0x10000` and is handled by `arm_dma_reserve()`, whose
only purpose is *"so that user wouldn't get a zero iova"*. Android would raise
the same fault. It is not a regression and must not be "fixed" by handing the
hardware a buffer (that is what corrupted memory in §5.3's predecessor attempt).

## 6. Requirements

**R1 — Preview must be upright.**
A camera client that displays the stream without further processing must show
the scene the right way up, with correct aspect ratio.

**R2 — Still capture must not regress.**
Saved photos stay upright as they are today.

**R3 — No unvalidated sizes may reach applications.**
Any size advertised to a client must have `width % 64 == 0` and must be proven
not to trigger the CAMSV half-initialisation described in §5.2.

**R4 — No silent rewriting behind the application's back.**
A size or format handed to a client must match the buffers actually delivered.
Rewriting `cfg.size` after negotiation is explicitly disallowed (see §4.A).

**R5 — Clients that honour `Rotation` must still work.**
The reported `properties::Rotation` must remain available so that a
rotation-aware client can display the stream correctly on its own.

## 7. Recommended approach

**Preferred: fix it in the application.**
Aperture should read `properties::Rotation` (or the equivalent PipeWire
property) and rotate in its own compositor. This is the only approach that
satisfies R1 and R5 simultaneously without touching the boundary between
libcamera and PipeWire.

**Fallback: SPA plugin advertises a validated portrait-only size list.**
Re-landing approach §4.B is acceptable once:

1. every offered size has `width % 64 == 0`;
2. every offered size has been run for at least 60 s under preview and shown
   `PASS1_DON` at frame rate with zero `Bad page map` events;
3. the list starts no smaller than `1152x1536` until §5.2 is understood well
   enough to justify smaller ones.

## 8. Acceptance criteria

- Open the camera in Aperture: the preview is upright, correctly proportioned,
  and the aspect ratio matches the sensor's portrait framing.
- Take a photo: identical to the current correct output.
- Run preview continuously for 10 minutes: no `Bad page map`, no `panfrost`
  Oops, no unexpected reboot, IOMMU fault count may increase (expected, §5.3).
- `pw-cli enum-params <camera-node> EnumFormat` lists only sizes that satisfy
  R3.
- Close and reopen the camera three times with a few seconds between attempts:
  the stream starts each time (rapid start/stop is a separate known hazard and
  must not be used as a test).

## 9. References

- `mt6895-libcamera`, branch `evergo-cam`: commit `3e96c961d` (rotation
  pipeline), `e76a04827` (shader rotation direction), `0ccd0abc1` (revert of
  the `validate()` size rewrite)
- `src/libcamera/software_isp/debayer_egl.cpp` — `sizes()`, `configure()`,
  `strideAndFrameSize()`
- `src/libcamera/pipeline/simple/simple.cpp` — rotation injection and
  `swIsp_->setTransform()`
- `pipewire-1.6.2/spa/plugins/libcamera/libcamera-source.cpp` —
  `spa_libcamera_enum_format()`, `spa_libcamera_set_format()`
- `kernel_xiaomi_mt6833/drivers/iommu/mtk_iommu.c` —
  `mtk_iommu_get_resv_regions()`, `mtk_get_sec_rsv_region()`
