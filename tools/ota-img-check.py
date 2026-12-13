#!/usr/bin/env python3
"""
ota-img-check.py —— OTA 镜像本地预检（对齐 wm_ota_ops.c check_header 全条件）
用法: ota-img-check.py <img> [--app 0xf000 1187840] [--ota 0x131000 716800]
A/B 金标准：rtthread_ota_region.img（15:47 成功部署过，L@ 现场实锤）必须全 PASS。
2026-12-09 21:30：两次 OTA 失败（crc 层过的 img 被 ops 跳过）促使工具化。
"""
import sys, struct, zlib

OTA_FLASH_BASE = 0x08000000
OTA_MAGIC      = 0xA0FFFF9F
RUN_OFF        = 0x400          # OTA_APP_RUN_ADDRESS_OFFSET
HDR            = 64             # OTA_FW_HEADER_SIZE_IN_BIN
COMPRESS_MAX   = 2              # WM_OTA_OPS_COMPRESS_MAX(none/xz)

def parse_hdr(d):
    h = {}
    (h['magic'], h['img_attr'], h['img_addr'], h['img_len'],
     h['img_header_addr'], h['upgrade_img_addr'], h['org_checksum'],
     h['upd_no']) = struct.unpack('<8I', d[0:32])
    h['ver'] = d[32:48].rstrip(b'\0')
    (h['blob'], h['reserved1']) = struct.unpack('<II', d[48:56])
    # next 指针 8B @56，hd_checksum @60
    h['hd_checksum'] = struct.unpack('<I', d[60:64])[0]
    return h

def attr_bits(v):
    return dict(
        img_type       = (v >> 0) & 0xF,
        code_encrypt   = (v >> 4) & 0x1,
        prikey_sel     = (v >> 5) & 0x7,
        signature      = (v >> 8) & 0x1,
        gzip_enable    = (v >> 16) & 0x1,
        psram_io       = (v >> 17) & 0x1,
        erase_block_en = (v >> 18) & 0x1,
        erase_always   = (v >> 19) & 0x1,
        compress_type  = (v >> 20) & 0x3,
    )

def crc_variants(b):
    plain = zlib.crc32(b) & 0xFFFFFFFF
    xorf  = plain ^ 0xFFFFFFFF
    # bit-reverse of xorf
    bitrev = int(format(xorf, '032b')[::-1], 2)
    return {'plain': plain, 'xor_ffffffff': xorf, 'bitrev(xor)': bitrev}

def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__); sys.exit(1)
    img = args[0]
    app_addr, app_size = 0xf000, 1187840
    ota_addr, ota_size = 0x131000, 716800
    rest = args[1:]
    i = 0
    while i < len(rest):
        if rest[i] == '--app':   app_addr, app_size = int(rest[i+1],0), int(rest[i+2],0); i += 3
        elif rest[i] == '--ota': ota_addr, ota_size = int(rest[i+1],0), int(rest[i+2],0); i += 3
        else: i += 1

    d = open(img, 'rb').read()
    h = parse_hdr(d[:HDR])
    bits = attr_bits(h['img_attr'])
    ok = True
    def chk(name, cond, detail=''):
        nonlocal ok
        mark = 'PASS' if cond else 'FAIL'
        if not cond: ok = False
        print(f'  [{mark}] {name}{(" — "+detail) if detail else ""}')

    print(f'== {img} ({len(d)} bytes)')
    print(f'   magic={h["magic"]:#010x} img_attr={h["img_attr"]:#010x} img_addr={h["img_addr"]:#010x} '
          f'len={h["img_len"]} hdr_addr={h["img_header_addr"]:#010x} upd={h["upgrade_img_addr"]:#010x}')
    print(f'   attr bits: {bits}')
    print(f'   ver={h["ver"]!r} hd_checksum={h["hd_checksum"]:#010x}')

    print('-- check_header 条件（逐条）:')
    chk('magic_no == 0xA0FFFF9F', h['magic'] == OTA_MAGIC, f'got {h["magic"]:#x}')
    chk('img_type not 0/0x0E', bits['img_type'] not in (0, 0x0E), f'got {bits["img_type"]}')
    chk('gzip_enable == 0', bits['gzip_enable'] == 0, f'got {bits["gzip_enable"]}')
    chk('compress_type < 2', bits['compress_type'] < COMPRESS_MAX, f'got {bits["compress_type"]}')
    exp_ota = OTA_FLASH_BASE + ota_addr + RUN_OFF
    exp_app = OTA_FLASH_BASE + app_addr + RUN_OFF
    chk('img_addr == ota_base+0x400 或 app_base+0x400',
        h['img_addr'] in (exp_ota, exp_app), f'got {h["img_addr"]:#x}, expect {exp_ota:#x}/{exp_app:#x}')
    chk('img_len <= app_ota_size-0x40', h['img_len'] <= ota_size - HDR, f'got {h["img_len"]}, max {ota_size-HDR}')
    exp_hdr_ota = OTA_FLASH_BASE + ota_addr
    exp_hdr_app = OTA_FLASH_BASE + app_addr
    chk('img_header_addr == ota_base 或 app_base',
        h['img_header_addr'] in (exp_hdr_ota, exp_hdr_app), f'got {h["img_header_addr"]:#x}')
    chk('upgrade_img_addr == 0 或 ota_base',
        h['upgrade_img_addr'] in (0, exp_hdr_ota), f'got {h["upgrade_img_addr"]:#x}')
    # 头 CRC：crc32_reverse(hdr[0:60])，三种形态 A/B
    vs = crc_variants(d[:60])
    hit = [k for k, v in vs.items() if v == h['hd_checksum']]
    chk('hd_checksum == crc32_reverse(hdr[0:60])', bool(hit),
        f'got {h["hd_checksum"]:#x}; plain={vs["plain"]:#x} xor={vs["xor_ffffffff"]:#x} bitrev={vs["bitrev(xor)"]:#x}' +
        (f' → 命中 {hit}' if hit else ' → 三种算法都不中'))
    # payload CRC（org_checksum 字段，设备侧最后核）
    print(f'-- org_checksum={h["org_checksum"]:#010x}（payload CRC^0xFFFFFFFF 参考 plain={zlib.crc32(d[HDR:]) & 0xFFFFFFFF:#x} xor={(zlib.crc32(d[HDR:]) ^ 0xFFFFFFFF) & 0xFFFFFFFF:#x}）')
    print(f'== 结论: {"ALL PASS" if ok else "有 FAIL —— 传给 ops 必被拒"} ==')
    sys.exit(0 if ok else 2)

if __name__ == '__main__':
    main()