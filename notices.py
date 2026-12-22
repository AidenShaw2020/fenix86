"""Offline license viewer shared by the Windows and Debian launchers."""
from pathlib import Path
import tkinter as tk
from tkinter import ttk
from tkinter.scrolledtext import ScrolledText

ROOT=Path(__file__).resolve().parent

def files():
    names=['BUILDER-LICENSES.md','LICENSE','BUILD-NOTICE.md','disks/386/SeaBIOS-NOTICE.txt',
           'disks/386/SeaBIOS-COPYING.txt','disks/386/SeaBIOS-COPYING.LESSER.txt',
           'disks/386/gm.sf2.LICENSE.txt','efi/platform/igt/COPYING','pc/LICENSE-X86Pi','pc/nuked/LICENSE']
    return [ROOT/name for name in names]+sorted(
        f for f in (ROOT/'LICENSES').rglob('*') if f.is_file() and f.suffix.lower() in ('.md','.txt'))

def entry(p):
    rel=p.relative_to(ROOT).as_posix()
    if rel.startswith('LICENSES/'):
        return rel[9:].rsplit('.',1)[0].replace('/','  /  ') if rel.startswith('LICENSES/Firmware/') else 'Components  /  '+rel[9:].rsplit('.',1)[0].replace('/','  /  ')
    return {'BUILDER-LICENSES.md':'Builder and dependencies','LICENSE':'GNU GPL version 3','BUILD-NOTICE.md':'Disclaimer',
            'disks/386/gm.sf2.LICENSE.txt':'Audio  /  GeneralUser GS','efi/platform/igt/COPYING':'Graphics  /  Intel IGT',
            'pc/LICENSE-X86Pi':'PC  /  X86Pi','pc/nuked/LICENSE':'Audio  /  Nuked OPL3'}.get(rel,'Firmware  /  '+p.stem)

def show(parent,bg,fg,accent,font):
    win=tk.Toplevel(parent)
    win.title('Licenses and third-party notices')
    win.geometry('760x510')
    win.transient(parent)
    win.configure(bg=bg,padx=22,pady=18)
    tk.Label(win,text='Licenses and notices',bg=bg,fg=accent,font=(font,15,'bold')).pack(anchor='w')
    paths=files()
    groups=['Overview','Firmware','Components','Tools']
    buttons=tk.Frame(win,bg=bg)
    buttons.pack(fill='x',pady=(10,0))
    def section(p):
        rel=p.relative_to(ROOT).as_posix()
        if 'Firmware/' in rel or 'SeaBIOS' in rel:return 'Firmware'
        if 'Tools/' in rel:return 'Tools'
        return 'Overview' if p.parent==ROOT else 'Components'
    def switch(group):
        paths[:]=[p for p in files() if section(p)==group]
        select.configure(values=[entry(p).replace('Components  /  ','').replace(group+'  /  ','') for p in paths])
        select.current(0)
        for btn in buttons.winfo_children():btn.configure(fg=accent if btn['text']==group else fg)
        display()
    for group in groups:
        tk.Button(buttons,text=group,bg=bg,fg=fg,activebackground=bg,activeforeground=accent,font=(font,10,'bold'),relief='flat',bd=0,padx=10,
                  command=lambda key=group:switch(key)).pack(side='left')
    select=ttk.Combobox(win,state='readonly',height=16)
    select.pack(fill='x',pady=12)
    text=ScrolledText(win,wrap='word',font=(font,10),fg=fg,bg=bg,relief='flat',padx=8,pady=8)
    text.pack(fill='both',expand=True)
    def display(*args):
        text.configure(state='normal')
        text.delete('1.0','end')
        text.insert('end',paths[select.current()].read_text('utf-8-sig',errors='replace'))
        text.configure(state='disabled')
        text.yview_moveto(0)
    select.bind('<<ComboboxSelected>>',display)
    switch('Overview')
    win.bind('<Escape>',lambda e:win.destroy())
    win.grab_set()

BUILDER_VERSION = '1.3.1'

def check_version(project):
    """Both packagers must ship notices and download links for the same tag."""
    brand = {'fenix86':'Fenix86', 'wysedos':'wyseDOS'}[project]
    version = BUILDER_VERSION
    tag = 'builder-v'+version
    source = 'https://github.com/AidenShaw2020/'+project+'/tree/'+tag
    lines = (ROOT/'BUILDER-LICENSES.md').read_text('utf-8-sig').splitlines()
    if lines[0] != brand+' Builder '+version or [s for s in lines if '/tree/builder-v' in s] != [source]:
        raise ValueError('Builder license heading or source link does not match '+tag)
    for doc in ('README.md','BUILD.md'):
        text=(ROOT/doc).read_text('utf-8-sig')
        if '/releases/download/'+tag+'/'+brand+'-Builder.exe' not in text or project+'-builder_'+version+'_amd64.deb' not in text:
            raise ValueError(doc+' has inconsistent builder download versions')
