import os
import sys,struct,re
sys.path.insert(0,sys.argv[1])
from self import load
from capstone import Cs,CS_ARCH_X86,CS_MODE_64
d,m=load(os.environ.get('RE4_EBOOT','/Users/zee/Games/CUSA33388/eboot.bin'))
off,sz,_,_,_=m[0]; code=d[off:off+sz]
got=int(sys.argv[2],16)
stubs=[]
for mm in re.finditer(b'\xff\x25',code):
    a=mm.start(); rel,=struct.unpack_from('<i',code,a+2)
    if a+6+rel==got: stubs.append(a)
print("stubs",[hex(s) for s in stubs])
md=Cs(CS_ARCH_X86,CS_MODE_64)
sites=[]
for s in stubs:
    for mm in re.finditer(b'[\xe8\xe9]',code):
        a=mm.start(); rel,=struct.unpack_from('<i',code,a+1)
        if a+5+rel==s: sites.append(a)
print("call sites",len(sites))
for a in sites:
    ins=list(md.disasm(code[a-0x60:a+5],a-0x60))
    txt=[f"{i.address:#x} {i.mnemonic} {i.op_str}" for i in ins][-14:]
    flag=[t for t in txt if ('ecx, 0x10' in t)]
    print("== site",hex(a),"FIXED?" if flag else "")
    if '-v' in sys.argv or flag:
        for t in txt: print("   ",t)
