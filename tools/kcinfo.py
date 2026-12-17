import struct, sys
LC_SEGMENT_64=0x19; LC_SYMTAB=0x2; LC_DYSYMTAB=0xb; LC_FILESET_ENTRY=0x80000035; LC_DYLD_CHAINED_FIXUPS=0x80000034
def lcs(d, off):
    magic,cpu,sub,ft,ncmds,size,flags,res=struct.unpack_from('<IiiIIIII',d,off)
    p=off+32; out=[]
    for i in range(ncmds):
        cmd,cs=struct.unpack_from('<II',d,p); out.append((cmd,p,cs)); p+=cs
    return ft,out
d=open(sys.argv[1],'rb').read()
ft,L=lcs(d,0)
print('filetype',hex(ft),'ncmds',len(L))
for cmd,p,cs in L:
    if cmd==LC_SEGMENT_64:
        name=d[p+8:p+24].rstrip(b'\0').decode(); vm,vs,fo,fs=struct.unpack_from('<QQQQ',d,p+24)
        print('SEG',name,hex(vm),hex(vs),hex(fo),hex(fs))
    elif cmd==LC_FILESET_ENTRY:
        vm,fo,so=struct.unpack_from('<QQI',d,p+8); n=d[p+so:p+cs].split(b'\0')[0].decode()
        if len(sys.argv)<3 or any(k in n for k in sys.argv[2].split(',')): print('ENTRY',n,hex(vm),hex(fo))
    else:
        print('LC',hex(cmd),cs, struct.unpack_from('<II',d,p+8) if cs>=16 else '')
