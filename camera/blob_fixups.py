"""Connect the camera blobs to the shim and verify the firmware ABI."""

import struct
from base64 import b64encode
from ctypes import sizeof
from hashlib import sha256
from pathlib import Path
from tempfile import NamedTemporaryFile

from extract_utils.elf_parser import EI, ELFCLASS, EM, MAG, Elf64_Ehdr, Elf64_Shdr
from extract_utils.fixups_blob import BlobFixupCtx, File
from extract_utils.tools import patchelf_version_path_map
from extract_utils.utils import run_cmd


EI_DATA = 5
ELFDATA2LSB = 1
SHT_NOBITS = 8
CAMERA_ABI_FINGERPRINTS = {
    'camera.qcom.so': 'UcRQ66Brr7rt9YyaP8jjZmYYJI1+YZfgHdcdHEosKnk=',
    'com.mi.node.tsskinbeautifier.so': 'Px9yUUdSe9ikWQrqEHK6Zo59OdWekoU6Lubq1ibNVK8=',
}


def _camera_elf_sections(data: bytes | bytearray) -> dict[str, tuple[int, Elf64_Shdr]]:
    if (len(data) < sizeof(Elf64_Ehdr) or not data.startswith(MAG) or
            data[EI.CLASS] != ELFCLASS.CLASS_64 or data[EI_DATA] != ELFDATA2LSB):
        raise ValueError('Expected little-endian AArch64 ELF camera blob')
    header = Elf64_Ehdr.from_buffer_copy(data)
    if header.e_machine != EM.AARCH64:
        raise ValueError('Expected AArch64 camera blob')
    if (header.e_shentsize != sizeof(Elf64_Shdr) or
            header.e_shstrndx >= header.e_shnum or
            header.e_shoff + header.e_shentsize * header.e_shnum > len(data)):
        raise ValueError('Invalid camera ELF section headers')
    headers = [
        Elf64_Shdr.from_buffer_copy(data, header.e_shoff + index * header.e_shentsize)
        for index in range(header.e_shnum)
    ]
    for section in headers:
        if section.sh_type != SHT_NOBITS and section.sh_offset + section.sh_size > len(data):
            raise ValueError('Truncated camera ELF section')
    strings = _section_bytes(data, headers[header.e_shstrndx])
    return {
        strings[section.sh_name:].split(b'\0', 1)[0].decode(): (index, section)
        for index, section in enumerate(headers)
    }


def _section_bytes(data: bytes | bytearray, section: Elf64_Shdr) -> bytes | bytearray:
    return data[section.sh_offset:section.sh_offset + section.sh_size]


def _camera_elf_symbols(
    data: bytes | bytearray, sections: dict[str, tuple[int, Elf64_Shdr]],
) -> list[tuple[bytes, bytes]]:
    _, symbols = sections['.dynsym']
    _, strings = sections['.dynstr']
    names = bytes(_section_bytes(data, strings))
    if symbols.sh_entsize != 24 or symbols.sh_size % symbols.sh_entsize:
        raise ValueError('Invalid camera ELF dynamic symbol table')
    result = []
    for offset in range(symbols.sh_offset, symbols.sh_offset + symbols.sh_size, symbols.sh_entsize):
        raw = bytes(data[offset:offset + symbols.sh_entsize])
        name_offset = struct.unpack_from('<I', raw)[0]
        if name_offset >= len(names) or b'\0' not in names[name_offset:]:
            raise ValueError('Invalid camera ELF symbol name')
        result.append((names[name_offset:].split(b'\0', 1)[0], raw))
    if len({name for name, _ in result}) != len(result):
        raise ValueError('Unsupported camera blob with duplicate dynamic symbol names')
    return result


def _check_camera_abi(
    filename: str, data: bytes, sections: dict[str, tuple[int, Elf64_Shdr]],
):
    """Check the code and PLT relocations verified against OS4.0.2.0.XNCCNXM."""
    expected = CAMERA_ABI_FINGERPRINTS.get(filename)
    if expected is None:
        return
    fingerprint = sha256()
    for name in ('.text', '.rela.plt'):
        _, section = sections[name]
        fingerprint.update(_section_bytes(data, section))
    if b64encode(fingerprint.digest()).decode() != expected:
        raise ValueError(f'Review the camera shim ABI before extracting this version of {filename}')


def _camera_gnu_hash_table(
    names: list[bytes], first_symbol: int, bloom_size: int, bloom_shift: int,
) -> bytes:
    if not 0 < first_symbol < len(names) or not bloom_size or bloom_shift >= 32:
        raise ValueError('Unsupported camera GNU hash layout')
    hashes = []
    bloom = [0] * bloom_size
    for name in names[first_symbol:]:
        value = 5381
        for byte in name:
            value = (value * 33 + byte) % (1 << 32)
        hashes.append(value & ~1)
        bloom[(value // 64) % bloom_size] |= (
            (1 << (value % 64)) | (1 << ((value >> bloom_shift) % 64))
        )
    hashes[-1] |= 1
    return (
        struct.pack('<4I', 1, first_symbol, bloom_size, bloom_shift) +
        struct.pack(f'<{bloom_size}Q', *bloom) +
        struct.pack('<I', first_symbol) +
        struct.pack(f'<{len(hashes)}I', *hashes)
    )


def _rename_camera_symbol(
    file_path: str, filename: str, original: bytes, replacement: bytes,
):
    with open(file_path, 'rb') as blob:
        before = blob.read()
    old_sections = _camera_elf_sections(before)
    _check_camera_abi(filename, before, old_sections)
    old_symbols = _camera_elf_symbols(before, old_sections)
    names = dict(old_symbols)
    _, hash_section = old_sections['.gnu.hash']
    buckets, first_symbol, bloom_size, bloom_shift = struct.unpack_from(
        '<4I', before, hash_section.sh_offset)
    if replacement in names:
        expected_hash = _camera_gnu_hash_table(
            [name for name, _ in old_symbols], first_symbol, bloom_size, bloom_shift,
        ).ljust(hash_section.sh_size, b'\0')
        current_hash = _section_bytes(before, hash_section)
        if buckets != 1 or original in names or current_hash != expected_hash:
            raise ValueError('Unsafe previously renamed camera blob: re-extract the original')
        return
    if original not in names:
        raise ValueError(f'Expected {original.decode()} in {file_path}')
    if '.hash' in old_sections:
        raise ValueError('Unexpected SysV symbol hash in camera blob')
    # Work on a temporary copy: a rejected transformation must not leave the
    # extracted blob half-renamed with inconsistent relocation symbol indexes.
    with NamedTemporaryFile() as temporary, NamedTemporaryFile(mode='w', suffix='.map') as mapping:
        temporary.write(before)
        temporary.flush()
        mapping.write(f'{original.decode()} {replacement.decode()}\n')
        mapping.flush()
        run_cmd([
            patchelf_version_path_map['0_18'],
            '--rename-dynamic-symbols', mapping.name, temporary.name,
        ])
        with open(temporary.name, 'rb') as blob:
            after = bytearray(blob.read())

    # patchelf reorders .dynsym when renaming an export, but does not remap
    # symbol indexes inside SHT_ANDROID_RELA/APS2. Keep every original index:
    # restore symbol order and ordinary relocations, and build a single-bucket
    # GNU hash (valid for any symbol order). Android packed relocations remain
    # byte-for-byte unchanged. Merely renaming with patchelf corrupts vtables.
    sections = _camera_elf_sections(after)
    renamed = dict(_camera_elf_symbols(after, sections))
    ordered = [replacement if name == original else name for name, _ in old_symbols]
    symbol_data = b''.join(renamed[name] for name in ordered)
    symbol_index, _ = old_sections['.dynsym']
    _, sym = sections['.dynsym']
    if len(symbol_data) != sym.sh_size:
        raise ValueError('Dynamic symbol table size changed unexpectedly')
    after[sym.sh_offset:sym.sh_offset + sym.sh_size] = symbol_data
    for name, (_, old) in old_sections.items():
        if old.sh_link != symbol_index or name == '.gnu.hash':
            continue
        _, current = sections[name]
        if (old.sh_size, old.sh_addr) != (current.sh_size, current.sh_addr):
            raise ValueError(f'Symbol-linked section moved unexpectedly: {name}')
        after[current.sh_offset:current.sh_offset + current.sh_size] = _section_bytes(before, old)
    hash_data = _camera_gnu_hash_table(ordered, first_symbol, bloom_size, bloom_shift)
    _, target = sections['.gnu.hash']
    if len(hash_data) > target.sh_size:
        raise ValueError('Not enough space for stable-index GNU hash')
    after[target.sh_offset:target.sh_offset + target.sh_size] = hash_data.ljust(target.sh_size, b'\0')
    for name in ('.text', '.data.rel.ro'):
        _, old = old_sections[name]
        _, current = sections[name]
        if (old.sh_addr != current.sh_addr or
                _section_bytes(before, old) != _section_bytes(after, current)):
            raise ValueError(f'Camera code or read-only data changed unexpectedly: {name}')
    with open(file_path, 'wb') as blob:
        blob.write(after)


def pipeline_ownership(
    ctx: BlobFixupCtx, file: File, file_path: str, *args, **kwargs,
):
    _rename_camera_symbol(file_path, Path(file.dst).name, b'ChiEntry', b'HoujiChiEntry')


def allocator(
    ctx: BlobFixupCtx, file: File, file_path: str, *args, **kwargs,
):
    _rename_camera_symbol(file_path, Path(file.dst).name, b'_Znwm', b'houjiCameraAllocate')
