# L8 完整 pthread 语义 — 现状与证据

> **状态（2026-12-06，v4.10.0）：pthread 子集完成，通过
> `scripts/verify_l8_pthread.sh kvm`。** 本版补齐了 `CLONE_FILES` 真共享 fd 表、
> 线程组信号（kill 按 tgid、tgkill 单线程）、条件变量 / 读写锁 / 自旋锁 / once /
> barrier、清理栈与 `cancelstate/type`、`pthread_equal/kill/attr_setstacksize`，
> 并修掉了 detached 清扫复用活线程栈、join 自身死锁、`__attribute__` 之外的两处
> 取消路径缺陷。**仍缺**：`__thread`/`%fs` 编译期 TLS（内核栈金丝雀占用 FS 基址）、
> 异步取消（明确返回 EINVAL，不做假实现）。
>
> v4.10.0 同时修掉了此前的**真根因**：`create_task(NULL)` 在 `sys_fork()` 填帧之前
> 就把子任务入队并 IPI，多核下另一 CPU 会用占位帧（RIP=0x400000/RSP=0）执行它。
> 这也是 L8 在 `-smp 1` 通过、`-smp 2` 崩溃的原因（基线 v4.9.3 同样崩溃）。
>
> 本项**不依赖任何第三方库**：线程创建走 `SYS_clone`，同步走 `SYS_futex`，
> join 走 `CLONE_CHILD_SETTID/CLEARTID`，全部是仓库自己实现的代码。

---

## 1. 已实现

### 1.1 内核侧（`kernel/syscall.c`、`kernel/sched.c`）

| 项 | 内容 |
|---|---|
| `clone()` 参数 | 原来 `(void)ptid; (void)tls; (void)ctid;` 三个参数被丢弃。现在实现 `CLONE_PARENT_SETTID` / `CLONE_CHILD_SETTID` / `CLONE_CHILD_CLEARTID` / `CLONE_SETTLS`。子 tid 在 `clone` 返回父任务**之前**写进 `ctid`，因此 join 侧不存在"还没写 / 已被清零"的竞争 |
| 线程退出 | `do_exit_current()` 里把进程级拆除（`fd_close_all` / `sysv_ipc_exit` / `vma_free_all` / `reparent_children_to_init` / `signal_child_event`）限定在**非线程**任务上；`sys_clear_child_tid()` 对两种任务都执行（线程 join 就靠它） |
| tid 清零与唤醒 | 沿用已有的 `sys_clear_child_tid()`：写 0 + `futex_wake()`，正是 `pthread_join` 的等待点 |

**诚实说明（重要）**：`vma_free_all()` 对线程其实是空操作（clone 不复制 VMA 表，
线程的 VMA 链是空的），`fd_close_all()` 同理（本内核 fork/clone 的**子任务 fd 表是空的**，
根本没有继承父任务的文件描述符）。所以这条改动**没有**修掉一个已经观察到的崩溃：
我把旧行为还原后跑 `pthread_test` 仍然全过。它的价值是把语义写对（线程退出不得
拆除进程资源、不得向父任务发 SIGCHLD），并让后续"fd 继承 / CLONE_FILES"落地时
不会立刻踩雷。文档里不把它算作"修了一个 bug"。

### 1.2 用户态自研 pthread 层（`userspace/pthread.c` + `pthread.h`）

| 接口 | 实现方式 |
|---|---|
| `pthread_create/join/detach/exit/self` | clone(共享 cr3) + 静态线程槽位表 + `CLONE_CHILD_CLEARTID` 的 tid 字；`join` 在 tid 字上 `futex_wait`，再用 `waitpid` 回收线程的 task_struct 与 32 KiB 内核栈 |
| `pthread_mutex_*` | 三态 futex 互斥量（0/1/2），`trylock` 返回 EBUSY |
| `pthread_key_*` / `getspecific` / `setspecific` | POSIX 线程私有数据，存放在线程槽位里；线程退出时按 POSIX 语义跑析构函数（最多 4 轮） |
| `pthread_cancel` / `pthread_testcancel` | **延迟取消**：置标志 + `futex_wake`，线程在取消点（`pthread_testcancel`）退出并把 `PTHREAD_CANCELED` 作为返回值 |
| `pthread_detach` | 已退出就立刻 `waitpid` 回收；未退出则记录 tid，后续库调用用 `WNOHANG` 扫掉 |

线程栈是静态分配（`PTHREAD_MAX=8` × 64 KiB），刻意**不**用 `malloc`：
本内核的 libc 堆没有线程安全保证，最小实现不该把竞争引进来。

---

## 2. 还没完成（以及为什么）

| 缺口 | 现状 | 要动哪里 |
|---|---|---|
| `__thread` / `%fs` 编译期 TLS | **未完成**。内核用 `-fstack-protector-strong`，栈保护金丝雀从 `%fs:0x28` 读，FS 基址因此归内核所有（`arch_prctl(ARCH_SET_FS)` 明确返回 ENOTSUP，注释里记了"上一轮试过，下一个函数收尾就炸"）。 | 要么改成 `-mstack-protector-guard=global`（全量重编 + 逐处核对不用 `%fs` 的汇编），要么在 syscall/中断出入口 wrmsr 换 FS 基址（每次系统调用加开销，与 10 ms→70 ns 的成果冲突）。两条路都要单独一轮验证。 |
| `CLONE_FILES` 真共享 | **已完成（v4.10.0）**。`task_struct` 的 `fd_table`/`fd_flags` 改为指针，默认指向内嵌的 `fd_local[]`，`clone(CLONE_FILES)` 时改为指向引用计数的 `struct fd_table_shared`；槽位分配/清除走一把全局小锁。`fd_fork_inherit()` 在共享表上不再执行。 | 已由 `pthread_test` 的"共享 fd"用例验收：主线程 `open`，工作线程 `read` 成功。 |
| 线程组信号 | **已完成（v4.10.0）**。新增 `tgid`；`kill()` 遍历线程组逐个投递，`tgkill()`/`pthread_kill()` 只投单线程并校验 tgid。 | `pthread_kill` 用例（SIGCONT 到单个线程返回 0）。 |
| 线程组信号投递 | **未完成**。`kill(pid)` 按**任务** id 投递；`tgkill(tgid,tid)` 只做了权限检查后转 `kill(tid)`。`getpid()` 在子线程里返回的是任务 id（不是 tgid）。 | 引入 `tgid` 字段与线程组链表；`kill()` 选组内任意可处理线程；`getpid()` 返回 tgid、`gettid()` 返回任务 id。 |
| 异步取消 | **未完成**（本层是延迟取消）。 | 需要向目标线程投递一个信号并在信号返回路径上跳转到取消点——依赖上一条的线程组投递。 |

---

## 3. 验收

```bash
scripts/verify_l8_pthread.sh          # 默认 kvm；也可以传 tcg
```

它会 `make -j1 WERROR=1 && make iso`，然后通过串口 shell 运行 `/pthread_test`，
逐行断言：

```
[PASS] PTHREAD: mmap page ready
[PASS] PTHREAD: pipe created
[PASS] PTHREAD: created 4/4 workers
[PASS] PTHREAD: joined 4/4, retvals_ok=1, counter=8000 (want 8000)
[PASS] PTHREAD: tls isolated across 4 threads
[PASS] PTHREAD: process state intact after thread exit (mmap+heap+pipe)
[PASS] PTHREAD: cancel delivered at cancellation point
[PASS] PTHREAD: detached worker completed
[PASS] PTHREAD: ALL OK
[PASS] no PTHREAD: FAIL line
RESULT: PASS (L8 pthread: create/join/TLS/mutex/cancel + thread-exit isolation)
```

测试程序本身在 `userspace/pthread_test.c`：

- 4 个线程各自把自己的 id 写进线程私有数据，每轮读回校验（串线就报错）；
- 4000 次 `lock/unlock` 计数，join 后核对 `counter == 4 × 2000`（互斥量正确性）；
- **线程全部退出之后**，主线程继续使用 mmap 页、malloc 块，以及**创建于线程之前**的
  管道（这条就是"线程退出不得拆进程"的回归断言）；
- 取消：一个空转线程每轮过取消点，主线程 `pthread_cancel` 后 `join` 拿到
  `PTHREAD_CANCELED`；
- detach：一个 detached 线程正常跑完并被回收。

---

## 4. 边界（不做超出范围的承诺）

- 本层**不是** glibc/musl 的 pthread：有 cond/rwlock/spin/once/barrier，但**没有**
  调度属性（`attr_setschedpolicy` 等）、`pthread_atfork`、`PTHREAD_KEYS_MAX` 之外的键空间；
- 线程数上限 8（静态槽位 + 静态栈），不是无限；
- 取消是协作式的（`PTHREAD_CANCEL_DEFERRED`）：取消点是 `pthread_testcancel()` 与
  本层的等待点；`pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS)` 返回 `EINVAL`；
- `pthread_self()` 依赖"本内核 `getpid()` 返回任务 id"这一点（见上表）；
- `CLONE_FILES` 已成立：一个线程 `close()` 对所有线程生效；但 fd **表槽位**的并发
  `open`/`close` 只由一把全局小锁保护（不是 per-process 的细粒度锁）。
