import struct,time,os,sys
raw="/home/user/cp/rx/umts_ipc0.bin"
code=sys.argv[1] if len(sys.argv)>1 else "*132#"
def pack7(s):
    bits=0;n=0;out=bytearray()
    for ch in s.encode():
        bits|=(ch&0x7f)<<n; n+=7
        while n>=8: out.append(bits&0xff); bits>>=8; n-=8
    if n: out.append(bits&0xff)
    return bytes(out)
def unpack7(b,cnt=None):
    bits=0;n=0;out=[]
    for x in b:
        bits|=x<<n; n+=8
        while n>=7: out.append(bits&0x7f); bits>>=7; n-=7
    s="".join(chr(c) if 32<=c<127 or c==10 else ("@" if c==0 else "?") for c in out)
    return s.rstrip("\r\x00")
p=code.encode() if os.environ.get("ASCII") else pack7(code)
data=bytes([int(os.environ.get("ST","1")),int(os.environ.get("DCS","15")),len(p)])+p
data=data.ljust(192-7,b"\0")
start=os.path.getsize(raw)
open("/home/user/cp/modemd.ctl","w").write("0c08 exec %s\n"%data.hex())
for _ in range(12):
    time.sleep(1)
    d=open(raw,"rb").read()[start:]; i=0; got=False
    while i+12<=len(d):
        t,n=struct.unpack_from("<dI",d,i); b=d[i+12:i+12+n]; i+=12+n
        if len(b)>=12 and b[4]==0x80 and b[5]==1: print("RES dla %02x%02x: %s"%(b[7],b[8],b[10:12].hex()))
        if len(b)>=10 and b[4]==0x0c:
            st,dcs,l=b[7],b[8],b[9]; m=b[10:10+l] if l else b[10:]
            if dcs in (0x48,0x08) or dcs&0x0c==0x08: txt=m.decode("utf-16-be","replace")
            else: txt=unpack7(m)
            print("USSD %02x%02x typ=%d stan=%d dcs=0x%02x:"%(b[4],b[5],b[6],st,dcs), txt); got=True
    if got: break
