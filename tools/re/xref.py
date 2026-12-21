#!/usr/bin/env python3
# xref.py <cbd> <tekst|0xADDR> [przed] [po]  - kontekst odwolan do tekstu/adresu
import sys, re, subprocess, capstone
path=sys.argv[1]; key=sys.argv[2]; before=int(sys.argv[3]) if len(sys.argv)>3 else 60; after=int(sys.argv[4]) if len(sys.argv)>4 else 20
d=open(path,'rb').read()
def sec(name):
    for l in subprocess.check_output(['readelf','-SW',path],text=True).splitlines():
        p=l.split()
        if name in p:
            i=p.index(name); return int(p[i+2],16),int(p[i+3],16),int(p[i+4],16)
ta,to,ts=sec('.text'); ra,ro,rs=sec('.rodata'); pa,po,ps=sec('.plt')
# PLT -> nazwa
got2name={}
for l in subprocess.check_output(['readelf','-rW',path],text=True).splitlines():
    p=l.split()
    if len(p)>=5 and 'JUMP_SLOT' in l: got2name[int(p[0],16)]=p[4].split('@')[0]
# dynsym: nazwy funkcji eksportowanych
fn_names={}
for l in subprocess.check_output(['readelf','-W','--dyn-syms',path],text=True).splitlines():
    q=l.split()
    if len(q)>=8 and q[3]=='FUNC' and q[1]!='0000000000000000': fn_names[int(q[1],16)]=q[7]
# dynsym end
md=capstone.Cs(capstone.CS_ARCH_ARM64,capstone.CS_MODE_ARM); md.skipdata=True
plt={}
ins=list(md.disasm(d[po:po+ps],pa))
for i in range(len(ins)-1):
    a,b=ins[i],ins[i+1]
    if a.mnemonic=='adrp' and b.mnemonic=='ldr':
        pg=int(a.op_str.split('#')[1],16); m=re.search(r'#(0x[0-9a-f]+)\]',b.op_str)
        if m and pg+int(m.group(1),16) in got2name: plt[a.address]=got2name[pg+int(m.group(1),16)]
def cstr(a):
    if ra<=a<ra+rs:
        o=a-ra+ro; e=d.index(b'\0',o); s=d[o:e]
        try: return s.decode()
        except: return None
    return None
text=list(md.disasm(d[to:to+ts],ta))
regs={}; ann=[]
for i in text:
    note=''
    if i.mnemonic=='adrp':
        r=i.op_str.split(',')[0]; regs[r]=int(i.op_str.split('#')[1],16)
    elif i.mnemonic=='add' and i.op_str.count('#')==1:
        p=[x.strip() for x in i.op_str.split(',')]
        if len(p)==3 and p[2].startswith('#') and p[1] in regs:
            v=regs[p[1]]+int(p[2].lstrip('#'),0); regs[p[0]]=v
            s=cstr(v); note=f'  ; 0x{v:x}'+(f' "{s[:70]}"' if s else '')
    elif i.mnemonic=='bl':
        t=int(i.op_str.lstrip('#'),16); note=f'  ; {plt.get(t, fn_names.get(t, "fn_%x"%t))}'
    ann.append((i,note))
if key.startswith('@'):
    a=int(key[1:],16); k0=[k for k,(i,n) in enumerate(ann) if i.address==a][0]
    for i,n in ann[k0:k0+before]:
        print(f'{i.address:6x}: {i.mnemonic:6} {i.op_str}{n}')
    sys.exit()
hits=[k for k,(i,n) in enumerate(ann) if (key.startswith('0x') and (f'0x{int(key,16):x}' in n.split('"')[0] or i.op_str.endswith(key))) or (not key.startswith('0x') and key in n)]
for h in hits:
    print(f'===== hit @0x{ann[h][0].address:x}')
    for i,n in ann[max(0,h-before):h+after]:
        print(f'{i.address:6x}: {i.mnemonic:6} {i.op_str}{n}')
