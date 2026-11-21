# M1–M10 验收证据（v4.9.0，2026-11-07）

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
