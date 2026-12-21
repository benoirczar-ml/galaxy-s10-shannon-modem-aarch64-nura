import struct,time,os,sys
raw="/home/user/cp/rx/umts_ipc0.bin"; ctl="/home/user/cp/modemd.ctl"
start=os.path.getsize(raw)
for line in sys.argv[1:]:
    open(ctl,"w").write(line+"\n"); time.sleep(1.0)
time.sleep(1)
d=open(raw,"rb").read()[start:]; i=0
while i+12<=len(d):
    t,n=struct.unpack_from("<dI",d,i); b=d[i+12:i+12+n]; i+=12+n
    if len(b)>=7 and (b[4]==0x0d or (b[4]==0x80 and b[7]==0x0d)):
        print("%02x%02x typ=%d len=%d %s"%(b[4],b[5],b[6],len(b)-7,b[7:140].hex()))
