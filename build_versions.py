"""Resolve main once, pin it for review, then verify the source archive."""
from pathlib import Path
import hashlib
import json
import os
import re
import subprocess
import tempfile
import zipfile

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
    result = subprocess.run(['git','-c','credential.interactive=false','-c','fetch.fsckObjects=true',
                             '-c','protocol.allow=never','-c','protocol.https.allow=always',*args],
                            cwd=cwd,env=env,stdout=subprocess.PIPE,stderr=subprocess.PIPE,
                            creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0),timeout=timeout)
    if result.returncode:
        raise RuntimeError(result.stderr.decode(errors='replace').strip()[:300] or 'Git failed')
    return result.stdout.decode().strip()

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
        log('Downloading '+NAME+' main at '+sha)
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
            record.write_text(json.dumps(dict(commit=sha,sha256=digest(package))),'utf8')
            package.replace(archive)
            record.replace(POINTER)
    log('Using verified sources at '+sha)
    with zipfile.ZipFile(archive) as z:
        z.extractall(destination)
