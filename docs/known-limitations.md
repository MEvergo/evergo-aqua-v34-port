# MGLRU 运行时切换边界

MGLRU 按全局 enabled 状态选择访问记账策略，按 lruvec 逐步迁移 LRU 列表。切换期间，两种列表表示可以共存；访问记账、shadow 解释和冷热状态转换存在下列策略差异，其性能影响尚无目标设备实证。

本树使用 Linux 4.14 的 `struct page`、`pgdat->lru_lock`、per-CPU pagevec 和 radix-tree shadow 编码。上游源码参考固定于 `602042bf29f6efde39cfb5fdd9289bf4854bc0c5`；修复与适配见[MGLRU 来源对照](standard-kernel-backports.md#mglru-修复与来源对照)。

## 实现边界

| 编号 | 机制 | 语义 |
| --- | --- | --- |
| MGLRU-001 | 访问记账按全局 key 分流，列表逐 lruvec 迁移 | 切换期间的冷热判断可能暂时不精确。 |
| MGLRU-002 | shadow 不保存原始 LRU 算法 | 跨模式 refault 按当前算法解释历史 shadow。 |
| MGLRU-003 | 停用时按 generation 活跃性恢复 `PG_active` | FD tier 不直接转换为经典 Active。 |

### MGLRU-001：访问记账与列表表示

[`mark_page_accessed()`](../mm/swap.c) 按全局 `lru_gen_enabled()` 选择 `page_inc_refs()`；[`lru_gen_change_state()`](../mm/vmscan.c) 在翻转全局 key 后逐 lruvec 执行 fill/drain。因此，启用期间尚在经典 inactive list 的页也可以获得 MGLRU 风格的访问记账 [R1]。

无 young PTE 的 clean file-cache 页即使通过文件描述符重复访问，也可能未经过经典双命中 activation，在其他回收条件满足时仍被经典路径回收。上游 `folio_mark_accessed()` 同样按全局 key 分流；`lru_gen_inc_refs()` 仍可设置 `PG_referenced` [R5]。

经典双命中保护与 MGLRU tier 保护使用不同策略，后者还依赖 `sort_page()` / `get_type_to_scan()` 的自适应阈值。切换期间允许暂态冷热评估不精确 [R2]。`folio_lru_gen() == -1` 也不能直接判定经典列表归属：页可能仍在待加入 LRU 的缓存批次中 [R3]。

### MGLRU-002：跨算法 shadow

[`pack_shadow()`](../mm/workingset.c) 不保存 LRU 算法来源；`workingset_eviction()` 和 `workingset_refault()` 按调用时的全局 enabled 状态选择算法。切换前的 shadow 可在切换后按另一套策略解释，影响 recent 判断、activation 或 tier/refault 反馈。固定上游采用相同的编码与分流方式 [R7]。

两种算法的时间基准和恢复语义不同：MGLRU 恢复 refs，经典 LRU 恢复 reactivation / workingset 状态。shadow 作为回收提示使用，不附加来源 bit，也不进行跨模式历史转换 [R4][R8]。

### MGLRU-003：FD tier 与经典 Active

[`lru_gen_del_page(..., false)`](../include/linux/mm_inline.h) 按 `lru_gen_is_active()` 恢复 `PG_active`，不单独把 FD tier 映射为 Active。上游 `lru_gen_del_folio()` 使用相同判断 [R6]。

refs 位的清理由具体 flags 和 `reclaiming` 分支决定，不是无条件清空全部访问位。高 FD tier 与经典 Active 不等价；停用后的初始冷热判断可能与继续运行 MGLRU 不同 [R2][R6]。

## 切换期间的回收进度

`a6a8c087dce0` 使用 switching static key 包围 fill/drain，在切换期间允许 MGLRU 和传统回收/aging 并行推进，避免页尚未进入新列表、回收器却已跳过旧列表的 reclaim vacuum / cgroup OOM [R1]。

切换期间禁用依赖单一列表表示的 look-around 和 reference 快路径；上游 `folio_check_references()` 保留 `!lru_gen_switching()` 条件。回收进度与单页冷热保护是不同机制：后续访问和 refault 可以重建策略状态，但不会撤销已经发生的回收。

## 来源

- **[R1] 切换期间的回收进度修复**：[`a6a8c087dce00eac0c6d03e560b0fa3d529afa5f`](https://github.com/torvalds/linux/commit/a6a8c087dce00eac0c6d03e560b0fa3d529afa5f.patch)。包含 switching key、两路回收/aging、reference 条件及 look-around guard。
- **[R2] 暂态冷热精度与复杂度取舍**：[上游讨论](https://lkml.iu.edu/hypermail/linux/kernel/2603.2/07157.html)。
- **[R3] 待加入 LRU 的缓存批次与 GEN 标记**：[上游讨论](https://lkml.iu.edu/hypermail/linux/kernel/2603.2/02599.html)。
- **[R4] 切换补丁 v4**：[上游补丁](https://lkml.iu.edu/hypermail/linux/kernel/2603.2/04889.html)。不包含 shadow 来源标记和依赖 GEN marker 的访问分流。
- **[R5] 访问记账**：[`602042bf29f6` 的 mm/folio.c](https://raw.githubusercontent.com/torvalds/linux/602042bf29f6efde39cfb5fdd9289bf4854bc0c5/mm/folio.c)。
- **[R6] generation 删除**：[`602042bf29f6` 的 include/linux/mm_inline.h](https://raw.githubusercontent.com/torvalds/linux/602042bf29f6efde39cfb5fdd9289bf4854bc0c5/include/linux/mm_inline.h)。
- **[R7] shadow 编码与算法分流**：[`602042bf29f6` 的 mm/workingset.c](https://raw.githubusercontent.com/torvalds/linux/602042bf29f6efde39cfb5fdd9289bf4854bc0c5/mm/workingset.c)。
- **[R8] shadow 来源标记的编码取舍**：[上游讨论](https://lkml.iu.edu/hypermail/linux/kernel/2603.2/04890.html)。
