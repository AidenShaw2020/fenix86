"""Offline license viewer shared by the Windows and Debian launchers."""
from pathlib import Path
import tkinter as tk
from tkinter import ttk
from tkinter.scrolledtext import ScrolledText

ROOT=Path(__file__).resolve().parent

def files():
    return [ROOT/name for name in ('BUILDER-LICENSES.md','LICENSE','BUILD-NOTICE.md')]+sorted(
        f for f in (ROOT/'LICENSES').rglob('*') if f.is_file() and f.suffix.lower() in ('.md','.txt'))

def show(parent,bg,fg,accent,font):
    win=tk.Toplevel(parent)
    win.title('Licenses and third-party notices')
    win.geometry('760x510')
    win.transient(parent)
    win.configure(bg=bg,padx=22,pady=18)
    tk.Label(win,text='Licenses and notices',bg=bg,fg=accent,font=(font,15,'bold')).pack(anchor='w')
    paths=files()
    select=ttk.Combobox(win,state='readonly',values=[str(p.relative_to(ROOT)) for p in paths])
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
    select.current(0)
    display()
    win.bind('<Escape>',lambda e:win.destroy())
    win.grab_set()
