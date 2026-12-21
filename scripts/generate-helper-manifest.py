#!/usr/bin/env python3
"""Generate a deterministic manifest pinning the private IMS helper and DMA module."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import sys


SCHEMA = 'pecm30-ims-helper-manifest-v1'
ROOT = Path(__file__).resolve().parents[1]
DEFAULT_HELPER = ROOT / 'helpers/pecm30-ims-private.py'


def sha256(path):
    hasher = hashlib.sha256()
    with path.open('rb') as stream:
        while block := stream.read(1024 * 1024):
            hasher.update(block)
    return hasher.hexdigest()


def valid_digest(value):
    return value is None or re.fullmatch('[0-9a-f]{64}', value) is not None


def build_manifest(helper, module, loader_build_id, driver_build_id):
    if not helper.is_file():
        raise ValueError(f'helper is not a regular file: {helper}')
    if not module.is_file():
        raise ValueError(f'module is not a regular file: {module}')
    if not valid_digest(loader_build_id):
        raise ValueError('loader build ID must be 64 lowercase hexadecimal characters')
    if not valid_digest(driver_build_id):
        raise ValueError('driver build ID must be 64 lowercase hexadecimal characters')
    return {
        'schema': SCHEMA,
        'helper_sha256': sha256(helper),
        'module_sha256': sha256(module),
        'loader_build_id': loader_build_id,
        'driver_build_id': driver_build_id,
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--helper', type=Path, default=DEFAULT_HELPER)
    parser.add_argument('--module', type=Path, required=True)
    parser.add_argument('--loader-build-id')
    parser.add_argument('--driver-build-id')
    parser.add_argument('--output', type=Path)
    options = parser.parse_args(argv)
    try:
        manifest = build_manifest(options.helper, options.module,
                                  options.loader_build_id, options.driver_build_id)
    except (OSError, ValueError) as error:
        parser.exit(1, f'manifest error: {error}\n')
    text = json.dumps(manifest, indent=2, sort_keys=True) + '\n'
    if options.output:
        options.output.write_text(text)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
