import os,sys,struct,re
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from self import load
from capstone import Cs,CS_ARCH_X86,CS_MODE_64
d,m=load(os.environ.get('RE4_EBOOT','eboot.bin'))
off=m[0][0]; code=d[off:off+m[0][1]]
md=Cs(CS_ARCH_X86,CS_MODE_64)
nseg,=struct.unpack_from('<H',d,0x18); elf=0x20+nseg*32
phoff,=struct.unpack_from('<Q',d,elf+0x20); phnum,=struct.unpack_from('<H',d,elf+0x38)
phs=[struct.unpack_from('<IIQQQQQQ',d,elf+phoff+i*56) for i in range(phnum)]
dl=[x for x in m if x[3]==0x61000000][0]; dlfile=dl[0]
dlph=[p for p in phs if p[0]==0x61000000][0]; dyn=[p for p in phs if p[0]==2][0]
o=dlfile+(dyn[2]-dlph[2]); tags={}
while True:
    t,v=struct.unpack_from('<qQ',d,o); o+=16
    if t==0: break
    tags.setdefault(t,[]).append(v)
strtab=dlfile+tags[0x61000035][0]; symtab=dlfile+tags[0x61000039][0]
jmprel=dlfile+tags[0x61000029][0]; njmp=tags[0x6100002d][0]//24
got={}
for i in range(njmp):
    r_off,r_info,r_add=struct.unpack_from('<QQq',d,jmprel+i*24)
    st_name,=struct.unpack_from('<I',d,symtab+(r_info>>32)*24)
    e=d.index(b'\0',strtab+st_name); got[r_off]=d[strtab+st_name:e].decode().split('#')[0]
rela=dlfile+tags[0x6100002f][0]; nrela=tags[0x61000031][0]//24
_rel=None
def relmap():
    global _rel
    if _rel is None:
        _rel={}
        for i in range(nrela):
            r_off,r_info,r_add=struct.unpack_from('<QQq',d,rela+i*24)
            _rel[r_off]=r_add
    return _rel
def stubname(a):
    if code[a:a+2]==b'\xff\x25':
        rel,=struct.unpack_from('<i',code,a+2); return got.get(a+6+rel)
def fn(a): return code.rfind(b'\x55\x48\x89\xe5',0,a)
def dis(s,n=0x200,maxi=80):
    out=[]
    for i in md.disasm(code[s:s+n],s):
        if 'nop' in i.mnemonic: continue
        t=f"{i.address:#x} {i.mnemonic} {i.op_str}"
        if i.mnemonic=='call' and i.op_str.startswith('0x'):
            nm=stubname(int(i.op_str,16))
            if nm: t+=f"   ; import {nm}"
        out.append(t)
        if len(out)>=maxi or (i.mnemonic=='ret'): break
    return out
def ripwriters(target):
    res=[]
    for mm in re.finditer(rb'[\x48\x4c]\x89[\x05\x0d\x15\x1d\x25\x2d\x35\x3d]',code):
        a=mm.start(); rel,=struct.unpack_from('<i',code,a+3)
        if a+7+rel==target: res.append(a)
    return res
