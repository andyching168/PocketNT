import Gio from 'gi://Gio';
import { Extension } from 'resource:///org/gnome/shell/extensions/extension.js';

const IFACE_XML = `
<node>
  <interface name="org.pocketnt.WindowControl">
    <method name="SetAbove">
      <arg type="s" direction="in" name="appId"/>
      <arg type="s" direction="in" name="title"/>
      <arg type="b" direction="in" name="above"/>
      <arg type="b" direction="out" name="ok"/>
    </method>
  </interface>
</node>`;

export default class PocketNTOnTopExtension extends Extension {
    enable() {
        this._dbus = Gio.DBusExportedObject.wrapJSObject(IFACE_XML, this);
        this._dbus.export(Gio.DBus.session, '/org/pocketnt/WindowControl');
    }

    disable() {
        if (this._dbus) {
            this._dbus.unexport();
            this._dbus = null;
        }
    }

    SetAbove(appId, title, above) {
        const actors = global.get_window_actors();
        const wantApp = (appId || '').toLowerCase();
        // Prefer exact match on title + app_id, fall back to focused window matching app_id.
        let target = null;
        for (const a of actors) {
            const w = a.meta_window;
            if (!w) continue;
            const wm = (w.get_wm_class() || '').toLowerCase();
            if (wantApp && wm !== wantApp && wm !== 'pocketnt') continue;
            if (title && w.get_title() === title) {
                target = w;
                break;
            }
        }
        if (!target) {
            const fw = global.display.focus_window;
            if (fw) {
                const wm = (fw.get_wm_class() || '').toLowerCase();
                if (!wantApp || wm === wantApp || wm === 'pocketnt') target = fw;
            }
        }
        if (!target) return false;
        if (above) target.make_above();
        else target.unmake_above();
        return true;
    }
}
