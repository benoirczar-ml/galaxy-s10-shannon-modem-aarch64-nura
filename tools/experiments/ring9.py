import struct,os,time,sys
sys.argv=[sys.argv[0]]
exec(open("/home/user/cp/pstest2.py").read().split("for pkt in")[0])
M="/sys/kernel/debug/s5000ap_ctrl/ipc_mem"
fd=os.open(M,os.O_RDWR)
def rd(off,n): return os.pread(fd,n,off)
def wr(off,b): os.pwrite(fd,b,off)
ver,num,rbps=struct.unpack("<III",rd(0x800,12))
rb=0x800+12
ul_rbd,ul_sbdv,dl_rbd,dl_sbdv=struct.unpack("<IIII",rd(rb+16*9,16))
ch,res,dire,sig,mask,length,rid,bsz,poff=struct.unpack("<HHHHIHHHH",rd(ul_rbd,20))
print("ring9 UL: ch",ch,"len",length,"bsz",bsz,"id",rid)
rp=struct.unpack("<H",rd(rbps+2*9,2))[0]; wp=struct.unpack("<H",rd(rbps+2*(num+9),2))[0]
print("rp",rp,"wp",wp)
pkts=[ip(17,dns,"8.8.8.8",21), ip(6,syn,"1.1.1.1",22)]
for p in pkts:
    addr=struct.unpack("<I",rd(ul_sbdv+4*wp,4))[0]
    frame=bytes([0xF8,10])+struct.pack("<H",4+len(p))+p
    wr(addr,frame); wr(ul_sbdv+4*length+4*wp,struct.pack("<I",len(frame)))
    wp=(wp+1)%length
    wr(rbps+2*(num+9),struct.pack("<H",wp))
os.close(fd)
# dzwonek: zwykly ps_tx (ring 8) wola SBD_SEND_DATA
with open("/sys/kernel/debug/s5000ap_link/ps_tx","wb",buffering=0) as o: o.write(bytes([10])+ip(1,struct.pack("!BBHHH",8,0,0xf7bd,0x4242,1),"8.8.8.8",23))
time.sleep(4)
print(open("/sys/kernel/debug/s5000ap_link/ps_dump").read())
