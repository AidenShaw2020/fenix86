"""Recreate pinned source files and build locally. No upload or physical disk access."""
import argparse, concurrent.futures, gzip, hashlib, json, os, shutil, subprocess
import sys, tempfile, zipfile
from pathlib import Path
from functools import lru_cache

ROOT=Path(__file__).resolve().parent
SPEC=ROOT/'local-build'
LOCK=json.loads((SPEC/'inputs.json').read_text('utf-8'))
NAME=LOCK['project']

def sha(p):
    with p.open('rb') as f:
        return hashlib.file_digest(f,'sha256').hexdigest()

def verify(path,expected):
    if not path.is_file() or sha(path)!=expected:
        raise ValueError(f'Checksum mismatch for {path.name}')
    return path

def save(path,data):
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_bytes(data)

def fetch(cache,key,offline):
    info=LOCK['sources'][key]
    target=cache/key
    if not target.exists():
        if offline: raise FileNotFoundError(f'Missing offline input {key}')
        print('Downloading',key,flush=True)
        with tempfile.NamedTemporaryFile(dir=cache,delete=False) as t:
            tmp=Path(t.name)
        try:
            subprocess.run(['curl.exe' if os.name=='nt' else 'curl','--proto','=https','--proto-redir','=https','--fail','--silent',
                            '--show-error','--location','--retry','2','--max-time','1800','-o',str(tmp),info['url']],check=True)
            verify(tmp,info['sha256']).replace(target)
        finally:
            tmp.unlink(missing_ok=True)
    verify(target,info['sha256'])
    print('Verified',key,flush=True)

def restore(cache,out):
    archives={}
    def read(meta,name):
        if 'from' not in meta:
            data=(SPEC/'additions'/name).read_bytes()
        else:
            p=cache/meta['from']
            if 'member' in meta:
                if p not in archives:
                    z=zipfile.ZipFile(p)
                    names={s.split('/',1)[1]:s for s in z.namelist() if '/' in s and not s.endswith('/')}
                    archives[p]=(z,names)
                z,names=archives[p]
                data=z.read(names[meta['member']])
            else: data=p.read_bytes()
            if 'patch' in meta or 'eol' in meta:
                data=data.replace(b'\r\n',b'\n')
            if 'patch' in meta:
                lines=data.splitlines(keepends=True)
                chunks=json.loads((SPEC/'patches'/meta['patch']).read_text('utf-8'))
                data=b''.join(c.encode('utf8') if isinstance(c,str) else b''.join(lines[c[0]-1:c[1]]) for c in chunks)
            if meta.get('eol')=='crlf':data=data.replace(b'\n',b'\r\n')
        if hashlib.sha256(data).hexdigest()!=meta['sha256']:
            raise ValueError('Patch verification failed for '+name)
        return data
    try:
        for name,meta in LOCK['files'].items():save(out/name,read(meta,name))
        print('Reconstructing Velocity9x source package',flush=True)
        v=out/'drivers/windows9x/velocity9x/velocity9x-wysedos-g5k-src.zip'
        with zipfile.ZipFile(v,'w') as package:
            for name,meta in sorted(LOCK['velocity'].items()):
                data=read(meta,name)
                save(out/'work/driver-source'/name,data)
                info=zipfile.ZipInfo(name)
                info.create_system=0
                info.compress_type=zipfile.ZIP_DEFLATED
                info.external_attr=0o100644<<16
                package.writestr(info,data)
        verify(v,LOCK['generated'][v.relative_to(out).as_posix()])
    finally:
        for z,names in archives.values():z.close()

def build(args):
    out=args.destination.resolve()
    if out==ROOT or ROOT in out.parents:raise ValueError('Choose an output outside the source tree')
    if out.exists() and any(out.iterdir()):raise ValueError('Choose a new or empty destination')
    cache=args.cache.resolve()
    if cache==ROOT or ROOT in cache.parents or cache==out or out in cache.parents:
        raise ValueError('Keep the download cache outside source and output')
    cache.mkdir(parents=True,exist_ok=True)
    if NAME=='fenix86':
        import tarfile
        archive='linux-firmware-20261124.tar.xz'
        fetch(cache,archive,args.offline)
        required={'rtl_nic/'+k:k for k in LOCK['sources'] if k.startswith('rtl') and k.endswith('.fw') and not (cache/k).exists()}
        if required:
            with tarfile.open(cache/archive,'r:xz') as tar:
                for info in tar:
                    key=info.name.partition('/')[2]
                    if key not in required or not info.isfile():continue
                    k=required.pop(key)
                    data=tar.extractfile(info).read()
                    if hashlib.sha256(data).hexdigest()!=LOCK['sources'][k]['sha256']:raise ValueError(k)
                    save(cache/k,data)
                    if not required:break
            if required:raise ValueError('Missing Realtek firmware')
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        list(pool.map(lambda key:fetch(cache,key,args.offline),LOCK['sources']))
    gitbin=Path(shutil.which('git') or 'C:/Program Files/Git/cmd/git.exe').resolve().parents[1]
    windows=os.name=='nt'
    bash=gitbin/'bin/bash.exe' if windows else Path('/bin/bash')
    llvm=args.llvm.resolve()
    for exe in [bash]+[llvm/(tool+('.exe' if windows else '')) for tool in ('clang','lld-link','llvm-nm','llvm-objcopy','ld.lld')]:
        if not exe.is_file():raise FileNotFoundError(exe)
    print('Creating isolated local tree',out,flush=True)
    shutil.copytree(ROOT,out,dirs_exist_ok=True,ignore=shutil.ignore_patterns('.git','.github','local-build','__pycache__','work','build','out','build_local.py','LEDGER.md','AGENTS.md'))
    restore(cache,out)
    env=dict(os.environ,SOURCE_DATE_EPOCH='1796256000',LLVM=str(llvm),CHERE_INVOKING='1',PYTHON=sys.executable)
    env.pop('INCLUDE',None)
    for k in list(env):
        if k.startswith(('FENIX86_', 'WYSEDOS_')):del env[k]
    def run(*cmd,cwd=out):
        subprocess.run(cmd,check=True,cwd=cwd,env=env)
    if NAME=='fenix86':
        pci=subprocess.check_output([gitbin/'usr/bin/gzip.exe' if windows else 'gzip','-9nc',cache/'pci.ids'])
        save(out/'native/setup/pci.ids.gz',pci[:4]+bytes.fromhex('2a511f6b')+pci[8:])
        shutil.copyfile(ROOT/'native/assets/fenix86-splash.rgb',out/'native/assets/fenix86-splash.rgb')
    run(sys.executable,'tools/vgabios/patch.py')
    run(sys.executable,'mklogo.py',cwd=out/'tools/logo')
    for f,h in LOCK['generated'].items():verify(out/f,h)
    print('Restored all pinned source and generated input hashes',flush=True)
    if args.prepare_only:return
    if NAME=='fenix86':
        for repo,ref,dest,commit in [
            ('uACPI/uACPI','7.0.0','uacpi-7.0.0','686a9a52d9ad72690406d7cada82801377d5e2fa'),
            ('lwip-tcpip/lwip','STABLE-2_2_1_RELEASE','lwip-2.2.1','77dcd25a72509eb83f72b033d219b1d40cd8eb95'),
            ('tuxera/ntfs-3g','2022.10.3','ntfs-3g','78414d93613532fd82f3a82aba5d4a1c32898781')]:
            src=cache/commit
            if not src.exists():
                if args.offline:raise FileNotFoundError('Missing checkout '+repo)
                run('git','clone','-q','--depth','1','--branch',ref,'https://github.com/'+repo+'.git',src)
            dest=out/'work'/dest
            run('git','-c','advice.detachedHead=false','-c','core.autocrlf='+('true' if windows and repo.startswith('uACPI/') else 'false'),'clone','--no-local','-q',src,dest)
            if subprocess.check_output(['git','-C',dest,'rev-parse','HEAD']).decode().strip()!=commit:
                raise ValueError('Unexpected commit for '+repo)
    env['LLVM']='/'+llvm.drive[0].lower()+llvm.as_posix()[2:] if windows else str(llvm)
    print('Compiling firmware',flush=True)
    run(bash,*(['native/build.sh','all'] if NAME=='fenix86' else ['efi/build.sh']))
    print('Firmware build complete',flush=True)

    if args.firmware_only and not args.linux_images:return
    import local_drivers
    if not windows:
        if not getattr(args,'linux_images',False):
            import linux_tools
            local_drivers.build(out,cache,llvm,*linux_tools.prepare(cache,out,llvm,args.offline),args.offline)
    else:
        kit=args.ddk.resolve()
        if args.open_vbe:
            import open_vbe
            kit=open_vbe.prepare(cache,out,args.watcom.resolve(),args.offline or args.cached_vbe_tools)
        local_drivers.build(out,cache,llvm,args.watcom.resolve(),kit,args.headers.resolve(),args.offline)
    if NAME=='fenix86':
        from local_gpu import prepare_gpu
        gpu=prepare_gpu(cache,out)
        run(sys.executable,'local_images.py',llvm,gpu)
        shutil.copytree(gpu/'LICENSES',out/'work/firmware-notices')
        shutil.copyfile(gpu/'drivers/gpu/drm/nouveau/nvkm/engine/gr/fuc/hub.fuc',out/'work/firmware-notices/Nouveau-hub.fuc')
    else:
        run(bash,'tools/installer/build.sh','out/wysedos-installer.img','../../work/nt5.iso')
    print('Local media build complete',flush=True)

NOTICE="Local build only. This experimental software is provided as is, without warranty to the extent permitted by law. Building, installing or running it can cause data loss or damage. Back up your data first.\n\nYou assume the risks of your own actions. You are responsible for checking that you have permission to obtain, build, use and redistribute each component. Third-party terms still apply. The build downloads code and firmware and runs build scripts on your computer. Review the sources, patches and licenses before continuing. No permission to redistribute the resulting image is implied.\n\nTo the fullest extent allowed by applicable law, the authors and contributors disclaim liability for loss or damage arising from use of this project. Nothing here excludes mandatory rights or liability that cannot lawfully be excluded, or alters any applicable license."
if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination',type=Path)
    parser.add_argument('--cache',type=Path,default=Path.home()/'.cache'/NAME)
    parser.add_argument('--llvm',type=Path,default=Path(os.environ.get('LLVM','C:/Program Files/LLVM/bin')))
    parser.add_argument('--offline',action='store_true',help='Use local cache for core dependencies. wyseDOS media also require NTFS files.')
    parser.add_argument('--prepare-only',action='store_true')
    parser.add_argument('--watcom',type=Path,default=Path(os.environ.get('WATCOM','C:/WATCOM')))
    parser.add_argument('--headers',type=Path,default=Path('C:/msys64/ucrt64/include'))
    parser.add_argument('--cached-vbe-tools',action='store_true',help='Never download optional VBE tools')
    parser.add_argument('--open-vbe',action='store_true',help='Use JWasm and Watcom for the Windows 9x VBE driver without Microsoft DDK')
    parser.add_argument('--ddk',type=Path,default=Path('C:/98DDK'))
    parser.add_argument('--linux-images',action='store_true',help='Linux firmware plus installer and live USB images, without Windows guest drivers')
    parser.add_argument('--firmware-only',action='store_true')
    parser.add_argument('--accept-local-risks',action='store_true',help='Acknowledge the local build notice')
    args=parser.parse_args()
    if args.linux_images and (not sys.platform.startswith('linux') or not args.firmware_only or args.open_vbe or args.prepare_only):parser.error('--linux-images requires Linux and --firmware-only')
    print(NOTICE,flush=True)
    if not args.accept_local_risks:parser.error('Read the notice and use --accept-local-risks to proceed')
    if os.environ.get('GITHUB_ACTIONS'):parser.error('Local builds only')
    if not (args.prepare_only or args.firmware_only):
        if os.name!='nt' and not sys.platform.startswith('linux'):parser.error('Unsupported build host')
        import pycdlib
        for path in [] if os.name!='nt' else [args.watcom/'binnt64/wcc386.exe',args.headers/'windows.h',*([] if args.open_vbe else [args.ddk])]:
            if not path.exists():parser.error('Missing local prerequisite '+str(path))
    build(args)
