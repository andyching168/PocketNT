#!/usr/bin/env python3
"""Native GNOME StatusNotifierItem (AppIndicator) + DBusMenu + Desktop Notification bridge for PocketNT."""
import os
import sys
import gi

gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib

SNI_XML = """
<node>
  <interface name="org.kde.StatusNotifierItem">
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="WindowId" type="i" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconThemePath" type="s" access="read"/>
    <property name="OverlayIconName" type="s" access="read"/>
    <property name="AttentionIconName" type="s" access="read"/>
    <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <method name="ContextMenu">
      <arg name="x" type="i" direction="in"/>
      <arg name="y" type="i" direction="in"/>
    </method>
    <method name="Activate">
      <arg name="x" type="i" direction="in"/>
      <arg name="y" type="i" direction="in"/>
    </method>
    <method name="SecondaryActivate">
      <arg name="x" type="i" direction="in"/>
      <arg name="y" type="i" direction="in"/>
    </method>
    <method name="Scroll">
      <arg name="delta" type="i" direction="in"/>
      <arg name="orientation" type="s" direction="in"/>
    </method>
    <signal name="NewTitle"/>
    <signal name="NewIcon"/>
    <signal name="NewAttentionIcon"/>
    <signal name="NewOverlayIcon"/>
    <signal name="NewToolTip"/>
    <signal name="NewStatus">
      <arg name="status" type="s"/>
    </signal>
  </interface>
</node>
"""

MENU_XML = """
<node>
  <interface name="com.canonical.dbusmenu">
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
    <method name="GetLayout">
      <arg name="parentId" type="i" direction="in"/>
      <arg name="recursionDepth" type="i" direction="in"/>
      <arg name="propertyNames" type="as" direction="in"/>
      <arg name="revision" type="u" direction="out"/>
      <arg name="layout" type="(ia{sv}av)" direction="out"/>
    </method>
    <method name="GetGroupProperties">
      <arg name="ids" type="ai" direction="in"/>
      <arg name="propertyNames" type="as" direction="in"/>
      <arg name="properties" type="a(ia{sv})" direction="out"/>
    </method>
    <method name="GetProperty">
      <arg name="id" type="i" direction="in"/>
      <arg name="name" type="s" direction="in"/>
      <arg name="value" type="v" direction="out"/>
    </method>
    <method name="Event">
      <arg name="id" type="i" direction="in"/>
      <arg name="eventId" type="s" direction="in"/>
      <arg name="data" type="v" direction="in"/>
      <arg name="timestamp" type="u" direction="in"/>
    </method>
    <method name="AboutToShow">
      <arg name="id" type="i" direction="in"/>
      <arg name="needUpdate" type="b" direction="out"/>
    </method>
  </interface>
</node>
"""


class TrayBridge:
    def __init__(self, app_id: str, title: str):
        self.app_id = app_id or "pocketnt-line"
        self.icon_name = self.app_id
        self.title = title or "LINE"
        self.tip = self.title
        self.status = "Passive"
        self.registered = False
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.bus_name = f"org.kde.StatusNotifierItem-{os.getpid()}-1"
        self.notif_ids = set()
        self.loop = GLib.MainLoop()

        self.bus.signal_subscribe(
            "org.freedesktop.Notifications",
            "org.freedesktop.Notifications",
            "ActionInvoked",
            "/org/freedesktop/Notifications",
            None,
            Gio.DBusSignalFlags.NONE,
            self._on_notif_action,
            None,
        )

        sni_info = Gio.DBusNodeInfo.new_for_xml(SNI_XML).interfaces[0]
        menu_info = Gio.DBusNodeInfo.new_for_xml(MENU_XML).interfaces[0]

        self.bus.register_object(
            "/StatusNotifierItem", sni_info,
            self._sni_call, self._sni_get_prop, None
        )
        self.bus.register_object(
            "/MenuBar", menu_info,
            self._menu_call, self._menu_get_prop, None
        )
        Gio.bus_own_name_on_connection(
            self.bus, self.bus_name, Gio.BusNameOwnerFlags.NONE,
            self._on_name_acquired, None
        )

    def _on_name_acquired(self, _conn, _name):
        if self.status == "Active":
            self._register_watcher()

    def _register_watcher(self):
        if self.registered:
            return
        try:
            self.bus.call_sync(
                "org.kde.StatusNotifierWatcher",
                "/StatusNotifierWatcher",
                "org.kde.StatusNotifierWatcher",
                "RegisterStatusNotifierItem",
                GLib.Variant("(s)", (self.bus_name,)),
                None, Gio.DBusCallFlags.NONE, 2000, None,
            )
            self.registered = True
        except Exception:
            pass

    def _emit_cmd(self, cmd: str):
        try:
            sys.stdout.write(cmd + "\n")
            sys.stdout.flush()
        except Exception:
            pass

    def _sni_call(self, _conn, _sender, _path, _iface, method, _params, inv):
        if method in ("Activate", "SecondaryActivate"):
            self._emit_cmd("activate")
        inv.return_value(None)

    def _sni_get_prop(self, _conn, _sender, _path, _iface, prop):
        if prop == "Category":
            return GLib.Variant("s", "Communications")
        if prop == "Id":
            return GLib.Variant("s", self.app_id)
        if prop == "Title":
            return GLib.Variant("s", self.title)
        if prop == "Status":
            return GLib.Variant("s", self.status)
        if prop == "WindowId":
            return GLib.Variant("i", 0)
        if prop == "IconName":
            return GLib.Variant("s", self.icon_name)
        if prop == "IconThemePath":
            return GLib.Variant("s", os.path.expanduser("~/.local/share/icons"))
        if prop in ("OverlayIconName", "AttentionIconName"):
            return GLib.Variant("s", "")
        if prop == "ToolTip":
            return GLib.Variant("(sa(iiay)ss)", (self.icon_name, [], self.title, self.tip))
        if prop == "ItemIsMenu":
            return GLib.Variant("b", False)
        if prop == "Menu":
            return GLib.Variant("o", "/MenuBar")
        return None

    def _menu_items(self):
        return [
            GLib.Variant("(ia{sv}av)", (1, {
                "label": GLib.Variant("s", f"開啟 {self.title}"),
                "enabled": GLib.Variant("b", True),
                "visible": GLib.Variant("b", True),
            }, [])),
            GLib.Variant("(ia{sv}av)", (2, {
                "type": GLib.Variant("s", "separator"),
                "visible": GLib.Variant("b", True),
            }, [])),
            GLib.Variant("(ia{sv}av)", (3, {
                "label": GLib.Variant("s", f"結束 {self.title}"),
                "enabled": GLib.Variant("b", True),
                "visible": GLib.Variant("b", True),
            }, [])),
        ]

    def _menu_call(self, _conn, _sender, _path, _iface, method, params, inv):
        if method == "GetLayout":
            root = (0, {"children-display": GLib.Variant("s", "submenu")}, self._menu_items())
            inv.return_value(GLib.Variant("(u(ia{sv}av))", (1, root)))
        elif method == "GetGroupProperties":
            ids = params.unpack()[0]
            props = []
            for i in ids:
                if i == 1:
                    props.append((1, {"label": GLib.Variant("s", f"開啟 {self.title}")}))
                elif i == 3:
                    props.append((3, {"label": GLib.Variant("s", f"結束 {self.title}")}))
            inv.return_value(GLib.Variant("(a(ia{sv}))", (props,)))
        elif method == "GetProperty":
            inv.return_value(GLib.Variant("(v)", (GLib.Variant("s", ""),)))
        elif method == "Event":
            item_id, event_id, _, _ = params.unpack()
            if event_id == "clicked":
                if item_id == 1:
                    self._emit_cmd("activate")
                elif item_id == 3:
                    self._emit_cmd("quit")
            inv.return_value(None)
        elif method == "AboutToShow":
            inv.return_value(GLib.Variant("(b)", (False,)))
        else:
            inv.return_value(None)

    def _menu_get_prop(self, _conn, _sender, _path, _iface, prop):
        if prop == "Version":
            return GLib.Variant("u", 3)
        if prop == "TextDirection":
            return GLib.Variant("s", "ltr")
        if prop == "Status":
            return GLib.Variant("s", "normal")
        if prop == "IconThemePath":
            return GLib.Variant("as", [os.path.expanduser("~/.local/share/icons")])
        return None

    def show(self, icon_name: str, tip: str):
        if icon_name:
            self.icon_name = icon_name
        if tip:
            self.tip = tip
        self.status = "Active"
        self._register_watcher()
        self.bus.emit_signal(None, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                             "NewStatus", GLib.Variant("(s)", ("Active",)))
        self.bus.emit_signal(None, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                             "NewToolTip", None)
        self.bus.emit_signal(None, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                             "NewIcon", None)

    def hide(self):
        self.status = "Passive"
        self.bus.emit_signal(None, "/StatusNotifierItem", "org.kde.StatusNotifierItem",
                             "NewStatus", GLib.Variant("(s)", ("Passive",)))

    def _on_notif_action(self, _conn, _sender, _path, _iface, _sig, params, _user):
        try:
            nid, action = params.unpack()
            if nid in self.notif_ids and action == "default":
                self._emit_cmd("activate")
        except Exception:
            pass

    def notify(self, title: str, body: str):
        try:
            res = self.bus.call_sync(
                "org.freedesktop.Notifications",
                "/org/freedesktop/Notifications",
                "org.freedesktop.Notifications",
                "Notify",
                GLib.Variant("(susssasa{sv}i)", (
                    self.title, 0, self.icon_name, title or self.title, body,
                    ["default", f"開啟 {self.title}"],
                    {"desktop-entry": GLib.Variant("s", self.app_id)},
                    5000,
                )),
                None, Gio.DBusCallFlags.NONE, 2000, None,
            )
            if res:
                self.notif_ids.add(res.unpack()[0])
        except Exception:
            pass

    def handle_stdin(self, source, condition):
        if condition & (GLib.IO_HUP | GLib.IO_ERR):
            self.loop.quit()
            return False
        line = sys.stdin.readline()
        if not line:
            self.loop.quit()
            return False
        line = line.rstrip("\r\n")
        parts = line.split("\t")
        if not parts:
            return True
        cmd = parts[0]
        if cmd == "show":
            icon = parts[1] if len(parts) > 1 else self.app_id
            tip = parts[2] if len(parts) > 2 else self.title
            self.show(icon, tip)
        elif cmd == "hide":
            self.hide()
        elif cmd == "notify":
            t = parts[1] if len(parts) > 1 else self.title
            b = parts[2] if len(parts) > 2 else ""
            self.notify(t, b)
        elif cmd == "quit":
            self.loop.quit()
            return False
        return True

    def run(self):
        GLib.io_add_watch(sys.stdin.fileno(), GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, self.handle_stdin)
        self.loop.run()


if __name__ == "__main__":
    app_id = sys.argv[1] if len(sys.argv) > 1 else "pocketnt-line"
    title = sys.argv[2] if len(sys.argv) > 2 else "LINE"
    TrayBridge(app_id, title).run()
