#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Copy a raw guest hard disk into a prepared Fenix86 persistent IDE image."""

from persistent_image import IDE_FOOTER as FOOTER, main, prepare as prepare_image


def prepare(source, target):
    prepare_image(source, target, ide=True)


if __name__ == '__main__':
    main(ide=True)
