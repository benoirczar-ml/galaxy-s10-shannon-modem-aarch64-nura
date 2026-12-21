import struct,time,os,sys
raw="/home/user/cp/rx/umts_ipc0.bin"; ctl="/home/user/cp/modemd.ctl"
apn=(sys.argv[1] if len(sys.argv)>1 else "internet").encode()
cid=1
define=bytes([1,cid,2])+apn.ljust(142-3,b"\0")
act=bytes([1,cid,0,0,0,0]).ljust(241,b"\0")
start=os.path.getsize(raw)
def send(line): open(ctl,"w").write(line+"\n"); time.sleep(0.8)
pass
send("0d01 set "+define.hex())
send("0d04 set "+act.hex())
time.sleep(8)
d=open(raw,"rb").read()[start:]; i=0; t0=None
while i+12<=len(d):
    t,n=struct.unpack_from("<dI",d,i); b=d[i+12:i+12+n]; i+=12+n
    if len(b)<7: continue
    t0=t0 or t
    if b[4]==0x0d or (b[4]==0x80 and b[7]==0x0d):
        print("%5.1f %02x%02x typ=%d %s"%(t-t0,b[4],b[5],b[6],b[7:80].hex()))
