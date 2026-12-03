import os
import sys,struct
sys.path.insert(0,sys.argv[1])
from self import load
d,m=load(os.environ.get('RE4_EBOOT','/Users/zee/Games/CUSA33388/eboot.bin'))
nseg,=struct.unpack_from('<H',d,0x18); elf=0x20+nseg*32
phoff,=struct.unpack_from('<Q',d,elf+0x20); phnum,=struct.unpack_from('<H',d,elf+0x38)
phs=[struct.unpack_from('<IIQQQQQQ',d,elf+phoff+i*56) for i in range(phnum)]
for i,p in enumerate(phs): print(i,hex(p[0]),"off",hex(p[2]),"va",hex(p[3]),"fsz",hex(p[5]))
dl=[x for x in m if x[3]==0x61000000][0]; dlfile=dl[0]
dlph=[p for p in phs if p[0]==0x61000000][0]
dyn=[p for p in phs if p[0]==2][0]
dynfile=dlfile+(dyn[2]-dlph[2])
tags={}
o=dynfile
while True:
    t,v=struct.unpack_from('<qQ',d,o); o+=16
    if t==0: break
    tags.setdefault(t,[]).append(v)
STRTAB,STRSZ,SYMTAB,JMPREL,PLTRELSZ=0x61000035,0x61000037,0x61000039,0x61000029,0x6100002d
strtab=dlfile+tags[STRTAB][0]; symtab=dlfile+tags[SYMTAB][0]
jmprel=dlfile+tags[JMPREL][0]; n=tags[PLTRELSZ][0]//24
for i in range(n):
    r_off,r_info,r_add=struct.unpack_from('<QQq',d,jmprel+i*24)
    si=r_info>>32
    st_name,=struct.unpack_from('<I',d,symtab+si*24)
    e=d.index(b'\0',strtab+st_name); name=d[strtab+st_name:e].decode()
    if name.split('#')[0] in sys.argv[2:]: print("GOT",hex(r_off),name)
