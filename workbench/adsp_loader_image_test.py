#!/usr/bin/env python3
"""Read-only retained boot-image/source correspondence audit; never boots a phone."""
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import zlib

workspace = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'boot/opencore'))
from Library.OcBootImageLib import payload_entries  # noqa: E402
from Library import OcDuetLib  # noqa: E402
if os.environ.get('ADSP_DUET_SOURCE'):
    # Explicit historical-source audit, never silently substitute old source on
    # a current-source mismatch. The exact source files are hashed below.
    OcDuetLib.SOURCE = Path(os.environ['ADSP_DUET_SOURCE']).resolve()
    for name in ('OpenDuet.c', 'OpenDuet.S', 'OpenDuet.ld', 'Efi.h'):
        assert (OcDuetLib.SOURCE / name).is_file(), 'incomplete explicit OpenDuet source'
from Library.OcDuetLib import CONFIG, CONFIG_AT, SOURCE, build, configure  # noqa: E402


def sha(data):
    return hashlib.sha256(data).hexdigest()


boot_path = Path(os.environ.get('ADSP_BOOT_IMAGE', str(workspace /
    'local/inputs/boot.img')))
boot = boot_path.read_bytes()
assert boot[:8] == b'ANDROID!'
kernel_size = struct.unpack_from('<I', boot, 8)[0]
page, version = struct.unpack_from('<II', boot, 36)
assert version in (0, 1, 2) and page in (2048, 4096, 16384)
compressed = boot[page:page + kernel_size]
inflate = zlib.decompressobj(31)
flat = inflate.decompress(compressed)
assert inflate.eof and flat[56:60] == b'ARMd'
config = CONFIG.unpack_from(flat, CONFIG_AT)
assert config[:2] == (b'ODCF', 1)
offset = config[2]
assert offset >= 4096 and offset < len(flat) and flat[offset:offset + 4] == b'XNUP'
payload_size = 8 + struct.unpack_from('<I', flat, offset + 4)[0]
assert offset + payload_size <= len(flat)
payload = flat[offset:offset + payload_size]
with tempfile.TemporaryDirectory(prefix='adsp-loader-image-', dir='/tmp') as tmp:
    rebuilt = build(Path(tmp) / 'OpenDuet.bin').read_bytes()
# Epoch is recorded packing input, not a byte range to ignore. Recreate the
# entire config with it and require full image equality, including padding.
configured = configure(rebuilt, (config[5], config[6], config[7], config[8]),
    len(payload), uart=config[10], payload_base=config[3], payload_max=config[4],
    epoch=config[12])
assert configured == flat[:offset], 'retained embedded OpenDuet differs from rebuilt source'
entries = dict(payload_entries(payload))
assert 'loader.efi' in entries and 'kernel' in entries
report = {
    'boot_image': str(boot_path), 'boot_sha256': sha(boot),
    'read_only_host_audit': True,
    'rebuilt_duet_sha256': sha(rebuilt),
    'configured_embedded_duet_sha256': sha(configured),
    'source_to_embedded_duet_exact_match': True,
    'duet_source_directory': str(SOURCE),
    'duet_packer': str(Path(OcDuetLib.__file__).resolve()),
    'duet_packer_sha256': sha(Path(OcDuetLib.__file__).read_bytes()),
    'duet_config_format': CONFIG.format,
    'explicit_historical_source': bool(os.environ.get('ADSP_DUET_SOURCE')),
    'duet_sources': {p.name: sha(p.read_bytes()) for p in sorted(SOURCE.iterdir()) if p.is_file()},
    'config': {'payload_offset': offset, 'payload_base': hex(config[3]),
        'payload_max': hex(config[4]), 'framebuffer': hex(config[5]),
        'width': config[6], 'height': config[7], 'stride': config[8],
        'epoch': config[12]},
    'payload_entries': {name: {'size': len(data), 'sha256': sha(data)} for name, data in entries.items()},
    'limitations': ['Does not prove live ABL load addresses or XNU-run placement.',
        'Does not establish loader.efi source-to-binary correspondence.',
        'Does not qualify RPMh XO or return-clock requirements.'],
}
print(json.dumps(report, indent=2))
