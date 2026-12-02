import struct,sys
def load(path):
    d=open(path,'rb').read()
    assert d[:4]==b'\x4f\x15\x3d\x1d'
    hdr_size,meta_size=struct.unpack_from('<HH',d,0x0c)
    file_size,=struct.unpack_from('<Q',d,0x10)
    nseg,=struct.unpack_from('<H',d,0x18)
    segs=[struct.unpack_from('<QQQQ',d,0x20+i*32) for i in range(nseg)]
    elf_off=0x20+nseg*32
    assert d[elf_off:elf_off+4]==b'\x7fELF',hex(elf_off)
    e_phoff,=struct.unpack_from('<Q',d,elf_off+0x20); e_phnum,=struct.unpack_from('<H',d,elf_off+0x38)
    phs=[struct.unpack_from('<IIQQQQQQ',d,elf_off+e_phoff+i*56) for i in range(e_phnum)]
    m=[]
    for fl,off,esz,dsz in segs:
        if not (fl & 0x800): continue
        pid=(fl>>20)&0xfff
        p=phs[pid]
        m.append((off,dsz,p[3],p[0],pid))
    return d,m
def file2va(m,fo):
    for off,sz,va,t,pid in m:
        if off<=fo<off+sz: return va+(fo-off)
    return None
