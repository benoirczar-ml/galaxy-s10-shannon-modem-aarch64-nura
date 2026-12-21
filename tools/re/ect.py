#!/usr/bin/env python3
# ect.py <obraz> <offset PARA> - wypisuje domeny DVFS z ECT (format ect_parser.c)
import sys,struct
d=open(sys.argv[1],'rb').read(); base=int(sys.argv[2])
def u32(a): return struct.unpack_from('<I',d,a)[0]
def sstr(a):
    n=u32(a)+1; s=d[a+4:a+4+n].split(b'\0')[0].decode(); a+=4
    a+= n if n%4==0 else n+4-n%4
    return s,a
a=base; sign=d[a:a+4]; ver=d[a+4:a+8]; total=u32(a+8); nh=u32(a+12); a+=16
print('ECT',sign,ver,'size',total,'blocks',nh)
blocks={}
for i in range(nh):
    name,a=sstr(a); off=u32(a); a+=4; blocks[name]=off
print(list(blocks))
h=base+blocks['DVFS']; pv=u32(h); v=u32(h+4); nd=u32(h+8); a=h+12
doms=[]
for i in range(nd):
    name,a=sstr(a); off=u32(a); a+=4; doms.append((name,off))
out={}
for name,off in doms:
    p=h+off; mx,mn=u32(p),u32(p+4); p+=8
    if pv>=2: p+=8
    mode=1
    if pv>=3: mode=u32(p); p+=4
    nc,nl=u32(p),u32(p+4); p+=8
    if mode==2: p+=4*nc
    else:
        for c in range(nc): _,p=sstr(p)
    lv=[u32(p+8*k) for k in range(nl)]
    out[name]=lv
    print(f'{name:14} pv={pv} mode={mode} max={mx} min={mn} levels={nl}: {lv}')
