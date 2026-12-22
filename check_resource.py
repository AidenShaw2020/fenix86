import sys,struct
from pathlib import Path
b=Path(sys.argv[1]).read_bytes()
off=struct.unpack_from('<I',b,60)[0]
if b[off:off+2]==b'NE':
    start=off+struct.unpack_from('<H',b,off+36)[0]
    def word(i):return struct.unpack_from('<H',b,i)[0]
    shift=word(start)
    pos=start+2
    while word(pos)!=0x8010:
        if not word(pos):raise ValueError('Missing VERSIONINFO')
        pos+=8+12*word(pos+2)
    base=word(pos+8)<<shift
    size=word(pos+10)<<shift
    if not 72<=word(base)<=size or word(base+2)!=52 or b[base+4:base+20]!=b'VS_VERSION_INFO\0' or b[base+20:base+24]!=b'\xbd\x04\xef\xfe':raise ValueError('Invalid NE VERSIONINFO')
    end=base+word(base)
    def scan(i,stop):
        while i<stop:
            limit=i+word(i)
            if limit>stop or limit<=i+4:raise ValueError('Invalid NE field size')
            keyend=b.index(0,i+4,limit)
            data=base+((keyend-base+4)&~3)
            length=word(i+2)
            if length:
                if data+length>limit:raise ValueError('Invalid NE value size')
                if b[i+4:keyend]==b'FileVersion' and b[data:data+length].rstrip(b'\0'):return True
            elif scan(data,limit):return True
            i=base+((limit-base+3)&~3)
    if not scan(base+72,end):raise ValueError('Missing file version')
else:
    import pefile
    pe=pefile.PE(data=b)
    if not any(t.entries.get(b'FileVersion') for group in pe.FileInfo for block in group for t in getattr(block,'StringTable',[])):raise ValueError('Missing PE file version')
