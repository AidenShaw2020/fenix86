"""Optional final wizard step. The GUI never runs with administrator rights."""
from pathlib import Path
import base64, os, subprocess, tempfile, threading
import tkinter as tk
import notices
from tkinter import ttk, messagebox

ROOT=Path(__file__).resolve().parent

PHASES=('Starting','Checking','Authorization','Confirmation','Preparing','Hashing','Writing','Flushing','Verifying','Finishing')
MESSAGES={
    'Starting':'Starting USB writer...',
    'Checking':'Checking the selected USB drive and image...',
    'Authorization':'Waiting for administrator authorization...',
    'Confirmation':'Waiting for you to confirm erasing the selected USB drive...',
    'Preparing':'Checking device identity and obtaining exclusive access...',
    'Flushing':'Finishing pending writes to the USB drive...',
    'Finishing':'Checksum matched. Closing the USB drive...'}
LABELS={'Hashing':'Checking image SHA-256','Writing':'Writing to USB','Verifying':'Reading back and verifying SHA-256'}

def windows_write(helper,image,disk,report,cancel=None):
    import mmap, secrets
    ident=secrets.token_hex(16)
    size=image.stat().st_size
    with mmap.mmap(-1,9,tagname='Local\\UsbProgress-'+ident) as channel:
        with subprocess.Popen([helper,'--write',image,disk,ident],creationflags=subprocess.CREATE_NO_WINDOW) as child:
            previous=None
            while True:
                if cancel and cancel.is_set():channel[8]=1
                value=int.from_bytes(channel[:8],'little')
                phase,n=divmod(value,1<<56)
                if value!=previous and phase<len(PHASES) and n<=size:
                    report(PHASES[phase],n,size)
                    previous=value
                try:return child.wait(timeout=0.15)
                except subprocess.TimeoutExpired:pass

class Meter(tk.Canvas):
    def __init__(self,parent,track,accent):
        super().__init__(parent,bg=track,height=9,highlightthickness=0,bd=0)
        self.fill=self.create_rectangle(0,0,0,0,fill=accent,outline='')
        self.timer=None
        self.step=0
        self.value=0
        self.bind('<Configure>',lambda _:self.paint())
        self.bind('<Destroy>',lambda _:self.stop())
    def paint(self):
        w=self.winfo_width()
        if self.timer is None:
            x,y=0,w*self.value/100
        else:
            x=(w*.78)*abs((self.step%100)-50)/50
            y=x+w*.22
        self.coords(self.fill,x,0,y,9)
    def start(self):
        self.step+=1
        self.timer=self.after(30,self.start)
        self.paint()
    def stop(self):
        if self.timer is not None:self.after_cancel(self.timer)
        self.timer=None
    def set(self,value):
        self.stop()
        self.value=value
        self.paint()

def style_log(log,track,thumb,accent):
    # Use a canvas so Windows visual styles cannot override the palette.
    log.vbar.pack_forget()
    rail=tk.Canvas(log.frame,width=12,bg=track,bd=0,highlightthickness=0)
    rail.pack(side='right',fill='y',before=str(log._w))
    handle=rail.create_rectangle(0,0,0,0,fill=thumb,outline='')
    def paint(first,last):
        h=max(1,rail.winfo_height())
        length=min(h,max(22,h*(float(last)-float(first))))
        top=(h-length)*float(first)/max(.000001,1-float(last)+float(first))
        rail.coords(handle,2,top,10,top+length)
    def click(event):
        _,y,_,end=rail.coords(handle)
        rail.offset=None
        if y<=event.y<=end:rail.offset=event.y-y
        else:log.yview_scroll(-1 if event.y<y else 1,'pages')
    def drag(event):
        if getattr(rail,'offset',None) is None:return
        _,y,_,end=rail.coords(handle)
        first,last=log.yview()
        log.yview_moveto((event.y-rail.offset)*(1-last+first)/max(1,rail.winfo_height()-end+y))
    rail.bind('<Configure>',lambda _:paint(*log.yview()))
    rail.bind('<ButtonPress-1>',click)
    rail.bind('<B1-Motion>',drag)
    rail.bind('<Enter>',lambda _:rail.itemconfigure(handle,fill=accent))
    rail.bind('<Leave>',lambda _:rail.itemconfigure(handle,fill=thumb))
    rail.bind('<MouseWheel>',lambda e:log.yview_scroll(-3 if e.delta>0 else 3,'units'))
    for button,direction in [(4,-3),(5,3)]:
        rail.bind('<Button-'+str(button)+'>',lambda _,d=direction:log.yview_scroll(d,'units'))
    log.configure(yscrollcommand=paint)

def windows_helper():
    if (ROOT/'wizard.json').is_file():return ROOT/'UsbWriter.exe'
    exe=Path(tempfile.mkdtemp(prefix='Build-USB-'))/'UsbWriter.exe'
    compiler=Path(os.environ['SystemRoot'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
    subprocess.run([compiler,'/nologo','/target:winexe','/reference:System.Management.dll','/reference:System.Drawing.dll',
                    '/out:'+str(exe),ROOT/'UsbWriter.cs'],check=True,creationflags=subprocess.CREATE_NO_WINDOW)
    return exe

def output_button(w,windows,folder):
    def open_folder():
        try:
            if windows:os.startfile(str(folder))
            else:subprocess.Popen(['xdg-open',str(folder)])
        except OSError as exc:messagebox.showerror('Open build folder',str(exc),parent=w.app if windows else w.root)
    button=w.button(w.back.master,'Open build folder',open_folder,False)
    button.pack(side='left',after=w.back,padx=10)
    return button

def style_fields(root,bg,card,fg,accent,muted):
    style=ttk.Style(root)
    style.theme_use('clam')
    style.configure('TCombobox',padding=5,arrowsize=15,background=card,fieldbackground=bg,
        foreground=fg,bordercolor=card,lightcolor=card,darkcolor=card,arrowcolor=accent,
        selectbackground=accent,selectforeground=bg)
    style.map('TCombobox',fieldbackground=[('disabled',card),('readonly',bg)],
        foreground=[('disabled',muted),('readonly',fg)],
        bordercolor=[('focus',accent),('active',accent)],
        background=[('active',card),('readonly',card)],
        selectbackground=[('disabled',card),('focus',accent),('!focus',bg)],
        selectforeground=[('disabled',muted),('focus',bg),('!focus',fg)])
    for key,value in [('background',bg),('foreground',fg),('selectBackground',accent),
                      ('selectForeground',bg),('highlightThickness',0),('borderWidth',0)]:
        root.option_add('*TCombobox*Listbox.'+key,value)
    style.configure('Vertical.TScrollbar',troughcolor=bg,background=card,
        arrowcolor=accent,bordercolor=bg,lightcolor=card,darkcolor=card)
    style.map('Vertical.TScrollbar',background=[('active',accent)])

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
    hint=label('Windows will ask for administrator access and final confirmation.' if windows else 'Unmount all partitions first. The desktop will ask for disk access.')
    initial=hint.cget('text')
    bar=Meter(page,'#160f0c' if accent.lower()=='#ff921e' else '#081427',accent)
    bar.pack(fill='x',pady=9)
    status=label('')
    disks=[]
    helper=[]
    def refresh(*args):
        hint.configure(text=initial)
        bar.set(0)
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
    folder_button=output_button(w,windows,images[0].resolve().parent)
    def show_folder():
        folder_button.pack(side='left',after=w.back,padx=10)
    def restore():
        show_folder()
        page.pack_forget()
        for widget,opts in packed:
            opts.pop('in',None)
            widget.pack(**opts)
        w.back.configure(text='Write to USB',state='normal',command=show)
        w.next.configure(text='Open output' if windows else 'Close',command=w.advance,state='normal')
    def show():
        folder_button.pack_forget()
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
        if not windows and not notices.confirm(root,'Erase USB drive?',
            f'Write {image.name} to this USB drive?','Erase and write',detail=detail,
            warning='All partitions and files on this drive will be erased.'):return
        setattr(w,busy,True)
        for ctrl in (choice,dest,rescan,w.next,w.back):ctrl.configure(state='disabled')
        hint.configure(text='Leave the USB drive connected until verification is complete.')
        cancel=threading.Event()
        stopped='USB operation stopped. Image not verified. Rewrite the drive before using it.'
        phase_now='Checking'
        def stop():
            phase=phase_now
            verify=phase=='Verifying'
            action='Stop verification' if verify else 'Stop writing'
            body=('Verification will end without confirming the image checksum.' if verify else
                  'Keep the drive connected until the writer releases it.')
            warning=('Verify the image before booting from this drive.' if verify else
                     'Stopping during a write leaves an incomplete USB image.')
            if notices.confirm(root,action+'?',body,action,'Continue verifying' if verify else 'Continue writing',
                    detail=detail,warning=warning,active=lambda:getattr(w,busy) and phase_now==phase):
                cancel.set()
                w.back.configure(state='disabled')
                status.configure(text='Stopping safely. Close any authorization prompt and keep the drive connected.')
        w.back.configure(text='Stop writing',state='normal',command=stop)
        def progress(phase,n,total):
            nonlocal phase_now
            phase_now=phase
            if cancel.is_set():return
            w.back.configure(text='Stop verification' if phase=='Verifying' else 'Stop writing')
            bar.stop()
            if phase in LABELS:
                percent=n*100//total
                bar.set(percent)
                status.configure(text=f'{LABELS[phase]}   {percent}%    {n/2**20:.1f} / {total/2**20:.1f} MiB')
            else:
                bar.set(0)
                bar.start()
                status.configure(text=MESSAGES[phase])
        def report(phase,n,total):
            if cancel.is_set() and not windows:raise InterruptedError(stopped)
            root.after(0,progress,phase,n,total)
        progress('Checking',0,0)
        def done(msg,success=False):
            setattr(w,busy,False)
            bar.stop()
            bar.set(100 if success else 0)
            hint.configure(text='Verification complete.' if success else initial)
            choice.configure(state='readonly')
            dest.configure(state='readonly')
            rescan.configure(state='normal')
            dest.set('')
            w.back.configure(text='Back',state='normal',command=restore)
            status.configure(text=msg)
        def worker():
            try:
                if windows:
                    rc=windows_write(helper[0],image,disk,report,cancel)
                    if rc==4:return root.after(0,done,stopped)
                    if rc==3:return root.after(0,done,'Canceled. No data written.')
                    if rc:raise IOError('Check disk identity, access and the image. Refresh before retrying.')
                else:
                    import usb_linux
                    usb_linux.write(image,disk,image.stat().st_size,report)
                msg='USB written and SHA-256 verified. You can safely eject it.'
            except InterruptedError:return root.after(0,done,stopped)
            except Exception as exc:return root.after(0,done,'USB not verified. Do not boot from this drive. '+str(exc))
            root.after(0,done,msg,True)
        threading.Thread(target=worker).start()
    choice.bind('<<ComboboxSelected>>',refresh)
    dest.bind('<<ComboboxSelected>>',lambda _:w.next.configure(state='normal' if 0<=dest.current()<len(disks) else 'disabled'))
    w.back.configure(text='Write to USB',command=show,state='normal')
