#!/usr/bin/env python3
# mkclk.py <lun-sdb.img> <ect_off> <out> - blob struct clock_table (write_clk_table_to_shmem)
import sys,struct,subprocess,ast
out=subprocess.check_output([sys.executable,sys.argv[0].replace('mkclk.py','ect.py'),sys.argv[1],sys.argv[2]],text=True)
lv={}
for l in out.splitlines():
    if 'levels=' in l: lv[l.split()[0]]=ast.literal_eval(l.split(': ',1)[1])
tabs=[('CL0','dvfs_cpucl0'),('CL1','dvfs_cpucl1'),('MIF','dvfs_mif'),('INT','dvfs_int')]
b=b'CT0\0'+struct.pack('<I',len(tabs))
for n,k in tabs: b+=n.encode().ljust(4,b'\0')+struct.pack('<I',len(lv[k]))
for n,k in tabs: b+=struct.pack('<%dI'%len(lv[k]),*reversed(lv[k]))   # freq[] rosnaco jak vendor
open(sys.argv[3],'wb').write(b); print(len(b),'B', [(n,len(lv[k])) for n,k in tabs])
