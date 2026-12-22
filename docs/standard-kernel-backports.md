# 标准内核能力回移与适配

ARM64 vendor Linux `4.14.357-Aqua` 的接口版本、配置、依赖和生命周期。MT overlay、硬件断点与 Shadow Hook 的调用契约见[自定义内核接口](custom-kernel-interfaces.md)。

## 能力范围

| 能力 | 实现边界 |
|---|---|
| HWBP native 地址验证 | watchpoint 完整落在 8 字节粒度内；execute 地址 4 字节对齐；失败保留配置缓存。 |
| Legacy input / evdev 注入 | 已接受注入保留到对应物理字段提交；R/L/S 来源与瞬时事件分离。 |
| ftrace / function hook | ARM64 patchable entry、regs、IPMODIFY、direct call 与模块 PLT。 |
| ARM64 BPF tracing / BTF | trampoline、fentry/fexit 与从 DWARF 生成的内核 BTF。 |
| io_uring | 固定来源的 opcode、注册接口、io-wq 及 native/compat 分发；目标配置关闭 THP。 |
| Landlock | ABI 1、文件系统/ptrace hooks、credential 继承与策略堆叠。 |
| MGLRU workingset / PSI | page-based accounting、旧聚合 vmstat ABI 与 PSI。 |
| KPM | 原生 ARM64 ELF loader、hook/重定位后端与 KSU ioctl。 |
| Mali CMA fallback | 普通 RAM 优先，失败后使用独立于 SSMR/ZMC 的专用 CMA。 |

## 固定上游来源

| 子系统 | 来源 | 本仓库适配 |
|---|---|---|
| io_uring / io-wq / XArray / pinning 依赖 | [stable Linux 5.10.270](https://github.com/gregkh/linux/commit/1797d8bf8d0c2e74defad605d14e3553d43a3caf)，SHA `1797d8bf8d0c2e74defad605d14e3553d43a3caf` | 接入 4.14 的任务、VFS、block、GUP/CMA 和 syscall 架构；保留完整来源 opcode/注册接口。 |
| io_uring 顶层目录布局 | [上游目录迁移](https://github.com/torvalds/linux/commit/788d0824269bef539fe31a785b1517882eafed93) | 使用顶层 `io_uring/`；依赖按固定 stable 版本的 IO 实现适配。 |
| Landlock | [stable Linux 5.15.221](https://github.com/gregkh/linux/tree/0248c33e835ecbec3a591f93fdaae53f7b90a4d6/security/landlock)，SHA `0248c33e835ecbec3a591f93fdaae53f7b90a4d6` | 完整 ABI 1，适配共享 LSM blobs、旧 superblock 生命周期和已有 mount 路径。 |
| LSM blob pointer alignment | [上游修复](https://github.com/torvalds/linux/commit/b9f5ce27c8f8be409d6afca9797a2da01e5cebbb) | 每个 LSM 的对象偏移按指针对齐，保留已有 major LSM 的实际对象。 |
| ARM64 ftrace regs | [上游实现](https://github.com/torvalds/linux/commit/3b23e4991fb66f6d152f9055ede271a726ef9f21) | 适配旧汇编宏、编译器探测、模块/内核 trace-site 表与寄存器布局。 |
| ARM64 BPF text poke / PLT | [上游实现](https://github.com/torvalds/linux/commit/b2ad54e1533e91449cb2a371e034942bd7882b58) | 使用本树 instruction generators 与 ftrace 分工，不把任意非 BPF text 交给 JIT 修改。 |
| ARM64 BPF trampoline | [上游实现](https://github.com/torvalds/linux/commit/efc9909fdce00a827a37609628223cd45bf95d0b) | 适配本树 `struct bpf_tramp_progs` 与 enter/program/exit ABI，不提供更新的 link/cookie/run-context ABI。 |
| MGLRU workingset accounting | [Android common page-based 修复](https://android.googlesource.com/kernel/common/+/105ef4d2405c8f105f7709c08b65525605571619/) | 使用聚合 `WORKINGSET_*` 与旧 shadow 编码；保留 page、memcg 和统计 ABI，不引入 folio 或分类型计数器。 |

## 用户 ABI 与配置

### 系统调用

ARM64 native 使用 generic syscall 表，ARM64 compat 使用 ARM32 表。标准系统调用范围到 `446`，compat syscall-count 上界为 `447`；Shadow Hook 将 native 上界扩展到 `1081`，接口见[自定义内核接口](custom-kernel-interfaces.md#d-shadow-hook-用户进程函数接口)。未分配的号码使用 `sys_ni`。

| 号码 | syscall | 版本边界 |
|---|---|---|
| `425` | `io_uring_setup` | pinned io_uring UAPI。 |
| `426` | `io_uring_enter` | native/compat 参数与 sigmask 路径。 |
| `427` | `io_uring_register` | pinned buffer/file/resource registration UAPI。 |
| `435` | `clone3` | `struct clone_args`；显式设置子线程栈顶与 TLS。 |
| `444` | `landlock_create_ruleset` | ABI 查询返回 `1`；来源 errata 表为空。 |
| `445` | `landlock_add_rule` | ABI 1 path-beneath 规则。 |
| `446` | `landlock_restrict_self` | 需要 `no_new_privs` 或来源实现要求的 capability；策略只能继续收紧。 |

`IORING_OP_OPENAT2` 使用 `open_how` 和 pathname resolve 内部实现，不提供独立的 `openat2` syscall。Landlock 支持 ABI 1，不包含 ABI 2+ 的 `REFER`、`TRUNCATE`、网络规则或 ioctl 限制。

### 目标配置与宿主工具

目标配置 `arch/arm64/configs/everpal_defconfig` 启用 `IO_URING`、`BPF_SYSCALL`、`BPF_JIT`、`BPF_EVENTS`、`FUNCTION_TRACER`、`DYNAMIC_FTRACE`、`DEBUG_INFO`、`DEBUG_INFO_DWARF4`、`DEBUG_INFO_BTF`、`SYSFS`、`SECURITY` 与 `SECURITY_LANDLOCK`。Landlock 加入已有 `CONFIG_LSM` 列表，不替换其他已配置 LSM；`SECURITY_PATH` 由实际依赖选中。保留 vendor/GT9886 配置及已有 CMA/MIGRATION/GENERIC_GUP 选择。

- 4.14 Kconfig 不支持在表达式内使用新版 `$(cc-option,...)`。根 Makefile 用现有 compiler probe 导出 `CC_HAS_PATCHABLE_FUNCTION_ENTRY`，隐藏 Kconfig 从环境读取结果。只有编译器实际接受 `-fpatchable-function-entry=2` 才选择新 ARM64 路径。
- 新路径省去 `-pg`、`recordmcount` 与 `BUILD_C_RECORDMCOUNT`；不支持 patchable entry 的编译器保留既有 `-pg` 路径。`notrace` 使用显式零个 patchable entries 的属性。
- BTF 构建要求 `pahole >= 1.32`。生成时跳过 `ENUM64`、`DECL_TAG` 与 `TYPE_TAG`，因为本树 BTF parser 只支持到 `DATASEC`；没有开启 float BTF 编码。
- `CONFIG_TRACING` 提供独立的 `tracefs`，不依赖 `DEBUG_FS`；目标配置关闭 `DEBUG_FS` 和 `TRANSPARENT_HUGEPAGE`。
- bpfilter 使用 `BPFILTER=y`、`BPFILTER_UMH=m` 和 `USERMODE_DRIVER`。`STATIC_USERMODEHELPER` 通过 `/system_ext/bin/aee_core_forwarder` 路由 helper。
- `FAULT_INJECTION` 为框架开关；slab、page 和 function 注入器分别受各自配置及架构能力约束。
- 目标构建入口为 `bash build.sh`，使用 ZyC clang/LLD `22.0.0`，通过 ccache 调用目标 `CC` 与宿主 `HOSTCC`，构建 `vmlinux Image.gz dtbs modules`。可用 `OUT_DIR` 指定输出目录；本地默认仍为仓库内的 `out/`。bpfilter helper 单独使用 `BPFILTER_CC` / `BPFILTER_LDFLAGS`；脚本优先寻找 AArch64 GCC，默认静态链接，避免 Android 上依赖不存在的 glibc 动态解释器。缺少 ccache 或目标 libc 工具链会明确报错。

`.github/workflows/kernel-build.yml` 在每次向 `main` 推送提交时触发，不响应 PR，避免把未受信任的 PR 代码交给自托管 Runner。Runner 需安装 `ccache`，并在 `$HOME/toolchains` 保留固定版本的 ZyC clang/LLD、AArch64 工具链及私有 XGF3 输入。checkout 保持默认清理；CI 使用 workspace 外的 `$HOME/.cache/evergo-kernel/out` 保存 Kbuild 增量状态，使用同级 `ccache/` 保存编译器缓存，容量上限为 30 GiB，每次构建重置并展示命中统计，不通过 `actions/cache` 搬运整个 `out/`。XGF3 每次校验 SHA256，仅在内容不同或目标缺失时复制到 `OUT_DIR`，避免无意义地改变 mtime。

`build.sh` 以 `everpal_defconfig` 的 SHA256 管理 `OUT_DIR/.ci-defconfig.sha256`：缺少 `.config`、缺少缓存戳或 defconfig 内容变更时重新应用 defconfig，成功后才写入缓存戳；随后始终执行 `olddefconfig`。首次没有缓存戳时，即使已有 `.config` 也会从 defconfig 重新生成，不将未登记的旧配置当作有效缓存。编译时间默认来自当前 Git commit 的 `SOURCE_DATE_EPOCH`，`KBUILD_BUILD_TIMESTAMP`、`KBUILD_BUILD_USER`、`KBUILD_BUILD_HOST` 均允许环境覆盖，避免每次运行使用当前时间和宿主身份导致缓存失效。

`build.sh` 默认按可用 CPU 核心数加 1 计算 `-j`，再按每个并发任务预留 2 GiB 可用内存限流；可通过 `JOBS` 显式覆盖。artifact 从实际 `OUT_DIR` 上传 `Image.gz`、DTB 和 `.ko`，不额外套 tar 包。需要重建增量状态时，只清理 runner 的 `out/` 缓存目录并保留同级 `ccache/`；不关闭 checkout 清理来保留 source-tree 残留。

## 行为与生命周期适配

### 事件与硬件断点

Legacy 注入由 L 的逐 KEY/ABS/MT 覆盖标记持久化，不与真实物理 R 或隔离 session S 混用。物理 SYN 只提交对应 pending R；没有对应物理字段更新的 SYN 不清除 L。已接受注入和 `ABS_MT_SLOT` 元数据选择分开处理，被拒绝的普通事件不更新注入状态。repeat 和 REL/MSC 等瞬时事件仍分发，不重复生成 SYN。MT generation/restart、reset/suspend/shutdown 的语义见 [接口契约](custom-kernel-interfaces.md#legacy-注入的持久性与覆盖)。

HWBP 在地址规范化和 BAS 左移之前拒绝 native 不对齐 execute 和跨 8 字节粒度 watchpoint；修改失败保留原查询缓存。compat ARM/Thumb、既有 STEP_ON_HIT、权限验证和 rollback 机制保留。

### MGLRU workingset 与 PSI

`lru_gen_refault()` 在 node / memcg 检查通过后累计 `WORKINGSET_REFAULT`。recent shadow 才增加 MGLRU 的 `refaulted` 反馈和 `WORKINGSET_ACTIVATE`；`sort_page()` 的 tier protection 不计入 activation。compound page 使用 `hpage_nr_pages()` 加权；`WORKINGSET_RESTORE` 的 recent refault 条件为 fault 或 `refs + workingset >= BIT(LRU_REFS_WIDTH) - 1`，对应 `081488051d28`。

旧 shadow 编码使用 `refs && !workingset` 保护条件，在 refault 计数后过滤旧格式反馈。`unpack_shadow()` 先解码 token、workingset、node 与 memcg，再使用这些字段。

以下 Android 5.10 donor 的适用前提在本树不存在：

- [`df2ac088e3a6691a0d7b7ae0db8facbf9e0802d5`](https://android.googlesource.com/kernel/common/+/df2ac088e3a6691a0d7b7ae0db8facbf9e0802d5/) 修复解锁重试时不重新检查 generations 的 race。本树 `inc_min_seq()` 是无失败重试的 `void` 函数，`inc_max_seq()` 在同一个 `pgdat->lru_lock` 临界区内完成检查与推进，无该解锁窗口。
- [`d6ca4cd3755fd645820c5d876df2f3822ad62704`](https://android.googlesource.com/kernel/common/+/d6ca4cd3755fd645820c5d876df2f3822ad62704/) 修复 look-around 对未初始化 `walk->can_swap` 的依赖。本树 `lru_gen_look_around()` 不读取该字段，也不调用 donor 的 `get_pfn_page()`；该 donor 的字段依赖不适用。已有 per-zone reclaim 保持不变。

`everpal_defconfig` 设置 `CONFIG_PSI=y`、`CONFIG_PSI_DEFAULT_DISABLED=n`。PSI 提供 `/proc/pressure/{cpu,memory,io}`；启动参数可禁用 PSI，LMKD 的消费策略由 Android 用户空间配置决定。

### MGLRU 修复与来源对照

实现使用 4.14 的 `struct page`、`pgdat->lru_lock`、`mmap_sem` 和旧 shadow 编码，不依赖 folio / per-node memcg-LRU。

来源快照：Android Common `android13-5.10` 为 `6a9fbcc41b62f04b597f38cc6800f04b5c7d8ea6`，`android13-5.15` 为 `d2101e7384ec08fe13cc9faf5eccaa6a84048ac9`；upstream 为 `69f80fef3153299d9c72c53d1d71eef6354b6926`，stable `linux-6.1.y` 为 `a500ba24937a966eab140b95eac42782a7ce2c85`。

#### 修复语义

| 修复 | 原提交 | 4.14 落点与适配 |
| --- | --- | --- |
| MM 注册移出 IRQ-off 区间 | Android [`ad8cc978ccc1`](https://android.googlesource.com/kernel/common/+/ad8cc978ccc17a0fd1149ebd76407b629907a727/)；upstream `dda1c41a07b4` | exec 在开中断后、`task_unlock()` 前注册 MM。旧 `use_mm()` 路径在注册之后执行，保留旧内核的调用前提。 |
| cgroup migration 注册竞态 | Android [`a550d93c939a`](https://android.googlesource.com/kernel/common/+/a550d93c939a54df5557cfbf2e354e663896b9b2/)；upstream `de08eaa61564` | 未注册到 memcg 的 MM 不进入 del/add；保留原列表完整性检查。 |
| 移除 aging 等待造成的优先级反转 | upstream [`7f63cf2d9b9b`](https://github.com/torvalds/linux/commit/7f63cf2d9b9bbe7b90f808927558a66ff737d399.patch)；Android donor `ee355df1` | FIFO 游标 / sequence、walker 退出与最大 generation 推进共同协调 aging；不等待其他 walker。Android donor 为 ABI 保留的 `wait` / `nr_walkers` 字段不再参与等待；保留本树 Bloom reset 与 flusher wakeup。 |
| look-around 跳过特殊 VMA | [`c28ac3c7eb94`](https://github.com/torvalds/linux/commit/c28ac3c7eb945fee6e20f47d576af68fdff1392a.patch) | 在扫描相邻 PTE 前排除 `VM_SPECIAL`，保留已有 `VM_SEQ_READ` / `VM_RAND_READ` 策略。 |
| page-cache 保护不足 | [`081488051d28`](https://github.com/torvalds/linux/commit/081488051d28d32569ebb7c7a23572778b2e7d57.patch) | 联动调整 page 入代位置、饱和 tier 保护与 refault 条件；旧 token 的有效 refs 为 `refs + workingset`，不照搬新编码。 |
| secondary-MMU accessed bit | [`1d4832becdc2`](https://github.com/torvalds/linux/commit/1d4832becdc2cdb2cffe2a6050c9d9fd8ff1c58c.patch) | 使用既有 PTE / PMD clear-young-notify API；有 notifier 时不能只按 host young bit 跳过，也不能使用 non-leaf young 快路径。look-around 返回实际 young 结果。 |
| activation 清理 tier bits | [`f1001f3d3b68`](https://github.com/torvalds/linux/commit/f1001f3d3b6868998cab73d10fda1a5c99ddf963.patch) | active insertion 清理 refs counter / `PG_referenced` / `PG_active`，保留 `PG_workingset` 的 PSI 语义；小 bitmap 的 `activate_page()` 路径同样重置 refs。 |
| isolated writeback 完成后的重试 | [`359a5e1416ca`](https://github.com/torvalds/linux/commit/359a5e1416caaf9ce28396a65ed3e386cc5de663.patch) | 用旧 page / list / putback API 移植 clean-rejected-page 单次重试、unevictable putback 和每轮 reclaimed 计数。Android 同等 donor 为 `99c4f0739285` / `b805b2f70564`。 |
| 重试 scan 计数下溢 | [`8b671fe1a879`](https://github.com/torvalds/linux/commit/8b671fe1a879923ecfb72dda6caf01460dd885ef.patch) | 不从 `sc->nr_scanned` 减去重试页数：原扫描可能未取得 page lock，减法会 unsigned wrap；已有 vmpressure guard 不等价。与上一项配套。 |
| rejected pages 的陈旧 refs | [`90d79571541e`](https://github.com/torvalds/linux/commit/90d79571541eb85e6ea6da5ddce7e80f5db13864.patch) | dirty / writeback rejected-page 晋升也清理完整 tier refs；其他 rejected-page activation 路径已清理。不能只依赖 active insertion 的修复。 |
| 低但非零 swap 仍允许 anon reclaim | Android [`f57b7aab8598`](https://android.googlesource.com/kernel/common/+/f57b7aab85987a79442a31bab09b8ac0fa2464ef/) | 删除 `< MIN_LRU_BATCH` 的低 swap 禁扫阈值；5.15 对应 `26bac3f09374`。 |
| swap 耗尽时避免 anon reactivation | Android [`f96eed0e7bf3`](https://android.googlesource.com/kernel/common/+/f96eed0e7bf345294001af45e791152c2cc6eb84/) | 与上一项配套，仅在 swap `<= 0` 时返回零 swappiness；5.15 对应 `0491ec319e94`。 |
| runtime switching 的 reclaim vacuum | [`a6a8c087dce0`](https://github.com/torvalds/linux/commit/a6a8c087dce00eac0c6d03e560b0fa3d529afa5f.patch) | 原 switching static key 包围 fill / drain；过渡期执行 MGLRU 和传统回收 / aging，禁用假设列表单一的 look-around 与 reference 快路径，并保留传统 refault snapshot。 |
| NOIO 下过宽的 isolation 拒绝 | [`acd22fbb9f47`](https://github.com/torvalds/linux/commit/acd22fbb9f4714d9beb1796aa27ac7e92d6ab9b3.patch) | 删除把 lazyfree anon 也排除的 swap-constrained 预检查；交给锁内 `shrink_page_list()` 判断，保留独立的 `may_unmap` 约束。 |
| migration 丢失 refs counter | [`473c371254d2`](https://github.com/torvalds/linux/commit/473c371254d2c9906c286c939eaa99d0fac13e38.patch) | `page_migrate_refs()` 只复制 `LRU_REFS_MASK`，由 `migrate_page_states()` 调用；不复制 generation bits。参数名使用 `newpage` / `oldpage`，避免 4.14 `set_mask_bits()` 的局部 `new` / `old` 遮蔽指针。 |
| full scan 被 non-leaf young 屏蔽 | [`bceeeaed4817`](https://github.com/torvalds/linux/commit/bceeeaed4817ba7ad9013b4116c97220a60fcf7c.patch) | 将 donor `force_scan` 映射到本树 `priv->full_scan`，同时门控两处 non-leaf young 清理 / 跳过优化。 |
| NOIO 的 file-first 扫描选择 | [`4acef5694e01`](https://github.com/torvalds/linux/commit/4acef5694e01a2d7de3066e9a6005d485b4374b9.patch) 的适用子 hunk | 同代、非 swappiness=1/200 特例时，`!__GFP_IO` 优先 file；`may_swap` 不等于 IO 权限。NUMA demotion / 新 initial-priority 子 hunk 无本地机制，不引入。 |
| 显式 eviction quota 向 batch 传递 | [`af827e090489`](https://github.com/torvalds/linux/commit/af827e0904899f14e0cd8e629fea6d55022e53a9.patch) 的适用子 hunks | scan / isolate / evict 传递 `nr_to_scan`；debugfs `-` 传递剩余 reclaim quota；保留 compound-page 粒度。旧常量类型使用 `min_t()`。不引入本树不存在的 proportional-protection controller API。 |

#### 来源适用性

| donor | 实现与依赖边界 |
| --- | --- |
| workingset accounting `40259b07af18` / `1247e4a9ca82` / upstream `3af0191a594d` | 使用聚合 refault / activate 统计和旧 shadow 保护。 |
| per-zone `61d7841115e8` / `c3b46dcc26d7` / `669281ee7ef7` | 本树已经遍历各 zone，将高于 `reclaim_idx` 的页移到后续 generation。 |
| inc-min race `df2ac088e3a6` / `a1cd02b590d7` / `bb5e7f234eac`；can-swap `d6ca4cd3755f` / `e5366d0f9561` / `a3235ea2a88b` | 上一节列出的 unlock/retry 与 look-around `get_pfn_page()` 前提均不存在。 |
| kswapd-failures `b130ba4a6259` | `shrink_node()` 只在 reclaimable 时清零，保留条件式 reset。 |
| CMA-skip `a759d58f447b` / `67740efa3bb4` / `b7108d66318a` | upstream [`bfe0857c20c6`](https://github.com/torvalds/linux/commit/bfe0857c20c663fcc1592fa4e3a61ca12b07dac9.patch) 已因长时间持有 LRU lock / lockup 风险撤销；本树不使用该 skip。 |
| PTE-table lifetime `2441774f2d28` / `52fc048320ad` | 新 nolock PTE-map / RCU table-freeing 模型不存在；本树 walker 持 read `mmap_sem`，THP collapse 在替换 / 释放表前取 write 锁。 |
| MM_struct-only pin [`d14514c66cb9`](https://github.com/torvalds/linux/commit/d14514c66cb9721b54318850796c005c446d76d6.patch) | Walker 持有 users 引用，保证 VMA / page-table teardown 前退出。本树普通 `exit_mmap()` 无 write `mmap_sem` 包围 teardown，也不清空 `mm->mmap`；仅持有 mm 结构引用不能保证这些对象存活。 |
| proportional protection `af827e090489` 的其余 hunks；`30d77b7eef01` | 4.14 controller 只有 binary `memory.low` skip / retry，无 `memory.min`、effective protection、`mem_cgroup_protection()` 或相同比例的传统扫描逻辑；后者针对新的 `shrink_one()` / protection 计算调用。 |
| memcg-FIFO / rotation `6867c7a33206`、`814bc1de03ea`、`9f550d78b40d`、`8aa420617918`、`4376807bf2d5`、`30d77b7eef01` | 本树用 `mem_cgroup_iter()`，没有 per-node memcg bins / FIFO / rotation lock。保留现有 offline 扫描与 min-TTL 处理。 |
| high-water / initial-priority `5095a2b23987` / `3f74e6bd3b84` | 本树保留 legacy `kswapd_shrink_node()` 的 zone high-water target、`pgdat_balanced()` 和原扫描预算；无新 `shrink_many()` 或 initial-priority jump-start 触发路径。 |
| refs / large-folio / executable `a52dcec56c5b` / `0ee06ee38aed`；large-folio young `508537753b5c` | 本树 on-generation 页在首次 young PTE 观察时已经晋升，无新实现的 first-reference gate / batched-PTE refs 聚合；经典 `VM_EXEC` 保护保留。notify trigger 只清单个 PTE，无 `nr > 1` 的预清理计数问题。 |
| unevictable `f7e698e326b2`；reparent `0e0ac326c511` / `de4660898b7a`；anon-only `430e4cdcc600`；swap-shadow `f3d652b06043` | 分别依赖非链表 unevictable / `mlock_count` 复用、新 folio reparenting、新 `SWAPPINESS_ANON_ONLY` 接口、swap-table 内嵌 count bits；4.14 对应机制不存在。 |
| debugfs polarity `eb5ca9094a18` | 本树仍由独立 fops 的 `write` 判断只读 full 输出，不使用 `debugfs_create_file_aux_num()`。 |
| 其余重命名、布局 / config 重构、diagnostic / tracing 与新回收策略系列 | 本树模型不含 memcg FIFO、large-folio 二次访问模型、demotion、swap table 或新版回收循环。`6cbdd9726fb5` 的 prefault / workingset insertion 新策略依赖现代 `lru_gen_folio_seq()` 与二次访问模型，本树不提供这些依赖。本树成功 aging 后继续回收，scan 进度包含 sorted-page，并保留 flusher wakeup；`25f52e812168` 只涉及传统 LRU 的 RCU-tasks 处理。 |

MGLRU 启用期间，传统回收仍可处理尚未进入 generation 的页，而访问记账按全局 enabled key 累计 MGLRU refs。无 young PTE 的 clean file-cache 页可能未经过经典双命中 activation 即被回收；这是标准来源保留的暂态策略，其性能影响尚无目标设备实证。shadow 来源与 tier 转换的机制见[MGLRU 运行时切换边界](known-limitations.md)。


### Tracing、模块与 BTF

ARM64 两个 patchable NOP 中的第二个是实际 ftrace callsite；第一条初始化为保存入口 LR 的等价指令。BTF 仍保留原始 function entry，查找/安装 ftrace filter 时必须经 `ftrace_call_adjust()` 与 `ftrace_location()` 规范化；调用 original/跳过 trampoline frame 时不能把两种地址混用。

模块保留 ftrace 与 ftrace-regs 专用 PLT。远距 direct trampoline 经 regs entry 的完整地址 dispatch；普通近距跳转仍用合法的 ARM64 branch 编码。汇编使用本树 `S_FP` 寄存器偏移、`.globl` labels、`A64_NOP` 与 instruction-generator 头文件。

通用 direct ftrace 使用同一有序 record lookup 与搬移 hash 原语；扩容保留完整 entry，包括 direct target。BPF trampoline 在 enter helper 调用之后重新建立 caller-clobbered `x0` context；`__bpf_prog_enter()` 返回零只表示本树统计未启用，不表示可以跳过程序执行。可执行内存权限设置失败会释放分配并返回错误。更新失败时隔离 trampoline，保留可能仍在执行的 image 引用；text patch 状态不确定时拒绝后续 attach/detach。

本树 ARM64 trampoline 的标准边界为最多 8 个 native 参数、每个参数不超过 8 字节、返回值不超过 8 字节；不支持的签名返回错误。

vmlinux BTF 由链接脚本导出 `__start_BTF` / `__stop_BTF` 边界；`btf_parse_vmlinux()` 直接读取 `.BTF` section。

Tasks Trace RCU 使用固定 5.10 的 trace reader nesting/special 状态、callback queue 与专用 worker、IPI/holdout grace-period 检查及 exit reader 清理；task 初始化、scheduler 和 dynticks 提供 quiescent-state 支持，并选择 IRQ_WORK。`CONFIG_TASKS_TRACE_RCU_READ_MB` 控制 EQS enter/exit 钩子与 possible-CPU postscan。Classic Tasks RCU、SRCU 和普通 RCU 保持独立的读侧与 grace-period 语义。

### IO 任务、pinning 与计费

- Task work 使用通知模式、ARM64 `TIF_NOTIFY_SIGNAL` 和退出/exec 取消流程；保留 vendor `TIF_FSCHECK`、原有 NEED_RESCHED/NOTIFY_RESUME flags。io-wq 创建 IO worker 并接入 scheduler sleeping/running hooks。ARM64 `copy_thread_tls()` 为 `PF_IO_WORKER` 和 kernel thread 初始化 x19/x20 与 EL1h 寄存器；IO worker 共享用户 mm，退出时执行 `do_exit()`。用户线程的 TLS 由公共 clone 参数传入；`clone3` 将向下增长栈的起始地址与长度换算为子线程栈顶。
- 本树 `task_struct.usage` 仍是 `atomic_t`。`get_task_struct()` 返回被加引用的指针，bulk get/put 使用对应 atomic 原语，不把旧字段指针 cast 成 `refcount_t *`。
- `signal_pending()` 包含 IO notify，`task_sigpending()` 只检查真实 pending signal。native/compat 临时 sigmask 在等待前保存并阻塞，所有返回路径按是否 interrupted 恢复；安装临时 mask 不要求已经存在待处理信号。
- FOLL_PIN 使用加权普通页引用和 compound pin 计数；slow/fast/huge/devmap/hugetlb 路径按相同所有权配对 unpin。long-term pin 共用 DAX 检查和 CMA 迁移；隔离无法取得页面时释放已获取 pin 并返回错误。
- CMA 目标分配使用既有 migration/page-isolation 接口及 `PF_MEMALLOC_NOCMA`，保持 source node、THP/HugeTLB 与 GFP 策略。ARM64 `arch_make_page_accessible()` 对本 4.14 普通 RAM 没有 private/encrypted 状态转换要求，该实现限于本树 ARM64 内存模型。
- Cached `dev_pagemap` 引用在 slow/fast GUP 中有共同归一化与 unwind；speculative compound-head acquisition 验证并发 split。USNIC chunk 分配失败释放尚未入链的本批 pin；V4L2 partial pin / DMA map 失败正确 unpin，DMA 未发生时不脏化页面。
- RDMA core、USNIC、V4L2 videobuf、VFIO 和 frame_vector 使用 long-term pin/unpin；其他 GUP 调用保留普通页引用语义。Gigantic compound page 初始化 pincount，THP unmap 使用 vendor 三参数 rmap API。
- `mm_struct.pinned_vm` 使用 `atomic64_t`；fork、perf、proc/debug 和 pin 消费者均使用原子访问。RDMA/USNIC 按成功 pin 的页数增减计费，不覆盖并发更新；USNIC 单独保存用于计费的页数。`VmPin` 用户输出格式不变。
- 注册缓冲区的 compound-page charge 由 ring 内 PFN-keyed XArray 管理。共享/替换同一 THP 的存活资源引用共同维持一次完整 charge，最后引用退休后才 unaccount；普通页按原有 buffer 页数计费。按 compound-head run 精确分配引用数组，避免对所有 base pages 分配冗余 head 指针和二次线性去重。
- 每个 compound charge 持有额外普通 head reference，防止 deferred unpin 和 account retirement 之间 PFN 被回收后误认成同一资源；最后退休同时释放该 reference。分配/插入失败回滚 charge/reference，ctx 回收在资源 work 排空后销毁 XArray。

资源 tag CQE 在旧资源的 unpin/unaccount **之前**提交；收到 tag CQE 不表示底层 pin 和计费已释放。

### VFS、poll 与 socket 依赖

`open_how` builder、pathname resolve、iov iterator save/restore、async page waits 与 `IOCB_WAITQ` 支持异步读取。Buffered read 已取得部分数据后切到 NOWAIT，保留部分读取结果；尚未取得数据的等待不解释为 EOF。Iterator 构造参数只编码 `READ` / `WRITE`，pipe 使用 `READ`；fixed-buffer 类型单独保存。Per-CPU reference 支持 allow-reinit/resurrect；MD 使用可重启 initializer，普通/init-atomic/init-dead 消费者保留各自生命周期。XArray 共享 radix 节点布局、cache 和 RCU 回收。

`..` 到达当前 root 时只终止向上遍历，RCU/refwalk 都继续检查覆盖该 root 的 mount，并保持 `RESOLVE_BENEATH` 的越界拒绝及 `RESOLVE_NO_XDEV` 的跨 mount 拒绝。覆盖 root 的 mount 仍参与向下遍历，使 `devtmpfs` 节点位于挂载后的文件系统。

Poll 的 `__poll_t` key、key conversion、VFS poll helpers、native mask mangling 与 `EPOLL_URING_WAKE` 保持实际 wake 信息。`eventfd_signal_mask()` 传播 caller mask 并保留递归检测；`eventfd_signal()` 仍是标准现有 API。`epoll_event.events` 仍为 32-bit，用户布局不变。

Native/compat sendmsg/recvmsg、shutdown、accept 与 connect syscall 共享真实 file/socket core，IO workers 使用提交时捕获的 file/address/control context。FD 分配使用捕获的 nofile 上限，close 路径维护独立 file 引用；iovec import 显式选择 compat 布局，不依赖 worker 的 syscall 模式。内部 `msghdr` 区分用户和内核 control buffer；native/compat CMSG 都按该模式写入，不能对内核 buffer 执行 uaccess，也不能把不能交付的 SCM_RIGHTS 引用遗留。内部结构变化要求一起重编所有消费者，用户 `msghdr` ABI 不变。

`MSG_WAITALL` 的 IO 分段重试将上一段输出的 `MSG_CTRUNC` 传给 recv core，协议读取后再合并到最终用户 flags；普通 recvmsg/recvmmsg 传零，用户输入的 `msg_flags` 不作为截断状态。eventfd消费者在 `eventfd_signal_count()` 为真时须把再次signal延后，避免嵌套wake递归。

`iov_iter_kvec()`、`iov_iter_bvec()` 和 `iov_iter_pipe()` 统一采用固定 5.10 的纯方向参数约定：前两者接受 `READ` / `WRITE`，pipe 接受 `READ`，构造函数本身添加对应 `ITER_*` 类型。文件系统、网络与驱动调用者使用同一方向约定，类型位由构造函数管理。本 vendor 的 iterator 类型位值和 pipe 环形布局保持不变。

Blockdev 的 `IOCB_NOWAIT` 独立于 `IOCB_HIPRI` 设置 `REQ_NOWAIT`。XFS NOWAIT direct read 使用 trylock，unaligned write 的已有 DIO 检查失败经公共退出路径解锁。Ext4 的 unaligned IOPOLL write 在保持 inode 串行化锁的同时主动驱动 block completion 与 unwritten extent conversion，避免等待依赖当前 polling 的请求。共享 `do_tee()` core 要求输入具有 `FMODE_READ`、输出具有 `FMODE_WRITE`，否则返回 `-EBADF`；syscall 与 IO opcode 使用同一检查。

### Landlock 与已有 LSM

完整 ruleset/object/credential/filesystem/ptrace 实现使用共同的 LSM 对象 blob。SELinux/Smack 的 superblock 私有状态使用各自的对齐 offset，由共享 blob 统一分配和释放。`sb_delete` 在 `evict_inodes()` 之后、`put_super()` 之前 detach Landlock inode objects，并用 hashed `wait_var_event` / `wake_up_var` 等待未完成释放。

KernelSU 的 credential 域写入与 SID 匹配使用 `selinux_cred()`。Landlock 位于 SELinux 之前，composite blob 起始地址不是 SELinux 对象；直接写入起点会覆盖 Landlock domain 指针。

`do_move_mount()` 在取得来源 path 后、mount attachment 前执行 `security_move_mount()`，并保留 `security_sb_mount` 检查。ABI 1 的 filesystem topology 限制、规则交集、fork 继承及 ptrace 层级检查均保留固定来源语义。

### KernelSU file wrapper 的 SELinux 生命周期

Wrapper 创建调用 `security_inode_init_security_anon()`。Composite inode blob 含前置 `rcu_head`，SELinux 对象通过 `selinux_inode()` 取得，不能直接解释 `inode->i_security` 起点。

适配 [KernelSU wrapper 生命周期](https://raw.githubusercontent.com/tiann/KernelSU/main/kernel/infra/file_wrapper.c)，保留本树 4.14 的 VFS/fops 创建分支。在 `override_creds(ksu_cred)` 下创建 secure anon inode 和 file，使 file security SID 来自 KSU domain；创建调用返回后立即 `revert_creds()`，不在覆写凭据期间发布 FD。`ksu_relabel_wrapper_inode()` 通过 `selinux_inode()` 仅将 inode SID 改为缓存的 `ksu_file` SID，保留 hook 设置的 `anon_inode` class 和 `LABEL_INITIALIZED`；原 PTY 的 `i_mode` 只用于 `fstat()`/stdio/TTY 兼容，不复制它的 SELinux class。

缺少 KSU 凭据或缓存 SID 时返回 `-EAGAIN`；空 inode、安全 blob 缺失或 label 未初始化时返回 `-EINVAL`。失败沿既有清理路径释放 wrapper、原 file 引用与预留 FD，不发布半初始化对象。现有 `domain -> ksu:fd use` 与 `domain -> ksu_file` 规则保持不变，不授予 `system_server -> unlabeled:file`；KernelSU 通过 SELinux blob accessor 访问安全对象。

### SukiSU-Nova

`drivers/kernelsu/` 为 SukiSU-Nova 上游源码的完整入库副本（含 `extension/`、`preinit/`、`feature/avc_spoof`、`feature/mount_hide`、`policy/uid_policy`、`infra/btf_parser`、`selinux/inode` 与 `uapi/extension.h`）。追更为手动导入同一目录树后重新适配，构建阶段不访问上游、不读取 Git 历史，也不做版本哈希锁定：`Kbuild` 的 `KSU_VERSION` / `KSU_VERSION_FULL` 为显式常量。

用户空间接口为 UAPI 7：`KERNEL_SU_UAPI_VERSION = 7`，新增 `KSU_IOCTL_LOOKUP_SYMBOLS`（`'K', 22`）、`KSU_IOCTL_CHECK_FASTBOOTD`（`'K', 23`）、`KSU_IOCTL_GET_UID_POLICY_SNAPSHOT`（`'K', 24`）、`KSU_IOCTL_GET_UID_POLICY_EVENT_FD`（`'K', 25`）与 `KSU_IOCTL_EXTENSION`（`'K', 300`）。`KSU_GET_INFO_FLAG_PREINIT` 表示 `preinit` 参数已启用且本次启动由内核上的 preinit runner 接管 PID 1 的 `selinux_setup` exec；late-load 模式不设置该位。Manager 与 ksud 需要同为 Nova 且支持 UAPI 7；旧版 Manager 只识别早期 ioctl 号，无法读取 UID 策略快照与新扩展接口。

扩展子系统以一个 ioctl 覆盖 KPM、CPU spoof、umount paths、dynamic manager、SUSFS 与 version spoof。`KSU_EXTENSION_ABI` 探测与 `KSU_EXTENSION_ENUM` 枚举让用户空间无需镜像内核的表；能力位区分 sticky、persist、per-uid、reboot 与 forced。`force_extension=<id>:<value>` 只经内核内部 `(op, arg)` 编码，不跨 user/kernel 边界。

4.14 适配保留本地既有实现并补齐上游新增路径：

- 保留 ARM64 六参数 syscall ABI（`ksyscall` / `ksu_call_original_syscall`）、`probe_kernel_read` 形式的 nofault 读取、fsnotify 4.x 事件与 mark 生命周期、task_work `TWA_RESUME` 兼容。
- SELinux 使用本树的 composite blob accessor（`ksu_selinux_inode()` / `ksu_selinux_superblock()`）。`s_security` / `i_security` 是 composite LSM 起点，不是 SELinux 对象：本树启用 Landlock，它在 SELinux 之前登记 superblock blob，因此两个 accessor 都必须加上 `selinux_blob_sizes` 的偏移；只有 `MODULE && CONFIG_DEBUG_INFO_BTF && >= 5.13` 才改用 BTF 读取的偏移。`selinux_hide` 在 4.14 分支用 `security_context_to_sid()`（fake state）解析上下文，6.6+ 分支才使用 `security_context_to_sid_live()` 与双策略解析。`ksu_set_original_types()` / `ksu_advance_original_types()` 的原始类型区间在 4.14 legacy 快照安装后同样登记，并在规则安装失败时清空。
- `file_wrapper` 保留 `ksu_relabel_wrapper_inode()`（override creds 下创建 anon inode，创建后立即恢复凭据，仅改 inode SID）。
- `cpu_spoof` 在 5.0 以下使用 `asm/vdso_datapage.h` 与 `struct vdso_data`，5.0+ 才引用 `vdso/datapage.h` 与 `vdso_clock_mode`。
- `avc_spoof` 补入 `printk.h` / `ratelimit.h`，使 4.14 的 `pr_info_ratelimited` 展开可用。

### KernelSU preinit

上游 `preinit` 将 nolibc runner 嵌入 `.init.rodata`，在 PID 1 执行 `/system/bin/init selinux_setup` 时把 argv[0] 换成 `/proc/self/fd/<n>` 的 runner 副本。runner 在 worker 中执行 `modules.rc` 与 preinit 动作，超时后杀掉残留进程，再 exec 真实 init。

`Kbuild` 用 `$(objtree)/usr/include` 判断目标 UAPI 头是否可用：存在时构建 `preinit/preinit.o` 与 `preinit/blob.o`；内核镜像构建缺头时报错而不是静默关闭，模块构建缺头时以 `KSU_NO_PREINIT` 禁用并给出警告。`build.sh` 在 `olddefconfig` 之后执行 `headers_install`，使 `preinit/runner.elf` 与 `KSU_GET_INFO_FLAG_PREINIT` 的语义一致。runner 的 `linux/mount.h` 在 4.14 目标 UAPI 中不存在，`sys/mount.h` 回退到 `linux/fs.h` 获取 `MS_*`。

### KPM

`CONFIG_KPM=y` 时，原生 ARM64 loader（`kpm/`）与上游 KernelPatch bridge（`extension/kpm/kpm.o`）同时编入内核镜像；模块化构建只编入 bridge，因为原生 loader 的 `core_initcall` 与直接 syscall 表访问只在 vmlinux 内有效。

原生 loader 从 `control_code` 读取 opcode，兼容两种入口：新 ABI 的 opcode 直接位于 `control_code`，旧 ABI 的 `control_code` 为用户指针。支持 load、load_event、unload、num、list、info、control、control_out、version、host 与 `CONTROL_EX` / `CONTROL1`。`load_event` 读取 `ksu_kpm_load_event_cmd` 并为模块记录 event 字符串，`init(args, event, NULL)` 收到该 event；`.kpm.event` 段不再被拒绝。`SUKISU_KPM_COMMANDS` 与 `SUKISU_KPM_CONFIG` 转交 bridge；未实现的 bridge 返回 `-EOPNOTSUPP`。

| 参数或资源 | 边界 |
|---|---|
| 模块格式 | ELF64 little-endian、AArch64、`ET_REL`；ARM64 RELA 与映像内 PLT。 |
| ELF 文件 / 加载映像 | 各不超过 32 MiB。 |
| 模块名 / 参数字符串 | 缓冲区分别为 32 / 1024 字节，均包含结尾 NUL；参数指针可为空。 |
| 路径 / event 字符串 | 路径为 `PATH_MAX`，动态分配；event 为 64 字节，过长返回 `-ENAMETOOLONG`。 |
| INFO / LIST | INFO 使用 256 字节缓冲区；LIST 接受 1–1024 字节容量。 |
| hotpatch 批次 | 最多 64 项；不超过 4 项使用栈 workspace，大批次一次分配。nosync 不为 workspace 执行睡眠分配；分配失败返回 `-ENOMEM`。 |
| 原生 ABI 版本 | `1`，表示内建适配 ABI 修订，不是 KernelPatch release 编号。 |

映像按 text、rodata 和 data 分区：清零完整映像后复制 PROGBITS、应用重定位、刷新 I-cache，最终权限分别为 RO+X、RO+NX 和 RW+NX。模块注册表与活动调用计数协调 control 和 unload。Hotpatch 检查预期原指令并支持失败回滚；成功执行过 raw hotpatch 的模块保留 `ever_patched`，即使恢复原指令也以 `-EBUSY` 拒绝卸载。init 失败保留映像；exit 失败保留映像并拒绝重试卸载。

入口和容量定义见 [`kpm.c`](../drivers/kernelsu/kpm/kpm.c)、[`kpm_internal.h`](../drivers/kernelsu/kpm/kpm_internal.h)，映像与生命周期见 [`core.c`](../drivers/kernelsu/kpm/core.c)。Hook 和 syscall 后端分别位于 [`hook.c`](../drivers/kernelsu/kpm/hook.c) 与 [`syscall.c`](../drivers/kernelsu/kpm/syscall.c)。

### Mali 专用 CMA fallback

`CONFIG_MTK_MALI_CMA_FALLBACK` 为 MT6833 的 Valhall r32p1 page pool 提供独立 MGM。分配顺序为普通 RAM、专用 CMA；两者均失败时 MGM 返回 `NULL`，由 Kbase 回滚并传播分配失败。GPU backing 本身不参与 swap；其他可交换工作集可通过内核 reclaim 间接释放普通页。

- 普通分配使用非 movable GFP。低 order 请求增加 `__GFP_RETRY_MAYFAIL`，保留 reclaim，但不由该请求升级为全局 OOM；高 order 不额外增加普通路径的 compaction 重试。
- CMA 只使用经身份和物理范围校验的专用 `struct cma *`，不回退到默认 CMA，也不借用 SSMR/ZMC。按 `1 << order` 分配并检查 PFN 对齐；order-9 为 512 页、2 MiB 对齐。
- CMA 分配按 `__GFP_ZERO` 逐页清零，并按平台配置设置 `PageIommu`。Kbase 负责 DMA map/unmap；普通页归还 buddy，专用页归还原 CMA area。
- 分配要求可阻塞上下文。持 pool 自旋锁释放 CMA 页时先排入队列，由 worker 执行 `cma_release()`；fallback 前和 manager remove 时排空延期释放。
- Kbase 通过 device link 约束 supplier 生命周期。缺少 MGM phandle 返回 `-ENODEV`；设备或 manager 未就绪返回 `-EPROBE_DEFER`，不静默沿用 native MGM。
- Reserved-memory 使用 `shared-dma-pool`、`reusable`，不带 `no-map` 或 `linux,cma-default`。设备树配置为 32 MiB 试验容量、4 MiB area 对齐；`CONFIG_CMA_SIZE_MBYTES=0` 不创建默认池。

Kbase page pool 缓存的页仍占用 CMA；总空闲页数不等于可分配的高 order 连续块。专用 area 的 `used` 以页计数，`maxchunk` 表示位图中的最大空闲连续页数，不保证迁移成功。该分配路径的局部失败语义不改变其他内核分配者或 Android LMKD 的策略。

实现见 [`mali_kbase_cma_mgm.c`](../drivers/misc/mediatek/gpu/gpu_mali/mali_valhall/mali-r32p1/drivers/gpu/arm/midgard/mali_kbase_cma_mgm.c)，绑定见 [`mali_kbase_mem.c`](../drivers/misc/mediatek/gpu/gpu_mali/mali_valhall/mali-r32p1/drivers/gpu/arm/midgard/mali_kbase_mem.c)，区域定义见 [`mt6833-mali-cma.dtsi`](../arch/arm64/boot/dts/mediatek/mt6833-mali-cma.dtsi)。

### BTF ID 与类型边界

BTF 使用 20-bit type ID、24-bit name offset，支持的 kind 上限为 `DATASEC`。`resolve_btfids` 填充 `.BTF_ids`，宿主依赖 `pkg-config`、libbpf、libelf 和 zlib 开发文件；error-injection set 由配置和白名单决定，零成员集合合法，未解析的普通 ID 产生告警。Perf 内部类型为 `struct perf_buffer`，与 tracing 的 `struct ring_buffer` 区分，布局和用户 ABI 不变。

### LZ4 workspace

Kernel/freestanding LZ4 使用调用者提供的 workspace，普通 wrapper 不隐含分配大栈缓冲区。LZ4HC workspace 为 327,784 字节，调用者通过 `LZ4HC_MEM_COMPRESS` 或 `LZ4_sizeofStateHC()` 取得容量；optimal table 位于 workspace，crypto 默认等级为 `LZ4HC_CLEVEL_DEFAULT`。流式和字典接口保留各自语义。

## 标准 BBRv1 / FQ

BBRv1 使用标准的四种模式、gain、带宽/RTT 窗口和 policer 算法。目标 `everpal_defconfig` 内建 `NET_SCH_FQ`，通过已有 `NET_SCH_DEFAULT` / `DEFAULT_FQ` 选择默认 `fq`；`NET_SCHED` 显式启用。默认队列由 `net/sched/Kconfig` 的 FQ 选项控制。

| 上游来源 | 本树回移行为 |
|---|---|
| [78dc70ebaa38](https://github.com/torvalds/linux/commit/78dc70ebaa38aa303274e333be6c98eef87619e2) | ACK aggregation 的 epoch、5–10 round 双窗口和 cwnd 补偿；估计受采样 cwnd 限制，实际补偿受带宽 × 100 ms 限制，idle restart 重置 epoch。CA 私有区为 104 字节，其中 16 字节用于 ACK aggregation 估计器。 |
| [71abf467bb63](https://github.com/torvalds/linux/commit/71abf467bb630c7e2f4ef33267d98fb7d10d3ce9)、[232aa8ec3ed9](https://github.com/torvalds/linux/commit/232aa8ec3ed979d4716891540c03a806ecab0c37) | 删除立即计算后使用的 `tso_segs_goal` 状态；采用上游 `bbr_bdp()`、`bbr_quantization_budget()`、`bbr_inflight()`，先增加 ACK 补偿再做 TSO/偶数窗口预算。 |
| [6b3656a60f20](https://github.com/torvalds/linux/commit/6b3656a60f2067738d1a423328199720806f0c44) | 只有 PROBE_BW 的探测 phase `cycle_idx == 0` 增加两个 packets，避免把 cwnd gain 当作 pacing phase 并在 cruise 中持续增加窗口。 |
| [fb9988622429](https://github.com/torvalds/linux/commit/fb99886224294b2291d267da41395022fa4200e2)、[5490b32dce69](https://github.com/torvalds/linux/commit/5490b32dce6932ea7ee8e3b2f76db2957c92af6e)、[8e995bf14fdb](https://github.com/torvalds/linux/commit/8e995bf14fdb7e33681d5c3312b602fa342b878a) | idle restart 可退出已到期的 PROBE_RTT 并恢复 prior cwnd；零个完整 packet 被 ACK 时仍施加 PROBE_RTT cap；保留 recovery entry 的 packet conservation，直接恢复 recovery exit 的 prior cwnd。 |
| [cadefe5f584a](https://github.com/torvalds/linux/commit/cadefe5f584abaac40dce72009e4de738cbff467)、[ab408b6dc744](https://github.com/torvalds/linux/commit/ab408b6dc7449c0f791e9e5f8de72fa7428584f2)、[1106a5ade15f](https://github.com/torvalds/linux/commit/1106a5ade15fa2effdbfb3b3a1ba560a536dbcfe) | 回移内部 pacing 的 MSS 计费修复及显式 1% margin，不移植 EDT。旧 FQ 按含 headers 的长度计费，故保留 `cadefe5f584a` 的内部 pacing 用 MSS、FQ 用 MTU 的区分；既有 `tcp_needs_internal_pacing()` 按原上游移至公共 TCP 头，不改变其判断语义。 |
| [28b24f90020f](https://github.com/torvalds/linux/commit/28b24f90020fed8e8e3e8e20575f08c1cd06e54f) | 仅回移 BBR/FQ 的 pacing rate `READ_ONCE()` / `WRITE_ONCE()` 访问，不改成 lockless `setsockopt()`。 |
| [b253a0680cea](https://github.com/torvalds/linux/commit/b253a0680ceadc5d7b4acca7aa2d870326cad8ad)、[5a8ad1ce2c60](https://github.com/torvalds/linux/commit/5a8ad1ce2c605ffaae4523d75ca91180f05f1e8b) | rate sample 按发送时间、同时间下 wrap-safe `end_seq` 选取最近发送的 skb；`last_end_seq` 保存序号比较状态。复用上游 `tcp_skb_sent_after()`，RACK 的原比较语义不变；本树 `skb_mstamp` 继续使用微秒。 |
| [709f34f7c28d](https://github.com/torvalds/linux/commit/709f34f7c28dc4dd6c40343d101850f11e172312)、[094cc07f98df](https://github.com/torvalds/linux/commit/094cc07f98dfe70a34e2a1923af17fd29b8cf622) | FQ 的 MTU 默认 quantum 计算先限制乘数，避免溢出；init/change quantum 限于 256–1 MiB，initial quantum 上限 1 MiB，非法 initial quantum 在更新任何队列选项前拒绝。保留旧 netlink attribute 编号和 U32 布局；两项修复约束 quantum 边界，不改变队列算法。 |

兼容边界：

- 保留 `sk_pacing_rate` / `sk_max_pacing_rate` / FQ rate 的 U32 类型和 `~0U` 无限速 sentinel；BBR 先以 U64 计算，再受原 socket 上限限制后转换。没有移植会扩展 `SO_MAX_PACING_RATE` 参数处理及通用 socket 布局的 `76a9ebe811fb`。
- BBR 的 legacy GSO budget / 127-segment goal 与实际 TCP 发送端的设备 `sk_gso_max_size`、`sk_gso_max_segs` 限制各司其职，没有绕过驱动上限。保留 Android/MTK 已有 TSQ rollback；其他 congestion control 的 cwnd/gain/TSO 策略保持不变。
- 普通设备使用默认 FQ；多队列保留 `mq` root 并在实际 TX queues 下使用默认 qdisc，`IFF_NO_QUEUE` 仍为 `noqueue`。默认设置不强制替换 userspace 已安装的 qdisc。
- 没有 BBRv2/v3、BBRplus、实验性 gain、Prague、L4S、DualPI2 或 CAKE；没有 CE/delivered_ce、独立 send/receive interval 或 future-only congestion state。
- 保留 legacy timestamp 与 FQ 模型；EDT、`tcp_wstamp_ns`、按出发时间重排和多 band FQ 依赖不同的 TCP、skb、TSQ 与 qdisc 语义。Delayed-ACK min-RTT 过滤 `e42866031ff0` 依赖的 `FLAG_ACK_MAYBE_DELAYED` 判定在本树不可用。

配置为 `NET_SCH_FQ=y`、`NET_SCH_DEFAULT=y`、`DEFAULT_FQ=y`、`DEFAULT_NET_SCH="fq"`、`TCP_CONG_BBR=y`、`DEFAULT_TCP_CONG="bbr"`。

## 源码索引

| 子系统 | 入口与主要实现 |
|---|---|
| 配置与构建 | `arch/arm64/configs/everpal_defconfig`、`Makefile`、`build.sh`、`scripts/Makefile.build`、`scripts/Makefile.modpost`、`scripts/link-vmlinux.sh`、`.github/workflows/kernel-build.yml` |
| 系统调用 | `include/uapi/asm-generic/unistd.h`、`arch/arm64/include/asm/unistd32.h`、`kernel/fork.c`、`kernel/sys_ni.c` |
| 硬件断点 | `arch/arm64/kernel/hw_breakpoint.c`、`kernel/events/hw_breakpoint.c`、`include/linux/hw_breakpoint.h`、`Documentation/driver-api/basics.rst` |
| MT overlay | `drivers/input/input-mt-overlay.c`、`include/linux/input/mt.h`、`drivers/input/touchscreen/GT9886/`、`Documentation/driver-api/input.rst` |
| Shadow Hook | `kernel/shadowhook/`、`include/uapi/linux/shadowhook.h` |
| ARM64 tracing | `arch/arm64/kernel/ftrace.c`、`arch/arm64/kernel/entry-ftrace.S`、`arch/arm64/kernel/module-plts.c`、`kernel/trace/ftrace.c` |
| BPF / BTF | `arch/arm64/net/bpf_jit_comp.c`、`kernel/bpf/trampoline.c`、`kernel/bpf/btf.c`、`tools/bpf/resolve_btfids/` |
| Tasks Trace RCU | `kernel/rcu/tasks.h`、`kernel/rcu/tree_plugin.h`、`include/linux/rcupdate_trace.h` |
| io_uring | `io_uring/`、`include/uapi/linux/io_uring.h`、`include/linux/io_uring.h` |
| Pin / reclaim | `mm/gup.c`、`mm/frame_vector.c`、`mm/workingset.c`、`mm/vmscan.c`、`include/linux/mm_inline.h` |
| VFS / iterator | `fs/namei.c`、`fs/open.c`、`fs/read_write.c`、`lib/iov_iter.c`、`mm/filemap.c` |
| Poll / socket | `fs/eventpoll.c`、`fs/eventfd.c`、`net/socket.c`、`net/compat.c`、`net/core/scm.c` |
| Direct I/O | `block/blk-core.c`、`fs/block_dev.c`、`fs/direct-io.c`、`fs/ext4/file.c`、`fs/xfs/xfs_file.c` |
| Landlock / LSM | `security/landlock/`、`security/security.c`、`security/selinux/`、`security/smack/`、`fs/super.c` |
| bpfilter | `net/bpfilter/`、`net/ipv4/bpfilter/sockopt.c`、`kernel/usermode_driver.c` |
| SukiSU-Nova / KPM | `drivers/kernelsu/`、`drivers/kernelsu/kpm/`、`drivers/kernelsu/preinit/` |
| Mali CMA | `arch/arm64/boot/dts/mediatek/mt6833-mali-cma.dtsi`、`drivers/misc/mediatek/gpu/gpu_mali/mali_valhall/mali-r32p1/drivers/gpu/arm/midgard/mali_kbase_cma_mgm.c` |
| 压缩 | `lib/lz4/`、`crypto/lz4hc.c` |
| BBR / FQ | `net/ipv4/tcp_bbr.c`、`net/ipv4/tcp_rate.c`、`net/sched/sch_fq.c`、`net/sched/Kconfig` |
