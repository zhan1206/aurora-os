#!/usr/bin/env python3
"""解析 netcap.pcap，校验 DISCOVER 的 IP/UDP 校验和与 DHCP 字段"""
import struct, sys

path = sys.argv[1] if len(sys.argv) > 1 else r"D:\自制操作系统\netcap.pcap"
data = open(path, "rb").read()

# pcap global header
magic, vmaj, vmin, tz, sig, snap, link = struct.unpack_from("<IHHiIII", data, 0)
print(f"magic={magic:#x} link={link} snap={snap}")

off = 24
pktno = 0
while off + 16 <= len(data):
    ts, tus, caplen, origlen = struct.unpack_from("<IIII", data, off)
    off += 16
    frame = data[off:off+caplen]
    off += caplen
    pktno += 1
    print(f"\n--- packet #{pktno} caplen={caplen} ---")
    if caplen < 14:
        print("  too short"); continue
    dst = frame[0:6]; src = frame[6:12]; etype = struct.unpack_from(">H", frame, 12)[0]
    print(f"  eth dst={dst.hex(':')} src={src.hex(':')} type={etype:#06x}")
    if etype != 0x0800:
        print("  not IPv4"); continue
    ip = frame[14:]
    ihl = (ip[0] & 0xF) * 4
    ver_ihl, tos, totlen, ipid, frag, ttl, proto, ipcks, saddr, daddr = struct.unpack_from(">BBHHHBBH4s4s", ip, 0)
    s = ".".join(str(b) for b in saddr); d = ".".join(str(b) for b in daddr)
    print(f"  ip ver={ip[0]>>4} ihl={ihl} totlen={totlen} id={ipid} frag={frag:#06x} ttl={ttl} proto={proto}")
    print(f"  ip src={s} dst={d} csum={ipcks:#06x}")
    # verify IP checksum
    def csum(b):
        if len(b) % 2: b += b"\x00"
        total = 0
        for i in range(0, len(b), 2):
            total += (b[i] << 8) | b[i+1]
        while total >> 16:
            total = (total & 0xFFFF) + (total >> 16)
        return (~total) & 0xFFFF
    iphdr = ip[:ihl]
    print(f"  IP csum recomputed (with csum field) = {csum(iphdr):#06x} (0 => valid)")
    if proto == 17:
        uh = ip[ihl:]
        sport, dport, ulen, ucks = struct.unpack_from(">HHHH", uh, 0)
        print(f"  udp sport={sport} dport={dport} len={ulen} csum={ucks:#06x}")
        udp_full = uh[:ulen]
        # pseudo header
        pseudo = saddr + daddr + struct.pack(">BBH", 0, 17, ulen)
        v = csum(pseudo + udp_full)
        print(f"  UDP csum recomputed = {v:#06x} (0 => valid)")
        payload = udp_full[8:]
        if len(payload) >= 240:
            op, htype, hlen, hops = payload[0], payload[1], payload[2], payload[3]
            xid, secs, flags = struct.unpack_from(">IHH", payload, 4)
            ciaddr, yiaddr, siaddr, giaddr = (payload[12:16], payload[16:20], payload[20:24], payload[24:28])
            chaddr = payload[28:28+hlen]
            cookie = payload[236:240]
            print(f"  dhcp op={op} htype={htype} hlen={hlen} hops={hops} xid={xid:#x} secs={secs} flags={flags:#06x}")
            print(f"  dhcp ciaddr={ciaddr.hex('.')} yiaddr={yiaddr.hex('.')} siaddr={siaddr.hex('.')} giaddr={giaddr.hex('.')}")
            print(f"  dhcp chaddr={chaddr.hex(':')} cookie={cookie.hex()}")
            # options
            o = 240
            while o < len(payload):
                t = payload[o]
                if t == 255:
                    print(f"  opt END at {o}"); break
                if t == 0:
                    o += 1; continue
                ln = payload[o+1]
                val = payload[o+2:o+2+ln]
                print(f"  opt {t} len={ln} val={val.hex()} {val}")
                o += 2 + ln
            # trailing bytes after END
            tail = payload[o+1:]
            if tail:
                print(f"  trailing after END: {len(tail)} bytes: {tail.hex()}")