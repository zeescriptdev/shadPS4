import os
import sys,re
sys.path.insert(0,sys.argv[1])
from self import load,file2va
from capstone import Cs,CS_ARCH_X86,CS_MODE_64
d,m=load(os.environ.get('RE4_EBOOT','/Users/zee/Games/CUSA33388/eboot.bin'))
for off,sz,va,t,pid in m: print("seg",pid,hex(t),"file",hex(off),"size",hex(sz),"va",hex(va))
md=Cs(CS_ARCH_X86,CS_MODE_64)
val=int(sys.argv[2],16)
pat=val.to_bytes(8,'little')
for mm in re.finditer(re.escape(pat),d):
    h=mm.start()
    if not(d[h-2] in(0x48,0x49) and 0xb8<=d[h-1]<=0xbf): continue
    fo=h-2; va=file2va(m,fo)
    print("== insn va",hex(va) if va is not None else None,"file",hex(fo))
    if '-v' in sys.argv and va is not None:
        code=d[fo:fo+40]
        for i,ins in zip(range(6),md.disasm(code,va)):
            print("   ",hex(ins.address),ins.mnemonic,ins.op_str)
