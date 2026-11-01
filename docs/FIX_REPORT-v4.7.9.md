# AuroraOS v4.7.9 — 四项 UEFI 遗留项收尾：运行期服务、GOP 像素格式、签名内核、多 ESP 回退

**范围**：`boot/efi_main.c`（loader：多卷发现、运行期交接、签名策略、framebuffer 内核半区映射）+
`boot/boot_info.h`（协议 v3）+ `boot/sb_sha256.c` / `sb_rsa.c` / `sb_verify.c` / `sb_pubkey.h` +
`kernel/efi_runtime.c`、`kernel/fb_format.c` 及 `console` / `drm` / `rtc` / `acpi` / `main` 的对接 +
`tools/gen_sb_keys.py` / `sign_kernel.py` / `sb_selftest.c` / `tools/keys/` +
`scripts/verify_v479_loader.sh` / `verify_v479_signed.sh`。全部代码自写，不引入任何外部库。

**验证环境**：QEMU + OVMF（`OVMF_CODE_4M`）与 SeaBIOS + GRUB。**没有实体机**，见 §四。

本报告收掉 [FIX_REPORT-v4.7.8.md](FIX_REPORT-v4.7.8.md) §四「仍未做」表里的四项。第 2 项末尾的
「真机验证」一行没有收掉，仍然成立。

---

## 一、四项遗留项的真实实现

### 1. UEFI Runtime Services 交接（`SetVirtualAddressMap` + 内核调用层）

#### 问题

v4.7.8 及以前，loader 在 `ExitBootServices` 之后直接跳内核，`EFI_RUNTIME_SERVICES`
表没有交给内核，内核也没有任何 runtime 调用层。后果是整个固件接口不可用：

- RTC 只能读 CMOS（QEMU 下 CMOS 还能走，真机电池/时区问题就无从纠正）；
- 关机/重启只能走 ACPI S5/FADT，固件自己的 `ResetSystem` 从没被调用过；
- 读 `SecureBoot` 之类的固件变量无从谈起（这也挡着签名策略）。

UEFI 规范要求：`ExitBootServices` 之后、`SetVirtualAddressMap` 之前，runtime 调用
可以继续用物理地址；调用 `SetVirtualAddressMap` 之后必须改用固件给出的虚拟地址。
不调用它而长期用物理地址只在"还没调用"这个阶段合法，所以一个真正可用的交接必须
包含这一步。

#### 实现

loader 侧（`boot/efi_main.c`）：

1. Boot Services 还活着时，从 `GetMemoryMap` 的结果里收集所有
   `EfiRuntimeServicesCode` / `EfiRuntimeServicesData` 区段（最多 32 段，`UEFI_RT_MAX_REGIONS`），
   连同 `EFI_RUNTIME_SERVICES` 表指针、区段数、`SetVirtualAddressMap` 的原始返回状态
   一起写进 `uefi_boot_info`（协议 v3，`rt_table` / `rt_mode` / `rt_region_count` /
   `rt_set_virtual_status` / `rt_regions[]`）。
2. 每个区段校验尾地址是否落在**每个进程地址空间都携带的 0–1 GiB 内核恒等子树**内
   （`clone_kernel_pml4()` 只复制 0–1 GiB；loader 自己的引导页表虽然是 0–4 GiB 恒等，
   用户任务上下文里并不存在 1–4 GiB 那部分）。任何一段越界就整块降级为
   "runtime 不可用"并打印原因，而不是交出一张第一次调用就缺页的表。
3. `ExitBootServices` 之后（Step 11）调用 `SetVirtualAddressMap()`：先把整张内存图
   每个描述符的 `VirtualStart` 设成 `PhysicalStart`（恒等虚拟映射），再调固件。
   成功 → `rt_mode = 2`（virtual）；固件拒绝 → `rt_mode = 1`（physical，此时
   物理==虚拟，后续调用仍然合法），原始 `EFI_STATUS` 记进 `rt_set_virtual_status`。
   两种结果都会打印，不假装成功。
4. 协议版本：`UEFI_BOOT_INFO_VERSION` 升到 3。v1/v2 前缀**逐字节未动**，旧 loader
   仍能启动新内核（内核只在 `version >= 3` 时读新字段），这是本轮唯一兼容性承诺。

内核侧：

- `kernel/efi_runtime.c`：runtime 调用层。校验表头 `RUNTSERV` 签名/版本，函数指针
  全部带 `__attribute__((ms_abi))`——UEFI 用 Microsoft x64 调用约定，内核是 SysV，
  少了这个属性固件会从错误的寄存器读参数。对外 API：`efi_runtime_init()` /
  `_available()` / `_virtual()` / `_get_time()` / `_time_valid()` /
  `_get_variable()` / `_get_variable_u8()` / `_reset_system()` / `_status_banner()` /
  `_selftest()`。
- `kernel/rtc.c`：时间源优先 `GetTime()`，并用 `efi_runtime_time_valid()` 校验固件
  时钟（未初始化的 RTC 给 0/0/0、坏 CMOS 电池给荒谬年份都会被拒绝），失败才回退
  CMOS；打印 `rtc: time source = UEFI runtime services (...)` 或 `= CMOS RTC (...)`。
- `kernel/acpi.c`：关机先 `ResetSystem(EFI_RESET_SHUTDOWN)`、重启先
  `ResetSystem(EFI_RESET_COLD)`，只有固件让调用返回才回退 ACPI S5/FADT。
- `kernel/main.c`：在页表可用之后调用 `efi_runtime_init()`，把 loader 的签名策略结论
  也打进内核日志。
- 自检新增 `efi_runtime_selftest()`：表头合法、交接一致、`GetTime` 结果合理、
  `GetVariable` 真实读一次；在 BIOS/multiboot 路径上如实打印
  `[PASS] efi-rt: not applicable on this boot path`，不冒充"通过"。

#### 实测

```
RT: runtime services at 0x000000000f5ecb98, regions=0x0000000000000004 (all inside the 0-1GiB kernel identity window)
efi-rt: runtime services virtual at 0xf5ecb98 (4 regions, table rev 2.70, set-virtual status 0x0)
rtc: time source = UEFI runtime services (2026-11-01 04:08:46, epoch 1793506126)
efi-rt: GetTime success: 2026-11-01 04:09:04 (timezone=2047, daylight=0)
efi-rt: GetVariable("SecureBoot") not provisioned (Secure Boot absent); probing platform variables
efi-rt: GetVariable("PlatformLang") success: 3 bytes, attrs=0x7
```

`set-virtual status 0x0` 就是 `EFI_SUCCESS`，即 `rt_mode = 2`（虚拟模式）真的生效了，
不是"打印一句就算"。`GetTime` 返回的 `2026-11-01 04:09:04` 与宿主时间一致；
`SecureBoot` 变量在 OVMF（未开 Secure Boot）上确实不存在，内核如实报 "not provisioned"
并改读 `PlatformLang` 证明变量读取通道真的通。

限制成立条件：loader 只接受完全落在 0–1 GiB 内核恒等子树内的 runtime 区段；任何一段
越界就打印 `RT: runtime code/data lies above 1GiB (not reachable from exec address
spaces); runtime calls disabled` 并整块降级为"运行期服务不可用"。这不是保守估计：
`exec()` 创建的地址空间只带 0–1 GiB 的内核子树，从用户任务上下文发起 runtime 调用
（例如关机时的 `ResetSystem`）用的是用户进程的 CR3，1–4 GiB 的映射在那里并不存在。

### 2. GOP 像素格式：24bpp / 16bpp / BitMask 下的真实绘制

#### 问题

loader 早已把 bpp、每个通道的 mask 大小与位置、pitch、GOP pixel format 传进
`boot/boot_info.h` 的 `fb_*` 字段（v4.7.8 的 loader 对 32bpp 两种字节序与 BitMask
都逐 mask 解析），但内核 `console_init_fb()` 和 DRM 屏幕路径一直按**固定 32bpp BGRA** 写
（`uint32_t` 按 `x*4` 下标、滚动按 32 位整数拷）。这带来两个后果：

- 真机/固件以 24bpp 启动时，每行少写 25% 的字节，整屏向右漂移、滚动搬错字节
  （v4.7.5 报告 §6.6 记录）；
- 16bpp/15bpp/BitMask 模式同理不可用。

另外 v4.7.8 的 loader 在 framebuffer 不在 0–1 GiB 恒等窗口内时会**主动关掉 GOP
控制台**（`WARNING: GOP framebuffer is outside the kernel identity window; using
serial console`，`fb_valid=0`），所以 v4.7.8 的 OVMF 启动里 GOP 屏幕保持空白，
控制台退回 VGA 文本 + 串口。

#### 实现

新增 `kernel/fb_format.c` / `fb_format.h`：把"0x00RRGGBB 颜色 → 真实 framebuffer
字节"的转换收进一层，所有像素操作都走它。

- 描述符 + `fb_format_valid()` 校验：支持 32bpp BGRX/RGBX（8:8:8）、24bpp BitMask
  （BGR 与 RGB 两种字节序都按真实 mask 处理）、16bpp RGB565、15bpp XRGB1555、
  10:10:10:2；pitch 允许大于 `width*bpp/8`；越界写入与矩形裁剪用 64 位中间量，
  32 位回绕不可能越界；`PixelBltOnly`（没有线性 framebuffer）明确拒绝。
- 滚动与拷贝是**格式无关**的：按像素行 `memmove`，24bpp 与 32bpp 代价相同。
- `kernel/console.c` 的字符绘制、光标、滚动、清屏全部经 `fb_format`；
  `kernel/drm.c` / compositor 的 GOP 屏幕路径同样经它（客户窗口表面仍是内核内部
  固定 32bpp BGRX，窗口缓冲与硬件 GOP 布局解耦——这条在 `fb_format.h` 里写明）。
- 32bpp BGRX 屏幕保留按行 memcpy 的快路径，32bpp 硬件性能与旧实现一致。
- 内核自检新增 30 项 `fb:` 断言：32bpp BGRX/RGBX 打包与还原、24bpp 两种字节序的
  逐字节验证、16bpp RGB565、15bpp XRGB1555、10:10:10:2、padded pitch、越界裁剪、
  24bpp 下 8x16 字形逐字节、24bpp 控制台滚动、32bpp→24bpp blit、loader 交接的
  内核 VA framebuffer 描述符被接受（否则映射好的屏幕仍会被误判非法而退回串口）、
  非法描述符与 BltOnly 拒绝。

#### 实测

逐字节断言在 QEMU/OVMF 的真实启动中执行，30 项全 PASS（见启动日志 `[PASS] fb: ...`）。
其中 24bpp 用例直接检查写入的 3 个字节顺序（B,G,R / R,G,B）、`fill_rect` 的
pitch 与裁剪、字形位图字节和滚动后的行内容，不是只看"没崩"。

控制台在 1280x800/32bpp 的真实 GOP 模式下也走通了同一条层：

```
console: framebuffer 1280x800 32bpp pitch=5120 fmt=1 (R8@16 G8@8 B8@0), 160x50 text cells
drm: GOP framebuffer 1280x800 32bpp initialized
```

该次启动的完整自检 240/240 全 PASS 并进入登录提示；QMP 截图的像素/版式分析
**12/12 全 PASS**（见 §2.1 实测与 §三）。

**诚实边界**：QEMU/OVMF 不会产生真实的 24bpp GOP 模式（OVMF 只给 32bpp BGRX
一类的模式）。因此 24bpp/16bpp/15bpp/10:10:10:2 的证明是**内核里对这些格式描述符的
逐字节断言**，加上控制台在真实 32bpp GOP 模式上的端到端截图分析；"在真实 24bpp
GOP 模式上跑过"这一句本轮没有资格说，见 §四。

### 3. Secure Boot / 签名内核加载

#### 问题

v4.7.8 的 loader 会执行任何放在 ESP 上的 `kernel.elf`，没有任何完整性/来源校验。
真实固件 Secure Boot 只保证"EFI 应用被平台密钥信任"；内核镜像这一环需要 loader
自己闭合。

#### 实现

自写密码学，不链接 OpenSSL 等任何外部库：

- `boot/sb_sha256.c`：FIPS 180-4 SHA-256，流式接口（`init/update/final`），
  可以边读 ELF 边算摘要，不需要把整个镜像再缓冲一份；
- `boot/sb_rsa.c`：RSA-2048 PKCS#1 v1.5 验签（自写 Montgomery CIOS 模幂，e=65537），
  不做私钥运算、不做填充生成，只做"验"这一个方向；
- `boot/sb_verify.c`：312 字节分离签名文件（`<kernel>.sig`，与 `kernel.elf` 同目录）
  的解析与验签；
- `boot/sb_pubkey.h`：编译进 loader 的公钥注册表（当前只有 `key_id = 1`，
  开发测试密钥）。

签名文件 v1（312 字节，小端字段）：

| 偏移 | 大小 | 字段 |
| ---- | ---- | ---- |
| 0    | 8    | magic `"AURSIG1\0"` |
| 8    | 4    | version = 1 |
| 12   | 4    | algo = 1（RSA-2048 PKCS#1 v1.5 SHA-256） |
| 16   | 4    | key_id = 1（开发测试密钥） |
| 20   | 4    | reserved = 0 |
| 24   | 32   | sha256（整个 kernel ELF 文件的 SHA-256） |
| 56   | 256  | sig（RSA-2048 签名，大端） |

loader 的校验流程：ELF 段按链接地址装载、`uefi_kernel_entry` 解析完成之后、跳转之前
（Step 5b），重新以 16 KiB 分块**流式**计算整个 `kernel.elf` 文件的 SHA-256（不额外
缓冲整份镜像）→ 读取并解析同目录的 `kernel.elf.sig` → 比较文件摘要 → 对
`DigestInfo(SHA-256)` 做 RSA 验签。失败原因编码：
1 缺 `.sig`、2 `.sig` 格式错、3 文件摘要不符、4 RSA 验签失败。校验不通过就不交接
（镜像段虽然已按链接地址写入内存，但内核不会被执行）。

策略（何时强制）：

- 固件变量 `SecureBoot == 1`，或
- loader 以 `-DLOADER_FORCE_SB=1` 构建（`make uefi SB_FORCE=1`）。

其它情况只打印 `SECBOOT:` 状态、不拦截（普通开发机照常启动未签名内核）。
强制执行且验签失败时，ConOut 打印 `SECURITY VIOLATION: kernel image is not signed
by a trusted key` + reason code，`return EFI_STATUS_SECURITY_VIOLATION`，**拒绝交接**。

工具链：

- `tools/gen_sb_keys.py`：生成 RSA-2048 密钥对并写出 `tools/keys/*.json`；
- `tools/sign_kernel.py`：`make sign-kernel` 调用的签名器（确定性 RSA PKCS#1 v1.5，
  同一镜像两次签名字节一致）；
- `tools/sb_selftest.c`：把 loader 里同一份 C 代码拿到宿主上跑（FIPS KAT、负例、
  解析用例、真实镜像 e2e）。

**诚实边界**：`tools/keys/aurora_test_signing_key.json` 是**提交进仓库的开发测试
密钥**，私钥公开，没有任何安全性可言。轮换方式：换密钥文件 → 重跑
`tools/gen_sb_keys.py` 生成 `boot/sb_pubkey.h` → 重编 loader → 重签内核。
另外 loader 自身仍需被平台密钥签过才能通过真实固件的 Secure Boot；本轮闭合的是
"内核镜像"这一环，不是完整 Secure Boot 链（见 §四）。

#### 实测

C 验签器 + 签名工具的宿主自测 **40/40 全过**（`tools/sb_selftest.c` 与 loader
共用同一份 `sb_sha256.c` / `sb_rsa.c` / `sb_verify.c`）：

```
PASS sha256(1,000,000 x 'a') known-answer (streamed)
PASS sha256: streamed == one-shot (>1 MiB input)
PASS rsa: accepts known-good signature (dev test key)
PASS rsa: rejects valid signature with altered digest
PASS rsa: rejects signature with one bit flipped
...
PASS e2e: .sig file is exactly 312 bytes
PASS e2e: image SHA-256 equals the signed digest
PASS e2e: RSA signature verifies for the real kernel image
RESULT: 40 checks, 0 failed
```

同一镜像两次签名得到字节一致的 `.sig`（决定性签名），`make sign-kernel` 与直接跑
`tools/sign_kernel.py` 输出一致；独立的 Python `hashlib` + `pow()` 交叉验证也确认
C 侧签名正确（`python cross-check: OK`）。最终验收的 clean build 下
`make sign-kernel` 输出 `signed build/kernel.elf sha256=126ff8c80364e7019309c3fddebe3f534e331ec946ba78b6205df0056e37b3c1 key=1`。

loader 启动日志（OVMF 未开 Secure Boot）：

```
SECBOOT: firmware secure boot=0, enforcement=off, signature=absent, verified=no
```

四种策略场景在 OVMF + `SB_FORCE=1` loader 下实跑（脚本 `scripts/verify_v479_signed.sh`）：

| 场景 | 实测证据 |
| ---- | -------- |
| 签名内核 + 强制策略 | `SECBOOT: ... enforcement=on, signature=present, verified=yes`，照常启动并跑完自检 **240/240** |
| 强制策略 + 无 `.sig` | `SECURITY VIOLATION: kernel image is not signed by a trusted key`，`reason code=0x0000000000000001`，拒绝交接 |
| 强制策略 + 签名后篡改一字节 | 同上，`reason code=0x0000000000000003`（文件摘要不符），拒绝交接 |
| 正常 loader（策略关闭）+ 未签名内核 | `SECBOOT: ... enforcement=off, signature=absent, verified=no`，照常启动并跑完自检 **240/240** |

被拒绝的两种场景里 loader 返回 `EFI_STATUS_SECURITY_VIOLATION`，OVMF 随后打印
`BdsDxe: failed to start ... Security Violation`——内核根本没有被交接。
脚本最终裁决：`RESULT: PASS (signed kernel accepted; unsigned and tampered kernels
refused under enforcement)`。

### 4. 多 ESP / 多路径内核回退

#### 问题

v4.7.8 及以前，loader 只打开"加载它自己的那个 SimpleFileSystem 卷"，并且只找
`\boot\kernel.elf`。内核放在第二个 ESP、放在卷根、或与 loader 同目录都会启动失败，
而报错只有一句笼统的"找不到内核"。

#### 实现

`boot/efi_main.c` 的内核发现改为两段：

1. **枚举所有 SimpleFileSystem 卷**（`LocateHandleBuffer`），自身卷排第一；某个卷
   打开失败不影响继续尝试其它卷。
2. 每个卷依次尝试候选路径（`KERNEL_CANDIDATE_MAX = 10`，实际列表为 loader 同目录
   `kernel.elf` + 7 条默认路径）：
   - loader 自身所在目录下的 `kernel.elf`（loader-relative）；
   - `\boot\kernel.elf`、`\kernel.elf`、`\EFI\AURORA\kernel.elf`、
     `\EFI\BOOT\kernel.elf`、`\aurora\kernel.elf`；
   - 大写变体 `\boot\KERNEL.ELF`、`\EFI\BOOT\KERNEL.ELF`。

全部失败时打印
`ERROR: kernel image not found on any SimpleFileSystem volume` 并返回
`EFI_LOAD_ERROR`——"诚实失败"，不会跳进未校验的内存。成功时打印来源卷
（`Kernel: loaded from own ESP: <path>` / `alternate ESP: <path>`），日志里能直接
判断走的是哪条路径。

**限制**：没有 `LocateHandleBuffer` 的固件回退到"只用自己这个卷"（仍能启动，
但多 ESP 回退不可用）。

#### 实测

五个场景都实跑（OVMF，脚本 `scripts/verify_v479_loader.sh`，逐场景串口日志在
`scripts/logs/v479_*.log`）：

```
[PASS] own               Kernel: loaded from own ESP: \boot\kernel.elf              + 240/240
[PASS] alternate_esp     Kernel: loaded from alternate ESP: \boot\kernel.elf        + 240/240
[PASS] root_path         Kernel: loaded from own ESP: \kernel.elf                  + 240/240
[PASS] loader_relative   Kernel: loaded from own ESP: \EFI\BOOT\kernel.elf         + 240/240
[PASS] missing_kernel    ERROR: kernel image not found on any SimpleFileSystem volume
                         （且没有 "All Tests Passed"——没有向未校验内存跳转）
RESULT: PASS (multi-ESP, multi-path and honest-failure cases)
```

`alternate_esp` 是真正的两个 ESP 镜像：第一个只放 loader，第二个放内核，日志明确打印
"loaded from alternate ESP"；`root_path` 与 `loader_relative` 分别证明卷根
`\kernel.elf` 与 loader 同目录 `\EFI\BOOT\kernel.elf` 都能被找到——四条成功路径都继续
跑完自检 240/240。诚实失败场景只输出错误行（日志 584 字节），不会跳进野内存。

---

## 二、暴露并修复的新问题

本轮为了打开 GOP 控制台和运行期服务，踩到三个不在原计划里的问题。

### 2.1 P0：1 GiB 以上 framebuffer 在用户任务上下文缺页，panic 打印器经同一故障递归锁死（MCS LOCK PANIC）

**症状（修复前，实际日志）**：内核上下文绘图完全正常——启动横幅、`[ OK ]` 进度条、
初始化日志都正确显示在 1280x800 的 GOP 屏幕上；但启动到
`Created user task pid=2 entry=0x40001770 cr3=0xbb70000` 之后整机卡死，串口最后是：

```
HPPPPPPPPPPPPPPPMCS LOCK PANIC: stage=3 lock=0x0 caller=0x20425af word=0x0 cpu=0 owner=0xbb4e000 depth=32
  slot0 ... caller=0x2005baa   (console_write)
  slot1 ... caller=0x2004fd2   (put_cell_raw)
  slot2 ... caller=0x2005baa
  ...
  slot31 ... caller=0x2004fd2
```

后面的符号解析确认调用链是 `console_write` ↔ `put_cell_raw` ↔ `mcs_slot_alloc`：
panic 打印器自己也要写控制台，每次写又在同一个未映射地址上再次缺页，于是 panic
在打印过程中递归触发，32 个 MCS 锁槽全部登记在同一个 owner（当前任务）上，机器再也
回不到可调度状态。QMP 截图正好停在 `Created user task pid=2` 那一行——这是"第一次
用户任务输出"的时刻，之前所有输出都在内核上下文里。

**根因**：`clone_kernel_pml4()` 给 `exec()` 新建的地址空间只复制内核的 **0–1 GiB**
恒等子树（用户虚拟地址从 1 GiB 起，`PDPT0` 的 `[1..511]` 留空），而 GOP framebuffer
的物理地址在 1 GiB 之上（OVMF：`0x80000000` / `0xFD000000`）。v4.7.8 的 loader 其实
知道这个坑：它发现 framebuffer 超过 1 GiB 时会把 `fb_valid` 清 0、退回串口控制台
（`WARNING: GOP framebuffer is outside the kernel identity window; using serial
console`），所以问题在 v4.7.8 的 UEFI 启动里被"没有 GOP 控制台"掩盖着。本轮打开
GOP 控制台（先试了"loader 的 0–4 GiB 恒等映射"，`Kernel: GOP framebuffer above 1GiB
but inside the 0-4GiB identity map`）后立刻暴露——这是**既有缺陷**，不是 v4.7.9
引入的回归；v4.7.9 把它从"用不了"变成"能用了"。

**修复**：loader 把线性 framebuffer 映射进内核半区 `PML4[256]`（VA 基址
`0xFFFF800000000000`），用 2 MiB 大页、`PTE_PWT` 写直达（framebuffer 是 MMIO，
避免像素留在写回缓存里），把**这个内核虚拟地址**写进 `boot_info->fb_addr`；内核只
使用该 VA，不需要任何额外映射。`PML4[256]` 会被 `clone_current_pml4()` /
`clone_kernel_pml4()` 原样复制进每个进程地址空间，所以内核上下文在每个进程里都能
安全写 framebuffer。映射窗口上限 1 GiB（`FB_MAX_SIZE`）；超过就如实退回串口控制台
而不是假装成功。附带收益：旧的"framebuffer 必须在 1 GiB 以下"限制消失。

**第一次修复自己的 bug（值一记的细节）**：最初版本的 `pml4[256]` 指向 framebuffer
的 PDPT，但交接出去的 VA 常量写成了 `0xFFFFFF8000000000`——这个地址按 4 级页表算
出来的 PML4 索引是 **511** 而不是 256（`(0xFFFFFF8000000000 >> 39) & 0x1FF == 511`）。
loader 映射的是 256 号槽，内核写的却是 511 号槽才会覆盖的地址，于是第一次写
framebuffer 就 #PF。串口日志把这一点钉死：`ExceptionData = 0x2`（W=1、P=0，即页
不存在）、`CR2 = 0xFFFFFF8000000000`（正是交接出去的那个 VA）、RIP 落在
`fb_fill_rect` 的写指令上；同一次日志里 loader 自己打印的
`FB: mapped ... -> kernel VA 0xFFFFFF8000000000` 与它实际写入的 `pml4[256]` 对不上，
两头的证据相互印证。修正：VA 基址改成真正的 `PML4[256]` 基址
`0xFFFF800000000000`（与内核 `fb_format.h` 的 `FB_FORMAT_KERNEL_VA_BASE`、以及内核
自己 `0xFFFF8000...` 的内核半区约定一致），`pml4[256]` 映射保持不变。

**实测（修复后）**：

```
Kernel: GOP framebuffer will be mapped into the kernel half (PML4[256])
FB: mapped physical 0x0000000080000000 -> kernel VA 0xffff800000000000
console: framebuffer 1280x800 32bpp pitch=5120 fmt=1 (R8@16 G8@8 B8@0), 160x50 text cells
drm: GOP framebuffer 1280x800 32bpp initialized
```

修复后同一启动路径跑完自检并进入登录提示：**240/240** 项断言 0 失败
（`All Tests Passed (240 executed, 240 recorded, 0 failed)`），控制台与 DRM 都打印
了真实的 GOP 模式。QMP 截图（`scripts/logs/fb_uefi_console.png`，1280x800）的像素
分析 **12/12 全 PASS**：

- 截图成功解码为 1280x800；背景黑色占 95%，非黑像素 46157 个，其中默认浅灰文字
  45509 个、彩色横幅像素 648 个——屏幕上确实有一整屏文字与彩色启动横幅；
- 字形笔画宽度全部 ≤ 12 px（宽笔画出现 0 次），说明没有 bpp 行错位造成的行剪切；
  文字跨 507 个 16-px 文本行，最长扫描线 477 像素（没有整行涂抹）；
- 串口公告 `console: framebuffer 1280x800 32bpp pitch=5120 ...` 与截图分辨率一致，
  `drm: GOP framebuffer 1280x800 32bpp initialized` 存在，自检裁决 240/240、0 失败。

即控制台真的经 `fb_format` 打包把像素画进了 GOP 屏幕，而不是"串口说好、屏幕没有"。
分析脚本判定 `RESULT: PASS (GOP framebuffer console renders correctly)`。

### 2.2 测试脚本里 mtools 的交互提示把串行验收队列卡死 14 分钟

**症状**：`scripts/uefi_loader_test.sh` 在启动前把 loader 与内核写入 FAT ESP，
启动后又从 ESP 回读 `BOOTX64.EFI` 做完整性校验。两处都在 WSL 的 DrvFs 上踩坑：

1. `mcopy` 在目标文件已存在时会问 `overwrite?`，而脚本的 stdin 连着构建/验收
   daemon 的终端——整个串行队列停在提示上 14+ 分钟，看起来像 QEMU 挂起；
2. mtools 的 `image@@offset` 语法在 DrvFs 上读 MBR 分区偏移时无限阻塞
   （同样观察到 14+ 分钟无进展）。

**修复**（`scripts/uefi_loader_test.sh`，两个 `verify_v479_*.sh` 沿用同样做法）：

- 脚本开头 `exec </dev/null`：任何工具都不可能再等输入；
- 回读校验改成先 `dd` 把分区抽成 `/tmp` 下的普通文件，再让 mtools 操作它——不再
  使用 offset 语法，也不会触发覆盖提示；`mcopy -o` 显式允许覆盖。

这段修的是测试基础设施而不是内核，但它是本轮真实遇到的"假挂起"，记下来避免以后
重复排查（它曾让人误判为内核 panic）。

同一类测试基础设施问题还有一个小的：`verify_v479_signed.sh` 的早期停止 grep 起初
把 loader 的 `SECBOOT:` 也当成"结果已知"，而这一行在跳转内核**之前**就打印，导致
"应启动"的场景被提前 kill、看起来像失败；改为等内核自己的裁决（或明确的拒绝/panic）
后重跑通过。

### 2.3 `make uefi SB_FORCE=1` 的陈旧对象陷阱：强制策略测试差点变成假通过

**症状**：`SB_FORCE=1` 只是往 `EFI_CFLAGS` 里加一个 `-DLOADER_FORCE_SB=1`。make 只按
文件时间戳判断依赖，一个只改 CFLAGS 的开关它**看不见**——先 `make uefi`、再
`make uefi SB_FORCE=1`，第二次会把上一次的非强制 loader 原样链接出来。验收脚本
`verify_v479_signed.sh` 用这个镜像跑"强制 Secure Boot"场景，会拿到一个根本不强制
校验的 loader，测试"通过"得毫无意义（联调时实际踩到：强制策略的用例静默用上了非强制
镜像）。

**修复**（`Makefile`）：

- EFI 构建从单文件改为多翻译单元：`EFI_CSRCS := $(wildcard boot/*.c)`、`EFI_OBJS`
  对应 `build/efi_%.o`，`boot/sb_sha256.c` / `sb_rsa.c` / `sb_verify.c` 因此真正编进
  loader（这也是"密码学代码在 loader 里可用"的前提）；
- 新增 `$(BUILDDIR)/efi_flags.stamp`：内容就是当前 `SB_FORCE` 值，用 `FORCE` 目标
  每次比较、只在值变化时改写文件；所有 `build/efi_*.o` 都依赖这个 stamp，于是
  `SB_FORCE` 在 0↔1 之间切换时**每个 EFI 对象恰好重建一次**；
- 同一轮还补了 `sign-kernel` 目标（见 §1.3）。

**验证**：`SB_FORCE=1` 构建的 loader 在 §三 的签名四场景全部按预期工作——
签名内核 `verified=yes` 照常启动、未签名内核被拒（reason 1）、篡改内核被拒
（reason 3）、策略关闭时未签名内核照常启动。如果没有 flags stamp，两个"拒绝"
用例可能拿到的是非强制 loader，从而给出假的"通过"。

---

## 三、验证矩阵

| 场景 | 结果 |
| ---- | ---- |
| 自研 loader + OVMF（`-smp 1`），单 ESP，内核在 `\boot\kernel.elf` | **240/240**，0 失败，进入登录提示；`Kernel: loaded from own ESP`；`console: framebuffer 1280x800 32bpp ... 160x50 text cells` + `drm: GOP framebuffer ... initialized` |
| 多 ESP：loader 在第一个 ESP，内核在第二个 ESP | **PASS**（`Kernel: loaded from alternate ESP: \boot\kernel.elf` + 240/240） |
| 多路径：内核在卷根 `\kernel.elf` / loader 同目录 | **PASS**（`loaded from own ESP: \kernel.elf` / `\EFI\BOOT\kernel.elf`，均 240/240） |
| 诚实失败：所有卷都没有内核 | **PASS**（`ERROR: kernel image not found on any SimpleFileSystem volume`，无 "All Tests Passed"） |
| 签名内核（`make uefi SB_FORCE=1` + `make sign-kernel`） | **PASS**（`SECBOOT: ... enforcement=on, signature=present, verified=yes`，启动并跑完自检 **240/240**） |
| 强制策略 + 无 `.sig` | **PASS**（`SECURITY VIOLATION ... reason code=0x0000000000000001`，拒绝交接、无自检） |
| 强制策略 + 签名后翻一个字节（篡改） | **PASS**（`SECURITY VIOLATION ... reason code=0x0000000000000003`，拒绝交接、无自检） |
| 正常 loader（策略关闭）+ 未签名内核 | **PASS**（`SECBOOT: ... enforcement=off`，启动并跑完自检 **240/240**） |
| 运行期服务：virtual 模式 / `GetTime` / `GetVariable` | PASS（见 §1 实测） |
| GOP 控制台端到端：QMP 截图 + 像素/版式分析 | **PASS**（12/12：1280x800 截图 + 像素/版式断言 + 串口三行交叉核对；`scripts/logs/fb_uefi_console.png`） |
| BIOS/GRUB 回归（`efi-rt` 不适用路径） | **237/237**，0 失败；`[PASS] efi-rt: not applicable on this boot path` |
| 内核 `WERROR=1` 构建 + `make uefi` | **PASS**（clean rebuild `rm -rf build` + `make -j16 WERROR=1` rc=0，零 `warning:`/`error:` 行；`make uefi` rc=0 零告警；ISO OK；`make sign-kernel` → `signed build/kernel.elf sha256=126ff8c8… key=1`） |
| 行尾 / 版本一致性门禁 | **PASS**（`check_eol`；`audit_changelog.sh`：`version.h` / CHANGELOG / README 三者一致为 v4.7.9） |
| 签名工具/C 验签宿主自测（FIPS KAT、负例、真实内核 e2e、Python 交叉验证） | **40/40** PASS |
| 签名的确定性（同一镜像两次签名字节一致） | PASS |

**自检基线变化**（解释数字差异，不混淆历史）：

- v4.7.8：BIOS 单核 206 项，UEFI 多核 208 项（多核 SMP stress 多 2 项）。
- v4.7.9 新增 30 项 `fb:`（像素格式层）；`efi-rt` 在 BIOS/multiboot 路径只记 1 项
  "not applicable"，在 UEFI 路径记 4 项真调用断言（表头、交接一致、`GetTime`、
  `GetVariable`）。按平台分别计：**BIOS 单核 237 项**（206 + 30 + 1）、
  **UEFI 单核 240 项**（206 + 30 + 4）。多核启动仍会多 2 项 SMP stress。
- 206/208 等历史数字在旧报告与 CHANGELOG 里保持原样（它们是当时的实测值）。

---

## 四、仍未做（如实列出）

| 项 | 说明 |
| -- | ---- |
| 真机验证 | 仍只有 OVMF（QEMU 虚拟固件）。本报告所有"实测"都是 QEMU + OVMF/SeaBIOS，**没有实体主板**；LIMITATIONS 的"未在实体固件验证"保持不变。 |
| 真实 24bpp GOP 模式 | QEMU/OVMF 不提供真实 24bpp 模式。24bpp/16bpp/15bpp/10:10:10:2 的证明来自内核里对这些格式描述符的逐字节断言（含两种 24bpp 字节序），不是"在真实 24bpp 硬件上跑过"。 |
| Secure Boot 的完整性 | 签名用提交在 `tools/keys/` 的开发测试密钥（私钥公开，无安全性）；loader 自身没有固件签名，真实开启 Secure Boot 的机器上需要先用平台密钥签 loader。本轮闭合的是"内核镜像"这一环，不是完整 Secure Boot 链。 |
| 关机/重启的真实硬件行为 | `ResetSystem` 已接进 acpi 关机/重启，运行期服务实测可用；但关机/重启的硬件效果只在 OVMF/QEMU 下观察过。 |
| 运行期区段的地址窗口 | 固件把 `EfiRuntimeServicesCode/Data` 放在 0–1 GiB 之外时，loader 如实降级为"运行期服务不可用"并打印原因，不会交出第一次调用就缺页的表；此时 `GetTime` / `ResetSystem` 等不可用，内核回退 CMOS/ACPI。 |
| 无 `LocateHandleBuffer` 的固件 | 多卷枚举依赖它；没有该协议的固件回退到"只用 loader 自己的卷"，多 ESP 回退不可用。 |
