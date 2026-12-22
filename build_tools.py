"""Pinned, local-only toolchains for the Windows wizard."""
from pathlib import Path
import hashlib
import os
import subprocess
import tempfile
import zipfile

LLVM = 'clang+llvm-23.1.4-x86_64-pc-windows-msvc'
PACKAGES = {
    'pwsh': ('PowerShell 7', 'https://github.com/PowerShell/PowerShell/releases/download/v7.7.1/PowerShell-7.7.1-win-x64.zip',
             '8f4c3878c8da9a5a599c23294fd585ab3c4269a4ec140cf18b7904cdca132a48', '.'),
    'llvm': ('LLVM 23.1.4', 'https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.4/'+LLVM.replace('+','%2B')+'.tar.xz',
             '854bffcfc84528e0ee92490ff5c178920abd358a79c3e98f053e41e3e8e4c6d2', LLVM+'/bin'),
    'watcom': ('Open Watcom v2', 'https://github.com/open-watcom/open-watcom-v2/releases/download/2026-08-01-Build/open-watcom-2_0-c-win-x64.exe',
               '089b9693df89d52b793156afa102ffd93e7cf75dd6377badafae6391b59df2c6', '.'),
    'headers': ('MinGW-w64 headers', 'https://repo.msys2.org/mingw/ucrt64/mingw-w64-ucrt-x86_64-headers-14.0.0.r598.ge3d18511f-1-any.pkg.tar.zst',
                'b3cec87298555a7c6694bd4d421d586d08a1cb47bc5bc76e79602cbf4421d3c9', 'ucrt64/include')
}
NEEDED = {
    'pwsh': ['pwsh.exe','pwsh.dll','System.Management.Automation.dll'],
    'llvm': ['clang.exe','lld-link.exe','llvm-nm.exe','llvm-objcopy.exe'],
    'watcom': ['binnt64/wcc386.exe','binnt64/wlink.exe','h/stdio.h'],
    'headers': ['windows.h','ddk/ntddk.h','_mingw.h'],
    'ddk': ['bin/win98/ml.exe','bin/link.exe','inc/win98/vmm.inc','lib/win98/dibeng.lib']
}

def valid(key, path):
    return bool(path) and all((Path(path)/item).is_file() for item in NEEDED[key])

def tools(cache, key):
    _, _, digest, sub = PACKAGES[key]
    return cache/'tools'/(key+'-'+digest[:12])/sub

def prepare(cache, key, log=print, runner=subprocess.run):
    label, url, digest, sub = PACKAGES[key]
    directory = cache/'tools'
    directory.mkdir(parents=True, exist_ok=True)
    target = directory/(key+'-'+digest[:12])
    if target.exists():
        if valid(key, target/sub):
            return target/sub
        raise RuntimeError('Incomplete tool folder. Choose a new cache: '+str(target))
    with tempfile.TemporaryDirectory(dir=directory) as tmp:
        package = Path(tmp)/url.split('/')[-1]
        log('Downloading '+label+' from '+url)
        runner(['curl.exe','--proto','=https','--proto-redir','=https','-fsSL',
                        '--retry','2','--max-time','3600','-o',str(package),url],check=True,creationflags=subprocess.CREATE_NO_WINDOW)
        with package.open('rb') as f:
            if hashlib.file_digest(f,'sha256').hexdigest()!=digest:
                raise ValueError('SHA-256 mismatch for '+label)
        log('Verified SHA-256. Extracting '+label)
        root = Path(tmp)/'files'
        root.mkdir()
        if key in ('watcom','pwsh'):
            with zipfile.ZipFile(package) as z:
                z.extractall(root)
        else:
            tar = Path(os.environ['SystemRoot'])/'System32/tar.exe'
            runner([tar,'-xf',package,'-C',root],check=True,creationflags=subprocess.CREATE_NO_WINDOW)
        if not valid(key,root/sub):
            raise ValueError('Unexpected archive layout for '+label)
        root.rename(target)
    return target/sub
