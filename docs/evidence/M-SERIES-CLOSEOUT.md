# M 系列正式收尾（v4.9.0，2026-11-21）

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
