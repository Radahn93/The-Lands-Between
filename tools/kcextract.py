# Extract one kext from an x86_64 macOS kernel collection (MH_FILESET) into a standalone
# MH_KEXT_BUNDLE with chained fixups applied (pointers become plain absolute addresses).
#   python3 tools/kcextract.py <BootKernelExtensions.kc> <existing output folder> <bundle id> [<bundle id> ...]
# The output is Apple's code: use it to read, do not publish it.
import struct, sys, json
LC_SEGMENT_64=0x19; LC_SYMTAB=0x2; LC_DYSYMTAB=0xb; LC_FILESET_ENTRY=0x80000035; LC_DYLD_CHAINED_FIXUPS=0x80000034
def hdr_lcs(d, off):
    magic,cpu,sub,ft,ncmds,size,flags,res=struct.unpack_from('<IiiIIIII',d,off)
    p=off+32; out=[]
    for i in range(ncmds):
        cmd,cs=struct.unpack_from('<II',d,p); out.append((cmd,p,cs)); p+=cs
    return dict(magic=magic,cpu=cpu,sub=sub,ft=ft,ncmds=ncmds,size=size,flags=flags),out
def segs_of(d,L):
    S=[]
    for cmd,p,cs in L:
        if cmd==LC_SEGMENT_64:
            name=d[p+8:p+24].rstrip(b'\0').decode(); vm,vs,fo,fs=struct.unpack_from('<QQQQ',d,p+24)
            S.append(dict(name=name,vm=vm,vs=vs,fo=fo,fs=fs,p=p))
    return S
def kc_fixups(d):
    """yield (vmaddr_of_slot, target_vmaddr) for all chained rebases in the KC"""
    H,L=hdr_lcs(d,0); S=segs_of(d,L); base=min(s['vm'] for s in S if s['name']!='__LINKEDIT')  # x86_64 KC: targets are relative to the lowest segment (__HIB)
    for cmd,p,cs in L:
        if cmd==LC_DYLD_CHAINED_FIXUPS:
            doff,dsz=struct.unpack_from('<II',d,p+8)
    ver,starts_off,imp_off,sym_off,imp_cnt,imp_fmt,sym_fmt=struct.unpack_from('<7I',d,doff)
    so=doff+starts_off; segcnt=struct.unpack_from('<I',d,so)[0]
    offs=struct.unpack_from('<%dI'%segcnt,d,so+4)
    for si,o in enumerate(offs):
        if o==0: continue
        q=so+o
        size,psz,pfmt,segoff,maxv,pcnt=struct.unpack_from('<IHHQIH',d,q)
        starts=struct.unpack_from('<%dH'%pcnt,d,q+22)
        assert pfmt==11, pfmt  # DYLD_CHAINED_PTR_X86_64_KERNEL_CACHE, 1-byte stride
        seg_vm=S[si]['vm']; seg_fo=S[si]['fo']   # segment_offset is header-relative (wraps for __HIB)
        for pi,st in enumerate(starts):
            if st==0xFFFF: continue
            off=pi*psz+st
            while True:
                fo=seg_fo+off
                v=struct.unpack_from('<Q',d,fo)[0]
                target=v&((1<<30)-1); level=(v>>30)&3; nxt=(v>>51)&0xFFF
                yield (seg_vm+off, base+target, level, fo)
                if nxt==0: break
                off+=nxt  # 1-byte stride
def entries(d):
    H,L=hdr_lcs(d,0); E={}
    for cmd,p,cs in L:
        if cmd==LC_FILESET_ENTRY:
            vm,fo,so=struct.unpack_from('<QQI',d,p+8); n=d[p+so:p+cs].split(b'\0')[0].decode(); E[n]=(vm,fo)
    return E
def entry_symbols(d, fo):
    H,L=hdr_lcs(d,fo); syms=[]
    for cmd,p,cs in L:
        if cmd==LC_SYMTAB:
            symoff,nsyms,stroff,strsize=struct.unpack_from('<4I',d,p+8)
            for i in range(nsyms):
                strx,typ,sect,desc,val=struct.unpack_from('<IBBHQ',d,symoff+16*i)
                name=d[stroff+strx:d.index(b'\0',stroff+strx)].decode('latin1')
                syms.append((name,typ,sect,desc,val))
    return syms
def extract(d, name, out, fixmap, extsyms=(), pad=0):
    """pad: room in front of the first segment, for kexts whose header has no space for two more segments"""
    E=entries(d); vm0,fo0=E[name]
    H,L=hdr_lcs(d,fo0); S=segs_of(d,L)
    # layout new file
    newfo={}; cur=pad; blobs=[]
    for s in S:
        if s['name']=='__LINKEDIT': continue
        if s['fs']==0: newfo[s['name']]=0; continue
        cur=(cur+0xfff)&~0xfff
        b=bytearray(d[s['fo']:s['fo']+s['fs']])
        # apply fixups
        for i in range(0,len(b)-7):
            pass
        newfo[s['name']]=cur; blobs.append((cur,s,b)); cur+=len(b)
    nfix=0
    for cur_,s,b in blobs:
        lo=s['fo']; hi=s['fo']+s['fs']
        for fo,tgt in fixmap.get('byfile',{}).items():
            pass
    # fixups: fixmap is list sorted by file offset
    import bisect
    fl=fixmap['fo']; ft=fixmap['tgt']
    for cur_,s,b in blobs:
        i=bisect.bisect_left(fl,s['fo']); 
        while i<len(fl) and fl[i]<s['fo']+s['fs']:
            struct.pack_into('<Q',b,fl[i]-s['fo'],ft[i]); nfix+=1; i+=1
    # symbols
    syms=entry_symbols(d,fo0)
    strtab=bytearray(b'\0 \0'); symtab=bytearray()
    for (n,typ,sect,desc,val) in syms:
        strx=len(strtab); strtab+=n.encode('latin1')+b'\0'
        symtab+=struct.pack('<IBBHQ',strx,typ,sect,desc,val)
    cur=(cur+0xfff)&~0xfff; le_fo=cur
    symoff=le_fo; stroff=symoff+len(symtab)
    le=symtab+strtab
    # rewrite load commands inside first blob (header is at start of the __TEXT blob)
    hdrblob=[b for c,s,b in blobs if s['fo']==fo0][0]
    keep=[]
    for cmd,p,cs in L:
        lc=bytearray(d[p:p+cs])
        if cmd==LC_SEGMENT_64:
            sname=lc[8:24].rstrip(b'\0').decode()
            nsect=struct.unpack_from('<I',lc,64)[0]
            if sname=='__LINKEDIT':
                struct.pack_into('<QQ',lc,40,le_fo,len(le)); struct.pack_into('<Q',lc,32,(len(le)+0xfff)&~0xfff)
            else:
                seg=[s for s in S if s['name']==sname][0]
                delta=newfo[sname]-seg['fo'] if seg['fs'] else 0
                struct.pack_into('<Q',lc,40,newfo[sname])
                if pad and seg['fo']==fo0:   # the header moves one page down, the code keeps its address
                    struct.pack_into('<QQQQ',lc,24,seg['vm']-pad,seg['vs']+pad,0,seg['fs']+pad)
                for k in range(nsect):
                    q=72+80*k; off=struct.unpack_from('<I',lc,q+48)[0]; flags=struct.unpack_from('<I',lc,q+64)[0]
                    if off and (flags&0xff) not in (1,0xc,0x12): struct.pack_into('<I',lc,q+48,off+delta)
                    struct.pack_into('<II',lc,q+56,0,0)  # reloff,nreloc
            keep.append(lc)
        elif cmd==LC_SYMTAB:
            struct.pack_into('<4I',lc,8,symoff,len(syms),stroff,len(strtab)); keep.append(lc)
        elif cmd==LC_DYSYMTAB:
            lc=bytearray(cs); struct.pack_into('<II',lc,0,cmd,cs)
            struct.pack_into('<III',lc,8,0,len(syms),len(syms)); keep.append(lc)
        elif cmd in (0x1b,0x2a,0x32,0x25,0x24,0x2f,0x29): # uuid, source_version, build_version, version_min, etc
            keep.append(lc)
        # drop function_starts/data_in_code/split info (point into shared linkedit)
    # two zerofill segments covering the rest of the KC so calls into the kernel / other kexts get names
    lo=min(x['vm'] for x in S if x['name']!='__LINKEDIT'); hi=max(x['vm']+x['vs'] for x in S if x['name']!='__LINKEDIT')
    nsect_before=sum(struct.unpack_from('<I',lc,64)[0] for lc in keep if struct.unpack_from('<I',lc,0)[0]==LC_SEGMENT_64)
    end=[x['vm'] for x in S if x['name']=='__LINKEDIT'][0]
    ranges=[('__KC_LO',0xffffff8000100000,lo-pad),('__KC_HI',hi,end)]
    extra=bytearray(); esyms=bytearray(); idx=nsect_before
    for nm,a,b in ranges:
        idx+=1
        seg=struct.pack('<II16sQQQQiiII',LC_SEGMENT_64,72+80,nm.encode(),a,b-a,0,0,3,3,1,0)
        sec=struct.pack('<16s16sQQIIIIIIII',(nm.lower()).encode(),nm.encode(),a,b-a,0,0,0,0,1,0,0,0)
        keep.insert(len(keep)-0, bytearray(seg+sec))
        for (n,typ,sect,desc,val) in extsyms:
            if a<=val<b:
                strx=len(strtab); strtab+=n.encode('latin1')+b'\0'
                esyms+=struct.pack('<IBBHQ',strx,0x0e,idx,0,val)
    # LC_SEGMENT_64 must precede LC_SYMTAB for some loaders: reorder segments first
    segl=[lc for lc in keep if struct.unpack_from('<I',lc,0)[0]==LC_SEGMENT_64]; other=[lc for lc in keep if struct.unpack_from('<I',lc,0)[0]!=LC_SEGMENT_64]
    # put __LINKEDIT last among segments
    segl.sort(key=lambda lc: lc[8:24].rstrip(b'\0')==b'__LINKEDIT')
    keep=segl+other
    nsyms_total=len(syms)+len(esyms)//16
    symtab+=esyms; stroff=symoff+len(symtab); le=symtab+strtab
    for lc in keep:
        c=struct.unpack_from('<I',lc,0)[0]
        if c==LC_SYMTAB: struct.pack_into('<4I',lc,8,symoff,nsyms_total,stroff,len(strtab))
        if c==LC_DYSYMTAB: struct.pack_into('<III',lc,8,0,nsyms_total,nsyms_total)
        if c==LC_SEGMENT_64 and lc[8:24].rstrip(b'\0')==b'__LINKEDIT':
            struct.pack_into('<QQ',lc,40,le_fo,len(le)); struct.pack_into('<Q',lc,32,(len(le)+0xfff)&~0xfff)
    lcbytes=b''.join(keep)
    first_sect=min(struct.unpack_from('<I',lc,72+80*k+48)[0] for lc in segl for k in range(struct.unpack_from('<I',lc,64)[0]) if struct.unpack_from('<I',lc,72+80*k+48)[0])
    if 32+len(lcbytes)>first_sect:   # IOThunderboltFamily in macOS 26
        assert not pad and lo==vm0, ('lc grow',len(lcbytes),first_sect)
        return extract(d,name,out,fixmap,extsyms,0x1000)
    if pad: hdrblob=bytearray(pad); blobs.insert(0,(0,None,hdrblob))
    struct.pack_into('<IiiIIIII',hdrblob,0,H['magic'],H['cpu'],H['sub'],H['ft'],len(keep),len(lcbytes),H['flags'],0)
    hdrblob[32:32+max(H['size'],len(lcbytes))]=b'\0'*max(H['size'],len(lcbytes)); hdrblob[32:32+len(lcbytes)]=lcbytes
    f=bytearray(le_fo+len(le))
    for c,s,b in blobs: f[c:c+len(b)]=b
    f[le_fo:le_fo+len(le)]=le
    open(out,'wb').write(f)
    return dict(name=name,vm=hex(vm0),segments=[(s['name'],hex(s['vm']),hex(s['vs'])) for s in S],nsyms=len(syms),nfix=nfix,size=len(f))
if __name__=='__main__':
    d=open(sys.argv[1],'rb').read()
    fx=sorted((fo,tgt) for slot,tgt,lvl,fo in kc_fixups(d))
    fixmap={'fo':[a for a,b in fx],'tgt':[b for a,b in fx]}
    print('total fixups',len(fx))
    E=entries(d); ext=[]
    for en in ['com.apple.kernel','com.apple.iokit.IOPCIFamily','com.apple.iokit.IOThunderboltFamily','com.apple.driver.AppleThunderboltNHI','com.apple.iokit.IOACPIFamily','com.apple.driver.AppleACPIPlatform']:
        if en in E: ext+=[x for x in entry_symbols(d,E[en][1]) if x[1]&0xe==0xe and x[4]]
    print('ext syms',len(ext))
    for n in sys.argv[3:]:
        print(json.dumps(extract(d,n,sys.argv[2]+'/'+n.split('.')[-1]+'.macho',fixmap,ext)))
