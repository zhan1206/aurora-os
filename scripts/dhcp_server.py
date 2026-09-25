#!/usr/bin/env python3
# 手动网络对端：处理 QEMU socket 后端（4 字节长度前缀 + 以太网帧）
import socket, struct, sys, time

def csum(data):
    if len(data) % 2:
        data += b'\x00'
    s = 0
    for i in range(0, len(data), 2):
        s += (data[i] << 8) + data[i+1]
    while s >> 16:
        s = (s & 0xffff) + (s >> 16)
    return (~s) & 0xffff

conn = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
conn.connect(('127.0.0.1', 1234))
print('已连接', flush=True)

GUEST_MAC = b'\x52\x54\x00\x12\x34\x56'
HOST_MAC = b'\x52\x54\x00\x12\x34\x57'  # 伪 host MAC
HOST_IP = bytes([10, 0, 2, 2])

def send_frame(frame):
    conn.sendall(struct.pack('>I', len(frame)) + frame)

buf = b''
while True:
    try:
        data = conn.recv(65536)
    except socket.timeout:
        continue
    if not data:
        break
    buf += data
    while len(buf) >= 4:
        flen = struct.unpack('>I', buf[0:4])[0]
        if flen < 14 or flen > 65536:
            buf = buf[1:]
            continue
        if len(buf) < 4 + flen:
            break
        pkt = buf[4:4+flen]
        buf = buf[4+flen:]
        et = struct.unpack('>H', pkt[12:14])[0]
        if et == 0x0806:  # ARP
            op = struct.unpack('>H', pkt[20:22])[0]
            spa = pkt[28:32]
            tpa = pkt[38:42]
            print(f'收到 ARP op={op} {spa.hex()}->{tpa.hex()}', flush=True)
            if op == 1:
                # ARP request，响应 reply
                reply = bytearray(pkt)
                reply[0:6] = pkt[6:12]      # dst = src
                reply[6:12] = HOST_MAC       # src = host
                reply[20:22] = struct.pack('>H', 2)  # op=reply
                reply[28:32] = tpa           # spa = 目标 IP（host 的 IP？）
                reply[38:42] = spa           # tpa = 请求方 IP
                # 修正：reply 的 spa 应该是 host IP，但这里简化
                reply[28:32] = HOST_IP
                send_frame(bytes(reply))
                print(f'响应 ARP reply {tpa.hex()}', flush=True)
        elif et == 0x0800 and len(pkt) >= 42 and pkt[23] == 17:  # UDP
            sport = struct.unpack('>H', pkt[34:36])[0]
            dport = struct.unpack('>H', pkt[36:38])[0]
            dhcp = pkt[42:]
            xid = struct.unpack('>I', dhcp[4:8])[0] if len(dhcp) >= 8 else 0
            msgtype = None
            if len(dhcp) >= 243:
                opts = dhcp[240:]
                i = 0
                while i < len(opts):
                    t = opts[i]
                    if t == 255: break
                    if t == 0: i += 1; continue
                    l = opts[i+1]
                    if t == 53: msgtype = opts[i+2]
                    i += 2 + l
            print(f'收到 UDP {sport}->{dport} xid=0x{xid:08x} dhcp_type={msgtype}', flush=True)
            if sport == 68 and dport == 67 and msgtype == 1:
                # DHCP DISCOVER -> OFFER
                offer = bytearray(pkt)
                offer[0:6] = b'\xff\xff\xff\xff\xff\xff'
                offer[6:12] = HOST_MAC
                offer[26:30] = HOST_IP
                offer[30:34] = b'\xff\xff\xff\xff'
                offer[24:26] = b'\x00\x00'
                offer[34:36] = struct.pack('>H', 67)
                offer[36:38] = struct.pack('>H', 68)
                offer[40:42] = b'\x00\x00'
                offer[42] = 2  # BOOTREPLY
                offer[42+16:42+20] = bytes([10,0,2,15])  # yiaddr
                offer[42+240] = 53
                offer[42+241] = 1
                offer[42+242] = 2  # OFFER
                offer[24:26] = b'\x00\x00'
                offer[24:26] = struct.pack('>H', csum(offer[14:34]))
                offer[40:42] = b'\x00\x00'  # UDP 校验和置 0（guest 接受）
                print(f'响应 DHCP OFFER xid=0x{xid:08x}', flush=True)
                send_frame(bytes(offer))
