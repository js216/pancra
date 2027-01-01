#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0
# fakeg7.py --- a fake Dexcom G7 on a Linux Bluetooth adapter
# Copyright 2026 Jakob Kastelic

"""A fake Dexcom G7 that Pancra pairs with, authenticates, and streams from.

    make -C test/fakeg7
    test/fakeg7/fakeg7.py [--state FILE] [--code 1234] [--window 10] ...

It needs BlueZ, python3-dbus and python3-gi, and an adapter this user may
advertise and serve GATT on.

The adapter (BlueZ, over D-Bus) advertises as DXCM.. once per reading, for
--window seconds, and serves the G7's GATT characteristics plus a Device
Information service. Everything said on those characteristics is the
protocol engine's business: build/test/fakeg7/fakeg7 (fakeg7.c, g7.c) runs
as a child, and this script only carries bytes between it and the radio.

The sensor persists in --state: its pairing code, the key its last pairing
derived, whether the phone completed the bond, and its session start. A new
state file starts a new session --age seconds ago (default 2 days, past
warmup). Register the adapter's address in Pancra as a G7 with the same
code; the first connection pairs, later ones reconnect on the saved key.
Pancra listens for a sensor it holds no key for only while its own scan
runs, so keep it on screen through the first reading.

With --bond the G7's characteristics need an encrypted link, as a real
G7's do: the phone pairs at the first write, Android shows its pairing
prompt, and the bond stays in the phone's list of paired devices. Without
it the link is never encrypted and no prompt appears.

Where it differs from a real G7: the certificates and the sensor's own
signature are fillers the phone never inspects (see g7.c).

Readings fall every 300 s of session time, and each opens an advertising
window. A connection is dropped --hold seconds after the phone last wrote,
the way a real sensor ends one once its reading has been fetched.

Log lines, one per event, are prefixed with the wall-clock time:
    BURST n          advertising window n opens
    CONN n lat=S     the phone connected S seconds into window n
    MISS n           window n closed with no connection
    DISC n           the connection ended
    CONN-outside n   a connection outside any window
    STATS ...        the engine's running totals, after each connection
    G7 ...           what the engine did (paired, egv, backfill, refused...)
"""

import argparse
import os
import subprocess
import sys
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.join(HERE, '..', '..', 'build', 'test', 'fakeg7', 'fakeg7')

BUS = 'org.bluez'
GATT_SVC = 'org.bluez.GattService1'
GATT_CHR = 'org.bluez.GattCharacteristic1'
PROPS = 'org.freedesktop.DBus.Properties'
ROOT = '/org/pancra/fakeg7'

G7_SERVICE = 'f8083532-849e-531c-c594-30f1f86a4ea5'
G7_CHRS = {  # name: (UUID, BlueZ flags)
    'ctrl': ('f8083534-849e-531c-c594-30f1f86a4ea5', ['write', 'indicate']),
    'auth': ('f8083535-849e-531c-c594-30f1f86a4ea5', ['write', 'indicate']),
    'data': ('f8083536-849e-531c-c594-30f1f86a4ea5', ['read', 'notify']),
    'round': ('f8083538-849e-531c-c594-30f1f86a4ea5',
              ['write', 'write-without-response', 'notify']),
}
DIS = {  # Device Information: what a 15-day G7 reports
    '00002a24-0000-1000-8000-00805f9b34fb': 'SW14758',        # model
    '00002a26-0000-1000-8000-00805f9b34fb': '63.192.109.41',  # firmware
    '00002a29-0000-1000-8000-00805f9b34fb': 'Dexcom',         # manufacturer
    '00002a25-0000-1000-8000-00805f9b34fb': '0000000000',     # serial
}
PERIOD = 300  # a reading every five minutes of session time (g7.h)
# --bond: a real G7's own characteristics need an encrypted link, so the
# phone's first write to one is refused until it pairs. BlueZ answers that
# write with "insufficient encryption" for these flags.
SECURE = {'write': 'encrypt-write', 'read': 'encrypt-read',
          'notify': 'encrypt-notify', 'indicate': 'encrypt-indicate'}
AGENT = ROOT + '/agent'


def log(*a):
    print(time.strftime('%F %T'), '%.3f' % time.time(), *a, flush=True)


class Chr(dbus.service.Object):
    """One GATT characteristic; `value` for a read-only one."""

    def __init__(self, bus, path, svc, uuid, flags, on_write=None, value=b''):
        super().__init__(bus, path)
        self.path, self.svc, self.uuid, self.flags = path, svc, uuid, flags
        self.on_write, self.value, self.notifying = on_write, value, False

    def props(self):
        return {GATT_CHR: {'UUID': self.uuid, 'Service': dbus.ObjectPath(self.svc),
                           'Flags': dbus.Array(self.flags, signature='s')}}

    @dbus.service.method(GATT_CHR, in_signature='a{sv}', out_signature='ay')
    def ReadValue(self, options):
        return dbus.Array(self.value, signature='y')

    @dbus.service.method(GATT_CHR, in_signature='aya{sv}')
    def WriteValue(self, value, options):
        if self.on_write:
            self.on_write(bytes(value), str(options.get('device', '')))

    @dbus.service.method(GATT_CHR)
    def StartNotify(self):
        self.notifying = True

    @dbus.service.method(GATT_CHR)
    def StopNotify(self):
        self.notifying = False

    @dbus.service.signal(PROPS, signature='sa{sv}as')
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    def send(self, data):
        if not self.notifying:
            log('G7 dropped: %s not subscribed' % self.uuid[:8])
            return
        self.PropertiesChanged(GATT_CHR, {'Value': dbus.Array(data, signature='y')}, [])


class Agent(dbus.service.Object):
    """A pairing agent with no display and no keyboard, so every pairing the
    phone starts is Just Works and accepted. The phone shows its own pairing
    prompt, as for a real G7."""

    IFACE = 'org.bluez.Agent1'

    @dbus.service.method(IFACE)
    def Release(self):
        pass

    @dbus.service.method(IFACE, in_signature='os')
    def AuthorizeService(self, device, uuid):
        pass

    @dbus.service.method(IFACE, in_signature='ou')
    def RequestConfirmation(self, device, passkey):
        log('G7 pairing confirmed', device.split('/')[-1])

    @dbus.service.method(IFACE, in_signature='o')
    def RequestAuthorization(self, device):
        log('G7 pairing authorized', device.split('/')[-1])

    @dbus.service.method(IFACE)
    def Cancel(self):
        log('G7 pairing cancelled')


class App(dbus.service.Object):
    """The GATT application: the G7 service and Device Information."""

    def __init__(self, bus, on_write, bond):
        super().__init__(bus, ROOT)
        self.objs, self.chrs = {}, {}
        g7, dis = ROOT + '/s0', ROOT + '/s1'
        self.objs[g7] = {GATT_SVC: {'UUID': G7_SERVICE, 'Primary': True}}
        self.objs[dis] = {GATT_SVC: {'UUID': '180a', 'Primary': True}}
        for i, (name, (uuid, flags)) in enumerate(G7_CHRS.items()):
            if bond:
                flags = [SECURE.get(f, f) for f in flags]
            c = Chr(bus, '%s/c%d' % (g7, i), g7, uuid, flags,
                    on_write=lambda d, dev, n=name: on_write(n, d, dev))
            self.chrs[name] = c
            self.objs[c.path] = c.props()
        for i, (uuid, text) in enumerate(DIS.items()):
            c = Chr(bus, '%s/c%d' % (dis, i), dis, uuid, ['read'], value=text.encode())
            self.objs[c.path] = c.props()
        self._svcs = [dbus.service.Object(bus, p) for p in (g7, dis)]

    @dbus.service.method('org.freedesktop.DBus.ObjectManager',
                         out_signature='a{oa{sa{sv}}}')
    def GetManagedObjects(self):
        return {dbus.ObjectPath(p): v for p, v in self.objs.items()}


class Adv(dbus.service.Object):
    PATH = ROOT + '/adv'

    def __init__(self, bus, name, interval_ms):
        super().__init__(bus, self.PATH)
        self.name, self.ivl = name, interval_ms

    @dbus.service.method(PROPS, in_signature='s', out_signature='a{sv}')
    def GetAll(self, iface):
        return {'Type': 'peripheral', 'LocalName': self.name,
                'ServiceUUIDs': dbus.Array(['febc'], signature='s'),
                'Includes': dbus.Array([], signature='s'),
                'MinInterval': dbus.UInt32(self.ivl),
                'MaxInterval': dbus.UInt32(self.ivl)}

    @dbus.service.method('org.bluez.LEAdvertisement1')
    def Release(self):
        pass


class FakeG7:
    def __init__(self, a):
        self.a = a
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.bus = dbus.SystemBus()
        hci = '/org/bluez/' + a.adapter
        self.am = dbus.Interface(self.bus.get_object(BUS, hci), 'org.bluez.LEAdvertisingManager1')
        gm = dbus.Interface(self.bus.get_object(BUS, hci), 'org.bluez.GattManager1')
        self.adv = Adv(self.bus, a.name, a.interval)
        self.app = App(self.bus, self.write, a.bond)
        if a.bond:
            self.agent = Agent(self.bus, AGENT)
            agm = dbus.Interface(self.bus.get_object(BUS, '/org/bluez'),
                                 'org.bluez.AgentManager1')
            agm.RegisterAgent(AGENT, 'NoInputNoOutput')
            agm.RequestDefaultAgent(AGENT)
            dbus.Interface(self.bus.get_object(BUS, hci), PROPS).Set(
                'org.bluez.Adapter1', 'Pairable', dbus.Boolean(True))
        gm.RegisterApplication(ROOT, {}, reply_handler=lambda: log('G7 gatt registered'),
                               error_handler=lambda e: sys.exit('gatt: %s' % e))
        start = int(time.time()) - a.age
        self.eng = subprocess.Popen([a.engine, a.state, a.code, str(start)],
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                    text=True, bufsize=1)
        self.pending = b''
        GLib.io_add_watch(self.eng.stdout.fileno(), GLib.IO_IN | GLib.IO_HUP,
                          self.engine_out)
        self.start = self.session_start()
        self.n, self.advertising, self.got, self.t0 = 0, False, False, 0.0
        self.dev, self.hanging, self.since, self.last_write = None, False, 0.0, 0.0
        self.came = {}  # connected device path -> when it connected
        self.bus.add_signal_receiver(self.changed, dbus_interface=PROPS,
                                     signal_name='PropertiesChanged',
                                     path_keyword='path', bus_name=BUS)
        self.bus.add_signal_receiver(self.added, signal_name='InterfacesAdded',
                                     dbus_interface='org.freedesktop.DBus.ObjectManager',
                                     bus_name=BUS)
        log('G7 %s, code %s, session start %d, window %gs, hold %gs%s' %
            (a.name, a.code, self.start, a.window, a.hold, ', bonding' if a.bond else ''))
        self.k = int((time.time() - self.start - a.offset) // PERIOD) + 1
        self.schedule()
        GLib.timeout_add(500, self.idle_check)

    # ---- the engine ----

    def session_start(self):
        """The session start the engine is using: from the state file."""
        for _ in range(50):
            try:
                with open(self.a.state) as f:
                    for line in f:
                        k, _, v = line.partition(' ')
                        if k == 'start':
                            return int(v)
            except OSError:
                pass
            time.sleep(0.1)
        sys.exit('fakeg7: no session start in %s' % self.a.state)

    def tell(self, line):
        self.eng.stdin.write(line + '\n')
        self.eng.stdin.flush()

    def write(self, name, data, dev):
        """A write from `dev`. The first one of a connection is what makes a
        device the phone: the host's other programs connect out to their own
        peripherals, and only the phone writes to the G7's characteristics."""
        if not self.dev:
            self.phone(dev)
        elif dev != self.dev:
            log('G7 ignored a write from a second central', dev.split('/')[-1])
            return
        self.last_write = time.time()
        self.tell('write %s %s' % (name, data.hex()))

    def engine_out(self, fd, cond):
        """Every complete line the engine has written, in order. The pipe is
        read raw: a buffered reader would keep lines the watch never wakes
        for again."""
        chunk = os.read(fd, 65536)
        if not chunk:
            sys.exit('fakeg7: the engine exited')
        self.pending += chunk
        *lines, self.pending = self.pending.split(b'\n')
        for line in lines:
            verb, _, rest = line.decode().partition(' ')
            if verb == 'notify':
                name, _, hexdata = rest.partition(' ')
                self.app.chrs[name].send(bytes.fromhex(hexdata))
            elif verb == 'log':
                log('G7', rest)
            elif verb == 'stats':
                log('STATS', rest)
        return True

    # ---- advertising ----

    def schedule(self):
        """The window for reading self.k: just after it, on the wall clock.
        Counting readings, not deriving them from the time a timer fired,
        keeps one window per reading when GLib fires a little early."""
        at = self.start + self.k * PERIOD + self.a.offset
        GLib.timeout_add(max(0, int((at - time.time()) * 1000)), self.burst)

    def burst(self):
        self.n += 1
        self.got, self.t0 = False, time.time()
        if self.dev:
            log('BURST', self.n, '(already connected)')
        else:
            self.adv_on()
            log('BURST', self.n)
            GLib.timeout_add(int(self.a.window * 1000), self.window_over, self.n)
        self.k += 1
        self.schedule()
        return False

    def adv_on(self, tries=3):
        self.advertising = True

        def err(e):
            log('G7 advertising error', e)
            try:
                self.am.UnregisterAdvertisement(Adv.PATH)
            except dbus.DBusException:
                pass
            if tries > 0 and self.advertising:
                GLib.timeout_add(150, lambda: (self.adv_on(tries - 1), False)[1])
        self.am.RegisterAdvertisement(Adv.PATH, {}, reply_handler=lambda: None,
                                      error_handler=err)

    def adv_off(self):
        if self.advertising:
            self.advertising = False
            try:
                self.am.UnregisterAdvertisement(Adv.PATH)
            except dbus.DBusException as e:
                log('G7 unregister', e)

    def window_over(self, n):
        self.adv_off()
        if n == self.n and not self.got:
            log('MISS', n)
        return False

    # ---- connections ----

    def changed(self, iface, ch, inv, path=None):
        if iface != 'org.bluez.Device1' or 'Connected' not in ch:
            return
        if ch['Connected']:
            self.came[path] = time.time()
            return
        self.came.pop(path, None)
        if path == self.dev:
            self.dev = None
            log('DISC', self.n)
            self.tell('disconnect')

    def added(self, path, ifaces):
        """A phone on a fresh random address appears as a new device object
        that is already connected: no PropertiesChanged ever says so."""
        if 'org.bluez.Device1' in ifaces:
            self.changed('org.bluez.Device1', ifaces['org.bluez.Device1'], [], path=path)

    def phone(self, path):
        """`path` is the phone: start the engine's connection. Its latency is
        counted from when the device connected, which comes a moment before
        its first write."""
        now = time.time()
        came = self.came.get(path, now)
        self.dev, self.hanging = path, False
        self.since = self.last_write = now
        if self.advertising and not self.got:
            self.got = True
            log('CONN', self.n, 'lat=%.2f' % (came - self.t0), path.split('/')[-1])
            self.adv_off()
        else:
            log('CONN-outside', self.n)
        self.tell('connect')

    def hang_up(self, path):
        try:
            dbus.Interface(self.bus.get_object(BUS, path), 'org.bluez.Device1').Disconnect()
        except dbus.DBusException as e:
            log('G7 disconnect', e)

    def idle_check(self):
        """Hang up once the phone has gone quiet, or after --max seconds."""
        if self.dev and not self.hanging and (
                time.time() - self.last_write > self.a.hold or
                time.time() - self.since > self.a.max):
            self.hanging = True
            self.hang_up(self.dev)
        return True


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('--state', default=os.path.expanduser('~/fakeg7.state'),
                   help='the sensor\'s persisted state (default ~/fakeg7.state)')
    p.add_argument('--code', default='1234', help='pairing code, for a new state file')
    p.add_argument('--age', type=int, default=2 * 86400,
                   help='session age in seconds, for a new state file')
    p.add_argument('--name', default='DXCMfk', help='advertised name')
    p.add_argument('--window', type=float, default=10, help='advertising window, s')
    p.add_argument('--offset', type=float, default=2,
                   help='seconds after each reading the window opens')
    p.add_argument('--hold', type=float, default=4,
                   help='hang up this long after the phone last wrote, s')
    p.add_argument('--max', type=float, default=60, help='longest connection, s')
    p.add_argument('--interval', type=int, default=100, help='advertising interval, ms')
    p.add_argument('--bond', action='store_true',
                   help='require an encrypted link, so the phone bonds')
    p.add_argument('--adapter', default='hci0')
    p.add_argument('--engine', default=ENGINE)
    FakeG7(p.parse_args())
    GLib.MainLoop().run()


if __name__ == '__main__':
    main()
