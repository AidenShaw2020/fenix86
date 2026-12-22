"""Prepare verified build-time tools locally for Linux x86-64."""
import hashlib
import platform
import tempfile
import zipfile
import open_vbe
from build_tools import PACKAGES
from pathlib import Path
import re,subprocess,os,shutil
def port(v):
    hdr=v/'scripts/validator_types.h'
    hdr.write_text((v/'include/velocity9x/types.h').read_text().replace('signed long','signed int'))
    scripts=v/'scripts'
    # Limit host edits to the VBE build and its shared recipes.
    recipes={'build-active-package.ps1','build-shared-components.ps1'}
    for manifest in tuple(recipes):
        recipes.update(re.findall(r'build-[a-zA-Z0-9-]+[.]ps1',(scripts/manifest).read_text('utf-8-sig')))
    for p in scripts.rglob('*'):
        if p.name.startswith('build-') and p.name not in recipes:continue
        if p.suffix.lower() not in ('.ps1','.psm1'):continue
        s=p.read_text('utf-8-sig')
        s=re.sub(r'binnt(?:64)?[\\/](w\w+)\.exe',r'binl64/\1',s)
        s=re.sub(r"(?m)^\$env:Path = .*","",s)
        s=s.replace("$PSNativeCommandArgumentPassing = 'Legacy'","$PSNativeCommandArgumentPassing = 'Standard'")
        if p.name=='common.ps1':
            s=s.replace('$info = [Diagnostics.FileVersionInfo]::GetVersionInfo($Image)', '& python3 "$PSScriptRoot/check_resource.py" $Image').replace('if ([string]::IsNullOrEmpty($info.FileVersion)) {','if ($LASTEXITCODE) {')
        if 'Drawing.Image]::FromFile($logoSource)' in s:
            wh=re.search(r'destination = New-Object Drawing.Rectangle 0, 0, (\d+), (\d+)',s).groups()
            crop=re.search(r'sourceRectangle = New-Object Drawing.Rectangle ([\d, ]+)',s).group(1).replace(',','')
            s=s[:s.index('Add-Type -AssemblyName System.Drawing')]+f'& python3 "$PSScriptRoot/scale_logo.py" $logoSource $logoBitmap {" ".join(wh)} {crop}\nif ($LASTEXITCODE) {{throw "Logo preparation failed"}}\n'+s[s.index('} finally { $sourceImage.Dispose() }')+len('} finally { $sourceImage.Dispose() }'):]
        s=re.sub(r'\bbinnt(?:64)?\b','binl64',s)
        s=re.sub(r'\b(wcc386|wcc|wcl386|wcl|wdump|wlink|wdis|wrc|wasm)\.exe\b',r'\1',s)
        s=re.sub(r"(?mi)^(\s*)\$env:INCLUDE = .*",lambda m:m[0].replace(';',':'),s)
        s=s.replace('GetFileNameWithoutExtension($relative)',"GetFileNameWithoutExtension($relative.Replace('\\','/'))")
        s=s.replace('JWasm.exe','jwasm')
        if p.name=='build-release-tools.ps1' and '$tools = @(' in s:
            s=s[:s.index('$tools = @(')]+"""& clang -include "$repoRoot/scripts/validator_types.h" -I "$repoRoot/include" "$repoRoot/tools/release/v9xinfplan.c" "$repoRoot/src/common/update_inf.c" "$repoRoot/src/common/update_proto.c" -o "$outputDir/v9xinfplan.exe"
if ($LASTEXITCODE) {throw 'INF validator build failed'}
"""
        p.write_text(s)


INPUTS={
    'wat.exe':PACKAGES['watcom'][1:3],
    'headers.zst':PACKAGES['headers'][1:3],
    'pwsh.deb':('https://packages.microsoft.com/debian/12/prod/pool/main/p/powershell/powershell_7.4.19-1.deb_amd64.deb','bbd6fdb8e97bd7533b21cb01d7ca876a084bf485fb46f26fd3f70e775f089fc2'),
    'jwasm.tar.gz':('https://codeload.github.com/Baron-von-Riedesel/JWasm/tar.gz/refs/tags/v2.21','931fc2a283fe728732c9bd75047ea245b0ff6f5f833e3ad3aaf398a14d7bed74'),
    **{k:v for k,v in open_vbe.INPUTS.items() if not k.endswith('.zip')}
}

def fetch(cache,offline):
    cache.mkdir(parents=True,exist_ok=True)
    for name,(url,digest) in INPUTS.items():
        dest=cache/name
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            src=dest if dest.exists() else Path(tmp)/name
            if src!=dest:
                if offline:raise FileNotFoundError(dest)
                print('Fetching',url,flush=True)
                subprocess.run(['curl','-q','--proto','=https','--proto-redir','=https','-fsSL','--retry','2','--max-time','1800','-o',src,url],check=True)
            with src.open('rb') as f:
                if hashlib.file_digest(f,'sha256').hexdigest()!=digest:raise ValueError('Invalid download: '+name)
            if src!=dest:src.replace(dest)

def prepare(cache,out,llvm,offline):
    if platform.machine()!='x86_64':raise RuntimeError('Full builds require Linux x86-64')
    cache=cache/'linux-tools'
    fetch(cache,offline)
    root=out/'work/linux-tools'
    wat=root/'wat'
    kit=root/'kit'
    velocity=out/'work/driver-source/velocity9x'
    root.mkdir()
    if any(ch in str(root) for ch in ("'",'"','\n','\r')):
        raise ValueError('Choose an output path without quotes or newlines.')
    with zipfile.ZipFile(cache/'wat.exe') as z:
        for name in z.namelist():
            if name.startswith(('binl64/','h/','lib286/','lib386/','eddat/','license.txt')):z.extract(name,wat)
    for p in (wat/'binl64').iterdir():
        if p.is_file():p.chmod(0o755)
    env=dict(os.environ,PATH=str(llvm)+':'+os.environ['PATH'])
    def run(*cmd,cwd=root):
        subprocess.run(cmd,cwd=cwd,check=True,env=env)
    run('dpkg-deb','-x',cache/'pwsh.deb','tools')
    run('tar','--zstd','-xf',cache/'headers.zst','ucrt64/include')
    run('tar','-xzf',cache/'jwasm.tar.gz')
    asm=root/'JWasm-2.21'
    run('make','-s','-j2','-f','GccUnix.mak','CC=clang',cwd=asm)
    inc=kit/'inc/win98'
    inc.mkdir(parents=True)
    (kit/'lib/win98').mkdir(parents=True)
    shutil.copy2(asm/'build/GccUnixR/jwasm',kit/'jwasm')
    for name in ('dibeng.lbc','vmdisp9x.LICENSE'):shutil.copyfile(cache/name,kit/name)
    shutil.copyfile(open_vbe.ROOT/'velocity-vbe.inc',inc/'VMM.INC')
    (inc/'MINIVDD.INC').touch()
    run(wat/'binl64/wlib','-b','-q','-n','-fo','-ii','@dibeng.lbc','lib/win98/DIBENG.LIB',cwd=kit)
    open_vbe.adapt(velocity)
    port(velocity)
    for name in ('check_resource.py','scale_logo.py'):
        shutil.copyfile(open_vbe.ROOT/name,velocity/'scripts'/name)
    nt=out/'tools/installer/build_nt5_opengl.ps1'
    nt.write_text(nt.read_text().replace('binnt64/wcc386.exe','binl64/wcc386').replace('binnt64/wlink.exe','binl64/wlink').replace(';$kit/h',':$kit/h'))
    return wat,kit,root/'ucrt64/include'
