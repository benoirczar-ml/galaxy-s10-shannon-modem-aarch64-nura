import capstone,struct,subprocess,sys
d=open(sys.argv[1],"rb").read()
nm=[l.split() for l in subprocess.run(["nm","-D","--defined-only","-S",sys.argv[1]],capture_output=True,text=True).stdout.splitlines() if len(l.split())==4]
names={int(a,16):n for a,s,t,n in nm}
md=capstone.Cs(capstone.CS_ARCH_ARM64,capstone.CS_MODE_ARM)
phoff=struct.unpack_from("<Q",d,0x20)[0]; n=struct.unpack_from("<H",d,0x38)[0]
segs=[struct.unpack_from("<IIQQQQQQ",d,phoff+i*56) for i in range(n)]
for key in sys.argv[2:]:
    a,s,t,nmx=[x for x in nm if key in x[3]][0]; a=int(a,16); l=int(s,16)
    for tt,fl,off,va,pa,fs,ms,al in segs:
        if tt==1 and va<=a<va+fs: delta=va-off
    print("==",nmx[:90],l)
    for ins in md.disasm(d[a-delta:a-delta+l],a):
        if ins.mnemonic in ("stp","ldp","nop","adrp","ret") : continue
        if ins.mnemonic.startswith(("ld",)) and "x29" in ins.op_str: pass
        x=names.get(int(ins.op_str[1:],16),"")[:50] if ins.mnemonic=="bl" else ""
        if ins.mnemonic.startswith(("st","mov","bl","csel","cinc","cset","and","orr","cmp","tst","sub","add","ld","ubfx","lsr","lsl","rev","b.","cb","tb")):
            print(hex(ins.address)[-5:],ins.mnemonic,ins.op_str,x)
