"""Resolve a selected revision once, pin it for review, then verify the source archive."""
from pathlib import Path
import hashlib
import json
import os
import re
import subprocess
import tempfile
import zipfile

import threading
from contextlib import contextmanager

_local=threading.local()

class BuildStopped(Exception):
    pass

class Control:
    def __init__(self):
        self.lock=threading.Lock()
        self.stopped=False
        self.committing=False
        self.kill=None

    def stop(self):
        with self.lock:
            if self.committing:return False
            self.stopped=True
            if self.kill:self.kill()
            return True

    def check(self):
        if self.stopped:raise BuildStopped('Build stopped.')

    def finish(self):
        with self.lock:
            self.check()
            self.committing=True

    @contextmanager
    def child(self,args,**kw):
        import signal
        with self.lock:
            self.check()
            job=None
            if os.name=='nt':
                import ctypes as c
                k=c.WinDLL('kernel32',use_last_error=True)
                k.CreateJobObjectW.restype=c.c_void_p
                job=c.c_void_p(k.CreateJobObjectW(None,None))
                if not job.value:raise c.WinError(c.get_last_error())
            else:kw['start_new_session']=True
            try:
                p=subprocess.Popen(args,**kw)
                if job:
                    if not k.AssignProcessToJobObject(job,c.c_void_p(int(p._handle))) and p.poll() is None:
                        error=c.WinError(c.get_last_error())
                        p.kill()
                        p.wait()
                        raise error
                    self.kill=lambda:k.TerminateJobObject(job,1)
                else:
                    def kill():
                        if p.poll() is None:
                            try:os.killpg(p.pid,signal.SIGKILL)
                            except ProcessLookupError:pass
                    self.kill=kill
            except Exception:
                if job:k.CloseHandle(job)
                raise
        try:
            with p:
                try:yield p
                except BaseException:
                    self.kill()
                    raise
        finally:
            with self.lock:
                self.kill=None
                if job:k.CloseHandle(job)
            self.check()

    def run(self,args,timeout=None,check=False,**kw):
        with self.child(args,**kw) as proc:
            out,err=proc.communicate(timeout=timeout)
            result=subprocess.CompletedProcess(args,proc.returncode,out,err)
        if check:result.check_returncode()
        return result

def run_git(*args,**kw):
    control=getattr(_local,'control',None)
    return (control.run if control else subprocess.run)(*args,**kw)

def stop_button(w):
    w.control=Control()
    def stop():
        import notices
        parent=w.app if hasattr(w,'app') else w.root
        def active():return getattr(w,'busy',getattr(w,'running',False)) and not w.control.committing
        if not notices.confirm(parent,'Stop build?',
            'The unfinished build will be removed. You can retry in the same folder.',
            'Stop build','Continue building',detail='Your previous build and cached downloads will be kept.',active=active):return
        if w.control.stop():
            w.back.configure(text='Stopping...',state='disabled')
            w.events.put('Stopping build and cleaning the temporary output...\n')
    w.back.configure(text='Stop build',command=stop,state='normal')

def previous_output(path):
    """Recognize wizard output, including pre-marker builds. Never replace a checkout."""
    raw=Path(path).expanduser().absolute()
    out=raw.resolve()
    if raw!=out or out.parent==out or out==Path.home().resolve() or out.is_mount():
        raise ValueError('Choose a local build folder, not a link, home or drive root.')
    for protected in (ROOT, STORE, Path.cwd().resolve()):
        if protected == out or out in protected.parents:
            raise ValueError('Choose an output outside the project and builder cache.')
    if not out.exists():return None
    if not out.is_dir():raise ValueError('The output must be a folder.')
    if not any(out.iterdir()):return None
    image='work/fenix86-installer-universal.img' if NAME=='fenix86' else 'tools/installer/out/wysedos-installer.img'
    marker=out/'.builder-output'
    known=(marker.is_file() and marker.stat().st_size<64 and marker.read_bytes()==NAME.encode('ascii'))
    if ((out/'.git').exists() or (out/'build_local.py').exists() or
        not (out/'BUILD-NOTICE.md').is_file() or not (out/'build_gui.py').is_file() or
        not (known or (out/image).is_file())):
        raise ValueError('Choose an empty folder or an earlier '+NAME+' build folder.')
    st=out.stat()
    return out,st.st_dev,st.st_ino,st.st_mtime_ns

def confirm_output(path,parent):
    from tkinter import messagebox
    previous=previous_output(path)
    if previous is None:return True,None
    out=previous[0]
    backup=out.with_name(out.name+'.previous')
    i=1
    while os.path.lexists(backup):
        i+=1
        backup=out.with_name(out.name+'.previous-'+str(i))
    import notices
    ok=notices.confirm(parent,'Replace previous build?',
        f'After a successful build, your previous output will be saved in:\n{backup}',
        'Replace build',detail=str(out))
    return ok,(previous,backup)

def build_output(cmd,index,plan,run,log):
    out=Path(cmd[index]).resolve()
    def build(target):
        args=list(cmd)
        args[index]=str(target)
        rc=run(args)
        if not rc:
            (target/'.builder-output').write_bytes(NAME.encode('ascii'))
        return rc
    control=getattr(_local,'control',None)
    if not plan:
        if previous_output(out):raise ValueError('Output changed. Confirm the previous build first.')
        out.parent.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(prefix='.b-',dir=out.parent) as tmp:
            stage=Path(tmp)/'new'
            rc=build(stage)
            if rc:return rc
            if control:control.finish()
            if out.exists():out.rmdir()  # only succeeds for an empty directory
            stage.rename(out)
            log('Build ready in '+str(out)+'\n')
            return 0
    previous,backup=plan
    if previous_output(out)!=previous:raise ValueError('Output changed. Select it again.')
    with tempfile.TemporaryDirectory(prefix='.b-',dir=out.parent) as tmp:
        stage=Path(tmp)/'new'
        log('Preparing replacement. The previous build is still in place.\n')
        rc=build(stage)
        if rc:return rc
        if previous_output(out)!=previous or os.path.lexists(backup):
            raise ValueError('Output or backup changed. Previous build retained.')
        if control:control.finish()
        out.rename(backup)
        try:
            if os.path.lexists(out):raise FileExistsError(out)
            stage.rename(out)
        except OSError:
            if not os.path.lexists(out):backup.rename(out)
            else:log('Previous build saved in '+str(backup)+'\n')
            raise
        log('Previous build saved in '+str(backup)+'\nBuild ready in '+str(out)+'\n')
        return 0

ROOT = Path(__file__).resolve().parent
if (ROOT/'wizard.json').is_file():
    config = json.loads((ROOT/'wizard.json').read_text('utf-8'))
    NAME, NOTICE = config['project'], config['notice']
else:
    from build_local import NAME, NOTICE
if NAME not in ('fenix86','wysedos'):
    raise ValueError('Unknown project')
REMOTE = 'https://github.com/AidenShaw2020/'+NAME+'.git'
STORE = (Path(os.environ.get('LOCALAPPDATA',Path.home()))/'LocalBuildTools'/NAME if os.name=='nt' else Path.home()/'.cache'/(NAME+'-builder')/'sources')
POINTER = STORE/'verified.json'

def git(cwd,*args,timeout=180):
    env = {k:v for k,v in os.environ.items() if not k.startswith('GIT_')}
    env.update(GIT_TERMINAL_PROMPT='0', GIT_CONFIG_NOSYSTEM='1', GIT_CONFIG_GLOBAL=os.devnull)
    result = run_git(['git','-c','credential.interactive=false','-c','fetch.fsckObjects=true',
                             '-c','protocol.allow=never','-c','protocol.https.allow=always',*args],
                            cwd=cwd,env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,
                            creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),timeout=timeout)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors='replace').strip()[:300] or 'Git failed')
    return result.stdout.decode(errors='replace').strip()

def commit(value):
    if not isinstance(value,str) or not re.fullmatch('[0-9a-f]{40}',value):
        raise ValueError('Invalid source revision')
    return value

def latest():
    sha,ref = git(ROOT,'ls-remote','--exit-code',REMOTE,'refs/heads/main',timeout=15).split()
    if ref!='refs/heads/main':
        raise ValueError('Expected main')
    return commit(sha)

def digest(path):
    with path.open('rb') as src:
        return hashlib.file_digest(src,'sha256').hexdigest()

def validate(path,sha):
    with zipfile.ZipFile(path) as z:
        if z.comment!=commit(sha).encode() or z.testzip() is not None:
            raise ValueError('Invalid project archive')
        if 'build_local.py' not in z.namelist() or json.loads(z.read('local-build/inputs.json'))['project']!=NAME:
            raise ValueError('Missing or incorrect build recipe')
        for entry in z.infolist():
            parts=Path(entry.filename)
            if parts.drive or parts.root or '..' in parts.parts or ':' in entry.filename or (entry.external_attr>>28)==10:
                raise ValueError('Unexpected archive path')

def cached():
    try:
        meta=json.loads(POINTER.read_text('utf8'))
        sha=commit(meta['commit'])
        path=STORE/(sha+'.zip')
        if digest(path)==meta['sha256']:
            validate(path,sha)
            return sha
    except (OSError,ValueError,TypeError,KeyError,zipfile.BadZipFile):
        pass
    return None

def obtain(sha,offline,destination,log):
    sha=commit(sha)
    archive=STORE/(sha+'.zip')
    if cached()!=sha:
        if offline:
            raise ValueError('Offline copy is missing or changed. Run Latest first.')
        log('Downloading '+NAME+' at '+sha)
        STORE.mkdir(parents=True,exist_ok=True)
        with tempfile.TemporaryDirectory(dir=STORE) as temp:
            path=Path(temp)
            git(path,'init','--bare','--quiet')
            git(path,'fetch','--no-tags','--depth=1',REMOTE,sha)
            if git(path,'rev-parse','FETCH_HEAD^{commit}')!=sha:
                raise ValueError('The downloaded commit differs from the reviewed version.')
            git(path,'fsck','--strict','--no-dangling',sha)
            package=path/'sources.zip'
            git(path,'archive','--format=zip','--output='+str(package),sha)
            validate(package,sha)
            record=path/'verified.json'
            record.write_text(json.dumps(dict(commit=sha,sha256=digest(package),title=subject(git(path,'show','-s','--format=%s',sha)))),'utf8')
            package.replace(archive)
            record.replace(POINTER)
    log('Using verified sources at '+sha)
    with zipfile.ZipFile(archive) as z:
        z.extractall(destination)

# First revisions with the common Windows and Debian build recipe.
FIRST = {'fenix86':'e2aa8e11a5a8df523c80aa4d20fa499cb7d3a344',
         'wysedos':'0dc656f8d70c7e710b971e3bb30e26a56de1846d'}

def subject(text):
    return ' '.join(text.split())[:300] if isinstance(text,str) else ''

def history():
    # A shallow, metadata-only fetch keeps this list on the same origin as
    # the verified archive. No checkout or execution of historical sources.
    with tempfile.TemporaryDirectory() as tmp:
        git(tmp,'init','--bare','--quiet')
        git(tmp,'fetch','--no-tags','--depth=101','--filter=tree:0',REMOTE,'refs/heads/main',timeout=25)
        data=git(tmp,'log','--first-parent','-101','--format=%H%x09%cs%x09%s','FETCH_HEAD')
    rows=[]
    for line in data.split('\n'):
        sha,date,title=(line+'\t').split('\t',2)
        rows.append((commit(sha),date,subject(title) or '(untitled)'))
        if sha==FIRST[NAME]:break
    return rows

class RevisionChoice:
    def __init__(self):
        self.rows=[]
        self.saved=self.previous=None
        self.titles={}
        self.loading=False
        self.error=''
        self.mode='Latest'

    def load(self,events):
        import threading
        if self.loading:return
        self.loading=True
        def lookup():
            saved=cached()
            try:
                meta=json.loads(POINTER.read_text('utf8')) if saved else {}
                title=subject(meta.get('title')) if meta.get('commit')==saved else ''
            except (OSError,ValueError,AttributeError):
                title=''
            try:
                events.put(('refs',history(),saved,title,''))
            except Exception:
                events.put(('refs',[],saved,title,'Cannot load GitHub history. Check Git and the connection.'))
        threading.Thread(target=lookup,daemon=True).start()

    def update(self,event):
        _,self.rows,self.saved,title,self.error=event
        self.loading=False
        self.titles={self.saved:title} if self.saved and title else {}
        self.titles.update({sha:name for sha,_,name in self.rows})
        if self.previous not in [r[0] for r in self.rows[1:]]:
            self.previous=None
        if self.mode=='Latest' and not self.rows and self.saved:self.mode='Offline'

    def sha(self):
        if self.loading:return None
        if self.mode=='Offline':return self.saved
        if self.mode=='Previous':return self.previous
        return self.rows[0][0] if self.rows else None

    def title(self):
        return self.titles.get(self.sha(),'Title unavailable for this cached copy')

    def display(self,parent,button,refresh,recheck,colors,font):
        import tkinter as tk
        from tkinter import ttk
        bg,card,fg,accent,dim=colors
        self.var=tk.StringVar(parent,value=self.mode)
        def select():
            self.mode=self.var.get()
            refresh()
        def radio(text,mode,enabled):
            tk.Radiobutton(parent,text=text,variable=self.var,value=mode,
                command=select,selectcolor=card,bg=bg,fg=accent if self.mode==mode else fg,
                activebackground=bg,activeforeground=accent,disabledforeground=dim,
                state='normal' if enabled and not self.loading else 'disabled',
                font=(font,11,'bold'),bd=0,highlightthickness=0).pack(anchor='w',pady=2)
        radio('Latest   /   main','Latest',self.rows)
        radio('Previous   /   select a commit','Previous',len(self.rows)>1)
        options=self.rows[1:]
        values=[date+'   '+sha[:10]+'   '+name for sha,date,name in options]
        combo=ttk.Combobox(parent,state='readonly' if values and not self.loading else 'disabled',
                           values=values,height=9,font=(font,10))
        combo.pack(fill='x',padx=(22,0),pady=(1,5))
        combo.set('Checking versions…' if self.loading else 'Choose an earlier version' if values else 'No earlier versions available')
        for i,row in enumerate(options):
            if row[0]==self.previous:combo.current(i)
        def picked(event):
            i=combo.current()
            if 0<=i<len(options):
                self.previous=options[i][0]
                self.var.set('Previous')
                select()
        combo.bind('<<ComboboxSelected>>',picked)
        radio('Offline   /   last verified download','Offline',self.saved)
        sha=self.sha()
        label=(sha[:12]+'   '+self.title()) if sha else ('Checking versions…' if self.loading else 'Choose an available version.')
        tk.Label(parent,text=label,wraplength=505,anchor='w',justify='left',bg=bg,fg=accent,
                 font=(font,10)).pack(fill='x',pady=4)
        if self.error:
            tk.Label(parent,text=self.error,bg=bg,fg=dim,font=(font,9)).pack(anchor='w')
        if not self.loading:
            tk.Button(parent,text='Refresh versions',command=recheck,relief='flat',bd=0,padx=10,pady=3,
                      bg=card,fg=fg,activebackground=accent,activeforeground=bg).pack(anchor='w')
        button.configure(state='normal' if sha else 'disabled')
