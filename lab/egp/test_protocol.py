#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Independent raw-peer regressions. Use lab.sh test-protocol with timers 1 1."""
import json
import os
import queue
import socket
import subprocess
import threading
import time

import test_lab as lab

PEER = r'''
import json, select, socket, struct, sys, time
local, remote, asn = sys.argv[1], sys.argv[2], int(sys.argv[3])
s = socket.socket(socket.AF_INET, socket.SOCK_RAW, 8)
s.bind((local, 0))
plan = {}
next_command, command_seq = 0, 30000
ip = socket.inet_aton(local)
n = 1 if ip[0] < 128 else 2 if ip[0] < 192 else 3
shared = ip[:n] + b'\0' * (4-n)
def send(kind, code, status, seq, body=b''):
    b = struct.pack('!BBBBHHH', 2, kind, code, status, 0, asn, seq) + body
    padded = b + b'\0' * (len(b) % 2)
    total = sum(struct.unpack('!%dH' % (len(padded)//2), padded))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    b = b[:4] + struct.pack('!H', (~total) & 65535) + b[6:]
    s.sendto(b, (remote, 0))
def update(seq, status=1):
    routes = plan.get('routes', [])
    body = bytes([bool(routes), 0]) + shared
    if routes:
        body += ip[n:] + bytes([len(routes)])
        for net, distance in routes:
            a = socket.inet_aton(net)
            k = 1 if a[0] < 128 else 2 if a[0] < 192 else 3
            body += bytes([distance, 1]) + a[:k]
    send(1, 0, status, seq, body)
print(json.dumps({'ready': True}), flush=True)
while True:
    ready, _, _ = select.select([s, sys.stdin], [], [], .1)
    if sys.stdin in ready:
        line = sys.stdin.readline()
        if not line:
            break
        cmd = json.loads(line)
        if 'plan' in cmd:
            plan = cmd['plan']
        if 'send' in cmd:
            kind, code, status, seq, body = cmd['send']
            send(kind, code, status, seq, bytes.fromhex(body))
        if 'update' in cmd:
            update(cmd['update'][0], cmd['update'][1])
        print(json.dumps({'ack': cmd['id']}), flush=True)
    if plan.get('commands') and time.monotonic() >= next_command:
        command_seq = (command_seq + 1) & 65535
        send(2, 0, 1, command_seq, b'\0\0' + shared)
        next_command = time.monotonic() + 1
    if s not in ready:
        continue
    b, src = s.recvfrom(2048)
    ihl = (b[0] & 15) * 4
    if src[0] != remote or b[16:20] != socket.inet_aton(local):
        continue
    b = b[ihl:]
    if len(b) < 10:
        continue
    ver, kind, code, status, check, peer_as, seq = struct.unpack('!BBBBHHH', b[:10])
    print(json.dumps({'recv': [kind, code, status, seq], 'body': b[10:].hex()}), flush=True)
    if (kind, code) == (5, 0) and plan.get('hello', True):
        send(5, 1, 1, (seq + plan.get('seq_offset', 0)) & 65535)
    if (kind, code) == (2, 0) and plan.get('updates', True):
        update(seq)
'''


class Peer:
    def __init__(self, node, local, remote, asn):
        self.node, self.local, self.remote, self.asn = node, local, remote, asn
        self.proc = None
        self.events, self.saved, self.serial = queue.Queue(), [], 0

    def __enter__(self):
        self.pid = lab.rsh(self.node, 'cat', '/tmp/run/egpd.pid').strip()
        lab.rsh(self.node, 'kill', '-STOP', self.pid)
        try:
            self.proc = subprocess.Popen(
                ['podman', 'exec', '-i', self.node, 'python3', '-u', '-c', PEER,
                 self.local, self.remote, self.asn], stdin=subprocess.PIPE,
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            def read():
                for line in self.proc.stdout:
                    try:
                        self.events.put(json.loads(line))
                    except ValueError:
                        self.events.put({'error': line.strip()})
                self.events.put({'error': 'raw peer exited'})
            threading.Thread(target=read, daemon=True).start()
            self.wait(lambda e: e.get('ready'), 5)
            return self
        except BaseException:
            self.__exit__(None, None, None)
            raise

    def wait(self, pred, timeout=5):
        deadline = time.monotonic() + timeout
        while True:
            for i, event in enumerate(self.saved):
                if pred(event):
                    return self.saved.pop(i)
            try:
                event = self.events.get(timeout=max(.01, deadline-time.monotonic()))
            except queue.Empty as exc:
                raise TimeoutError('expected peer event not received') from exc
            if 'error' in event:
                raise AssertionError(event['error'])
            self.saved.append(event)
            if time.monotonic() > deadline:
                raise TimeoutError('expected peer event not received')

    def command(self, **cmd):
        self.serial += 1
        cmd['id'] = self.serial
        self.proc.stdin.write(json.dumps(cmd) + '\n')
        self.proc.stdin.flush()
        self.wait(lambda e: e.get('ack') == self.serial)

    def __exit__(self, *args):
        try:
            if self.proc is not None:
                self.proc.stdin.close()
                self.proc.wait(timeout=5)
        finally:
            lab.rsh(self.node, 'kill', '-CONT', self.pid)


def stable(label, pred, seconds=7):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if not pred():
            raise AssertionError(label)
        time.sleep(.25)
    print('PASS ' + label, flush=True)


def reachability():
    lab.wait('initial routes', lambda: lab.both_up() and lab.both_routes())
    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': False, 'updates': True, 'routes': [[lab.NET2, 9]]})
            lab.wait('fresh Update received', lambda: (lab.egp_route(lab.R1, lab.NET2_CIDR) or {}).get('metric') == 9)
            stable('active stays Up using Update responses only', lambda: 'Up' in lab.neighbors(lab.R1))
            p.command(plan={'hello': True, 'updates': False, 'seq_offset': 1})
            lab.wait('stale I-H-U cannot keep active neighbor Up', lambda: 'Down' in lab.neighbors(lab.R1), timeout=8)
            assert not lab.has_kernel(lab.R1, lab.NET2_CIDR)
            print('PASS stale responses do not renew reachability', flush=True)
    finally:
        lab.wait('active recovery', lambda: lab.both_up() and lab.both_routes(), timeout=60)
    try:
        with Peer(lab.R1, lab.IP1, lab.IP2, lab.AS1) as p:
            p.command(plan={'hello': False, 'updates': False, 'commands': True})
            stable('passive stays Up using Poll Up commands only', lambda: 'Up' in lab.neighbors(lab.R2))
            p.command(plan={'hello': False, 'updates': False})
            lab.wait('passive expires without indications', lambda: 'Down' in lab.neighbors(lab.R2), timeout=8)
            print('PASS passive four-T1 expiry', flush=True)
    finally:
        lab.wait('passive recovery', lambda: lab.both_up() and lab.both_routes(), timeout=60)


def control_states():
    lab.wait('initial control routes', lambda: lab.both_up() and lab.both_routes())
    removed = False
    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': False, 'updates': False})
            lab.vty(lab.R1, 'egpd', 'clear ip egp neighbor ' + lab.IP2)
            request = p.wait(lambda e: e.get('recv', [])[:2] == [3, 0])['recv']
            p.command(send=[3, 2, 4, request[3], ''])
            lab.wait('Refuse returns Idle', lambda: 'Idle' in lab.neighbors(lab.R1))
            stable('Refuse stops acquisition', lambda: 'Idle' in lab.neighbors(lab.R1), 2)
            for _ in range(2):
                p.command(send=[3, 3, 5, 77, ''])
                p.wait(lambda e: e.get('recv', [])[:2] == [3, 4] and e['recv'][3] == 77)
            assert 'Idle' in lab.neighbors(lab.R1)
            print('PASS repeated Cease is acknowledged in Idle', flush=True)
            p.command(send=[3, 0, 1, 80, '00010001'])
            p.wait(lambda e: e.get('recv', [])[:2] == [3, 1] and e['recv'][3] == 80)
            p.command(send=[5, 0, 1, 81, ''])
            lab.wait('passive promoted by Hello Up', lambda: 'Up' in lab.neighbors(lab.R1))
            lab.vty(lab.R1, 'egpd', 'configure terminal', 'no egp neighbor ' + lab.IP2)
            removed = True
            cease = p.wait(lambda e: e.get('recv', [])[:2] == [3, 3])['recv']
            assert 'Cease' in lab.neighbors(lab.R1)
            assert not lab.has_kernel(lab.R1, lab.NET2_CIDR)
            p.command(send=[3, 4, 5, (cease[3]+1) & 65535, ''])
            stable('wrong Cease-ack leaves teardown pending', lambda: 'Cease' in lab.neighbors(lab.R1), 2)
            p.wait(lambda e: e.get('recv', [])[:2] == [3, 3] and e['recv'][3] == cease[3], timeout=35)
            print('PASS Cease retransmits with the same sequence after P3', flush=True)
            p.command(send=[3, 4, 5, cease[3], ''])
            lab.wait('Cease-ack releases deleted neighbor', lambda: lab.IP2 not in lab.neighbors(lab.R1))
            print('PASS matching Cease-ack releases resources', flush=True)
    finally:
        if removed:
            # A second Stop forces Idle if a failed assertion left Cease pending.
            lab.vty(lab.R1, 'egpd', 'configure terminal', 'no egp neighbor ' + lab.IP2)
            lab.vty(lab.R1, 'egpd', 'configure terminal',
                    'egp neighbor %s local-address %s remote-as %s' % (lab.IP2, lab.IP1, lab.AS2))
        else:
            lab.vty(lab.R1, 'egpd', 'clear ip egp neighbor ' + lab.IP2)
        lab.wait('control state recovery', lambda: lab.both_up() and lab.both_routes(), timeout=70)


def omission_aging():
    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            def update(routes):
                p.command(plan={'hello': True, 'updates': False, 'routes': routes})
                p.saved.clear()
                poll = p.wait(lambda e: e.get('recv', [])[:2] == [2, 0])['recv'][3]
                p.command(update=[poll, 1])
                time.sleep(.3)
            def metric():
                return (lab.egp_route(lab.R1, lab.NET2_CIDR) or {}).get('metric')
            update([[lab.NET2, 9]])
            assert metric() == 9
            update([])
            assert metric() == 9 and lab.has_kernel(lab.R1, lab.NET2_CIDR)
            update([])
            assert metric() == 9 and lab.has_kernel(lab.R1, lab.NET2_CIDR)
            print('PASS first two omissions retain the route', flush=True)
            update([[lab.NET2, 7]])
            assert metric() == 7
            update([])
            update([])
            assert metric() == 7
            print('PASS reappearance resets omission history', flush=True)
            update([])
            lab.wait('third omission removes route', lambda: metric() is None and not lab.has_kernel(lab.R1, lab.NET2_CIDR), timeout=1)
            print('PASS third consecutive omission withdraws from RIB and kernel', flush=True)
            update([[lab.NET2, 0]])
            assert metric() == 0
            update([[lab.NET2, 255]])
            assert metric() is None and not lab.has_kernel(lab.R1, lab.NET2_CIDR)
            print('PASS explicit 255 still withdraws on the first Update', flush=True)
    finally:
        lab.wait('aging recovery', lambda: lab.both_up() and lab.both_routes(), timeout=60)


def unsolicited_updates():
    extras = ['198.51.100.0', '192.0.3.0', '198.51.101.0', '192.0.4.0']
    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': True, 'updates': False, 'routes': [[lab.NET2, 9]]})
            p.saved.clear()
            # Negotiate a ten-second Poll window while retaining one-second Hello.
            p.command(send=[3, 0, 2, 900, '0001000a'])
            p.wait(lambda e: e.get('recv', [])[:2] == [3, 1] and e['recv'][3] == 900)
            p.saved.clear()  # discard Polls queued before the new acquisition
            poll = p.wait(lambda e: e.get('recv', [])[:2] == [2, 0], timeout=8)['recv'][3]
            def metric():
                return (lab.egp_route(lab.R1, lab.NET2_CIDR) or {}).get('metric')
            p.command(update=[(poll+1) & 65535, 129])
            time.sleep(.3)
            assert metric() is None
            print('PASS unsolicited wrong sequence rejected', flush=True)
            p.command(update=[poll, 129])
            lab.wait('unsolicited accepted', lambda: metric() == 9, timeout=2)
            p.command(plan={'hello': True, 'updates': False, 'routes': [[lab.NET2, 7]]})
            p.command(update=[poll, 129])
            stable('second unsolicited Update in one Poll window rejected', lambda: metric() == 9, 1)
            p.command(update=[poll, 1])
            lab.wait('ordinary reply remains pending after unsolicited', lambda: metric() == 7, timeout=2)
            print('PASS unsolicited does not consume the solicited response', flush=True)
            new_poll = p.wait(lambda e: e.get('recv', [])[:2] == [2, 0], timeout=12)['recv'][3]
            p.command(plan={'hello': True, 'updates': False, 'routes': [[lab.NET2, 5]]})
            p.command(update=[new_poll, 129])
            lab.wait('new Poll grants receive credit', lambda: metric() == 5, timeout=2)
            print('PASS new Poll renews unsolicited receive budget', flush=True)

            shared = bytes(int(x) for x in lab.IP1.split('.'))[:3] + b'\0'
            def poll_command(seq, reply=True):
                p.command(send=[2, 0, 1, seq, (b'\0\0'+shared).hex()])
                match = lambda e: e.get('recv', [])[:2] == [1, 0] and e['recv'][3] == seq
                if reply:
                    p.wait(lambda e: match(e) and e['recv'][2] == 1)
                    return
                try:
                    p.wait(match, timeout=2)
                except TimeoutError:
                    return
                raise AssertionError('duplicate Poll exceeded the extra Update budget')
            def changed(net):
                lab.vty(lab.R1, 'egpd', 'configure terminal', 'egp network '+net)
            def no_unsolicited(seq):
                try:
                    p.wait(lambda e: e.get('recv', [])[:2] == [1, 0]
                           and e['recv'][2] & 128 and e['recv'][3] == seq, timeout=2)
                except TimeoutError:
                    return
                raise AssertionError('extra unsolicited Update exceeded transmit budget')
            poll_command(1000)
            poll_command(1000)
            poll_command(1000, reply=False)
            changed(extras[0])
            no_unsolicited(1000)
            print('PASS duplicate Poll reply consumes the unsolicited transmit budget', flush=True)
            poll_command(1001)
            changed(extras[1])
            p.wait(lambda e: e.get('recv', []) == [1, 0, 129, 1001])
            print('PASS network change emits unsolicited Update using last command sequence', flush=True)
            poll_command(1001, reply=False)
            changed(extras[2])
            no_unsolicited(1001)
            print('PASS unsolicited Update blocks extra duplicate Poll replies', flush=True)
            poll_command(1002)
            changed(extras[3])
            p.wait(lambda e: e.get('recv', []) == [1, 0, 129, 1002])
            print('PASS new Poll renews unsolicited transmit budget', flush=True)
    finally:
        for net in extras:
            lab.vty(lab.R1, 'egpd', 'configure terminal', 'no egp network '+net)
        # Restore the configured 1/1 negotiation after the temporary 1/10 peer.
        lab.vty(lab.R1, 'egpd', 'clear ip egp neighbor '+lab.IP2)
        lab.wait('unsolicited recovery', lambda: lab.both_up() and lab.both_routes(), timeout=70)


def timer_negotiation():
    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': True, 'updates': True})
            p.saved.clear()
            p.command(send=[3, 0, 2, 2000, '00030001'])
            p.wait(lambda e: e.get('recv', [])[:2] == [3, 1] and e['recv'][3] == 2000)
            p.wait(lambda e: e.get('recv', [])[:2] == [2, 0], timeout=15)
            assert 'Up' in lab.neighbors(lab.R1)
            print('PASS independent Hello=3/Poll=1 minima establish reachability', flush=True)
    finally:
        lab.vty(lab.R1, 'egpd', 'clear ip egp neighbor '+lab.IP2)
        lab.wait('timer negotiation recovery', lambda: lab.both_up() and lab.both_routes(), timeout=70)


def error_messages():
    """RFC 904 4.5 / A.5: a bad length is reason 1, a bad data field is reason 2,
    a Poll for an unknown net is reason 3, a Hello that arrives too soon is
    reason 4, and an Error is never answered with another Error."""
    lab.wait('initial error routes', lambda: lab.both_up() and lab.both_routes())
    shared = lab.IP1.rsplit('.', 1)[0] + '.0'
    shared_hex = ''.join('%02x' % int(o) for o in shared.split('.'))
    other = lab.IP1.rsplit('.', 1)[0].rsplit('.', 1)[0] + '.141.0'
    other_hex = ''.join('%02x' % int(o) for o in other.split('.'))
    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': True, 'updates': False})
            # 13-octet Request (RFC 904 A.1 wants 14): bad length -> reason 1.
            p.command(send=[3, 0, 0, 900, '001e00'])
            ev = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=5)
            assert ev['body'][:4] == '0001', ev
            print('PASS Error(reason 1) for a truncated Request', flush=True)

            # Same length, zero Hello interval: bad data field -> reason 2.
            p.command(send=[3, 0, 0, 901, '00000078'])
            ev = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=5)
            assert ev['body'][:4] == '0002', ev
            print('PASS Error(reason 2) for a nonsense Request interval', flush=True)

            # Round 2 of the review: illegal Status is still a header problem.
            p.command(send=[3, 0, 6, 902, '001e0078'])
            ev = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=5)
            assert ev['body'][:4] == '0001', ev
            print('PASS Error(reason 1) for an illegal Request Status', flush=True)

            # Poll for a net this gateway does not serve -> reason 3.
            p.command(send=[2, 0, 1, 903, '0000' + other_hex])
            ev = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=5)
            assert ev['body'][:4] == '0003', ev
            print('PASS Error(reason 3) for a Poll about an unknown net', flush=True)

            # Two Hellos inside half the minimum interval -> reason 4.
            p.command(send=[5, 0, 1, 904, ''])
            p.command(send=[5, 0, 1, 905, ''])
            ev = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=5)
            assert ev['body'][:4] == '0004', ev
            assert len(ev['body']) == 28, 'Error body must be reason + 12 header octets'
            print('PASS Error(reason 4) for excessive polling rate', flush=True)

            # Malformed Update body (counts that cannot be parsed) -> reason 2,
            # both solicited and with the legal unsolicited bit set.
            p.command(send=[1, 0, 1, 906, '0101' + shared_hex])
            ev = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=5)
            assert ev['body'][:4] == '0002', ev
            p.command(send=[1, 0, 129, 907, '0101' + shared_hex])
            ev = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=5)
            assert ev['body'][:4] == '0002', ev
            print('PASS Error(reason 2) for a malformed Update', flush=True)

            # An Error message must never be answered by another Error.
            p.command(send=[8, 0, 1, 908, '0002' + '00' * 12])
            try:
                p.wait(lambda e: e.get('recv', [])[:2] == [8, 0], timeout=2)
            except TimeoutError:
                print('PASS no Error in response to an Error message', flush=True)
            else:
                raise AssertionError('egpd answered an Error with another Error')

            detail = lab.vty(lab.R1, 'egpd', 'show ip egp neighbors detail')
            assert 'errors tx/rx:' in detail, detail
            assert 'Up' in detail, detail
    finally:
        lab.vty(lab.R1, 'egpd', 'clear ip egp neighbor ' + lab.IP2)
        lab.wait('error recovery', lambda: lab.both_up() and lab.both_routes(), timeout=70)


def multiple_gateways():
    """RFC 904 A.4 / RFC 888 5,8; independently encode gateway lists."""
    shared = socket.inet_aton(lab.IP1)[:3] + b'\0'
    third = lab.IP1.rsplit('.', 1)[0] + '.3'
    own_net, indirect_net = '172.18.0.0/16', '172.19.0.0/16'

    def state():
        return json.loads(lab.vty(lab.R1, 'egpd', 'show ip egp neighbors json'))['peers'][0]

    def installed(prefix, gateway):
        return lab.egp_route(lab.R1, prefix) and lab.has_kernel(lab.R1, prefix, gw=gateway)

    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': True, 'updates': False})

            def update(blocks, invalid=False):
                # blocks = (gateway, exterior, [(network, distance), ...]).
                blocks = sorted(blocks, key=lambda b: b[1])
                body = bytes([sum(not b[1] for b in blocks), sum(b[1] for b in blocks)]) + shared
                for gateway, exterior, routes in blocks:
                    body += socket.inet_aton(gateway)[3:] + bytes([len(routes)])
                    for net, distance in routes:
                        ip = socket.inet_aton(net)
                        n = 1 if ip[0] < 128 else 2 if ip[0] < 192 else 3
                        body += bytes([distance, 1]) + ip[:n]
                p.saved.clear()
                while not p.events.empty():
                    p.events.get_nowait()
                poll = p.wait(lambda e: e.get('recv', [])[:2] == [2, 0])['recv'][3]
                before = state()
                p.command(send=[1, 0, 1, poll, body.hex()])
                if invalid:
                    error = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0]
                                   and e['recv'][3] == poll)
                    assert error['body'][:4] == '0002', error
                    assert state()['prefixes'] == before['prefixes']
                else:
                    time.sleep(.2)

            blocks = [(lab.IP2, False, [('172.18.0.0', 99)]),
                      (third, True, [('172.19.0.0', 1), ('172.18.0.0', 1)])]
            update(blocks)
            assert installed(own_net, lab.IP2) and installed(indirect_net, third)
            candidates = state()['prefixes']
            assert any(r['gateway'] == third and r['exterior'] for r in candidates)
            assert (lab.egp_route(lab.R1, own_net) or {})['metric'] == 99
            print('PASS mixed interior/exterior gateways installed; distances across ASes not compared', flush=True)

            for invalid in (lab.IP1, lab.IP1.rsplit('.', 1)[0] + '.0',
                            lab.IP1.rsplit('.', 1)[0] + '.255'):
                update([(lab.IP2, False, [('172.20.0.0', 7)]),
                        (invalid, True, [('172.21.0.0', 7)])], invalid=True)
                assert not lab.has_kernel(lab.R1, '172.20.0.0/16')
            print('PASS local/network/broadcast next hops reject the whole Update without aging', flush=True)

            update([(lab.IP2, False, [('172.18.0.0', 255)]),
                    (third, True, [('172.19.0.0', 1), ('172.18.0.0', 1)])])
            assert installed(own_net, third) and installed(indirect_net, third)
            print('PASS one gateway withdrawal selects the remaining candidate in RIB and kernel', flush=True)
            # Each third-party candidate has independent omission history.
            update([])
            assert installed(own_net, third) and installed(indirect_net, third)
            update([])
            assert installed(own_net, third) and installed(indirect_net, third)
            update([])
            assert not lab.has_kernel(lab.R1, own_net) and not lab.has_kernel(lab.R1, indirect_net)
            print('PASS third-party candidates age out on the third accepted omission', flush=True)
    finally:
        lab.wait('multi-gateway recovery', lambda: lab.both_up() and lab.both_routes(), timeout=70)


def local_gateways():
    """Reject every default-VRF local IPv4 before aging or receive credit."""
    aliases = [(lab.IP1.rsplit('.', 1)[0] + '.4', 'lo', '/32'),
               (lab.IP1.rsplit('.', 1)[0] + '.5', 'eth0', '/24')]
    shared = socket.inet_aton(lab.IP1)[:3] + b'\0'
    target = '172.18.0.0/16'
    added = []

    def state():
        return json.loads(lab.vty(lab.R1, 'egpd', 'show ip egp neighbors json'))['peers'][0]

    def installed(gateway, metric):
        return ((lab.egp_route(lab.R1, target) or {}).get('metric') == metric
                and lab.has_kernel(lab.R1, target, gw=gateway))

    try:
        # Add addresses after egpd starts: the address view must be live.
        for address, interface, mask in aliases:
            lab.rsh(lab.R1, 'ip', 'addr', 'add', address + mask, 'dev', interface)
            added.append((address, interface, mask))
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': True, 'updates': False})
            p.command(send=[3, 0, 2, 910, '0001000a'])
            p.wait(lambda e: e.get('recv', [])[:2] == [3, 1] and e['recv'][3] == 910)

            def poll():
                p.saved.clear()
                while not p.events.empty():
                    p.events.get_nowait()
                return p.wait(lambda e: e.get('recv', [])[:2] == [2, 0], timeout=15)['recv'][3]

            def send(seq, status, blocks):
                body = bytes([len(blocks), 0]) + shared
                for gateway, routes in blocks:
                    body += socket.inet_aton(gateway)[3:] + bytes([len(routes)])
                    for net, distance in routes:
                        ip = socket.inet_aton(net)
                        n = 1 if ip[0] < 128 else 2 if ip[0] < 192 else 3
                        body += bytes([distance, 1]) + ip[:n]
                p.command(send=[1, 0, status, seq, body.hex()])

            send(poll(), 1, [(lab.IP2, [(lab.NET2, 9)])])
            lab.wait('local-gateway baseline', lambda: (lab.egp_route(lab.R1, lab.NET2_CIDR) or {}).get('metric') == 9)
            for address, interface, mask in aliases:
                # A nonzero omission counter makes accidental aging visible.
                send(poll(), 1, [])
                lab.wait('baseline omission recorded', lambda: any(r['misses'] for r in state()['prefixes']))
                seq = poll()
                before = state()['prefixes']
                invalid = [(address, [('172.18.0.0', 1)]),
                           (lab.IP2, [('172.18.0.0', 7)])]
                for status in (1, 129):
                    send(seq, status, invalid)
                    try:
                        error = p.wait(lambda e: e.get('recv', [])[:2] == [8, 0]
                                       and e['recv'][3] == seq)
                    except TimeoutError:
                        print('FAIL local gateway accepted: ' + json.dumps(state())
                              + '\nkernel=' + json.dumps(lab.kernel_routes(lab.R1)), flush=True)
                        raise
                    assert error['body'][:4] == '0002', error
                    assert state()['prefixes'] == before
                    assert not lab.has_kernel(lab.R1, target)
                    assert lab.has_kernel(lab.R1, lab.NET2_CIDR, gw=lab.IP2)
                valid = [(lab.IP2, [(lab.NET2, 9), ('172.18.0.0', 7)])]
                send(seq, 129, valid)
                lab.wait('same-sequence unsolicited credit retained', lambda: installed(lab.IP2, 7), timeout=2)
                send(seq, 1, [(lab.IP2, [(lab.NET2, 9), ('172.18.0.0', 5)])])
                lab.wait('same-sequence Poll response retained', lambda: installed(lab.IP2, 5), timeout=2)
                print('PASS ' + interface + ' local IPv4 rejected atomically; omissions and both receive credits retained', flush=True)
                # Remove the test route before the next rejection assertion.
                send(poll(), 1, [(lab.IP2, [(lab.NET2, 9), ('172.18.0.0', 255)])])
                lab.wait('test route withdrawn', lambda: not lab.has_kernel(lab.R1, target))

            address, interface, mask = aliases[1]
            lab.rsh(lab.R1, 'ip', 'addr', 'del', address + mask, 'dev', interface)
            added.remove((address, interface, mask))
            send(poll(), 1, [(lab.IP2, [(lab.NET2, 9)]),
                             (address, [('172.18.0.0', 7)])])
            lab.wait('deleted address becomes a valid third-party gateway', lambda: installed(address, 7), timeout=2)
            print('PASS address deletion refreshes the local-address view', flush=True)
    finally:
        for address, interface, mask in added:
            lab.rsh(lab.R1, 'ip', 'addr', 'del', address + mask, 'dev', interface)
        lab.vty(lab.R1, 'egpd', 'clear ip egp neighbor ' + lab.IP2)
        lab.wait('local-gateway recovery', lambda: lab.both_up() and lab.both_routes(), timeout=70)



def rate_limits():
    """Poll/Error floods are bounded; a too-frequent Request is only
    confirmed, not reset (RFC 904 P2 / A.5 reason 4)."""
    lab.wait('initial rate-limit routes', lambda: lab.both_up() and lab.both_routes())

    def counters():
        peer = json.loads(lab.vty(lab.R1, 'egpd', 'show ip egp neighbors json'))['peers'][0]
        return peer

    def collect(peer, pred, seconds=2):
        found, deadline = [], time.monotonic() + seconds
        while time.monotonic() < deadline:
            try:
                found.append(peer.wait(pred, timeout=max(.01, deadline - time.monotonic())))
            except TimeoutError:
                break
        return found

    shared = bytes(int(x) for x in lab.IP1.split('.'))[:3] + b'\0'
    try:
        with Peer(lab.R2, lab.IP2, lab.IP1, lab.AS2) as p:
            p.command(plan={'hello': True, 'updates': True, 'routes': [[lab.NET2, 9]]})
            lab.wait('rate-limit adjacency Up', lambda: 'Up' in lab.neighbors(lab.R1))
            before = counters()
            p.saved.clear()
            for seq in range(4000, 4008):
                p.command(send=[2, 0, 1, seq, (b'\0\0' + shared).hex()])
            replies = collect(p, lambda e: e.get('recv', [])[:2] == [1, 0]
                              and 4000 <= e['recv'][3] < 4008)
            assert 1 <= len(replies) <= 5, replies
            assert counters()['pollSuppressed'] > before['pollSuppressed']
            print('PASS excessive new-sequence Polls are discarded', flush=True)
            # A duplicate of an accepted Poll still earns its second reply.
            accepted = replies[-1]['recv'][3]
            p.command(send=[2, 0, 1, accepted, (b'\0\0' + shared).hex()])
            p.wait(lambda e: e.get('recv', [])[:2] == [1, 0] and e['recv'][3] == accepted)
            print('PASS duplicate Poll reply is not rate-limited', flush=True)

            before = counters()
            p.saved.clear()
            for seq in range(4200, 4212):
                p.command(send=[3, 0, 0, seq, '001e00'])
            errors = collect(p, lambda e: e.get('recv', [])[:2] == [8, 0]
                             and 4200 <= e['recv'][3] < 4212)
            assert 1 <= len(errors) <= 9, errors
            assert counters()['errorSuppressed'] > before['errorSuppressed']
            print('PASS Error generation is rate-limited', flush=True)

            before = counters()
            for seq in (4100, 4101, 4102, 4103):
                p.command(send=[3, 0, 1, seq, '00010001'])
                p.wait(lambda e: e.get('recv', [])[:2] == [3, 1] and e['recv'][3] == seq)
            assert counters()['requestSuppressed'] > before['requestSuppressed']
            print('PASS too-frequent Request is confirmed without reset', flush=True)
    finally:
        lab.wait('rate-limit recovery', lambda: lab.both_up() and lab.both_routes(), timeout=70)


def main():
    if os.environ.get('LAB_TIMERS') != '1 1':
        raise SystemExit('test-protocol requires LAB_TIMERS="1 1" in lab.env')
    reachability()
    control_states()
    omission_aging()
    multiple_gateways()
    local_gateways()
    unsolicited_updates()
    timer_negotiation()
    error_messages()
    rate_limits()
    print('PASS protocol regressions and original daemon recovery', flush=True)


if __name__ == '__main__':
    main()
