# Shadow Hook 设计文档

> 状态：设计阶段，尚未实现 — 核心机制已确认：XOM fault emulation

## 目标

提供一个内核级 hook 机制，满足：

- **应用层透明**：目标进程通过数据读（`memcmp`、`ptrace PEEK`）看到原始字节，CPU 取指时走 hook 路径
- **目标范围**：用户进程内任意地址（函数入口、系统调用包装、库函数等）；不包含内核函数
- **接口形式**：自定义 syscall（不使用 `/dev/` ioctl）
- **安全性**：仅 root（`uid == 0`）可调用，无额外 capability 分层
- **写能力**：声明式能力，hook 注册时声明所需能力子集，内核只启用对应机制

## 确认的设计决策

| 问题 | 决策 |
|---|---|
| 透明性实现 | **XOM fault emulation**：shadow_pa 映射为 `AP[1]=0, UXN=0`（`--x`），进程读触发 Data Abort，内核模拟返回 orig_pa 原始字节；取指直接命中 shadow_pa stub |
| Handler 运行上下文 | **目标进程上下文**（hook 触发时 CPU 已在该进程 mm，直接 BL handler_va） |
| 内核接口 | **自定义 syscall**（不用 ioctl） |
| 出口 hook（ret 拦截） | **支持**，作为可选能力声明 |
| 同一地址多 hook | **不支持**，单 hook |
| 能力声明 | 声明式，安装时传入 flags，内核只做声明范围内的操作 |

## 声明式能力 flags

```c
#define SHADOW_CAP_ARGS       (1 << 0)  /* 读写入参 x0-x7 */
#define SHADOW_CAP_RETVAL     (1 << 1)  /* 读写返回值 x0（需 ret 拦截） */
#define SHADOW_CAP_REGS       (1 << 2)  /* 读写完整寄存器（含 x8-x28, sp, pc） */
#define SHADOW_CAP_REDIRECT   (1 << 3)  /* 完整控制流替换（跳过原始函数体） */
#define SHADOW_CAP_RET_HOOK   (1 << 4)  /* 在函数返回时额外触发 handler */
```

声明 `SHADOW_CAP_RET_HOOK` 时使用**入口劫持 LR** 方案（见"ret 拦截"节），不扫描函数体。
只声明 `SHADOW_CAP_ARGS` 时只替换入口处 4 字节，不做任何扫描。

## 核心机制：XOM Fault Emulation

### 为什么 Shadow Page（单 PTE）无法实现字节不可见

同一物理地址在同一 PTE 下取指和数据读走的是**同一物理位置**。如果把 hook stub 写入该页，
进程数据读同样会读到 stub 字节，透明性破坏。这是物理限制，无法绕过。

### 唯一可行路径：XOM + Data Abort 模拟读

ARM64 页描述符通过 `AP[1]` 和 `UXN` 独立控制读权限和执行权限：

```
AP[1]=0 → EL0 无数据读权限（Data Abort Permission Fault on read）
UXN=0  → EL0 可取指执行
```

此时 `AP[1]=0, UXN=0`（即 `--x` 权限）：CPU 取指命中 shadow_pa 中的 hook stub，
EL0 进程尝试数据读同一 VA 时触发 Permission Fault → 内核 fault handler 返回 orig_pa
中对应偏移的原始字节 → 进程看到原始内容。

```
目标进程视角                   物理内存
─────────────────────────────────────────────────────────────
读 hook_va      → Data Abort → 内核模拟 → 返回 orig_pa 原始字节
取指 hook_va    → 命中 shadow_pa（含 hook stub，正常执行）
ptrace PEEK     → 走 ptrace 路径（见注）
memcmp/memcpy   → 触发 Data Abort → 内核模拟 → 看到原始字节
```

> **ptrace 注意**：`PTRACE_PEEKDATA` 在 4.14 内核里通过 `access_process_vm()` 实现，
> 该函数使用 `get_user_pages()` 拿到物理页后直接 kmap 读取——它拿到的是 shadow_pa，
> 读到的是 shadow 页中该偏移的内容（hook stub 字节）。
> 若需要对 ptrace 也透明，需在 `access_process_vm` 路径额外拦截，或在 hook 表中
> 重写 ptrace read 返回值（`sys_ptrace` 自定义处理）。
> 当前设计不要求 ptrace 透明，仅保证进程自身指令流和数据访问透明。

### PAN 兼容性

Linux 4.14 内核有 `ARM64_HAS_PAN`，无 EPAN（ARMv8.7+ 特性）。

| 硬件 | 安全影响 |
|---|---|
| ARMv8.0–8.6（有 PAN，无 EPAN） | PAN 不保护 XOM 页：EL1 内核代码仍可绕过 PAN 读 shadow_pa 原始内容。这削弱了 PAN 对 kernel exploit 防护的完整性，但不影响 hook 功能本身。接受这个权衡（本系统 root-only，攻击面已受控）。 |
| ARMv8.7+（有 EPAN） | SCTLR_EL1.EPAN=1，PAN 对 XOM 页也生效，EL1 读 XOM 页触发 fault，安全性完整。 |

运行时检测：`cpus_have_const_cap(ARM64_HAS_PAN)` 为真时在内核日志记一条 warning，
告知 PAN 完整性受限；不阻止安装。

### 安装流程（修订版）

1. `get_user_pages_remote()` 拿到原始物理页 `orig_pa`，记录整页内容
2. `alloc_page()` 分配 `shadow_pa`，把原始页**整页复制**到 shadow 页（原始字节完整保留）
3. 在 shadow 页目标偏移写 hook stub（via fixmap 临时映射）
4. 修改目标进程 PTE：VA → shadow_pa，权限改为 `AP[1]=0, UXN=0`（`--x`）
   - 若原 VMA 为 COW 共享页，先 `break_cow()` 私有化，再替换 PTE
5. 写入 `vm_flags` 记录原始权限（卸载时恢复），并标记 `VM_SHADOW_HOOK`（新增 VMA flag）
6. 刷 TLB：`flush_tlb_mm_range()`
7. I-cache 维护：`__flush_icache_range()` → `DSB ISH` → `ISB`
8. 记录 hook 表项：`{pid, va, orig_pa, shadow_pa, orig_prot, caps, handler_va, saved_lr_slot}`

### 卸载流程

1. 恢复 PTE：VA → orig_pa，权限恢复 orig_prot
2. 刷 TLB + I-cache
3. `put_page(shadow_pa)` 释放 shadow 页
4. 删除 hook 表项

### Hook Stub 布局（shadow 页内，ARM64）

```asm
; 入口 stub（偏移 = hook_va & 0xfff）
STP  x29, x30, [sp, #-96]!
STP  x0,  x1,  [sp, #16]       ; 保存入参（若 ARGS/REGS）
STP  x2,  x3,  [sp, #32]
STP  x4,  x5,  [sp, #48]
STP  x6,  x7,  [sp, #64]
MOV  x0, sp                    ; handler(struct shadow_regs*)
LDR  x16, =handler_va
BLR  x16
LDP  x0,  x1,  [sp, #16]       ; 恢复（handler 可已修改）
LDP  x2,  x3,  [sp, #32]
LDP  x4,  x5,  [sp, #48]
LDP  x6,  x7,  [sp, #64]
LDP  x29, x30, [sp], #96
; displaced 原始指令（PC-relative 修正后）
B    orig_va+4                  ; 跳回原始函数继续
```

ret stub（若声明 `SHADOW_CAP_RETVAL`）替换目标函数所有 `RET` 指令，逻辑相同，只保存/恢复 x0。

### PC-relative 指令修正

shadow 页被映射到**相同 VA**（只换了 PA），PC-relative 指令（`ADRP`、`B`、`BL`、`CBZ`、
`LDR literal` 等）编码的是相对 PC 的 VA 偏移，VA 未变，故**无需修正**。

需要修正的情形：stub 末尾若把原始指令**复制到 shadow 页内不同偏移**执行，才需重算偏移。
最简实现是**原位执行**（stub 执行完后跳 `orig_va+4`，不复制指令），避免修正逻辑。

## ret 拦截方案

**决策：采用入口劫持 LR，不扫描函数体。**

Linux `uretprobe` 在 ARM64 上的实现证明了这条路：

1. 入口 stub 把 `x30`（LR）读出，存入 hook 表项的 `saved_lr` 字段
2. 把 `x30` 替换为 shadow 页内的 **ret_trampoline** 地址
3. 函数执行过程中任何 `RET` 指令都会跳到 trampoline（因为 prologue 已把 x30 存到了栈帧，epilogue 会恢复并执行 `RET`）
4. ret_trampoline 调用 handler（此时 `x0` 是返回值），恢复原始 LR，`RET` 回调用者

**限制**：若被 hook 的函数读取 LR 判断调用方身份（尾调用优化等极端情形），trampoline 会被看见。生产环境常用库函数不存在这个问题；文档中标注此限制。

ret_trampoline 和入口 stub 一起写在 shadow 页空闲区（页内 hook 偏移之后的区域）。

#### LR 读取用于 caller 鉴别的频率实证

**结论**：在 ARM64 Android 用户态进程中，函数在 prologue 以外读取 x30 来鉴别调用方的情形仅出现在少数已知的系统边界函数（`dlopen`/`dlsym` 家族），不出现在普通业务函数中。RET 拦截对这类函数会产生 trampoline 地址泄漏（详见"已知例外"）。

---

**已知例外 — Bionic `dlopen` / `dlsym` / `dlvsym` / `android_dlopen_ext`（verified）**

源码直接读取 LR 并传给 linker 做命名空间鉴别：

```c
// bionic/libdl/libdl.cpp（main 分支）
void* dlopen(const char* filename, int flag) {
  const void* caller_addr = __builtin_return_address(0);  // 读取 x30
  return __loader_dlopen(filename, flag, caller_addr);
}
void* dlsym(void* handle, const char* symbol) {
  const void* caller_addr = __builtin_return_address(0);
  return __loader_dlsym(handle, symbol, caller_addr);
}
// android_dlopen_ext、dlvsym 同理
```

来源：[bionic/libdl/libdl.cpp @ main](https://android.googlesource.com/platform/bionic/+/main/libdl/libdl.cpp)

**影响**：若 hook `dlopen` 并声明 `SHADOW_CAP_RET_HOOK`，linker 收到的 `caller_addr` 是 ret_trampoline 地址而非实际调用者，linker 以此鉴别 namespace，可能拒绝加载请求。推荐做法：对 `dlopen` 家族只用 `SHADOW_CAP_ARGS`（入口拦截），不用 RET hook。

---

**libunwind / llvm-libunwind — 依赖 unwind table，不读取当前帧 LR（probable）**

ARM64 unwinder 通过 `.eh_frame`（DWARF CFI）或 `.ARM.exidx` 恢复 PC，这些表记录了 callee-saved x30 在栈帧中的偏移；unwinder 读的是**栈上保存的 LR 副本**，不是 x30 寄存器本身。入口 stub 保存了 x30 后调用 handler，x30 的栈上副本依然正确，unwinder 可以正常展开。

来源（间接证据）：[MaskRay - Unwinding through a signal handler](https://maskray.me/blog/2022-04-10-unwinding-through-signal-handler)、[DeepWiki - libunwind AArch64](https://deepwiki.com/libunwind/libunwind/3.2-arm-and-aarch64-implementation)。  
[INFERENCE]：结论基于 DWARF CFI 机制的文档描述，未针对本方案 stub 的帧布局做端到端验证，实施时需实测 stack unwind 是否经过 stub 时能正确展开。

---

**ART quick entrypoints — x30 用于帧恢复，不用于 caller 鉴别（probable）**

ART 的 `quick_entrypoints_arm64.S` 在 `SAVE_EVERYTHING_FRAME` 宏中保存 x30 到帧，在 `RESTORE_SAVE_EVERYTHING_FRAME` 宏中恢复——这是标准 callee-save，不是在函数体内读取 x30 鉴别调用方。ART JNI 桥和 quick resolution trampoline 均通过帧记录获取返回地址，而非直接使用 x30 寄存器值作为逻辑判断条件。

来源：[art/runtime/arch/arm64/quick_entrypoints_arm64.S @ main](https://android.googlesource.com/platform/art/+/refs/heads/main/runtime/arch/arm64/quick_entrypoints_arm64.S)。  
[INFERENCE]：仅检查了公开主分支宏定义，未覆盖所有 ART 内部路径；vendor-specific ART patch 可能有差异。

---

**backtrace / `__stack_chk_fail` 类工具函数 — 已知例外，建议不 hook（verified by design）**

任何依赖 `backtrace()`、`unwind_backtrace()`、CFI sanitizer 和 stack canary 验证的函数，在被 hook 且 RET 被拦截时，栈回溯会经过 trampoline 帧，可能产生误报或无法展开。这类函数本来就不是业务 hook 的目标，文档标注"不适用于 RET 拦截"即可。

---

**总体频率判断**

| 类别 | hook 时 RET 拦截是否失真 | 置信度 |
|------|--------------------------|--------|
| 普通业务函数（JNI native method、libssl、libjpeg 等） | 否 | probable |
| `dlopen` / `dlsym` / `dlvsym` / `android_dlopen_ext` | **是**（caller_addr 读 LR） | verified |
| ART quick entrypoints | 否（x30 仅用于帧恢复） | probable |
| libunwind / backtrace 工具函数 | 旁路展开异常，非逻辑失真 | probable |
| stack canary / CFI sanitizer check 函数 | 建议不 hook | verified by design |

普通业务函数的占比远高于上述例外类别，"极少见"这一断言在实用场景下成立；但使用者在选择 hook 目标时应逐一确认是否属于已知例外。

## ret 扫描方案（备选，`SHADOW_CAP_RET_HOOK` 未采用）

调研结论：在不依赖 debug 信息的前提下，ARM64 静态扫描 `RET` 存在无法可靠确定函数边界的根本问题（无法区分 literal pool、tail call、间接分支）。最可靠的 fallback 是 ELF `STT_FUNC` + 大小字段，或 `.eh_frame` FDE 范围。故本设计对 `SHADOW_CAP_RET_HOOK` 只采用 LR 劫持，不实现扫描路径。

---

## 性能分析

### 安装/卸载开销

| 操作 | 机制 | 成本主导项 |
|---|---|---|
| 单次安装 | `TLBI VALE1IS` + `DSB ISH` + `flush_icache_range()` | `DSB ISH` 完成等待（硬件广播，非 Linux IPI），实测在 Snapdragon 888 8 核场景下约占 `ptep_clear_flush()` 的 95% CPU 时间 |
| 批量安装 N 个 hook | 多次 `TLBI VALE1IS` + 一个 `DSB ISH` | 把 DSB 推迟到所有 TLBI 之后，参考上游 `arch_tlbbatch_add_pending()` 方案 |
| 卸载 | 同安装，PTE 改回原 PA | 同上 |

**批量安装优化**：一次 `mmap_write_lock()` + N 个 PTE 写 + 循环 `TLBI VALE1IS` + 单次 `DSB ISH` + `flush_icache_range()` 覆盖所有修改页。对于同一进程的多个 hook，安装开销从 O(N×DSB) 降至 O(N×TLBI + 1×DSB)。

**I-cache 维护序列**（写 shadow 页后必须执行）：

```
对每个修改的 D-cache line：  dc cvau, <va>
dsb ish
对每个对应的 I-cache line：  ic ivau, <va>
dsb ish
isb
```

若 CPU I-cache 策略为 VIPT aliasing（`icache_is_aliasing()` 为真），Linux 自动降级为 `ic ialluis`（全局失效），成本更高。多数现代 ARM64 SoC 为 VIPT non-aliasing 或 PIPT，走 per-line 路径。

### 触发开销（per invocation）

**register save/restore 主导**，不是 `BLR`。

#### 各 cap 组合的 stub 编码与周期预算

每个 cap 组合产生不同的入口 stub；下表列出指令序列、寄存器对数和两款代表核的周期估算（基于公开软件优化指南 [INFERENCE: 串行 LDP latency chain 假设最悲观排列]）。

**[INFERENCE]** ：所有多对 LDP/STP 场景均假设串行依赖链（最保守下界），实际 OoO 执行可并行，真实开销更低；无法在此环境中实测确认。ARM 软件优化参考：Cortex-A55 [SOG-A55](https://developer.arm.com/documentation/PJDOC-466751330-9685/r4p1/?lang=en)、Cortex-A78 [SOG-A78](https://developer.arm.com/documentation/PJDOC-466751330-9701/r0p0/?lang=en)。

---

**`SHADOW_CAP_REDIRECT`（1 对，仅 x29/x30）**

```asm
; 入口 stub — 7 条指令，28 字节
STP  x29, x30, [sp, #-16]!      ; save frame/LR
MOV  x0, sp                     ; handler(sp)
BL   handler_va                 ; ±128 MB → 直接 BL（否则 LDR x16, =va; BLR x16）
LDP  x29, x30, [sp], #16        ; restore
; (若 SHADOW_CAP_REDIRECT：handler 已设置新 PC，直接 RET 到 handler 返回的地址)
RET
```

| Core | STP pairs | LDP pairs | 保守 Lat (cyc) | 吞吐下界 (cyc) |
|------|-----------|-----------|---------------|--------------|
| A55  | 1         | 1         | 8             | 4            |
| A78  | 1         | 1         | 6             | 4            |

---

**`SHADOW_CAP_ARGS`（3 对：x0–x5 + x29/x30，不含 x6/x7/x8）**  
最小 ABI 完整集需 5 对（x0–x7 + x8 + x29/x30），保守取 5 对以保护 syscall number（x8）：

```asm
; 入口 stub — 15 条指令，60 字节（±128 MB BL 变体）
STP  x0,  x1,  [sp, #-80]!      ; pair 1
STP  x2,  x3,  [sp, #16]        ; pair 2
STP  x4,  x5,  [sp, #32]        ; pair 3
STP  x6,  x7,  [sp, #48]        ; pair 4
STP  x29, x30, [sp, #64]        ; pair 5
MOV  x0, sp
BL   handler_va
LDP  x0,  x1,  [sp]
LDP  x2,  x3,  [sp, #16]
LDP  x4,  x5,  [sp, #32]
LDP  x6,  x7,  [sp, #48]
LDP  x29, x30, [sp, #64]
ADD  sp, sp, #80
; displaced 原始指令 or B orig_va+4
```

| Core | STP pairs | LDP pairs | 保守 Lat (cyc) [INFERENCE] | 吞吐下界 (cyc) |
|------|-----------|-----------|--------------------------|--------------|
| A55  | 5         | 5         | 28                        | 12           |
| A78  | 5         | 5         | 26                        | 12           |

---

**`SHADOW_CAP_ARGS | SHADOW_CAP_RET_HOOK`（同上，仅入口 stub；ret trampoline 另计）**

入口 stub 相同（5 对）；额外开销来自 LR 保存到 hook 记录 + trampoline 调用，trampoline 本身为 3–5 条指令（< 20 字节）：

```asm
; ret_trampoline（shadow 页内，紧随入口 stub）
; handler 已在此执行，x0 = 返回值
BL   ret_handler_va             ; 调用 ret handler
LDR  x30, =saved_lr_slot        ; 从 hook 记录恢复原始 LR [INFERENCE: slot per-thread 需 TLS 或栈上传递]
RET
```

---

**`SHADOW_CAP_REGS`（16 对，x0–x28 + x29/x30，共 15 个 64-bit reg → 8 对 + 1 extra → 取 16 对保守覆盖 SP）**

```asm
; 入口 stub — 21 条指令，84 字节
STP  x0,  x1,  [sp, #-128]!
STP  x2,  x3,  [sp, #16]
STP  x4,  x5,  [sp, #32]
STP  x6,  x7,  [sp, #48]
STP  x8,  x9,  [sp, #64]
STP  x10, x11, [sp, #80]
STP  x12, x13, [sp, #96]
STP  x14, x15, [sp, #112]      ; 注意 x16/x17 是 scratch，可选是否保存
STP  x16, x17, [sp, #...]       ; (optional)
STP  x18, x19, [sp, #...]
STP  x20, x21, [sp, #...]
STP  x22, x23, [sp, #...]
STP  x24, x25, [sp, #...]
STP  x26, x27, [sp, #...]
STP  x28, x29, [sp, #...]
STP  x30, xzr, [sp, #...]       ; x30/padding
MOV  x0, sp
BL   handler_va
; 对应 LDP 序列恢复
LDP  x30, xzr, [sp, #...]
...
ADD  sp, sp, #...
```

| Core | STP pairs | LDP pairs | 保守 Lat (cyc) [INFERENCE] | 吞吐下界 (cyc) |
|------|-----------|-----------|--------------------------|--------------|
| A55  | 16        | 16        | 83                        | 34           |
| A78  | 16        | 16        | 81                        | 34           |

#### 安装时 patch 字节数

shadow 页方案在原始 VA 处只改写 **4 字节**（单条 `B rel26` 或 `BL rel26`），不需要更长的蹦床。stub 全部放在 shadow 页内：

| cap 组合    | STP/LDP 对 | stub 大小（估算） |
|------------|----------|----------------|
| REDIRECT   | 1        | 28 B = 7 条     |
| ARGS       | 5        | 60 B = 15 条    |
| ARGS+RET   | 5+3      | ~72 B = 18 条   |
| REGS       | 16       | 84 B = 21 条    |

每个 shadow 页（4096 B）可容纳多个 stub，直至空间耗尽再分配新页。

#### ±128 MB BL vs LDR+BLR

优先用直接 `BL handler_va`（±128 MB range，无间接预测压力）。超出范围时退化为：

```asm
LDR  x16, =handler_va          ; pc-relative literal load, 1 条额外指令
BLR  x16                       ; indirect branch，A55 mispred ~10 cyc, A78 ~12 cyc [INFERENCE]
```

实际进程内 handler 通常在 ±128 MB 内，可在安装时检查并选择编码。

#### I-cache alias 风险

多数现代 ARM64 SoC（Cortex-A55/A78/X 系列）采用 VIPT non-aliasing 或 PIPT I-cache，不受 alias 约束。若 `icache_is_aliasing()` 返回 true（老旧或非标准 IP），内核将发出 `ic ialluis` 而非 per-line `ic ivau`，成本显著更高。shadow 页与原始页**映射到相同 VA**，天然满足 VIPT non-aliasing 的同色约束，不会额外引发 alias 路径。

建议：stub 分配时使 trampoline 起始地址 64B 对齐（L1I cache line 对齐），使首次取指加载整行而非跨行；若 handler 在 ±2MB 内更优（L2 预取友好），可在 mmap 时传 MAP_FIXED_NOREPLACE 置于相近区域。

**上下文传递**：`MOV x0, sp` 把栈帧指针传给 handler，零分配，无锁，每个线程用自己的栈帧。

### 与 uprobe 的对比

Linux `uretprobe` 在 x86 实测触发率约 0.085–0.409 M/s（约 2–12 μs/次），路径经过内核态陷入（BRK 指令 → 内核 → 用户）。本方案 stub 完全在用户态执行，无内核陷入，理论上触发成本低 1–2 个数量级，但需真机测量。

---

## 模块化实现范围

```
kernel/shadowhook/
├── shadow_mm.c        # 页面生命周期：GUP 原始页、alloc/复制 shadow 页、PTE 替换（--x 权限）、
│                      # COW 私有化、TLB/I-cache 维护、卸载恢复。不知道 stub 格式与 cap 语义
├── shadow_stub.c      # stub/trampoline 编码：按 cap 组合生成指令序列，fixmap 写入 shadow 页。
│                      # 不知道 PTE 与 syscall 的存在
├── shadow_emulate.c   # Data Abort 读模拟：解码 faulting load（宽度/寄存器/成对/SIMD），
│                      # 从 orig_pa 取原始字节写回 pt_regs 并推进 PC。只被 fault 入口调用
├── shadow_ret.c       # LR 劫持链：入口 stub 改写 x30、ret_trampoline、per-thread saved_lr
├── shadow_table.c     # hook 表：{pid, va, orig_pa, shadow_pa, orig_prot, caps, handler_va}；
│                      # 查找接口按 (mm, va) 精确命中，供 fault 入口与 syscall 共用
└── shadow_syscall.c   # 自定义 syscall：安装/卸载/查询，root 检查，参数复制，能力位校验
```

依赖方向：`shadow_syscall → (shadow_mm, shadow_stub, shadow_table)`；fault 入口 →
`(shadow_table, shadow_emulate)`；`shadow_stub → shadow_ret`。其余方向禁止。

## 触发开销修订（XOM 路径下的反转）

fault emulation 只发生在**数据读**上；取指（hook 的热路径）不 fault：

- 每次调用 hook = stub 保存/恢复 + BL handler，**无内核陷入**，与原 shadow page 方案同级
- 每次自检读（memcmp、越界扫页）= 一次 Data Abort + 解码 + 单次内存拷贝，
  仅发生于反调试/完整性检查场景，频度低
- 热路径上 hook 无新增成本，透明性检查路径才付 fault 成本

性能敏感点因此从"每次取指"转为"读 fault 解码器质量"：decoder 只需覆盖
`LDR/LDUR/LDP/LDTR (imm)` 家族的 1/2/4/8/16 字节变体与 SIMD `LDR Q`，
按 instruction encoding 位段索引表实现，O(1) 分支表，不引入通用反汇编器。

*最后更新：2026-12-17*
