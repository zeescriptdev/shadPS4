import os
import sys
sys.path.insert(0,sys.argv[1])
from self import load
from capstone import Cs,CS_ARCH_X86,CS_MODE_64
d,m=load(os.environ.get('RE4_EBOOT','/Users/zee/Games/CUSA33388/eboot.bin'))
off,sz,va0,t,pid=m[0]
a=int(sys.argv[2],16); b=int(sys.argv[3],16)
md=Cs(CS_ARCH_X86,CS_MODE_64)
for ins in md.disasm(d[off+a:off+b],a):
    print(hex(ins.address),ins.mnemonic,ins.op_str)
