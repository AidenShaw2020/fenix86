"""Prepare verified Fenix86 release downloads in a new directory (Python 3.11+)."""
import argparse
import hashlib
from pathlib import Path
import shutil
import zipfile


IMAGES = ("fenix86-installer-universal.img", "fenix86-live-usb.img", "fenix86-drivers.iso")
NOTICES = "fenix86-notices.zip"


def sha256(stream):
    return hashlib.file_digest(stream, "sha256").hexdigest()


def package(source, output):
    for name in (*IMAGES, NOTICES):
        if not (source / name).is_file() or not (source / name).stat().st_size:
            raise ValueError(f"Missing or empty input: {name}")
    with zipfile.ZipFile(source / NOTICES) as notices:
        if not notices.namelist() or notices.testzip() is not None:
            raise ValueError("Invalid notices archive")

    # Never mix raw media or files left by a previous build into a release.
    output.mkdir(parents=True, exist_ok=False)
    downloads = []
    for name in IMAGES:
        target = output / (name + ".zip")
        with zipfile.ZipFile(target, "x", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            archive.write(source / name, name)
        with zipfile.ZipFile(target) as archive, (source / name).open("rb") as original:
            if archive.namelist() != [name]:
                raise ValueError(f"Unexpected ZIP contents: {name}")
            with archive.open(name) as unpacked:
                if sha256(original) != sha256(unpacked):
                    raise ValueError(f"Image verification failed: {name}")
        downloads.append(target)
    downloads.append(Path(shutil.copyfile(source / NOTICES, output / NOTICES)))
    with (source / NOTICES).open("rb") as src, (output / NOTICES).open("rb") as dst:
        if sha256(src) != sha256(dst):
            raise ValueError("Notice copy failed")

    # Write the upload manifest only after every archive passes verification.
    with (output / "SHA256SUMS.txt").open("x", encoding="ascii", newline="\n") as sums:
        for path in sorted(downloads):
            with path.open("rb") as stream:
                sums.write(f"{sha256(stream)}  {path.name}\n")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path, help="directory with tested raw images and notices ZIP")
    parser.add_argument("output", type=Path, help="new directory for upload-ready files")
    args = parser.parse_args()
    package(args.source, args.output)
