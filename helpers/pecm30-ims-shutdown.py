#!/usr/bin/env python3
"""Quiesce the native PECM30 IMS owner before standard modem disable; default is an offline plan."""

import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time


SPEC = importlib.util.spec_from_file_location('pecm30_identity', Path(__file__).with_name('pecm30-identity.py'))
IDENTITY = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = IDENTITY
SPEC.loader.exec_module(IDENTITY)
SERVICE = 'org.freedesktop.ModemManager1'
ROOT_PATH = '/org/freedesktop/ModemManager1'
MODEM = SERVICE + '.Modem'
IMS = MODEM + '.Pecm30.Ims'
BUS = 'org.freedesktop.DBus'


def unique_fields(pairs):
    fields = {}
    for key, value in pairs:
        if key in fields:
            raise ValueError('duplicate D-Bus JSON field')
        fields[key] = value
    return fields


def decode(output):
    if len(output) > 4 * 1024 * 1024:
        raise ValueError('D-Bus result exceeds size bound')
    return json.loads(output, object_pairs_hook=unique_fields)


def typed(value, signature):
    if not isinstance(value, dict) or set(value) != {'type', 'data'} or value['type'] != signature:
        raise ValueError('missing or unexpected D-Bus signature: ' + signature)
    data = value['data']
    expected = {'s': str, 'u': int, 't': int, 'b': bool, 'a{sv}': dict, 'a{oa{sa{sv}}}': dict}
    if signature not in expected or type(data) is not expected[signature]:
        raise ValueError('invalid D-Bus value shape')
    if signature in ('u', 't') and not 0 <= data < (1 << (32 if signature == 'u' else 64)):
        raise ValueError('invalid D-Bus unsigned value')
    return data


def result_value(result, signature):
    if not isinstance(result, dict) or set(result) != {'type', 'data'} or result['type'] != signature:
        raise ValueError('unexpected D-Bus method result signature')
    if not isinstance(result['data'], list) or len(result['data']) != 1:
        raise ValueError('expected exactly one D-Bus result')
    return typed({'type': signature, 'data': result['data'][0]}, signature)


def discover(result):
    objects = result_value(result, 'a{oa{sa{sv}}}')
    matches = []
    for path, interfaces in objects.items():
        if not isinstance(interfaces, dict):
            raise ValueError('invalid ObjectManager interface map')
        if MODEM not in interfaces:
            continue
        properties = interfaces[MODEM]
        if not isinstance(properties, dict):
            raise ValueError('invalid modem property map')
        if typed(properties.get('Device'), 's') == 'pecm30-modem':
            matches.append((path, interfaces))
    if len(matches) != 1:
        raise ValueError('native PECM30 UID is absent or ambiguous')
    path, interfaces = matches[0]
    if (not re.fullmatch(re.escape(ROOT_PATH) + r'/Modem/[0-9]+', path) or
            typed(interfaces[MODEM].get('Plugin'), 's') != 'PECM30' or
            not isinstance(interfaces.get(IMS), dict)):
        raise ValueError('target plugin, object path or native IMS interface mismatch')
    return path


def status_generation(result, *, clean=False):
    status = result_value(result, 'a{sv}')
    generation = typed(status.get('api-generation'), 't')
    quiescing = typed(status.get('shutdown-requested'), 'b')
    if not generation:
        raise ValueError('invalid IMS API generation')
    if clean:
        speech = typed(status.get('speech-audio'), 'a{sv}')
        attached = typed(speech.get('backend-attached'), 'b')
        platform = typed(speech.get('cold-platform'), 'a{sv}')
        platform_state = typed(platform.get('state'), 's')
        if (not typed(speech.get('shutdown-requested'), 'b') or not typed(speech.get('start-inhibited'), 'b') or
                typed(speech.get('operation-pending'), 'b') or typed(speech.get('audio-ready'), 'b') or
                typed(speech.get('phase'), 's') != ('idle' if attached else 'unconfigured') or
                typed(speech.get('channel-retired'), 'b') != attached or
                typed(speech.get('normal-channel-release-supported'), 'b') != attached or
                (attached and platform_state not in ('bound', 'claimed-idle')) or
                (not attached and platform_state != 'passive') or
                (typed(speech.get('attempted'), 'b') and (not attached or not typed(speech.get('call-quiet-known'), 'b')))):
            raise ValueError('speech shutdown lacks idle, terminal release or passive ownership proof')
        configuration = typed(status.get('configuration-control'), 'a{sv}')
        bearer = typed(status.get('bearer-control'), 'a{sv}')
        mode = typed(configuration.get('mode'), 's')
        notification_unknown = typed(bearer.get('notification-mode-uncertain'), 'b')
        subscription_attempted = typed(bearer.get('subscription-attempted'), 'b')
        if (not quiescing or mode not in ('passive', 'stopped') or
                typed(configuration.get('durable-intent'), 'b') or
                typed(configuration.get('command-pending'), 'b') or
                typed(configuration.get('configuration-accepted'), 'b') or
                typed(bearer.get('mode'), 'u') != 0 or typed(bearer.get('queued'), 'u') or
                typed(bearer.get('write-pending'), 'b') or
                typed(bearer.get('durable-intent'), 'b') or
                (notification_unknown and subscription_attempted)):
            raise ValueError('native IMS cleanup is not proven complete')
    return generation


def read_identity(pid):
    if os.geteuid() != 0 or type(pid) is not int or pid <= 1:
        raise ValueError('root and the explicit systemd MAINPID are required')
    boot = Path('/proc/sys/kernel/random/boot_id').read_text().strip()
    if not re.fullmatch(r'[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}', boot):
        raise ValueError('invalid boot identity')
    try:
        IDENTITY.read_serial()
    except IDENTITY.IdentityError as error:
        raise ValueError('phone serial identity is unavailable or ambiguous') from error
    process = Path('/proc') / str(pid)
    fields = (process / 'stat').read_text().rsplit(')', 1)
    if len(fields) != 2 or not fields[0].startswith(str(pid) + ' ('):
        raise ValueError('invalid MAINPID stat')
    fields = fields[1].split()
    if len(fields) < 20 or fields[0] in ('Z', 'X') or not fields[19].isdigit() or int(fields[19]) <= 0:
        raise ValueError('MAINPID is dead or has no valid starttime')
    executable = os.readlink(process / 'exe')
    if executable != '/usr/bin/ModemManager' or process.stat().st_uid != 0:
        raise ValueError('MAINPID is not the root ModemManager executable')
    return boot, pid, int(fields[19])


class Shutdown:
    def __init__(self, pid):
        self.pid = pid
        self.identity = read_identity(pid)
        self.deadline = time.monotonic() + 110
        self.owner = self.lookup_owner()
        self.check_owner()

    def call(self, destination, path, interface, method, *arguments, timeout=10):
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise ValueError('IMS pre-shutdown total deadline expired')
        timeout = min(timeout, remaining)
        command = ['/usr/bin/busctl', '--system', '--json=short', '--timeout=' + str(timeout) + 's',
                   'call', destination, path, interface, method, *arguments]
        environment = {key: value for key, value in os.environ.items()
                       if not key.startswith(('DBUS_', 'SYSTEMD_BUS_', 'SYSTEMD_HOST', 'SYSTEMD_MACHINE', 'SYSTEMD_SCOPE'))}
        environment['LC_ALL'] = 'C'
        completed = subprocess.run(command, env=environment, text=True, capture_output=True,
                                   timeout=timeout, check=True)
        if not completed.stdout.strip() and method == 'Enable':
            return None
        return decode(completed.stdout)

    def lookup_owner(self):
        owner = result_value(self.call(BUS, '/org/freedesktop/DBus', BUS, 'GetNameOwner', 's', SERVICE), 's')
        if not re.fullmatch(r':[0-9]+\.[0-9]+', owner):
            raise ValueError('invalid unique manager bus owner')
        return owner

    def check_owner(self):
        if read_identity(self.pid) != self.identity or self.lookup_owner() != self.owner:
            raise ValueError('boot, MAINPID or unique manager owner changed')
        owner_pid = result_value(self.call(BUS, '/org/freedesktop/DBus', BUS,
                                          'GetConnectionUnixProcessID', 's', self.owner), 'u')
        if owner_pid != self.pid or read_identity(self.pid) != self.identity:
            raise ValueError('manager bus owner is not the bound MAINPID')

    def target(self):
        return discover(self.call(self.owner, ROOT_PATH, 'org.freedesktop.DBus.ObjectManager', 'GetManagedObjects'))

    def execute(self):
        path = self.target()
        generation = status_generation(self.call(self.owner, path, IMS, 'GetStatus'))
        self.check_owner()
        if self.target() != path:
            raise ValueError('target object was replaced before quiescence')
        if status_generation(self.call(self.owner, path, IMS, 'PrepareShutdown', timeout=45), clean=True) != generation:
            raise ValueError('IMS API generation changed during quiescence')
        self.check_owner()
        if self.target() != path:
            raise ValueError('target object changed during quiescence')
        if status_generation(self.call(self.owner, path, IMS, 'GetStatus'), clean=True) != generation:
            raise ValueError('IMS cleanup generation changed before disable')
        self.check_owner()
        self.call(self.owner, path, MODEM, 'Enable', 'b', 'false', timeout=45)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--execute', action='store_true')
    parser.add_argument('--expect-main-pid', type=int)
    arguments = parser.parse_args(argv)
    if not arguments.execute:
        print(json.dumps({'execute': False, 'sequence': ['bind-identity-and-unique-owner',
              'discover-native-UID', 'GetStatus', 'PrepareShutdown', 'revalidate-clean-generation', 'Enable(false)'],
              'starts_ims': False, 'ordinary_data': False, 'retries': 0}))
        return 0
    try:
        Shutdown(arguments.expect_main_pid).execute()
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        print(json.dumps({'disabled': False, 'error': type(error).__name__,
                          'detail': str(error) if isinstance(error, ValueError) else 'identity or D-Bus command failed; no retry'}))
        return 1
    print(json.dumps({'disabled': True, 'ims_cleanup': 'native-quiesced', 'retries': 0}))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
