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

def confirm(parent,title,body,action,safe='Cancel',detail='',warning='',active=None):
    """Keep the safe action focused. Closing the window never confirms."""
    label,base,card,fg,accent,font=parent.builder_theme
    win=tk.Toplevel(parent)
    win.withdraw()
    win.title(label+'  |  '+title)
    win.transient(parent)
    win.configure(bg=base)
    style_caption(win,base,fg)
    win.resizable(False,False)
    result=False
    def accept():
        nonlocal result
        result=not active or active()
        win.destroy()
    def line(text,color,size=10,bold=False,surface=None):
        box=tk.Label(win,text=text,fg=color,bg=surface or base,anchor='w',justify='left',
                     wraplength=452,font=(font,size,'bold' if bold else 'normal'),
                     padx=12 if surface else 0,pady=10 if surface else 0)
        box.pack(fill='x',padx=24,pady=(0,12))
    tk.Frame(win,bg=accent,height=3).pack(fill='x',pady=(0,20))
    line(title,fg,16,True)
    if detail:line(detail,fg,surface=card)
    line(body,fg)
    if warning:line(warning,'#ff968b',10,True)
    row=tk.Frame(win,bg=base,width=472,height=42)
    row.pack(fill='x',padx=24,pady=(6,22))
    row.pack_propagate(False)
    def button(text,cmd,bg,color):
        b=tk.Button(row,text=text,command=cmd,font=(font,10,'bold'),relief='flat',
                    bg=bg,fg=color,activebackground=fg,activeforeground=base,
                    highlightthickness=1,highlightcolor=fg,highlightbackground=base,
                    padx=16,pady=7,bd=0,cursor='hand2')
        b.bind('<Return>',lambda e:b.invoke())
        return b
    keep=button(safe,win.destroy,card,fg)
    keep.pack(side='left')
    button(action,accept,accent,base).pack(side='right')
    win.bind('<Escape>',lambda _:win.destroy())
    win.update_idletasks()
    x=parent.winfo_rootx()+(parent.winfo_width()-win.winfo_reqwidth())//2
    y=parent.winfo_rooty()+(parent.winfo_height()-win.winfo_reqheight())//2
    win.geometry(f'+{x}+{y}')
    win.deiconify()
    win.wait_visibility()
    win.grab_set()
    keep.focus_set()
    def check():
        if not active():win.destroy()
        else:win.after(120,check)
    if active:win.after(120,check)
    parent.wait_window(win)
    return result

def style_caption(window, background, foreground):
    """Style this native caption only. Respect high contrast and older desktops."""
    import sys
    if sys.platform!='win32':return
    import ctypes as c
    class HighContrast(c.Structure):
        _fields_=[('size',c.c_uint32),('flags',c.c_uint32),('scheme',c.c_void_p)]
    def apply():
        contrast=HighContrast()
        contrast.size=c.sizeof(contrast)
        user=c.windll.user32
        if not user.SystemParametersInfoW(0x42,contrast.size,c.byref(contrast),0) or contrast.flags&1:
            return
        user.GetAncestor.restype=c.c_void_p
        hwnd=user.GetAncestor(c.c_void_p(window.winfo_id()),2)
        if not hwnd:return
        def put(attr,value):
            color=c.c_uint32(value)
            return c.windll.dwmapi.DwmSetWindowAttribute(c.c_void_p(hwnd),attr,c.byref(color),4)
        def rgb(text):
            return sum(int(text[1+2*i:3+2*i],16)<<(8*i) for i in range(3))
        if put(20,1)!=0:put(19,1)
        if sys.getwindowsversion().build>=22000:
            put(35,rgb(background))
            put(36,rgb(foreground))
            put(34,rgb(background))
    def mapped(event):
        if event.widget is window:
            window.after_idle(apply)
    window.bind('<Map>',mapped,add='+')

def show(parent,bg,fg,accent,font):
    win=tk.Toplevel(parent)
    win.title('Licenses and third-party notices')
    win.geometry('760x510')
    win.transient(parent)
    style_caption(win,bg,fg)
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
    from usb_page import style_log
    style_log(text,parent.builder_theme[2],accent,fg)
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

BUILDER_VERSION = '1.3.2'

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
