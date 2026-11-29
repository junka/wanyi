#!/usr/bin/env python3
"""A mock BlueZ with an iPhone behind it, for testing wanyi_ancs without radios.

Owns org.bluez on the session bus and implements what the glasses' BlueZ
backend uses (platform/linux/bluez_ancs.cpp):

  ObjectManager.GetManagedObjects / InterfacesAdded / InterfacesRemoved
  Adapter1 (Powered, Pairable), LEAdvertisingManager1, AgentManager1
  Device1 (Connected, Paired, ServicesResolved; Pair, Disconnect)
  GattService1 / GattCharacteristic1 for ANCS: AcquireNotify (a SEQPACKET
  socket per characteristic), WriteValue on the Control Point

The iPhone: connects once the glasses advertise (soliciting ANCS); ANCS is
hidden until the link is paired (Pair asks the glasses' agent to confirm a
code); after subscribing it replays what is on the phone (PreExisting),
posts a script of notifications, answers Control Point requests in 20-byte
packets, fails a request for a removed notification with ATT error 0xA2,
drops the link once and reconnects (bonded). Then it exits.

Run: dbus-run-session -- sh -c 'python3 mock_bluez.py & wanyi_ancs --session-bus'
"""

import os
import socket
import struct
import sys

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

ANCS = "7905f431-b5ce-4e99-a40f-4b1e122d00d0"
NS = "9fbf120d-6301-42d9-8c58-25e699a21dbd"
CP = "69d1d8f3-45e1-49a8-9821-9bbdfdaad9d9"
DS = "22eac6e9-24d6-4bb5-be44-b36ace7c7bfb"
ADAPTER = "/org/bluez/hci0"
DEVICE = ADAPTER + "/dev_A4_C3_F0_11_22_33"
MTU = 23  # ATT MTU; notifications carry MTU - 3 = 20 bytes

PROPS = "org.freedesktop.DBus.Properties"
OM = "org.freedesktop.DBus.ObjectManager"


def log(*args):
    print("[mock-bluez]", *args, file=sys.stderr, flush=True)


class Failed(dbus.DBusException):
    _dbus_error_name = "org.bluez.Error.Failed"


class NotPermitted(dbus.DBusException):
    _dbus_error_name = "org.bluez.Error.NotPermitted"


class Obj(dbus.service.Object):
    def __init__(self, bus, path, iface, props):
        super().__init__(bus, path)
        self.path, self.iface, self.props = path, iface, props

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v")
    def Get(self, iface, name):
        return self.props[name]

    @dbus.service.method(PROPS, in_signature="s", out_signature="a{sv}")
    def GetAll(self, iface):
        return self.props

    @dbus.service.method(PROPS, in_signature="ssv")
    def Set(self, iface, name, value):
        self.props[name] = value
        self.PropertiesChanged(self.iface, {name: value}, [])

    @dbus.service.signal(PROPS, signature="sa{sv}as")
    def PropertiesChanged(self, iface, changed, invalidated):
        pass

    def update(self, **changed):
        self.props.update(changed)
        self.PropertiesChanged(self.iface, changed, [])


class Root(dbus.service.Object):
    def __init__(self, bus, world):
        super().__init__(bus, "/")
        self.world = world

    @dbus.service.method(OM, out_signature="a{oa{sa{sv}}}")
    def GetManagedObjects(self):
        return {o.path: {o.iface: o.props} for o in self.world.objects.values()}

    @dbus.service.signal(OM, signature="oa{sa{sv}}")
    def InterfacesAdded(self, path, ifaces):
        pass

    @dbus.service.signal(OM, signature="oas")
    def InterfacesRemoved(self, path, ifaces):
        pass


class AgentManager(dbus.service.Object):
    def __init__(self, bus, world):
        super().__init__(bus, "/org/bluez")
        self.world = world

    @dbus.service.method("org.bluez.AgentManager1", in_signature="os", sender_keyword="sender")
    def RegisterAgent(self, path, capability, sender=None):
        self.world.agent = (sender, path)
        log("agent", path, capability)

    @dbus.service.method("org.bluez.AgentManager1", in_signature="o")
    def RequestDefaultAgent(self, path):
        pass


class Adapter(Obj):
    def __init__(self, bus, world):
        super().__init__(bus, ADAPTER, "org.bluez.Adapter1",
                         {"Powered": dbus.Boolean(False), "Pairable": dbus.Boolean(False), "Address": "00:11:22:33:44:55"})
        self.world = world

    @dbus.service.method("org.bluez.LEAdvertisingManager1", in_signature="oa{sv}", sender_keyword="sender")
    def RegisterAdvertisement(self, path, options, sender=None):
        adv = dbus.Interface(self.world.bus.get_object(sender, path), PROPS)
        kind = adv.Get("org.bluez.LEAdvertisement1", "Type")
        uuids = [str(u).lower() for u in adv.Get("org.bluez.LEAdvertisement1", "SolicitUUIDs")]
        name = adv.Get("org.bluez.LEAdvertisement1", "LocalName")
        appearance = int(adv.Get("org.bluez.LEAdvertisement1", "Appearance"))
        log("advertising", kind, name, uuids, hex(appearance))
        self.world.check(kind == "peripheral" and ANCS in uuids and appearance == 0x01C0,
                         "advertisement: connectable, solicits ANCS, eye-glasses")
        self.world.advertising = True
        GLib.timeout_add(300, self.world.phone_connects)

    @dbus.service.method("org.bluez.LEAdvertisingManager1", in_signature="o")
    def UnregisterAdvertisement(self, path):
        self.world.advertising = False
        log("advertising stopped")


class Device(Obj):
    def __init__(self, bus, world):
        super().__init__(bus, DEVICE, "org.bluez.Device1",
                         {"Address": "A4:C3:F0:11:22:33", "Name": "iPhone", "Adapter": dbus.ObjectPath(ADAPTER),
                          "Connected": dbus.Boolean(False), "Paired": dbus.Boolean(False),
                          "ServicesResolved": dbus.Boolean(False)})
        self.world = world

    @dbus.service.method("org.bluez.Device1", async_callbacks=("ok", "err"))
    def Pair(self, ok, err):
        sender, path = self.world.agent
        agent = dbus.Interface(self.world.bus.get_object(sender, path), "org.bluez.Agent1")
        log("pairing: asking the agent to confirm 482913")

        def confirmed(*_):
            self.update(Paired=dbus.Boolean(True))
            self.world.pairs += 1
            ok()
            GLib.timeout_add(200, self.world.add_ancs)  # iOS: Service Changed after encryption

        agent.RequestConfirmation(dbus.ObjectPath(DEVICE), dbus.UInt32(482913),
                                  reply_handler=confirmed, error_handler=lambda e: err(Failed(str(e))))

    @dbus.service.method("org.bluez.Device1")
    def Disconnect(self):
        self.world.phone_drops()


class Char(Obj):
    def __init__(self, bus, world, path, uuid, service):
        super().__init__(bus, path, "org.bluez.GattCharacteristic1",
                         {"UUID": uuid, "Service": dbus.ObjectPath(service),
                          "Flags": dbus.Array(["notify"] if uuid != CP else ["write"], signature="s")})
        self.world, self.uuid, self.sock = world, uuid, None

    @dbus.service.method("org.bluez.GattCharacteristic1", in_signature="a{sv}", out_signature="hq")
    def AcquireNotify(self, options):
        if not self.world.device.props["Paired"]:
            raise NotPermitted("Insufficient Authentication")
        ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.sock = ours
        self.world.subscribed.append(self.uuid)
        log("subscribed", "NS" if self.uuid == NS else "DS")
        if self.uuid == NS:
            self.world.check(DS in self.world.subscribed, "Data Source subscribed before Notification Source")
            GLib.timeout_add(100, self.world.ready)
        fd = os.dup(theirs.fileno())
        theirs.close()
        return dbus.types.UnixFd(fd), dbus.UInt16(MTU)

    @dbus.service.method("org.bluez.GattCharacteristic1", in_signature="aya{sv}")
    def WriteValue(self, value, options):
        self.world.control_point(bytes(value), str(options.get("type", "")))

    def notify(self, data):
        if self.sock is not None:
            try:
                self.sock.send(data)
            except OSError:
                self.sock = None


class World:
    def __init__(self, bus):
        self.bus = bus
        self.objects = {}
        self.agent = None
        self.advertising = False
        self.subscribed = []
        self.live = {}  # uid -> (category, flags, app, title, message)
        self.next_uid = 1
        self.pairs = 0
        self.connections = 0
        self.failures = 0
        self.root = Root(bus, self)
        AgentManager(bus, self)
        self.adapter = Adapter(bus, self)
        self.objects[ADAPTER] = self.adapter
        self.device = Device(bus, self)
        self.ns = self.cp = self.ds = None

    def check(self, ok, what):
        log(("ok   " if ok else "FAIL ") + what)
        if not ok:
            self.failures += 1

    # ---------------------------------------------------------------- link

    def phone_connects(self):
        if not self.advertising:
            return False
        self.connections += 1
        bonded = bool(self.device.props["Paired"])
        log("iPhone connects", "(bonded)" if bonded else "(new)")
        if DEVICE not in self.objects:
            self.objects[DEVICE] = self.device
            self.device.props.update(Connected=dbus.Boolean(True), ServicesResolved=dbus.Boolean(True))
            self.root.InterfacesAdded(DEVICE, {self.device.iface: self.device.props})
        else:
            self.device.update(Connected=dbus.Boolean(True), ServicesResolved=dbus.Boolean(True))
        if bonded:
            self.add_ancs()
        return False

    def phone_drops(self):
        log("iPhone drops the link")
        self.remove_ancs()
        self.subscribed = []
        self.device.update(Connected=dbus.Boolean(False), ServicesResolved=dbus.Boolean(False))

    def add_ancs(self):
        if self.ns is not None:
            return False
        svc_path = DEVICE + "/service0040"
        svc = Obj(self.bus, svc_path, "org.bluez.GattService1",
                  {"UUID": ANCS, "Device": dbus.ObjectPath(DEVICE), "Primary": dbus.Boolean(True)})
        self.objects[svc_path] = svc
        self.root.InterfacesAdded(svc_path, {svc.iface: svc.props})
        for name, uuid, n in (("ns", NS, 41), ("cp", CP, 44), ("ds", DS, 46)):
            path = svc_path + "/char%04x" % n
            ch = Char(self.bus, self, path, uuid, svc_path)
            self.objects[path] = ch
            setattr(self, name, ch)
            self.root.InterfacesAdded(path, {ch.iface: ch.props})
        log("ANCS service visible")
        return False

    def remove_ancs(self):
        for path in [p for p in self.objects if p.startswith(DEVICE + "/")]:
            obj = self.objects.pop(path)
            if isinstance(obj, Char) and obj.sock is not None:
                obj.sock.close()
            obj.remove_from_connection()
            self.root.InterfacesRemoved(path, [obj.iface])
        self.ns = self.cp = self.ds = None

    # ---------------------------------------------------------------- ANCS

    def source(self, event, uid, category, flags):
        if self.ns is not None:
            self.ns.notify(struct.pack("<BBBBI", event, flags, category, len(self.live), uid))

    def post(self, category, app, title, message, flags=0):
        uid = self.next_uid
        self.next_uid += 1
        self.live[uid] = (category, flags, app, title, message)
        self.source(0, uid, category, flags)
        return uid

    def remove(self, uid):
        category, flags, *_ = self.live.pop(uid)
        self.source(2, uid, category, flags)

    def control_point(self, data, write_type):
        if write_type != "request":
            self.check(False, "Control Point written with a request (acknowledged write)")
        if data[0] == 0:
            uid = struct.unpack_from("<I", data, 1)[0]
            if uid not in self.live:
                log("Control Point: uid", uid, "is gone -> ATT error 0xa2")
                raise Failed("Operation failed with ATT error: 0xa2")
            category, flags, app, title, message = self.live[uid]
            out = bytearray(data[:5])
            i = 5
            while i < len(data):
                attr = data[i]
                i += 1
                limit = 0xFFFF
                if attr in (1, 2, 3):
                    limit = struct.unpack_from("<H", data, i)[0]
                    i += 2
                value = {0: app, 1: title, 2: "", 3: message}.get(attr, "").encode()[:limit]
                out += struct.pack("<BH", attr, len(value)) + value
            self.data(out)
        elif data[0] == 1:
            end = data.index(0, 1)
            app = data[1:end].decode()
            name = {"com.tencent.xin": "微信", "com.apple.MobileSMS": "信息", "com.apple.mobilephone": "电话"}.get(app, app)
            value = name.encode()
            self.data(bytes(data[:end + 1]) + struct.pack("<BH", 0, len(value)) + value)

    def data(self, payload):
        def send():
            for at in range(0, len(payload), MTU - 3):
                self.ds.notify(payload[at:at + MTU - 3])
            return False
        GLib.idle_add(send)  # after the write is acknowledged, as on a real link

    # -------------------------------------------------------------- script

    def ready(self):
        if self.connections == 1:
            log("--- first connection: replay, then the script")
            for uid, (category, flags, *_rest) in list(self.live.items()):
                self.source(0, uid, category, flags | 4)  # PreExisting
            steps = [
                (300, lambda: self.post(4, "com.tencent.xin", "张三", "晚上一起吃饭吗，七点老地方见")),
                (300, lambda: self.post(4, "com.apple.MobileSMS", "10690000", "双十一大促，全场五折，回T退订")),
                (300, lambda: self.post(4, "com.apple.MobileSMS", "95588", "您的验证码是 386521，5 分钟内有效")),
                (300, self.call),
                (2500, self.gone),
                (500, self.phone_drops),  # the glasses advertise again; the bonded iPhone reconnects
            ]
        else:
            log("--- reconnected (bonded)")
            steps = [(300, lambda: self.post(4, "com.tencent.xin", "李四", "我到楼下了")), (1500, self.finish)]
        t = 0
        for delay, fn in steps:
            t += delay
            GLib.timeout_add(t, lambda fn=fn: (fn(), False)[1])
        return False

    def call(self):
        uid = self.post(1, "com.apple.mobilephone", "妈妈", "来电", flags=8 | 16)
        GLib.timeout_add(1500, lambda: (self.remove(uid), False)[1])

    def gone(self):
        uid = self.post(4, "com.tencent.xin", "撤回", "这条马上撤回")
        self.remove(uid)  # removed before the glasses can ask for it

    def finish(self):
        self.check(self.pairs == 1, "paired once; the bond is reused on reconnect")
        self.check(self.connections == 2, "two connections")
        log("done, failures:", self.failures)
        GLib.timeout_add(300, lambda: loop.quit())


if __name__ == "__main__":
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    name = dbus.service.BusName("org.bluez", bus)
    world = World(bus)
    # A notification already on the phone before the glasses connect.
    world.live[world.next_uid] = (4, 0, "com.tencent.xin", "昨天", "旧消息")
    world.next_uid += 1
    loop = GLib.MainLoop()
    GLib.timeout_add(30000, lambda: (log("timeout"), loop.quit()))
    loop.run()
    sys.exit(1 if world.failures else 0)
