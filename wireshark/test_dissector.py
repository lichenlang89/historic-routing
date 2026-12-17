#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Generate EGP/IGRP wire fixtures and assert actual TShark Lua field output."""
import argparse
import csv
import io
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile


def checksum(data):
    padded = data + b'\0' * (len(data) % 2)
    value = sum(struct.unpack('!%dH' % (len(padded)//2), padded))
    while value >> 16:
        value = (value & 65535) + (value >> 16)
    return (~value) & 65535


def packet(kind, code=0, status=1, body=b''):
    data = struct.pack('!BBBBHHH', 2, kind, code, status, 0, 65001, 7) + body
    return data[:4] + struct.pack('!H', checksum(data)) + data[6:]


def frame(data, proto=8, src=(192, 0, 2, 1), dst=(192, 0, 2, 2)):
    ip = struct.pack('!BBHHHBBH4s4s', 0x45, 0, 20+len(data), 1, 0, 64, proto, 0,
                     bytes(src), bytes(dst))
    ip = ip[:10] + struct.pack('!H', checksum(ip)) + ip[12:]
    return bytes.fromhex('0200000000020200000000010800') + ip + data


def fixtures():
    cases = []
    def add(label, data, expected, trim=0):
        cases.append({'label': label, 'data': data, 'trim': trim, 'proto': 8,
                      'src': (192, 0, 2, 1), 'dst': (192, 0, 2, 2),
                      'expected': {('expert' if k == 'expert' else 'egp_custom.'+k): v
                                   for k, v in expected.items()}})
    for code, status in [(0, 1), (1, 2), (2, 4), (3, 5), (4, 7)]:
        body = struct.pack('!HH', 30, 120) if code <= 1 else b''
        expected = {'mode': str(status), 'cause': ''} if code <= 1 else {'cause': str(status), 'mode': ''}
        expected.update({'state': '', 'checksum_valid': 'True'})
        add('acquisition code %d' % code, packet(3, code, status, body), expected)
    add('Hello Down', packet(5, 0, 2), {'state': '2', 'checksum_valid': 'True'})
    add('I-H-U Up', packet(5, 1, 1), {'state': '1'})
    add('Poll', packet(2, body=bytes.fromhex('0000c0000200')),
        {'source_network': '192.0.2.0', 'warning': ''})
    # Independent hand-written gateway and distance blocks (RFC 904 A.4).
    body = bytes.fromhex('0100c0000200 01 03 0702 0a c63364 ff01 ac10 0001 c00003')
    update = packet(1, status=129, body=body)
    add('unsolicited grouped Update', update,
        {'state': '1', 'unsolicited': 'True', 'distance': '7,255,0',
         'network': '0a,c63364,ac10,c00003', 'warning': '', 'trailing': ''})
    for shared, hosts in [('0a000000', '000001'), ('ac100000', '0001'), ('c0000200', '01')]:
        body = bytes.fromhex('0100'+shared+hosts+'0101010a')
        add('gateway host width '+hosts, packet(1, body=body),
            {'gateway_host': hosts, 'network': '0a', 'warning': ''})
    add('internal and external gateways', packet(1, body=bytes.fromhex(
        '0101c0000200 010101010a 02010201ac10')),
        {'internal_gateways': '1', 'external_gateways': '1', 'distance': '1,2', 'warning': ''})
    quoted = bytes.fromhex('020300000000fde90007001e')
    add('Error quotes three 32-bit words', packet(8, status=130, body=struct.pack('!H', 2)+quoted),
        {'error_reason': '2', 'bad_header': quoted.hex(), 'trailing': '',
         'unsolicited': 'True', 'state': '2', 'warning': ''})
    add('short Error', packet(8, body=struct.pack('!H', 1)+quoted[:10]),
        {'warning': 'contains:Truncated Error', 'bad_header': quoted[:10].hex()})
    bad = bytearray(packet(5))
    bad[-1] ^= 1
    add('bad checksum', bytes(bad), {'checksum_valid': 'False', 'expert': 'contains:Bad EGP checksum'})
    add('snaplen truncation', packet(3, body=struct.pack('!HH', 30, 120)),
        {'checksum_valid': '', 'warning': 'contains:Capture truncated'}, trim=1)
    # Every incomplete prefix, with valid checksums where a header exists.
    for size in range(1, len(update)):
        data = update[:size]
        if size >= 10:
            data = data[:4] + b'\0\0' + data[6:]
            data = data[:4] + struct.pack('!H', checksum(data)) + data[6:]
        add('Update truncated at %d' % size, data, {'warning': 'contains:Truncated'})
    add('invalid class', packet(1, body=bytes.fromhex('0100c0000200 01010101f0')),
        {'warning': 'contains:Invalid classful'})
    add('truncated distance block', packet(1, body=bytes.fromhex('0100c0000200 01ff')),
        {'warning': 'contains:Truncated distance'})
    return cases


def igrp_packet(opcode=1, edition=3, asn=100, interior=(), system=(), exterior=(),
                version=1, body=None):
    """Hedrick wire format: version/opcode nibbles, edition, AS, three
    16-bit route counts, checksum; then 14-byte vectors per section."""
    if body is None:
        body = b''.join(list(interior) + list(system) + list(exterior))
    data = struct.pack('!BBHHHHH', (version << 4) | opcode, edition, asn,
                       len(interior), len(system), len(exterior), 0) + body
    return data[:10] + struct.pack('!H', checksum(data)) + data[12:]


def igrp_vector(number, delay=100, bandwidth=1000, mtu=1500, reliability=255,
                load=1, hop_count=1):
    # number: the 3 significant octets; delay in tens of microseconds
    # (0xFFFFFF = unreachable); bandwidth is the scaled inverse 10^7/kbps,
    # so 1000 on the wire means 10000 kbps.
    return (bytes(number) + delay.to_bytes(3, 'big') +
            bandwidth.to_bytes(3, 'big') + struct.pack('!HBBB', mtu, reliability,
                                                       load, hop_count))


def fixtures_igrp():
    cases = []
    def add(label, data, expected, trim=0, src=(10, 99, 0, 1)):
        cases.append({'label': label, 'data': data, 'trim': trim, 'proto': 9,
                      'src': src, 'dst': (10, 99, 0, 255),
                      'expected': {('expert' if k == 'expert' else 'igrp_custom.'+k): v
                                   for k, v in expected.items()}})
    # Interior carries the last 3 octets (first from the source address
    # 10.99.0.1); system/exterior carry the first 3 and pad with zero.
    add('update interior/system/exterior', igrp_packet(
        interior=[igrp_vector((1, 0, 0))],
        system=[igrp_vector((172, 16, 0))],
        exterior=[igrp_vector((192, 0, 2), delay=200, bandwidth=100,
                              reliability=128, load=64, hop_count=2)]),
        {'version': '1', 'opcode': '1', 'edition': '3', 'asn': '100',
         'ninterior': '1', 'nsystem': '1', 'nexterior': '1',
         'checksum_valid': 'True', 'route_type': 'interior,system,exterior',
         'network': '010000,ac1000,c00002',
         'network_address': '10.1.0.0,172.16.0.0,192.0.2.0',
         'delay': '100,100,200', 'delay_us': '1000,1000,2000',
         'unreachable': 'False,False,False',
         'bandwidth': '1000,1000,100', 'bandwidth_kbps': '10000,10000,100000',
         'mtu': '1500,1500,1500', 'reliability': '255,255,128',
         'load': '1,1,64', 'hop_count': '1,1,2', 'warning': '', 'trailing': ''})
    add('interior first octet from source', igrp_packet(
        interior=[igrp_vector((30, 1, 0)), igrp_vector((30, 2, 0))]),
        {'network_address': '172.30.1.0,172.30.2.0', 'ninterior': '2',
         'warning': ''}, src=(172, 20, 0, 1))
    add('request is a bare header', igrp_packet(opcode=2, edition=0),
        {'opcode': '2', 'ninterior': '0', 'nsystem': '0', 'nexterior': '0',
         'network': '', 'checksum_valid': 'True', 'warning': '', 'trailing': ''})
    add('unreachable poison vector', igrp_packet(
        system=[igrp_vector((172, 16, 0), delay=0xffffff)]),
        {'delay': '16777215', 'unreachable': 'True', 'delay_us': '',
         'network_address': '172.16.0.0', 'warning': ''})
    add('zero bandwidth field', igrp_packet(
        system=[igrp_vector((172, 16, 0), bandwidth=0)]),
        {'bandwidth': '0', 'bandwidth_kbps': '',
         'warning': 'contains:Bandwidth field is zero'})
    bad = bytearray(igrp_packet(system=[igrp_vector((172, 16, 0))]))
    bad[-1] ^= 1
    add('bad checksum', bytes(bad),
        {'checksum_valid': 'False', 'expert': 'contains:Bad IGRP checksum'})
    add('snaplen truncation', igrp_packet(system=[igrp_vector((172, 16, 0))]),
        {'checksum_valid': '', 'warning': 'contains:Capture truncated'}, trim=1)
    add('truncated header', igrp_packet()[:5],
        {'warning': 'contains:Truncated: IGRP requires at least 12 bytes'})
    # Header promises one interior vector but only 7 of its 14 bytes follow.
    add('truncated vector', igrp_packet(interior=[igrp_vector((1, 0, 0))])[:19],
        {'warning': 'contains:Truncated Interior route 1'})
    add('trailing bytes', igrp_packet() + b'\x00\x00',
        {'trailing': '0000', 'warning': ''})
    add('unknown opcode', igrp_packet(opcode=3),
        {'opcode': '3', 'warning': 'contains:Unknown IGRP opcode'})
    add('unsupported version', igrp_packet(version=2),
        {'version': '2', 'warning': 'contains:Unsupported IGRP version'})
    return cases


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--tshark', default=os.environ.get('TSHARK', 'tshark'))
    ap.add_argument('--dissector', type=Path, default=Path(__file__).with_name('egp_dissector.lua'),
                    help='EGP Lua dissector')
    ap.add_argument('--igrp-dissector', type=Path,
                    default=Path(__file__).with_name('igrp_dissector.lua'),
                    help='IGRP Lua dissector')
    args = ap.parse_args()
    tshark = shutil.which(args.tshark)
    if not tshark:
        ap.error('TShark not found; use --tshark PATH or TSHARK')
    version = subprocess.check_output([tshark, '--version'], encoding='utf8', errors='replace').splitlines()[0]
    match = re.search(r'\b(\d+)\.(\d+)\.', version)
    if not match or int(match[1]) < 4:
        ap.error('Wireshark/TShark 4.0 or later is required')
    print(version, flush=True)
    egp_cases = fixtures()
    igrp_cases = fixtures_igrp()
    cases = egp_cases + igrp_cases
    fields = ['egp_custom.'+name for name in
              ('type', 'mode', 'cause', 'state', 'unsolicited', 'source_network',
               'internal_gateways', 'external_gateways', 'gateway_host', 'distance',
               'network', 'bad_header', 'trailing', 'warning', 'checksum_valid',
               'error_reason')]
    fields += ['igrp_custom.'+name for name in
               ('version', 'opcode', 'edition', 'asn', 'ninterior', 'nsystem',
                'nexterior', 'checksum_valid', 'route_type', 'network',
                'network_address', 'delay', 'delay_us', 'unreachable',
                'bandwidth', 'bandwidth_kbps', 'mtu', 'reliability', 'load',
                'hop_count', 'trailing', 'warning')]
    with tempfile.TemporaryDirectory(prefix='hr-wireshark-') as tmp:
        root = Path(tmp)
        config, plugins = root/'config', root/'plugins'
        config.mkdir(); plugins.mkdir()
        env = os.environ.copy()
        env['WIRESHARK_CONFIG_DIR'] = str(config)
        env['WIRESHARK_PLUGIN_DIR'] = str(plugins)
        capture = root/'fixtures.pcap'
        with capture.open('wb') as out:
            out.write(struct.pack('<IHHIIII', 0xa1b2c3d4, 2, 4, 0, 0, 65535, 1))
            for i, case in enumerate(cases, 1):
                trim = case['trim']
                data = frame(case['data'], proto=case['proto'],
                             src=case['src'], dst=case['dst'])
                out.write(struct.pack('<IIII', i, 0, len(data)-trim, len(data)))
                out.write(data[:-trim] if trim else data)
        cmd = [tshark, '-n', '-X', 'lua_script:'+str(args.dissector.resolve()),
               '-X', 'lua_script:'+str(args.igrp_dissector.resolve()),
               '-r', str(capture), '-T', 'fields', '-E', 'occurrence=a', '-E', 'aggregator=,']
        for name in fields:
            cmd += ['-e', name]
        cmd += ['-e', '_ws.expert.message']
        result = subprocess.run(cmd, env=env, capture_output=True, encoding='utf8', errors='replace')
        if result.returncode or re.search(r'Lua(?: Error|:)', result.stderr+result.stdout):
            raise AssertionError('TShark/Lua error:\n'+result.stderr+'\n'+result.stdout)
        rows = list(csv.reader(io.StringIO(result.stdout), delimiter='\t'))
        if len(rows) != len(cases):
            raise AssertionError('wrong frame count: %d != %d' % (len(rows), len(cases)))
        for case, row in zip(cases, rows):
            label, expected = case['label'], case['expected']
            actual = dict(zip(fields + ['expert'], row))
            for name, value in expected.items():
                got = actual.get(name, '')
                ok = value.removeprefix('contains:') in got if value.startswith('contains:') else got == value
                if not ok:
                    raise AssertionError('%s: %s expected %r, got %r' % (label, name, value, got))
    print('Wireshark EGP: %d wire fixtures passed; no Lua errors' % len(egp_cases))
    print('Wireshark IGRP: %d wire fixtures passed; no Lua errors' % len(igrp_cases))


if __name__ == '__main__':
    main()
