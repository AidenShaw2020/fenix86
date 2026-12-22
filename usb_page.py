"""Optional final wizard step. The GUI never runs with administrator rights."""
from pathlib import Path
import base64, os, subprocess, tempfile, threading
import tkinter as tk
from tkinter import ttk, messagebox

ROOT=Path(__file__).resolve().parent

def windows_helper():
    if (ROOT/'wizard.json').is_file():return ROOT/'UsbWriter.exe'
    exe=Path(tempfile.mkdtemp(prefix='Build-USB-'))/'UsbWriter.exe'
    compiler=Path(os.environ['SystemRoot'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
    subprocess.run([compiler,'/nologo','/target:winexe','/reference:System.Management.dll',
                    '/out:'+str(exe),ROOT/'UsbWriter.cs'],check=True,creationflags=subprocess.CREATE_NO_WINDOW)
    return exe

def attach(w,images,windows,bg,fg,accent,font):
    parent=w.body if windows else w.content
    root=w.app if windows else w.root
    busy='busy' if windows else 'running'
    old=list(parent.winfo_children())
    packed=[(c,c.pack_info()) for c in old if c.winfo_manager()=='pack']
    page=tk.Frame(parent,bg=bg)
    title=tk.Label(page,text='Write to USB',font=(font,19,'bold'),bg=bg,fg=fg)
    title.pack(anchor='w',pady=(0,12))
    def label(text,color=fg):
        item=tk.Label(page,text=text,font=(font,10),bg=bg,fg=color,wraplength=515,anchor='w',justify='left')
        item.pack(fill='x',pady=6)
        return item
    label('Image')
    choice=ttk.Combobox(page,state='readonly',values=[img.name for img in images],font=(font,10))
    choice.current(0)
    choice.pack(fill='x',ipady=4)
    label('Removable USB disk')
    row=tk.Frame(page,bg=bg)
    row.pack(fill='x')
    dest=ttk.Combobox(row,state='readonly',font=(font,10))
    dest.pack(side='left',expand=True,fill='x',ipady=4)
    rescan=tk.Button(row,text='Refresh',bg=bg,fg=accent,font=(font,10,'bold'),relief='flat',padx=10,command=lambda:refresh())
    rescan.pack(side='right',padx=3)
    label('All partitions and files on the selected disk will be erased.',accent)
    label('Windows will ask for administrator access and final confirmation.' if windows else 'Unmount all partitions first. The desktop will ask for disk access.')
    bar=ttk.Progressbar(page,mode='indeterminate')
    bar.pack(fill='x',pady=9)
    status=label('')
    disks=[]
    helper=[]
    def refresh(*args):
        w.next.configure(state='disabled')
        dest.set('')
        dest.configure(values=())
        disks.clear()
        size=images[choice.current()].stat().st_size
        try:
            if windows:
                if not helper:helper.append(windows_helper())
                raw=subprocess.check_output([helper[0],'--list',str(size)],creationflags=subprocess.CREATE_NO_WINDOW)
                for line in raw.splitlines():
                    token,encoded=line.split()
                    disks.append((token.decode('ascii'),base64.b64decode(encoded).decode('utf8')))
            else:
                import usb_linux
                for d in usb_linux.targets(size):
                    disks.append((d,f"{d['path']}    {d['model']}    {d['size']/2**30:.2f} GiB"))
            dest.configure(values=[label for _,label in disks])
            status.configure(text='Select a disk to continue.' if disks else 'No eligible USB drive found. Connect a removable drive and refresh.')
        except Exception as exc:status.configure(text='Could not list USB drives: '+str(exc))
    def restore():
        page.pack_forget()
        for widget,opts in packed:
            opts.pop('in',None)
            widget.pack(**opts)
        w.back.configure(text='Write to USB',state='normal',command=show)
        w.next.configure(text='Open output' if windows else 'Close',command=w.advance,state='normal')
    def show():
        for widget in old:widget.pack_forget()
        page.pack(expand=True,fill='both')
        w.back.configure(text='Back',command=restore)
        w.next.configure(text='Write to USB',state='disabled',command=start)
        root.update_idletasks()
        refresh()
    def start():
        if getattr(w,busy) or not 0<=dest.current()<len(disks):return
        disk,detail=disks[dest.current()]
        image=images[choice.current()]
        if not windows and not messagebox.askyesno('Confirm USB erase',f'Erase ALL data on {detail} and write {image.name}?',parent=root,default='no',icon='warning'):return
        setattr(w,busy,True)
        for ctrl in (choice,dest,rescan,w.next,w.back):ctrl.configure(state='disabled')
        bar.start()
        status.configure(text='Waiting for authorization, then writing and verifying. Leave the USB drive connected.')
        def done(msg):
            setattr(w,busy,False)
            bar.stop()
            choice.configure(state='readonly')
            dest.configure(state='readonly')
            rescan.configure(state='normal')
            dest.set('')
            w.back.configure(state='normal')
            status.configure(text=msg)
        def worker():
            try:
                if windows:
                    rc=subprocess.run([helper[0],'--write',image,disk],creationflags=subprocess.CREATE_NO_WINDOW).returncode
                    if rc==3:return root.after(0,done,'Canceled. No data written.')
                    if rc:raise IOError('Check disk identity, access and the image. Refresh before retrying.')
                else:
                    import usb_linux
                    usb_linux.write(image,disk,image.stat().st_size,lambda phase,n,total:root.after(0,status.configure,{'text':f'{phase}   {n*100//total}%'}))
                msg='USB written and SHA-256 verified. You can safely eject it.'
            except Exception as exc:msg='USB not verified. Do not boot from this drive. '+str(exc)
            root.after(0,done,msg)
        threading.Thread(target=worker).start()
    choice.bind('<<ComboboxSelected>>',refresh)
    dest.bind('<<ComboboxSelected>>',lambda _:w.next.configure(state='normal' if 0<=dest.current()<len(disks) else 'disabled'))
    w.back.configure(text='Write to USB',command=show,state='normal')
