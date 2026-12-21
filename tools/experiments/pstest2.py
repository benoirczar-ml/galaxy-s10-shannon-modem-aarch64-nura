import struct,socket,time
SRC=socket.inet_aton("10.0.0.2")
def csum(b):
    if len(b)%2: b+=b"\0"
    s=sum(struct.unpack("!%dH"%(len(b)//2),b)); s=(s>>16)+(s&0xffff); s+=s>>16; return (~s)&0xffff
def ip(proto,payload,dst,ident):
    D=socket.inet_aton(dst)
    h=struct.pack("!BBHHHBBH4s4s",0x45,0,20+len(payload),ident,0x4000,64,proto,0,SRC,D)
    return h[:10]+struct.pack("!H",csum(h))+h[12:]+payload
def l4(proto,seg,dst,cpos):
    ph=SRC+socket.inet_aton(dst)+struct.pack("!BBH",0,proto,len(seg)); c=csum(ph+seg)
    return seg[:cpos]+struct.pack("!H",c)+seg[cpos+2:]
q=struct.pack("!HHHHHH",0x4321,0x0100,1,0,0,0)+b"\x07example\x03com\x00"+struct.pack("!HH",1,1)
dns=l4(17,struct.pack("!HHHH",40001,53,8+len(q),0)+q,"8.8.8.8",6)
syn=l4(6,struct.pack("!HHIIBBHHH",40002,80,1000,0,5<<4,0x02,65535,0,0),"1.1.1.1",16)
syn2=l4(6,struct.pack("!HHIIBBHHH",40003,80,2000,0,5<<4,0x02,65535,0,0),"212.2.96.51",16)
for pkt in (ip(17,dns,"8.8.8.8",11), ip(6,syn,"1.1.1.1",12), ip(6,syn2,"212.2.96.51",13)):
    with open("/sys/kernel/debug/s5000ap_link/ps_tx","wb",buffering=0) as o: o.write(bytes([10])+pkt)
    time.sleep(0.3)
time.sleep(4)
print(open("/sys/kernel/debug/s5000ap_link/ps_dump").read())
