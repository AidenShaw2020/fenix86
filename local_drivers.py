"""Build the legacy drivers in a fresh private build tree."""
import hashlib, os, sys, subprocess, zipfile, shutil
from pathlib import Path
from tools.installer.package_velocity import archive
from tools.installer.prepare_drivers import PACKAGES

def build(out,cache,llvm,watcom,ddk,headers,offline):
    velocity=out/'work/driver-source/velocity9x'
    binary=velocity/'build/win98se-vbe'
    winvbe=cache/'winvbe-tree'
    revision='25ee72d97cc6129b79329b249cea337ae88a4e25'
    env=dict(os.environ,WATCOM=str(watcom),INCLUDE=f'{watcom}/h;{watcom}/h/nt',PATH=f'{watcom}/binnt64;{watcom}/binnt;'+os.environ['PATH'])
    if os.name!='nt':
        root=watcom.parent
        env.update(PATH=f'{watcom}/binl64:{root}/tools/opt/microsoft/powershell/7:{llvm}:'+os.environ['PATH'],
                   INCLUDE=f'{watcom}/h:{watcom}/h/nt',POWERSHELL_TELEMETRY_OPTOUT='1',DOTNET_CLI_TELEMETRY_OPTOUT='1')
    def run(*cmd,cwd=out):
        subprocess.run(cmd,cwd=cwd,check=True,env=env)
    def ps(script,*args,cwd=out):
        run('pwsh.exe' if os.name=='nt' else 'pwsh','-NoProfile','-NonInteractive','-File',script,*args,cwd=cwd)
    if not winvbe.exists():
        if offline: raise FileNotFoundError(winvbe)
        run('git','-c','core.autocrlf=false','clone','--no-checkout','https://github.com/ages2001/WINVBE.git',winvbe)
        run('git','-C',winvbe,'-c','core.autocrlf=false','checkout','--detach',revision)
    if subprocess.check_output(['git','-C',winvbe,'rev-parse','HEAD']).decode().strip()!=revision:
        raise ValueError('Unexpected WINVBE checkout')
    ps('scripts/build-active-package.ps1','-Family','vbe','-BuildId','wyse-g5k','-DdkRoot',ddk,cwd=velocity)
    for recipe,tag in [('glide','g5h-scissor'),('glide3','g5h-scissor'),('opengl-icd','g4n-light'),('ddraw-hal-dll','g5j-3dboost')]:
        ps('scripts/build-'+recipe+'.ps1','-BuildId','wyse-'+tag,cwd=velocity)
    package(out)
    run(sys.executable,'tools/installer/build_nt5_drivers.py','--winvbe',winvbe,'--velocity',velocity,'--headers',headers,'--llvm',llvm,'--output','work/nt5')
    ps('tools/installer/build_nt5_opengl.ps1','-Watcom',watcom)
    run(sys.executable,'tools/installer/make_nt5_package.py','work/nt5','work/nt5-opengl/WGGLNT.DLL',winvbe,'work/nt5.iso')
    if (out/'native/driver-cd.py').exists():
        run(sys.executable,'native/driver-cd.py','work/fenix86-drivers.iso','--nt-media','work/nt5.iso')

def package(out):
    src=out/'work/driver-source/velocity9x'
    target=out/PACKAGES['VELOCITY'][0]
    payload={f.name.upper():f.read_bytes() for f in (src/'build/win98se-vbe').iterdir() if f.is_file() and f.name.upper()!='SHA256.TXT'}
    for path in ('glide/glide2x.dll','glide3/glide3x.dll','opengl/v9xgl.dll','ddraw-hal/v9xhal.dll'):
        payload[Path(path).name.upper()]=(src/'build'/path).read_bytes()
    source=target.with_name('velocity9x-wysedos-g5k-src.zip')
    payload['SRC.ZIP']=source.read_bytes()
    with zipfile.ZipFile(source) as z:payload['SOURCE.TXT']=z.read('SOURCE.TXT')
    payload['LICENSE.TXT']=(src/'LICENSE').read_bytes()
    payload['WYSE.TXT']=(out/'local-wyse.txt').read_bytes()
    payload['SHA256.TXT']=''.join(f'{hashlib.sha256(data).hexdigest()}  {name}\r\n' for name,data in sorted(payload.items())).encode('ascii')
    archive(target,payload)
    (target.parent/'local-velocity.sha256').write_text(hashlib.sha256(target.read_bytes()).hexdigest(),encoding='ascii')
