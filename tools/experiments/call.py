import struct,time,os,sys
raw="/home/user/cp/rx/umts_ipc0.bin"; ctl="/home/user/cp/modemd.ctl"
num=sys.argv[1].encode(); hold=int(sys.argv[2]) if len(sys.argv)>2 else 25
data=struct.pack("<H",0x0100)+bytes([0,len(num),0x11 if num[:1]==b"+" else 0x21])+num.ljust(86,b"\0")+b"\0"
assert len(data)==92
start=os.path.getsize(raw)
open(ctl,"w").write("0201 exec %s\n"%data.hex())
t0=time.time(); seen=0; released=False
while time.time()-t0<hold+8:
    time.sleep(0.5)
    d=open(raw,"rb").read()[start:]; i=0; k=0
    while i+12<=len(d):
        t,n=struct.unpack_from("<dI",d,i); b=d[i+12:i+12+n]; i+=12+n
        if len(b)<7: continue
        if b[4]==2 or (b[4]==0x80 and b[7]==2) or b[4]==0x0d:
            k+=1
            if k>seen: print("%5.1fs %02x%02x typ=%d %s"%(t-t0,b[4],b[5],b[6],b[7:30].hex())); seen=k
    if not released and time.time()-t0>hold:
        open(ctl,"w").write("0203 exec\n"); released=True; print("-> rozlaczam (CALL_RELEASE)")
