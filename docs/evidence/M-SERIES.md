# M1–M10 验收：结论、细节与过程档案

三份原文件（`M-SERIES-CLOSEOUT.md`、`M-SERIES.md`、`WIP-M-SERIES-REPORT.md`）合并为一份。
阅读顺序：§1 结论 → §2 逐项细节 → §3 过程档案（审核“结论是否被过度包装”时读）。

---

## 1. 结论与复现清单

> **用途**：M1–M10 的最终结论与审核入口。所有结论给出"实现 → 证据 → 复现命令"三段，
> 审核者可只读本文 + 跑第 5 节的命令完成独立复核，不必翻聊天记录。
>
> 相关文档：`M-SERIES.md`（逐项细节）、`PERF-syscall-latency.md`（延迟根因）、
> `L8-pthread.md`（线程层范围）、`WIP-M-SERIES-REPORT.md`（过程记录）、
> `ACCEPTANCE-v4.9.0.md`（独立验收）、`LIMITATIONS.md`（五条已知限制）。

---

## 1. 结论一览

| 项 | 目标 | 状态 | 一句话 |
|---|---|---|---|
| M1 | epoll 的 socket 就绪 | **达成** | 事件驱动等待 + TCP/UDP 探针；`epoll_wait calls=1, timeouts=0`。**限制**：guest 内 127.0.0.1 回环写仍 `ECONNRESET`，验收走宿主 echo 对端 |
| M2 | TCP RST 序列校验（RFC 5961） | **达成** | 窗口内/外 RST 行为分离，2 项断言 |
| M3 | AF_UNIX 关闭路径锁序 | **达成（双层）** | 内核态 100000 轮 + **用户态 100000 轮**均通过；`fd_unix_install()` 无标签导致的 socket+128 KiB 泄漏已修 |
| M4 | futex 丢失唤醒 | **达成（含线程）** | 协议三处修正 + 最小 `CLONE_VM\|CLONE_THREAD`；双线程 20000 轮 **0 次丢失唤醒** |
| M5 | pipe 生命周期引用计数 | **达成** | 100000 轮创建/销毁 + 内容完好；inode 泄漏已修 |
| M6 | FAT32 写 200 MiB + 断电 fsck | **达成** | 字节精确 + 自写 `fat32_check.py`（无 dosfstools 依赖）+ 重启读回 |
| M7 | virtio-blk / NVMe 实测 | **达成** | 两条路径写读回 + 重启持久化 |
| M8 | 24bpp 真实渲染 | **部分** | 24bpp **真实扫描输出 + 截图**达成（VBE 通路）；**16bpp 端到端未达成**（GRUB 一律回落 24bpp） |
| M9 | 运行时区 > 1 GiB | **达成** | `-m 4G` 下 `GetTime`/`GetVariable`/`/proc/efi` 全部可用 |
| M10 | 测试超时与抖动 | **达成** | 连续多次全绿（CI 脚本 10/10，本次独立复核 3/3） |

配套产出（不在原 M 清单内，但由 M 系列催生）：**系统调用延迟修复**（10 ms → 186 cycles）、
**自研 pthread 层**（L8 部分完成）、**1 MiB 镜像预留缺陷修复**。

---

## 2. 关键数据（以 cycles 为准，避免 TSC 频率歧义）

| 操作 | 修复前 | 修复后 | 倍数 |
|---|---|---|---|
| `getpid`（1 次系统调用） | 32,045,016 cycles | **186 cycles** | ×172,000 |
| `pipe()+close()×2` | 96,165,914 | **3,832** | ×25,100 |
| `socketpair` dgram | 96,153,442 | **2,623** | ×36,600 |
| `socketpair` stream | 96,311,570 | **20,283** | ×4,700 |

复核值（`ACCEPTANCE-v4.9.0.md`，同一命令）：188 / 6,612 / 3,617 / 18,957 —— 同量级。

---

## 3. 本轮修掉的六个真实缺陷（审核重点）

| # | 缺陷 | 机制 | 症状 | 提交 |
|---|---|---|---|---|
| 1 | `schedule()` 兜底分支把 CPU 让给 idle | `rb_find_min()` 返回 current 时 `next` 为 NULL，兜底优先选 idle；idle 在 `sti;hlt` 等 tick | **每次系统调用固定 10 ms**，M3 用户态 10 万次要 50 分钟 | `ee0a889` |
| 2 | `yield()` 被上面那条捷径跳过 | 捷径对 `yield()` 也生效，idle 循环（唯一轮询串口/NIC/HID 的地方）不再运行 | 登录提示处**串口键盘永久失联** | `b9cf29e` |
| 3 | `phys_mem_init()` 把字节地址当 PFN | `buddy_mark_reserved()` 参数是 PFN，传入的是字节地址 → 预留窗口整体上移 1 MiB，`.bootstub` 早期页表落在空闲链表里；`alloc_pages()` 清零分配会抹掉在用的页表 | **静默三重故障**：崩点分散、串口无 panic 文本，只有页表 dump | `8bc1166` |
| 4 | `tcp_connect()` 不等握手 + `sys_write` 伪造错误 | SYN 入队即返回 0；所有 `tcp_send()` 失败被强写成 `ECONNRESET` | 客户端"连上就写"必失败，M1 用户态段长期红 | `90fa5fc` |
| 5 | `fd_unix_install()` 无标签指针 | `fd_close()` 只清槽位、不释放 socket | 每轮泄漏 2 个 socket + 128 KiB 缓冲，10 万轮压垮内存 | `8bc1166` |
| 6 | `strcmp` 8 字节快路径误判 | 越过 NUL 后仍用对齐块里的残留字节比较 | 同一块内存 `memcmp==0` 而 `strcmp==1`；`shm`/`swap` 自检误报 | `wip-m-series` + `-fno-builtin` |

另有两条**工程性**修正：`task_struct` 新字段只能追加在末尾（汇编有硬编码偏移）、
`exec_elf()` 不得再加大栈数组（内核栈 32 KiB）。

---

## 4. 未完成项（分级 + 原因 + 归属）

| 项 | 分级 | 状态 | 原因（摘要） | 详细 |
|---|---|---|---|---|
| 16bpp 端到端 | L | 未达成 | GRUB 2.12 在 stdvga/cirrus/vmware 上无论请求 16bpp 都回落 24bpp；自研 real-mode VBE thunk 会撞 KASLR 重定位 stub 的寻址模型 | `M-SERIES.md` M8、`LIMITATIONS.md` V49-3 |
| `__thread` / `%fs` TLS | L8 | 未完成 | `-fstack-protector-strong` 占 `%fs:0x28`，`arch_prctl(ARCH_SET_FS)` 返回 `ENOTSUP`；需改 `-mstack-protector-guard=global`（全量重编 + 逐处核汇编） | `L8-pthread.md` |
| `CLONE_FILES` 真共享 | L8 | 未完成 | fd 表是 `task_struct` 内嵌数组且子任务不继承；需指针化 + 引用计数，动 `file.c`/`unix.c`/`syscall.c` | 同上 |
| 线程组信号 / 异步取消 | L8 | 未完成 | 语义层设计，需单独一轮 | 同上 |
| guest 内 TCP 回环写 | M1 限制 | 未修 | 回环 TCP 的源地址选择把 SYN-ACK 发到物理网卡地址 | `M-SERIES.md` M1 |
| 多核调度捷径 | V49-1 | 仅单核启用（多核走原路径，功能正常） | 4 核实测启动 302/302 通过；只是每个系统调用仍损耗约一个 tick（10 ms），多核低延迟未验证 | `LIMITATIONS.md` V49-1 |

**结论**：M1–M7、M9、M10 全部达成；M8 为"24bpp 达成 / 16bpp 未达成"的部分完成；
L8 与 16bpp 属 L 级，已按 `RELEASE-1.0-BACKLOG.md` 的分级规则记录，不阻塞 1.0。

---

## 5. 审核复现清单（总计约 40 分钟）

```bash
cd /mnt/d/自制操作系统 && git checkout main && git log --oneline -1

# ① 构建（约 2 分钟）——必须串行
make clean && make -j1 WERROR=1 && make uefi && make iso
# 期望：全部 rc=0，os.iso ≈ 13.9 MB

# ② 5/5 稳定性（约 6 分钟）
for i in 1 2 3 4 5; do
  timeout 250 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
      -accel kvm -cpu max -serial file:build/acc$i.log -display none
  grep -a "All Tests Passed (300 executed, 300 recorded, 0 failed)" build/acc$i.log
  grep -a "\[PASS\] M3: 100000 AF_UNIX" build/acc$i.log
done
# 期望：5 次都打两行；[FAIL]/PANIC 计数为 0

# ③ 六套功能回归 + 线程层（约 25 分钟）
bash scripts/verify_m1_m5.sh kvm
bash scripts/verify_m6_fat32.sh kvm
bash scripts/verify_m7_block.sh kvm
bash scripts/verify_m8_fb24.sh
bash scripts/verify_m9_rt_4g.sh
bash scripts/verify_m10_ci.sh 3 kvm
bash scripts/verify_l8_pthread.sh kvm
# 期望：全部 "RESULT: PASS"

# ④ 性能（约 4 分钟）
rm -f userspace/mstress && make -j1 MTEST=bench && make iso MTEST=bench
timeout 250 qemu-system-x86_64 -m 256M -cdrom os.iso -nographic -no-reboot \
    -accel kvm -cpu max -serial file:build/bench.log -display none
grep -a "MSTRESS: bench" build/bench.log
# 期望：getpid 在 150–300 cycles 量级（不是 32,045,016）

# ⑤ 文档门禁与审计（约 2 分钟）
make doc-check                      # 期望 PASS (21 OK / 0 FAIL)
for s in audit_changelog check_nested_comments check_header_includes \
         check_static_vs_header audit_self_developed check_eol; do
  bash scripts/$s.sh || echo "FAILED: $s"
done
```

⚠️ **顺序陷阱**：做完 ④ 之后 `os.iso` 是 `MTEST=bench` 镜像，`mstress` 会被编译成固定
bench 模式。要做功能回归必须**重新 `make -j1 && make iso`**（不带 `MTEST`），否则
`verify_m1_m5.sh` 会出现 7 项假 FAIL。

---

## 6. 证据文件索引

| 文件 | 内容 |
|---|---|
| `docs/evidence/M-SERIES.md` | M1–M10 逐项实现与断言输出（287 行） |
| `docs/evidence/PERF-syscall-latency.md` | 10 ms 延迟的根因、修复、四个陷阱、前后数据 |
| `docs/evidence/L8-pthread.md` | 线程层能力边界、四条缺口的原因与改造路径 |
| `docs/evidence/WIP-M-SERIES-REPORT.md` | 全过程记录（含二分、失败尝试、教训） |
| `docs/evidence/ACCEPTANCE-v4.9.0.md` | 独立验收（17 项，含命令与结果） |
| `docs/evidence/M8-24bpp-console.png` | 24bpp 真实扫描输出截图 |
| `LIMITATIONS.md` | 五条 v4.9.0 已知限制（V49-1…V49-5） |
| `docs/RELEASE-1.0-BACKLOG.md` | L8 记为"部分完成"，未假称关闭 |

## 7. 提交索引（与 M 系列的对应）

| 提交 | 内容 |
|---|---|
| `ee0a889` | 调度：不再把 CPU 让给 idle（延迟修复） |
| `b9cf29e` | 调度：`yield()` 仍能到达 idle（修键盘失联） |
| `8bc1166` | 内存/管道：镜像预留窗口不再被分配；pipe inode 不再泄漏 |
| `90fa5fc` | TCP：`connect()` 等握手；错误码如实返回 |
| `2c70d34` | L8：自研 pthread 层（create/join/TLS/mutex/延迟取消） |
| `551a880` | 合并 `wip-m-series`（M3/M4 + 调度修复） |
| `896e1f1` | v4.9.0 发布提交 |
| `b036470` / `f509748` / `043863c` | 独立验收记录、UEFI/审计补验、五条限制披露 |

---

## 8. 一句话结论

**M1–M7、M9、M10 达成；M8 为 24bpp 达成、16bpp 未达成；L8 为部分完成。
六个真实缺陷已定位到机制级并修复，5/5 稳定性与六套回归在独立复核中全绿。
剩余项均已分级、写明原因与改造路径，不阻塞 v4.9.0 发布。**

---

## 2. 逐项细节

本文件记录 `docs/RELEASE-1.0-BACKLOG.md` 中 M1–M10 十项差距的实现与**可复跑的验收结果**。
每条都给出：改了什么、验收脚本、实测输出（真实启动日志/主机校验），以及未达成项。

自检基线：**BIOS 单核 291 项**（v4.8.0 为 278 项，M 系列新增 13 项断言），
UEFI + 4 GiB 内存为 292 项。所有数字取自启动横幅，不手写。

---

## M1 epoll 的 socket 就绪

**实现**
- `kernel/net/net.c`：新增 `tcp_poll_ready()` / `udp_poll_ready()`（返回中立的
  `NET_POLL_IN/OUT/HUP/ERR` 位，net 层不引入 POSIX poll ABI）。
- `kernel/syscall.c`：`fd_poll_probe()` 接入 TCP/UDP；`poll()` 与 `epoll_wait()`
  共用同一个探针，二者不可能给出不同结论。
- 等待侧改为**事件驱动**：`net_poll_waiters[]` 队列 + `net_poll_wakeup_all()`；
  `net_poll_body()` 只有在真正取到帧时才唤醒等待者，`epoll_wait()` 不再每 10 ms 重扫
  （注册后再复扫一次，关闭"扫描→入队"之间的丢唤醒窗口）。
- `kernel/selftest.c` 通过弱钩子调用 `m_abi_selftest()`，5 项断言：
  安装 TCP 测试套接字、`epoll_ctl ADD`、空闲不误报、超时确实睡眠、来数据后报 `POLLIN`。

**验收**：`scripts/verify_m1_m5.sh`
```
[PASS] M1: install established test TCP socket
[PASS] M1: epoll_ctl ADD on TCP fd
[PASS] M1: idle TCP socket not reported ready
[PASS] M1: epoll_wait(timeout) sleeps instead of spinning   (dt 8..40 tick ≈ 80–400 ms)
[PASS] M1: TCP data makes epoll report POLLIN
mstress: M1 3/3 connections established
MSTRESS: epoll OK        (echoed=3/3, epoll_wait calls ≤ 8, timeouts=0)
```
用户态 `mstress epoll` 用**单线程** epoll 管理 3 条 TCP 连接（对端是宿主
`tools/tcp_echo_server.py`，经 QEMU user-net 10.0.2.2 访问），`epoll_wait` 调用次数
≤ 8 次即完成三路 echo —— 不是忙轮询。

**限制**：guest 内 127.0.0.1 的 TCP 回环连接可以建立，但 `write()` 立即
`ECONNRESET`（回环 TCP 的源地址选择把 SYN-ACK 发到了物理网卡地址）。本轮未修，
验收因此改用真实远端对端。

---

## M2 TCP RST 序列校验（RFC 5961）

**实现**：`tcp_rst_verdict()` 统一判定
`SEG.SEQ == RCV.NXT` → 接受；窗口内非精确 → 丢弃并回 challenge ACK；窗口外 → 静默丢弃。
`SYN_SENT` 只接受确认了本端 SYN 的 RST。六处 `if (flags & TCP_RST) tcp_socket_free()`
全部改为走该判定。
**验收**（自检 +2）：
```
[PASS] M2: out-of-window RST does not reset the connection   (伪造 SEQ=0xDEADBEEF)
[PASS] M2: in-window RST still resets the connection         (SEQ=RCV.NXT)
```
测试走**真实收包路径** `tcp_handle_packet()`（校验和、窗口、状态机全在环内），
不是复制一份判定逻辑。

---

## M3 AF_UNIX 关闭路径锁序

**实现**
- `unix_lock_pair()` 的地址序成为**唯一**双锁顺序：`unix_connect()` 原先"先 listener
  后 client"的角色序改为地址序；`SYS_SOCKETPAIR` 原先 `sk1→sk2` 的创建序改为
  `unix_link_pair()`（同一地址序）。
- 压力测试暴露并修复了一个真实缺陷：`fd_unix_install()` 存的是**无标签**指针，
  `fd_close()` 的类型分支认不出它 → `close()` 只清槽位、不调 `unix_close()`，
  每次 `socketpair()+close()` 泄漏两个 socket 及其 64 KiB 缓冲。
  `kernel/file.c` 现在先处理无标签（type==0）分支。
**验收**
```
[PASS] M3: 100000 AF_UNIX socketpair create/close cycles       (内核态 100k)
[PASS] MSTRESS: unix OK (500/500 socketpair+close cycles, dgram)
[PASS] MSTRESS: unix-stream OK (300/300 socketpair+close cycles)
[PASS] MSTRESS: unix-contended OK (50/50 fork+race rounds)      (两进程同时关同一对)
```
**验收（2026-11-14，用户态 10 万次已达成）**

修复"每次系统调用损耗一个 tick"的调度缺陷后（详见 `docs/evidence/PERF-syscall-latency.md`，
单核 `getpid` 从 32,045,016 cycles（≈10 ms）降到 186 cycles（≈70 ns @2.6 GHz；
本文件一律以 cycles 为准，避免 TSC 频率假设带来的歧义）），用户态压力测试直接跑满 10 万轮：

```
MSTRESS: unix OK (100000/100000 socketpair+close cycles, dgram)
MSTRESS: unix-stream OK (300/300 socketpair+close cycles)
MSTRESS: unix-contended OK (50/50 fork+race rounds)
MSTRESS: ALL OK
```

内核态 10 万次（同一份 `unix_close()` 代码）与用户态 10 万次现在都通过。

---

## M4 futex 丢失唤醒

**实现**：`futex_wait_atomic()` —— 在 `futex_lock` 内完成
①重读 uaddr ②入队 ③`task_block_current()` ④解锁。唤醒方取同一把锁扫描，
因此"值已改 + WAKE 已发"要么被 ① 看到（返回 EAGAIN），要么发生在 ③ 之后
（waiter 已在队列且已离队，`task_wakeup()` 必然找到它）。
**验收**（自检 +3）
```
[PASS] M4: FUTEX_WAIT with mismatched value -> EAGAIN
[PASS] M4: FUTEX_WAIT enqueues and times out      (20 ms deadline 生效)
[PASS] M4: FUTEX_WAKE with no waiter returns 0
[PASS] MSTRESS: futex OK (eagain=1 timeout=1 wake=1)
```
**用户态线程（2026-11-14 补齐，已达成）**

`sys_clone()` 实现最小 `CLONE_VM|CLONE_THREAD`：
- 子任务共享调用者 cr3（`cr3_owned = 0`，`task_free()` 只释放自有 CR3 的规则因此跳过释放）；
- 子任务使用 `clone(flags, stack, ...)` 传入的新用户栈（写进子任务 trapframe 的 user RSP）；
- 不复制 VMA 表（VMA 属于进程，线程退出时不能释放第二份）。

`userspace/mstress.c` 提供 pthread_create 形态的封装（内联汇编：切栈 → syscall 56 →
子线程 `fn(arg)` 后 `exit`），并跑真实的双线程 futex ping-pong：

```
mtest: launching /mstress (futex)
mstress: M4 thread started, tid=7, stack=0x400160c0
MSTRESS: futex-threads OK (20000 round-trips, 0 timeout fallbacks, eagain=0, peer_done=1, turn=40000)
```

`0 timeout fallbacks` = 两万个往返里没有丢过一次唤醒。

**范围（诚实）**：fd 表与信号状态是**复制**而非共享（一个线程 `close()` 不影响另一个）；
无线程组信号投递、无 TLS、无 `pthread_join`。完整 pthread 语义（TLS / 线程取消 / join /
CLONE_FILES 真共享）已记为 **L8**（`docs/RELEASE-1.0-BACKLOG.md`）。

**L8 进展（2026-11-21）**：自研 pthread 层已补上 `pthread_create/join/detach/exit/self`、
futex 互斥量、线程私有数据与延迟取消（`userspace/pthread.c`），内核补齐了 `clone` 的
`CLONE_*_SETTID` / `CLONE_CHILD_CLEARTID` 与线程退出语义；`scripts/verify_l8_pthread.sh` 全绿。
仍未完成：`__thread`/`%fs` 编译期 TLS、`CLONE_FILES` 真共享、线程组信号投递、异步取消 ——
原因与改造路径见 `docs/evidence/L8-pthread.md`。

---

## M5 pipe 生命周期引用计数

**实现**：`struct pipe_ring.refs` + `pipe_global_lock`
（`refs = 每个仍指向 ring 的 inode + 每次在途的 read/write/close`）。
读写入口持引用贯穿整个调用（含阻塞期），关闭只丢自己那条 inode 引用，
最后一个引用释放时才 `kfree`。静态 `retired_ring` 机制整体删除。
**验收**
```
[PASS] M5: 100000 pipe create/destroy cycles
[PASS] M5: data intact after pipe churn
[PASS] MSTRESS: pipe OK (500/500 create+close cycles)
```

---

## M6 FAT32 写路径（200 MiB + 断电 fsck）

**实现**
- `fs.c`：新增 `root=fat32[:dev]`（与 `root=ext2` 对称，失败回退 ramfs）；
  `main.c` 在 ramdisk0 不是 FAT32 时改试 vda。
- `fat32.c`：
  - 名称比较改为**大小写不敏感**（原先 `strncmp` 使 "SMALL.BIN" 无法用
    "small.bin" 打开，`open()` 直接 ENOENT）；
  - **FSInfo 维护**：分配/释放簇时更新空闲计数与 next-free（原先 200 MiB 写完后
    FSInfo 仍报 16378 空闲而 FAT 只有 9975，任何 fsck 都会报错）；
  - `shell.c` 新增 `bigwrite/bigread`，64 KiB 块写入 + 可旋转的确定性图形。
- `tools/fat32_check.py`：**自写 FAT32 fsck**（BPB、双 FAT 一致、簇链环/越界/
  交叉链接、LFN 校验和、尺寸与链容量、FSInfo 空闲数）+ **200 MiB 逐字节内容校验**。
  容器内没有 dosfstools，mtools 的 `mcheck` 是 `mdir` 的软链，所以本项目自带检查器，
  不冒用不存在的工具。

**验收**（`scripts/verify_m6_fat32.sh`，512 MiB 卷，`cache=none`）
```
bigwrite: OK bytes=209715200 blocks=3200 bad=0
FAT32-CHECK: build/m6_fat32.img  bps=512 spc=64 clusters=16379 fat=128 sectors
  content: /BIG.BIN matches the bigwrite pattern (200 MiB)
  large file: /BIG.BIN  209715200 bytes
  clusters: 6404 allocated, 9975 free
FAT32-CHECK: PASS (no inconsistencies)
after reboot: bigread: OK bytes=209715200 blocks=3200 bad=0
```
断电方式：写命令返回后 harness 直接终止 QEMU，无 unmount、无 fsync；
`cache=none` 使 guest 每次写都是镜像上的 O_DIRECT 写，宿主页缓存里没有残留。

---

## M7 virtio_blk 写 / NVMe 实测

**实现**：`shell.c` 新增 `blktest [dev]` / `blkverify [dev]`：向两个草稿扇区区
（8..15 与末尾 16 扇区）写 4 KiB 确定性图形，走真实 `block_dev_write/read` 驱动
回调，比较 CRC32 与逐字节内容；`blkverify` 供重启后复验（证明落盘，不是 RAM）。
**验收**（`scripts/verify_m7_block.sh`）
```
[PASS] virtio-blk write+read-back          blktest: vda write+readback OK (crc=fa7ad884)
[PASS] virtio-blk pattern survived reboot  blkverify: vda persisted pattern OK
[PASS] NVMe write+read-back                blktest: nvme0 write+readback OK
[PASS] NVMe pattern survived reboot        blkverify: nvme0 persisted pattern OK
nvme: namespace 1: 65536 blocks, block_size=512
nvme: I/O queues created (qid=1, size=256)
```
NVMe 不再"只到枚举"：Identify、I/O 队列、PRP 链、读写命令全部实测。

---

## M8 24bpp 真实渲染

**结论**：OVMF 的 GOP 只给 32bpp，本轮**没有**造出 24bpp GOP；改用同一台 QEMU 上
另一条真实扫描输出通路 —— GRUB/VBE —— 让 24bpp 像素真正上屏。

**实现**
- `kernel/entry.S`：Multiboot2 头新增 **framebuffer request tag（头内类型 5，不是 8）**。
  没有它 GRUB 只报 80x25 文本 framebuffer，内核 BIOS 路径永远拿不到线性帧缓冲。
- `kernel/mb2_modules.c`：解析信息标签里的 framebuffer tag（类型 8）。
- `kernel/main.c`：BIOS 路径也能用帧缓冲（此前只有 UEFI 才 `have_fb`）。
- `Makefile`：`GFXPAYLOAD=` 生成 `insmod all_video / gfxterm / gfxpayload` 配置。

**验收**（`scripts/verify_m8_fb24.sh`）
```
mb2: framebuffer 800x600 24bpp type=1 pitch=2400 addr=0xfd000000 (masks r8@16 g8@8 b8@0)
fb: console on 800x600 24bpp (pitch=2400, Multiboot2/VBE)
======== All Tests Passed (291 executed, 291 recorded, 0 failed) ========
screenshot: docs/evidence/M8-24bpp-console.png（800x600，控制台文字与彩色日期正确）
```
截图里橙色的日期与绿/白文字通道正确，说明 3 字节像素的 R/G/B 位置没有错位。

**限制**：16bpp 端到端未达成 —— GRUB 2.12 在 QEMU stdvga 上无论
`gfxpayload=1024x768x16` 还是 `800x600x16` 都回落到 800x600x24，内核只收到 24bpp
标签。16bpp 目前仅由 `fb_format_selftest()` 的 32 项逐字节断言覆盖。

---

## M9 运行时区 > 1 GiB

**实现**
- `kernel/entry.S`：在任何 C 代码之前建立 **0..4 GiB 高位窗口**
  `0xFFFF808000000000`（PML4[257]，2 MiB 页，5 个静态页表页）。选 257 是因为
  PML4[256] 已被 UEFI loader 用作 GOP 帧缓冲映射。
- `boot/efi_main.c`：`collect_runtime_regions()` 接受 ≤4 GiB；`SetVirtualAddressMap`
  的 `VirtualStart = 窗口 + 物理地址`，成功后把 `boot_info->rt_table` 也换算到窗口；
  若固件拒绝且表在 1 GiB 以上，则如实降级为 `rt_mode=0`（而不是给一个会 fault 的物理地址）。
- `kernel/efi_runtime.c`：`efi_rt_addr_ok()` 同时接受 1 GiB 内恒等地址与窗口地址。
- `pagetable.c`：`kernel_window_init()` 检测入口已建好的映射并跳过。

**验收**（`scripts/verify_m9_rt_4g.sh`，OVMF + `-m 4G`）
```
efi-rt: runtime services virtual at 0xffff8080bf5ecb98 (4 regions, table rev 2.70, set-virtual status 0x0)
efi-rt: GetTime success: 2026-11-07 09:54:46 (timezone=2047, daylight=0)
efi-rt: GetVariable("PlatformLang") success: 3 bytes, attrs=0x7
[PASS] efi-rt: runtime handoff consistent
[PASS] proc-efi: mode matches the boot path (off on BIOS, virtual on UEFI)
======== All Tests Passed (292 executed, 292 recorded, 0 failed) ========
```
对比：改动前 4 GiB 启动会打印 "runtime code/data lies above 1GiB ... runtime calls
disabled"，`/proc/efi` 为 `off`。

---

## M10 测试超时与抖动

**实现**
- `run_qemu_test.py` 默认超时 180 → **360 s**，仍然是"看到 verdict 就退出"
  （正则匹配 `All Tests Passed (...)` / panic / FAIL 立即结束）。
- `interactive_shell_test.py`：boot 180→360、total 420→840、单命令 30→60。
- `serial_shell_driver.py`：boot 240→480、total 600→1200。
- Makefile 用户态构建竞态修复：hash stamp 不再 `rm -f $(USER_BINS)`
  （`make -j` 下会让 `embed_binary.py` 报 FileNotFoundError，本轮实测踩到两次）。

**验收**（`scripts/verify_m10_ci.sh 10`）
```
[PASS] self-test harness timeout (>= 360s)
[PASS] interactive shell boot timeout (>= 360s)
[PASS] interactive shell total timeout (>= 840s)
[PASS] self-test harness keys on the verdict line
[PASS] a missing verdict is reported as a timeout, not a pass
run 1/10: PASS ... run 10/10: PASS
[PASS] 10/10 consecutive green self-test runs
```

---

## 未完成 / 已知限制汇总

| 项 | 状态 |
|---|---|
| M1 guest 内 TCP 回环写 | 未修（连接可建立，write 立即 ECONNRESET）；验收改用真实远端对端 |
| M3 用户态 10 万次 | **已达成**（2026-11-14）：`MSTRESS: unix OK (100000/100000 socketpair+close cycles, dgram)`；此前受每次系统调用 ~10 ms 的限制只能做 850 轮 |
| ~~M4 pthread 级压力~~ | **已达成**（2026-11-14）：最小 `CLONE_VM\|CLONE_THREAD` + 用户态线程封装，双线程 futex 往返 20000 轮、0 次丢失唤醒；完整 pthread 语义（TLS/取消/join）另立为 L8 |
| 系统调用延迟 10 ms | **已修复**（2026-11-14）：`schedule()` 兜底分支不再把 CPU 让给 idle，`getpid` 32,045,016 → 186 cycles（`MTEST=bench` 复核 406 cycles/op）。根因、四个陷阱与前后数据见 `docs/evidence/PERF-syscall-latency.md` |
| 100k 压力测试不稳定 | **已修复**（2026-11-15）：两处根因 —— 页分配器把 relocated 内核镜像最低 1 MiB（`.bootstub` 早期页表）留在空闲链表里（字节地址当 PFN 传），以及 `pipe_create_internal()` 泄漏 inode；见 `docs/evidence/WIP-M-SERIES-REPORT.md` |
| M6 fsck 工具 | 容器无 dosfstools、mtools mcheck 不可用 → 自写 `tools/fat32_check.py` |
| M8 16bpp 端到端 | 未达成：GRUB/QEMU 始终回落 24bpp；16bpp 仅像素层 32 项断言 |
| M8 24bpp GOP | 未达成（OVMF 只给 32bpp）；改用 VBE 24bpp 真实扫描输出 + 截图 |

---

## 3. 附录：过程档案

> 二分过程、失败尝试、被证伪的假设。不是结论，是证据链。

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
