from pathlib import Path
import subprocess,hashlib,zipfile,shutil
ROOT=Path(__file__).resolve().parent
def adapt(velocity):
    for mini in (True,False):
        p=velocity/'scripts'/('build-minivdd-skeleton.ps1' if mini else 'build-vxd-loader-probe.ps1')
        s=p.read_text('utf-8-sig')
        linker='$linker' if mini else '$vxdLinker'
        obj='$objectPath' if mini else '$vxdObject'
        src='$sourcePath' if mini else '$vxdSource'
        mp='$mapPath' if mini else '$vxdMap'
        symbol='V9XMINI_DDB' if mini else 'V9XPROBE_DDB'
        if 'open-vbe-only' in s: continue
        a=s.index('$assembler = Join-Path $DdkRoot')
        b=s.index('$ddkInclude =',a)
        s=s[:a]+f'''# open-vbe-only
$assembler = Join-Path $DdkRoot 'JWasm.exe'
{linker} = Join-Path $env:WATCOM 'binnt64/wlink.exe'
'''+s[b:]
        a=s.index('$assemblerArguments = @(')
        b=s.index('$bytes = ' if mini else '$vxdBytes = ',a)
        guard='if ($Family -ne "vbe" -or $DisableVbeCollect -or $ModeSweep -or $VgaReturn -or $NoDpms -or $NoScreenSwitch -or $ScreenSwitchTrace -or $ScreenSwitchQuiet -or $VesaTrace) { throw "Open build supports VBE only" }' if mini else ''
        dirs='"-I$asmIncludeDir" "-I$minivddSourceDir"' if mini else ''
        s=s[:a]+f'''{guard}
& $assembler -q -Cx -WX -DVGA -DVGA31 -DMINIVDD=1 "-I$ddkInclude" "-I$outputDir" {dirs} "-Fo={obj}" {src}
if ($LASTEXITCODE) {{ throw "JWasm failed" }}
& {linker} format windows vxd dynamic name "'$vxdPath'" file "'{obj}'" option "map='{mp}'" option nodefaultlibs export '{symbol}.1'
if ($LASTEXITCODE) {{ throw "Open Watcom VxD link failed" }}
'''+s[b:]
        p.write_text(s,encoding='utf-8')

# Download build inputs on the user's machine. Never copy the kit to the driver CD.
REV='4bf7e8a170efae9dd85d73287cf2b2b75b54265d'
JH='https://raw.githubusercontent.com/JHRobotics/vmdisp9x/'+REV+'/'
INPUTS={
    'JWasm_v221_win32.zip':('https://github.com/Baron-von-Riedesel/JWasm/releases/download/v2.21/JWasm_v221_win32.zip','6aec90bdbbfea705bdcdc64ab3bf8424cb2cecb93b88613ff0f70ff366e2cdca'),
    'dibeng.lbc':(JH+'ddk/dibeng.lbc','36cd7bf161188236292790865348db4ccbfa32e33eb91983ba56c6b22c391d7e'),
    'vmdisp9x.LICENSE':(JH+'LICENSE','e4900f554b4de46e0c5cdfe32c3af03e8e92d9e273e31fa81ef4ce508772f257'),
}
def prepare(cache,out,watcom,offline):
    import tempfile
    kit=out/'work/open-vbe'
    cache=cache/'open-vbe'
    cache.mkdir(parents=True,exist_ok=True)
    kit.mkdir(parents=True)
    for name,(url,digest) in INPUTS.items():
        path=cache/name
        if not path.exists():
            if offline: raise FileNotFoundError(path)
            print('Fetching '+name,flush=True)
            with tempfile.TemporaryDirectory(dir=cache) as tmp:
                part=Path(tmp)/name
                subprocess.run(['curl.exe','-q','--proto','=https','--proto-redir','=https','-fsSL','--retry','2','--max-time','120','-o',part,url],check=True)
                if hashlib.sha256(part.read_bytes()).hexdigest()!=digest:raise ValueError('Invalid download '+name)
                part.replace(path)
        if hashlib.sha256(path.read_bytes()).hexdigest()!=digest:raise ValueError('Invalid cache file '+name)
    with zipfile.ZipFile(cache/'JWasm_v221_win32.zip') as z:
        for name in ('JWasm.exe','License.txt'):
            (kit/name).write_bytes(z.read(name))
    for name in ('dibeng.lbc','vmdisp9x.LICENSE'):
        shutil.copyfile(cache/name,kit/name)
    inc=kit/'inc/win98'
    inc.mkdir(parents=True)
    shutil.copyfile(ROOT/'velocity-vbe.inc',inc/'VMM.INC')
    (inc/'MINIVDD.INC').write_text('; VBE definitions are in VMM.INC\n',encoding='ascii')
    (kit/'lib/win98').mkdir(parents=True)
    subprocess.run([watcom/'binnt64/wlib.exe','-b','-q','-n','-fo','-ii','@dibeng.lbc','lib/win98/DIBENG.LIB'],cwd=kit,check=True)
    adapt(out/'work/driver-source/velocity9x')
    return kit
