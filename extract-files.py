#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

import struct
from tempfile import NamedTemporaryFile

import extract_utils.tools
from extract_utils.fixups_blob import (
    BlobFixupCtx,
    File,
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixup_remove,
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)
from extract_utils.tools import (
    llvm_objdump_path,
    patchelf_version_path_map,
)
from extract_utils.utils import (
    run_cmd,
)

namespace_imports = [
    'device/xiaomi/houji',
    'device/xiaomi/sm8650-common',
    'hardware/qcom-caf/sm8650',
    'hardware/xiaomi',
    'vendor/qcom/opensource/commonsys-intf/display',
    'vendor/xiaomi/sm8650-common',
]


# Validate only the code that establishes the shim's private ABI assumptions.
# This is not a whole-blob hash pin: unrelated code or dependency changes are
# allowed. A relocated entry point or changed descriptor layout needs review.
CAMERA_ABI_INSTRUCTIONS = {
    0x2c3a10: bytes.fromhex('5f 24 03 d5 00 09 00 b4'),  # ChiEntry
    0x2c5090: bytes.fromhex('5f 24 03 d5 63 ce 00 14'),  # Destroy callback
    0x2f8ba4: bytes.fromhex(
        '6b 12 40 b9 '  # ldr w11, [x19, #0x10] (port count)
        'cb 01 00 34 '  # cbz w11, end
        'f6 03 1f aa '  # mov x22, xzr
        '75 e2 00 91 '  # add x21, x19, #0x38 (first wrapper)
        '05 00 00 14 '  # b load_wrapper
        'd6 06 00 91 '  # add x22, x22, #1
        'b5 a2 00 91 '  # add x21, x21, #0x28 (port stride)
        'df 02 0b eb '  # cmp x22, x11
        'e2 00 00 54 '  # b.hs end
        'a0 02 40 f9 '  # ldr x0, [x21]
        '60 ff ff b4 '  # cbz x0, next_port
        '0c db 2f 94 '  # bl operator delete
        '6b 12 40 b9 '  # ldr w11, [x19, #0x10]
        'bf 02 00 f9 '  # str xzr, [x21]
        'f7 ff ff 17'   # b next_port
    ),
}
ELF_RELOCATION_TYPES = frozenset({
    4,           # SHT_RELA
    9,           # SHT_REL
    0x60000001,  # SHT_ANDROID_REL
    0x60000002,  # SHT_ANDROID_RELA
})


def _camera_elf_sections(data: bytes) -> dict:
    if len(data) < 64 or data[:6] != b'\x7fELF\x02\x01':
        raise ValueError('Expected little-endian ELF64 camera blob')
    offset = struct.unpack_from('<Q', data, 40)[0]
    entry_size, count, strings_index = struct.unpack_from('<HHH', data, 58)
    if (entry_size != 64 or not count or strings_index >= count or
            offset + entry_size * count > len(data)):
        raise ValueError('Invalid camera ELF section headers')
    headers = [
        struct.unpack_from('<IIQQQQIIQQ', data, offset + i * entry_size)
        for i in range(count)
    ]
    for header in headers:
        if header[1] != 8 and header[4] + header[5] > len(data):  # SHT_NOBITS
            raise ValueError('Truncated camera ELF section')
    strings_header = headers[strings_index]
    strings = data[strings_header[4]:strings_header[4] + strings_header[5]]
    return {
        strings[h[0]:].split(b'\0', 1)[0].decode(): {
            'type': h[1], 'address': h[3], 'offset': h[4], 'size': h[5],
            'entry_size': h[9],
        } for h in headers
    }


def _camera_elf_symbols(data: bytes, sections: dict) -> list[tuple[bytes, bytes]]:
    symbols = sections['.dynsym']
    strings = sections['.dynstr']
    names = bytes(data[strings['offset']:strings['offset'] + strings['size']])
    if symbols['entry_size'] != 24 or symbols['size'] % 24:
        raise ValueError('Invalid camera ELF dynamic symbol table')
    result = []
    for i in range(0, symbols['size'], symbols['entry_size']):
        offset = symbols['offset'] + i
        raw = bytes(data[offset:offset + symbols['entry_size']])
        name_offset = struct.unpack_from('<I', raw)[0]
        if name_offset >= len(names) or b'\0' not in names[name_offset:]:
            raise ValueError('Invalid camera ELF symbol name')
        result.append((names[name_offset:].split(b'\0', 1)[0], raw))
    if len({name for name, _ in result}) != len(result):
        raise ValueError('Unsupported camera blob with duplicate dynamic symbol names')
    return result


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
            value = (value * 33 + byte) & 0xffffffff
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


def blob_fixup_camera_pipeline_ownership(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    with open(file_path, 'rb') as blob:
        before = blob.read()
    old_sections = _camera_elf_sections(before)
    text = old_sections['.text']
    for address, expected in CAMERA_ABI_INSTRUCTIONS.items():
        relative = address - text['address']
        if relative < 0 or relative + len(expected) > text['size']:
            raise ValueError(f'Camera ABI instructions outside .text at {address:#x}')
        offset = text['offset'] + relative
        if before[offset:offset + len(expected)] != expected:
            raise ValueError(f'Unsupported camera ABI instructions at {address:#x}')
    old_symbols = _camera_elf_symbols(before, old_sections)
    names = {name for name, _ in old_symbols}
    hash_section = old_sections['.gnu.hash']
    buckets, first_symbol, bloom_size, bloom_shift = struct.unpack_from(
        '<4I', before, hash_section['offset'])
    if b'HoujiChiEntry' in names:
        expected_hash = _camera_gnu_hash_table(
            [name for name, _ in old_symbols], first_symbol, bloom_size, bloom_shift,
        ).ljust(hash_section['size'], b'\0')
        current_hash = before[hash_section['offset']:hash_section['offset'] + hash_section['size']]
        if buckets != 1 or b'ChiEntry' in names or current_hash != expected_hash:
            raise ValueError('Unsafe previously renamed camera blob: re-extract the original')
        return
    if b'ChiEntry' not in names:
        raise ValueError('camera.qcom.so does not export ChiEntry')
    if '.hash' in old_sections:
        raise ValueError('Unexpected SysV symbol hash in camera blob')
    # Work on a temporary copy: a rejected transformation must not leave the
    # extracted blob half-renamed with inconsistent relocation symbol indexes.
    with NamedTemporaryFile() as temporary, NamedTemporaryFile(mode='w', suffix='.map') as mapping:
        temporary.write(before)
        temporary.flush()
        mapping.write('ChiEntry HoujiChiEntry\n')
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
    ordered = [(b'HoujiChiEntry' if name == b'ChiEntry' else name)
               for name, _ in old_symbols]
    symbol_data = b''.join(renamed[name] for name in ordered)
    sym = sections['.dynsym']
    if len(symbol_data) != sym['size']:
        raise ValueError('Dynamic symbol table size changed unexpectedly')
    after[sym['offset']:sym['offset'] + sym['size']] = symbol_data
    for name, old in old_sections.items():
        if old['type'] in ELF_RELOCATION_TYPES or name == '.gnu.version':
            current = sections[name]
            if (old['size'], old['address']) != (current['size'], current['address']):
                raise ValueError(f'Relocation section moved unexpectedly: {name}')
            after[current['offset']:current['offset'] + current['size']] = (
                before[old['offset']:old['offset'] + old['size']]
            )
    hash_data = _camera_gnu_hash_table(ordered, first_symbol, bloom_size, bloom_shift)
    target = sections['.gnu.hash']
    if len(hash_data) > target['size']:
        raise ValueError('Not enough space for stable-index GNU hash')
    after[target['offset']:target['offset'] + target['size']] = hash_data.ljust(target['size'], b'\0')
    for name in ('.text', '.data.rel.ro'):
        old, current = old_sections[name], sections[name]
        if (old['address'] != current['address'] or
                before[old['offset']:old['offset'] + old['size']] !=
                after[current['offset']:current['offset'] + current['size']]):
            raise ValueError(f'Camera code or read-only data changed unexpectedly: {name}')
    with open(file_path, 'wb') as blob:
        blob.write(after)


def blob_fixup_graphic_buffer_size(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    disassemble_symbols: [str],
    *args,
    **kwargs,
):
    for line in run_cmd(
        [
            llvm_objdump_path,
            f'--disassemble-symbols={",".join(disassemble_symbols)}',
            file_path,
        ]
    ).splitlines():
        line = line.split(maxsplit=5)
        if len(line) != 6:
            continue

        # The size of GraphicBuffer changed from 0x100 to 0xd30
        offset, _, instruction, register, value, _ = line
        if instruction == 'mov' and register[:-1] == 'w0' and value == '#0x100':
            with open(file_path, 'rb+') as f:
                f.seek(int(offset[:-1], 16))
                f.write(b'\x00\xa6\x81\x52')  # AArch64 mov w0, #0xd30

def blob_fixup_mfnr_vendor_tag(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    offset = 0xed9d4

    original = bytes.fromhex(
        '40 FC FF D0 00 40 14 91'
    )
    patched = bytes.fromhex(
        '00 FC FF B0 00 B0 09 91'
    )

    with open(file_path, 'rb+') as f:
        f.seek(offset)
        current = f.read(len(original))

        if current == patched:
            return

        if current != original:
            raise ValueError(
                f'Unexpected camera.xiaomi.so data at 0x{offset:x}: '
                f'{current.hex(" ")}'
            )

        f.seek(offset)
        f.write(patched)

def blob_fixup_fake_sat_sr_buffer_size(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    # Use the full-resolution FakeSat stream for super-resolution captures.
    offset = 0xdf5dc
    original = bytes.fromhex('22 00 80 52')  # mov w2, #1
    patched = bytes.fromhex('62 00 80 52')   # mov w2, #3

    with open(file_path, 'rb+') as f:
        f.seek(offset)
        current = f.read(len(original))

        if current == patched:
            return

        if current != original:
            raise ValueError(
                f'Unexpected camera.xiaomi.so data at 0x{offset:x}: '
                f'{current.hex(" ")}'
            )

        f.seek(offset)
        f.write(patched)

def blob_fixup_camera_reconfiguration_query(
    ctx: BlobFixupCtx,
    file: File,
    file_path: str,
    *args,
    **kwargs,
):
    patches = (
        (
            0x47414,
            bytes.fromhex(
                '28 00 80 52 '  # mov w8, #1
                '80 00 80 52'   # mov w0, #4
            ),
            bytes.fromhex(
                '08 00 80 52 '  # mov w8, #0
                '00 00 80 52'   # mov w0, #0
            ),
        ),
        (
            0x47460,
            bytes.fromhex(
                '80 00 80 52 '  # mov w0, #4
                '28 00 80 52'   # mov w8, #1
            ),
            bytes.fromhex(
                '00 00 80 52 '  # mov w0, #0
                '08 00 80 52'   # mov w8, #0
            ),
        ),
    )

    with open(file_path, 'rb+') as f:
        for offset, original, patched in patches:
            f.seek(offset)
            current = f.read(len(original))

            if current == patched:
                continue

            if current != original:
                raise ValueError(
                    f'Unexpected camx.device-impl.so data at 0x{offset:x}: '
                    f'{current.hex(" ")}'
                )

            f.seek(offset)
            f.write(patched)


blob_fixups: blob_fixups_user_type = {
    # Keep the private memory APIs used by Xiaomi debuggerd.
    'vendor/lib64/libmidebuggerdimpl_vendor.so': blob_fixup()
        .replace_needed('libmemunreachable.so', 'libmemunreachable-xiaomi.so'),
    (
        'odm/etc/camera/enhance_motiontuning.xml',
        'odm/etc/camera/night_motiontuning.xml',
        'odm/etc/camera/motiontuning.xml'
    ): blob_fixup()
        .regex_replace('xml=version', 'xml version'),
    (
        'odm/lib64/libcamxcommonutils.so',
        'odm/lib64/libmialgoengine.so',
        'vendor/lib64/libcameraopt.so',
    ): blob_fixup()
        .add_needed('libprocessgroup_shim.so'),
    (
        'odm/lib64/libsnpe_config.so',
    ): blob_fixup()
        .add_needed('liblog.so'),

    'odm/bin/hw/vendor.qti.camera.provider-service_64': blob_fixup()
        .add_needed('libhouji_camera_shim.so'),

    'odm/lib64/camx.device-impl.so': blob_fixup()
        .call(blob_fixup_camera_reconfiguration_query),

    'odm/lib64/hw/camera.qcom.so': blob_fixup()
        .call(blob_fixup_camera_pipeline_ownership)
        .add_needed('libhouji_camera_shim.so')
        .add_needed('libprocessgroup_shim.so')
        .replace_needed(
            'android.hardware.graphics.allocator-V1-ndk.so',
            'android.hardware.graphics.allocator-V2-ndk.so'
        ),

    (
        'odm/lib64/hw/com.qti.chi.override.so',
        'odm/lib64/libchifeature2.so',
    ): blob_fixup()
        .add_needed('libprocessgroup_shim.so')
        .replace_needed(
            'android.hardware.graphics.allocator-V1-ndk.so',
            'android.hardware.graphics.allocator-V2-ndk.so'
        ),

    'odm/lib64/hw/camera.xiaomi.so': blob_fixup()
        .add_needed('libprocessgroup_shim.so')
        .replace_needed(
            'android.hardware.graphics.allocator-V1-ndk.so',
            'android.hardware.graphics.allocator-V2-ndk.so'
        )
        .call(
            blob_fixup_graphic_buffer_size,
            [
                '_ZN5mihal9GraBufferC2EjjimNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEE',
                '_ZN5mihal9GraBufferC2EPKNS_6StreamENSt3__112basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEE',
                '_ZN5mihal9GraBufferC2EjjimPK13native_handle',
                '_ZN5mihal9GraBufferC2EPKNS_6StreamEPK13native_handle',
            ],
        )
        .call(blob_fixup_mfnr_vendor_tag)
        .call(blob_fixup_fake_sat_sr_buffer_size),

    'odm/lib64/camera/components/com.mi.node.tsskinbeautifier.so': blob_fixup()
        .call(
            blob_fixup_graphic_buffer_size,
            [
                'ChiNodeEntry',
            ],
        ),
    (
        'vendor/lib64/vendor.xiaomi.hardware.camera.injection-service.so',
        'vendor/lib64/vendor.xiaomi.hardware.camera.injection-V1-ndk.so',
        'vendor/lib64/vendor.xiaomi.hardware.camera.injection-client.so',
    ): blob_fixup()
        .replace_needed(
            'android.hardware.camera.device-V1-ndk.so',
            'android.hardware.camera.device-V2-ndk.so'
        ),
    (
        'odm/lib64/libAncHumanVideoBokehV4.so',
        'odm/lib64/libTrueSight.so',
        'odm/lib64/libMiPhotoFilter.so',
        'odm/lib64/libmorpho_ubwc.so',
        'odm/lib64/libalAILDC.so',
        'odm/lib64/libalLDC.so',
    ): blob_fixup()
        .clear_symbol_version('AHardwareBuffer_allocate')
        .clear_symbol_version('AHardwareBuffer_describe')
        .clear_symbol_version('AHardwareBuffer_isSupported')
        .clear_symbol_version('AHardwareBuffer_lockPlanes')
        .clear_symbol_version('AHardwareBuffer_release')
        .clear_symbol_version('AHardwareBuffer_unlock')
        .clear_symbol_version('AHardwareBuffer_lock'),
    (
        'odm/lib64/camera/plugins/com.xiaomi.plugin.anchor.so',
        'odm/lib64/camera/plugins/com.xiaomi.plugin.mialgoaiur.so',
        'odm/lib64/camera/plugins/com.xiaomi.plugin.mialgosnsc.so',
    ): blob_fixup()
        .replace_needed(
            'libtinyxml2.so',
            'libtinyxml2-v34.so'
        ),
    'odm/lib64/com.qti.feature2.anchorsync.so': blob_fixup()
        .replace_needed(
            'android.hardware.graphics.allocator-V1-ndk.so',
            'android.hardware.graphics.allocator-V2-ndk.so'
        )
        .replace_needed(
            'libtinyxml2.so',
            'libtinyxml2-v34.so'
        ),
    (
        'odm/lib64/camera/com.qti.actuator.houji_ofilm_s5kjn1_gt9764v_tele_actuator.so',
        'odm/lib64/camera/com.qti.actuator.houji_sunny_ovx9000_ak7316_wide_actuator.so',
        'odm/lib64/camera/com.qti.actuator.houji_sunny_ovx9000_ak7316_wide_ii_actuator.so',
        'odm/lib64/camera/com.qti.actuator.houji_sunny_s5kjn1_gt9764v_tele_ii_actuator.so',
        'odm/lib64/camera/com.qti.eeprom.houji_ofilm_s5kjn1_gt24p128f_tele_eeprom.so',
        'odm/lib64/camera/com.qti.eeprom.houji_sunny_ov32b_p24c64f_front_eeprom.so',
        'odm/lib64/camera/com.qti.eeprom.houji_sunny_ovx9000_p24c128e_wide_eeprom.so',
        'odm/lib64/camera/com.qti.eeprom.houji_sunny_ovx9000_p24c128e_wide_ii_eeprom.so',
        'odm/lib64/camera/com.qti.eeprom.houji_sunny_s5kjn1_gt24p128f_ultra_eeprom.so',
        'odm/lib64/camera/com.qti.eeprom.houji_sunny_s5kjn1_p24c128f_tele_ii_eeprom.so',
        'odm/lib64/camera/com.qti.ois.houji_s5kjn1_bu24618_ois_ii.so',
        'odm/lib64/camera/com.qti.ois.houji_s5kjn1_bu24618_ois.so',
        'odm/lib64/camera/com.qti.sensor.houji_ofilm_s5kjn1_tele.so',
        'odm/lib64/camera/com.qti.sensor.houji_sunny_ov32b40_front.so',
        'odm/lib64/camera/com.qti.sensor.houji_sunny_ovx9000_wide_ii.so',
        'odm/lib64/camera/com.qti.sensor.houji_sunny_ovx9000_wide.so',
        'odm/lib64/camera/com.qti.sensor.houji_sunny_s5kjn1_tele_ii.so',
        'odm/lib64/camera/com.qti.sensor.houji_sunny_s5kjn1_ultra.so',
        'odm/lib64/camera/components/com.jigan.node.videobokeh.so',
        'odm/lib64/camera/components/com.mi.node.aiasd.so',
        'odm/lib64/camera/components/com.mi.node.rearvideo.so',
        'odm/lib64/camera/components/com.mi.node.skinbeautifier.so',
        'odm/lib64/camera/components/com.mi.node.videobokeh.so',
        'odm/lib64/camera/components/com.mi.node.videofilter.so',
        'odm/lib64/camera/components/com.mi.node.videonight.so',
        'odm/lib64/camera/components/com.qti.node.aon.so',
        'odm/lib64/camera/components/com.qti.node.depth.so',
        'odm/lib64/camera/components/com.qti.node.depthprovider.so',
        'odm/lib64/camera/components/com.qti.node.dewarp.so',
        'odm/lib64/camera/components/com.qti.node.eisv2.so',
        'odm/lib64/camera/components/com.qti.node.eisv3.so',
        'odm/lib64/camera/components/com.qti.node.evadepth.so',
        'odm/lib64/camera/components/com.qti.node.gme.so',
        'odm/lib64/camera/components/com.qti.node.gyrornn.so',
        'odm/lib64/camera/components/com.qti.node.hdr10pgen.so',
        'odm/lib64/camera/components/com.qti.node.hdr10phist.so',
        'odm/lib64/camera/components/com.qti.node.itofpreprocess.so',
        'odm/lib64/camera/components/com.qti.node.ml.so',
        'odm/lib64/camera/components/com.qti.node.mlinference.so',
        'odm/lib64/camera/components/com.qti.node.pixelstats.so',
        'odm/lib64/camera/components/com.qti.node.seg.so',
        'odm/lib64/camera/components/com.qti.node.swec.so',
        'odm/lib64/camera/components/com.qti.node.swregistration.so',
        'odm/lib64/camera/components/com.qti.node.swvrt.so',
        'odm/lib64/camera/components/com.qti.stats.cnndriver.so',
        'odm/lib64/camera/components/com.xiaomi.node.smooth_transition.so',
        'odm/lib64/camera/components/libcamxevainterface.so',
        'odm/lib64/camera/components/libdepthmapwrapper_itof.so',
        'odm/lib64/camera/components/libdepthmapwrapper_secure.so',
        'odm/lib64/camera/libchxlogicalcameratable.so',
        'odm/lib64/com.qti.camx.chiiqutils.so',
        'odm/lib64/com.qti.chiusecaseselector.so',
        'odm/lib64/com.qti.feature2.afbrckt.so',
        'odm/lib64/com.qti.feature2.demux.so',
        'odm/lib64/com.qti.feature2.derivedoffline.so',
        'odm/lib64/com.qti.feature2.fusion.so',
        'odm/lib64/com.qti.feature2.generic.so',
        'odm/lib64/com.qti.feature2.gs.sm8650.so',
        'odm/lib64/com.qti.feature2.hdr.so',
        'odm/lib64/com.qti.feature2.mcreprocrt.so',
        'odm/lib64/com.qti.feature2.memcpy.so',
        'odm/lib64/com.qti.feature2.metadataserializer.so',
        'odm/lib64/com.qti.feature2.mfsr.so',
        'odm/lib64/com.qti.feature2.ml.so',
        'odm/lib64/com.qti.feature2.mux.so',
        'odm/lib64/com.qti.feature2.offlinestatsregeneration.so',
        'odm/lib64/com.qti.feature2.qcfa.so',
        'odm/lib64/com.qti.feature2.rawhdr.so',
        'odm/lib64/com.qti.feature2.realtimeserializer.so',
        'odm/lib64/com.qti.feature2.rt.so',
        'odm/lib64/com.qti.feature2.rtmcx.so',
        'odm/lib64/com.qti.feature2.serializer.so',
        'odm/lib64/com.qti.feature2.statsregeneration.so',
        'odm/lib64/com.qti.feature2.stub.so',
        'odm/lib64/com.qti.feature2.swmf.so',
        'odm/lib64/com.qti.qseeutils.so',
        'odm/lib64/com.qualcomm.mcx.distortionmapper.so',
        'odm/lib64/com.qualcomm.mcx.linearmapper.so',
        'odm/lib64/com.qualcomm.mcx.nonlinearmapper.so',
        'odm/lib64/com.qualcomm.mcx.policy.mfl.so',
        'odm/lib64/com.qualcomm.qti.mcx.usecase.extension.so',
        'odm/lib64/hw/camera.qcom.sm8650.so',
        'odm/lib64/hw/com.qti.chi.offline.so',
        'odm/lib64/libcamerapostproc.so',
        'odm/lib64/libcamxhwnodecontext.so',
        'odm/lib64/libcamxifestriping.so',
        'odm/lib64/libcamximageformatutils.so',
        'odm/lib64/libcamxncsdatafactory.so',
        'odm/lib64/libcom.xiaomi.mawutilsold.so',
        'odm/lib64/libcommonchiutils.so',
        'odm/lib64/libfastmessage.so',
        'odm/lib64/libhme.so',
        'odm/lib64/libipebpsstriping.so',
        'odm/lib64/libipebpsstriping170.so',
        'odm/lib64/libipebpsstriping480.so',
        'odm/lib64/libisphwsetting.so',
        'odm/lib64/libjpege.so',
        'odm/lib64/libmctfengine_stub.so',
        'odm/lib64/libmfec.so',
        'odm/lib64/libmmcamera_bestats.so',
        'odm/lib64/libmmcamera_cac.so',
        'odm/lib64/libmmcamera_lscv35.so',
        'odm/lib64/libmmcamera_pdpc.so',
        'odm/lib64/libofflinefeatureintf.so',
        'odm/lib64/libopestriping.so',
        'odm/lib64/libtfestriping.so',
        'odm/lib64/libubifocus.so',
        'odm/lib64/vendor.qti.hardware.camera.aon-service-impl.so',
        'odm/lib64/vendor.qti.hardware.camera.offlinecamera-service-impl.so',
        'odm/lib64/vendor.qti.hardware.camera.postproc@1.0-service-impl.so',
        'odm/lib64/libmmcamera_mfnr.so',
        'odm/lib64/libmmcamera_mfnr_t4.so',
        'odm/lib64/libtunningmemhook.so',
    ): blob_fixup()
        .replace_needed(
            'android.hardware.graphics.allocator-V1-ndk.so',
            'android.hardware.graphics.allocator-V2-ndk.so'
    ),
}

module = ExtractUtilsModule(
    'houji',
    'xiaomi',
    blob_fixups=blob_fixups,
    namespace_imports=namespace_imports,
    check_elf=True,
    add_firmware_proprietary_file=True,
)

if __name__ == '__main__':
    utils = ExtractUtils.device_with_common(
        module, 'sm8650-common', module.vendor
    )
    utils.run()
