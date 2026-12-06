# 系统调用延迟 ≈ 10 ms：根因与修复（2026-11-14，**单核已修复**）

> **结论先行**：根因是 `schedule()` 的兜底分支在"只有当前任务可运行"时把 CPU
> 交给 idle，idle 在 `sti;hlt` 上等下一个 tick。修复后单核实测：
>
> | 操作 | 修复前 | 修复后 | 提升 |
> |---|---|---|---|
> | `getpid`（1 次系统调用） | 32,045,016 cycles ≈ 10 ms | **186 cycles ≈ 70 ns** | ×172,000 |
> | `pipe()+close()×2` | 96,165,914 cycles ≈ 30 ms | **3,832 cycles ≈ 1.5 µs** | ×25,100 |
> | `socketpair`（dgram） | 96,153,442 cycles ≈ 30 ms | **2,623 cycles ≈ 1.0 µs** | ×36,600 |
> | `socketpair`（stream） | 96,311,570 cycles ≈ 30 ms | **20,283 cycles ≈ 7.8 µs** | ×4,700 |
>
> 直接后果：**M3 的用户态 10 万次 `socketpair+close` 从"50 分钟"降到秒级**
> （`MSTRESS: unix OK (100000/100000 ...)`），整套 300 项自检仍然全过。
>
> **多核未启用优化（历史状态，v4.10.0 已改变）**：记账/重键与跨核偷任务的交互
> 尚未验证（4 核实测 panic），多核保持原路径（每个系统调用仍慢一个 tick，但稳定）。
> 多核推广与随后发现/修复的单核回归见文末「v4.10.1 更新」。

## 修复（kernel/sched.c，单核路径）

兜底分支里先于 idle 判据处理"当前任务可继续运行"：

```c
/* 单核判据用 idle_tasks[1] 是否已建（AP 上线时才建）；
   不能调用 get_cpu_count()：它在 SMP 初始化前读未初始化状态，会让内核 panic。 */
extern struct task_struct *idle_tasks[];
if (idle_tasks[1] == NULL && current != local_idle &&
    (current->state == TASK_RUNNING || current->state == TASK_READY)) {
    /* 1. 记账（与切换路径同一公式，含权重归一化） */
    vruntime += max(1, consumed * 128 / weight);
    time_slice = full_slice;
    /* 2. 重键回公平队列 */
    rq_tree_erase(rq, current); rq_tree_insert(rq, current);
    current->state = TASK_RUNNING;
    return;
}
```

三件事缺一不可，都是踩过的坑：
1. **判据必须接受 `TASK_READY`**：`check_resched()` 在调用 `schedule()` 之前
   就把任务从 RUNNING 改成了 READY。第一版只认 RUNNING，分支永不成立，
   bench 数字一个 cycles 都没变。
2. **必须记账**：不累加 vruntime 的话 current 永远是最小值，`bootstrap_task`
   饿死（实测启动停在 `[ System Ready ]`）。
3. **必须重键回树**：把 RUNNING 任务"摘出树"会让它被抢占后回不来，
   多核上直接表现为 `rq_has_runnable()` 恒假 → `no runnable tasks, halting` 刷屏 8703 行。
4. **判据不能调用 `get_cpu_count()`**：启动早期 SMP 状态未初始化，读了会 panic
   （现象同样是启动早期的页表 dump）。用 `idle_tasks[1] == NULL` 只读一个指针。


## 现象

用户态微基准（`/mstress bench`，内核态计时，`gettimeofday` 分辨率 10 ms）：

```
MSTRESS: bench getpid:               10010 ms / 1000 ops = 10 ms/op
MSTRESS: bench pipe+close:            7510 ms /  250 ops = 30 ms/op
MSTRESS: bench socketpair dgram:      7510 ms /  250 ops = 30 ms/op
MSTRESS: bench socketpair stream:     3760 ms /  125 ops = 30 ms/op
```

**每个数字都是 10 ms 的整数倍**，且倍数等于该操作包含的系统调用次数：
`getpid` 1 次 → 10 ms；`pipe()+close()×2` 3 次 → 30 ms。
即 **一次系统调用固定损耗一个 timer tick**。

后果：`M3` 的用户态 10 万次 `socketpair+close`= 30 万次系统调用 = 3000 秒（实测 400 s
内只跑完约 1.3 万轮），而内核态的同一套 `unix_close()` 路径 10 万次在自检里毫秒级完成。
这也解释了 shell 命令、`fork`、文件操作普遍"每步一顿"的手感。

## 定位过程

1. `bench getpid` 与 `bench pipe` 的差异排除了"分配对象慢"：纯 syscall 也要 10 ms。
2. 所有数字都是 10 ms 整数倍 → 不是计算开销，是**等待 tick**。
3. 系统调用返回路径 `syscall_dispatch()` 末尾：
   ```c
   if (current && current->preempt_count == 0) check_resched();
   ```
   `check_resched()` → `sched_take_resched()` 为真时 `schedule()`。
4. `schedule_tick()` 在 `time_slice <= 0` 时置 `need_resched`，所以每个 tick 之后
   的那次系统调用必然触发 `schedule()`。

## 根因（高置信，未最终验证）

`kernel/sched.c` 的 `schedule()` 里，当 `rb_find_min()` 返回的候选 **就是 current
自己**时，`next` 保持 NULL，随后落到兜底分支：

```c
if (!next) {
    if (local_idle && local_idle != current && local_idle->state == TASK_READY) {
        next = local_idle;          /* ← 总是命中：idle 永远 READY */
    } else if (current->state == TASK_RUNNING || current == local_idle) {
        /* 保持 current —— 永远轮不到 */
    }
}
```

于是"只有当前任务可运行"时，调度器把 CPU 交给 idle；idle 在 `sti; hlt` 上等待
下一个 tick，用户任务再被切回来。**一次上下文切换白送 10 ms。**

## 两次修复尝试与失败原因

| 尝试 | 改动 | 结果 |
|---|---|---|
| 1 | idle 任务不入 ready 树（`in_ready_tree = 0`，不 `rb_insert`） | 启动停在 logo 之后，panic |
| 2 | 兜底分支改为"current 可运行则保持"，并 `rq_tree_erase/insert(current)` 重键 | 同上 |
| 3 | 同 2，但去掉 `erase/insert`，只补 `time_slice`；判据改为 `current != local_idle && state == TASK_RUNNING` | 启动停在 `[ System Ready ]` 之后，`bootstrap_task` 再没被调度 |

尝试 2/3 的失败点都指向同一处：**`schedule()` 对"current 是否在 ready 树里"的假设
不成立**。刚被调度上来的 RUNNING 任务通常**不在**树里（`rb_find_min` 返回 NULL），
此时 `rq_tree_erase(current)` 会破坏红黑树；而尝试 3 虽然不动树，却让
`bootstrap_task`（READY）始终没被选中 —— 说明 `rb_find_min()` 返回了非预期节点，
或 `rq_has_runnable()` 与树状态不一致。

要修必须先把这三件事查清（建议顺序）：
1. 用 gdb 在 `schedule()` 下条件断点，打印 `rb_find_min()` 的返回值、`rq->count`、
   `current->pid`、`bootstrap` 的 state/vruntime，确认"树里有 READY 任务却不被选"；
2. 给 `ready_tree` 加一致性自检（`rq_assert_consistent()`），在每次 pick 后校验
   节点 state 与 `in_ready_tree` 标志；
3. 再引入"current 优先"或"idle 不计入公平队列"，并用 `smp=4` 回归（偷任务路径
   依赖 `rq_runnable_count`，改 idle 归属会影响它）。

## 修复前的影响（历史记录）

- **不影响正确性**：所有 300 项自检、M1–M10 的功能验收都在这个延迟下通过。
- **影响吞吐**：任何 syscall 密集的用户态负载被限制在 ~100 次/秒。
- **规避**：性能验收（如 M3 的 10 万次）暂时在内核态完成；用户态用千级规模。
- 修复后预期：`getpid` 降到亚微秒级，`M3` 用户态 10 万次 < 1 秒。

## 已知风险：构建产物不稳定（2026-11-14，未定位）

> **已解决（2026-11-15）**：不是"构建产物不确定"，而是一个**只与 KASLR slide
> 有关**的内存预留缺陷 —— `phys_mem_init()` 把搬移后镜像的字节地址当 PFN 传给
> `buddy_mark_reserved()`，整个预留窗口上移 1 MiB，于是物理
> `[镜像起始, 起始 + 1 MiB)`（`.bootstub` 的 `pml4/pdpt/pd`）留在空闲链表里，
> 而 `alloc_pages()` 是清零分配器。根因、修复与 5/5 验收见
> `docs/evidence/M-SERIES.md` 的最后一节。本节保留当时的过程记录。

修复本身在多次验证里成立（`build/bz.log` 的 186/3832/2623/20283 cycles、
`build/m3f.log` 的 100000/100000、`build/m4f.log` 的双线程 0 丢唤醒、
`build/z2.log` 的 300 项全过）。

但**同样的源码重新构建后，约一半的产物会在启动早期 panic**：串口最后停在
引导 logo，随后是一串 `N <地址>` 的十六进制（2 MiB 页表项 / 重定位数据），
没有任何 panic 文本（panic 输出依赖已被破坏的 console）。

已排除/已修：
- `exec_elf()` 的 1.5 KiB 栈数组（栈溢出，已回退）；
- `task_struct` 中间插字段（汇编硬编码偏移，已改到末尾）；
- `make -j8` 并行构建（`-j1` 串行仍有此现象，所以并行不是唯一原因）；
- `get_cpu_count()` 在 SMP 初始化前被调用（改用 `idle_tasks[1]`）。

仍待定位：**构建产物的确定性**。下一步建议：
1. 对同一份 `kernel.elf` 连续启动 10 次，区分"产物坏"与"运行偶发"；
2. 若产物坏，对比两次构建的 `objdump -d` 与 `.rela.dyn`，重点看 KASLR
   重定位表（`relocs=0x1d2` 那一段）与 `.bootstub` 的搬移逻辑；
3. 在 entry.S 的 KASLR 重定位循环里加校验（重定位后检查关键符号的前后值）。

**在这一点查清之前，不建议把当前 HEAD 当作可发布构建。**

### 2026-11-14 16:40 更新：已把现场收敛到一个具体地址

同一份 `os.iso` 连跑 3 次全部失败（不是运行偶发，是产物确定性地坏）。用
`-s` + gdb attach 取到的现场：

```
RIP = 0x6a5a8a7    (panic_raw_banner 的串口重试循环里)
CR2 = 0x70000001000        ← 第一次缺页就发生在这个地址
串口最后一行: drm: input subsystem initialized
```

即：**GUI 输入子系统初始化完成之后**，有代码访问了 `0x70000001000`（约 7 TiB，
明显是把某个 32 位值或页表项当成了指针），触发 #PF → panic。而 panic 自己
又因为 `panic_raw_banner()` 的串口忙等无超时 + 依赖 `.rodata` 可读，一个字都
发不出来，只剩后面的页表 dump —— 这就是"只看得到十六进制"的原因。

已顺手修掉 panic 路径的这个缺陷（每个字符最多 200000 次轮询，超时即放弃，
绝不把 panic 变成死锁），但它治不了内存破坏本身。

下一步（按成本排序）：
1. 在 `drm_input_init()` 之后逐行注释/二分，找出访问 `0x70000001000` 的语句；
   该地址形如 `0x700_0000_1000`，重点查每个"32 位值左移/相加得到指针"的位置；
2. 在 `#PF` 处理入口把 CR2 与出错指令的寄存器快照直接打到 COM1（不经过
   console / .rodata：用立即数字符串常量，编译器会把它们放进 .text 内联）；
3. 已知的安全回退点：`1d851cd`（`make clean && make -j1` 后 300 项全过），
   但它没有本轮的调度修复。

---

## v4.10.1 更新（2026-12-06）：多核已修、单核回归已修复、延迟门禁固化

v4.10.0 把上面的单核捷径推广到所有 CPU，多核 10 ms 问题确实解决；但同一处改动加了
`!rq_has_runnable_other()` 门限，而它在单核上恒假（guest 内 echo 服务是
`net_poll()+schedule()` 忙循环、常驻 READY），于是单核从 ≈190 cycles 退回
31,596,845 cycles（10 ms），`mstress pipe 300` 从 0.10 s 变成 8.22 s——第三方
2026-12-06 验收报告 §1 精确指出了这一行。

v4.10.1 去掉该门限：捷径的唯一判据恢复为"current 是就绪树最小键"（`next == NULL`），
公平性与设备轮询由每 CPU 的 `SCHED_SHORTCUT_BUDGET=64`（用尽后交还 idle 一轮，
idle 循环先轮询设备再调度）与每 16 次重键保证。

实测（KVM，同一 ISO，只改 `-smp`；`scripts/verify_p01_latency.py`，每配置 1000 次
`getpid` 与 `mstress pipe 300`）：

| 指标 | `-smp 1` | `-smp 2` | `-smp 4` | `-smp 8` |
|---|---|---|---|---|
| `getpid`（v4.10.0 tag，验收实测） | 31,596,845 | 188 | 189 | 未测 |
| `getpid`（v4.10.1） | **192** | **191** | **196** | **187** |
| `mstress pipe 300`（v4.10.1） | 0.05 s | 0.09 s | 0.10 s | 0.05 s |

复跑方式（脚本自带断言：`getpid ≤ 1000 cycles/op`、`pipe 300 < 1 s`、启动横幅
`All Tests Passed (N/N/0)`、无 panic、无 `[PF]` 原始诊断噪音）：

```bash
make -j1 WERROR=1 && make iso
python3 scripts/verify_p01_latency.py          # 默认 -smp 1,2,4,8
```

关于 LIMITATIONS 记载的 TLB shootdown 抖动：脚本会统计 `never acknowledged` 次数，
风暴形态（该抖动会让 boot 墙钟混入数秒的整刷重试）会重跑该配置并显式记一条
`known TLB wedge` NOTE，而不是把它混进 P0-1 的结论；v4.10.1 另外修掉了该抖动最常见
的严重形态（exec 首帧竞态，见 `docs/evidence/ACCEPTANCE-v4.10.1.md`）。

