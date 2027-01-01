#!/usr/bin/env python3
"""Walk the live AT-SPI tree of the SauceFX AppImage and assert its names/roles.

Run by test-accessibility.sh inside a private D-Bus session + Xvfb with the
app already mapped. Prints one PASS/FAIL line per check and exits non-zero if
any check fails.
"""
import os
import subprocess
import sys
import time
import xml.etree.ElementTree as ET

try:
    import gi

    gi.require_version("Atspi", "2.0")
    from gi.repository import Atspi
except Exception as exc:  # environment failure, not an app failure
    print(f"FAIL: cannot import Atspi (need python3-gi + gir1.2-atspi-2.0): {exc}")
    sys.exit(2)

APP_MATCH = "saucefx"
APP_WAIT_SECONDS = 30.0
UI_WAIT_SECONDS = 10.0
MAX_NODES = 8000
MAX_DEPTH = 64

# Exact compact captions from crates/saucefx-ui/src/binding.rs
# (EQ_FREQUENCY_CAPTIONS); Equalizer.slint appends " band".
BAND_CAPTIONS = [
    "20 Hz", "25 Hz", "31.5 Hz", "40 Hz", "50 Hz", "63 Hz", "80 Hz", "100 Hz",
    "125 Hz", "160 Hz", "200 Hz", "250 Hz", "315 Hz", "400 Hz", "500 Hz",
    "630 Hz", "800 Hz", "1 kHz", "1.3 kHz", "1.6 kHz", "2 kHz", "2.5 kHz",
    "3.1 kHz", "4 kHz", "5 kHz", "6.3 kHz", "8 kHz", "10 kHz", "12.5 kHz",
    "16 kHz", "20 kHz",
]
ACCENT_COLORS = ["Rose", "Blue", "Green", "Teal", "Amber", "Violet"]
PUSH_BUTTON_ROLES = {"push button", "button"}
SWITCH_ROLES = {"toggle button", "switch", "check box"}
RADIO_GROUP_ROLES = {"panel", "radio group", "grouping", "filler"}
TEXT_ROLES = {"text", "entry"}


def safe(fn, default=None):
    try:
        return fn()
    except Exception:
        return default


def role_of(node):
    return safe(lambda: node.get_role_name(), "") or ""


def name_of(node):
    return safe(lambda: node.get_name(), "") or ""


def children_of(node):
    count = safe(lambda: node.get_child_count(), 0) or 0
    result = []
    for index in range(count):
        child = safe(lambda i=index: node.get_child_at_index(i))
        if child is not None:
            result.append(child)
    return result


def walk(root):
    """Yield (node, parent, depth) depth-first, bounded against runaway trees."""
    stack = [(root, None, 0)]
    seen = 0
    while stack:
        node, parent, depth = stack.pop()
        if node is None:
            continue
        seen += 1
        if seen > MAX_NODES:
            return
        yield node, parent, depth
        if depth < MAX_DEPTH:
            for child in reversed(children_of(node)):
                stack.append((child, node, depth + 1))


def find_app(timeout=APP_WAIT_SECONDS):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        desktop = safe(lambda: Atspi.get_desktop(0))
        if desktop is not None:
            count = safe(lambda: desktop.get_child_count(), 0) or 0
            for index in range(count):
                app = safe(lambda i=index: desktop.get_child_at_index(i))
                if app is not None and APP_MATCH in name_of(app).lower():
                    return app
        time.sleep(0.25)
    return None


def snapshot(root):
    """Return a list of (node, role, name, parent_role, parent_name)."""
    rows = []
    for node, parent, _depth in walk(root):
        rows.append((
            node,
            role_of(node),
            name_of(node),
            role_of(parent) if parent is not None else "",
            name_of(parent) if parent is not None else "",
        ))
    return rows


def find(rows, roles, name):
    for node, role, node_name, _pr, _pn in rows:
        if role in roles and node_name == name:
            return node
    return None


def screen_coord_type():
    """ATSPI_COORD_TYPE_SCREEN, whatever case the binding exposes it in."""
    coord_type = safe(lambda: Atspi.CoordType)
    if coord_type is not None:
        for attr in ("SCREEN", "screen"):
            value = safe(lambda a=attr: getattr(coord_type, a))
            if value is not None:
                return value
    return 0


def extents(node):
    coord = screen_coord_type()
    component = safe(lambda: node.get_component_iface())
    if component is not None:
        rect = safe(lambda: component.get_extents(coord))
        if rect is not None:
            return rect
    return safe(lambda: node.get_extents(coord))


def invoke(node):
    """Invoke the node's default AT-SPI action (AccessKit exposes "click")."""
    action = safe(lambda: node.get_action_iface())
    if action is not None:
        count = safe(lambda: action.get_n_actions(), 0) or 0
        order = []
        for index in range(count):
            action_name = (
                safe(lambda i=index: action.get_action_name(i), "") or ""
            ).lower()
            if action_name in ("click", "press", "activate", "toggle", "default"):
                order.append(index)
        order += [i for i in range(count) if i not in order]
        for index in order:
            if safe(lambda i=index: action.do_action(i), False):
                return True
    # Fallback: direct methods on the accessible (older bindings).
    count = safe(lambda: node.get_n_actions(), 0) or 0
    for index in range(count):
        if safe(lambda i=index: node.do_action(i), False):
            return True
    return False


def activate(node):
    """Click via AT-SPI, falling back to an xdotool click at the node centre."""
    if invoke(node):
        return True
    rect = extents(node)
    if rect is None or rect.width <= 0 or rect.height <= 0:
        return False
    x = rect.x + rect.width // 2
    y = rect.y + rect.height // 2
    try:
        subprocess.run(
            ["xdotool", "mousemove", str(x), str(y), "click", "1"],
            check=False,
            timeout=5,
        )
        return True
    except Exception:
        return False


def wait_for(root, predicate, timeout=UI_WAIT_SECONDS):
    deadline = time.monotonic() + timeout
    while True:
        rows = snapshot(root)
        value = predicate(rows)
        if value:
            return value, rows
        if time.monotonic() >= deadline:
            return None, rows
        time.sleep(0.2)


def check_closed(pid):
    """A healthy live tree can hide stale nodes still exported on D-Bus."""
    from gi.repository import Gio, GLib

    flags = Gio.DBusConnectionFlags
    bus = Gio.DBusConnection.new_for_address_sync(
        os.environ["AT_SPI_BUS_ADDRESS"],
        flags.AUTHENTICATION_CLIENT | flags.MESSAGE_BUS_CONNECTION, None, None,
    )

    def call(dest, path, interface, method, args=None):
        return bus.call_sync(dest, path, interface, method, args, None,
                             Gio.DBusCallFlags.NO_AUTO_START, 3000, None).unpack()[0]

    def server(method, args=None):
        return call("org.freedesktop.DBus", "/org/freedesktop/DBus",
                    "org.freedesktop.DBus", method, args)

    for name in server("ListNames"):
        if not name.startswith(":"):
            continue
        try:
            owner = server("GetConnectionUnixProcessID", GLib.Variant("(s)", (name,)))
        except GLib.Error:  # A client may have just disconnected.
            continue
        if owner == pid:
            break
    else:
        print("FAIL: missing accessibility bus connection after Close")
        return 1

    deadline = time.monotonic() + UI_WAIT_SECONDS
    while True:
        xml = call(name, "/org/a11y/atspi/accessible",
                   "org.freedesktop.DBus.Introspectable", "Introspect")
        paths = [item.get("name") for item in ET.fromstring(xml).findall("node")]
        if paths == ["root"]:
            print("PASS: only the application root remains exported after Close")
            return 0
        if time.monotonic() >= deadline:
            print(f"FAIL: unexpected accessibility paths after Close: {paths[:8]}")
            return 1
        time.sleep(0.1)


def main():
    results = []

    def check(label, ok, detail=""):
        results.append(bool(ok))
        suffix = f" ({detail})" if detail and not ok else ""
        print(f"{'PASS' if ok else 'FAIL'}: {label}{suffix}")

    app = find_app()
    if app is None:
        print(
            f"FAIL: no AT-SPI application matching '{APP_MATCH}' appeared "
            f"within {APP_WAIT_SECONDS:.0f}s"
        )
        return 1
    print(f"INFO: AT-SPI application: {name_of(app)!r}")

    # The application stays registered while a reopened window publishes
    # its accessible children. Wait for the button before inspecting them.
    settings, rows = wait_for(app, lambda r: find(r, PUSH_BUTTON_ROLES, "Settings"))
    check(
        "Settings button (push button, name 'Settings')",
        settings is not None,
        "no push button named 'Settings' in the tree",
    )

    reset = find(rows, PUSH_BUTTON_ROLES, "Reset equalizer")
    check(
        "EQ reset button (push button, name 'Reset equalizer')",
        reset is not None,
        "no push button named 'Reset equalizer' in the tree",
    )

    power = find(rows, SWITCH_ROLES, "Enable audio processing")
    check(
        "Power switch (switch/toggle, name 'Enable audio processing')",
        power is not None,
        "no switch/toggle named 'Enable audio processing' in the tree",
    )

    sliders = {
        node_name for _node, role, node_name, _pr, _pn in rows if role == "slider"
    }
    for caption in BAND_CAPTIONS:
        expected = f"{caption} band"
        check(
            f"EQ band slider (slider, name '{expected}')",
            expected in sliders,
            f"slider '{expected}' missing",
        )

    # --- open Settings via the accessible action ---
    if settings is None:
        check("Settings dialog opens", False, "Settings button not found")
        return 1
    if not activate(settings):
        check("Settings dialog opens", False, "could not activate the Settings button")
        return 1
    group, rows = wait_for(
        app,
        lambda r: find(r, RADIO_GROUP_ROLES, "Accent color"),
    )
    check(
        "Settings dialog opens (radio group 'Accent color' present)",
        group is not None,
        "no 'Accent color' radio group appeared after activating Settings",
    )
    if group is None:
        return 1

    group_rows = snapshot(group)
    for color in ACCENT_COLORS:
        node = find(group_rows, {"radio button"}, color)
        check(
            f"Accent radio button (radio button, name '{color}' in 'Accent color')",
            node is not None,
            f"radio button '{color}' missing from the group",
        )

    autostart = find(rows, SWITCH_ROLES, "Start at login")
    check(
        "Start at login switch (switch/toggle, name 'Start at login')",
        autostart is not None,
        "no switch/toggle named 'Start at login' in the tree",
    )

    # The hex field is only visible once the custom accent is selected.
    custom = find(group_rows, {"radio button"}, "Custom color")
    if custom is None:
        check(
            "Custom accent color text field (text, name 'Custom accent color')",
            False,
            "radio button 'Custom color' missing from the group",
        )
    elif not activate(custom):
        check(
            "Custom accent color text field (text, name 'Custom accent color')",
            False,
            "could not activate the 'Custom color' radio button",
        )
    else:
        field, _rows = wait_for(
            app,
            lambda r: find(r, TEXT_ROLES, "Custom accent color"),
        )
        check(
            "Custom accent color text field (text, name 'Custom accent color')",
            field is not None,
            "no text field named 'Custom accent color' appeared after "
            "selecting 'Custom color'",
        )

    failed = results.count(False)
    print(f"SUMMARY: {len(results) - failed}/{len(results)} checks passed")
    return 1 if failed else 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--closed":
        sys.exit(check_closed(int(sys.argv[2])))
    sys.exit(main())
