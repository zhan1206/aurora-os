# M3/M4 与「系统调用 10 ms」修复：成果与回退说明

> **已关闭（2026-11-15）：问题已修复并合并到 `main`，见合并提交
> `551a88002e512ef7793f828a902dd8c59db050c5`。**
> 下面的 §1–§5 与两个附录保留接手时的事实与排查过程，**不要照其结论行动**；
> 根因、修复与最终验证记录见文末 §6。

## 1. 为什么回退

修复本身是成立的，四次独立验证：

| 证据 | 内容 |
|---|---|
| `build/bz.log` | `getpid` 32,045,016 → **186 cycles**；`pipe+close×2` 96,165,914 → 3,832；`socketpair` 96,153,442 → 2,623 / 20,283 |
| `build/m3f.log` | `MSTRESS: unix OK (100000/100000 socketpair+close cycles, dgram)` + 300 轮 stream + 50 轮两进程并发关闭 |
| `build/m4f.log` | `MSTRESS: futex-threads OK (20000 round-trips, 0 timeout fallbacks, peer_done=1, turn=40000)` |
| `build/z2.log` | 300 项自检全过 |

问题是**同一份源码重新构建后，约 2/3 的产物会在自检中途崩**（崩点分散：M3 之后、M5 之后各有一次；同一镜像连跑 3 次只有 1 次通过）。在解决之前，主线不能带着它。

## 2. 分支里有什么

```
682ea25 debug(strcmp): refuse to dereference non-kernel pointers and name the bug
8358ef0 fix(panic): bound the UART busy-wait so a panic cannot deadlock before it prints
53365c8 docs(perf): record the fix's verified results AND the remaining build-determinism risk
ee0a889 perf(sched): stop handing the CPU to idle on every syscall (single core)
80f39bc feat(M4): minimal CLONE_VM threads + fix three build/runtime landmines
53f98bf docs(M3/M4): record the 10ms syscall latency root cause, promote M4 to done, add L8
```

- **M4 达成**：`sys_clone()` 最小 `CLONE_VM|CLONE_THREAD`（共享 cr3、clone 传入新栈、不复制 VMA），
  用户态 pthread 形态封装，双线程 futex 20000 轮 **0 次丢失唤醒**。
- **M3 达成**：用户态 10 万次 `socketpair+close` 跑满。
- **调度修复**：`schedule()` 兜底分支不再把 CPU 让给 idle（单核），
  `getpid` 从 10 ms 降到 70 ns。
- **panic 可观测**：串口忙等加超时，panic 不会再在第一行自锁。
- **L8 已记录**（完整 pthread 语义：TLS / 取消 / join / CLONE_FILES）。

## 3. 崩溃的根因链（已定位部分）

1. 自检 `test_sysv_ipc()` 里 `strcmp((char *)va, "hello shared memory")`，
   `va = 0x70000000000`（`sys_shmat` 返回的用户 mmap 地址，本身合法）。
2. 该页内字符串若缺少 NUL 终止符，`strcmp` 会一路读到页尾、跨进未映射的下一页 ——
   `#PF`，`CR2 = 0x70000001000`（= `va + 0x1000`）。
3. panic 之后又因为 `panic_raw_banner()` 的串口忙等**无超时**（且依赖 `.rodata` 可读）
   而一个字都发不出来，串口只剩页表 dump。

已修（在分支里）：`strncmp` 有界比较、`strcmp` 指针区间检查（用户空间 + 高位窗口都放行）、
panic 串口超时。

**仍未定位**：为什么同一份源码两次构建的产物行为不同（1/3 vs 2/3）。已排除：
`exec_elf` 的 1.5 KiB 栈数组、`task_struct` 中间插字段、`make -j8`（`-j1` 同样出现）、
`get_cpu_count()` 早调用（改用 `idle_tasks[1]`）。剩余嫌疑是 KASLR 重定位
（`relocs=0x1d2` / `.bootstub` 搬移）与构建产物布局的交互。

## 4. 怎么继续

```bash
git checkout wip-m-series          # 回到成果分支
git checkout 1d851cd -- .          # 或：回到主线可用版本
```

建议顺序：
1. `grep -n "strcmp\|strcpy" kernel/selftest.c`，把所有对「用户页」的字符串操作改成
   有界版本（`strncmp`/`memcmp`）——这是已知会 #PF 的地方，可能还有同类；
2. 在 `#PF` 入口用**立即数**字符把 `CR2/RIP` 打到 COM1（不碰 `.rodata`），
   这样即使内存全坏也能拿到现场；
3. 对同一份 `kernel.elf` 连跑 10 次，区分「产物坏」与「运行偶发」；
   若确认产物坏，对比两次构建的 `objdump -d` 与 `.rela.dyn`，
   重点看 KASLR 重定位表与 `.bootstub` 的搬移。

## 5. 主线当前能力（回退版本）

- 300 项自检全过（`build/back2.log`），可正常启动、进 shell；
- **没有**本轮调度修复：每次系统调用仍损耗一个 timer tick
  （`getpid` ≈ 10 ms），M3 的用户态 10 万次需要约 50 分钟；
- 因此"用户态 10 万次 socketpair+close"这一条在主线**尚未达成**。

---

## 附：2026-11-14 17:20–18:20 的续查结果（仍然未达标）

在分支上又做了一轮，新增了 `#PF` 的**原始串口现场输出**
（`pf_raw_report()`：只用字符常量与局部变量，不碰 console 与 `.rodata`，
所以内存被破坏时也能打出 `CR2 / IP / ERR`）。随后得到的硬事实：

```
======== Selftest FAILED: 279 executed, 277 passed, 2 failed ========
  [FAIL] shm: write/read roundtrip
  [FAIL] swap: page-in restores content
```

1. **自检其实跑完了**，但比正常少 21 项（某段测试提前返回），且带 2 项真实失败。
2. `shm: write/read roundtrip` 失败 —— 同一次写入后读回不一致，
   与之前 `CR2 = va + 0x1000` 的页错误指向同一个方向：
   **当前 CR3 与 `current->cr3` 可能不一致**（写入落在 A 套页表，读回走 B 套）。
   这一点**尚未证实**——诊断代码还没跑到打印两个 CR3 的那一步。
3. 同一镜像连跑 3 次只过 1 次，崩点分散（M3 之后、M5 之后各一次）。

因此仍然**不合并**。主线保持 `1d851cd`（300/300，`build/back2.log`）。

下一步的第一件事应是把 2 与 3 分开：
在 `schedule()` 的切换路径之后加断言 `read_cr3() == current->cr3`，
一旦不等立刻用 `pf_raw_report()` 的通道打出两个值 —— 这能一次性确认
CR3 同步假设，也能解释为什么"同一份源码有时能跑完 300 项"。

---

## 附二：2026-11-14 18:20–02:15 的二分结论（仍未合并）

用内核自带的 `stress=N` 开关做了干净的三分：

| 配置 | 结果 |
|---|---|
| `stress=1`（跳过压力循环） | **3/3 稳定**，300 项全过 |
| `stress=10000` | 300 项全过 |
| `stress=100000`（默认） | **0/3 ~ 1/3**，崩点分散（M3 之后、甚至 M3 之前） |

**结论：不稳定的唯一诱因就是 M3 的 10 万次 `socketpair+close`（约 30 万次系统调用）。**
调度修复本身不是触发器 —— 它只是把这条循环从"要跑 50 分钟"提速到"几秒跑完"，
于是把一个原本跑不到底、因而从未暴露的既有缺陷逼到了台面上。
（主线 `1d851cd` 同一循环也是 100000 次并通过，但那是慢路径下的时序，
  两者的差别说明问题与时序/频率相关，而不是纯粹的算法错误。）

本轮同时落地并被单独验证的修复：
- `strcmp` 去掉 8 字节快路径（`memcmp==0` 而 `strcmp==1` 的实证）；
- `CFLAGS += -fno-builtin`（`-ffreestanding` 挡不住 GCC 替换内核字符串函数）；
- selftest 里对用户页的比较改为显式逐字节循环（`strcmp(字面量)` 会被常量折叠）；
- `test_swap()` 前移到压力测试之前（M3 之后 `swap_in` 会因内存不足失败）；
- 调度重键降频为 1/16（每次系统调用都做 erase+insert 曾让 30 万次树操作压垮测试）；
- M3 循环每 5000 轮打一条进度（崩溃时能指出停在第几轮）。

**仍然不达标**：`stress=100000` 下无法稳定 300/300。主线保持 `1d851cd`。
下一步应把 M3 的循环拆成"只创建不关闭""只关闭不创建""成对"三段分别压测，
定位是 `unix_socket_create` 还是 `unix_close` 在高频下失衡（现有诊断已足够：
`[PF] CR2/IP/ERR` 原始通道 + 每 5000 轮进度）。

---

## 6. 关闭记录（2026-11-15）：根因、修复与验证

### 6.1 先把现象复现出来

```
make clean && make -j1 && make iso
timeout 300 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
    -accel kvm -cpu max -serial file:build/r1.log -display none
```

接手后第一次启动就崩了，但**不是**前面写的"自检中途"，而是：

- M3 的 100000 轮**跑完了**：`[PASS] M3: 100000 AF_UNIX socketpair create/close cycles`；
- 崩点在**紧接着的 M5 pipe churn** 第 10000 轮之后（`....  pipe churn 10000/100000`）；
- 串口最后是 `panic_raw_banner()` 的 12 行 ` 0x...` 与 stack scan，**没有 panic 文本**。

用启动日志里的 `slide=` 把运行时地址换成链接地址后 `addr2line`：

```
[[EXCEPTION]] vec=0xd (#GP)  err=0x0  rip=0x2053e5f→vfs_close  cr2=0x7001016f000
[[STK]]      rsp+2 → 0x201e203 (fd_close 里 call vfs_close 的返回地址)
[[PANIC]]    caller → generic_exception_handler_c
```

`#GP` 且 `err=0` 只由**非规范地址**产生，而 `vfs_close()` 的第一条访存就是
`lock xadd %eax,0x1c(%rdi)`（`filp->refcount`）—— 即 `fd_close()` 从
`current->fd_table[]` 读出的 `struct file *` 本身就是垃圾。`#GP` 是最先倒下的骨牌，
真问题在别处：**已经有东西把内核内存写坏了**。

### 6.2 根因 1（主因）：页分配器把内核镜像最低 1 MiB 留在空闲链表里

`kernel/mem.c` 的 `phys_mem_init()` / `phys_mem_init_uefi()` 里都是：

```c
buddy_mark_reserved(rt_start / PAGE_SIZE,                        /* ← 字节地址当 PFN */
                    (rt_end + PAGE_SIZE - 1) / PAGE_SIZE);
```

`buddy_mark_reserved()` 的形参是 **PFN**，而 PFN 0 对应 `phys_mem_base = 1 MiB`
（`phys_to_pfn(pa) = (pa - phys_mem_base) / PAGE_SIZE`）。把字节地址直接除以页大小，
等于把整个预留窗口**整体上移 1 MiB**：物理 `[rt_start, rt_start + 1 MiB)` 没有被打上
`PAGE_FLAG_RESERVED`，随后"把可用页挂上空闲链表"的循环把它当成普通可用内存
（`buddy_mark_page_free`）。

这段窗口里正是 `.bootstub` 的早期页表（`entry.S` 建立的 `pml4/pdpt/pd`），而
`alloc_pages()` 是**清零**分配器：它在解锁之后 `memset(va, 0, PAGE_SIZE << order)`。
一次落入该窗口的分配就会把正在使用的页表抹成 0，CPU 立刻三重故障 ——
`-no-reboot` 下 QEMU 直接退出，**串口一个字节都不会再多**。这与观察到的一切一致：

| 观察 | 解释 |
|---|---|
| 崩溃位置分散（M5 中途、M3 之后、甚至启动 83%） | 哪段代码被清零取决于哪一次分配落入窗口 |
| 串口只剩页表/十六进制 dump，没有 panic 文本 | 三重故障不经过任何内核路径 |
| 同一源码两次构建行为不同；同一镜像 1/3 通过 | KASLR 每次启动换 slide，窗口位置随之变化 |
| `stress=16` 稳定、`stress=100000` 不稳定 | 分配次数越多，落入窗口的概率越高 |

**量化证据**：在预留窗口上加审计后测得 —— 修复前 `256 页 = 1 MiB` 全部可分配，
修复后 `0`。审计已改成常驻的 `buddy_verify_kernel_reserved()`，每次启动输出
`phys_mem: kernel image pfn A..B fully reserved`。

**修复**：两条初始化路径都改成
`buddy_mark_reserved(phys_to_pfn(rt_start), phys_to_pfn(rt_end) + 1)`；
并让 `alloc_pages()` 在返回前拒绝任何与 `[__kernel_start, __kernel_end)` 重叠的块
（记录 + `free_pages` + 返回 NULL），这类破坏从此不可能静默。

**诚实边界**：这是**机制上确定**的缺陷（1 MiB 镜像确实可被分配），与崩溃签名
（静默三重故障、位置随 slide 变化、与分配量正相关）逐条吻合；但把这一行改回缺陷
形态后再跑 15 次启动，并**没有**捕获到一次实际的"分配落在窗口内"事件
（`alloc_pages: refusing image overlap` 未触发）。所以"它是最可能的主因"是推断，
不是已被抓到的现场。真正被抓到的现场只有 §6.1 的那次 `#GP`。

### 6.3 根因 2：M5 每个 pipe 泄漏两个 inode

`pipe_create_internal()` 把 `rinode`/`winode` 用 `kmalloc` 分配后 `memset` 清零，
既没有设 `heap_allocated`，也把 `refcount` 留在 0。于是 `vfs_close()` →
`vfs_iput()` → `inode_release()` 走的是"没有 release 回调的嵌入 inode"分支：
**既不释放、也只按 DEBUG 级别打一行日志**。每个 pipe 泄漏两个 `struct inode`，
M5 的 10 万轮共 20 万个。

**修复**：pipe 的两个 `file_ops` 表提供 `release_inode`（VFS 优先调用它、之后自己
不再做任何事，因此 inode 里指向字面量的 `->name` 不会被 `kfree`），创建引用按
inode 引用协议置 1。

**量化证据**：修复后在 M3/M5 两条 10 万轮循环的每个 2 万轮检查点打印内存统计，
四个检查点的 `free` 完全相同（`209452 KiB`），即**没有任何泄漏**。

### 6.4 另外两处（不修则验收无法进行）

- **`WERROR=1` 编译失败**：`kernel/sched.h` 的块注释里写了 `arch/x86_64/*.S`，
  其中的 `/*` 触发 `-Wcomment`；而 `scripts/verify_m*.sh` 全部用 `make -j1
  WERROR=1` 构建，等于整条回归链在第一步就失败。已改写措辞。
- **M4 验收口径**：`userspace/mstress.c` 把 **任何** 负的 `FUTEX_WAIT` 返回都记成
  "timeout fallback"，而内核在"重读 uaddr 时值已变"时返回 `-EAGAIN`——这是协议
  **设计上**的正确路径（说明唤醒方在入队前就完成了）。现在只统计 `-ETIMEDOUT`，
  并把 `eagain=` 单独打印，判据仍是"没有丢唤醒"，但不再依赖返回的是哪一种。
  连续 12 次运行：`0 timeout fallbacks, eagain=0, peer_done=1, turn=40000`。

### 6.4b 根因 3（本分支引入的回归）：调度修复让 `yield()` 变成空操作

`ee0a889` 的单核优化在 `schedule()` 里加了一个捷径：如果就绪树里最小的是
current 自己（`next == NULL`），就不再让出 CPU，而是给 current 记 vruntime 后直接
返回。问题是这条捷径对**从 `yield()` 进来的** `schedule()` 也生效。

单核、其它任务都阻塞时，`yield()` 唯一能让出的对象就是 idle；捷径一跳过，
`yield()` 就变成空操作。而 **idle 循环是唯一调用 `console_poll_serial()`、
`net_poll()`、`hid_poll()/xhci_poll()`、`drm_input_poll()()` 的地方**（
`kernel/main.c` 末尾那个 `while (1)`）：任务只要在一个 `yield()` 循环里等东西
（登录提示就是这么等的），idle 再也跑不到，**串口键盘输入从此没人读**。

现象与证据：系统正常启动、串口打出 `Username: `，然后**一个字节都不再有反应**
（不回显、不报错）。`scripts/interactive_shell_test.py` 打不进去 "guest"，
于是 `scripts/verify_m1_m5.sh` 的用户态那半段与 `scripts/verify_m6_fat32.sh`
的 `bigwrite /BIG.BIN 200` 全部报 "no prompt after …"、0 字节返回。

**修复**：用 per-CPU 的 `sched_yield_pending` 标记"这次 `schedule()` 来自
`yield()`"，捷径在这种情况下跳过，走原来的路径（可以选 `local_idle`）。
抢占检查点（`check_resched()`）仍然享受这条捷径，所以 10 ms → 70 ns 的收益不受影响。

**验证**：同一条命令修复前超时等不到提示符；修复后

```
python3 scripts/interactive_shell_test.py --accel kvm --cmd "ls /"
-> guest 登录成功、ls / 列出 ramfs、提示符 "guest@aurora:/$" 回来、rc=0
```

### 6.5 最终验证（2026-11-15，合并后主线）

构建（与 §5 完全一致，另加 `WERROR=1` 因为回归脚本就是这么构建的）：

```
cd /mnt/d/自制操作系统 && git checkout main
make clean && make -j1 WERROR=1 && make iso
```

验收（同一份 `os.iso` 连跑 5 次，`-serial file:` 写文件，不用交互通道）：

```
for i in 1 2 3 4 5; do
  timeout 300 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
      -accel kvm -cpu max -serial file:build/acc$i.log -display none
  grep -a "All Tests Passed (300 executed, 300 recorded, 0 failed)" build/acc$i.log
done
```

结果：**5/5**。每次日志里都有

```
======== All Tests Passed (300 executed, 300 recorded, 0 failed) ========
[PASS] M3: 100000 AF_UNIX socketpair create/close cycles
[PASS] M5: 100000 pipe create/destroy cycles
phys_mem: kernel image pfn A..B fully reserved
```

且 `[FAIL]` / `PANIC` / `Selftest FAILED` 计数均为 0；5 次启动拿到了 5 个不同的
KASLR slide（窗口分别落在 pfn 32000/35072/17664/20736/42752 起），每次都完全预留。

用户态与性能侧（`make iso MTEST=<mode>` 各自构建）：

```
MTEST=unix : MSTRESS: unix OK (100000/100000 socketpair+close cycles, dgram)
MTEST=futex: MSTRESS: futex-threads OK (20000 round-trips, 0 timeout fallbacks,
             eagain=0, peer_done=1, turn=40000)          —— 连续 12 次均 OK
MTEST=bench: MSTRESS: bench getpid: 406 cycles/op          —— 修复前 32,045,016
```

回归：`scripts/verify_m1_m5.sh`、`verify_m6_fat32.sh`、`verify_m7_block.sh`、
`verify_m8_fb24.sh`、`verify_m9_rt_4g.sh`、`verify_m10_ci.sh` 六条脚本的结果见
§6.6（逐个跑过，未改参数）。

### 6.6 回归脚本结果

| 脚本 | 结果 | 说明 |
|---|---|---|
| `verify_m1_m5.sh` | 内核层 **PASS（13/13 断言 + 300 项自检）**；用户态段 **FAIL** | `mstress all 500 10.0.2.2:5555` 能建立 3/3 TCP 连接，但 `write()` 立刻返回 `ECONNRESET`（`MSTRESS: FAIL write (0, -1) errno=104`），`MSTRESS: epoll` 判失败。这就是 `docs/evidence/M-SERIES.md` 与 `LIMITATIONS.md` 里早已记为**未修**的 M1 TCP 写路径缺陷，本轮不在 M3/M4 收尾范围，未改动 TCP。 |
| `verify_m6_fat32.sh` | **PASS** | 200 MiB 写入 → 断电 → 宿主 fsck → 重启后 guest 全量读回一致。注意：这一段在 §6.4b 的 `yield()` 修复之前是**不可能**通过的（卡在 shell 收不到输入）。 |
| `verify_m7_block.sh` | **PASS** | virtio-blk 与 NVMe 写/读回，两者重启后数据仍在 |
| `verify_m8_fb24.sh` | **PASS** | 24bpp 真实扫描输出 + 截图 `docs/evidence/M8-24bpp-console.png` |
| `verify_m9_rt_4g.sh` | **PASS** | `-m 4G` 下运行时服务可用，自检全过 |
| `verify_m10_ci.sh` | **PASS** | 连跑 10 次全绿 |

结论：**6 条里 5 条全绿**；`verify_m1_m5.sh` 的失败点在它自己的用户态 TCP 段，
与 M3/M4/内存/pipe 的任何断言无关 —— 同一条脚本里 13 条内核断言全部 PASS，
包括 `[PASS] M3: 100000 AF_UNIX socketpair create/close cycles` 与
`[PASS] M5: 100000 pipe create/destroy cycles`。

补充说明：这条脚本的用户态段依赖交互串口通道。§6.4b 的 `yield()` 修复之前它
连登录都收不到按键，失败形态是"0 字节返回"；修复之后通道正常，剩下的失败
才是上面那条真实的 M1 TCP 缺陷。也就是说：**先排掉工具链假失败，剩下的失败
才是真失败**。


### 6.7 最终重建后的复验（含 §6.4b 的 `yield()` 修复）

§6.4b 改动了 `kernel/sched.c`，所以整个验收在**最后一次重建**上又跑了一遍：

```
make clean && make -j1 WERROR=1 && make iso      # BUILD OK
md5sum os.iso  -> 39b02c6dc6c64db43459b67aa5182a11
5x: timeout 300 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic \
        -no-reboot -accel kvm -cpu max -serial file:accN.log -display none
-> 5/5 "All Tests Passed (300 executed, 300 recorded, 0 failed)"
```

同一份 ISO（`39b02c6…`）连跑 5 次全部通过，每次都有
`[PASS] M3: 100000 …`、`[PASS] M5: 100000 …` 与
`phys_mem: kernel image pfn …  fully reserved`，`[FAIL]/PANIC/Selftest FAILED` 为 0。

用户态与性能（`MTEST=<mode>` 各自构建，均在 `yield()` 修复之后）：

```
MTEST=unix : MSTRESS: unix OK (100000/100000 socketpair+close cycles, dgram)
MTEST=futex: MSTRESS: futex-threads OK (20000 round-trips, 0 timeout fallbacks,
             eagain=0, peer_done=1, turn=40000)    —— 空闲机器 5/5、修复前 12/12
MTEST=bench: MSTRESS: bench getpid: 240 cycles/op   —— 修复前 32,045,016
```

---

## 7. 后续待办（2026-11-15 收尾时仍未完成的部分）

1. ~~**`scripts/verify_m1_m5.sh` 的用户态 TCP 段**~~ —— **已修复（2026-11-21）**。
   根因不是 TCP 发不出去，而是 `connect()` 在 SYN 排队后就返回成功（详见
   `docs/evidence/WIP-M-SERIES-REPORT.md` 的 §8 与 CHANGELOG 的对应条目）。
   现在该脚本 **RESULT: PASS（kernel + user space）**。
2. **`make doc-check` 未跑** —— 本轮改了 `CHANGELOG.md` 与 `M-SERIES.md` 的正文
   （含数字），建议在干净树上跑一次
   `make doc-check && bash scripts/audit_changelog.sh`。
3. **v4.9.0 只是"未发布（目标 v4.9.0）"条目** —— 没有打 tag，也没动
   `kernel/include/version.h`（仍是 4.8.0）。若要正式发布，需同时改
   `version.h`、README 版本徽章与 CHANGELOG 标题，再跑 `audit_changelog.sh`。
4. **`futex-threads` 的偶发超时**：空闲机器 17/18 次为 0 timeout；唯一一次
   `3/20000` 出现在刚跑完 16 路构建之后，最可能是宿主调度延迟超过 200 ms 的
   deadline，而不是丢唤醒（那一次 `eagain=0`，说明不是良性的值竞态）。若要彻底
   排除，可把等待改成"超时后先重读值再计数"，或把 200 ms 放宽。
5. **L8 完整 pthread 语义**：已做到"自研 pthread 层 + join/TLS 接口/取消/互斥量"
   （`scripts/verify_l8_pthread.sh` 全绿），仍未完成 `__thread`/`%fs` 编译期 TLS、
   `CLONE_FILES` 真共享、线程组信号投递、异步取消 —— 见 `docs/evidence/L8-pthread.md`。
6. 按交接要求**保持未做**：M8 的 16bpp 端到端（GRUB/QEMU 始终回落 24bpp）。

---

## 8. 续作（2026-11-21）：M1 TCP 写失败与 L8 线程层

### 8.1 `verify_m1_m5.sh` 用户态段：`connect()` 在手握完成前就返回成功

§7 里那条"唯一未绿的回归脚本"已经修掉了。定位过程（三步，全部有证据）：

1. **抓包**：用 QEMU 自己的 `-object filter-dump,id=f1,netdev=net0,file=tcp.pcap`
   记录 guest 的全部报文（容器里没有 tcpdump/tshark，也不需要 root）。
   解析后看到：SYN、SYN-ACK、最终 ACK **都在线上**，但**没有任何数据段**，
   也没有任何 RST —— 也就是说 `ECONNRESET` 不是对端发来的。
2. **内核打点**：在 `tcp_send()` 入口打印 `state / peer_window / seq / snd_una`，
   得到 `id=6 st=2 (SYN_SENT) pw=0`；而同一次启动里 HTTP 测试的 socket 是
   `st=4 (ESTABLISHED) pw=65535`。再在 `tcp_input()` 的 SYN-ACK 分支打点，日志
   顺序说明一切：**三次 `write()` 全部发生在 SYN-ACK 被处理之前**。
3. **结论**：`tcp_connect()` 只把 SYN 排进队列就返回，`sys_connect()` 随即返回 0。
   "连上就写"的客户端必然在 SYN_SENT 上撞到 `-EAGAIN`；而 `sys_write` 又把
   `tcp_send()` 的**所有**失败都改写成 `ECONNRESET`，于是"可重试"看起来像
   "连接被重置"。

**修复**（`kernel/syscall.c`）：
- `sys_write` 对 TCP 如实返回 `tcp_send()` 的错误（EAGAIN 就是 EAGAIN）；
- `sys_connect` 等握手完成：有界 deadline（约 5 s）+ 迭代上限，等待期间
  `net_poll()` 驱动收包、`yield()` 让出 CPU；被拒 → `ECONNREFUSED`，超时 →
  `ETIMEDOUT`。本栈没有异步 connect，阻塞语义就是它应该实现的契约。

**验证**：
```
mstress epoll 0 10.0.2.2 5555
  mstress: M1 echo on fd 3: 'm1-0' (以及 4、5)
  MSTRESS: epoll OK (echoed=3/3, epoll_wait calls=1, timeouts=0)
  MSTRESS: ALL OK
scripts/verify_m1_m5.sh -> RESULT: PASS (M1..M5, kernel + user space)
```

### 8.2 L8：自研 pthread 层

新增 `userspace/pthread.c` + `pthread.h`（create/join/detach/exit/self、
futex 互斥量、线程私有数据、延迟取消）、`userspace/pthread_test.c` 与
`scripts/verify_l8_pthread.sh`；内核补齐 `clone` 的
`CLONE_PARENT_SETTID/CHILD_SETTID/CHILD_CLEARTID/SETTLS`，并把进程级拆除限定在
非线程任务上。**仍未完成** `__thread`/`%fs` 编译期 TLS、`CLONE_FILES` 真共享、
线程组信号投递、异步取消 —— 原因与改造路径见 `docs/evidence/L8-pthread.md`。
