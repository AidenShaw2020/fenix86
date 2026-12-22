"""Local build wizard for Windows."""
import importlib.util
import os
from pathlib import Path
import queue
import shutil
import subprocess
import sys
import threading
import tkinter as tk
from tkinter import filedialog, messagebox, ttk
from tkinter.scrolledtext import ScrolledText
import tempfile
import build_versions as versions
import notices
from build_versions import ROOT, NAME, NOTICE
from build_tools import PACKAGES, valid, tools, prepare

FIRE = NAME == 'fenix86'
BRAND = 'Fenix86' if FIRE else 'wyseDOS'
BG, PANEL, CARD, ACCENT, TEXT, MUTED = (
    ('#160f0c','#291a14','#41291c','#ff921e','#ffecd2','#ddbfaa') if FIRE else
    ('#091326','#142846','#1f3a5e','#59caff','#f1f7ff','#b3cde9'))
FONT = 'Segoe UI'

def detect():
    def find(k, *paths):
        return next((str(p) for p in paths if p and valid(k,p)), '')
    return dict(llvm=find('llvm',os.getenv('LLVM'),'C:/Program Files/LLVM/bin',
                          Path(shutil.which('clang.exe') or '.').parent),
                watcom=find('watcom',os.getenv('WATCOM'),'C:/WATCOM','C:/WATCOM2'),
                headers=find('headers','C:/msys64/ucrt64/include'),
                ddk='')

def prepare_vbe_source(source):
    # Older verified snapshots predate --open-vbe. Only adapt the temporary
    # extraction, never the archive, and refuse a different build script.
    import hashlib
    script=source/'build_local.py'
    text=script.read_text(encoding='utf8')
    if '--open-vbe' in text:return False
    if hashlib.sha256(text.encode()).hexdigest()!='c0aa9571fb3642b77ae26a95900f040568eda6900a5f24edf12d560603dd25ad':
        raise ValueError('This snapshot needs the Windows 98 DDK. Choose Latest or supply the DDK.')
    text=text.replace('    local_drivers.build(out,cache,llvm,args.watcom.resolve(),args.ddk.resolve(),',
        '    import open_vbe\n    kit=open_vbe.prepare(cache,out,args.watcom.resolve(),args.offline or args.cached_vbe_tools)\n    local_drivers.build(out,cache,llvm,args.watcom.resolve(),kit,')
    text=text.replace("    parser.add_argument('--ddk',",
        "    parser.add_argument('--open-vbe',action='store_true',required=True)\n    parser.add_argument('--cached-vbe-tools',action='store_true')\n    parser.add_argument('--ddk',")
    text=text.replace(",args.ddk]:","]:")
    for item in ('open_vbe.py','velocity-vbe.inc'):
        shutil.copyfile(ROOT/item,source/item)
    script.write_text(text,encoding='utf8')
    return True


def image_choices(out):
    root=Path(out).resolve()
    rels=['work/fenix86-installer-universal.img','work/fenix86-live-usb.img'] if FIRE else ['tools/installer/out/wysedos-installer.img']
    result=[]
    for rel in rels:
        path=(root/rel).resolve()
        if path.is_relative_to(root) and path.is_file() and path.stat().st_size>=512 and path.stat().st_size%512==0:
            with path.open('rb') as src:
                src.seek(510)
                if src.read(2)==b'\x55\xaa':result.append(path)
    return result

def write_usb(parent,images):
    def launch(image):
        try:
            if image not in image_choices(folder):
                raise ValueError('The selected image is no longer available.')
            exe=ROOT/'UsbWriter.exe'
            if not (ROOT/'wizard.json').is_file():
                compiler=Path(os.environ['SystemRoot'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
                exe=Path(tempfile.mkdtemp(prefix='Build-USB-'))/'UsbWriter.exe'
                subprocess.run([compiler,'/nologo','/target:winexe','/reference:System.Management.dll',
                                '/out:'+str(exe),ROOT/'UsbWriter.cs'],check=True,creationflags=subprocess.CREATE_NO_WINDOW)
            os.startfile(str(exe),'runas',subprocess.list2cmdline([str(image)]),str(exe.parent))
            dialog.destroy()
        except Exception as exc:
            messagebox.showerror(BRAND,str(exc),parent=dialog)
    folder=parent.values['out'].get()
    dialog=tk.Toplevel(parent.app)
    dialog.configure(bg=PANEL,padx=22,pady=20)
    dialog.title(BRAND+'  /  USB image')
    dialog.transient(parent.app)
    dialog.grab_set()
    parent.label(dialog,'Choose a USB image',15,True,TEXT).pack(anchor='w',pady=(0,12))
    for image in images:
        parent.button(dialog,image.name,lambda p=image:launch(p),True).pack(fill='x',pady=4)
    parent.label(dialog,'Windows will ask for administrator access. Select and confirm a removable USB disk in the next window. All data on that disk will be erased.',10,False,MUTED,wraplength=390).pack(pady=12)
    parent.button(dialog,'Cancel',dialog.destroy).pack(anchor='e')

class Wizard:
    def __init__(self, app):
        self.app = app
        app.title(BRAND+'  |  Local build')
        app.configure(bg=BG)
        app.minsize(790,600)
        app.geometry('860x660')
        app.protocol('WM_DELETE_WINDOW',self.close)
        self.step = -1
        self.checking = True
        self.latest = self.saved = None
        self.problem = ''
        self.channel = tk.StringVar(value='Latest')
        self.busy = False
        self.events = queue.Queue()
        self.accept = tk.BooleanVar()
        self.full = tk.BooleanVar(value=True)
        self.auto = tk.BooleanVar(value=True)
        self.advanced = tk.BooleanVar()
        self.values = {k:tk.StringVar(value=v) for k,v in dict(
            out=str(Path.home()/(NAME+'-build')),cache=str(Path.home()/'.cache'/NAME),**detect()).items()}
        self.info = tk.StringVar()
        self.side = tk.Frame(app,bg=BG,width=206)
        self.side.pack(side='left',fill='y')
        self.side.pack_propagate(False)
        path=ROOT/('native/assets/fenix86-splash.png' if FIRE else 'docs/img/logo.png')
        try:
            from PIL import Image, ImageTk
            with Image.open(path) as logo:
                logo.thumbnail((176,126),Image.Resampling.LANCZOS)
                self.logo=ImageTk.PhotoImage(logo)
        except ImportError:
            logo=tk.PhotoImage(file=str(path))
            self.logo=logo.subsample(max(1,(logo.width()+179)//180))
        app.iconphoto(True,self.logo)
        tk.Label(self.side,image=self.logo,bg=BG).pack(pady=(26,6))
        self.label(self.side,BRAND,16,True,ACCENT).pack()
        self.label(self.side,'LOCAL BUILD',9,True,MUTED).pack(pady=(0,30))
        self.steps = []
        for i,s in enumerate(('Disclaimer','Version','Build type','Folders','Tools','Review','Build')):
            l = self.label(self.side,f'  {i+1:02}    {s}',11,True)
            l.pack(fill='x',padx=12,pady=2,ipady=6)
            self.steps.append(l)
        self.button(self.side,'Build guide',lambda:os.startfile(ROOT/'BUILD.md')).pack(side='bottom',pady=24)
        panel = tk.Frame(app,bg=PANEL)
        panel.pack(fill='both',expand=True)
        footer = tk.Frame(panel,bg=PANEL)
        footer.pack(side='bottom',fill='x',padx=26,pady=(4,22))
        self.back = self.button(footer,'Back',lambda:self.show(self.step-1))
        self.back.pack(side='left')
        self.button(footer,'Licenses',lambda:notices.show(app,BG,TEXT,ACCENT,FONT)).pack(side='left',padx=12)
        self.next = self.button(footer,'Next   →',self.advance,True)
        self.next.pack(side='right')
        self.label(panel,'',10,False,ACCENT,textvariable=self.info,wraplength=550).pack(
            side='bottom',anchor='w',padx=26,pady=5)
        self.body = tk.Frame(panel,bg=PANEL)
        self.body.pack(fill='both',expand=True,padx=26,pady=(22,0))
        self.show(-2)
        self.started_lookup=False
        app.after(120,self.poll)

    def label(self,parent,text,size=10,bold=False,color=TEXT,**kw):
        return tk.Label(parent,text=text,anchor='w',justify='left',bg=parent['bg'],fg=color,
            font=(FONT,size,'bold' if bold else 'normal'),**kw)

    def button(self,parent,text,command,primary=False):
        bg,fg = (ACCENT,BG) if primary else (CARD,TEXT)
        return tk.Button(parent,text=text,command=command,bg=bg,fg=fg,activebackground=TEXT,
            activeforeground=BG,disabledforeground=MUTED,relief='flat',bd=0,padx=17,pady=7,
            cursor='hand2',font=(FONT,10,'bold'))

    def line(self,text,color=MUTED):
        self.label(self.body,text,10,False,color,wraplength=540).pack(anchor='w',pady=(0,10))

    def check(self,text,var,callback):
        tk.Checkbutton(self.body,text=text,variable=var,command=callback,bg=PANEL,fg=TEXT,
            selectcolor=BG,activebackground=PANEL,activeforeground=ACCENT,font=(FONT,10),
            anchor='w',wraplength=520,justify='left').pack(fill='x',pady=4)

    def field(self,k,title):
        self.label(self.body,title,10,True).pack(anchor='w',pady=(5,1))
        row = tk.Frame(self.body,bg=PANEL)
        row.pack(fill='x')
        def browse():
            folder = filedialog.askdirectory(parent=self.app,mustexist=k not in ('out','cache'))
            if folder:
                self.values[k].set(folder)
        self.button(row,'Browse',browse).pack(side='right',padx=(8,0))
        e = tk.Entry(row,textvariable=self.values[k],bg=BG,fg=TEXT,insertbackground=TEXT,
                     relief='flat',font=(FONT,10))
        e.pack(fill='x',expand=True,ipady=7)

    def lookup(self):
        def task():
            saved=versions.cached()
            try:
                self.events.put(('refs',versions.latest(),saved,''))
            except Exception as exc:
                self.events.put(('refs',None,saved,str(exc)))
        threading.Thread(target=task,daemon=True).start()

    def source_page(self):
        self.line('Choose the source version for this build. Downloads start after review.')
        for name,description,sha in [
            ('Latest','Current main branch on GitHub',self.latest),
            ('Offline','Last verified copy on this PC',self.saved)]:
            active=self.channel.get()==name
            box=tk.Frame(self.body,bg=CARD if active else BG,padx=14,pady=10)
            box.pack(fill='x',pady=6)
            tk.Radiobutton(box,text=name,variable=self.channel,value=name,
                state='normal' if sha else 'disabled',selectcolor=BG,bg=box['bg'],
                fg=ACCENT if active else TEXT,disabledforeground=MUTED,activebackground=box['bg'],
                activeforeground=ACCENT,command=lambda:self.show(-1),font=(FONT,12,'bold')).pack(anchor='w')
            status=sha[:12] if sha else ('Checking...' if self.checking else 'Unavailable')
            self.label(box,description+'   /   '+status,10,False,MUTED).pack(anchor='w',padx=24)
        self.line('Offline needs the tools and dependencies from a previous build. It never switches to Latest automatically.')
        if not self.checking:
            self.button(self.body,'Check again',self.recheck).pack(anchor='w')
        if self.problem:
            self.info.set('Cannot check GitHub. Verify Git for Windows and the connection.')
        if self.checking or not self.revision():
            self.next.configure(state='disabled',bg=CARD)

    def recheck(self):
        self.checking=True
        self.problem=''
        self.show(-1)
        self.lookup()

    def revision(self):
        return self.saved if self.channel.get()=='Offline' else self.latest

    def show(self,i):
        self.step=i
        self.info.set('')
        for w in self.body.winfo_children():
            w.destroy()
        for j,l in enumerate(self.steps,-2):
            l.configure(bg=ACCENT if i==j else BG,fg=BG if i==j else ACCENT if j<i else MUTED)
        self.back.configure(state='disabled' if i==-2 else 'normal')
        self.next.configure(state='normal',bg=ACCENT,text='Build' if i==3 else 'Next   →')
        title = ['What would you like to build?','Choose your folders','Prepare development tools',
                 'Review your build','Building '+BRAND,'Disclaimer','Choose a version'][i]
        self.title=self.label(self.body,title,18,True)
        self.title.pack(anchor='w',pady=(0,14))
        if i==-2:
            self.accept.set(False)
            notice=ScrolledText(self.body,wrap='word',font=(FONT,10),bg=BG,fg=TEXT,bd=0,padx=12,pady=10,height=10)
            self.check('I agree to the disclaimer and accept the risks.',self.accept,self.enable)
            self.body.winfo_children()[-1].pack_configure(side='bottom')
            notice.pack(fill='both',expand=True,pady=5)
            notice.insert('end',NOTICE)
            notice.configure(state='disabled')
            self.enable()
        elif i==-1:
            self.source_page()
        elif i==0:
            self.line('Build on this PC. Nothing is uploaded or written to a USB drive.')
            for full,heading,detail in [
                (True,'Complete package','Installer, live USB and driver ISO.' if FIRE else 'Installer, runtime and driver ISO.'),
                (False,'Firmware only','BIOS and UEFI binaries.' if FIRE else 'UEFI binary for the Dell Wyse 3040.')]:
                box=tk.Frame(self.body,bg=CARD if full==self.full.get() else BG,padx=16,pady=14)
                box.pack(fill='x',pady=6)
                tk.Radiobutton(box,text=heading,value=full,variable=self.full,selectcolor=BG,
                    bg=box['bg'],fg=ACCENT if full==self.full.get() else TEXT,
                    activebackground=box['bg'],activeforeground=ACCENT,command=lambda:self.show(0),
                    font=(FONT,12,'bold')).pack(anchor='w')
                self.label(box,detail,10,False,TEXT).pack(anchor='w',padx=26)
                self.label(box,'Windows 9x VBE via JWasm + Open Watcom.' if full else 'No driver kit or installation media.',
                           10,False,MUTED).pack(anchor='w',padx=26)
            self.line('Allow at least 12 GB of free space plus room for downloaded tools. See the build guide for host prerequisites.')
        elif i==1:
            self.line('Choose a new or empty folder on a local drive. Keep both paths short and outside the source tree.')
            self.field('out','Build output')
            self.field('cache','Downloads and portable tools')
            self.line('The cache is reused on later builds. You can put it on another drive.')
        elif i==2:
            cache=Path(self.values['cache'].get()).resolve()
            if self.full.get() and self.advanced.get():
                self.field('ddk','Optional Windows 98 DDK - leave blank for JWasm + Watcom')
            for k in self.keys():
                if k=='ddk':continue
                if self.advanced.get():
                    self.field(k,PACKAGES[k][0])
                else:
                    v=self.values[k].get()
                    status=('Detected' if valid(k,v) else 'Check path') if v else (
                        'Cached' if valid(k,tools(cache,k)) else 'Download' if self.channel.get()!='Offline' and self.auto.get() else 'Missing')
                    row=tk.Frame(self.body,bg=CARD)
                    row.pack(fill='x',pady=5)
                    self.label(row,PACKAGES[k][0],10,True).pack(side='left',padx=10,pady=8)
                    self.label(row,status,10,True,ACCENT).pack(side='right',padx=10)
            self.check('Choose tool folders manually',self.advanced,lambda:self.show(2))
            if self.channel.get()!='Offline':
                self.check('Download missing tools from LLVM, Open Watcom and MSYS2 as needed.' if self.full.get()
                           else 'Download LLVM if missing.',self.auto,lambda:self.show(2))
            if self.channel.get()=='Offline':
                self.line('Only installed or cached tools are available offline.')
            else:self.line('Leave optional paths blank for automatic setup.' if self.advanced.get() else 'Downloads start after you review and confirm the build.')
        elif i==3:
            self.line(self.channel.get()+'   /   '+self.revision(),ACCENT)
            self.line(('Complete package' if self.full.get() else 'Firmware only')+'   /   '+self.values['out'].get(),TEXT)
            self.line('Tool downloads: '+(', '.join(PACKAGES[k][0] for k in self.downloads()) or 'None')+
                      ('. Cached dependencies only.' if self.channel.get()=='Offline' else '. Project dependencies will also be prepared locally.'))
            if self.full.get() and not self.values['ddk'].get():
                self.line('VBE tools: JWasm 2.21 and vmdisp9x DIBENG imports (verified cache or download).')
            self.line('Writing an image to USB is optional. It erases the selected drive and requires separate confirmation.')
        else:
            self.next.configure(state='disabled',text='Building...')
            self.back.configure(state='disabled')
            self.bar=ttk.Progressbar(self.body,mode='indeterminate')
            self.bar.pack(fill='x',pady=(0,14))
            self.bar.start()
            self.log=ScrolledText(self.body,wrap='word',font=('Consolas',9),bg=BG,fg=TEXT,bd=0,
                                  padx=12,pady=10,state='disabled')
            self.log.pack(fill='both',expand=True)

    def enable(self):
        self.next.configure(state='normal' if self.accept.get() else 'disabled',bg=ACCENT if self.accept.get() else CARD)

    def keys(self):
        return ['llvm','watcom','headers','ddk'] if self.full.get() else ['llvm']

    def downloads(self):
        cache=Path(self.values['cache'].get()).resolve()
        return [k for k in self.keys() if k in PACKAGES and not self.values[k].get()
                and not valid(k,tools(cache,k))]

    def validate(self):
        if self.step==1:
            if not all(self.values[k].get().strip() for k in ('out','cache')):
                return 'Choose both folders.'
            out,cache=[Path(self.values[k].get()).resolve() for k in ('out','cache')]
            if any(a==b or a in b.parents or b in a.parents for a,b in [(out,cache),(ROOT,out),(ROOT,cache)]):
                return 'Use separate folders outside the project.'
            if out.exists() and (not out.is_dir() or any(out.iterdir())):
                return 'The output folder must be new or empty.'
            if cache.exists() and not cache.is_dir():
                return 'The cache must be a folder.'
        if self.step==2:
            for k in self.keys():
                v=self.values[k].get()
                if k=='ddk' and not v:continue
                if not v and k in PACKAGES and ((self.channel.get()!='Offline' and self.auto.get()) or k not in self.downloads()):
                    continue
                if not valid(k,v):
                    if self.channel.get()=='Offline' and k in PACKAGES:
                        return 'Offline requires '+PACKAGES[k][0]+'. Check its path or use Latest.'
                    return ('Select your Windows 98 DDK root or go back and choose Firmware only.'
                           if k=='ddk' else 'Check the '+PACKAGES[k][0]+' path or clear it for automatic setup.')
            for name in ['git','curl.exe']+(['pwsh.exe'] if self.full.get() else []):
                if not shutil.which(name):
                    return 'Install '+name+' as described in the build guide.'
            for package in ['PIL']+(['pycdlib','pefile'] if self.full.get() else []):
                if not importlib.util.find_spec(package):
                    return 'Missing Python package '+package+'. See the build guide.'
        return ''

    def advance(self):
        if self.busy or not self.accept.get():return
        if self.step==-2:
            if not self.started_lookup:
                self.started_lookup=True
                self.lookup()
            return self.show(-1)
        if self.step==4:
            os.startfile(self.values['out'].get())
            return
        try:
            error=self.validate()
        except OSError as exc:
            error=str(exc)
        if error:
            self.info.set(error)
            return
        if self.step<3:
            self.show(self.step+1)
        elif self.accept.get():
            data={k:self.values[k].get() for k in ['out','cache']+self.keys()}
            self.busy=True
            self.show(4)
            threading.Thread(target=self.worker,args=(data,self.full.get(),self.auto.get(),self.channel.get()=='Offline',self.revision()),daemon=True).start()

    def worker(self,data,full,auto,offline,sha):
        try:
            with tempfile.TemporaryDirectory() as work:
                source=Path(work)/'project'
                versions.obtain(sha,offline,source,lambda msg:self.events.put(msg+'\n'))
                self.build(data,full,auto,offline,source)
        except Exception as exc:
            self.events.put(str(exc)+'\n')
            self.events.put(1)

    def build(self,data,full,auto,offline,source):
        try:
            cache=Path(data.pop('cache')).resolve()
            out=Path(data.pop('out')).resolve()
            cmd=[sys.executable,'-u','build_local.py',str(out),'--cache',str(cache),'--accept-local-risks']
            if offline:cmd.append('--offline')
            if not full:cmd.append('--firmware-only')
            elif not data.get('ddk'):
                data.pop('ddk',None)
                if prepare_vbe_source(source):self.events.put('Applying the bundled VBE build adapter to the temporary copy.\n')
                cmd.append('--open-vbe')
                if not auto and not offline:cmd.append('--cached-vbe-tools')
            for k,v in data.items():
                if not v:
                    if (offline or not auto) and not valid(k,tools(cache,k)):
                        raise ValueError('Automatic download disabled')
                    v=tools(cache,k) if offline or not auto else prepare(cache,k,lambda msg:self.events.put(msg+'\n'))
                cmd.extend(['--'+k,str(v)])
            with subprocess.Popen(cmd,cwd=source,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,
                                  text=True,errors='replace',creationflags=subprocess.CREATE_NO_WINDOW) as proc:
                for line in proc.stdout:self.events.put(line)
                self.events.put(proc.wait())
        except Exception as exc:
            self.events.put(str(exc)+'\n')
            self.events.put(1)

    def poll(self):
        for _ in range(100):
            try:value=self.events.get_nowait()
            except queue.Empty:break
            if isinstance(value,tuple):
                _,self.latest,self.saved,self.problem=value
                self.checking=False
                if not self.latest and self.saved:self.channel.set('Offline')
                if not self.saved and self.latest:self.channel.set('Latest')
                if self.step==-1:self.show(-1)
            elif isinstance(value,int):
                self.busy=False
                self.bar.stop()
                self.title.configure(text='Build failed' if value else 'Build complete')
                self.next.configure(text='Open output',state='disabled' if value else 'normal')
                if value:self.back.configure(state='normal',command=lambda:self.retry())
                elif self.full.get():
                    try:
                        images=image_choices(self.values['out'].get())
                        if images:self.back.configure(state='normal',text='Write to USB',command=lambda:write_usb(self,images))
                    except OSError as exc:messagebox.showerror(BRAND,str(exc))
                self.info.set('Check the log and retry in a fresh folder.' if value else self.values['out'].get())
            else:
                self.log.configure(state='normal')
                self.log.insert('end',value)
                self.log.see('end')
                self.log.configure(state='disabled')
        self.app.after(100,self.poll)

    def retry(self):
        self.back.configure(command=lambda:self.show(self.step-1))
        self.show(1)

    def close(self):
        if self.busy:messagebox.showinfo(BRAND,'Wait for the build to finish.')
        else:self.app.destroy()

def main():
    app=tk.Tk()
    Wizard(app)
    app.mainloop()

if __name__=='__main__':main()
