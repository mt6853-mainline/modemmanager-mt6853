#!/usr/bin/env python3
"""IMS-only NetAgent interface transaction. No device discovery, TTY or data activation."""

from dataclasses import dataclass, replace
import errno
import importlib.util
import ipaddress
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import time
import uuid


SPEC = importlib.util.spec_from_file_location('pecm30_netagent', Path(__file__).with_name('pecm30-netagent-codec.py'))
CODEC = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = CODEC
SPEC.loader.exec_module(CODEC)
IDENTITY_SPEC = importlib.util.spec_from_file_location('pecm30_identity', Path(__file__).with_name('pecm30-identity.py'))
IDENTITY = importlib.util.module_from_spec(IDENTITY_SPEC)
sys.modules[IDENTITY_SPEC.name] = IDENTITY
IDENTITY_SPEC.loader.exec_module(IDENTITY)
INFINITE_LIFETIME = 0xffffffff


class InterfaceError(RuntimeError):
    pass


def require(condition, message):
    if not condition:
        raise InterfaceError(message)


@dataclass(frozen=True)
class Receipt:
    binding: str
    namespace: int
    ifindex: int
    transport: int
    generation: int
    gate_closed: bool
    ordinary_idle: bool


@dataclass(frozen=True)
class Confirmation:
    owner: Receipt
    up: bool
    operation: str = ''
    operand: str = ''
    revision: int = 0

    def token(self):
        action = f'{self.operation} {self.revision} {self.operand}' if self.operation else ('UP' if self.up else 'DOWN')
        return f'{self.owner.generation} {self.owner.transport} {action}'

    def command(self):
        if self.operation == 'global':
            require(self.up and not self.revision and re.fullmatch(
                r'[23][0-9A-F](?::[0-9A-F]{2}){7}(?::00){7}:01', self.operand), 'not an owned global /64')
            return 45, f'AT+EIF={self.owner.transport},"ipadd",2,"{self.operand}/64",0'
        if self.operation:
            require(self.operation in ('ipadd', 'ipdel') and self.up and self.revision > 0 and
                    link_octets(self.operand) == self.operand, 'not a confirmed address operation')
            return 45, f'AT+EIF={self.owner.transport},"{self.operation}",2,"{self.operand}"'
        direction, family = ('up', 2) if self.up else ('down', 0)
        return 45, f'AT+EIF={self.owner.transport},"ifst","{direction}",{family}'


def owned_transport(value):
    """The driver renumbers the private IMS transport id (e.g. 100 -> 300) after a SIM hot-swap;
    only the low two digits carry the interface index, and the IMS interface is index 0."""
    return type(value) is int and value > 0 and value % 100 == 0


def link_octets(raw):
    require(re.fullmatch(r'[Ff][Ee]:80:(?:00:){6}(?:[0-9A-Fa-f]{2}:){7}[0-9A-Fa-f]{2}', raw) and
            int(raw.replace(':', '')[16:], 16) > 1, 'not a secondary link-local address')
    return raw.upper()


def update_event(line):
    match = re.fullmatch(r'\+EIF: *([0-9]{1,5}) *, *(?:(mtu) *, *([1-9][0-9]{3})|'
                         r'(ipadd|ipdel) *, *2 *, *([0-9A-Fa-f:]{47})) *', line)
    if not match:
        return None
    transport, mtu, value, operation, raw = match.groups()
    require(owned_transport(int(transport)), 'interface update outside the IMS transport')
    if mtu:
        require(1280 <= int(value) <= 1500, 'outside private interface MTU range')
        return int(transport), mtu, value
    return int(transport), operation, link_octets(raw)


"""Read-only proof for an initial idle voice owner, embedded in a separate IMS helper."""


class ColdSpeech:
    directory = Path('/var/lib/pecm30-speech-owner')
    runs = Path('/var/lib/pecm30-radio-startup/assets/runs')
    device = Path('/dev/ccci_aud')
    endpoint = Path('/sys/class/misc/ccci_aud/dev')
    config = Path('/etc/pecm30-speech.ini')
    parameters = Path('/usr/lib/pecm30-speech/parameters/runtime-pool.json')

    @classmethod
    def policy(cls):
        try:
            pool = json.loads(cls.parameters.read_text(encoding='ascii'))
        except (OSError, UnicodeError, ValueError) as error:
            raise InterfaceError('speech runtime pool is unavailable') from error
        require(isinstance(pool, dict) and pool.get('schema') == 'pecm30-speech-runtime-pool-v1',
                'unexpected speech runtime pool schema')
        catalog_sha256 = pool.get('catalog_sha256')
        require(isinstance(catalog_sha256, str) and re.fullmatch('[0-9a-f]{64}', catalog_sha256),
                'invalid speech catalog digest')
        return ('[speech]\nschema=1\nenabled=true\npolicy=handset-wired-cold-idle\n'
                f'catalog-sha256={catalog_sha256}\n'
                'sample-rate=48000\noutput-device=1\nvolume=0\noperation-timeout-ms=15000\nack-timeout-ms=3000')

    @staticmethod
    def record(binding, epoch, generation, nonce):
        return ("{'schema': <'pecm30-native-speech-owner-v1'>, 'binding': <'" + binding + "'>, "
                f"'epoch': <uint32 {epoch}>, 'generation': <uint32 {generation}>, 'owner': <'{nonce}'>, "
                "'sequence': <uint64 2>, 'phase': <'channel-idle'>, 'call-id': <uint64 0>, "
                "'transaction-id': <uint64 0>, 'kernel-phase': <uint32 0>, 'kernel-flags': <uint32 1>, "
                "'last-ack-id': <uint32 0>, 'expected-call-id': <uint64 0>, 'expected-transaction-id': <uint64 0>}")

    @staticmethod
    def metadata(path, kind, mode):
        info = path.lstat()
        require(kind(info.st_mode) and stat.S_IMODE(info.st_mode) == mode and info.st_uid == 0 and
                (kind == stat.S_ISDIR or info.st_nlink == 1), 'unsafe speech ownership file')
        return info

    @staticmethod
    def descriptors(process, targets):
        held = {}
        for entry in (process / 'fd').iterdir():
            try:
                path = Path(os.readlink(entry))
            except FileNotFoundError:
                continue
            if path not in targets:
                continue
            require(path not in held and os.path.samestat(entry.stat(), targets[path]), 'ambiguous MM speech fd')
            fields = (process / 'fdinfo' / entry.name).read_text(encoding='ascii').splitlines()
            flags, = [int(line.split()[1], 8) for line in fields if line.startswith('flags:')]
            required = os.O_NONBLOCK | os.O_RDWR | os.O_CLOEXEC
            require(flags & (required | os.O_ACCMODE) == required, 'incorrect MM speech fd access')
            if path.name == 'owner.lock':
                locks = [line.split() for line in fields if line.startswith('lock:')]
                info = targets[path]
                number = f'{os.major(info.st_dev):02x}:{os.minor(info.st_dev):02x}:{info.st_ino}'
                require(len(locks) == 1 and locks[0][2:] == ['FLOCK', 'ADVISORY', 'WRITE', process.name,
                                                             number, '0', 'EOF'], 'missing MM speech journal lock')
            held[path] = entry.name
        require(held.keys() == targets.keys(), 'MM no longer owns speech channel and journal')
        return tuple(held[path] for path in targets)

    @classmethod
    def inspect(cls, session, process, boot, generation):
        loader = session.modules[1]
        state = lambda: session.parameter(loader, 'ims_speech_state')
        require(state() == 'claimed-idle' and session.read(cls.config) == cls.policy(), 'expected idle cold speech policy')
        for name, value in dict(speech_port='Y', speech_client='Y', speech_released='N', speech_online='Y',
                                speech_fault='0', speech_epoch='1', resource_generation=generation,
                                ims_stop_enabled='Y', ims_stop_stage='0', ims_stop_error='0').items():
            require(session.parameter(loader, name) == value, 'changed speech provider: ' + name)
        log = cls.runs / boot / 'runtime/at.log'
        expected = dict(transport='ttyCCCI0', binding=session.binding, completed=3, tty_tx_sent=18, released=True)
        require(session.read(log) == json.dumps(expected), 'not the same pre-MUX TTY session')
        directory = cls.metadata(cls.directory, stat.S_ISDIR, 0o700)
        intent, lock = cls.directory / 'intent', cls.directory / 'owner.lock'
        journal = cls.metadata(intent, stat.S_ISREG, 0o600)
        guard = cls.metadata(lock, stat.S_ISREG, 0o600)
        require(not guard.st_size and not os.path.lexists(cls.directory / 'intent.next'), 'speech intent changing')
        value = session.read(intent)
        nonce, = re.findall(r"'owner': <'([a-f0-9-]{36})'>", value)
        require(str(uuid.UUID(nonce, version=4)) == nonce and value == cls.record(session.binding, '1', generation, nonce),
                'not an initial idle speech owner')
        device = cls.metadata(cls.device, stat.S_ISCHR, 0o600)
        require(session.read(cls.endpoint) == f'{os.major(device.st_rdev)}:{os.minor(device.st_rdev)}',
                'wrong speech endpoint')
        held = cls.descriptors(process, {lock: guard, cls.device: device})
        paths = ((cls.directory, directory), (intent, journal), (lock, guard), (cls.device, device))
        require(all(os.path.samestat(path.lstat(), info) for path, info in paths) and
                not os.path.lexists(cls.directory / 'intent.next') and session.read(intent) == value and
                state() == 'claimed-idle', 'speech ownership changed during inspection')
        return nonce, held, tuple((info.st_dev, info.st_ino, info.st_ctime_ns) for _, info in paths)


"""Additional continuity evidence, never a substitute for a cold owner or a release."""

from dataclasses import dataclass
import re


ASYNCHRONOUS = {0x2f00, 0x2f01, 0x2f05, 0x2f09}
SYNCHRONOUS = {0x2f02, 0x2f03, 0x2f08, 0x2f0a, 0x2f2b, 0x2f7b}
ACTIVE_RECEIPTS = {0xaf20, *(command | 0x8000 for command in SYNCHRONOUS)}


@dataclass(frozen=True)
class SpeechSnapshot:
    epoch: int
    generation: int
    call: int
    transaction: int
    phase: int
    flags: int
    pending: int
    ack: int

    @classmethod
    def read(cls, value):
        if not isinstance(value, str) or len(value) > 128 or not re.fullmatch('held-v1(?: (?:0|[1-9][0-9]{0,19})){8}', value):
            raise ValueError('missing canonical kernel ownership snapshot')
        snapshot = cls(*map(int, value.split()[1:]))
        snapshot.validate()
        return snapshot

    def validate(self):
        if self.epoch != 1 or not 0 < self.generation < 2**31 or not self.call <= self.transaction < 2**64:
            raise ValueError('invalid speech epoch or counters')
        if not self.flags & 1 or self.flags & ~15:
            raise ValueError('not managed, cancelled, released or unknown')
        if not self.call:
            if (self.transaction, self.phase, self.flags, self.pending, self.ack) != (0, 0, 1, 0, 0):
                raise ValueError('not the initial channel')
            return
        if self.transaction < 2 * self.call - 1:
            raise ValueError('missing prior terminal transaction')
        if self.phase in (1, 2):
            valid = (self.pending == 0x2f20 and self.flags in (1, 3) and
                     self.ack == (0 if self.call == 1 else 0xaf21))
        elif self.phase == 3:
            valid = not self.pending and self.ack in ACTIVE_RECEIPTS
            if self.transaction == 2 * self.call - 1:
                valid = valid and self.ack == 0xaf20 and not self.flags & 4
        elif self.phase in (4, 5):
            valid = self.pending == 0x2f21 and self.ack in ACTIVE_RECEIPTS and self.flags == 3
        elif self.phase in (0, 6):
            valid = not self.pending and self.ack == 0xaf21 and self.flags == 3
        elif self.phase in (7, 8):
            valid = (self.ack in ACTIVE_RECEIPTS and self.flags in (1, 9) and
                     (self.pending in SYNCHRONOUS or (self.phase == 7 and self.pending in ASYNCHRONOUS)))
        else:
            valid = False
        if self.phase not in (1, 2, 3) and self.transaction < 2 * self.call:
            valid = False
        if not valid:
            raise ValueError('inconsistent managed phase, pending command or receipt')


class SpeechContinuity:
    def __init__(self, generation, initial):
        first = SpeechSnapshot.read(initial)
        if type(generation) is not int or first.generation != generation or first.call:
            raise ValueError('must start from the original idle channel')
        self.previous = first

    def observe(self, value):
        previous, self.previous = self.previous, None
        if previous is None:
            raise ValueError('speech continuity already lost')
        current = SpeechSnapshot.read(value)
        calls = current.call - previous.call
        transactions = current.transaction - previous.transaction
        if current.generation != previous.generation or calls < 0 or transactions < calls:
            raise ValueError('replaced provider or counters went backwards')
        if calls:
            required = 2 * calls - int(previous.phase in (0, 4, 5, 6)) + int(current.phase in (0, 4, 5, 6, 7, 8))
            if transactions < required:
                raise ValueError('new call without enough intervening transactions')
        elif transactions:
            if previous.phase in (0, 4, 5, 6) or current.phase in (1, 2):
                raise ValueError('unexpected transaction on the same call')
        else:
            forward = {0: (), 1: (2, 3), 2: (3,), 3: (), 4: (5, 6, 0), 5: (6, 0), 6: (0,), 7: (8, 3), 8: (3,)}
            if previous.phase != current.phase and current.phase not in forward[previous.phase]:
                raise ValueError('backwards transition on the same transaction')
            if previous.phase == current.phase and (previous.pending, previous.ack) != (current.pending, current.ack):
                raise ValueError('command changed without a transaction')
            if previous.phase == 7 and current.phase == 8 and (previous.pending, previous.ack) != (current.pending, current.ack):
                raise ValueError('changed synchronous operation during publication')
            if previous.phase in (7, 8) and current.phase == 3:
                asynchronous = previous.pending in ASYNCHRONOUS
                expected = previous.ack if asynchronous else previous.pending | 0x8000
                if bool(current.flags & 4) != asynchronous or current.ack != expected:
                    raise ValueError('control acknowledgement mismatch')
            if previous.phase == current.phase == 3 and (previous.flags ^ current.flags) & 4:
                raise ValueError('publication type changed on the same active transaction')
        if not calls and previous.flags & 2 and not current.flags & 2:
            raise ValueError('stop withdrawn on the same call')
        self.previous = current
        return current


"""Validate MM's sealed publication and the original speech lease across call steps."""

import fcntl
import hashlib


class SpeechPublication:
    label = '/memfd:pecm30-speech-v1 (deleted)'
    seals = fcntl.F_SEAL_SEAL | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SHRINK | fcntl.F_SEAL_WRITE
    phases = {'channel-idle', 'parameter-copy-intent', 'route-before-write', 'pcm-prepare-intent',
              'pcm-start-intent', 'on-intent', 'call-active', 'cancel-intent', 'off-intent', 'reset-intent',
              'pcm-stop-intent', 'route-restore-intent', 'media-unblock-intent', 'call-idle'}

    @staticmethod
    def stamp(info):
        seconds, nanos = divmod(info.st_ctime_ns, 1000000000)
        return f'{info.st_dev} {info.st_ino} {seconds} {nanos}'

    @classmethod
    def sealed(cls, process):
        descriptors = []
        for entry in (process / 'fd').iterdir():
            try:
                if os.readlink(entry) == cls.label:
                    descriptors.append(entry)
            except FileNotFoundError:
                continue
        require(len(descriptors) == 1, 'missing or competing MM speech publications')
        entry = descriptors[0]
        with entry.open('rb', buffering=0) as stream:
            info = os.fstat(stream.fileno())
            require(stat.S_ISREG(info.st_mode) and not info.st_nlink and not info.st_uid and
                    stat.S_IMODE(info.st_mode) == 0o400 and 0 < info.st_size <= 512 and
                    fcntl.fcntl(stream.fileno(), fcntl.F_GET_SEALS) & cls.seals == cls.seals,
                    'unsealed speech publication')
            value = stream.read(513)
            require(len(value) == info.st_size and os.readlink(entry) == cls.label and
                    os.path.samestat(entry.stat(), info), 'changed MM speech publication')
        return entry.name, cls.stamp(info), value

    @classmethod
    def read(cls, process, directory, nonce, binding, epoch, generation):
        path = directory / 'intent'
        before = cls.sealed(process)
        parent = ColdSpeech.metadata(directory, stat.S_ISDIR, 0o700)
        journal = ColdSpeech.metadata(path, stat.S_ISREG, 0o600)
        require(not os.path.lexists(directory / 'intent.next') and 0 < journal.st_size <= 65536,
                'incomplete or oversized speech journal')
        with os.fdopen(os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC), 'rb') as stream:
            data = stream.read(65537)
            require(len(data) == journal.st_size and os.path.samestat(os.fstat(stream.fileno()), journal),
                    'changed intent during read')
        fields = before[2].decode('ascii').split(' ')
        require(len(fields) == 13 and fields[3] in cls.phases and re.fullmatch('[1-9][0-9]{0,19}', fields[2]),
                'invalid MM speech publication')
        sequence, phase = int(fields[2]), fields[3]
        require(2 <= sequence < 2**64 and (sequence == 2) == (phase == 'channel-idle'), 'bad publication sequence')
        expected = (f'speech-v1 {nonce} {sequence} {phase} {cls.stamp(parent)} {cls.stamp(journal)} '
                    f'{hashlib.sha256(data).hexdigest()}\n').encode('ascii')
        require(before[2] == expected, 'speech publication differs from MM commit')
        prefix = ColdSpeech.record(binding, epoch, generation, nonce).partition("'sequence':")[0]
        prefix += f"'sequence': <uint64 {sequence}>, 'phase': <'{phase}'>, "
        require(data.startswith(prefix.encode('ascii')) and data.endswith(b'}') and b'\0' not in data,
                'speech publication is not for this channel')
        match = re.match(rb"'call-id': <uint64 ([0-9]+)>, 'transaction-id': <uint64 ([0-9]+)>, "
                         rb"'kernel-phase': <uint32 ([0-9]+)>, 'kernel-flags': <uint32 ([0-9]+)>, "
                         rb"'last-ack-id': <uint32 ([0-9]+)>, 'expected-call-id': <uint64 ([0-9]+)>, "
                         rb"'expected-transaction-id': <uint64 ([0-9]+)>", data[len(prefix):])
        require(match is not None, 'incomplete committed speech status')
        require(before == cls.sealed(process) and cls.stamp(parent) == cls.stamp(directory.lstat()) and
                cls.stamp(journal) == cls.stamp(path.lstat()) and not os.path.lexists(directory / 'intent.next'),
                'changing speech publication')
        return sequence, phase, tuple(map(int, match.groups())), before


class SpeechHandoff:
    def __init__(self, session, process, boot, generation):
        self.identity = ColdSpeech.inspect(session, process, boot, generation)
        self.binding = session.binding
        self.boot = boot
        self.generation = generation
        self.process = process
        self.loader = session.modules[1]
        self.tracker = SpeechContinuity(int(generation), session.parameter(self.loader, 'ims_speech_owner'))
        self.publication = None
        self.failed = False
        self.check(session, process, boot, generation)

    def check(self, session, process, boot, generation):
        require(not self.failed, 'speech handoff already lost')
        self.failed = True
        require((self.binding, self.process, self.boot, self.generation) == (session.binding, process, boot, generation),
                'speech session replaced')
        for attempt in range(4):
            try:
                captured = self.capture(session)
                break
            except (FileNotFoundError, InterfaceError):
                if attempt == 3:
                    raise
                time.sleep(0.005)
        publication, owner = captured
        sequence, phase, status, stamp = publication
        if self.publication is None:
            require(sequence == 2 and ColdSpeech.inspect(session, process, boot, generation) == self.identity,
                    'cannot adopt a live speech session')
        else:
            require(sequence > self.publication[0] or publication == self.publication,
                    'speech publication replaced or reversed')
        try:
            kernel = self.tracker.observe(owner)
        except ValueError as error:
            raise InterfaceError('speech kernel continuity lost') from error
        call, transaction, state, flags, ack, expected_call, expected_transaction = status
        require(call <= kernel.call <= call + 1 and transaction <= kernel.transaction <= transaction + 1 and
                flags & 1 and not flags & ~15, 'speech journal is not current')
        if phase in ('channel-idle', 'call-active', 'call-idle'):
            require((call, transaction, state, flags, ack) ==
                    (kernel.call, kernel.transaction, kernel.phase, kernel.flags, kernel.ack) and
                    (expected_call, expected_transaction) == (call, transaction) and
                    state == (3 if phase == 'call-active' else 0) and (phase == 'channel-idle') == (call == 0),
                    'speech journal and stable kernel state disagree')
        elif phase == 'on-intent':
            require((expected_call, expected_transaction) == (call + 1, transaction + 1) and
                    (kernel.call, kernel.transaction) in ((call, transaction), (expected_call, expected_transaction)),
                    'foreign ON transaction')
        elif phase == 'off-intent':
            require((expected_call, expected_transaction) == (call, transaction + 1) and kernel.call == call,
                    'foreign OFF transaction')
        else:
            require((kernel.call, kernel.transaction) == (call, transaction), 'unexpected transaction advance')
        self.publication = publication
        self.failed = False

    def capture(self, session):
        nonce, held, original = self.identity
        directory = ColdSpeech.directory
        lock = directory / 'owner.lock'
        device = ColdSpeech.device
        owner = session.parameter(self.loader, 'ims_speech_owner')
        require(session.read(ColdSpeech.config) == ColdSpeech.policy(), 'speech policy replaced')
        expected = dict(transport='ttyCCCI0', binding=self.binding, completed=3, tty_tx_sent=18, released=True)
        require(session.read(ColdSpeech.runs / self.boot / 'runtime/at.log') == json.dumps(expected), 'TTY session changed')
        for name, value in dict(speech_port='Y', speech_client='Y', speech_released='N', speech_online='Y',
                                speech_fault='0', speech_epoch='1', resource_generation=self.generation,
                                ims_stop_enabled='Y', ims_stop_stage='0', ims_stop_error='0').items():
            require(session.parameter(self.loader, name) == value, 'changed speech provider: ' + name)
        directory_info = ColdSpeech.metadata(directory, stat.S_ISDIR, 0o700)
        guard = ColdSpeech.metadata(lock, stat.S_ISREG, 0o600)
        endpoint = ColdSpeech.metadata(device, stat.S_ISCHR, 0o600)
        require(original[0][:2] == (directory_info.st_dev, directory_info.st_ino) and not guard.st_size and
                original[2:] == tuple((info.st_dev, info.st_ino, info.st_ctime_ns) for info in (guard, endpoint)) and
                session.read(ColdSpeech.endpoint) == f'{os.major(endpoint.st_rdev)}:{os.minor(endpoint.st_rdev)}',
                'speech directory, guard or endpoint replaced')
        publication = SpeechPublication.read(self.process, directory, nonce, self.binding, '1', self.generation)
        require(ColdSpeech.descriptors(self.process, {lock: guard, device: endpoint}) == held and
                owner == session.parameter(self.loader, 'ims_speech_owner') and
                publication[3] == SpeechPublication.sealed(self.process), 'changed channel during speech proof')
        return publication, owner

TRANSIENT_INPUT_ERRORS = frozenset((errno.ESTALE, errno.ENOENT, errno.EINTR))

class SessionIdentity:
    """Check the same modem incarnation and paired MM leases before any driver action."""

    modules = ('pecm30_md_resource_owner', 'pecm30_md_loader')

    def __init__(self, binding, transaction, manager_pid, manager_start):
        require(str(uuid.UUID(transaction)) == transaction and manager_pid > 1 and manager_start > 0,
                'invalid transaction or process identity')
        self.binding = binding
        self.transaction = transaction
        self.manager_pid = manager_pid
        self.manager_start = manager_start
        try:
            self.serial = IDENTITY.read_serial()
        except IDENTITY.IdentityError as error:
            raise InterfaceError('serial identity is unavailable or ambiguous') from error
        self.providers = self.provider_identity()
        self.speech_identity = None
        self.speech_handoff = None

    @staticmethod
    def read(path):
        # A provider parameter can be re-published while the modem re-establishes the private
        # PDN (RA change on RAT switch), which surfaces as ESTALE on the already-open attribute.
        # Retry transient attribute churn for a short bound instead of failing the session.
        deadline = time.monotonic() + 2.0
        while True:
            try:
                metadata = path.lstat()
                require(stat.S_ISREG(metadata.st_mode) and not metadata.st_uid and not metadata.st_mode & 0o022,
                        'untrusted ownership input')
                with path.open('r', encoding='ascii') as stream:
                    text = stream.read(4097)
                break
            except OSError as error:
                if error.errno not in TRANSIENT_INPUT_ERRORS or time.monotonic() >= deadline:
                    raise
                time.sleep(0.01)
        require(0 < len(text) <= 4096 and '\0' not in text, 'invalid ownership input')
        return text.removesuffix('\n')

    @classmethod
    def parameter(cls, module, name):
        return cls.read(Path('/sys/module', module, 'parameters', name))

    @classmethod
    def provider_identity(cls):
        origins = [Path('/sys/module', name).lstat() for name in cls.modules]
        require(all(stat.S_ISDIR(entry.st_mode) and entry.st_uid == 0 for entry in origins), 'untrusted providers')
        return tuple(entry.st_ino for entry in origins)

    def check_owner(self):
        try:
            serial = IDENTITY.read_serial()
        except IDENTITY.IdentityError as error:
            raise InterfaceError('serial identity changed or is unavailable') from error
        require(serial == self.serial and self.providers == self.provider_identity(), 'physical target or provider changed')
        boot = self.read(Path('/proc/sys/kernel/random/boot_id'))
        generation = self.parameter(self.modules[0], 'generation')
        require(re.fullmatch('[1-9][0-9]*', generation) and
                self.binding == f'{boot}:{self.serial}:{self.providers[0]}:{self.providers[1]}:{generation}',
                'physical binding mismatch')
        for field in ('md_exceptions', 'md_src_error', 'svc_irq_fault', 'svc_pm_fault', 'at_tty_tx_fault', 'fs_write_inplace'):
            require(self.parameter(self.modules[1], field) == '0', 'unhealthy modem or unprotected NV')
        require(self.parameter(self.modules[1], 'ccism_hs2_seen') == 'Y' and
                self.parameter(self.modules[1], 'speech_port') == 'Y', 'expected speech HS2 loader')
        process = Path('/proc', str(self.manager_pid))
        fields = self.read(process / 'stat').rpartition(')')[2].split()
        require(len(fields) >= 20 and fields[0] not in ('Z', 'X') and fields[19] == str(self.manager_start) and
                self.read(process / 'comm') == 'ModemManager' and
                os.readlink(process / 'exe') == '/usr/bin/ModemManager' and
                os.stat(process / 'ns/net').st_ino == PrivateInterface.original_namespace(), 'MM owner changed')
        require(not any(os.path.lexists(Path('/run/pecm30-apn', name)) for name in ('lease', 'lease.next')),
                'a different APN transaction is present')
        for role, suffix, original in (('CONTROL', 'control', ('0', '1', '2')), ('NOTIFY', 'notification', ('0',))):
            base = Path('/run', 'pecm30-ims-' + suffix)
            directory = base.lstat()
            record = (base / 'lease').lstat()
            require(stat.S_ISDIR(directory.st_mode) and directory.st_uid == 0 and stat.S_IMODE(directory.st_mode) == 0o700 and
                    stat.S_IMODE(record.st_mode) == 0o600 and record.st_nlink == 1 and not os.path.lexists(base / 'lease.next'),
                    'unsafe or changing IMS ownership')
            fields = self.read(base / 'lease').split('\n')
            require(len(fields) == 8 and fields[4] in original and fields == [
                    'PECM30-IMS-' + role + '2', self.binding, str(self.manager_pid), str(self.manager_start),
                    fields[4], '1', self.transaction, '0'], 'unpaired or busy IMS lease')


        if self.speech_handoff is None:
            self.speech_handoff = SpeechHandoff(self, process, boot, generation)
            self.speech_identity = self.speech_handoff.identity
        else:
            self.speech_handoff.check(self, process, boot, generation)
        require(self.speech_identity == self.speech_handoff.identity, 'replaced speech owner')


class LhifAuthority(SessionIdentity):
    """Bind an IMS transaction to a new loader RPC and the private DPMAIF queue."""

    modules = SessionIdentity.modules + ('pecm30_dpmaif',)
    proof = re.compile(r'netns=([1-9][0-9]*) ifindex=([1-9][0-9]*) run=1 ready=([01]) txq=([03]) generation=(0|[1-9][0-9]*)')

    def __init__(self, binding, transaction, manager_pid, manager_start):
        super().__init__(binding, transaction, manager_pid, manager_start)
        self.transport = None
        self.generation = 0
        self.failed = False
        self.check_owner()
        namespace, index, ready, queue, generation, count = self.read_mapping()
        require((ready, queue, generation) == (0, 0, 0), 'preexisting private mapping')
        self.namespace, self.ifindex, self.baseline = namespace, index, count

    def check_owner(self):
        super().check_owner()
        for field, expected in (('ims_only', 'Y'), ('netif', '0'), ('run', 'Y'), ('faulted', 'N'),
                                ('probe', 'N'), ('tx_bytes', '0'), ('tx_packets', '0')):
            require(self.parameter(self.modules[2], field) == expected, 'private DMA or TX gate changed')

    def matches(self, mapping, ready, queue, generation):
        """The driver generation proves one successful queue mapping per interface generation; a
        SIM hot-swap also makes the modem retry LHIF mapping requests that the driver rejects
        before the successful one, so only a lower bound exists for the request counter."""
        return (mapping[:5] == (self.namespace, self.ifindex, ready, queue, generation) and
                mapping[5] >= self.baseline + generation)

    def idle(self):
        require(not self.failed and self.transport is None, 'private mapping is not idle')
        self.check_owner()
        require(self.matches(self.read_mapping(), int(bool(self.generation)),
                3 if self.generation else 0, self.generation), 'unaccounted mapping at shutdown')

    def read_mapping(self):
        loader, driver = self.modules[1:]
        before = self.parameter(loader, 'rpc_lhif_requests')
        snapshot = self.parameter(driver, 'ims_binding')
        match = self.proof.fullmatch(snapshot)
        require(match and re.fullmatch('0|[1-9][0-9]*', before), 'invalid private mapping proof')
        namespace, index, ready, queue, generation = map(int, match.groups())
        require(namespace == os.stat('/proc/self/ns/net').st_ino != PrivateInterface.original_namespace() and index > 1,
                'private interface namespace changed')
        if ready:
            require([self.parameter(loader, 'rpc_lhif_' + key) for key in ('netif', 'queue', 'result')] == ['0', '3', '0'],
                    'the modem did not request the IMS queue successfully')
        require(snapshot == self.parameter(driver, 'ims_binding') and before == self.parameter(loader, 'rpc_lhif_requests'),
                'queue mapping changed during inspection')
        return namespace, index, ready, queue, generation, int(before)

    def __call__(self):
        require(not self.failed and self.transport is not None, 'no live interface receipt')
        self.failed = True
        self.check_owner()
        require(self.matches(self.read_mapping(), 1, 3, self.generation),
                'expected exactly one successful queue 3 mapping per interface generation')
        self.failed = False
        return Receipt(self.binding, self.namespace, self.ifindex, self.transport, self.generation, True, True)

    def begin(self, transport):
        require(not self.failed and self.transport is None and owned_transport(transport), 'overlapping transport claim')
        self.transport = transport
        self.generation += 1
        return self()

    def release(self, owner):
        require(self() == owner, 'transport owner changed before release')
        self.transport = None


class PrivateInterface:
    """Operate only inside a caller-owned network namespace with one dedicated CCMNI."""

    settings = {'addr_gen_mode': 1, 'accept_ra': 0, 'autoconf': 0, 'accept_dad': 0,
                'router_solicitations': 0, 'forwarding': 0, 'disable_ipv6': 0}

    def __init__(self):
        self.extra = set()
        self.mtu = 1500
        self.global_address = None

    @staticmethod
    def original_namespace():
        return os.stat('/proc/1/ns/net').st_ino

    @staticmethod
    def run(*args):
        try:
            return subprocess.check_output(args, text=True, timeout=2, stderr=subprocess.DEVNULL,
                                           env={'PATH': '/usr/bin:/usr/sbin', 'LC_ALL': 'C'}).strip()
        except (OSError, subprocess.SubprocessError):
            raise InterfaceError('private network operation failed or timed out') from None

    @staticmethod
    def check_driver(link):
        require(link['link_type'] == 'none' and {'POINTOPOINT', 'NOARP'} <= set(link['flags']) and
                'linkinfo' not in link, 'not a raw point-to-point interface')

    def inspect(self, owner):
        require(os.stat('/proc/self/ns/net').st_ino == owner.namespace != self.original_namespace(),
                'must be inside a separate network namespace')
        links = json.loads(self.run('ip', '-j', '-d', 'address', 'show'))
        require(sorted(link['ifname'] for link in links) == ['ccmni0', 'lo'], 'unexpected network interfaces')
        link = next(link for link in links if link['ifname'] == 'ccmni0')
        require(link['ifindex'] == owner.ifindex and 'master' not in link and link['mtu'] >= 1280,
                'CCMNI identity, master or MTU changed')
        self.check_driver(link)
        for family in ('-4', '-6'):
            routes = json.loads(self.run('ip', '-j', family, 'route', 'show', 'table', 'all'))
            for route in routes:
                require(route.get('dev') == 'ccmni0' and family == '-6' and
                        (route.get('dst') in ('ff00::/8', 'fe80::1', 'fe80::/64') or route.get('dst') in self.extra or
                         (self.global_address and route.get('type') == 'local' and route.get('dst') == self.global_address)) and
                        route.get('protocol') == 'kernel' and 'gateway' not in route,
                        'unexpected route inside IMS namespace')
        return link

    def verify(self, owner, up):
        link = self.inspect(owner)
        require(('UP' in link['flags']) == up and ('LOWER_UP' in link['flags']) == up, 'unexpected interface flags or carrier')
        addresses = link['addr_info']
        require(link['mtu'] == self.mtu, 'unexpected private interface MTU')
        if not up:
            require(not addresses and not self.extra and not self.global_address and self.mtu == 1500,
                    'unowned or residual configuration')
            return
        if self.global_address:
            self.verify_global(owner, addresses)
            addresses = [entry for entry in addresses if entry.get('scope') != 'global']
        require(len(addresses) == 1 + len(self.extra) and {item.get('local') for item in addresses} == self.extra | {'fe80::1'},
                'unexpected private address set')
        if self.extra and self.settings.get('autoconf'):
            require(addresses[-1].get('local') == 'fe80::1', 'primary IID is no longer the oldest link-local address')
        for address in addresses:
            require(address.get('family') == 'inet6' and address.get('prefixlen') == 64 and address.get('scope') == 'link' and
                    address.get('nodad') and address.get('noprefixroute') and
                    not address.get('tentative') and not address.get('dadfailed'), 'IPv6 link-local not ready')
        for name, value in self.settings.items():
            require(Path('/proc/sys/net/ipv6/conf/ccmni0', name).read_text().strip() == str(value),
                    'IPv6 isolation settings changed')

    def verify_global(self, owner, addresses):
        raise InterfaceError('global addressing not enabled')

    def update(self, owner, operation, value, guard):
        guard()
        self.verify(owner, True)
        if operation == 'mtu':
            require(re.fullmatch('[1-9][0-9]{3}', value) and 1280 <= int(value) <= 1500, 'invalid private MTU')
            if self.mtu != int(value):
                guard()
                self.run('ip', 'link', 'set', 'dev', 'ccmni0', 'mtu', value)
                self.mtu = int(value)
        else:
            address = str(ipaddress.IPv6Address(bytes.fromhex(link_octets(value).replace(':', ''))))
            if operation == 'ipadd':
                require(address not in self.extra and len(self.extra) < 4, 'duplicate or excessive secondary address')
                guard()
                self.run('ip', '-6', 'address', 'add', address + '/64', 'dev', 'ccmni0', 'nodad', 'noprefixroute')
                self.extra.add(address)
            else:
                require(operation == 'ipdel' and address in self.extra, 'unowned address withdrawal')
                guard()
                self.run('ip', '-6', 'address', 'del', address + '/64', 'dev', 'ccmni0')
                self.extra.remove(address)
        guard()
        self.verify(owner, True)

    def apply(self, owner, up, guard):
        guard()
        self.verify(owner, not up)
        if up:
            guard()
            self.run('sysctl', '-qw', *(f'net.ipv6.conf.ccmni0.{key}={value}' for key, value in self.settings.items()))
            guard()
            self.run('ip', '-6', 'address', 'add', 'fe80::1/64', 'dev', 'ccmni0', 'nodad', 'noprefixroute')
            guard()
            self.run('ip', 'link', 'set', 'dev', 'ccmni0', 'up')
        else:
            for address in sorted(self.extra):
                self.update(owner, 'ipdel', ipaddress.IPv6Address(address).packed.hex(':'), guard)
            if self.mtu != 1500:
                self.update(owner, 'mtu', '1500', guard)
            guard()
            self.run('ip', '-6', 'address', 'del', 'fe80::1/64', 'dev', 'ccmni0')
            guard()
            self.run('ip', 'link', 'set', 'dev', 'ccmni0', 'down')
            self.global_address = None
        guard()
        self.verify(owner, up)


@dataclass(frozen=True, repr=False)
class PrefixProof:
    generation: int
    network: str
    preferred: int
    valid: int
    mtu: int
    received: int

    @classmethod
    def parse(cls, raw, owner, phase, now):
        require(phase in ('ready', 'released'), 'invalid prefix state')
        match = re.fullmatch(phase + r' generation=([1-9][0-9]{0,9}) network=([23][a-f0-9]{15}) '
                             r'preferred=([1-9][0-9]{0,9}) valid=([1-9][0-9]{0,9}) mtu=(0|[1-9][0-9]{3}) '
                             r'received=([1-9][0-9]{0,19})', raw)
        require(match, 'invalid or absent private prefix receipt')
        generation, network, preferred, valid, mtu, received = match.groups()
        proof = cls(int(generation), network, int(preferred), int(valid), int(mtu), int(received))
        limit = 3 if phase == 'ready' else proof.preferred
        require(proof.generation == owner.generation and 10 <= proof.preferred <= proof.valid <= INFINITE_LIFETIME and
                (proof.valid != INFINITE_LIFETIME or proof.preferred == INFINITE_LIFETIME) and
                (not proof.mtu or 1280 <= proof.mtu <= 1500) and 0 <= now - proof.received < limit * 10**9,
                'stale or inconsistent prefix receipt')
        return proof

    @property
    def address(self):
        return str(ipaddress.IPv6Address(int(self.network, 16) << 64 | 1))


class PrefixInterface(PrivateInterface):
    settings = {**PrivateInterface.settings, 'accept_ra_defrtr': 0, 'accept_ra_pinfo': 1, 'accept_ra_mtu': 0,
                'use_tempaddr': 0, 'accept_redirects': 0, 'accept_ra': 1, 'autoconf': 1}

    @staticmethod
    def clock():
        return time.clock_gettime_ns(time.CLOCK_BOOTTIME)

    @staticmethod
    def read_slot():
        return SessionIdentity.parameter('pecm30_dpmaif', 'ims_ra')

    @staticmethod
    def release_slot(owner):
        PrefixInterface.write_slot(f'{owner.generation}\n')

    @staticmethod
    def write_slot(request):
        value = request.encode('ascii')
        deadline = time.monotonic() + 2.0
        while True:
            try:
                with Path('/sys/module/pecm30_dpmaif/parameters/ims_ra').open('r+b', buffering=0) as stream:
                    written = stream.write(value)
                break
            except OSError as error:
                if error.errno not in TRANSIENT_INPUT_ERRORS or time.monotonic() >= deadline:
                    raise
                time.sleep(0.01)
        require(written == len(value), 'short private RA release')

    def renewal_stamp(self, owner):
        raw, separator, stamp = self.read_slot().partition(' renew=')
        now = self.clock()
        proof = PrefixProof.parse(raw, owner, 'released', now)
        require(proof == self.proof and proof.address == self.global_address, 'prefix changed after release')
        if not separator:
            return None
        require(proof.preferred != INFINITE_LIFETIME and re.fullmatch('[1-9][0-9]{0,19}', stamp) and
                int(stamp) >= proof.received + 3000000000 and
                0 <= now - int(stamp) < 3000000000, 'invalid renewal stamp')
        return int(stamp)

    def verify_global(self, owner, addresses):
        self.renewal_stamp(owner)
        proof = self.proof
        candidates = [entry for entry in addresses if entry.get('scope') == 'global']
        require(len(candidates) == 1, 'missing or multiple global addresses')
        address = candidates[0]
        preferred = address.get('preferred_life_time')
        valid = address.get('valid_life_time')
        if proof.preferred == INFINITE_LIFETIME:
            require(address.get('protocol') == 'kernel_ra' and preferred == valid == INFINITE_LIFETIME,
                    'infinite prefix missing kernel RA origin or exact lifetimes')
        require(address.get('family') == 'inet6' and address.get('local') == self.global_address and
                address.get('prefixlen') == 64 and address.get('dynamic') and
                not any(address.get(flag) for flag in ('tentative', 'temporary', 'deprecated', 'dadfailed')) and
                type(preferred) is int and type(valid) is int and 0 < preferred <= valid <= proof.valid and
                preferred <= proof.preferred, 'unexpected global address or lifetime')
        self.lifetimes = preferred, valid

    def renew(self, owner, guard):
        stamp = self.renewal_stamp(owner)
        if stamp is None:
            return False
        guard()
        self.verify(owner, True)
        preferred, valid = self.lifetimes
        guard()
        require(self.renewal_stamp(owner) == stamp, 'renewal changed before release')
        self.write_slot(f'renew:{owner.generation}:{stamp}\n')
        self.proof = replace(self.proof, received=stamp)
        deadline = self.clock() + 700000000
        while True:
            guard()
            self.verify(owner, True)
            if self.lifetimes[0] > preferred and self.lifetimes[1] > valid:
                return True
            require(self.clock() < deadline, 'kernel did not renew the existing address')
            time.sleep(0.025)

    def acquire(self, owner, guard):
        require(not self.global_address and len(self.extra) <= 4 and owner.gate_closed and owner.ordinary_idle and
                owned_transport(owner.transport), 'not an exclusive first address')
        guard()
        self.verify(owner, True)
        deadline = self.clock() + 1500000000
        while True:
            raw = self.read_slot()
            if raw != f'waiting generation={owner.generation}':
                break
            if self.clock() >= deadline:
                guard()
                self.verify(owner, True)
                return None
            time.sleep(0.04)
        deadline = self.clock() + 1500000000
        while True:
            proof = PrefixProof.parse(raw, owner, 'ready', self.clock())
            guard()
            self.verify(owner, True)
            latest = self.read_slot()
            if latest == raw:
                break
            # A re-advertisement during a RAT change is legitimate: adopt the fresh receipt
            # only after it has been stable for one consecutive read.
            require(self.clock() < deadline, 'RA changed before delivery')
            time.sleep(0.02)
            raw = latest
        self.release_slot(owner)
        self.proof = proof
        self.global_address = proof.address
        deadline = self.clock() + 700000000
        while True:
            guard()
            addresses = self.inspect(owner)['addr_info']
            if any(entry.get('scope') == 'global' for entry in addresses):
                break
            require(self.clock() < deadline, 'kernel did not derive a global address')
            time.sleep(0.025)
        self.verify(owner, True)
        octets = ipaddress.IPv6Address(self.global_address).packed.hex(':').upper()
        return Confirmation(owner, True, 'global', octets)


class NetAgent:
    """The caller owns the exclusive lease, receipt authority, journal and MM command queue."""

    def __init__(self, link, current, journal):
        self.link = link
        self.current = current
        self.journal = journal
        self.owner = None
        self.last_generation = 0
        self.revision = 0
        self.phase = 'idle'
        self.pending = None

    def guard(self):
        require(self.current() == self.owner, 'interface ownership changed')
        self.link.inspect(self.owner)

    def prepare(self, channel, line):
        require(channel == 44, 'wrong NetAgent indication port')
        if self.phase in ('prepared', 'sent'):
            self.phase = 'uncertain'
            self.journal('interrupted', self.owner, self.pending.up)
            raise InterfaceError('EIF crossed an outstanding confirmation')
        require(self.phase in ('idle', 'up'), 'interface operation is busy or uncertain')
        update = update_event(line)
        if update:
            transport, operation, operand = update
            require(self.phase == 'up' and self.owner.transport == transport and self.revision < 0xffffffff,
                    'update outside live IMS transport')
            self.phase = 'uncertain'
            self.guard()
            self.revision += 1
            self.journal('applying-' + operation, self.owner, True)
            self.link.update(self.owner, operation, operand, self.guard)
            self.journal('configured-' + operation, self.owner, True)
            self.pending = Confirmation(self.owner, True, operation, operand, self.revision)
            self.phase = 'prepared'
            return
        kind, transport, event = CODEC.parse_interface_event(line)
        require(owned_transport(transport) and kind in ('ifup', 'ifdown'), 'unverified interface event')
        up = kind == 'ifup'
        if up:
            require(self.phase == 'idle' and event.family == 2 and event.address6 == 'fe80::1' and
                    event.reason == '0', 'wrong IPv6 profile or duplicate activation')
            owner = self.current()
            require(isinstance(owner, Receipt) and isinstance(owner.binding, str) and owner.binding and
                    all(type(field) is int for field in (owner.transport, owner.generation, owner.ifindex, owner.namespace)) and
                    owner.namespace > 0 and owner.transport == transport and
                    owner.generation > self.last_generation and owner.ifindex > 1 and
                    owner.gate_closed is True and owner.ordinary_idle is True, 'missing IMS interface authority')
            self.owner = owner
            self.last_generation = owner.generation
        else:
            require(self.phase == 'up' and self.owner.transport == transport and event == '0',
                    'unmatched interface release')
        self.phase = 'uncertain'
        self.guard()
        self.journal('applying', self.owner, up)
        self.link.apply(self.owner, up, self.guard)
        self.journal('configured', self.owner, up)
        self.pending = Confirmation(self.owner, up)
        self.phase = 'prepared'

    def claim(self):
        require(self.phase == 'prepared' and self.pending.operation != 'mtu', 'no unique prepared confirmation')
        self.phase = 'uncertain'
        self.guard()
        self.link.verify(self.owner, self.pending.up)
        self.journal('sending', self.owner, self.pending.up)
        self.guard()
        self.link.verify(self.owner, self.pending.up)
        self.phase = 'sent'
        return self.pending.command()

    def local_mtu(self, pending):
        require(self.phase == 'prepared' and self.pending is pending and pending.operation == 'mtu',
                'not a prepared MTU change')
        self.phase = 'uncertain'
        self.guard()
        self.link.verify(self.owner, True)
        self.journal('verified-mtu', self.owner, True)
        self.pending = None
        self.phase = 'up'

    def rejected(self, channel, pending):
        require(self.phase == 'sent' and channel == 45 and pending is self.pending, 'no matching rejection')
        self.phase = 'uncertain'
        self.guard()
        self.link.verify(self.owner, pending.up)
        self.journal('rejected', self.owner, pending.up)
        self.phase = 'held'

    def reject_withdrawn(self, channel, pending):
        require(self.phase == 'sent' and channel == 45 and pending is self.pending and not pending.up,
                'no matching interface withdrawal')
        self.phase = 'uncertain'
        self.guard()
        self.link.verify(self.owner, False)
        self.journal('rejected', self.owner, False)
        self.journal('withdrawn-unconfirmed', self.owner, False)
        self.pending = None
        self.phase = 'idle'
        self.owner = None

    def complete(self, channel, pending, terminal):
        require(self.phase == 'sent', 'no in-flight confirmation')
        self.phase = 'uncertain'
        require(channel == 45 and pending is self.pending and terminal == 'OK', 'unproven confirmation')
        self.guard()
        self.link.verify(self.owner, pending.up)
        self.journal('confirmed', self.owner, pending.up)
        self.pending = None
        self.phase = 'up' if pending.up else 'idle'
        if not pending.up:
            self.owner = None


class MappedNetAgent(NetAgent):
    """Only accept the next selected IMS transport, never infer ownership from EIF alone."""

    def __init__(self, authority, journal):
        super().__init__(PrivateInterface(), authority, journal)
        self.selected = False

    def indicate(self, channel, line):
        if channel == 2:
            require(line in ('+EDRETRY: "ims"', '+EDRETRY: ""'), 'unknown selection indication')
            if self.phase in ('prepared', 'sent') and self.pending.up:
                self.phase = 'uncertain'
                self.journal('selection-changed', self.owner, True)
                raise InterfaceError('selection crossed an interface activation')
            self.selected = line == '+EDRETRY: "ims"'
            return
        require(channel == 44, 'wrong interface port')
        if self.phase == 'idle':
            kind, transport, event = CODEC.parse_interface_event(line)
            require(self.selected and kind == 'ifup' and event.family == 2 and event.address6 == 'fe80::1' and
                    event.reason == '0', 'missing fresh IMS selection or wrong interface event')
            self.selected = False
            self.current.begin(transport)
        self.prepare(channel, line)

    def complete(self, channel, pending, terminal):
        super().complete(channel, pending, terminal)
        if not pending.up:
            self.phase = 'uncertain'
            self.current.release(pending.owner)
            self.selected = False
            self.phase = 'idle'

    def reject_withdrawn(self, channel, pending):
        owner = pending.owner
        super().reject_withdrawn(channel, pending)
        self.phase = 'uncertain'
        self.current.release(owner)
        self.selected = False
        self.phase = 'idle'
