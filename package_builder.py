"""Package the tracked local project as a Windows wizard, outside the checkout."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile
from PIL import Image
from build_local import ROOT, NAME

def main():
    if len(sys.argv)!=2 or os.environ.get('GITHUB_ACTIONS'):
        raise SystemExit('Run locally: py -3 package_builder.py OUTPUT_DIRECTORY')
    dest=Path(sys.argv[1]).resolve()
    if dest==ROOT or ROOT in dest.parents:
        raise ValueError('Choose an output directory outside this checkout')
    dest.mkdir(parents=True,exist_ok=True)
    fenix=NAME=='fenix86'
    exe=dest/('Fenix86-Builder.exe' if fenix else 'wyseDOS-Builder.exe')
    if exe.exists():
        raise FileExistsError(exe)
    files=subprocess.check_output(['git','ls-files','-z'],cwd=ROOT).decode().split('\0')
    compiler=Path(os.environ['SystemRoot'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
    with tempfile.TemporaryDirectory() as tmp:
        tmp=Path(tmp)
        with zipfile.ZipFile(tmp/'project.zip','w',zipfile.ZIP_DEFLATED) as z:
            for name in files:
                if not name or name.startswith('.github/'):continue
                path=ROOT/name
                if path.is_symlink() or ROOT not in path.resolve().parents or path.name=='LEDGER.md':
                    raise ValueError(name)
                if name.endswith(('.msi','.whl','.exe','.iso','.img','.zip','.dll','.sys','.fw','.pak')):
                    raise ValueError('Unexpected binary: '+name)
                z.write(path,name)
            if not {'build_gui.py','build_tools.py','local-build/inputs.json'}<=set(z.namelist()):
                raise ValueError('Package from a complete Git checkout')
        with Image.open(ROOT/('native/assets/fenix86-splash.png' if fenix else 'docs/img/logo.png')) as img:
            img.thumbnail((256,256))
            icon=Image.new('RGBA',(256,256))
            icon.paste(img,((256-img.width)//2,(256-img.height)//2))
            icon.save(tmp/'icon.ico')
        subprocess.run([compiler,'/nologo','/target:winexe','/optimize+','/win32icon:icon.ico',
                        '/resource:project.zip,project.zip','/reference:System.IO.Compression.dll',
                        '/reference:System.IO.Compression.FileSystem.dll','/out:'+str(exe),
                        ROOT/'Builder.cs'],cwd=tmp,check=True)
    print(exe)

if __name__=='__main__':main()
