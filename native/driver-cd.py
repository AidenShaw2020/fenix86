"""Build and verify a local Fenix86 driver CD for DOS, Windows 98 and optional NT5."""

import argparse
import hashlib
import io
from pathlib import Path, PurePosixPath
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]
INSTALLER = ROOT / 'tools' / 'installer'
sys.path.insert(0, str(INSTALLER))

from make_driver_cd import add_payload, nt_payload, pycdlib, read_iso
from prepare_drivers import PACKAGES

VELOCITY = ROOT / 'drivers' / 'windows9x' / 'velocity9x'
SOURCE_ARCHIVE = 'velocity9x-wysedos-g5k-src.zip'
BUILD_ID = 'fenix86-f86gcu'
WIRE_HEADERS = ('wgpu_triangle.h', 'wgpu_rect.h')


def digest(data):
    return hashlib.sha256(data).hexdigest()


def read_package(blob):
    with zipfile.ZipFile(io.BytesIO(blob)) as archive:
        files = {}
        names = set()
        for entry in archive.infolist():
            if entry.is_dir():
                continue
            path = PurePosixPath(entry.filename)
            if (not path.parts or path.is_absolute() or '..' in path.parts or
                    '\\' in entry.filename or ':' in entry.filename or
                    path.as_posix().casefold() in names):
                raise ValueError(f'Unsupported driver ZIP entry: {entry.filename}')
            names.add(path.as_posix().casefold())
            files[path.parts] = archive.read(entry)
        return files


def driver_archives():
    packages = {}
    for folder, (path, expected) in PACKAGES.items():
        data = (ROOT / path).read_bytes()
        if digest(data) != expected:
            raise ValueError(f'Driver archive checksum mismatch: {path}')
        packages[folder] = read_package(data)
    return packages


def text(value):
    return value.replace('\n', '\r\n').encode('ascii')


def checksum_list(files):
    return text(''.join(f'{digest(data)}  {"/".join(path)}\n'
                        for path, data in sorted(files.items())))


def build_velocity(files, work):
    # The bootstrapping archive on the CD must be the one that built this HAL.
    if files[('SRC.ZIP',)] != (VELOCITY / SOURCE_ARCHIVE).read_bytes():
        raise ValueError('Velocity9x CD source archive does not match the compiler input')
    # Build from private copies of the exact inputs that will accompany the HAL.
    tree = work / 'workspace'
    builder = tree / VELOCITY.relative_to(ROOT)
    recipe = ('build-fenix86-f86gcu.ps1', 'fenix86-f86gcu.patch')
    builder.mkdir(parents=True)
    (tree / 'pc').mkdir()
    sources = {('drivers', 'windows9x', 'velocity9x', name): (VELOCITY / name).read_bytes()
               for name in recipe}
    sources.update({('pc', name): (ROOT / 'pc' / name).read_bytes()
                    for name in WIRE_HEADERS})
    for path, data in sources.items():
        tree.joinpath(*path).write_bytes(data)
    (builder / SOURCE_ARCHIVE).write_bytes(files[('SRC.ZIP',)])

    output = work / 'build'
    shell = shutil.which('pwsh') or shutil.which('powershell')
    if not shell:
        raise RuntimeError('Install PowerShell to build the Windows 98 HAL')
    subprocess.run([shell, '-NoProfile', '-NonInteractive', '-File', str(builder / recipe[0]),
                    '-WorkDir', str(output), '-BuildId', BUILD_ID], check=True)
    hal = (output / 'velocity9x' / 'build' / 'ddraw-hal' / 'v9xhal.dll').read_bytes()

    instructions = text('''Fenix86 HAL source
-----------------
Extract this ZIP. Copy the CD's original SRC.ZIP alongside
build-fenix86-f86gcu.ps1 and name the copy velocity9x-wysedos-g5k-src.zip.
Set WATCOM to the Open Watcom v2 installation. Run the recipe from
PowerShell with -WorkDir pointing to a fresh directory and
-BuildId fenix86-f86gcu. This rebuilds V9XHAL.DLL and GLIDE3X.DLL.
The Velocity9x sources and license are in SRC.ZIP.
''')
    supplement = io.BytesIO()
    with zipfile.ZipFile(supplement, 'w', compression=zipfile.ZIP_DEFLATED) as archive:
        archive.writestr('BUILD.TXT', instructions)
        for path, data in sources.items():
            archive.writestr('/'.join(path), data)
    # Keep the upstream archives intact. Label the adapter in the CD copy,
    # retaining the manufacturer, provider, PCI matches and service names.
    inf = files[('VELOCITY9X.INF',)]
    # Keep display installation and the separate game-local copy in sync.
    lines = {line.strip().lower() for line in inf.splitlines()}
    required = {b'velocity9x.copy=11', b'copyfiles=velocity9x.copy',
                b'glide3x.dll=1', b'glide3x.dll,,,40'}
    if not required <= lines:
        raise ValueError('Velocity9x must install GLIDE3X.DLL into Windows SYSTEM')
    label = b'Velocity9x VBE-generic display'
    if label not in inf:
        raise ValueError('Unknown Velocity9x device label')
    files[('VELOCITY9X.INF',)] = inf.replace(label, b'Fenix86 Velocity9x display')
    files[('FENIX86.TXT',)] = text((VELOCITY / 'INSTALL.TXT').read_text(encoding='ascii'))
    del files[('WYSE.TXT',)]
    files[('V9XHAL.DLL',)] = hal
    files[('GLIDE3X.DLL',)] = (output / 'velocity9x' / 'build' / 'glide3' / 'glide3x.dll').read_bytes()
    files[('HALSRC.ZIP',)] = supplement.getvalue()
    for name in ('MANIFEST.TXT', 'SOURCE.TXT'):
        files[(name,)] += text(
            '\nFenix86 replaces V9XHAL.DLL and GLIDE3X.DLL with the F86GCU builds. '
            'See HALSRC.ZIP and SRC.ZIP for corresponding source.\n')
    del files[('SHA256.TXT',)]
    files[('SHA256.TXT',)] = checksum_list(files)
    return digest(hal)


def make_payload(packages, nt_media):
    mouse = packages['CTMOUSE']
    mouse[('CTMOUSE.EXE',)] = mouse[('BIN', 'CTMOUSE.EXE')]
    for name, data in read_package(mouse[('SOURCE', 'CTMOUSE', 'SOURCES.ZIP')]).items():
        mouse[('SRC', *name)] = data
    files = {(folder, *path): data for folder, package in packages.items()
             for path, data in package.items()}
    files[('EXCLUDED.TXT',)] = (ROOT / 'LICENSES' / 'nusb.txt').read_bytes()
    for filename in ('USBON.BAT', 'USBOFF.BAT', 'WINUSB.BAT'):
        files[(filename,)] = text((INSTALLER / 'driver-docs' / filename).read_text(encoding='ascii'))
    if nt_media:
        files.update(nt_payload(nt_media))
    nt_help = ('NT5 contains the selected Windows 2000/XP x86 F86GCU driver.\n'
               'Read NT5\\README.TXT before installing.\n' if nt_media else '')
    files[('README.TXT',)] = text('''Fenix86 driver CD
================
Install the guest operating system first.

Windows 98: Read VELOCITY\\FENIX86.TXT and RECOVER.TXT. Choose
VELOCITY\\VELOCITY9X.INF in Windows from the CD. V9XHAL.DLL contains
the Fenix86 F86GCU build. Its source is in SRC.ZIP and HALSRC.ZIP.
This route requires a Fenix86 payload with F86GCU enabled.
The INF installs GLIDE3X.DLL in Windows SYSTEM. For NFS III, back up
and replace the game's DRIVERS\\GLIDE3X\\GLIDE3X.DLL if present with
VELOCITY\\GLIDE3X.DLL from this CD. Leave VOODOO2A.DLL unchanged.

DOS: Copy USBDOS and the USB batch files to C:\\DRIVERS.
Run USBON.BAT from DOS. Run USBOFF.BAT before starting Windows.
Copy CTMOUSE\\CTMOUSE.EXE if you need a DOS PS/2 mouse driver.
The original DOS package documentation is on the CD.

''' + nt_help)
    files[('SHA256.TXT',)] = checksum_list(files)
    return files


def velocity_zip(output, files):
    """Ship exactly the verified VELOCITY directory, including sources and licenses."""
    with zipfile.ZipFile(output, 'x', compression=zipfile.ZIP_DEFLATED) as archive:
        for path, data in sorted(files.items()):
            archive.writestr('/'.join(('VELOCITY', *path)), data)
    expected = {('VELOCITY', *path): data for path, data in files.items()}
    if read_package(output.read_bytes()) != expected:
        raise ValueError('Velocity9x ZIP readback mismatch')


def build_cd(output, nt_media, velocity_output=None):
    if velocity_output and (velocity_output == output or velocity_output.exists()):
        raise FileExistsError(velocity_output)
    if output.exists():
        raise FileExistsError(output)
    packages = driver_archives()
    with tempfile.TemporaryDirectory(prefix='fenix86-driver-cd-', dir=None if sys.platform.startswith('linux') else output.parent,
                                     ignore_cleanup_errors=True) as tmp:
        work = Path(tmp)
        hal = build_velocity(packages['VELOCITY'], work)
        files = make_payload(packages, nt_media)
        staged = work / 'drivers.iso'
        image = pycdlib.PyCdlib()
        image.new(interchange_level=3, joliet=3, vol_ident='FENIX86_DRIVERS')
        try:
            payload = sorted(files.items())
            manifest = list(add_payload(image, payload))
            image.write(str(staged))
        finally:
            image.close()
        image.open(str(staged))
        try:
            for (location, expected), (name, _) in zip(manifest, payload, strict=True):
                if digest(read_iso(image, location)) != expected:
                    raise ValueError(f'Driver CD readback mismatch: {location}')
                joliet = '/' + '/'.join(name)
                content = io.BytesIO()
                image.get_file_from_iso_fp(content, joliet_path=joliet)
                if digest(content.getbuffer()) != expected:
                    raise ValueError(f'Driver CD Joliet readback mismatch: {joliet}')
        finally:
            image.close()
        created = False
        try:
            with output.open('xb') as target:
                created = True
                with staged.open('rb') as source:
                    shutil.copyfileobj(source, target)
        except OSError:
            if created:
                output.unlink()
            raise
    if work.exists():
        print(f'Windows kept some temporary build files open in {work}', file=sys.stderr)
    if velocity_output:
        velocity_zip(velocity_output, packages['VELOCITY'])
        print(f'Verified Velocity9x ZIP in {velocity_output}')
    print(f'Verified {len(manifest)} files in {output}')
    print(f'Velocity9x HAL SHA-256 {hal}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--nt-media', type=Path, help='Verified NT5 driver ISO')
    parser.add_argument('--velocity-zip', type=Path, help='Also export the verified Windows 98 package')
    args = parser.parse_args()
    build_cd(args.output.resolve(), args.nt_media, args.velocity_zip.resolve() if args.velocity_zip else None)


if __name__ == '__main__':
    main()

