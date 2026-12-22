"""Package the tracked local project as a Windows wizard, outside the checkout."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import zipfile
from PIL import Image
import json
from build_local import ROOT, NAME, NOTICE
import notices

def main():
    if len(sys.argv)!=2 or os.environ.get('GITHUB_ACTIONS'):
        raise SystemExit('Run locally: py -3 package_builder.py OUTPUT_DIRECTORY')
    notices.check_version(NAME)
    dest=Path(sys.argv[1]).resolve()
    if dest==ROOT or ROOT in dest.parents:
        raise ValueError('Choose an output directory outside this checkout')
    dest.mkdir(parents=True,exist_ok=True)
    fenix=NAME=='fenix86'
    exe=dest/('Fenix86-Builder.exe' if fenix else 'wyseDOS-Builder.exe')
    if exe.exists():
        raise FileExistsError(exe)
    compiler=Path(os.environ['SystemRoot'])/'Microsoft.NET/Framework64/v4.0.30319/csc.exe'
    with tempfile.TemporaryDirectory() as tmp:
        tmp=Path(tmp)
        subprocess.run([compiler,'/nologo','/target:winexe','/reference:System.Management.dll','/reference:System.Drawing.dll',
                        '/out:'+str(tmp/'UsbWriter.exe'),ROOT/'UsbWriter.cs'],cwd=tmp,check=True)
        (tmp/'notice.txt').write_text(NAME+'\n'+NOTICE,encoding='utf8',newline='\n')
        (tmp/'licenses.txt').write_text('\n\n'.join(f.read_text('utf-8-sig',errors='replace') for f in notices.files()),encoding='utf8')
        with zipfile.ZipFile(tmp/'project.zip','w',zipfile.ZIP_DEFLATED) as z:
            for path in notices.files()+[ROOT/'notices.py']:
                z.write(path,path.relative_to(ROOT))
            z.write(tmp/'UsbWriter.exe','UsbWriter.exe')
            for name in ('build_gui.py','usb_page.py','open_vbe.py','velocity-vbe.inc','build_tools.py','build_versions.py','BUILD.md',
                         'native/assets/fenix86-splash.png' if fenix else 'docs/img/logo.png'):
                z.write(ROOT/name,name)
            z.writestr('wizard.json',json.dumps(dict(project=NAME,notice=NOTICE)))
        with Image.open(ROOT/('native/assets/fenix86-splash.png' if fenix else 'docs/img/logo.png')) as img:
            img.thumbnail((256,256))
            icon=Image.new('RGBA',(256,256))
            icon.paste(img,((256-img.width)//2,(256-img.height)//2))
            icon.save(tmp/'icon.ico')
        subprocess.run([compiler,'/nologo','/target:winexe','/optimize+','/win32icon:icon.ico',
                        '/resource:project.zip,project.zip','/resource:notice.txt,notice.txt','/resource:licenses.txt,licenses.txt','/reference:System.IO.Compression.dll',
                        '/reference:System.IO.Compression.FileSystem.dll','/out:'+str(exe),
                        ROOT/'Builder.cs'],cwd=tmp,check=True)
    print(exe)

if __name__=='__main__':main()
