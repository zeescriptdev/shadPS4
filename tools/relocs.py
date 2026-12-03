import os
import sys,struct
sys.path.insert(0,sys.argv[1])
from self import load
d,m=load(os.environ.get('RE4_EBOOT','/Users/zee/Games/CUSA33388/eboot.bin'))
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
rela=dlfile+tags[0x6100002f][0]; n=tags[0x61000031][0]//24
want=set(int(x,16) for x in sys.argv[2:])
lo=min(want)-0x80; hi=max(want)+0x80
allr={}
for i in range(n):
    r_off,r_info,r_add=struct.unpack_from('<QQq',d,rela+i*24)
    if r_add in want: print("ptr to",hex(r_add),"at",hex(r_off))
