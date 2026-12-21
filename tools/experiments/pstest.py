import struct,socket,time,sys
SRC=socket.inet_aton(sys.argv[1] if len(sys.argv)>1 else "10.0.0.2"); DST=socket.inet_aton("212.2.96.51")
def csum(b):
    if len(b)%2: b+=b"\0"
    s=sum(struct.unpack("!%dH"%(len(b)//2),b)); s=(s>>16)+(s&0xffff); s+=s>>16; return (~s)&0xffff
def ip(proto,payload,ident):
    h=struct.pack("!BBHHHBBH4s4s",0x45,0,20+len(payload),ident,0x4000,64,proto,0,SRC,DST)
    h=h[:10]+struct.pack("!H",csum(h))+h[12:]; return h+payload
q=struct.pack("!HHHHHH",0x1234,0x0100,1,0,0,0)+b"".join(bytes([len(x)])+x for x in [b"google",b"com"])+b"\0"+struct.pack("!HH",1,1)
udp=struct.pack("!HHHH",40000,53,8+len(q),0)+q
ph=SRC+DST+struct.pack("!BBH",0,17,len(udp)); c=csum(ph+udp); udp=udp[:6]+struct.pack("!H",c or 0xffff)+udp[8:]
icmp=struct.pack("!BBHHH",8,0,0,0x4242,1)+b"s10-linux-test!!"; icmp=icmp[:2]+struct.pack("!H",csum(icmp))+icmp[4:]
f="/sys/kernel/debug/s5000ap_link/ps_tx"
for pkt in (ip(17,udp,1), ip(1,icmp,2)):
    with open(f,"wb",buffering=0) as o: o.write(bytes([10])+pkt)
    time.sleep(0.3)
time.sleep(3)
print(open("/sys/kernel/debug/s5000ap_link/ps_dump").read())
