"""Debian local build wizard. Uses a verified Git snapshot."""
import os, queue, subprocess, sys, threading
from pathlib import Path
import tkinter as tk
from tkinter import filedialog, messagebox
from tkinter.scrolledtext import ScrolledText
from PIL import Image, ImageTk
import tempfile, notices, build_versions as versions
from build_versions import NAME, NOTICE, ROOT

fire=NAME=='fenix86'
brand='Fenix86' if fire else 'wyseDOS'
bg,panel,card,accent,fg,dim=(
    ('#170f0c','#291a14','#41291c','#ff921e','#ffecd2','#ddbfaa') if fire else
    ('#081427','#142846','#203f63','#5accff','#f2f7ff','#b3cde9'))
target='BIOS + UEFI   /   IA-32 and x64' if fire else 'UEFI x64   /   Dell Wyse 3040'
font='DejaVu Sans'
class Wizard:
    def __init__(self,root):
        self.root=root
        root.title(brand+' Builder for Linux')
        root.configure(bg=bg)
        root.geometry('910x610')
        root.minsize(910,610)
        root.protocol('WM_DELETE_WINDOW',self.close)
        self.running=False
        self.events=queue.Queue()
        self.offline=tk.BooleanVar()
        self.media=tk.BooleanVar(value=True)
        self.accept=tk.BooleanVar()
        self.out=tk.StringVar(value=str(Path.home()/(NAME+'-build')))
        self.cache=tk.StringVar(value=str(Path.home()/'.cache'/NAME))
        side=tk.Frame(root,bg=bg,width=223)
        side.pack(side='left',fill='y')
        side.pack_propagate(False)
        with Image.open(ROOT/('native/assets/fenix86-splash.png' if fire else 'docs/img/logo.png')) as im:
            im.thumbnail((176,140),Image.Resampling.LANCZOS)
            self.logo=ImageTk.PhotoImage(im)
        tk.Label(side,image=self.logo,bg=bg).pack(pady=(30,36))
        self.steps=[]
        for i,s in enumerate(('Disclaimer','Options','Folders','Review','Build')):
            self.steps.append(self.label(side,'   0'+str(i+1)+'    '+s,11,dim,True,pady=11))
        tk.Label(side,text='DEBIAN   /   LINUX',font=(font,9,'bold'),bg=bg,fg=dim).pack(side='bottom',pady=26)
        box=tk.Frame(root,bg=panel,padx=36,pady=30)
        box.pack(expand=True,fill='both')
        self.content=tk.Frame(box,bg=panel)
        self.content.pack(fill='both',expand=True)
        nav=tk.Frame(box,bg=panel)
        nav.pack(fill='x',side='bottom')
        self.back=self.button(nav,'Back',lambda:self.show(self.step-1),False)
        self.back.pack(side='left')
        self.button(nav,'Licenses',lambda:notices.show(root,bg,fg,accent,font),False).pack(side='left',padx=10)
        self.next=self.button(nav,'Next   →',self.advance)
        self.next.pack(side='right')
        self.show(-1)
        root.after(100,self.poll)

    def label(self,parent,text,size=11,color=fg,bold=False,pady=3):
        w=tk.Label(parent,text=text,font=(font,size,'bold' if bold else 'normal'),fg=color,
                   bg=parent['bg'],anchor='w',justify='left',pady=pady,wraplength=593)
        w.pack(fill='x')
        return w

    def button(self,p,text,fn,primary=True):
        return tk.Button(p,text=text,command=fn,bg=accent if primary else card,fg=bg if primary else fg,
                         activebackground=fg,activeforeground=bg,relief='flat',bd=0,padx=24,pady=10,
                         cursor='hand2',font=(font,11,'bold'),highlightthickness=0)

    def show(self,i):
        self.step=i
        self.back.configure(command=lambda:self.show(self.step-1))
        for w in self.content.winfo_children():w.destroy()
        for j,w in enumerate(self.steps):w.configure(fg=accent if j==i+1 else dim,bg=card if j==i+1 else bg)
        self.back.configure(state='normal' if i in (0,1,2) else 'disabled')
        self.next.configure(text='Next   →' if i<2 else ('Build images' if self.media.get() else 'Build firmware') if i==2 else 'Close',state='normal')
        p=self.content
        self.label(p,brand+'   /   LOCAL BUILD',10,accent,True)
        self.title=self.label(p,['Build options','Choose folders','Review your build','Building locally','Disclaimer'][i],23,fg,True,10)
        if i==-1:
            area=ScrolledText(p,height=15,bg=bg,fg=fg,wrap='word',font=(font,10),padx=10,pady=8,bd=0)
            area.pack(fill='x',pady=12)
            area.insert('end',NOTICE)
            area.configure(state='disabled')
            self.accept.set(False)
            tk.Checkbutton(p,text='I agree to the disclaimer and accept the risks.',variable=self.accept,bg=panel,fg=fg,
                selectcolor=bg,highlightthickness=0,bd=0,activebackground=panel,activeforeground=accent,font=(font,11),
                command=lambda:self.next.configure(state='normal' if self.accept.get() else 'disabled')).pack(anchor='w')
            self.next.configure(state='disabled')
        elif i==0:
            self.label(p,'Choose the project version and what to build on this computer.',11,dim)
            info=tk.Frame(p,bg=card,padx=20,pady=15)
            info.pack(fill='x',pady=22)
            self.label(info,'OUTPUT',9,accent,True)
            self.label(info,target,14,fg,True,5)
            self.label(info,'LLVM 19    •    Python 3    •    Git',10,dim)
            self.label(p,'Source and dependencies',12,fg,True)
            for value,text in [(False,'Latest   -   get the current main branch and missing files'),(True,'Offline   -   use the last verified copy and cached files')]:
                tk.Radiobutton(p,text=text,variable=self.offline,value=value,bg=panel,fg=fg,selectcolor=bg,highlightthickness=0,bd=0,
                    activebackground=panel,activeforeground=accent,font=(font,11),pady=5).pack(anchor='w')
            tk.Checkbutton(p,text='Build Windows drivers and USB media',variable=self.media,bg=panel,fg=fg,highlightthickness=0,selectcolor=bg,activebackground=panel,activeforeground=accent,font=(font,11)).pack(anchor='w',pady=6)
            self.label(p,'Clear this option for firmware only. Full builds use Open Watcom, PowerShell, JWasm and MinGW headers.',10,dim,False,6)
        elif i==1:
            for name,var in [('New or empty output folder',self.out),('Download cache',self.cache)]:
                self.label(p,name,11,fg,True,12)
                row=tk.Frame(p,bg=panel)
                row.pack(fill='x',pady=(0,12))
                tk.Entry(row,textvariable=var,bg=bg,fg=fg,insertbackground=accent,font=(font,11),bd=0).pack(side='left',fill='both',expand=True)
                def choose(v=var):
                    path=filedialog.askdirectory()
                    if path:v.set(path)
                self.button(row,'Browse',choose,False).pack(side='right')
            self.label(p,'Use separate folders. The cache can be reused on your next build.',11,dim)
        elif i==2:
            self.label(p,target,12,fg,True)
            self.label(p,self.out.get(),10,dim)
            self.label(p,'Offline  /  verified local copy' if self.offline.get() else 'Latest  /  current main and missing dependencies',10,accent)
            if self.media.get():
                self.label(p,'Windows drivers + installer' + (' + Live USB' if fire else ''),11,fg,True)
                self.label(p,'Writing to a USB drive is optional. It erases the selected drive and requires separate confirmation.',11,dim,False,15)
        else:
            self.label(p,target,11,accent,True)
            self.label(p,self.out.get(),10,dim)
            self.log=ScrolledText(p,font=('DejaVu Sans Mono',9),height=16,wrap='word',bg=bg,fg=fg,bd=0,padx=12,pady=12,state='disabled')
            self.log.pack(fill='both',expand=True,pady=18)
            self.next.configure(state='disabled')

    def advance(self):
        if self.running or not self.accept.get():return
        if self.step==3:return self.close()
        if self.step==1:
            out,cache=[Path(x.get()).expanduser().resolve() for x in (self.out,self.cache)]
            if not all(x.get().strip() for x in (self.out,self.cache)) or out==cache or out in cache.parents or cache in out.parents or (out.exists() and (not out.is_dir() or any(out.iterdir()))):
                return messagebox.showerror(brand,'Choose an empty output folder and a separate cache.')
            self.out.set(str(out));self.cache.set(str(cache))
        if self.step<2:return self.show(self.step+1)
        if not self.accept.get():return
        cmd=[sys.executable,'-B',str(ROOT/'build_local.py'),self.out.get(),'--cache',self.cache.get(),'--llvm','/usr/lib/llvm-19/bin','--accept-local-risks']
        if not self.media.get():cmd.append('--firmware-only')
        if self.offline.get():cmd.append('--offline')
        self.running=True
        self.show(3)
        threading.Thread(target=self.worker,args=(cmd,),daemon=True).start()

    def worker(self,cmd):
        try:
            offline='--offline' in cmd
            sha=versions.cached() if offline else versions.latest()
            if not sha:raise ValueError('No verified project is cached. Use Latest first.')
            with tempfile.TemporaryDirectory() as work:
                source=Path(work)/'project'
                versions.obtain(sha,offline,source,lambda line:self.events.put(line+'\n'))
                cmd[2]=str(source/'build_local.py')
                with subprocess.Popen(cmd,cwd=source,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,errors='replace') as p:
                    for line in p.stdout:self.events.put(line)
                    self.events.put(p.wait())
        except Exception as exc:self.events.put(str(exc));self.events.put(1)

    def poll(self):
        while not self.events.empty():
            line=self.events.get()
            if isinstance(line,int):
                self.running=False
                self.title.configure(text='Build failed' if line else 'Firmware ready')
                self.next.configure(state='normal')
                if line:self.back.configure(state='normal',command=lambda:self.show(0))
                elif self.media.get():
                    import usb_linux
                    images=[Path(self.out.get())/'work'/('fenix86-'+s+'.img') for s in ('installer-universal','live-usb')]
                    if not fire:images=[Path(self.out.get())/'tools/installer/out/wysedos-installer.img']
                    if all(p.is_file() for p in images):
                        self.title.configure(text='USB images ready' if fire else 'USB installer ready')
                        self.back.configure(text='Write to USB',state='normal',command=lambda:usb_linux.dialog(self.root,images))
                continue
            self.log.configure(state='normal')
            self.log.insert('end',line)
            self.log.see('end')
            self.log.configure(state='disabled')
        self.root.after(100,self.poll)

    def close(self):
        if self.running:return messagebox.showinfo(brand,'Please wait for the current build to finish.')
        self.root.destroy()

if __name__=='__main__':
    window=tk.Tk()
    Wizard(window)
    window.mainloop()
