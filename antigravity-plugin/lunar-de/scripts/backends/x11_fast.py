"""Persistent in-process libX11 + libXtst backend for ~1-3 ms window/input operations."""

from __future__ import annotations

import ctypes
import threading
import time
from typing import Any

from .common import (
    find_lunar_bin,
    list_monitors,
    monitor_for_point,
    resolve_coords,
    resolve_display,
    resolve_monitor,
    run_cmd,
)

# X11 constants
_CLIENT_MESSAGE = 33
_XA_ATOM = 4
_XA_CARDINAL = 6
_XA_STRING = 31
_XA_WINDOW = 33
_SUBSTRUCTURE_REDIRECT = 1 << 20
_SUBSTRUCTURE_NOTIFY = 1 << 19
_ANY_PROPERTY_TYPE = 0
_STATE_REMOVE = 0
_STATE_ADD = 1
_STATE_TOGGLE = 2

_KEY_ALIASES: dict[str, str] = {
    "ctrl": "Control_L",
    "control": "Control_L",
    "control_l": "Control_L",
    "control_r": "Control_R",
    "alt": "Alt_L",
    "alt_l": "Alt_L",
    "alt_r": "Alt_R",
    "shift": "Shift_L",
    "shift_l": "Shift_L",
    "shift_r": "Shift_R",
    "super": "Super_L",
    "super_l": "Super_L",
    "super_r": "Super_R",
    "meta": "Super_L",
    "win": "Super_L",
    "cmd": "Super_L",
    "enter": "Return",
    "return": "Return",
    "esc": "Escape",
    "escape": "Escape",
    "tab": "Tab",
    "space": "space",
    "backspace": "BackSpace",
    "bs": "BackSpace",
    "del": "Delete",
    "delete": "Delete",
    "ins": "Insert",
    "insert": "Insert",
    "home": "Home",
    "end": "End",
    "pgup": "Page_Up",
    "pageup": "Page_Up",
    "page_up": "Page_Up",
    "pgdn": "Page_Down",
    "pagedown": "Page_Down",
    "page_down": "Page_Down",
    "up": "Up",
    "down": "Down",
    "left": "Left",
    "right": "Right",
    "capslock": "Caps_Lock",
    "numlock": "Num_Lock",
    "print": "Print",
    "prtsc": "Print",
    "menu": "Menu",
    "play": "XF86AudioPlay",
    "pause": "XF86AudioPause",
    "playpause": "XF86AudioPlay",
    "next": "XF86AudioNext",
    "prev": "XF86AudioPrev",
    "previous": "XF86AudioPrev",
    "stop": "XF86AudioStop",
    "volup": "XF86AudioRaiseVolume",
    "voldown": "XF86AudioLowerVolume",
    "mute": "XF86AudioMute",
    "micmute": "XF86AudioMicMute",
    "plus": "plus",
    "minus": "minus",
}

_CHAR_TO_KEYSYM: dict[str, tuple[str, bool]] = {
    " ": ("space", False),
    "\n": ("Return", False),
    "\t": ("Tab", False),
    "!": ("exclam", True),
    "@": ("at", True),
    "#": ("numbersign", True),
    "$": ("dollar", True),
    "%": ("percent", True),
    "^": ("asciicircum", True),
    "&": ("ampersand", True),
    "*": ("asterisk", True),
    "(": ("parenleft", True),
    ")": ("parenright", True),
    "-": ("minus", False),
    "_": ("underscore", True),
    "=": ("equal", False),
    "+": ("plus", True),
    "[": ("bracketleft", False),
    "{": ("braceleft", True),
    "]": ("bracketright", False),
    "}": ("braceright", True),
    "\\": ("backslash", False),
    "|": ("bar", True),
    ";": ("semicolon", False),
    ":": ("colon", True),
    "'": ("apostrophe", False),
    '"': ("quotedbl", True),
    ",": ("comma", False),
    "<": ("less", True),
    ".": ("period", False),
    ">": ("greater", True),
    "/": ("slash", False),
    "?": ("question", True),
    "`": ("grave", False),
    "~": ("asciitilde", True),
}

_BUTTON_MAP: dict[str, int] = {
    "left": 1,
    "middle": 2,
    "right": 3,
    "scroll_up": 4,
    "scroll_down": 5,
    "scroll_left": 6,
    "scroll_right": 7,
    "back": 8,
    "forward": 9,
}


class _XClientMessageData(ctypes.Union):
    _fields_ = [("b", ctypes.c_char * 20), ("s", ctypes.c_short * 10), ("l", ctypes.c_long * 5)]


class _XClientMessageEvent(ctypes.Structure):
    _fields_ = [
        ("type", ctypes.c_int),
        ("serial", ctypes.c_ulong),
        ("send_event", ctypes.c_int),
        ("display", ctypes.c_void_p),
        ("window", ctypes.c_ulong),
        ("message_type", ctypes.c_ulong),
        ("format", ctypes.c_int),
        ("data", _XClientMessageData),
    ]


class _XEvent(ctypes.Union):
    _fields_ = [("xclient", _XClientMessageEvent), ("pad", ctypes.c_long * 24)]


class _XRRMonitorInfo(ctypes.Structure):
    _fields_ = [
        ("name", ctypes.c_ulong),
        ("primary", ctypes.c_int),
        ("automatic", ctypes.c_int),
        ("noutput", ctypes.c_int),
        ("x", ctypes.c_int),
        ("y", ctypes.c_int),
        ("width", ctypes.c_int),
        ("height", ctypes.c_int),
        ("mwidth", ctypes.c_int),
        ("mheight", ctypes.c_int),
        ("outputs", ctypes.c_void_p),
    ]


_X11_LIB: Any = None
_XTST_LIB: Any = None
_XRANDR_LIB: Any = None
_X11_ERR_CB: Any = None
_INIT_LOCK = threading.Lock()


def _load_libs() -> tuple[Any, Any]:
    global _X11_LIB, _XTST_LIB, _XRANDR_LIB, _X11_ERR_CB
    with _INIT_LOCK:
        if _X11_LIB is not None:
            return _X11_LIB, _XTST_LIB
        x11 = ctypes.cdll.LoadLibrary("libX11.so.6")
        err_cb_type = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p)
        _X11_ERR_CB = err_cb_type(lambda _d, _e: 0)
        x11.XSetErrorHandler.argtypes = [err_cb_type]
        x11.XSetErrorHandler.restype = ctypes.c_void_p
        x11.XSetErrorHandler(_X11_ERR_CB)

        x11.XOpenDisplay.argtypes = [ctypes.c_char_p]
        x11.XOpenDisplay.restype = ctypes.c_void_p
        x11.XCloseDisplay.argtypes = [ctypes.c_void_p]
        x11.XCloseDisplay.restype = ctypes.c_int
        x11.XDefaultRootWindow.argtypes = [ctypes.c_void_p]
        x11.XDefaultRootWindow.restype = ctypes.c_ulong
        x11.XDefaultScreen.argtypes = [ctypes.c_void_p]
        x11.XDefaultScreen.restype = ctypes.c_int
        x11.XInternAtom.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
        x11.XInternAtom.restype = ctypes.c_ulong
        x11.XGetWindowProperty.argtypes = [
            ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong,
            ctypes.c_long, ctypes.c_long, ctypes.c_int, ctypes.c_ulong,
            ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_ulong),
            ctypes.POINTER(ctypes.c_void_p),
        ]
        x11.XGetWindowProperty.restype = ctypes.c_int
        x11.XFree.argtypes = [ctypes.c_void_p]
        x11.XFree.restype = ctypes.c_int
        x11.XSendEvent.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_long, ctypes.c_void_p]
        x11.XSendEvent.restype = ctypes.c_int
        x11.XFlush.argtypes = [ctypes.c_void_p]
        x11.XFlush.restype = ctypes.c_int
        x11.XSync.argtypes = [ctypes.c_void_p, ctypes.c_int]
        x11.XSync.restype = ctypes.c_int
        x11.XQueryPointer.argtypes = [
            ctypes.c_void_p, ctypes.c_ulong,
            ctypes.POINTER(ctypes.c_ulong), ctypes.POINTER(ctypes.c_ulong),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_uint),
        ]
        x11.XQueryPointer.restype = ctypes.c_int
        x11.XGetGeometry.argtypes = [
            ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_ulong),
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
            ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
        ]
        x11.XGetGeometry.restype = ctypes.c_int
        x11.XTranslateCoordinates.argtypes = [
            ctypes.c_void_p, ctypes.c_ulong, ctypes.c_ulong,
            ctypes.c_int, ctypes.c_int,
            ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_ulong),
        ]
        x11.XTranslateCoordinates.restype = ctypes.c_int
        x11.XMoveResizeWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_int, ctypes.c_uint, ctypes.c_uint]
        x11.XMoveResizeWindow.restype = ctypes.c_int
        x11.XRaiseWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        x11.XRaiseWindow.restype = ctypes.c_int
        x11.XIconifyWindow.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int]
        x11.XIconifyWindow.restype = ctypes.c_int
        x11.XKillClient.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        x11.XKillClient.restype = ctypes.c_int
        x11.XStringToKeysym.argtypes = [ctypes.c_char_p]
        x11.XStringToKeysym.restype = ctypes.c_ulong
        x11.XKeysymToKeycode.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        x11.XKeysymToKeycode.restype = ctypes.c_ubyte
        x11.XGetAtomName.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
        x11.XGetAtomName.restype = ctypes.c_void_p

        xtst: Any = None
        try:
            xtst = ctypes.cdll.LoadLibrary("libXtst.so.6")
            xtst.XTestFakeMotionEvent.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_ulong]
            xtst.XTestFakeMotionEvent.restype = ctypes.c_int
            xtst.XTestFakeButtonEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
            xtst.XTestFakeButtonEvent.restype = ctypes.c_int
            xtst.XTestFakeKeyEvent.argtypes = [ctypes.c_void_p, ctypes.c_uint, ctypes.c_int, ctypes.c_ulong]
            xtst.XTestFakeKeyEvent.restype = ctypes.c_int
        except OSError:
            xtst = None

        xrandr: Any = None
        try:
            xrandr = ctypes.cdll.LoadLibrary("libXrandr.so.2")
            xrandr.XRRGetMonitors.argtypes = [ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.POINTER(ctypes.c_int)]
            xrandr.XRRGetMonitors.restype = ctypes.POINTER(_XRRMonitorInfo)
            xrandr.XRRFreeMonitors.argtypes = [ctypes.POINTER(_XRRMonitorInfo)]
            xrandr.XRRFreeMonitors.restype = None
        except OSError:
            xrandr = None

        _X11_LIB = x11
        _XTST_LIB = xtst
        _XRANDR_LIB = xrandr
        return x11, xtst


_ATOM_NAMES = (
    "_NET_CLIENT_LIST",
    "_NET_ACTIVE_WINDOW",
    "_NET_CURRENT_DESKTOP",
    "_NET_NUMBER_OF_DESKTOPS",
    "_NET_WM_NAME",
    "UTF8_STRING",
    "WM_NAME",
    "WM_CLASS",
    "_NET_WM_PID",
    "_NET_WM_DESKTOP",
    "_NET_WM_STATE",
    "_NET_WM_STATE_MAXIMIZED_VERT",
    "_NET_WM_STATE_MAXIMIZED_HORZ",
    "_NET_WM_STATE_FULLSCREEN",
    "_NET_WM_STATE_ABOVE",
    "_NET_WM_STATE_HIDDEN",
    "_NET_WM_WINDOW_TYPE",
    "_NET_WM_WINDOW_TYPE_DESKTOP",
    "_NET_WM_WINDOW_TYPE_DOCK",
    "_NET_CLOSE_WINDOW",
    "_LUNAR_WM_ACTION",
    "_LUNAR_PANEL_WINDOW",
    "_LUNAR_PANEL_ACTION",
)


class _X11Client:
    def __init__(self, display: str) -> None:
        self.display = display
        self.lock = threading.RLock()
        self.x11, self.xtst = _load_libs()
        self.dpy: int | None = None
        self.root: int = 0
        self.screen: int = 0
        self.atoms: dict[str, int] = {}
        self._connect()

    def _connect(self) -> bool:
        if self.dpy:
            try:
                self.x11.XCloseDisplay(self.dpy)
            except Exception:
                pass
            self.dpy = None
        dpy = self.x11.XOpenDisplay(self.display.encode("utf-8"))
        if not dpy:
            return False
        self.dpy = dpy
        self.root = int(self.x11.XDefaultRootWindow(dpy))
        self.screen = int(self.x11.XDefaultScreen(dpy))
        self.atoms = {
            name: int(self.x11.XInternAtom(dpy, name.encode("utf-8"), 0))
            for name in _ATOM_NAMES
        }
        return True

    def ensure_open(self) -> bool:
        if not self.dpy:
            return self._connect()
        return True

    def _get_prop(self, win: int, atom_name: str, req_type: int = _ANY_PROPERTY_TYPE, max_len: int = 4096) -> tuple[int, int, int, bytes]:
        if not self.ensure_open():
            return 0, 0, 0, b""
        atom = self.atoms.get(atom_name)
        if not atom:
            atom = int(self.x11.XInternAtom(self.dpy, atom_name.encode("utf-8"), 0))
            self.atoms[atom_name] = atom
        actual_type = ctypes.c_ulong(0)
        actual_fmt = ctypes.c_int(0)
        nitems = ctypes.c_ulong(0)
        bytes_after = ctypes.c_ulong(0)
        data_ptr = ctypes.c_void_p(0)
        rc = self.x11.XGetWindowProperty(
            self.dpy, win, atom, 0, max_len, 0, req_type,
            ctypes.byref(actual_type), ctypes.byref(actual_fmt),
            ctypes.byref(nitems), ctypes.byref(bytes_after),
            ctypes.byref(data_ptr),
        )
        if rc != 0 or not data_ptr.value:
            return 0, 0, 0, b""
        try:
            fmt = int(actual_fmt.value)
            cnt = int(nitems.value)
            if fmt == 32:
                # libX11 stores 32-bit properties in C long slots (8 bytes on 64-bit Linux)
                nbytes = cnt * ctypes.sizeof(ctypes.c_long)
            elif fmt == 16:
                nbytes = cnt * 2
            else:
                nbytes = cnt
            raw = ctypes.string_at(data_ptr.value, nbytes) if nbytes > 0 else b""
            return int(actual_type.value), fmt, cnt, raw
        finally:
            self.x11.XFree(data_ptr)

    def get_cardinal(self, win: int, atom_name: str, default: int = 0) -> int:
        _, fmt, cnt, raw = self._get_prop(win, atom_name, _XA_CARDINAL, 2)
        if fmt == 32 and cnt >= 1:
            return int(ctypes.c_long.from_buffer_copy(raw[: ctypes.sizeof(ctypes.c_long)]).value) & 0xFFFFFFFF
        return default

    def get_window_prop(self, win: int, atom_name: str) -> int:
        _, fmt, cnt, raw = self._get_prop(win, atom_name, _XA_WINDOW, 2)
        if fmt == 32 and cnt >= 1:
            return int(ctypes.c_ulong.from_buffer_copy(raw[: ctypes.sizeof(ctypes.c_long)]).value)
        return 0

    def get_window_list(self, atom_name: str = "_NET_CLIENT_LIST") -> list[int]:
        _, fmt, cnt, raw = self._get_prop(self.root, atom_name, _XA_WINDOW, 1024)
        if fmt != 32 or cnt <= 0:
            return []
        stride = ctypes.sizeof(ctypes.c_long)
        return [
            int(ctypes.c_ulong.from_buffer_copy(raw[i * stride : (i + 1) * stride]).value)
            for i in range(cnt)
        ]

    def get_atom_list(self, win: int, atom_name: str) -> list[int]:
        _, fmt, cnt, raw = self._get_prop(win, atom_name, _XA_ATOM, 64)
        if fmt != 32 or cnt <= 0:
            return []
        stride = ctypes.sizeof(ctypes.c_long)
        return [
            int(ctypes.c_ulong.from_buffer_copy(raw[i * stride : (i + 1) * stride]).value)
            for i in range(cnt)
        ]

    def get_str(self, win: int, atom_name: str) -> str:
        _, fmt, cnt, raw = self._get_prop(win, atom_name, _ANY_PROPERTY_TYPE, 1024)
        if fmt != 8 or cnt <= 0:
            return ""
        return raw.rstrip(b"\x00").decode("utf-8", errors="replace").strip()

    def get_wm_class(self, win: int) -> str:
        _, fmt, cnt, raw = self._get_prop(win, "WM_CLASS", _XA_STRING, 256)
        if fmt != 8 or cnt <= 0:
            return ""
        parts = [p.decode("utf-8", errors="replace") for p in raw.split(b"\x00") if p]
        return ".".join(parts[:2])

    def get_title(self, win: int) -> str:
        return self.get_str(win, "_NET_WM_NAME") or self.get_str(win, "WM_NAME")

    def get_geometry(self, win: int) -> dict[str, int] | None:
        if not self.ensure_open():
            return None
        root_r = ctypes.c_ulong(0)
        x = ctypes.c_int(0)
        y = ctypes.c_int(0)
        w = ctypes.c_uint(0)
        h = ctypes.c_uint(0)
        bw = ctypes.c_uint(0)
        depth = ctypes.c_uint(0)
        if not self.x11.XGetGeometry(
            self.dpy, win, ctypes.byref(root_r), ctypes.byref(x), ctypes.byref(y),
            ctypes.byref(w), ctypes.byref(h), ctypes.byref(bw), ctypes.byref(depth),
        ):
            return None
        gx = ctypes.c_int(0)
        gy = ctypes.c_int(0)
        child = ctypes.c_ulong(0)
        self.x11.XTranslateCoordinates(
            self.dpy, win, self.root, 0, 0, ctypes.byref(gx), ctypes.byref(gy), ctypes.byref(child),
        )
        return {"x": int(gx.value), "y": int(gy.value), "width": int(w.value), "height": int(h.value)}

    def send_client_message(
        self,
        win: int,
        atom_name: str,
        d0: int = 0,
        d1: int = 0,
        d2: int = 0,
        d3: int = 0,
        d4: int = 0,
        to_root: bool = False,
    ) -> bool:
        if not self.ensure_open():
            return False
        atom = self.atoms.get(atom_name)
        if not atom:
            atom = int(self.x11.XInternAtom(self.dpy, atom_name.encode("utf-8"), 0))
            self.atoms[atom_name] = atom
        target = self.root if win == 0 else win
        ev = _XEvent()
        ev.xclient.type = _CLIENT_MESSAGE
        ev.xclient.display = self.dpy
        ev.xclient.window = target
        ev.xclient.message_type = atom
        ev.xclient.format = 32
        ev.xclient.data.l[0] = d0
        ev.xclient.data.l[1] = d1
        ev.xclient.data.l[2] = d2
        ev.xclient.data.l[3] = d3
        ev.xclient.data.l[4] = d4
        mask = (_SUBSTRUCTURE_REDIRECT | _SUBSTRUCTURE_NOTIFY) if to_root else 0
        dest = self.root if to_root else target
        self.x11.XSendEvent(self.dpy, dest, 0, mask, ctypes.byref(ev))
        self.x11.XFlush(self.dpy)
        return True

    def keycode_for_sym_name(self, name: str) -> int:
        if not self.ensure_open():
            return 0
        ks = int(self.x11.XStringToKeysym(name.encode("utf-8")))
        if not ks:
            return 0
        return int(self.x11.XKeysymToKeycode(self.dpy, ks))

    def fake_key(self, code: int, press: bool) -> None:
        if self.xtst and code > 0 and self.ensure_open():
            self.xtst.XTestFakeKeyEvent(self.dpy, code, 1 if press else 0, 0)

    def fake_motion(self, x: int, y: int) -> None:
        if self.xtst and self.ensure_open():
            self.xtst.XTestFakeMotionEvent(self.dpy, -1, int(x), int(y), 0)

    def fake_button(self, btn: int, press: bool) -> None:
        if self.xtst and self.ensure_open():
            self.xtst.XTestFakeButtonEvent(self.dpy, int(btn), 1 if press else 0, 0)

    def flush(self) -> None:
        if self.dpy:
            self.x11.XFlush(self.dpy)


_CLIENTS: dict[str, _X11Client] = {}
_CLIENTS_LOCK = threading.Lock()


def _get_client(display: str | None = None) -> _X11Client:
    disp = resolve_display(display)
    with _CLIENTS_LOCK:
        cli = _CLIENTS.get(disp)
        if cli is None:
            cli = _X11Client(disp)
            _CLIENTS[disp] = cli
        return cli


def send_client_message(
    display: str | None,
    target_win: int,
    atom_name: str,
    d0: int = 0,
    d1: int = 0,
    d2: int = 0,
    d3: int = 0,
    propagate_to_root: bool = False,
) -> bool:
    cli = _get_client(display)
    with cli.lock:
        return cli.send_client_message(target_win, atom_name, d0, d1, d2, d3, 0, to_root=propagate_to_root)


def get_panel_window(display: str | None = None) -> int:
    cli = _get_client(display)
    with cli.lock:
        return cli.get_window_prop(cli.root, "_LUNAR_PANEL_WINDOW")


def send_lunar_wm_action(d0: int, d1: int = 0, d2: int = 0, display: str | None = None) -> bool:
    return send_client_message(display, 0, "_LUNAR_WM_ACTION", d0, d1, d2, propagate_to_root=True)


def send_lunar_panel_action(d0: int, d1: int = 0, d2: int = 0, display: str | None = None) -> bool:
    pwin = get_panel_window(display)
    if not pwin:
        return False
    return send_client_message(display, pwin, "_LUNAR_PANEL_ACTION", d0, d1, d2)


def get_monitors_fast(display: str | None = None) -> list[dict[str, Any]] | None:
    """Query active XRandR monitors in-process (<0.3 ms) without spawning xrandr."""
    cli = _get_client(display)
    if _XRANDR_LIB is None:
        return None
    with cli.lock:
        if not cli.ensure_open():
            return None
        n_mon = ctypes.c_int(0)
        infos = _XRANDR_LIB.XRRGetMonitors(cli.dpy, cli.root, 1, ctypes.byref(n_mon))
        if not infos or n_mon.value <= 0:
            if infos:
                _XRANDR_LIB.XRRFreeMonitors(infos)
            return None
        out: list[dict[str, Any]] = []
        try:
            for i in range(int(n_mon.value)):
                mi = infos[i]
                if mi.width <= 0 or mi.height <= 0:
                    continue
                name = f"Monitor-{i}"
                if mi.name:
                    ptr = cli.x11.XGetAtomName(cli.dpy, mi.name)
                    if ptr:
                        try:
                            name = ctypes.string_at(ptr).decode("utf-8", errors="replace")
                        finally:
                            cli.x11.XFree(ptr)
                out.append(
                    {
                        "index": i,
                        "primary": bool(mi.primary),
                        "name": name,
                        "width": int(mi.width),
                        "height": int(mi.height),
                        "x": int(mi.x),
                        "y": int(mi.y),
                    }
                )
        finally:
            _XRANDR_LIB.XRRFreeMonitors(infos)
        return out


def get_workspaces(display: str | None = None) -> dict[str, Any]:
    cli = _get_client(display)
    with cli.lock:
        num = max(1, min(16, cli.get_cardinal(cli.root, "_NET_NUMBER_OF_DESKTOPS", 4)))
        cur = cli.get_cardinal(cli.root, "_NET_CURRENT_DESKTOP", 0)
        return {"ok": True, "current": cur + 1, "current_index": cur, "total": num, "display": cli.display}


def switch_workspace(workspace: int | str, display: str | None = None) -> dict[str, Any]:
    info = get_workspaces(display)
    num = info["total"]
    cur = info["current_index"]
    target_idx: int | None = None
    if isinstance(workspace, int):
        target_idx = workspace - 1
    elif isinstance(workspace, str):
        low = workspace.strip().lower()
        if low == "next":
            target_idx = (cur + 1) % num
        elif low == "prev":
            target_idx = (cur + num - 1) % num
        elif low.isdigit():
            target_idx = int(low) - 1
    if target_idx is None or target_idx < 0 or target_idx >= num:
        return {"ok": False, "error": f"Invalid workspace '{workspace}' (valid 1..{num}, 'next', 'prev')"}
    ok = send_client_message(display, 0, "_NET_CURRENT_DESKTOP", target_idx, 0, 0, propagate_to_root=True)
    return {"ok": ok, "previous_workspace": cur + 1, "workspace": target_idx + 1, "num_workspaces": num}


def list_windows(display: str | None = None, include_hidden: bool = False) -> dict[str, Any]:
    t0 = time.monotonic()
    cli = _get_client(display)
    mons = list_monitors(display=cli.display)
    with cli.lock:
        if not cli.ensure_open():
            return {"ok": False, "error": f"Cannot open X11 display {cli.display}", "windows": []}
        active_id = cli.get_window_prop(cli.root, "_NET_ACTIVE_WINDOW")
        dock_atom = cli.atoms.get("_NET_WM_WINDOW_TYPE_DOCK", 0)
        desk_atom = cli.atoms.get("_NET_WM_WINDOW_TYPE_DESKTOP", 0)
        hidden_atom = cli.atoms.get("_NET_WM_STATE_HIDDEN", 0)
        wids = cli.get_window_list("_NET_CLIENT_LIST")
        wins: list[dict[str, Any]] = []
        for wid in wids:
            title = cli.get_title(wid)
            wm_class = cli.get_wm_class(wid)
            if not include_hidden:
                wtypes = cli.get_atom_list(wid, "_NET_WM_WINDOW_TYPE")
                if dock_atom in wtypes or desk_atom in wtypes:
                    continue
                if title in ("lunar-panel", "lunar-popup", "lunar-wm"):
                    continue
            ws_raw = cli.get_cardinal(wid, "_NET_WM_DESKTOP", 0)
            ws_num = -1 if ws_raw == 0xFFFFFFFF else (ws_raw + 1)
            pid = cli.get_cardinal(wid, "_NET_WM_PID", 0)
            states = cli.get_atom_list(wid, "_NET_WM_STATE")
            geo = cli.get_geometry(wid)
            mon = monitor_for_point(
                geo["x"] + geo["width"] // 2, geo["y"] + geo["height"] // 2, monitors=mons
            ) if geo else None
            rec: dict[str, Any] = {
                "id": str(wid),
                "hex_id": hex(wid),
                "title": title,
                "wm_class": wm_class,
                "pid": pid or None,
                "workspace": "sticky" if ws_num == -1 else ws_num,
                "active": (wid == active_id),
                "minimized": (hidden_atom in states),
            }
            if geo:
                rec["geometry"] = geo
            if mon:
                rec["monitor"] = mon["name"]
            wins.append(rec)
        return {
            "ok": True,
            "display": cli.display,
            "active_window_id": str(active_id) if active_id else None,
            "count": len(wins),
            "windows": wins,
            "duration_ms": round((time.monotonic() - t0) * 1000, 2),
        }


def get_active_window(display: str | None = None) -> dict[str, Any] | None:
    cli = _get_client(display)
    with cli.lock:
        if not cli.ensure_open():
            return None
        wid = cli.get_window_prop(cli.root, "_NET_ACTIVE_WINDOW")
        if not wid:
            return None
        return {
            "id": str(wid),
            "hex_id": hex(wid),
            "title": cli.get_title(wid),
            "wm_class": cli.get_wm_class(wid),
            "pid": cli.get_cardinal(wid, "_NET_WM_PID", 0) or None,
            "geometry": cli.get_geometry(wid),
        }


def get_cursor(display: str | None = None) -> dict[str, Any]:
    cli = _get_client(display)
    with cli.lock:
        if not cli.ensure_open():
            return {"ok": False, "error": f"Cannot open display {cli.display}"}
        root_r = ctypes.c_ulong(0)
        child_r = ctypes.c_ulong(0)
        rx = ctypes.c_int(0)
        ry = ctypes.c_int(0)
        wx = ctypes.c_int(0)
        wy = ctypes.c_int(0)
        mask = ctypes.c_uint(0)
        ok = bool(cli.x11.XQueryPointer(
            cli.dpy, cli.root, ctypes.byref(root_r), ctypes.byref(child_r),
            ctypes.byref(rx), ctypes.byref(ry), ctypes.byref(wx), ctypes.byref(wy),
            ctypes.byref(mask),
        ))
        if not ok:
            return {"ok": False, "error": "XQueryPointer failed"}
        x, y = int(rx.value), int(ry.value)
        mon = monitor_for_point(x, y, display=cli.display)
        return {
            "ok": True,
            "x": x,
            "y": y,
            "window_id": str(int(child_r.value)) if child_r.value else None,
            "monitor": mon["name"] if mon else None,
        }


def resolve_window(target: str | int | None, display: str | None = None) -> dict[str, Any] | None:
    if target is None or str(target).strip() == "" or str(target).strip().lower() == "active":
        return get_active_window(display)
    s = str(target).strip()
    if s.isdigit():
        wid = int(s)
        cli = _get_client(display)
        with cli.lock:
            return {
                "id": str(wid),
                "hex_id": hex(wid),
                "title": cli.get_title(wid),
                "wm_class": cli.get_wm_class(wid),
                "pid": cli.get_cardinal(wid, "_NET_WM_PID", 0) or None,
                "geometry": cli.get_geometry(wid),
            }
    if s.lower().startswith("0x"):
        try:
            wid = int(s, 16)
            return resolve_window(str(wid), display)
        except ValueError:
            pass
    needle = s.lower()
    wins = list_windows(display, include_hidden=True).get("windows", [])
    # Prefer active exact/substring matches
    for w in wins:
        if w.get("active") and (needle in w.get("title", "").lower() or needle in w.get("wm_class", "").lower()):
            return w
    for w in wins:
        if needle in w.get("title", "").lower() or needle in w.get("wm_class", "").lower():
            return w
    return None


def _snap_geometry(preset: str, mon: dict[str, Any]) -> tuple[int, int, int, int] | None:
    mx, my, mw, mh = mon["x"], mon["y"], mon["width"], mon["height"]
    top_pad = 36 if mon.get("primary") else 0
    uw, uh = mw, mh - top_pad
    uy = my + top_pad
    hw, hh = uw // 2, uh // 2
    presets = {
        "left": (mx, uy, hw, uh),
        "snap_left": (mx, uy, hw, uh),
        "right": (mx + hw, uy, uw - hw, uh),
        "snap_right": (mx + hw, uy, uw - hw, uh),
        "top": (mx, uy, uw, hh),
        "bottom": (mx, uy + hh, uw, uh - hh),
        "top_left": (mx, uy, hw, hh),
        "top_right": (mx + hw, uy, uw - hw, hh),
        "bottom_left": (mx, uy + hh, hw, uh - hh),
        "bottom_right": (mx + hw, uy + hh, uw - hw, uh - hh),
        "center": (mx + uw // 8, uy + uh // 10, (uw * 3) // 4, (uh * 4) // 5),
        "fill": (mx, uy, uw, uh),
    }
    return presets.get(preset)


def window_action(
    target: str | int | None,
    action: str,
    *,
    x: int | None = None,
    y: int | None = None,
    width: int | None = None,
    height: int | None = None,
    workspace: int | str | None = None,
    monitor: str | int | None = None,
    follow: bool = False,
    display: str | None = None,
) -> dict[str, Any]:
    t0 = time.monotonic()
    info = resolve_window(target, display=display)
    if not info:
        return {"ok": False, "error": f"Window not found: {target}"}
    wid = int(info["id"])
    act = action.strip().lower()
    cli = _get_client(display)
    mons = list_monitors(display=cli.display)
    target_mon = resolve_monitor(monitor, display=cli.display) if monitor is not None else (mons[0] if mons else None)

    with cli.lock:
        max_v = cli.atoms["_NET_WM_STATE_MAXIMIZED_VERT"]
        max_h = cli.atoms["_NET_WM_STATE_MAXIMIZED_HORZ"]
        fs_a = cli.atoms["_NET_WM_STATE_FULLSCREEN"]
        above_a = cli.atoms["_NET_WM_STATE_ABOVE"]
        hid_a = cli.atoms["_NET_WM_STATE_HIDDEN"]

        if act in {"focus", "activate", "raise"}:
            cli.send_client_message(wid, "_NET_ACTIVE_WINDOW", 2, 0, 0, to_root=True)
            cli.x11.XRaiseWindow(cli.dpy, wid)
            cli.flush()
        elif act == "close":
            cli.send_client_message(wid, "_NET_CLOSE_WINDOW", 0, 2, 0, to_root=True)
        elif act == "kill":
            cli.x11.XKillClient(cli.dpy, wid)
            cli.flush()
        elif act == "minimize":
            cli.x11.XIconifyWindow(cli.dpy, wid, cli.screen)
            cli.flush()
        elif act == "maximize":
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_ADD, max_v, max_h, 2, to_root=True)
        elif act in {"unmaximize", "restore"}:
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_REMOVE, max_v, max_h, 2, to_root=True)
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_REMOVE, fs_a, hid_a, 2, to_root=True)
            cli.send_client_message(wid, "_NET_ACTIVE_WINDOW", 2, 0, 0, to_root=True)
        elif act == "fullscreen":
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_TOGGLE, fs_a, 0, 2, to_root=True)
        elif act in {"always_on_top", "pin"}:
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_TOGGLE, above_a, 0, 2, to_root=True)
        elif act in {"move", "resize", "set_geometry"}:
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_REMOVE, max_v, max_h, 2, to_root=True)
            cur = cli.get_geometry(wid) or {"x": 0, "y": 0, "width": 800, "height": 600}
            gx = cur["x"] if x is None else int(x)
            gy = cur["y"] if y is None else int(y)
            gw = cur["width"] if width is None else max(50, int(width))
            gh = cur["height"] if height is None else max(50, int(height))
            if target_mon and monitor is not None and x is not None and y is not None:
                gx += target_mon["x"]
                gy += target_mon["y"]
            cli.x11.XMoveResizeWindow(cli.dpy, wid, gx, gy, gw, gh)
            cli.flush()
        elif act == "move_to_workspace":
            return move_window_to_workspace(workspace, window_id=str(wid), follow=follow, display=cli.display)
        elif act == "move_to_monitor" or act.startswith("monitor_"):
            if act.startswith("monitor_"):
                target_mon = resolve_monitor(act.split("_", 1)[1], display=cli.display)
            if not target_mon:
                return {"ok": False, "error": f"Monitor not found (available: {[m['name'] for m in mons]})"}
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_REMOVE, max_v, max_h, 2, to_root=True)
            cur = cli.get_geometry(wid) or {"width": 900, "height": 600}
            cli.x11.XMoveResizeWindow(
                cli.dpy, wid, target_mon["x"] + 40, target_mon["y"] + 40,
                max(200, min(cur["width"], target_mon["width"] - 80)),
                max(200, min(cur["height"], target_mon["height"] - 80)),
            )
            cli.send_client_message(wid, "_NET_ACTIVE_WINDOW", 2, 0, 0, to_root=True)
            cli.flush()
        elif target_mon and _snap_geometry(act, target_mon):
            gx, gy, gw, gh = _snap_geometry(act, target_mon)  # type: ignore[misc]
            cli.send_client_message(wid, "_NET_WM_STATE", _STATE_REMOVE, max_v, max_h, 2, to_root=True)
            cli.x11.XMoveResizeWindow(cli.dpy, wid, gx, gy, gw, gh)
            cli.send_client_message(wid, "_NET_ACTIVE_WINDOW", 2, 0, 0, to_root=True)
            cli.flush()
        else:
            return {"ok": False, "error": f"Unknown window action: {action}"}

    return {
        "ok": True,
        "window_id": str(wid),
        "hex_id": hex(wid),
        "action": act,
        "title": info.get("title", ""),
        "duration_ms": round((time.monotonic() - t0) * 1000, 2),
    }


def move_window_to_workspace(
    workspace: int | str | None,
    *,
    window_id: str | None = None,
    target: str | None = None,
    follow: bool = False,
    display: str | None = None,
) -> dict[str, Any]:
    if workspace is None:
        return {"ok": False, "error": "workspace is required"}
    ws_info = get_workspaces(display)
    num_desks = ws_info["total"]
    sticky = False
    target_desk: int | None = None
    if isinstance(workspace, int):
        if workspace == 0xFFFFFFFF:
            sticky = True
            target_desk = 0xFFFFFFFF
        elif 1 <= workspace <= num_desks:
            target_desk = workspace - 1
    elif isinstance(workspace, str):
        low = workspace.strip().lower()
        if low in {"sticky", "all", "pin", "0xffffffff"}:
            sticky = True
            target_desk = 0xFFFFFFFF
        elif low.isdigit() and 1 <= int(low) <= num_desks:
            target_desk = int(low) - 1
    if target_desk is None:
        return {"ok": False, "error": f"Invalid workspace '{workspace}' (valid 1..{num_desks} or 'sticky')"}

    info = resolve_window(window_id or target or "active", display=display)
    if not info:
        return {"ok": False, "error": "Could not resolve target window"}
    wid = int(info["id"])
    ok = send_client_message(display, wid, "_NET_WM_DESKTOP", target_desk, 2, 0, propagate_to_root=True)
    if ok and follow and not sticky:
        send_client_message(display, 0, "_NET_CURRENT_DESKTOP", target_desk, 0, 0, propagate_to_root=True)
    return {
        "ok": ok,
        "window_id": str(wid),
        "hex_id": hex(wid),
        "workspace": "sticky" if sticky else (target_desk + 1),
        "sticky": sticky,
        "followed": bool(follow and not sticky),
    }


def _parse_hotkey(combo: str) -> list[str]:
    parts = [p.strip() for p in combo.replace("-", "+").split("+") if p.strip()]
    if not parts and combo.strip() == "-":
        return ["minus"]
    out: list[str] = []
    for p in parts:
        pl = p.lower()
        if pl in _KEY_ALIASES:
            out.append(_KEY_ALIASES[pl])
        elif len(pl) == 1:
            out.append(p)
        elif pl.startswith("f") and pl[1:].isdigit():
            out.append(f"F{pl[1:]}")
        else:
            out.append(p)
    return out


def mouse_move(
    x: float,
    y: float,
    *,
    relative: bool = False,
    smooth: bool = False,
    duration: float = 0.15,
    steps: int = 12,
    monitor: str | int | None = None,
    display: str | None = None,
) -> dict[str, Any]:
    cli = _get_client(display)
    if relative:
        cur = get_cursor(cli.display)
        if not cur.get("ok"):
            return cur
        tx, ty = int(cur["x"] + round(x)), int(cur["y"] + round(y))
    else:
        tx, ty = resolve_coords(x, y, monitor=monitor, display=cli.display)
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        if smooth and duration > 0:
            cur = get_cursor(cli.display)
            sx, sy = (cur["x"], cur["y"]) if cur.get("ok") else (tx, ty)
            n = max(4, min(40, int(steps)))
            dt = max(0.004, float(duration) / n)
            for i in range(1, n + 1):
                t = i / n
                eased = 4 * t * t * t if t < 0.5 else 1 - pow(-2 * t + 2, 3) / 2
                cli.fake_motion(int(round(sx + (tx - sx) * eased)), int(round(sy + (ty - sy) * eased)))
                cli.flush()
                time.sleep(dt)
        else:
            cli.fake_motion(tx, ty)
            cli.flush()
    return {"ok": True, "x": tx, "y": ty}


def mouse_click(
    *,
    x: float | None = None,
    y: float | None = None,
    button: str = "left",
    clicks: int = 1,
    modifiers: list[str] | None = None,
    monitor: str | int | None = None,
    window: str | int | None = None,
    display: str | None = None,
) -> dict[str, Any]:
    if window is not None and str(window).strip():
        window_action(window, "focus", display=display)
        time.sleep(0.03)
    cli = _get_client(display)
    btn = _BUTTON_MAP.get(button.lower(), 1)
    repeat = max(1, min(5, int(clicks)))
    if x is not None and y is not None:
        tx, ty = resolve_coords(x, y, monitor=monitor, display=cli.display)
    else:
        cur = get_cursor(cli.display)
        tx, ty = int(cur.get("x", 0)), int(cur.get("y", 0))
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        if x is not None and y is not None:
            cli.fake_motion(tx, ty)
        mod_codes: list[int] = []
        for m in (modifiers or []):
            sym = _KEY_ALIASES.get(m.lower(), m)
            kc = cli.keycode_for_sym_name(sym)
            if kc:
                cli.fake_key(kc, True)
                mod_codes.append(kc)
        cli.flush()
        try:
            for i in range(repeat):
                cli.fake_button(btn, True)
                cli.flush()
                time.sleep(0.012)
                cli.fake_button(btn, False)
                cli.flush()
                if i + 1 < repeat:
                    time.sleep(0.045)
        finally:
            for kc in reversed(mod_codes):
                cli.fake_key(kc, False)
            cli.flush()
    return {"ok": True, "x": tx, "y": ty, "button": button, "clicks": repeat}


def mouse_button(action: str, button: str = "left", display: str | None = None) -> dict[str, Any]:
    cli = _get_client(display)
    btn = _BUTTON_MAP.get(button.lower(), 1)
    press = action.strip().lower() == "down"
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        cli.fake_button(btn, press)
        cli.flush()
    return {"ok": True, "action": "down" if press else "up", "button": button}


def mouse_scroll(
    direction: str = "down",
    steps: int = 3,
    *,
    x: float | None = None,
    y: float | None = None,
    monitor: str | int | None = None,
    display: str | None = None,
) -> dict[str, Any]:
    cli = _get_client(display)
    dmap = {"up": 4, "down": 5, "left": 6, "right": 7}
    btn = dmap.get(direction.lower(), 5)
    n = max(1, min(60, int(steps)))
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        if x is not None and y is not None:
            tx, ty = resolve_coords(x, y, monitor=monitor, display=cli.display)
            cli.fake_motion(tx, ty)
        for _ in range(n):
            cli.fake_button(btn, True)
            cli.fake_button(btn, False)
        cli.flush()
    return {"ok": True, "direction": direction, "steps": n}


def mouse_drag(
    x1: float,
    y1: float,
    x2: float,
    y2: float,
    *,
    button: str = "left",
    duration: float = 0.25,
    steps: int = 16,
    monitor: str | int | None = None,
    display: str | None = None,
) -> dict[str, Any]:
    cli = _get_client(display)
    sx, sy = resolve_coords(x1, y1, monitor=monitor, display=cli.display)
    tx, ty = resolve_coords(x2, y2, monitor=monitor, display=cli.display)
    btn = _BUTTON_MAP.get(button.lower(), 1)
    n = max(4, min(60, int(steps)))
    dt = max(0.004, float(duration) / n)
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        cli.fake_motion(sx, sy)
        cli.fake_button(btn, True)
        cli.flush()
        try:
            for i in range(1, n + 1):
                t = i / n
                eased = 4 * t * t * t if t < 0.5 else 1 - pow(-2 * t + 2, 3) / 2
                cli.fake_motion(int(round(sx + (tx - sx) * eased)), int(round(sy + (ty - sy) * eased)))
                cli.flush()
                time.sleep(dt)
        finally:
            cli.fake_button(btn, False)
            cli.flush()
    return {"ok": True, "from": [sx, sy], "to": [tx, ty], "button": button}


def key_press(combo: str, repeat: int = 1, display: str | None = None) -> dict[str, Any]:
    cli = _get_client(display)
    syms = _parse_hotkey(combo)
    n = max(1, min(20, int(repeat)))
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        codes: list[int] = []
        for s in syms:
            kc = cli.keycode_for_sym_name(s)
            if not kc:
                return {"ok": False, "error": f"Unknown key symbol: {s}"}
            codes.append(kc)
        for _ in range(n):
            for kc in codes:
                cli.fake_key(kc, True)
            cli.flush()
            time.sleep(0.01)
            for kc in reversed(codes):
                cli.fake_key(kc, False)
            cli.flush()
            if n > 1:
                time.sleep(0.02)
    return {"ok": True, "key": combo, "repeat": n}


def key_hold(key: str, duration: float = 0.5, display: str | None = None) -> dict[str, Any]:
    cli = _get_client(display)
    syms = _parse_hotkey(key)
    dur = max(0.05, min(15.0, float(duration)))
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        codes = [cli.keycode_for_sym_name(s) for s in syms]
        if any(c == 0 for c in codes):
            return {"ok": False, "error": f"Unknown key: {key}"}
        try:
            for kc in codes:
                cli.fake_key(kc, True)
            cli.flush()
            time.sleep(dur)
        finally:
            for kc in reversed(codes):
                cli.fake_key(kc, False)
            cli.flush()
    return {"ok": True, "key": key, "duration": dur}


def key_type(text: str, *, paste: bool = False, enter: bool = False, display: str | None = None) -> dict[str, Any]:
    if not text and not enter:
        return {"ok": True, "typed": 0}
    disp = resolve_display(display)
    is_simple_ascii = all(32 <= ord(ch) <= 126 for ch in text) and len(text) <= 48
    if text and (paste or not is_simple_ascii):
        old = run_cmd(["xclip", "-o", "-selection", "clipboard"], display=disp, timeout=2.0)
        set_r = run_cmd(["xclip", "-i", "-selection", "clipboard"], display=disp, input_data=text, timeout=2.0)
        if not set_r["ok"]:
            return {"ok": False, "error": set_r["stderr"] or "xclip clipboard paste failed"}
        key_press("ctrl+v", display=disp)
        time.sleep(0.05)
        if old["ok"]:
            run_cmd(["xclip", "-i", "-selection", "clipboard"], display=disp, input_data=old["stdout"], timeout=2.0)
        if enter:
            key_press("Return", display=disp)
        return {"ok": True, "method": "clipboard_paste", "chars": len(text), "enter": enter}

    cli = _get_client(disp)
    with cli.lock:
        if not cli.xtst:
            return {"ok": False, "error": "libXtst.so.6 unavailable"}
        shift_kc = cli.keycode_for_sym_name("Shift_L")
        for ch in text:
            if ch in _CHAR_TO_KEYSYM:
                sym, need_shift = _CHAR_TO_KEYSYM[ch]
            else:
                sym, need_shift = ch, ("A" <= ch <= "Z")
            kc = cli.keycode_for_sym_name(sym)
            if not kc:
                continue
            if need_shift and shift_kc:
                cli.fake_key(shift_kc, True)
            cli.fake_key(kc, True)
            cli.fake_key(kc, False)
            if need_shift and shift_kc:
                cli.fake_key(shift_kc, False)
        if enter:
            ret_kc = cli.keycode_for_sym_name("Return")
            if ret_kc:
                cli.fake_key(ret_kc, True)
                cli.fake_key(ret_kc, False)
        cli.flush()
    return {"ok": True, "method": "xtest", "chars": len(text), "enter": enter}


def send_background_input(
    target: str,
    *,
    key: str | None = None,
    hold_seconds: float | None = None,
    text: str | None = None,
    enter: bool = False,
    click_x: int | None = None,
    click_y: int | None = None,
    mode: str = "auto",
    display: str | None = None,
) -> dict[str, Any]:
    disp = resolve_display(display)
    tool = find_lunar_bin("lunar-win")
    base = [tool, "--display", disp]
    if mode:
        base += ["--mode", mode]
    if click_x is not None and click_y is not None:
        r = run_cmd(base + ["click", target, str(int(click_x)), str(int(click_y))], display=disp)
        if not r["ok"]:
            return {"ok": False, "error": r["stderr"] or "lunar-win click failed"}
    if key:
        if hold_seconds is not None and float(hold_seconds) > 0:
            r = run_cmd(base + ["hold", target, key, str(float(hold_seconds))], display=disp, timeout=max(8.0, float(hold_seconds) + 5.0))
        else:
            r = run_cmd(base + ["key", target, key], display=disp)
        if not r["ok"]:
            return {"ok": False, "error": r["stderr"] or "lunar-win key failed"}
    if text:
        cmd = base + ["type", target, text]
        if enter:
            cmd.append("--enter")
        r = run_cmd(cmd, display=disp, timeout=max(10.0, len(text) * 0.05 + 8.0))
        if not r["ok"]:
            return {"ok": False, "error": r["stderr"] or "lunar-win type failed"}
    return {"ok": True, "display": disp, "target": target, "backend": "lunar-win"}
