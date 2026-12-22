"""Build a local Debian package from the checked-out project files."""
from pathlib import Path
import json, notices, os, re, shutil, subprocess, tempfile
from build_local import ROOT, NAME, NOTICE

def main():
    pkg=NAME+'-builder'
    title='Fenix86' if NAME=='fenix86' else 'wyseDOS'
    notices.check_version(NAME)
    version=notices.BUILDER_VERSION
    dst=Path.cwd()/(pkg+'_'+version+'_amd64.deb')
    files={'linux_builder.py','usb_linux.py','usb_page.py','notices.py','build_versions.py','BUILD.md',
           'native/assets/fenix86-splash.png' if NAME=='fenix86' else 'docs/img/logo.png'}
    files.update(str(f.relative_to(ROOT)) for f in notices.files())
    with tempfile.TemporaryDirectory() as work:
        root=Path(work)/'pkg'
        base=root/'usr/share'/pkg/'project'
        for name in sorted(files):
            if not name or Path(name).parts[0] in ('.github','work','build','out') or Path(name).name in ('LEDGER.md','AGENTS.md'):continue
            src=ROOT/name
            if not src.is_file() or src.is_symlink() or not src.resolve().is_relative_to(ROOT):raise ValueError(name)
            if src.suffix.lower() in ('.img','.iso','.dll','.exe','.vxd','.lib','.zip','.deb','.rom','.bin','.efi','.sys','.mp4'):raise ValueError(name)
            target=base/name
            target.parent.mkdir(exist_ok=True,parents=True)
            shutil.copyfile(src,target)
            target.chmod(0o644)
        def put(name,data,mode=0o644):
            p=root/name
            p.parent.mkdir(parents=True,exist_ok=True)
            p.write_text(data,encoding='utf-8')
            p.chmod(mode)
        put('usr/share/'+pkg+'/project/wizard.json',json.dumps(dict(project=NAME,notice=NOTICE)))
        put('DEBIAN/control',f"""Package: {pkg}
Version: {version}
Architecture: amd64
Maintainer: AidenShaw2020 <62829872+AidenShaw2020@users.noreply.github.com>
Recommends: udisks2
Depends: xdg-utils, python3 (>= 3.11), python3-pycdlib, python3-pefile, make, zstd, libicu72 | libicu76 | libicu78, libssl3 | libssl3t64, libgcc-12-dev | libgcc-14-dev | libgcc-15-dev, python3-tk, python3-pil, python3-pil.imagetk, python3-gi, util-linux, libc6-dev, fonts-dejavu-core, ca-certificates, git, curl, gzip, clang-19, llvm-19, lld-19
Description: {title} local build wizard
 Build firmware, guest drivers and USB images from verified downloads locally.
""")
        put('usr/bin/'+pkg,f'#!/bin/sh\nexec /usr/bin/python3 -B /usr/share/{pkg}/project/linux_builder.py "$@"\n',0o755)
        put('usr/share/applications/'+pkg+'.desktop',f"""[Desktop Entry]
Type=Application
Name={title} Builder
Exec={pkg}
Terminal=false
Categories=Development;Utility;
""")
        put('usr/share/doc/'+pkg+'/copyright',(ROOT/'LICENSE').read_text()+'\nSee /usr/share/'+pkg+'/project/ for component notices.\n')
        subprocess.run(['dpkg-deb','--root-owner-group','-Zxz','-z3','--build',root,dst],check=True)
if __name__=='__main__':main()
