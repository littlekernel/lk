#!/usr/bin/env python3
"""Stress the server side of the minip TCP stack with a real client.

Boots pc-x86-64-test under KVM on a tap and works through a list of scenarios against the echo,
discard and chargen servers of app/inetsrv, with the TCP stack of the Linux host as the client:
many short connections, half closes, resets in mid transfer, slow readers, packet loss both ways,
connections from a port that is still in TIME_WAIT. Frames made by hand, from a second address that
the host does not answer for, cover what a well behaved client never sends: repeated SYNs, stray
resets, random flags. When a guest is done, it has to be left without connections, worker threads
or pktbufs that were not there before.

Runs without root. Every guest gets a user and network namespace of its own (unshare -Urn), with
its own tap and DHCP server in it. Needs a Linux host with /dev/kvm, unprivileged user namespaces
and the ip, tc and nft tools. The numbers printed are for spotting changes, not limits that are
checked.

  ./scripts/run-tcp-stress.py                             everything, on virtio-net
  ./scripts/run-tcp-stress.py --nic e1000e --nic e1000    other network cards
  ./scripts/run-tcp-stress.py --only sequential --scale 20    one scenario, for longer
  ./scripts/run-tcp-stress.py --list                      what there is
"""

import argparse
import collections
import concurrent.futures
import os
import random
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
LK_ROOT = os.path.dirname(SCRIPT_DIR)
PROJECT = 'pc-x86-64-test'

# the host's end of the tap, the guest, and the address that frames made by hand come from
HOST, GUEST, GHOST = '10.77.0.1', '10.77.0.2', '10.77.0.66'
GUEST_MAC = bytes.fromhex('525400123456')
GHOST_MAC = bytes.fromhex('020000000066')
IF = 'tap0'

FIN, SYN, RST, PSH, ACK = 1, 2, 4, 8, 16


def sh(cmd):
    return subprocess.run(cmd, shell=True, check=True, capture_output=True, text=True).stdout


class Fail(Exception):
    pass


class Guest:
    """The guest and its console."""

    def __init__(self, args, nic):
        self.buf = b''
        self.cond = threading.Condition()
        self.log = open(args.log, 'wb')
        cmd = ['qemu-system-x86_64', '-accel', 'kvm', '-cpu', 'host', '-m', '512',
               '-smp', str(args.smp), '-machine', 'q35',
               '-device', 'isa-debug-exit,iobase=0xf4,iosize=0x04', '-kernel', args.elf,
               '-fw_cfg', 'name=etc/sercon-port,string=0', '-nographic',
               '-netdev', f'tap,id=n0,ifname={IF},script=no,downscript=no',
               '-device', f'{nic},netdev=n0,mac={GUEST_MAC.hex(":")}']
        self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        while data := os.read(self.proc.stdout.fileno(), 65536):
            self.log.write(data)
            self.log.flush()
            with self.cond:
                self.buf += data
                self.cond.notify_all()

    def command(self, line):
        """Type a line; returns where in the output its results start."""
        with self.cond:
            mark = len(self.buf)
        self.proc.stdin.write(line.encode() + b'\n')
        self.proc.stdin.flush()
        return mark

    def wait(self, pattern, since, timeout):
        end = time.time() + timeout
        with self.cond:
            while not (m := re.search(pattern, self.buf[since:])):
                left = end - time.time()
                if left <= 0:
                    return None
                self.cond.wait(left)
            return m

    def ask(self, line):
        """Type a line; returns what it printed."""
        mark = self.command(line)
        # up to the next prompt, unless another thread printed something in the middle of that
        self.wait(rb'\n\] ', mark, 2)
        with self.cond:
            return self.buf[mark:].decode(errors='replace')

    def dead(self):
        with self.cond:
            m = re.search(rb'(panic|ASSERT|unhandled|exception)[^\n]*', self.buf)
        if m:
            return m.group(0).decode(errors='replace')
        return 'qemu exited' if self.proc.poll() is not None else None

    def usage(self):
        """What connections use: (sockets by state, worker threads, pktbufs)."""
        states = re.findall(r'state \d+ \((\w+)\)', self.ask('tcp sockets'))
        workers = len(re.findall(r'(?:echo|discard|chargen)_worker', self.ask('threads')))
        m = re.search(r'pool: (\d+)/(\d+) buffers free', self.ask('pktbuf'))
        return collections.Counter(states), workers, int(m[2]) - int(m[1]) if m else None


def dhcp_server():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, IF.encode())
    s.bind(('255.255.255.255', 67))     # a client without an address can only broadcast
    host, guest = socket.inet_aton(HOST), socket.inet_aton(GUEST)
    while True:
        d, _ = s.recvfrom(2048)
        i, op = 240, 0
        while i + 2 < len(d) and d[i] != 255:
            if d[i] == 53:
                op = d[i + 2]
            i += 2 + d[i + 1] if d[i] else 1
        s.sendto(bytes([2, 1, 6, 0]) + d[4:8] + bytes(8) + guest + host + bytes(4) + d[28:44] +
                 bytes(192) + bytes.fromhex('63825363') +
                 bytes([53, 1, 2 if op == 1 else 5, 54, 4]) + host +
                 bytes([1, 4, 255, 255, 255, 0, 3, 4]) + host + b'\xff',
                 ('255.255.255.255', 68))


def checksum(b):
    if len(b) & 1:
        b += b'\0'
    total = sum(struct.unpack(f'!{len(b) // 2}H', b))
    while total >> 16:
        total = (total & 0xffff) + (total >> 16)
    return ~total & 0xffff


Segment = collections.namedtuple('Segment', 'sport dport flags seq ack win len')


class Raw:
    """Sends frames made by hand, and collects what the guest sends to GHOST."""

    def __init__(self):
        self.sock = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
        self.sock.bind((IF, 0))
        self.host_mac = self.sock.getsockname()[4]
        self.queue = []
        self.cond = threading.Condition()
        threading.Thread(target=self._receive, daemon=True).start()

    def _receive(self):
        ghost = socket.inet_aton(GHOST)
        while True:
            try:
                f = self.sock.recv(65536)
            except OSError:
                continue
            if f[6:12] != GUEST_MAC:
                continue
            if f[12:14] == b'\x08\x06' and f[20:22] == b'\0\1' and f[38:42] == ghost:
                self.sock.send(f[6:12] + GHOST_MAC + f[12:20] + b'\0\2' + GHOST_MAC + ghost +
                               f[22:32])
            elif f[12:14] == b'\x08\x00' and f[23] == 6 and f[30:34] == ghost:
                sport, dport, seq, ack, flags, win = struct.unpack('!HHIIHH', f[34:50])
                length = struct.unpack('!H', f[16:18])[0] - 20 - (flags >> 12) * 4
                with self.cond:
                    self.queue.append(Segment(sport, dport, flags & 0x3f, seq, ack, win, length))
                    self.cond.notify_all()

    def send(self, sport, dport, flags, seq, ack=0, data=b'', as_host=False, win=8192):
        src = socket.inet_aton(HOST if as_host else GHOST)
        dst = socket.inet_aton(GUEST)
        tcp = struct.pack('!HHIIHHHH', sport, dport, seq & 0xffffffff, ack & 0xffffffff,
                          5 << 12 | flags, win, 0, 0) + data
        cksum = checksum(src + dst + struct.pack('!BBH', 0, 6, len(tcp)) + tcp)
        tcp = tcp[:16] + struct.pack('!H', cksum) + tcp[18:]
        ip = struct.pack('!BBHHHBBH', 0x45, 0, 20 + len(tcp), 0, 0x4000, 64, 6, 0) + src + dst
        ip = ip[:10] + struct.pack('!H', checksum(ip)) + ip[12:]
        mac = self.host_mac if as_host else GHOST_MAC
        self.sock.send(GUEST_MAC + mac + b'\x08\x00' + ip + tcp)

    def expect(self, sport, dport, flags, timeout=2.0):
        """The next segment from dport of the guest to our sport that has just these flags."""
        end = time.time() + timeout
        with self.cond:
            while True:
                for i, s in enumerate(self.queue):
                    if (s.sport, s.dport, s.flags) == (dport, sport, flags):
                        del self.queue[:i + 1]
                        return s
                left = end - time.time()
                if left <= 0:
                    return None
                self.cond.wait(left)

    def drain(self):
        with self.cond:
            queue, self.queue = self.queue, []
        return queue


def connect(port, timeout=10, sport=None):
    s = socket.socket()
    s.settimeout(timeout)
    try:
        if sport:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            s.bind((HOST, sport))
        s.connect((GUEST, port))
    except BaseException:
        s.close()
        raise
    return s


def timed_connect(times, port, timeout=30):
    start = time.time()
    s = connect(port, timeout)
    times.append(time.time() - start)
    return s


def echo(s, data):
    """Send data and read it back at the same time, so that neither window blocks the other."""
    errors = []

    def send():
        try:
            s.sendall(data)
        except OSError as e:
            errors.append(e)
    t = threading.Thread(target=send)
    t.start()
    got = bytearray()
    try:
        while len(got) < len(data):
            d = s.recv(65536)
            if not d:
                raise Fail(f'eof after {len(got)} of {len(data)} bytes')
            got += d
    finally:
        t.join(20)
    if errors:
        raise Fail(f'send: {errors[0]}')
    if got != data:
        raise Fail('the echoed data differs')


def in_parallel(count, fn):
    errors = []

    def run(i):
        try:
            fn(i)
        except Exception as e:  # whatever it is, a client that stopped is no pass
            errors.append(f'{type(e).__name__}: {e}')
    threads = [threading.Thread(target=run, args=(i,)) for i in range(count)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    if errors:
        kinds = collections.Counter(errors).most_common(4)
        raise Fail('; '.join(f'{n}x {what}' for what, n in kinds))


def connect_times(times):
    times.sort()
    slow = sum(t > 0.9 for t in times)
    return (f'{len(times)} connects, median {times[len(times) // 2] * 1e3:.1f} ms, '
            f'max {times[-1] * 1e3:.0f} ms, {slow} had to repeat the SYN')


# --- scenarios: each takes the context (guest, raw, scale) and may return something to print ---

def refused(c):
    """a closed port refuses at once"""
    worst = 0
    for i in range(20):
        start = time.time()
        try:
            connect(4000 + i, 5).close()
        except ConnectionRefusedError:
            worst = max(worst, time.time() - start)
        else:
            raise Fail('connected to a closed port')
    if worst > 0.5:
        raise Fail(f'took {worst:.1f} s')
    return f'slowest {worst * 1e3:.1f} ms'


def sequential(c):
    """connect, echo, close, one connection at a time"""
    times = []
    for _ in range(300 * c.scale):
        s = timed_connect(times, 7)
        echo(s, os.urandom(random.choice([1, 100, 1460, 5000])))
        s.close()
    return connect_times(times)


def open_close(c):
    """connect and close with nothing in between, on every server"""
    times = []
    for port in (7, 19, 9):
        for _ in range(25 * c.scale):
            timed_connect(times, port).close()
    return connect_times(times)


def concurrent_clients(c):
    """16 clients at once, up to 60KB each time"""
    times = []

    def client(i):
        for _ in range(12 * c.scale):
            s = timed_connect(times, 7)
            echo(s, os.urandom(random.randrange(1, 60000)))
            s.close()
    in_parallel(16, client)
    return connect_times(times)


def half_close(c):
    """shut down our side right after sending; the whole echo and the eof still have to come"""
    def client(i):
        for _ in range(10 * c.scale):
            s = connect(7, 30)
            data = os.urandom(random.randrange(1, 6000))
            s.sendall(data)
            s.shutdown(socket.SHUT_WR)
            got = b''
            while d := s.recv(65536):
                got += d
            s.close()
            if got != data:
                raise Fail(f'{len(got)} of {len(data)} bytes came back')
    in_parallel(4, client)


def resets(c):
    """reset connections with data in flight both ways"""
    def client(i):
        for _ in range(25 * c.scale):
            s = connect(random.choice([7, 9, 19]), 30)
            s.sendall(os.urandom(random.randrange(0, 5000)))
            time.sleep(random.random() * .005)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
            s.close()
    in_parallel(8, client)


def chargen(c):
    """read some of an endless stream, then close with the rest of it unread"""
    size = 4000000 * c.scale

    def client(i):
        s = connect(19, 30)
        got = 0
        while got < size:
            d = s.recv(65536)
            if not d:
                raise Fail(f'eof after {got} bytes')
            got += len(d)
        s.close()
    start = time.time()
    in_parallel(4, client)
    return f'{4 * size / 1e6 / (time.time() - start):.0f} MB/s over 4 connections'


def discard(c):
    """a long transfer into the guest"""
    data = os.urandom(1000000)
    start = time.time()
    s = connect(9, 30)
    for _ in range(8 * c.scale):
        s.sendall(data)
    s.shutdown(socket.SHUT_WR)
    if s.recv(1):
        raise Fail('discard sent data')
    s.close()
    return f'{8 * c.scale / (time.time() - start):.0f} MB/s'


def slow_reader(c):
    """clients that read slower than the guest sends, so that its window closes"""
    def client(i):
        s = connect(7, 40)
        data = os.urandom(40000 * c.scale)
        t = threading.Thread(target=s.sendall, args=(data,))
        t.start()
        got = b''
        try:
            while len(got) < len(data):
                time.sleep(.02)
                d = s.recv(1500)
                if not d:
                    raise Fail(f'eof after {len(got)} of {len(data)} bytes')
                got += d
        finally:
            t.join(20)
            s.close()
        if got != data:
            raise Fail('the echoed data differs')
    in_parallel(6, client)


def lossy_clients(c):
    def client(i):
        for _ in range(4 * c.scale):
            s = connect(7, 60)
            echo(s, os.urandom(30000))
            s.close()
    in_parallel(6, client)


def window_update_lost(c):
    """the window of a client closes, and the segment that opens it again gets lost"""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8192)
    s.settimeout(20)
    s.connect((GUEST, 19))
    waits = []
    for _ in range(3 * c.scale):
        time.sleep(.5)      # the window fills up
        sh(f'tc qdisc add dev {IF} root netem loss 100%')
        try:
            s.setblocking(False)
            try:
                while s.recv(65536):
                    pass
            except BlockingIOError:
                pass
            time.sleep(.1)
        finally:
            sh(f'tc qdisc del dev {IF} root')
        s.settimeout(20)
        start = time.time()
        if not s.recv(1):
            raise Fail('eof')
        waits.append(f'{time.time() - start:.1f}')
    s.close()
    return f'went on after {" ".join(waits)} s'


def closed_window(c):
    """the guest closes a connection whose client has stopped reading; no data may be lost"""
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    s.settimeout(30)
    s.connect((GUEST, 7))
    data = os.urandom(12000)
    s.sendall(data)
    s.shutdown(socket.SHUT_WR)
    time.sleep(16)          # longer than it takes to give up on a peer that is gone
    got = b''
    while d := s.recv(65536):
        got += d
    s.close()
    if got != data:
        raise Fail(f'{len(got)} of {len(data)} bytes came back')


def no_room(c):
    """a peer played by hand answers, but has no room, for the rest of the data or for a FIN"""
    data = bytes(3000)
    ports = {'data': 26000, 'fin': 26001}
    acked, sent = {}, {}
    for port in ports.values():
        seq = random.getrandbits(32)
        c.raw.send(port, 7, SYN, seq)
        syn = c.raw.expect(port, 7, SYN | ACK)
        if not syn:
            raise Fail('no SYN|ACK')
        acked[port], sent[port] = syn.seq + 1, seq + 1
        c.raw.send(port, 7, ACK, sent[port], acked[port])

    # one of several segments fits, the others are in flight by then
    port = ports['data']
    c.raw.send(port, 7, ACK | PSH, sent[port], acked[port], data[:1400])
    c.raw.send(port, 7, ACK | PSH, sent[port] + 1400, acked[port], data[1400:2800])
    c.raw.send(port, 7, ACK | PSH, sent[port] + 2800, acked[port], data[2800:])
    sent[port] += len(data)
    end = acked[port] + len(data)
    first = c.raw.expect(port, 7, ACK | PSH)
    if not first:
        raise Fail('no echo')
    acked[port] += first.len

    # our FIN has the guest close its side as well
    port = ports['fin']
    c.raw.send(port, 7, FIN | ACK, sent[port], acked[port], win=0)
    sent[port] += 1

    # longer than it takes to give up on a peer that is gone
    until = time.time() + 15
    while time.time() < until:
        for s in c.raw.drain():
            if s.flags & RST:
                raise Fail(f'reset on port {s.dport}')
            if s.dport in acked:
                c.raw.send(s.dport, 7, ACK, sent[s.dport], acked[s.dport], win=0)
        time.sleep(.01)

    for port in ports.values():
        c.raw.send(port, 7, ACK, sent[port], acked[port])
    until = time.time() + 5
    fin = False
    while (missing := end - acked[ports['data']]) or not fin:
        if time.time() > until:
            raise Fail(f'{missing} bytes missing, FIN {"" if fin else "not "}seen')
        for s in c.raw.drain():
            if s.flags & RST:
                raise Fail(f'reset on port {s.dport}')
            if s.dport == ports['fin']:
                fin = fin or bool(s.flags & FIN)
            else:
                # a segment that is sent again can start with something that was acked
                known = (acked[s.dport] - s.seq) & 0xffffffff
                if known < s.len:
                    acked[s.dport] += s.len - known
                    c.raw.send(s.dport, 7, ACK, sent[s.dport], acked[s.dport])
        time.sleep(.01)
    for port in ports.values():
        c.raw.send(port, 7, RST, sent[port])


def keepalive(c):
    """an idle client that checks on the guest, and gives up if it does not answer"""
    s = connect(7)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPIDLE, 1)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPINTVL, 1)
    s.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPCNT, 2)
    time.sleep(6)
    echo(s, b'still there')
    s.close()


def loss_to_guest(c):
    """2% loss, delay and reordering on the way to the guest"""
    sh(f'tc qdisc add dev {IF} root netem delay 3ms 2ms loss 2% reorder 10%')
    try:
        lossy_clients(c)
    finally:
        sh(f'tc qdisc del dev {IF} root')


def loss_from_guest(c):
    """3% loss of everything that the guest sends"""
    sh('nft add table netdev t')
    try:
        sh(f'nft "add chain netdev t in {{ type filter hook ingress device {IF} priority 0; }}"')
        sh('nft add rule netdev t in ip protocol tcp numgen random mod 100 lt 3 counter drop')
        lossy_clients(c)
        dropped = re.search(r'packets (\d+)', sh('nft list table netdev t'))[1]
    finally:
        sh('nft delete table netdev t')
    return f'{dropped} segments lost'


def slow_handshake(c):
    """a way to the guest so slow that clients repeat a SYN it has already answered"""
    sh(f'tc qdisc add dev {IF} root netem delay 1200ms')
    try:
        def client(i):
            time.sleep(i * .15)
            s = connect(7, 20)
            echo(s, b'hello')
            s.close()
        in_parallel(6, client)
    finally:
        sh(f'tc qdisc del dev {IF} root')


def time_wait_reuse(c):
    """the guest closes first and stays in TIME_WAIT; the client returns from the same port"""
    times = []
    for i in range(6):
        mark = c.guest.command('tcp listenclose 5555')
        if not c.guest.wait(rb'tcp_open_listen returns 0', mark, 5):
            raise Fail('the guest does not listen')
        start = time.time()
        try:
            s = connect(5555, 12, sport=45555)
        except OSError as e:
            raise Fail(f'connection {i + 1}: {e}') from e
        times.append(f'{time.time() - start:.2f}')
        if s.recv(1):
            raise Fail('unexpected data')
        s.close()
        if not c.guest.wait(rb'tcp_close returns 0\s+tcp_close returns 0', mark, 5):
            raise Fail('the guest did not close')
    return f'connected after {" ".join(times)} s'


def forged_resets(c):
    """resets with random sequences, aimed at a live connection"""
    s = connect(7, 30)
    sport = s.getsockname()[1]
    for _ in range(40 * c.scale):
        for _ in range(25):
            c.raw.send(sport, 7, RST, random.getrandbits(32), as_host=True)
        echo(s, os.urandom(2000))
    s.close()


def raw_handshakes(c):
    """a peer played by hand: repeated SYNs, resets in and out of the window, both ways to end"""
    for i in range(50 * c.scale):
        port = 25000 + i % 20000
        seq = random.getrandbits(32)
        c.raw.send(port, 7, SYN, seq)
        first = c.raw.expect(port, 7, SYN | ACK)
        if not first:
            raise Fail(f'{i}: no SYN|ACK')
        c.raw.send(port, 7, SYN, seq)
        again = c.raw.expect(port, 7, SYN | ACK, .5)
        if not again or (again.seq, again.ack) != (first.seq, first.ack):
            raise Fail(f'{i}: a repeated SYN got {again or c.raw.drain()}')

        iss = first.seq
        c.raw.send(port, 7, ACK, seq + 1, iss + 1)
        c.raw.send(port, 7, RST, seq)           # before the window
        c.raw.send(port, 7, ACK | PSH, seq + 1, iss + 1, b'ping')
        reply = c.raw.expect(port, 7, ACK | PSH)
        if not reply or reply.len != 4:
            raise Fail(f'{i}: no echo, but {reply}')
        c.raw.send(port, 7, RST, seq + 6)       # in the window, but not the next sequence
        if not c.raw.expect(port, 7, ACK, .5):
            raise Fail(f'{i}: no ack for a reset inside of the window')

        if i & 1:
            c.raw.send(port, 7, RST, seq + 5)
        else:
            c.raw.send(port, 7, FIN | ACK, seq + 5, iss + 5)
            if not c.raw.expect(port, 7, FIN | ACK):
                raise Fail(f'{i}: no FIN')
            c.raw.send(port, 7, ACK, seq + 6, iss + 6)
        c.raw.send(port, 7, ACK, seq + 6, 12345)
        rst = c.raw.expect(port, 7, RST)
        if not rst or rst.seq != 12345:
            raise Fail(f'{i}: the connection outlived its end, {rst}')


def odd_segments(c):
    """random flags, sequences and sizes, at open and closed ports"""
    rng = random.Random(1)
    for i in range(5000 * c.scale):
        c.raw.send(30000 + rng.randrange(8), rng.choice([7, 9, 19, 4000]), rng.getrandbits(6),
                   rng.getrandbits(32), rng.getrandbits(32),
                   rng.randbytes(rng.choice([0, 0, 1, 500, 1400])))
        if i % 100 == 0:
            time.sleep(.01)
    c.raw.drain()
    s = connect(7, 30)
    echo(s, bytes(5000))
    s.close()


def syn_flood(c):
    """handshakes that are never finished, with real clients in between"""
    for i in range(200 * c.scale):
        c.raw.send(20000 + i % 20000, 7, SYN, random.getrandbits(32))
        if i % 20 == 0:
            s = connect(7, 30)
            echo(s, bytes(3000))
            s.close()
    answered = len({s.dport for s in c.raw.drain() if s.flags == SYN | ACK})
    return f'{answered} of {200 * c.scale} SYNs answered'


# every tuple shares a guest; the guests run side by side
GROUPS = [
    (refused, sequential, raw_handshakes), (open_close,), (concurrent_clients, half_close),
    (resets,), (chargen, discard), (slow_reader,), (loss_to_guest,), (loss_from_guest,),
    (window_update_lost, keepalive), (closed_window,), (no_room,),
    (slow_handshake, time_wait_reuse), (forged_resets,), (odd_segments,), (syn_flood,),
]
SCENARIOS = {f.__name__: f for group in GROUPS for f in group}


def check_leaks(guest, before):
    """Wait for the guest to get rid of everything that the connections used."""
    # an unanswered SYN|ACK is the slowest to go, 15 seconds
    end = time.time() + 40
    while True:
        states, workers, bufs = guest.usage()
        # TIME_WAIT lasts for a minute, and holds no buffers
        del states['TIME_WAIT']
        if states == before[0] and workers == 0 and bufs is not None and bufs <= before[2]:
            return
        if time.time() > end:
            raise Fail(f'left behind: sockets {dict(states)}, {workers} workers, {bufs} pktbufs '
                       f'in use ({before[2]} before)')
        time.sleep(1)


def run_guest(args):
    """One guest and its scenarios; runs inside of the namespace."""
    sh(f'ip link set lo up; ip tuntap add name {IF} mode tap; '
       f'ip addr add {HOST}/24 dev {IF}; ip link set {IF} up')
    threading.Thread(target=dhcp_server, daemon=True).start()
    c = argparse.Namespace(raw=Raw(), scale=args.scale, guest=Guest(args, args.nic[0]))
    ok = True

    def step(name, fn, *fnargs):
        start = time.time()
        try:
            result, note = 'PASS', fn(*fnargs) or ''
        except (Fail, OSError, subprocess.CalledProcessError) as e:
            result, note = 'FAIL', f'{type(e).__name__}: {e}'
        if dead := c.guest.dead():
            result, note = 'FAIL', f'guest died: {dead}'
        print(f'  {result} {name:19}{time.time() - start:6.1f} s  {note}', flush=True)
        return result == 'PASS'

    def boot():
        end = time.time() + 30
        while True:
            try:
                s = connect(7, 1)
                echo(s, b'up')
                s.close()
                return
            except (OSError, Fail) as e:
                if time.time() > end or c.guest.dead():
                    raise Fail('no answer from the guest') from e
                time.sleep(.2)

    try:
        if not step('boot', boot):
            return 1
        time.sleep(1)
        before = c.guest.usage()
        for name in args.only:
            ok = step(name, SCENARIOS[name], c) and ok
            if c.guest.dead():
                return 1
        ok = step('leaks', check_leaks, c.guest, before) and ok
    finally:
        c.guest.proc.kill()
        c.guest.proc.wait()
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--nic', action='append', metavar='DEVICE',
                    help='QEMU network device, default virtio-net-pci (can be given several times)')
    ap.add_argument('--only', action='append', metavar='SCENARIO', choices=SCENARIOS,
                    help='run just this scenario (can be given several times)')
    ap.add_argument('--scale', type=int, default=1, help='how much of everything to do')
    ap.add_argument('--smp', type=int, default=4, help='cpus per guest (default 4)')
    ap.add_argument('--jobs', '-j', type=int, default=max(1, min(12, (os.cpu_count() or 1) // 2)),
                    help='guests to run side by side (default half the cpus, up to 12)')
    ap.add_argument('--elf', help=f'boot this kernel instead of building {PROJECT}')
    ap.add_argument('--log-dir', help='keep the consoles of the guests here')
    ap.add_argument('--list', action='store_true', help='list the scenarios')
    ap.add_argument('--log', help=argparse.SUPPRESS)  # set for the child inside the namespace
    args = ap.parse_args()

    if args.list:
        for name, fn in SCENARIOS.items():
            print(f'{name:19} {fn.__doc__}')
        return 0
    if args.log:
        return run_guest(args)

    tools = ('unshare', 'ip', 'tc', 'nft', 'qemu-system-x86_64')
    missing = [t for t in tools if not shutil.which(t)]
    if missing:
        print(f'needs {", ".join(missing)}')
        return 1
    if not os.access('/dev/kvm', os.R_OK | os.W_OK):
        print('needs access to /dev/kvm')
        return 1
    if subprocess.run(['unshare', '-Urn', 'true']).returncode != 0:
        print('needs unprivileged user namespaces')
        return 1

    elf = args.elf
    if not elf:
        subprocess.run(['make', '-C', LK_ROOT, f'-j{os.cpu_count() or 1}', f'PROJECT={PROJECT}'],
                       check=True, stdout=subprocess.DEVNULL)
        elf = os.path.join(os.environ.get('BUILDROOT', LK_ROOT),
                           f'build-{PROJECT}{os.environ.get("BUILDDIR_SUFFIX", "")}', 'lk.elf')

    groups = [[f.__name__ for f in g if not args.only or f.__name__ in args.only] for g in GROUPS]
    groups = [g for g in groups if g]
    ok = True
    with tempfile.TemporaryDirectory(prefix='lk-tcp-stress.') as scratch:
        logs = args.log_dir or scratch
        os.makedirs(logs, exist_ok=True)

        def run_group(nic, names):
            log = os.path.join(logs, f'{nic.split(",")[0]}-{names[0]}.log')
            cmd = ['unshare', '-Urn', sys.executable, os.path.abspath(__file__), '--nic', nic,
                   '--elf', elf, '--log', log, '--smp', str(args.smp), '--scale', str(args.scale)]
            for name in names:
                cmd += ['--only', name]
            p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            return p.returncode == 0, p.stdout

        for nic in args.nic or ['virtio-net-pci']:
            print(f'=== {nic} ===', flush=True)
            with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
                runs = [pool.submit(run_group, nic, names) for names in groups]
                for run in runs:
                    passed, output = run.result()
                    ok = ok and passed
                    print(output, end='', flush=True)

    print('all passed' if ok else 'FAILED')
    return 0 if ok else 1


if __name__ == '__main__':
    status = main()
    sys.stdout.flush()
    os._exit(status)  # the receive threads never end
