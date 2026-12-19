#!/usr/bin/env bash
# ================================================================
# AuroraOS 参数化运行脚本（在 WSL / Linux 内运行）
#
# 用法:
#   ./run.sh                 # 默认: Multiboot(GRUB BIOS) + 单核 + 无网络
#   ./run.sh --uefi          # UEFI (OVMF) 引导
#   ./run.sh --net           # 加 virtio-net + user 网络 + 端口转发
#   ./run.sh --nvme          # 加 NVMe 磁盘 (nvme.img)
#   ./run.sh --disk          # 加 ext2 根磁盘 (build/disk.img, virtio-blk)
#   ./run.sh --ext2-root     # 同上，并让内核以 root=ext2 挂载该磁盘为 /
#   ./run.sh --smp 8         # 8 核 (内核 MAX_CPUS=8)
#   ./run.sh --all           # 全开: net + nvme + smp 8
#   ./run.sh --gui           # 图形窗口 (默认 -nographic)
#
# 说明:
#   * QEMU 内置 multiboot 加载器 (-kernel) 拒绝 64 位 ELF，故 Multiboot
#     路径必须走 GRUB2 + ISO (-cdrom os.iso)。
#   * OVMF 路径用 pflash 双文件（CODE 只读 + VARS 可写副本）。
#     不要改回 -bios OVMF_CODE_4M.fd：QEMU 要求 -bios 镜像是 2 的幂大小，
#     而 4M 包里的 OVMF_CODE_4M.fd 是 3.5 MB，会直接 "could not load PC
#     BIOS" 退出（audit B-03）；统一镜像 OVMF.fd 也引导不了该 ISO。
# ================================================================
set -euo pipefail

# ---- 默认参数 ----
BOOT=multiboot     # multiboot | uefi
SMP=1
NET=0
NVME=0
DISK=0             # S5: attach an ext2 disk (build/disk.img)
EXT2_ROOT=0        # S5: boot the kernel with root=ext2
DISK_IMG=build/disk.img
KCMDLINE=""
MEM=256M
GUI=0
ISO=os.iso
NVME_IMG=nvme.img
OVMF_CODE=/usr/share/OVMF/OVMF_CODE_4M.fd
OVMF_VARS_SRC=/usr/share/OVMF/OVMF_VARS_4M.fd
OVMF_VARS=ovmf_vars.fd
QEMU=${QEMU:-qemu-system-x86_64}

usage() {
  sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
  exit 0
}

# ---- 解析参数 ----
while [[ $# -gt 0 ]]; do
  case "$1" in
    --uefi)        BOOT=uefi; shift ;;
    --smp)         SMP="$2"; shift 2 ;;
    --net)         NET=1; shift ;;
    --nvme)        NVME=1; shift ;;
    --disk)        DISK=1; shift ;;
    --ext2-root)   DISK=1; EXT2_ROOT=1; KCMDLINE="root=ext2"; shift ;;
    --all)         NET=1; NVME=1; SMP=8; shift ;;
    --mem)         MEM="$2"; shift 2 ;;
    --gui)         GUI=1; shift ;;
    --help|-h)     usage ;;
    *) echo "错误: 未知参数 '$1'"; usage ;;
  esac
done

# ---- 构建 ISO ----
echo "==> 构建 ISO ($BOOT 引导, KCMDLINE='$KCMDLINE')..."
# FIXED (v4.15.0): P3-22 — failures used to print only "make iso 失败" because
# the whole output went to /dev/null; keep a log and show its tail on error.
RUN_LOG=$(mktemp "${TMPDIR:-/tmp}/aurora_run.XXXXXX")
if ! make iso KCMDLINE="$KCMDLINE" >"$RUN_LOG" 2>&1; then
  echo "make iso 失败，日志尾部："
  tail -n 30 "$RUN_LOG"
  echo "（完整日志: $RUN_LOG）"
  exit 1
fi

# S5: ext2 根磁盘镜像（确定性生成）
if [[ $DISK -eq 1 ]]; then
  if ! make disk >>"$RUN_LOG" 2>&1; then
    echo "make disk 失败，日志尾部："
    tail -n 30 "$RUN_LOG"
    echo "（完整日志: $RUN_LOG）"
    exit 1
  fi
  echo "==> ext2 根磁盘: $DISK_IMG ${EXT2_ROOT:+（内核参数 root=ext2）}"
fi

# ---- 组装 QEMU 参数 ----
QEMU_ARGS=( "$QEMU" -m "$MEM" -smp "$SMP" -cpu max )

# 网络
if [[ $NET -eq 1 ]]; then
  QEMU_ARGS+=(
    -device virtio-net-pci,netdev=n0
    # FIXED (v4.6.0): RPT-§16.2 — bind the forwarded echo-test ports to
    # loopback; the old `tcp::5555` exposed the guest echo service to the
    # whole LAN.
    -netdev user,id=n0,hostfwd=tcp:127.0.0.1:5555-:7,hostfwd=udp:127.0.0.1:5556-:7
  )
  echo "==> 网络: virtio-net + user netdev (127.0.0.1 tcp:5555->guest:7, udp:5556->guest:7)"
fi

# NVMe
if [[ $NVME -eq 1 ]]; then
  [[ -f "$NVME_IMG" ]] || { echo "==> 创建 NVMe 镜像 $NVME_IMG (64M)"; qemu-img create -f raw "$NVME_IMG" 64M >/dev/null; }
  QEMU_ARGS+=(
    -drive file="$NVME_IMG",if=none,id=d0
    -device nvme,drive=d0,serial=T0
  )
  echo "==> NVMe: $NVME_IMG"
fi

# S5: ext2 root disk (virtio-blk; fs.c mounts it when cmdline says root=ext2)
if [[ $DISK -eq 1 ]]; then
  QEMU_ARGS+=( -drive file="$DISK_IMG",format=raw,if=virtio )
  echo "==> ext2 disk: $DISK_IMG (if=virtio)"
fi

# 引导方式
case "$BOOT" in
  uefi)
    [[ -f "$OVMF_CODE" && -f "$OVMF_VARS_SRC" ]] || { echo "错误: 找不到 OVMF 固件 (需安装 ovmf)"; exit 1; }
    [[ -f "$OVMF_VARS" ]] || cp "$OVMF_VARS_SRC" "$OVMF_VARS"
    QEMU_ARGS+=(
      -drive if=pflash,format=raw,readonly=on,file="$OVMF_CODE"
      -drive if=pflash,format=raw,file="$OVMF_VARS"
    )
    echo "==> 引导: UEFI (OVMF)"
    ;;
  multiboot)
    echo "==> 引导: Multiboot (GRUB BIOS)"
    ;;
esac

QEMU_ARGS+=( -cdrom "$ISO" )

# 显示模式
if [[ $GUI -eq 0 ]]; then
  QEMU_ARGS+=( -nographic -no-reboot )
fi

echo "==> 启动: ${QEMU_ARGS[*]}"
exec "${QEMU_ARGS[@]}"
