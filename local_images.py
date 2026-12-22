from pathlib import Path
import subprocess,sys,hashlib
def media(llvm,fwdir):
    def run(*cmd):subprocess.run([sys.executable,*cmd],check=True)
    w=Path('work')
    for profile,name in [('bios-universal','GPUFW-bios-universal.pak'),('uefi-nvidia-turing','NV_TUR.PAK'),('uefi-nvidia-libos3','NV_LIB3.PAK'),('amd-rdna12','AMD_R12.PAK'),('amd-rdna34','AMD_R34.PAK')]:
        run('native/gpufw-pack.py','--upstream-dir',fwdir,'--profile',profile,'--out',w/name)
        run('native/gpufw-pack.py','--verify',w/name)
    with (w/'empty.img').open('xb') as f:f.truncate(16*1024*1024)
    for name,args,flags in [('installer-universal',['--single-disk','--settings-disk','--atapi-cd'],['--installer']),('live-usb',['--hdd',w/'empty.img'],[])]:
        path=w/(name+'.pak')
        run('native/payload.py',path,*args,'--audio','--usb-audio','--display-audio','--ethernet','--usb-keyboard','--usb-mouse','--voodoo2','--native-display-mode','--experimental-gen8','--wgpu-memory-mib','64','--ram-mib','128')
        run('native/install-image.py',w/('fenix86-'+name+'.img'),'--payload',path,'--gpu-fw-dir',w,'--llvm',llvm,*flags)
if __name__=='__main__':media(Path(sys.argv[1]),Path(sys.argv[2]))