import os
import sys,struct,re
sys.path.insert(0,sys.argv[1])
from self import load
from capstone import Cs,CS_ARCH_X86,CS_MODE_64
d,m=load(os.environ.get('RE4_EBOOT','/Users/zee/Games/CUSA33388/eboot.bin'))
off,sz,_,_,_=m[0]; code=d[off:off+sz]
t=int(sys.argv[2],16); md=Cs(CS_ARCH_X86,CS_MODE_64)
for mm in re.finditer(b'[\xe8\xe9]',code):
    a=mm.start(); rel,=struct.unpack_from('<i',code,a+1)
    if a+5+rel==t:
        print("== caller",hex(a))
        for i in list(md.disasm(code[a-0x50:a+5],a-0x50))[-12:]: print("   ",hex(i.address),i.mnemonic,i.op_str)
