"""Write a complete image through UDisks2. No root GUI or shell commands."""
import hashlib
import json
import os
import re
import stat
import subprocess
import threading
import tkinter as tk
from tkinter import ttk,messagebox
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
    sha=hashlib.sha256()
    left=size
    while left:
        block=src.read(min(left,4*1024*1024))
        if not block or dst.write(block)!=len(block):raise IOError('Short image transfer')
        sha.update(block)
        left-=len(block)
        report('Writing',size-left,size)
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
        reply,fds=bus.call_with_unix_fd_list_sync('org.freedesktop.UDisks2',dest,
            'org.freedesktop.UDisks2.Block','OpenDevice',GLib.Variant('(sa{sv})',('rw',{'flags':flags})),
            GLib.VariantType.new('(h)'),Gio.DBusCallFlags.ALLOW_INTERACTIVE_AUTHORIZATION,120000,None,None)
        with os.fdopen(fds.get(reply.unpack()[0]),'r+b',buffering=0) as dst:
            info=os.fstat(dst.fileno())
            if not stat.S_ISBLK(info.st_mode) or info.st_rdev!=os.stat(disk['path']).st_rdev or disk not in targets(size):
                raise RuntimeError('USB device changed')
            copy_verified(src,dst,size,report)

def dialog(app,images):
    win=tk.Toplevel(app)
    win.title('Write and verify USB')
    win.transient(app)
    win.grab_set()
    box=ttk.Frame(win,padding=20)
    box.pack()
    ttk.Label(box,text='Image').pack(anchor='w')
    choice=ttk.Combobox(box,width=62,state='readonly',values=[p.name for p in images])
    choice.pack(pady=8)
    choice.current(0)
    ttk.Label(box,text='Removable USB disk   /   unmount its partitions first').pack(anchor='w')
    dest=ttk.Combobox(box,width=62,state='readonly')
    dest.pack(pady=8)
    status=tk.StringVar()
    ttk.Label(box,textvariable=status,wraplength=485).pack(pady=10)
    devices=[]
    def refresh(*args):
        go.configure(state='disabled')
        dest.configure(values=())
        dest.set('')
        devices.clear()
        try:
            devices.extend(targets(images[choice.current()].stat().st_size))
            dest['values']=[f"{d['path']}    {d['model']}    {d['size']/2**30:.2f} GiB" for d in devices]
            status.set('Select a target. All its data will be erased.' if devices else 'No eligible USB disk.')
        except Exception as exc:status.set(str(exc))
    def run():
        if dest.current()<0 or dest.current()>=len(devices):return
        image=images[choice.current()]
        disk=devices[dest.current()]
        if not messagebox.askyesno('Erase this disk?',f"Erase ALL data on {dest.get()} and write {image.name}?",parent=win,default='no',icon='warning'):return
        for widget in (go,rescan,dest,choice):widget.configure(state='disabled')
        old=app.protocol('WM_DELETE_WINDOW')
        app.protocol('WM_DELETE_WINDOW',lambda:None)
        win.protocol('WM_DELETE_WINDOW',lambda:None)
        status.set('Requesting authorization from UDisks…')
        def done(msg):
            app.tk.call("wm","protocol",app._w,"WM_DELETE_WINDOW",old)
            win.protocol('WM_DELETE_WINDOW',win.destroy)
            status.set(msg)
            go.configure(text='Close',command=win.destroy,state='normal')
        def worker():
            try:
                write(image,disk,image.stat().st_size,lambda phase,n,total:win.after(0,status.set,f'{phase}   {n*100//total}%'))
                msg='USB written and SHA-256 verified. Safely eject the disk.'
            except Exception as exc:msg='Write failed: '+str(exc)
            win.after(0,done,msg)
        threading.Thread(target=worker).start()
    rescan=ttk.Button(box,text='Refresh',command=refresh)
    rescan.pack(side='left')
    go=ttk.Button(box,text='Write to USB',command=run)
    go.pack(side='right')
    choice.bind('<<ComboboxSelected>>',refresh)
    dest.bind('<<ComboboxSelected>>',lambda _:go.configure(state='normal' if 0<=dest.current()<len(devices) else 'disabled'))
    refresh()
    win.update_idletasks()
    left=app.winfo_rootx()+(app.winfo_width()-win.winfo_reqwidth())//2
    top=app.winfo_rooty()+(app.winfo_height()-win.winfo_reqheight())//2
    win.geometry(f'+{max(0,left)}+{max(0,top)}')
