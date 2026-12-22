"""Write a complete image through UDisks2. No root GUI or shell commands."""
import hashlib
import json
import os
import re
import stat
import subprocess
from pathlib import Path

def eligible(rows,size):
    for item in rows:
        path=item.get('path','')
        if not re.fullmatch('/dev/sd[a-z]+',path):continue
        if item.get('type')!='disk' or item.get('tran')!='usb' or item.get('rm')!=True:continue
        if item.get('ro')!=False or int(item['size'])<size or int(item['log-sec'])!=512:continue
        parts=item.get('children',[])
        if any(c.get('type')!='part' or c.get('children') for c in parts):continue
        if any(any(c.get('mountpoints') or []) for c in [item]+parts):continue
        yield item

def targets(size):
    raw=subprocess.check_output(['lsblk','--json','--bytes','--output','PATH,TYPE,MODEL,TRAN,RM,RO,SIZE,LOG-SEC,MOUNTPOINTS,MAJ:MIN,SERIAL'],text=True)
    found=[]
    for disk in eligible(json.loads(raw)['blockdevices'],size):
        seq=Path('/sys/class/block',Path(disk['path']).name,'diskseq')
        if not seq.exists():continue
        disk['seq']=seq.read_text().strip()
        found.append(disk)
    return found

def copy_verified(src,dst,size,report):
    if size<512 or size%512:raise ValueError('Invalid image size')
    report('Writing',0,size)
    sha=hashlib.sha256()
    left=size
    while left:
        block=src.read(min(left,4*1024*1024))
        if not block or dst.write(block)!=len(block):raise IOError('Short image transfer')
        sha.update(block)
        left-=len(block)
        report('Writing',size-left,size)
    report('Flushing',0,size)
    dst.flush()
    os.fsync(dst.fileno())
    os.posix_fadvise(dst.fileno(),0,size,os.POSIX_FADV_DONTNEED)
    dst.seek(0)
    actual=hashlib.sha256()
    left=size
    while left:
        block=dst.read(min(left,4*1024*1024))
        if not block:raise IOError('Short readback')
        actual.update(block)
        left-=len(block)
        report('Verifying',size-left,size)
    if actual.digest()!=sha.digest():raise IOError('Readback checksum mismatch')

def write(image,disk,size,report):
    from gi.repository import Gio,GLib
    with image.open('rb') as src:
        if os.fstat(src.fileno()).st_size!=size or src.read(512)[510:]!=b'\x55\xaa':raise ValueError('Image changed')
        src.seek(0)
        if disk not in targets(size):raise RuntimeError('USB device changed or mounted')
        bus=Gio.bus_get_sync(Gio.BusType.SYSTEM,None)
        dest='/org/freedesktop/UDisks2/block_devices/'+Path(disk['path']).name
        flags=GLib.Variant('i',os.O_EXCL|os.O_SYNC|os.O_CLOEXEC)
        report('Authorization',0,size)
        reply,fds=bus.call_with_unix_fd_list_sync('org.freedesktop.UDisks2',dest,
            'org.freedesktop.UDisks2.Block','OpenDevice',GLib.Variant('(sa{sv})',('rw',{'flags':flags})),
            GLib.VariantType.new('(h)'),Gio.DBusCallFlags.ALLOW_INTERACTIVE_AUTHORIZATION,120000,None,None)
        with os.fdopen(fds.get(reply.unpack()[0]),'r+b',buffering=0) as dst:
            report('Preparing',0,size)
            info=os.fstat(dst.fileno())
            if not stat.S_ISBLK(info.st_mode) or info.st_rdev!=os.stat(disk['path']).st_rdev or disk not in targets(size):
                raise RuntimeError('USB device changed')
            copy_verified(src,dst,size,report)
            report('Finishing',0,size)
