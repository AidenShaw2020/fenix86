"""Local build frontend. The worker runs in a separate process."""
from pathlib import Path
import os, queue, subprocess, sys, threading
import tkinter as tk
from tkinter import ttk, filedialog, messagebox
from tkinter.scrolledtext import ScrolledText
from build_local import NAME,NOTICE,ROOT

def main(test=False):
    app=tk.Tk()
    if test:app.withdraw()
    app.title(('Fenix86' if NAME=='fenix86' else 'wyseDOS')+' | Local build')
    frame=ttk.Frame(app,padding=16)
    frame.pack(fill='both',expand=True)
    frame.columnconfigure(1,weight=1)
    ttk.Label(frame,text='Build on this PC',font=('Segoe UI',15,'bold')).grid(row=0,column=0,columnspan=3,sticky='w')
    fields={}
    def browse(v):
        value=filedialog.askdirectory(parent=app)
        if value:v.set(value)
    for i,(name,key,default) in enumerate([
        ('New output folder','',str(Path.home()/(NAME+'-build'))),
        ('Download cache','--cache',str(Path.home()/'.cache'/NAME)),
        ('LLVM bin','--llvm',os.environ.get('LLVM','C:/Program Files/LLVM/bin')),
        ('Open Watcom','--watcom',os.environ.get('WATCOM','C:/WATCOM')),
        ('Windows 98 DDK','--ddk','C:/98DDK'),
        ('MinGW headers','--headers','C:/msys64/ucrt64/include')],1):
        v=fields[key]=tk.StringVar(value=default)
        ttk.Label(frame,text=name).grid(row=i,column=0,sticky='w')
        ttk.Entry(frame,textvariable=v,width=63).grid(row=i,column=1,sticky='ew',padx=8)
        ttk.Button(frame,text='Browse',command=lambda v=v:browse(v)).grid(row=i,column=2)
    ttk.Label(frame,text=NOTICE,wraplength=680,justify='left').grid(row=7,column=0,columnspan=3,pady=10,sticky='w')
    accepted=tk.BooleanVar()
    status=tk.StringVar(value='Review the local build notice before continuing.')
    output=ScrolledText(frame,height=8,width=85,wrap='word',state='disabled')
    output.grid(row=10,column=0,columnspan=3,sticky='nsew',pady=6)
    frame.rowconfigure(10,weight=1)
    events=queue.Queue()
    def worker(cmd):
        try:
            proc=subprocess.Popen(cmd,cwd=ROOT,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,errors='replace')
            for line in proc.stdout:events.put(line)
            events.put(proc.wait())
        except Exception as e:
            events.put(str(e)+'\n')
            events.put(1)
    busy=False
    def refresh():
        button.configure(state='normal' if accepted.get() and not busy else 'disabled')
    def start():
        nonlocal busy
        if busy or not accepted.get():return
        if any(not v.get().strip() for v in fields.values()):
            messagebox.showerror('Missing path','Fill in all paths.');return
        cmd=[sys.executable,'-u',str(ROOT/'build_local.py'),fields[''].get(),'--accept-local-risks']
        for k,v in fields.items():
            if k:cmd.extend([k,v.get()])
        busy=True
        status.set('Building locally. See progress below.')
        refresh()
        threading.Thread(target=worker,args=(cmd,),daemon=True).start()
    def poll():
        nonlocal busy
        for _ in range(100):
            try:value=events.get_nowait()
            except queue.Empty:break
            if isinstance(value,int):
                busy=False
                status.set('Build failed. Review the log and retry in a fresh folder.' if value else 'Done. See the output folder and BUILD.md.')
                refresh()
            else:
                output.configure(state='normal')
                output.insert('end',value)
                output.see('end')
                output.configure(state='disabled')
        app.after(100,poll)
    ttk.Checkbutton(frame,text='I have read the notice and accept the risks of my local build.',variable=accepted,command=refresh).grid(row=8,column=0,columnspan=3,sticky='w')
    button=ttk.Button(frame,text='Build',command=start)
    button.grid(row=9,column=2)
    ttk.Label(frame,textvariable=status).grid(row=9,column=0,columnspan=2,sticky='w')
    app.protocol('WM_DELETE_WINDOW',lambda:messagebox.showinfo('Local build','Wait for the build to finish.') if busy else app.destroy())
    refresh()
    if test:
        assert button.instate(['disabled'])
        accepted.set(True)
        refresh()
        assert button.instate(['!disabled'])
        app.destroy()
        return
    poll()
    app.mainloop()
if __name__=='__main__':main()
