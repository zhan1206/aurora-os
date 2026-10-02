#!/usr/bin/env python3
"""验证修复后的算法（网络字节序累加 + 结果转存表示）能否产生正确线上校验和。
数据直接取自 netcap.pcap 中的真实 DISCOVER。"""
import struct

data = open("/mnt/d/自制操作系统/netcap.pcap", "rb").read()
# 找第一个 0x0800 帧
off = 24
frame = None
while off + 16 <= len(data):
    ts, tus, caplen, origlen = struct.unpack_from("<IIII", data, off)
    off += 16
    f = data[off:off+caplen]
    off += caplen
    if len(f) > 14 and struct.unpack_from(">H", f, 12)[0] == 0x0800:
        frame = f
        break

ip = frame[14:]
ihl = (ip[0] & 0xF) * 4
saddr, daddr = ip[12:16], ip[16:20]
uh = bytearray(ip[ihl:])
ulen = struct.unpack_from(">H", uh, 2)[0]
udp = uh[:ulen]
udp[6:8] = b"\x00\x00"          # 清零校验和字段，模拟发送前的状态
saved_wire = struct.unpack_from(">H", uh, 6)[0]

def fold(s):
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return s & 0xFFFF

def fixed_algo(src, dst, proto, payload):
    """完全按修复后 net.c 的逻辑：大端字组装 → 折叠 → 取反 → 字节交换"""
    pseudo = src + dst + b"\x00" + bytes([proto]) + struct.pack(">H", len(payload))
    s = 0
    b = pseudo + payload
    for i in range(0, len(b) - 1, 2):
        s += (b[i] << 8) | b[i+1]
    if len(b) & 1:
        s += b[-1] << 8
    s = fold(s)
    csum_be = (~s) & 0xFFFF
    # 返回“存储表示”：小端机上的 uint16_t = 低字节=BE高字节
    return ((csum_be & 0xFF) << 8) | ((csum_be >> 8) & 0xFF)

val = fixed_algo(saddr, daddr, 17, bytes(udp))
wire = bytes([val & 0xFF, (val >> 8) & 0xFF])   # 小端机内存布局 → 线上字节
print(f"sent src={'.'.join(map(str,saddr))} dst={'.'.join(map(str,daddr))} ulen={ulen}")
print(f"fixed algo value      = {val:#06x}")
print(f"wire bytes it produces= {wire.hex(' ')}")
print(f"IP-header-embedding   = #{'%04x' % val}  <- '校验和字段' 的线上十六进制")
print()
# 正确性判据：把该值放回校验和字段后，整包重算（BE）应得 0xFFFF
check = bytearray(udp)
check[6:8] = wire
pseudo = saddr + daddr + b"\x00\x11" + struct.pack(">H", ulen)
s = 0
b = pseudo + bytes(check)
for i in range(0, len(b) - 1, 2):
    s += (b[i] << 8) | b[i+1]
if len(b) & 1:
    s += b[-1] << 8
print(f"re-fold of full packet = {fold(s):#06x}  (0xffff => 校验和有效, QEMU 会接受)")
print(f"old on-wire value      = {saved_wire:#06x}")