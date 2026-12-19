# MT6833 evergo — CAM_A 的 CQ（命令队列）专题

最后更新：2026-12-06
关联文档：`HANDOFF-camera.md`（总交接，§6.7 有上下文）

---

## 1. 这份文档解决什么问题

CAM_A 的 TG 已经在 **~24 fps 连续出帧**（`INTER_ST` 高半字递增、`FRMSIZE_ST` 显示整帧完成），
CTL_EN / CTL_DMA_EN / IMGO 窗口全部确认已进**内层（live）页**，`IMGO_ERR_STAT` 不报错，
**但 IMGO 一个字节都不写**。

对照 Android 快照可以确认：Android 侧 IMGO 的基址、`CON/CON2/CON3`、
frame-header、以及 `0x4850-0x486C` 那组计数，**全是每帧由 CQ 下发的**。

⇒ 结论：**CQ 不跑起来，IMGO 就不会落地。** 这份文档只讲 CQ。

---

## 2. 已经确认的寄存器事实（全部来自本机型厂商头文件）

### 2.1 CQ 相关寄存器（CAM_A，基址 `0x1a030000`）

| 偏移 | 名字 | 备注 |
|---|---|---|
| `0x0074` | `CTL_START` | bit0 = `CQ_THR0_START`（触发） |
| `0x0078` | `CTL_START_ST` | bit0 = `CQ_THR0_DONE_ST`（线程完成） |
| `0x0058` | `CTL_CD_DONE_SEL` | 厂商在 twin 模式写 `0x10000`，**我们从未碰过** |
| `0x0200` | `CQ_EN` | **Android 快照实测 `0x112`**（我们早期猜的 `0x113` 是错的） |
| `0x0210` | `CQ_THR0_CTL` | **位域见下** |
| `0x0214` | `CQ_THR0_BASEADDR` | 32 位，**没有 MSB 寄存器**（与 ISP7.1 的根本差异） |
| `0x0218` | `CQ_THR0_DESC_SIZE` | **Android 快照实测 `0xdb8`** = 3512 B = 439 × 8（ring 为 439 个 8 字节槽位） |
| `0x40A4` / `0x40AC` | `DMA_CQ_COUNTER` | Android 是 `0xa5`，我们恒 `0` |

### 2.2 `CQ_THR0_CTL` 位域（`union CAMCQ_CQ_CTL_`，`inc/cam_regs.h:793`）

```
bit0      CAMCQ_CQ_EN
bits[5:4] CAMCQ_CQ_MODE     ← 两位！
bit8      CAMCQ_CQ_DONE_SEL
```

### 2.3 内层页

`0x1a038000`，与外层页同偏移。CQ 寄存器**会**同步到内层页，但不是每次都同步
（多次实测中见过 `0x214/0x218` 为 0 的情况），所以**每次都要打印内层回读**。

---

## 3. 关键发现：`CQ_MODE` 才是开关

之前所有 CQ 尝试都写 `CQ_THR0_CTL = 0x21`，即 `CQ_MODE = 0b10 = 2`。

| `CQ_THR0_CTL` | `CQ_MODE` | `INT1_STATUSX` | 含义 |
|---|---|---|---|
| `0x21` | 2 | `0x00000000` | **完全无声**，引擎连试都不试 |
| **`0x11`** | **1（immediate）** | **`0x00000400`** | bit10 = **`CQ_CODE_ERR`** —— 引擎执行了，描述符被拒 |

厂商驱动的 `Set_CQ_immediate()` 在 `CTL_START` 之前把 `CQ_MODE` 置 1；
`dip/isp_50/camera_dip.c` 的出厂寄存器表里也写着 `{0x0204, 0x11}, //CQ_THR0_CTL`
—— 两处独立印证。

⇒ **`0x11` 是正确模式。** 之前十几轮“magic 读不回、也没有错误”的根因就是模式错了。

---

## 4. 已排除的路径（别再重试）

1. **`ISP_NOTE_CQTHR0_BASE`** —— handler 只把地址存进 `g_cqBaseAddr[][]`，
   该数组在全驱动里**没有任何地方读**（只有 ISR 的 recover 路径反向回填）。纯记账。
2. **`ISP_CQ_SW_PATCH`** —— 只做 `ISP_WR32(CQ_THR0_BASEADDR, addr)`，不含编码。
3. **“CQ 寄存器被 shadow”** —— 实测 `0x200/0x210` 在提交边沿之前就与写入值一致，
   不需要特殊顺序（但 `0x214/0x218` 偶发不同步，见 §2.3）。
4. **“环里必须放 `0x06000000` END 描述符”** —— ⚠️ **2026-12-06 更正：这条说错了。**
   我当时的依据是“整个 cameraisp **内核树**里零命中”，但那只证明了它不在内核源码里，
   推不出“是我们造的”。后续从 HAL 里确认 **`0x06000000` 确实是 END marker**，
   且 NOP 是 `0x18004494`。两个常量的高位字段值不同（END 的 bit[31:27] = 12，NOP = 3）。
5. **`DESC_SIZE` 太小** —— 改成厂商默认 `0x308` 之后仍然是 `CQ_CODE_ERR`。

---

## 5. 已试过的描述符编码（全部失败）

环地址、模式、`DESC_SIZE`、内层页都确认无误的前提下，以下编码都是 `CQ_CODE_ERR`：

| `w0` | `w1` |
|---|---|
| `(3<<27) \| 0x1f64` | `0xca5ec0de` |
| `(3<<27) \| 0x4820` | `0xdeadb000` |
| `(0/1/2<<27) \| offset` | magic |
| `0x1a030004`（完整物理地址） | `0x0516ffef` |
| `0x1f10`（裸偏移） | magic |
| `MAGIC` / `0x1a030000+off`（值在前） | 反转形式 |

⇒ **8 字节内联 `{命令字, 值}` 这一族全是错的。**

---

## 6. 两个会误导人的坑

### 6.1 TG 段寄存器是半只读的

```
0x1f10 <- 0x0000c0de   读回 0x0000c096
0x1f18 <- 0x0a5ec0de   读回 0x0a5e00de
0x1f2c <- 0x0000c0de   读回 0x0000001e
0x0004 <- 0x0516ffef   读回 0x0516ffef   ✓ 全可写
```

⇒ **magic oracle 绝对不能放在 TG 段**（早期 magic 测试失败很可能就是这个原因）。
`0x0004`（CTL_EN）是可靠的全可写目标。

另外 `0x4820`（IMGO BASE）在提交边沿前后会被改写/清零，**也不是稳定 oracle**。

### 6.2 盲扫会让 ISP 硬挂、看门狗重启

本轮踩了 3 次，每次 `/tmp` 全清、`golden_cama.bin` 与 `ispd.py` 都要重推。
说明 CQ 确实在认真执行我们的描述符，而某些编码会让它去碰非法地址。

**安全做法：**

- 一次进程只试一种编码；
- 每步先写 **`<0>` 级别** 的 `/dev/kmsg` 标记。注意：把 `printk` 压到 1 之后，
  默认级别（4）的 kmsg **不会**进 `pmsg-ramoops`，必须带 `<0>` 前缀；
- 串口被 `dw ... ping=-2` 之类的内核调试打印刷屏时，先 `echo 1 > /proc/sys/kernel/printk`。

---

## 7. 结论与下一步

## 7. HAL 逆向：描述符编码已解出一半（2026-12-06）

**突破口**：`D:\Shuaji\TIK-5-169-win\boot\vendor\lib64\libcamdrv_isp.so`
（195 KB，stripped，但**动态符号完整**）。里面就是构造 CQ 的那个库：

| 符号 | 作用 |
|---|---|
| `ISP_DRV_CAM::CQ_SetContent(ISP_DRV_REG_IO_STRUCT*, uint)` | **描述符写入器** |
| `ISP_DRV_CAM::cqAddModule(...)` / `cqApbModule` / `cqDelModule` / `cqNopModule` | 模块级操作 |
| `CQ_Allocate_method1` / `updateEnqCqRingBuf` / `dumpCQTable` / `dumpCQRingTable` | 环管理 |
| `getCurObjInfo`（返回 `E_ISP_CAM_CQP`） | 运行时状态 |

### 7.1 `CQ_SetContent` 的编码（`0x29880`–`0x298a8`）

```asm
297e8  lsl  w9, w24, #16
297f0  add  w28, w9, #0x10, lsl #12      ; w28 = (w24 + 1) << 16
297fc  ldr  w22, [x21, w23]              ; 输入表，步长 0xc，w23 从 4 起 → 字段@+4
29800  ldr  x26, [x19, #88]              ; CQ 对象的某个基址/累积量
29884  add  w9, w22, w26
2988c  str  w9, [x8, #4]                 ; 描述符 word1 = 字段@+4 + [x19+88]
29890  ldr  w8, [x21, w23]
29894  add  w8, w8, w28
29898  lsr  w9, w8, #16
2989c  and  w8, w8, #0xffff              ; 低 16 位 = 寄存器偏移
298a4  bfi  w8, w9, #27, #5              ; bit[31:27] = ((reg + ((w24+1)<<16)) >> 16)
298a8  str  w8, [x10, x27]               ; 描述符 word0
```

⇒ **描述符 8 字节**，`word0 = (reg & 0xffff) | (flags << 27)`，`flags = w24 + 1`。

### 7.2 NOP / 填充描述符

```asm
29990  mov  w10, #0xa000
29994  movk w10, #0x1a24, lsl #16        ; w10 = 0x1a24a000
29998  mov  w11, #0x4494
299a4  add  w12, w10, w12, lsl #28       ; + (w24 << 28)
299a8  bfxil w12, w11, #0, #27           ; 低 27 位替换成 0x4494
299ac  str  w12, [x13, x9]
```

⇒ **NOP 描述符 = `0x18004494`**（= `flags 3` + `reg 0x4494`）。

**这就是之前一切失败的根因**：我们用 `(3 << 27) | reg` —— **flags=3 正是 NOP**，
所以那些"写寄存器"的描述符实际上全是空操作，`CQ_CODE_ERR` 之后什么都没发生。

### 7.3 还没解出来的一半

`CQ_SetContent` 里 **`word1` 是由字段@+4 加上 `[x19+88]` 算出来的，看起来是个绝对地址，
而不是要写入的值** —— 也就是说这个函数很可能是 **APB / 地址型**描述符，
而不是"写这个寄存器 = 这个值"。

用 `word0 = (1<<27)|0x4820`、`word1 = 0xdeadb000`、其余用真 NOP `0x18004494` 填充，
实测仍然是 `CQ_CODE_ERR`、magic 未命中。

### 7.4 模块寄存器表（`0x2d014` 起，entry 20 字节）

`cqAddModule(uint)` 只是薄封装，转调 `[vtable+320]`，参数是 `(module, 0x19, w24)`
—— **`0x19` = 25 个描述符**（注意 Android 里 `0x1f64 = 0x19`，两者应当相关）。

真正的寄存器清单在 `.rodata` 的表里，每项 20 字节：

```
0x0003400c  0x0000400c  1  1  0x37
0x00034820  0x00004820  1  1  0x3c      ← IMGO BASE
0x0003482c  0x0000482c  1  1  0x3e      ← XSIZE
0x00034830  0x00004830  1  1  0x3f      ← YSIZE
0x00034834  0x00004834  1  1  0x40      ← STRIDE
0x00034844  0x00004844  1  1  0x41
```

第一项 = `(3 << 16) | reg`。而 `CQ_SetContent` 还会再加 `(w24+1) << 16`，
所以 **正常写入的 flags 候选是 4**（3 + w24 + 1，w24=0），NOP 是 3。

**但 flags = 3 / 4 / 5 实测全部仍然是 `CQ_CODE_ERR`、`0x40AC` 恒 0。**

⇒ 描述符内容不是唯一的问题；**环/线程本身的初始化还没对**。
`CQ_CODE_ERR` 在三种不同 flags 下都恒定出现，更像"这条 CQ 线程根本没被正确建立"，
而不是"某条描述符非法"。

### 7.5 三个环管理函数的反汇编结果：几乎全是日志

> **2026-12-06 补充（对整节 §7 的重大修正）**：另一路逆向把 ring 布局解出来了 ——
> `CQ_Allocate_method1` 分配 **`0x1b7`（439）个 8 字节槽位**，`439 × 8 = 0xdb8`，
> 与 Android 快照的 `DESC_SIZE` 完全吻合（本机 `golden_cama.bin` 已复核）。
> **槽位下标 = 模块 ID**，未用槽填 NOP(`0x18004494`)，最后一槽填 END(`0x06000000`)。
> 更关键的是：**`word1` 不是要写的值，而是 `obj[+88] + reg`，
> 即一块 0x8160 字节的“虚拟寄存器页”里的地址** —— 真正的值由 `CQ_SetContent` /
> `writeRegs` 写进那块页。这解释了为何所有内联 `{cmd, value}` 试验都会拿到一个
> 无效地址（0 或 0xdeadb000）而必然失败。
> 详见 `HANDOFF-camera.md` 与后续 cqhal 实验结果；本节下面的内容保留作历史。

`CQ_Allocate_method1`（`0x17644`）、`updateEnqCqRingBuf`（`0x28860`）反汇编下来，
主体都是 `__android_log_print` / `mtkcam_testLog` 调用 —— 这个库编译时带着
海量调试打印，真正干活的代码被淹在里面。逐条 grep 指令收益很低。

**但格式字符串本身就是情报。** `strings -a` 挖出来这些（去掉了符号名）：

```
descriptor size type1:0x%zx, type2:0x%zx        ← 有两种描述符尺寸！
CQDescriptor:Virt[%p]/Phy[%p],size/num(%zd/%d)
descriptor size:0x%zx
aosp ion: descriptor flush fail (%s)
legacy ion: descriptor flush fail (%s)
iMem virDescriptAddr not 4 bytes alignment(%p), round up   ← 4 字节对齐要求
iMem phyDescriptAddr not 4 bytes alignment(%p), round up
logic error, should not update cq ring when VF is ON       ← 环必须在 VFDATA 关时更新
CQ_Allocate_method1 / CQ_Allocate_method2
NOTE_CQTHR0_BASE fail / _SET_VIR_CQCNT fail                ← 这两个 ioctl 确实只是记账
CAMCQ_CQ_DBG_SEL / CAMCQ_R1_CAMCQ_CQ_EN
## RAW-%c/camcq_info.csv  /  CQ,arx_state,atx_state,drx_state,dtx_state,thread_state,
```

**其中两条最有价值：**

1. **`descriptor flush`** —— HAL 在把环交给硬件之前，显式对描述符缓冲做了一次
   **cache flush**（`descriptor flush fail`）。而我们的 `ispd.py` 从来没做过这件事。
   如果 dma_heap 的映射是 cached 的，**CPU 写进去的描述符可能还在 cache 里，
   CQ 的 DMA 读到的是旧内存（全 0）** —— 这能同时解释：
   `CQ_CODE_ERR` 恒定出现、`0x40AC` 恒 0、以及换任何编码结果都一模一样。

   ⇒ 注意 `isp.heap()` 保留了 `self.hfd`，可以直接对它发
   `DMA_BUF_IOCTL_SYNC`（`_IOW('b', 2, u64)`，`START=1`/`END=2`/`WRITE=4`/`READ=8`）。

2. **`should not update cq ring when VF is ON`** —— 环的更新必须在 VFDATA 关的时候做。
   我们在 `winx` 那条路径里是先开 VFDATA 再武装 CQ，属于违规。

### 7.6 下一个该反汇编/试的目标

- 先把 **`DMA_BUF_IOCTL_SYNC` 补上**再触发（最便宜、最可能一击命中）；
- 再看 `CQ_Allocate_method1` vs `method2` 的区别（两种分配方式 → 对应两种描述符尺寸）；
- vtable 里 `cqAddModule` 转调的那个 `[+320]` 虚函数（vtable 在 `.data.rel.ro`）。

#### cache flush 已试：不是它（2026-12-06）

`DMA_BUF_IOCTL_SYNC`（`_IOW('b', 0, u64)`，注意**类型是 `'b'` 不是 `'k'`**）：

```python
DMA_BUF_SYNC = (1 << 30) | (8 << 16) | (ord('b') << 8) | 0
fcntl.ioctl(isp.hfd, DMA_BUF_SYNC, bytearray(struct.pack('<Q', 2)))  # START|WRITE
fcntl.ioctl(isp.hfd, DMA_BUF_SYNC, bytearray(struct.pack('<Q', 6)))  # END|WRITE
```

加在填完环之后、触发之前。ioctl 返回成功（`dma-buf sync OK`），
但 **`CQ_CODE_ERR` 不变、magic 仍未命中、`0x40AC` 仍为 0**。
⇒ **描述符缓冲的一致性不是问题**（dma_heap 的映射本来就是非 cache 的）。

### 7.7 逆向方法备忘

```sh
V=/mnt/d/Shuaji/TIK-5-169-win/boot/vendor/lib64
aarch64-linux-gnu-nm -D --defined-only $V/libcamdrv_isp.so | grep -i cq
aarch64-linux-gnu-objdump -d --start-address=0x295f0 --stop-address=0x299c0 \
    $V/libcamdrv_isp.so
# 日志字符串往往比反汇编信息量大
strings -a $V/libcamdrv_isp.so | grep -iE 'cq|desc' | sort -u
```

数据表扫描用 Python 直接读 ELF（`.rodata` 里搜 0x4820 / 0x308 / 0x210 等常量）。
同目录下还有 `libdip_drv.so`、`libimageio_plat_drv.so` 也含 `CQDesc`，可交叉验证。
**这份 vendor 就是 evergo 自己的镜像**（不是别的机型），编码是权威的。

---

## 8. 结论与下一步

### 8.0 ✅ CQ 已在硬件上跑通（2026-12-06，`cqhal`）

这是整条线的转折点：**HAL 逆向出来的 ring 格式在真机上生效了。**

| run | ring 里的 CTL_EN 值 | 触发 | 外层 CTL_EN 10 ms 后 | `CQ_CODE_ERR` |
|---|---|---|---|---|
| t43 | `0x0516ffee` | 有 | `0x0516ffee` | **无** |
| t44 | `0x0516ffcf` | 有 | `0x0516ffcf` | **无** |
| t45 | `0x0516ffee` | 无（对照） | `0x0516ffef` 未变 | 无 |

t45 的对照组排除了“值是自己变的”。**引擎确实执行了我们构造的描述符。**

**被硬件验证过的配置：**

```
CQ_EN(0x200)      = 0x112        (Android 快照同值；不是我们早期猜的 0x113)
CQ_THR0_CTL(0x210)= 0x11         (immediate；Android 运行态是 0x21 continuous)
DESC_SIZE(0x218)  = 0xdb8        (0x1b7 = 439 个 8 字节槽位)
ring[12]          = {0x18000004, vpage_iova + 4}
其余槽            = NOP 0x18004494，w1 = vpage_iova
最后一槽          = END 0x06000000，w1 = vpage_iova
```

**格式（已确认）**：
`w0 = (reg & 0xffff) | ((count-1) << 16) | (flags << 27)`，
`w1 = 虚拟寄存器页地址 + reg`，值本身放在 `vpage[reg]`。

⚠️ **更正之前的两条错误判断**：
- **`flags = 3` 就是正常的“写”操作码**（`0x18000004` 的 bit[31:27] = 3，写入成功）。
  我此前说“flags 3 = NOP、我们一直在塞空操作”是**错误归因**。
  `0x18004494` 之所以是 NOP，是因为 `reg = 0x4494` 是哑寄存器。
- 失败的真正原因自始至终只有一个：**`word1` 是地址不是值**。
  所有内联 `{cmd, value}` 试验都给了引擎一个无效地址。

**仍未满足的**：`CTL_START_ST(0x78)` bit0 与 `0x40AC`。
但注意 Android 快照里 **`0x74` 和 `0x78` 本身就都是 0、`0x40AC` 是常数 `0xa5`**，
所以这两项**本来就不是有效判据**（本文 §2.1 早期版本把它们当判据，已作废）。
真正的成功判据是“寄存器被写进去”。

**下一个要回答的问题**：CQ 的写只落在**外层（staging）页**，内层没变。
这符合 `CTL_DB_EN` 的预期。关键是：**TG 在运行时，双缓冲会不会在下一个 VS 自动把外层搬到内层？**
如果会，CQ 就能直接下发每帧的 IMGO 基址/CON，IMGO 才可能出数据。详见 `cqruntime` 实验。

### 8.0.1 单触发 vs 两次触发（`cqstep`，2026-12-06）

**结论 1：`CTL_START(0x74)` 的 bit0 必须先清 0 再置 1，否则第二次触发无效。**
一个进程里连续两次 `0x74 = 1`，第二次完全不执行（外层保持第一次的值）。
加不加 `wr(0x74, 0)` 是两回事 —— 这是新发现，记下来。

**结论 2：一个进程里做两次触发不可靠，不要这么设计。**
同一进程两次触发的两组数据互相矛盾：`after trig#1` 读到的已经是第二次的值，
结束时外层甚至冒出 `0x003f0040` 这种不像寄存器值的数 —— 说明引擎读取
虚拟页的时机与我们的采样相互踩踏。

**结论 3：单触发模式可稳定复现 CQ 写。**

```
pre-trigger    out[4]=0516ffef inn[4]=0516ffef  inter=00000102
t 300ms        out[4]=0516ffee inn[4]=0516ffef  inter=00000205
t1200ms        out[4]=0516ffee inn[4]=0516ffef  inter=00000205
VERDICT one: outer written=True inner followed=False
```

外层被写入 = 引擎执行了描述符 ✓；内层没跟进 —— **但这一轮 `inter=0x205`，
TG 根本没跑起来，所以“没有 VS 就没有提交”是正确的对照组，不是结论。**

**遗留问题（下一步）**：在 `cqstep` 里只要把 IMGO 窗口 + `CTL_DMA_EN` + TG 一起配上，
TG 就起不来（`inter` 停在 `0x205`）；而单独的 `winx2` 是能跑起来的（`0x0203` 且递增）。
两者差异需要隔离 —— 最可能是 `CTL_DMA_EN` 用了 `0x00000001` 而 `winx2` 用 `0xbf785`，
但也可能是写入顺序。**下一步就是把 `cqstep` 的 TG 部分完全照抄 `winx2`，
拿到“TG 在跑 + CQ 已武装”的状态，再单次触发，看内层是否跟随。**

### 8.0.2 两个被揪出来的真 bug（`cqwin`，2026-12-06）

**bug 1：虚拟寄存器页和 IMGO 的 DMA 目标是同一块内存。**

最初 `vp = pa`（缓冲基址），而 IMGO 的窗口也从 `pa` 开始。一旦
`CTL_DMA_EN = 0xbf785`，DMA 直接把虚拟页踩了，CQ 于是读到垃圾：

```
out[0x4] = 0x0041003f      ← 既不是 0x0516ffee 也不是 0x0516ffef
```

这也解释了前面 `cqstep`/`cqruntime` 里那些莫名其妙的 `0x003f0040`。
**`cqhal` 之所以一直成功，正是因为它没有写 `CTL_DMA_EN`。**

把页和环挪到缓冲尾部（`VOFF=0x780000`、`ROFF=0x700000`）之后，
`0x0041003f` 这种值消失了。

**bug 2：`0x214`/`0x218` 不一定能到内层页。**

把环挪到 `ff700000` 之后，内层页的 `0x214` 仍然停在上一轮的 `ff010000` ——
引擎去执行了一块我们没初始化过的内存，结果什么也没写。
**必须像 `0x1F04` 那样，把 `0x200/0x210/0x214/0x218` 直接写进内层页。**

补上之后，CQ 确实开始执行我们的环了（`CTL_EN` 被写成 `0x00000000`，
说明它读到的虚拟页值是 0）。

**⇒ 但虚拟页仍在被踩。** 因为 `CTL_DMA_EN=0xbf785` 会同时打开 RRZO/AAO/AAHO 等引擎，
它们的窗口还是上一次留下的地址，可能落在 8 MB 缓冲的任何位置。

**正确修法**：给虚拟页 + 环**单独分配一个 dma-buf**（独立 IOVA），
不要和任何 DMA 目标共用。HAL 本来就是这么做的（描述符是独立的一块内存）。
现在 `Isp.heap()` 只保留一个缓冲，需要扩成两个。

**另一个未解**：这个配置下 TG 仍然起不来（`inter=0x205` / `frm=0ff00001`），
而 `winx2` 能跑到 `0x0203` 且递增。差别还没隔离出来。

### 8.0.3 已排除的两个假设（2026-12-06）

1. **“第二块 dma-buf 能隔离虚拟页”** —— 不行。
   `isp.heap()` + `ion(REQ_MAPPA, 7, 1)` 拿到了 `0xff7f0000`，但 CQ 从环
   `0xff7f9000` 读回来的全是 0（`CTL_EN` 被写成 `0x00000000`）。
   **port 1 上的映射没有真正建立**。想隔离得先确认驱动的 port 语义。
2. **“`CQ_THR0_CTL = 0x21`（continuous）能让 TG 跑起来”** —— 不行。
   `cqstep tg=1 one=1 cont=1`：`inter` 依然 `0x102 → 0x205` 然后冻住，
   CQ 也没写（`out[4]` 始终 `0x0516ffef`）。

**但这两轮把“虚拟页共用”这个疑问澄清了**：
`cqstep tg=1 one=1`（`CTL_DMA_EN = 0x00000001`、虚拟页放在帧缓冲偏移 4）时
`outer written=True` —— **共用没问题，只要不开 `0xbf785`。**
`0xbf785` 会同时打开 RRZO/AAO/AAHO 等引擎，它们残留的窗口会踩到缓冲任意位置。

### 8.0.4 现在的状态：只剩两组差异需要逐一排除

### 8.0.4.1 活/死判据已确认（2026-12-06）

`winx2` 跑起来后采样 8 次（间隔 0.25 s），三个寄存器联合判定：

```
inter low values : 0203                       ← 全程只有 0x0203
inter high set   : 0404 0b0b 1111 1818 1e1e 2525 2c2c 3232   ← 递增
frm set          : 0ff00c01                   ← 恒为“整帧”尺寸
(1f78,1f7c) set  : 8 distinct                 ← 每次采样都不同
GATE advancing=True  0x0203_seen=True  0x0205_seen=False  fullframe_frm=True
```

⇒ **`INTER_ST` 低半字：`0x0203` = 正常运行，`0x0205` = 没跑起来。两者不会混。**
`0x205` 在这些跑法里从未出现过。
⇒ `FRMSIZE_ST = 0ff00c01` = `(4080<<16) | (3072+1)`，是**整帧完成**的写法，
配合 `1f78/1f7c` 每次采样都变，可以确认像素流是活的。
⇒ 所以之前那些 `inter=0x205` 的跑法，**确实是 TG 没有被启动**，不是判据误判。

**推荐的统一判据（以后所有实验都用它）：**

```
live = (inter & 0xffff) == 0x0203 and <inter 高半字在 2 次采样间变化>
       and frm == 0x0ff00c01
```

| 配置 | `CQ_EN` | ring 内容 | ring 地址 | TG |
|---|---|---|---|---|
| `winx2` | `0x113` | 全 END（无真实描述符） | `pa+0x400000` | **`0x0203` 递增** |
| `cqstep`/`cqwin` | `0x112` | NOP + 真实描述符 | `pa+0x10000` | `0x205` 冻住 |

**只要武装了真实描述符，TG 就停在 `0x205`。** 三个可能：

1. `CQ_EN` 的 `0x113` vs `0x112`；
2. ring 的实际地址区域（`0x400000` vs `0x10000`）；
3. ring 内容（END 填充 vs NOP+真实描述符）。

**建议严格一次只变一个**，从 `winx2` 出发：

- 试验 A：`winx2` 但 `CQ_EN = 0x112` → 看 TG 是否仍 `0x0203`。若变 `0x205`，元凶是 `CQ_EN`。
- 试验 B：`winx2` 但把 ring 改成"NOP 填满 + slot 12 放真实描述符"（地址仍 `0x400000`）→ 若 `0x205`，元凶是 ring 内容（很可能是描述符真的被执行并改了 `CTL_EN`）。
- 试验 C：`winx2` 但只把 ring 地址改成 `pa+0x10000`。

注意 `0x205` 与 `0x203` 只差 bit2，值得查这个位的含义 —— 它可能就是
"CQ 已装载 / DB 挂起"之类的状态位，而不是错误。

---

**把试验矩阵排一下就很清楚：**

| 变量 | 已试过的取值 | `0x40AC` | `CQ_CODE_ERR` |
|---|---|---|---|
| `CQ_MODE` | 2 | 0 | 无（引擎不启动） |
| `CQ_MODE` | 1 | 0 | **有** |
| 环基址 / `DESC_SIZE` | 正确值 / `0x10` / `0x308`（均在 live 页核实） | 0 | 有 |
| 描述符内容 | 6 种编码 + 全 NOP 填充 | 0 | 有 |
| 描述符 flags | 1 / 3 / 4 / 5 | 0 | 有 |
| cache flush | 无 / `DMA_BUF_IOCTL_SYNC` | 0 | 有 |

⇒ **`CQ_CODE_ERR` 与描述符内容无关，且一条描述符也没被消费。**
这不是“某条描述符非法”，而是 **这条 CQ 线程本身没被接受/建立**。

**待验证的候选（按可能性排序）：**

1. **`CQ_EN(0x200)` 的真实值**。我们一直用 `0x113`，这是猜的。
   HAL 里有 `CAMCQ_CQ_DBG_SEL`、`CAMCQ_R1_CAMCQ_CQ_EN` 两个字段名，
   说明 `CQ_EN` 里还有 debug-select 类位。
2. **`CTL_CD_DONE_SEL(0x0058)`** —— 厂商在 twin 模式下写 `0x10000`，我们从未碰过。
3. **`CQ_DONE_SEL`（`CQ_THR0_CTL` bit8）** —— 决定 CQ 完成信号从哪来。
4. 环的**入环方式**：HAL 有 `updateEnqCqRingBuf` 且报错
   `should not update cq ring when VF is ON`，说明可能还存在一步“入环/提交”我们没做。

**最快拿到答案的方式**：继续读 `libcamdrv_isp.so` 的日志字符串与
`.rodata` 里的寄存器表 —— 它带着完整的字段名和表格结构，
比逐条看指令有效率得多。

---

## 9. 早期结论与下一步（历史记录）

**CQ 已经不再是“配置不对”，而是“描述符格式未知”。** 引擎在 immediate 模式下会尝试执行并
报 `CQ_CODE_ERR`，这是干净的负面信号 —— 一个可用的判定器。

而**格式在厂商内核树里确定不存在**（四个独立方向确认：两个 ioctl、DIP 的
`g_pKWTpipeBuffer` 是 `copy_from_user`、四个老平台无构造代码、END 常量零命中）。
它是 Android HAL（用户态）生成的，我们拿不到。

**三条出路，按性价比排序：**

1. **拿到 ISP6S HAL 的 CQ 生成代码**（`libcam`/`mtkcam` 的 `CQDescriptor`），
   或任何一台 ISP6S/ISP6 世代设备的用户态 dump。这是唯一能一次性解决问题的方式。
2. **用 `CQ_CODE_ERR` 做约束求解**：连续试 16/24/32 字节步长、以及
   “命令字高位不是 flags 而是 opcode/长度”的假设。风险高、需要重启预算。
3. **绕开 CQ**：接受 CQ 不通，改为逐帧用直接寄存器写 + 在 VS 中断里重编程
   IMGO 基址。理论上可行（参考实现也保留了大量直接写），但需要内核侧中断处理，
   属于另一条工程路线。

**如果继续做第 2 条，要先准备好的基础设施：**

- `ispd.py` 的 `cqnoend [dsz] [both]`：整页填同一描述符、可选把 CQ 寄存器双写内层页；
- `cqimm [mode]`：单描述符 + `CTL_START` 触发，带 magic 与 `CQ_CODE_ERR` 判定；
- 每次跑前确认 `1a092000.camsv` 在涨（传感器流），跑后确认设备没重启。

---

## 8. 设备侧工具现状

| 文件 | 作用 |
|---|---|
| `/tmp/ispd.py` | 全部 CAM_A 操作。CQ 相关子命令：`cqimm`、`cqscan`、`cqnoend`、`cqord`、`cqfix` |
| `/tmp/golden_cama.bin` | Android 运行态快照（32768 B = 8192 × u32），**重启必丢，需重推** |
| `/tmp/vid.py` | 传感器出流，会自己退出，`VID_SECS` 控制寿命 |

**每次重启后必须重推**：`ispd.py`、`golden_cama.bin`。
推送用 `pushfile.ps1 -Src <b64> -Dst <最终路径>`（`-Dst` 就是解码后的最终路径）。

---

## 10. 单变量实验 A–Q（2026-12-06 晚，全部实测）

所有运行都基于已知可用的 `winx2` 配方；每轮前确认 `1a092000.camsv` 在涨
（传感器真在出流），每轮后看 `GATE` 行。

`winx2` 新增开关（都在 `/tmp/ispd.py` 的 `winx2` 块内解析）：

```
winx2 [winB] [imgoonly] rb=HEX slot=N cqen=HEX ctl=HEX db2=0/1
      trig=0/1/2 retrig=0/1 itr=0/1 cq=0/1 nofh=0/1 fh=0/1
```

### 10.1 结论表

| # | 配置 | TG(`1f3c`) | IMGO | 判词 |
|---|---|---|---|---|
| A | `cqen=112` | `0203` 跑 | 0 | **`CQ_EN` 无罪** |
| B | `slot=0x12` | `0203` 跑 | 0 | slot 位置无罪 |
| C | `rb=10000` | `0203` 跑 | 0 | ring 地址无罪 |
| E | `ctl=11` | `0205` 死 | 0 | mode1 → **描述符执行了**（`0x4820` 变哨兵）但 TG 死 |
| F | `cqafter=1`（完全不碰 CQ） | 只 1 帧后死 | **1300 B 真像素** | 见 10.3，不可复现 |
| G | `db2=1` | `0203` 跑 | 0 | **`0x214/0x218` 进内层页了**（见 10.2） |
| H | `db2=1 trig=2` | `0203` 跑 | 0 | 指针提交后再触发，CQ 仍不执行 |
| I/J | `+retrig=1` / `+itr=1` | `0203` 跑 | 0 | 每帧重触发、内层页触发都无效 |
| K/L | `cq=0 trig=1` / `trig=0` | `0203` 跑 | 0 | **F 不可复现** |
| M/N | `winB imgoonly` ±CQ | `0203` 跑 | 0 | 窗口正确（`1fdf/bff/1fe0`）、`inn14=1`，IMGO 仍 0 |
| O | `nofh=1` | `0203` 跑 | 0 | 关掉 FH DMA 无用 |
| P | `fh=1` | `0203` 跑 | 0 | FH 基址有效也无用 |
| Q | **杀掉 `vid.py`** | `0102` 冻结、`1f78/1f7c=0` | 0 | **liveness gate 可信** |

### 10.2 两条新确认的硬事实

**① `0x74` bit0 是 `CQ_THR0_START`，不是 TG start。**
证据：`cam_regs.h` 的 `union CAMCTL_START_`（mt6853）逐位就是
`CQ_THR0_START … CQ_THR24_START`。TG 起来靠的是 `0x1F04` bit0（`TG_VFDATA_EN`）。
所以 `winx2` 里那句 `0x74=1` 一直是"CQ 线程触发"，从来没启动过 TG。

**② `0x214/0x218` 进不了内层页的原因找到了：`toggle_db` 必须在写 CQ 寄存器之后。**
ISP7.1 参考驱动 `mtk_cam-raw.c: stream_on()` 的顺序是

```c
writel(CQ_THR0_MODE_CONTINUOUS | CQ_THR0_EN, REG_CQ_THR0_CTL);  // 0x21
writel(CQ_DB_EN | CQ_DB_LOAD_MODE,          REG_CQ_EN);
enable_tg_db(dev, 0); enable_tg_db(dev, 1);
toggle_db(dev);                                                 // == 0x54 bit4 清/置
writel(TG_VFDATA_EN, REG_TG_VF_CON);                            // 0x1F04 = 1
```

`toggle_db()` 的实现就是 `CTL_MISC(0x54)` 清 `CTL_DB_EN` 再置回，和我们的"提交边沿"完全一致。
差别只在**时机**。`winx2` 原来先提交、后 arm CQ，于是 CQ 指针留在外层页；
加上 `db2=1`（arm 之后再 toggle 一次）后，实测

```
db2: 54=80000070 inn14=000bf785 inn214=f5c00000 inn218=00000010
```

`inn214/inn218` 终于等于外层页写的值。**§8.0.2 的 bug #2 到此解决。**

### 10.3 目前的矛盾点（下一步要打的）

把事实压缩成三句：

1. **不碰 CQ**（`cq=0`）→ TG 能跑（`0203`），但 IMGO 一个字节都不写。
2. **arm CQ（mode 2）** → TG 也能跑，IMGO 也不写，且 CQ 永不执行。
3. **arm CQ（mode 1）** → CQ 执行了（`0x4820` 被改成哨兵），TG 立刻死。

另外有一组**不可复现**的观测：F 那一次 TG 报 `0205`、`frm=0ff00001`（只 1 帧），
却在 buffer 起始写进了 **1300 字节真正的 10-bit Bayer**
（`3f00 3f00 4000 4000 3f00 4000 4000 3f00 …`，典型的黑电平噪声）。
说明 **IMGO DMA 数据通路本身是通的**，只是常态下不启动。
K/L 用同样配置复跑两次都没再出现，所以它是一条"曾经通过"的证据，不是配方。

**下一批候选（按性价比排序）：**

1. **mode 1 执行后 TG 为什么死** —— 把 mode 1 的 arm 放到 TG 已运行、且 `db2` 已提交
   之后再做一次（`cqafter=1` + `ctl=11` + `db2=1` 组合），看能否"执行一次而 TG 不死"。
   若能，就能用 mode 1 每帧触发，CQ 这条路就通了。
2. **IMGO 数据源**：`0x1F10`(`TG_PATH_CFG`) 的 `TG_DB_LOAD_DIS`(bit 0x100) 在 ISP6S 上
   读回恒为 0（部分只读），需要换一个能真正控制 TG→RAW 通路的寄存器。
3. 用 Android 快照里仍未解释的三个地址类差异回头找线索：
   `0x4808 gold=0xfd64ff00`、`0x484c gold=0xfd136400`、`0x4878 gold=0xfd2677e0`。
   （已实测：把它们设成有效地址，对 IMGO 出帧没有帮助。）

---

## 11. 第二批实验 R–Z（2026-12-06 深夜，全部实测）

新开关（`winx2` 块内）：`flip=1|2|3 hal=0/1 full=0/1 tgx=0/1`

### 11.1 结论表

| # | 配置 | TG | CQ 执行 | IMGO |
|---|---|---|---|---|
| R | `db2 + flip=1`（`cqen=113`） | `0203`→`0205` | 改 `0x210` 即执行 | **4032 B** |
| S | `db2 + flip=2`（+重启 TG） | 死 | 执行（`0x4820`=哨兵） | 0 |
| T | `db2 + flip=1 cqen=112` | `0203`→`0205` | 只有 `0x74` 触发才执行 | **4000 B** |
| U | `db2 + flip=1 cqen=110` | 起不来 | 执行 | 0 |
| V | `db2 + flip=1 cqen=112 hal=1` | `0203`→`0205` | 执行 | **4000 B** |
| W | `db2 cqen=112 full=1`（439 槽） | `0203` 跑 | **不执行** | 0 |
| X | `db2 cqen=112 full=1 flip=3`（EN 边沿） | `0203`→`0205` | **不执行** | 0 |
| Y | `db2 cqen=112 full=1 tgx=1` | `0203` 跑 | 不执行 | 0 |
| Z | `cq=0 tgx=1` | `0203` 跑 | — | 0 |

### 11.2 三条新硬结论

**① 杀 TG 的不是 CQ 执行，是"TG 运行中写 `0x0210`"这个动作本身。**

- T / V：`flip mode-only` 那一步**描述符并未执行**（`0x4820` 仍是 `fe800000`），TG 已经
  `16160205` 死了；
- X：只做 `0x21→0x20→0x21` 的 EN 边沿（不执行），TG 同样立刻死。
- 对照组：D / G / W / Y 都在 VF 之前写 `0x0210`，TG 全程 `0203`。
- 参考驱动 `stream_on()` 也只在 VF 使能**之前**写一次 `CQ_THR0_CTL`，之后从不重写 ⇒ 一致。

⇒ **`CQ_THR0_CTL` 只能在 `0x1F04`(VF) 之前写一次。想在运行中换模式是不可能的。**
这条同时否掉了上一节"下一批候选 #1"。

**② `CQ_EN` bit0 决定"是否需要显式触发"。**

- `0x113`（bit0=1）：写 `0x210=0x11` 这一步就把环跑掉了。
- `0x112`（bit0=0，**Android 真值**）：光改 mode 不执行，必须再写 `0x74` 0→1
  （`CTL_START` bit0 = `CQ_THR0_START`）才执行，且 `0x4820` 精确等于哨兵
  `pa+0x200000`。这与参考驱动每帧 `writel(CTL_CQ_THR0_START, REG_CTL_START)` 吻合。

**③ `0x0218`(DESC_SIZE) 不进内层页。**

`db2` 之后 `inn214` = 环基址（正确），但 `inn218` 永远是 `0x10`——即使外层写的是
`0xdb8`（Android 真值）。`0x0214` 能提交、`0x0218` 不能，说明它俩不在同一个双缓冲组里，
（或 `0x218` 在内层页映射的是别的字段）。**这是 §8.0.2 之后仍存在的一个真 bug。**

### 11.3 IMGO 那 4 KB 是什么

R/T/V 各出 4032 / 4000 / 4000 字节，内容都是真 10-bit Bayer
（`4100 4000 4000 4000 …` / `3f00 3f00 4000 4000 …`），落点都在 buffer 起始
（page `0x0`、`0x1000`）。stride 是 `0x1fe0`=8160，所以 **4000 B ≈ 半行**。

⇒ 这不是"某一帧被写出来"，而是 **IMGO FIFO 里约 4 KB 的残余在 TG 中止时被冲刷**。
S/Y/Z 同样条件下是 0 字节 ⇒ 这个冲刷本身也是不确定的。

### 11.4 当前统一解释（待验证）

CQ（连续模式）与 IMGO 的"每帧提交"很可能依赖**同一个**事件：帧结束（PASS1_DONE）。

- 我们的 TG 一直在出 VS（`inter` 高半递增），但**帧从不结束**；
- 于是连续模式 CQ 一次也不跑；
- IMGO 也不把 FIFO 排空到内存，只在 TG 中止时溢出 4 KB。

已排除的"帧结束"候选：`0x0080 CTL_SW_PASS1_DONE`（Android 快照里就是 0）、
`0x4014`/`0x40BC` frame-header 使能（`nofh=1`/`fh=1` 都无用）、
TG 配置位 `0x1f10=0x8000`/`0x1f18`/`0x1f2c`/`0x1f64`（`tgx=1` 无用）。

**下一步应该直接找"帧结束"是从哪来的**：在 ISP7.1 参考驱动里 grep
`PASS1_DONE` / `REG_CTL_RAW_INT7`（`0x40BC` 同族）的完成路径，
确认 ISP6S 上 P1 done 是硬件自动产生还是需要软件/上游模块触发。

### 11.5 Android 快照补读（`golden_cama.bin` 直接解码，不再靠 cadiff2）

```
0x0080=00000000  0x0004=0516ffef  0x0014=000bf785  0x0054=00360075
0x0074=00000000  0x0200=00000112  0x0210=00000021  0x0214=f096c000  0x0218=00000db8
0x4000=2de8007f  0x4014=0217ff00  0x40a4=000000a5  0x40ac=000000a5  0x40bc=0217ff00
0x4808=fd64ff00  0x4820=fd2677e0  0x484c=fd136400  0x4874=00010ff0  0x4878=fd2677e0
0x489c=0000ffff  0x48a0=0000ffff
```

注意 `0x0054=0x00360075`：bit4(`CTL_DB_EN`) 为 1，即 Android 流式时 DB 是**使能**的。
