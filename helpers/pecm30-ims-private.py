#!/usr/bin/env python3
"""One boot, one MM owner, one private IMS-only DMA session. No modem port access."""

import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import select
import socket
import stat
import struct
import sys
import time


SPEC = importlib.util.spec_from_file_location('pecm30_ims_netagent', Path(__file__).with_name('pecm30-ims-netagent.py'))
NET = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = NET
SPEC.loader.exec_module(NET)
require = NET.require
STATE = Path('/run/pecm30-ims-private')
SOCKET = STATE / 'manager'
NAMESPACE = 'pecm30-ims-private'
HANDLE = Path('/run/netns', NAMESPACE)
DRIVER = 'pecm30_dpmaif'
MODULE = Path(__file__).with_name('pecm30-dpmaif.ko')
MODULE_SHA = None
BUILD_IDS = {}


def digest(path):
    info = path.lstat()
    require(stat.S_ISREG(info.st_mode) and not info.st_uid and not info.st_mode & 0o022, 'unsafe artifact')
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def provider(name):
    base = Path('/sys/module', name)
    require(NET.SessionIdentity.read(base / 'initstate') == 'live', 'wrong loaded provider')
    expected = BUILD_IDS.get(name)
    if expected is not None:
        require(digest(base / 'notes/.note.gnu.build-id') == expected, 'wrong loaded provider')
    return base.lstat().st_ino


def verify_module():
    try:
        info = MODULE.lstat()
    except OSError as error:
        raise NET.InterfaceError('private DMA module is unavailable') from error
    require(stat.S_ISREG(info.st_mode) and not info.st_uid and not info.st_mode & 0o022,
            'unsafe private DMA module artifact')
    if MODULE_SHA is not None:
        require(digest(MODULE) == MODULE_SHA, 'unapproved private DMA module')


def nv_read_only():
    wanted = {'nvram', 'nvdata', 'nvcfg', 'protect1', 'protect2'}
    found = []
    for block in Path('/sys/class/block').iterdir():
        if not (block / 'partition').exists():
            continue
        for row in (block / 'uevent').read_text().splitlines():
            if row.startswith('PARTNAME=') and row[9:] in wanted:
                require((block / 'ro').read_text().strip() == '1', 'unprotected original NV block')
                found.append(row[9:])
    require(sorted(found) == sorted(wanted), 'missing or duplicate NV block')


def driver_absent():
    require(not os.path.lexists('/sys/module/' + DRIVER) and
            not any(name.startswith('ccmni') for _, name in socket.if_nameindex()), 'pre-existing data interface or driver')


class Journal:
    def __init__(self, path):
        self.stream = path.open('x', encoding='ascii')
        self.counter = 0
        directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            os.fsync(directory)
        finally:
            os.close(directory)

    def __call__(self, phase, receipt=None, up=None, **values):
        self.counter += 1
        if receipt is not None:
            values.update(netns=receipt.namespace, index=receipt.ifindex, generation=receipt.generation,
                          transport=receipt.transport, up=up)
        self.stream.write(json.dumps(dict(seq=self.counter, ns=time.monotonic_ns(), phase=phase, **values)) + '\n')
        self.stream.flush()
        os.fsync(self.stream.fileno())


class PrivateDma:
    run = staticmethod(NET.PrivateInterface.run)

    def __init__(self, identity, journal, *, prefix=False):
        self.identity = identity
        self.journal = journal
        self.link = NET.PrefixInterface() if prefix else NET.PrivateInterface()
        self.prefix = prefix
        self.parameter = identity.parameter
        self.namespace = None
        self.driver_inode = None
        self.agent = None
        self.hold_attempted = False

    def guard(self):
        self.identity.check_owner()
        require(provider('pecm30_md_loader') == self.identity.providers[1], 'loader replaced')
        require(self.parameter('pecm30_md_loader', 'ims_stop_enabled') == 'Y' and
                self.parameter('pecm30_md_loader', 'ims_stop_stage') == '0' and
                self.parameter('pecm30_md_loader', 'ims_stop_error') == '0', 'loader not ready')
        if self.namespace is not None:
            require(os.stat('/proc/self/ns/net').st_ino == self.namespace == HANDLE.stat().st_ino !=
                    self.link.original_namespace(), 'lost private namespace handle')
        if self.driver_inode is not None:
            require(provider(DRIVER) == self.driver_inode, 'driver replaced')

    def check_status(self, active, fresh=False):
        self.guard()
        require(self.parameter(DRIVER, 'ims_slaac') == ('Y' if self.prefix else 'N'), 'unexpected RA policy')
        for key, value in (('ims_only', 'Y'), ('netif', '0'), ('run', 'Y' if active else 'N'),
                           ('faulted', 'N'), ('probe', 'N'), ('probe_source', '0.0.0.0'),
                           ('tx_bytes', '0'), ('tx_packets', '0'), ('last_error', '0')):
            require(self.parameter(DRIVER, key) == value, 'unexpected DMA mode or packet transmission')
        pairs = [item.split('=') for item in self.parameter(DRIVER, 'status').split()]
        state = dict(pairs)
        require(len(state) == len(pairs) and int(state['irq']) > 0 and
                all(state[key] == str(int(active)) for key in ('run', 'touched', 'pinned', 'enabled')) and
                all(state[key] == '0' for key in ('fault', 'error', 'budget_tx')), 'DMA state not confirmed')
        if fresh:
            require(not active and all(state[key] == '0' for key in ('pit_sw', 'budget_rx', 'bat_rel', 'frag_rel')) and
                    state['bat_w'] == state['frag_w'] == '8191' and
                    int(state['md_pit_init'], 16) & 128 and not int(state['pit_hw'], 16) and
                    not int(state['ul_arb'], 16) & 0x1f1f and not int(state['ul_index'], 16) and
                    (int(state['ul_state'], 16) >> 26) & 63 == 1, 'not a fresh initialized MD/AP queue pair')

    def toggle(self, active):
        self.journal('starting' if active else 'stopping')
        self.guard()
        node = Path('/sys/module', DRIVER, 'parameters/run')
        with node.open('r+b', buffering=0) as handle:
            require(handle.write(b'1\n' if active else b'0\n') == 2, 'short DMA state write')
        self.check_status(active)
        self.journal('running' if active else 'stopped')

    def start(self):
        require(self.namespace is None and self.agent is None and not os.path.lexists(HANDLE) and
                os.stat('/proc/self/ns/net').st_ino == self.link.original_namespace(), 'not a fresh namespace')
        self.guard()
        nv_read_only()
        driver_absent()
        require(self.parameter('pecm30_md_loader', 'rpc_lhif_requests') == '0', 'stale LHIF activity')
        verify_module()
        self.journal('creating')
        self.run('ip', 'netns', 'add', NAMESPACE)
        with HANDLE.open('rb', buffering=0) as descriptor:
            self.namespace = os.fstat(descriptor.fileno()).st_ino
            os.setns(descriptor.fileno(), os.CLONE_NEWNET)
        self.guard()
        require(socket.if_nameindex() == [(1, 'lo')], 'namespace not empty')
        self.journal('loading', netns=self.namespace)
        self.run('insmod', str(MODULE), 'ims_only=1', 'netif=0', 'ims_slaac=' + str(int(self.prefix)))
        self.driver_inode = provider(DRIVER)
        self.check_status(False, fresh=True)
        self.receipt = NET.Receipt(self.identity.binding, self.namespace, socket.if_nametoindex('ccmni0'), 0, 0, True, True)
        self.link.verify(self.receipt, False)
        require(self.parameter(DRIVER, 'ims_binding') ==
                f'netns={self.namespace} ifindex={self.receipt.ifindex} run=0 ready=0 txq=0 generation=0',
                'driver not isolated before startup')
        self.toggle(True)
        authority = NET.LhifAuthority(self.identity.binding, self.identity.transaction,
                                      self.identity.manager_pid, self.identity.manager_start)
        require(authority.speech_identity == self.identity.speech_identity and
                authority.providers == self.identity.providers + (self.driver_inode,) and
                (authority.namespace, authority.ifindex, authority.baseline) == (self.namespace, self.receipt.ifindex, 0),
                'private DMA owner changed during startup')
        self.agent = NET.MappedNetAgent(authority, self.journal)
        self.agent.link = self.link
        self.link.verify(self.receipt, False)
        self.journal('ready', self.receipt)

    def hold(self):
        agent = self.agent
        require(agent and not self.hold_attempted and agent.phase == 'held' and agent.pending and
                agent.pending.owner == agent.owner and not agent.pending.up, 'not a rejected withdrawal')
        receipt = agent.owner
        self.check_status(True)
        nv_read_only()
        agent.guard()
        self.link.verify(receipt, False)
        require(self.parameter(DRIVER, 'ims_hold') == '0', 'already held')
        self.journal('holding', receipt, False)
        self.hold_attempted = True
        value = f'{receipt.generation}\n'.encode('ascii')
        with Path('/sys/module', DRIVER, 'parameters/ims_hold').open('r+b', buffering=0) as handle:
            agent.guard()
            require(handle.write(value) == len(value), 'short quarantine request')
        self.check_status(True)
        self.link.verify(receipt, False)
        require(self.parameter(DRIVER, 'ims_hold') == '1' and self.parameter(DRIVER, 'lhif_mapping') == 'N' and
                self.parameter(DRIVER, 'ims_binding') == f'netns={receipt.namespace} ifindex={receipt.ifindex} '
                f'run=1 ready=0 txq=3 generation={receipt.generation}', 'quarantine not confirmed')
        self.journal('held', receipt, False)

    def withdraw(self, channel, pending):
        agent = self.agent
        require(agent and not self.hold_attempted and agent.phase == 'sent' and agent.pending is pending and
                not pending.up, 'not a rejected interface withdrawal')
        self.check_status(True)
        nv_read_only()
        agent.reject_withdrawn(channel, pending)
        require(agent.phase == 'idle' and not agent.pending and not agent.owner, 'withdrawal not settled')
        self.link.verify(self.receipt, False)
        require(self.parameter(DRIVER, 'ims_hold') == '0', 'withdrawal left the private queue quarantined')

    def close(self):
        require(self.agent and self.agent.phase == 'idle' and not self.agent.pending and not self.agent.owner,
                'interface must be fully withdrawn before release')
        self.check_status(True)
        self.link.verify(self.receipt, False)
        self.agent.current.idle()
        self.toggle(False)
        self.link.verify(self.receipt, False)
        self.guard()
        require(NET.SessionIdentity.read(Path('/sys/module', DRIVER, 'refcnt')) == '0', 'DMA still pinned')
        self.journal('unloading')
        self.run('rmmod', DRIVER)
        driver_absent()
        require(socket.if_nameindex() == [(1, 'lo')] and self.namespace == HANDLE.stat().st_ino, 'namespace changed')
        with open('/proc/1/ns/net', 'rb', buffering=0) as descriptor:
            os.setns(descriptor.fileno(), os.CLONE_NEWNET)
        self.run('ip', 'netns', 'del', NAMESPACE)
        require(not os.path.lexists(HANDLE) and os.stat('/proc/self/ns/net').st_ino == self.link.original_namespace(),
                'namespace release unconfirmed')
        driver_absent()
        nv_read_only()
        self.identity.check_owner()
        self.journal('released')


def receive(peer):
    packet, ancillary, flags, _ = peer.recvmsg(256)
    require(packet and not flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC) and not ancillary and
            b'\x00' not in packet and b'\r' not in packet and b'\n' not in packet, 'invalid or lost MM packet')
    return packet.decode('ascii')


def reply(peer, text):
    require(peer.send(text.encode('ascii')) == len(text), 'short response to MM')


def prepare_global(peer, dma, token):
    agent = dma.agent
    require(agent.phase == 'up' and agent.owner and not agent.pending, 'no confirmed interface')
    dma.guard()
    agent.phase = 'uncertain'
    confirmation = agent.link.acquire(agent.owner, agent.guard)
    if not confirmation:
        agent.phase = 'up'
        agent.journal('prefix-absent', agent.owner, True)
        return False
    agent.pending = confirmation
    agent.phase = 'prepared'
    agent.journal('prefix-derived', agent.owner, True)
    reply(peer, 'PREFIX ' + token + ' ' + confirmation.operand)
    require(receive(peer) == 'CONFIRM ' + confirmation.token(), 'unmatched global address claim')
    dma.guard()
    return True


def wait_request(peer, dma):
    agent = dma.agent
    if agent.phase == 'up':
        owner = agent.owner

        def guard_renewal():
            require(agent.phase == 'up' and agent.owner is owner and not agent.pending,
                    'interface busy during renewal')
            dma.guard()
            agent.guard()

        while not select.select([peer], [], [], 1)[0]:
            require(agent.current.matches(agent.current.read_mapping(), 1, 3, owner.generation),
                    'mapping changed while up')
            agent.link.verify(owner, True)
            if agent.link.global_address and agent.link.renew(owner, guard_renewal):
                agent.journal('prefix-renewed', owner, True)
    return receive(peer)


def serve(peer, dma):
    require(dma.prefix is True and isinstance(dma.link, NET.PrefixInterface), 'prefix policy required')
    dma.start()
    agent = dma.agent
    require(agent.link is dma.link and isinstance(agent.link, NET.PrefixInterface), 'wrong prefix interface')
    reply(peer, 'READY-PREFIX-V1')
    continuing = False
    waiting = None
    while True:
        request = None if continuing else wait_request(peer, dma)
        if request == 'RELEASE':
            dma.close()
            reply(peer, 'RELEASED')
            return
        if request and request.startswith('POLL '):
            require(waiting and request == 'POLL ' + waiting and agent.phase == 'up' and agent.owner and
                    waiting == NET.Confirmation(agent.owner, True).token() and not agent.pending and
                    not agent.link.global_address, 'invalid late prefix probe')
            if agent.link.read_slot() == f'waiting generation={agent.owner.generation}':
                reply(peer, 'WAIT ' + waiting)
                continue
            peer.settimeout(8)
            require(prepare_global(peer, dma, waiting), 'prefix vanished during delivery')
            waiting = None
            continuing = True
            continue
        dma.guard()
        if continuing:
            continuing = False
        elif request.startswith('SELECT\t'):
            require(agent.phase == 'idle', 'not idle for new selection')
            agent.indicate(2, request.split('\t', 1)[1])
            reply(peer, 'SELECTED')
            continue
        else:
            require(request.startswith('EVENT\t'), 'unexpected MM message')
            agent.indicate(44, request.split('\t', 1)[1])
        pending = agent.pending
        token = pending.token()
        if pending.operation == 'mtu':
            agent.local_mtu(pending)
            reply(peer, 'APPLIED ' + token)
            continue
        if not pending.operation:
            waiting = None
        channel, command = agent.claim()
        require(channel == 45 and command.startswith('AT+EIF='), 'wrong confirmation type')
        reply(peer, 'CLAIM ' + token)
        peer.settimeout(8)
        terminal = receive(peer)
        if terminal == 'REJECTED ' + token:
            dma.guard()
            if not pending.up:
                dma.withdraw(channel, pending)
                reply(peer, 'WITHDRAWN ' + token)
                waiting = None
                peer.settimeout(None)
                continue
            agent.rejected(channel, pending)
            reply(peer, 'HELD ' + token)
            raise NET.InterfaceError('interface confirmation rejected; release unproved')
        require(terminal == 'OK ' + token, 'unmatched or uncertain terminal')
        dma.guard()
        agent.complete(channel, pending, 'OK')
        if pending.up and not pending.operation:
            continuing = prepare_global(peer, dma, token)
            if continuing:
                continue
            waiting = token
        reply(peer, ('WAIT ' if waiting and not pending.operation else 'DONE ') + token)
        peer.settimeout(None)


def check_manager(pid, start, plugin_sha):
    process = Path('/proc', str(pid))
    plugin = Path('/usr/lib/ModemManager/libmm-plugin-pecm30.so')
    require((process / 'stat').read_text().rpartition(')')[2].split()[19] == str(start) and
            os.readlink(process / 'exe') == '/usr/bin/ModemManager' and digest(plugin) == plugin_sha,
            'incorrect MM or plugin')
    info = plugin.stat()
    maps = [row.split(None, 5) for row in (process / 'maps').read_text().splitlines()
            if plugin.name in row]
    require(maps and any('x' in row[1] for row in maps) and all(
        len(row) == 6 and row[5] == str(plugin) and int(row[4]) == info.st_ino and
        tuple(int(part, 16) for part in row[3].split(':')) == (os.major(info.st_dev), os.minor(info.st_dev))
        for row in maps), 'MM does not own the expected plugin mapping')


def accept_session(peer, boot, pid, start, plugin_sha, journal):
    peer.settimeout(8)
    verb, binding, transaction = receive(peer).split(' ')
    require(verb == 'BEGIN-PREFIX-V1' and binding.startswith(boot + ':'), 'unexpected setup packet')
    check_manager(pid, start, plugin_sha)
    identity = NET.SessionIdentity(binding, transaction, pid, start)
    identity.check_owner()
    journal('accepted', binding=binding, transaction=transaction)
    peer.settimeout(None)
    serve(peer, PrivateDma(identity, journal, prefix=True))


def parse_options(arguments):
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument('--module', type=Path, default=MODULE)
    parser.add_argument('--module-sha256')
    parser.add_argument('--loader-build-id')
    parser.add_argument('--driver-build-id')
    options = parser.parse_args(arguments)
    require(options.module_sha256 is None or re.fullmatch('[0-9a-f]{64}', options.module_sha256),
            'invalid module SHA256')
    require(options.loader_build_id is None or re.fullmatch('[0-9a-f]{64}', options.loader_build_id),
            'invalid loader build ID')
    require(options.driver_build_id is None or re.fullmatch('[0-9a-f]{64}', options.driver_build_id),
            'invalid driver build ID')
    return options


def main():
    global MODULE, MODULE_SHA, BUILD_IDS
    require(os.geteuid() == 0 and sys.flags.isolated and sys.dont_write_bytecode and
            len(sys.argv) >= 6 and sys.argv[1] == '--serve-speech-handoff-prefix-once',
            'explicit isolated prefix session required')
    boot, pid_text, start_text, plugin_sha = sys.argv[2:6]
    options = parse_options(sys.argv[6:])
    MODULE = options.module
    MODULE_SHA = options.module_sha256
    BUILD_IDS = {}
    if options.loader_build_id is not None:
        BUILD_IDS['pecm30_md_loader'] = options.loader_build_id
    if options.driver_build_id is not None:
        BUILD_IDS[DRIVER] = options.driver_build_id
    os.umask(0o077)
    pid, start = int(pid_text), int(start_text)
    require(boot == NET.SessionIdentity.read(Path('/proc/sys/kernel/random/boot_id')) and pid > 1 and start > 0 and
            re.fullmatch('[0-9a-f]{64}', plugin_sha), 'wrong boot or process')
    check_manager(pid, start, plugin_sha)
    provider('pecm30_md_loader')
    nv_read_only()
    driver_absent()
    verify_module()
    require(not os.path.lexists(HANDLE) and
            NET.SessionIdentity.parameter('pecm30_md_loader', 'rpc_lhif_requests') == '0' and
            not any(os.path.lexists(Path('/run', 'pecm30-' + item, name))
                    for item in ('ims-notification', 'ims-control', 'apn') for name in ('lease', 'lease.next')),
            'not a clean pre-Start window')
    evidence = Path('/var/lib', 'pecm30-ims-private-' + boot)
    evidence.mkdir(mode=0o700)
    journal = Journal(evidence / 'events.jsonl')
    STATE.mkdir(mode=0o700)
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as listener:
            listener.bind(str(SOCKET))
            SOCKET.chmod(0o600)
            listener.listen(1)
            listener.settimeout(180)
            journal('listening', boot=boot, pid=pid, start=start, plugin=plugin_sha)
            peer, _ = listener.accept()
            with peer:
                credentials = peer.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize('3i'))
                require(struct.unpack('3i', credentials)[:2] == (pid, 0), 'foreign MM peer')
                accept_session(peer, boot, pid, start, plugin_sha, journal)
    except BaseException as error:
        journal('uncertain', reason=type(error).__name__)
        raise
    finally:
        journal.stream.close()


if __name__ == '__main__':
    main()
