#!/usr/bin/env python3
"""Persistent pre-warmed AT-SPI2 accessibility worker (JSON-lines over stdio).

Imports PyGObject/Atspi once, sets short D-Bus timeouts, and caches [e1], [e2]...
references to live Atspi.Accessible objects for millisecond UI inspection & action.
"""

from __future__ import annotations

import json
import select
import sys
import time
from typing import Any

try:
    import gi

    gi.require_version("Atspi", "2.0")
    from gi.repository import Atspi

    if hasattr(Atspi, "set_timeout"):
        Atspi.set_timeout(600, 1200)
except Exception as exc:
    sys.stdout.write(json.dumps({"ready": False, "error": f"AT-SPI2 unavailable: {exc}"}) + "\n")
    sys.stdout.flush()
    raise SystemExit(1)


INTERACTIVE_ROLES = {
    "push button",
    "toggle button",
    "check box",
    "radio button",
    "combo box",
    "entry",
    "password text",
    "text",
    "spin button",
    "slider",
    "menu item",
    "check menu item",
    "radio menu item",
    "menu",
    "menu bar",
    "link",
    "page tab",
    "list item",
    "tree item",
    "table cell",
    "icon",
    "switch",
    "document web",
}

TEXT_ROLES = {"text", "entry", "password text", "label", "heading", "paragraph", "static"}
VALUE_ROLES = {"slider", "spin button", "progress bar", "scroll bar"}
SYNTH_NAME_ROLES = {
    "list item",
    "push button",
    "toggle button",
    "page tab",
    "menu item",
    "check menu item",
    "radio menu item",
    "tree item",
    "table cell",
    "check box",
    "radio button",
    "switch",
}
NOISE_APP_PREFIXES = ("ibus-", "at-spi", "gsd-", "gnome-shell")
IDLE_EXIT_SECONDS = 180.0

REFS: dict[str, dict[str, Any]] = {}


def _safe_call(fn, default=None):
    try:
        return fn()
    except Exception:
        return default


def _state_labels(st_set) -> list[str]:
    if not st_set:
        return []
    out: list[str] = []
    for label, st in (
        ("focused", Atspi.StateType.FOCUSED),
        ("active", Atspi.StateType.ACTIVE),
        ("checked", Atspi.StateType.CHECKED),
        ("selected", Atspi.StateType.SELECTED),
        ("expanded", Atspi.StateType.EXPANDED),
        ("editable", Atspi.StateType.EDITABLE),
        ("enabled", Atspi.StateType.ENABLED),
    ):
        if _safe_call(lambda s=st: st_set.contains(s), False):
            out.append(label)
    return out


def _get_extents(node) -> tuple[dict[str, int] | None, dict[str, int] | None]:
    comp = _safe_call(node.get_component_iface)
    if not comp:
        return None, None
    rect = _safe_call(lambda: comp.get_extents(Atspi.CoordType.SCREEN))
    if not rect or rect.width <= 0 or rect.height <= 0:
        return None, None
    bounds = {"x": int(rect.x), "y": int(rect.y), "w": int(rect.width), "h": int(rect.height)}
    center = {"x": int(rect.x + rect.width // 2), "y": int(rect.y + rect.height // 2)}
    return bounds, center


def _get_actions(node) -> list[str]:
    ai = _safe_call(node.get_action_iface)
    if not ai:
        return []
    n = int(_safe_call(ai.get_n_actions, 0) or 0)
    names: list[str] = []
    for i in range(min(n, 8)):
        nm = _safe_call(lambda idx=i: ai.get_action_name(idx), "") or ""
        if nm:
            names.append(nm.strip().lower())
    return names


def _get_text(node, role: str) -> str:
    if role not in TEXT_ROLES:
        return ""
    ti = _safe_call(node.get_text_iface)
    if not ti:
        return ""
    cnt = int(_safe_call(ti.get_character_count, 0) or 0)
    if 0 < cnt <= 400:
        return (_safe_call(lambda: ti.get_text(0, min(cnt, 180)), "") or "").replace("\n", "\\n").strip()
    return ""


def _synthesize_label(node, role: str) -> str:
    """Extract a readable label from shallow descendant labels for unnamed GTK3 containers (e.g. ListBoxRow)."""
    if role not in SYNTH_NAME_ROLES:
        return ""
    parts: list[str] = []

    def _scan(cur, depth: int) -> None:
        if depth > 3 or len(parts) >= 2:
            return
        cc = int(_safe_call(cur.get_child_count, 0) or 0)
        for i in range(min(cc, 8)):
            if len(parts) >= 2:
                return
            ch = _safe_call(lambda idx=i, nd=cur: nd.get_child_at_index(idx))
            if ch is None:
                continue
            cr = (_safe_call(ch.get_role_name, "") or "").lower()
            cn = (_safe_call(ch.get_name, "") or "").strip()
            if cn and cr in {"label", "static", "heading", "paragraph", "text", "push button", "toggle button"}:
                if cn not in parts:
                    parts.append(cn[:70])
            elif cr in {"panel", "filler", "box", "table cell", "list item", "grouping"}:
                _scan(ch, depth + 1)

    _scan(node, 0)
    return " — ".join(parts)[:140]


def _get_value(node, role: str) -> float | None:
    if role not in VALUE_ROLES:
        return None
    vi = _safe_call(node.get_value_iface)
    if not vi:
        return None
    val = _safe_call(vi.get_current_value)
    return round(float(val), 2) if val is not None else None


def _is_active_frame(win_node) -> bool:
    st_set = _safe_call(win_node.get_state_set)
    return bool(st_set and _safe_call(lambda: st_set.contains(Atspi.StateType.ACTIVE), False))


def _list_desktop_apps() -> list[tuple[str, Any]]:
    desktop = _safe_call(lambda: Atspi.get_desktop(0))
    if desktop is None:
        return []
    n = int(_safe_call(desktop.get_child_count, 0) or 0)
    apps: list[tuple[str, Any]] = []
    for i in range(n):
        node = _safe_call(lambda idx=i: desktop.get_child_at_index(idx))
        if node is None:
            continue
        name = (_safe_call(node.get_name, "") or "").strip()
        apps.append((name, node))
    return apps


def _select_roots(
    scope: str,
    app_filter: str,
    active_title: str,
    active_pid: int | None,
) -> tuple[list[tuple[str, str, Any]], list[str]]:
    apps = _list_desktop_apps()
    app_names = [nm for nm, _ in apps]
    af = app_filter.strip().lower()
    at = active_title.strip().lower()

    if af:
        roots: list[tuple[str, str, Any]] = []
        for nm, anode in apps:
            if af in nm.lower():
                roots.append((nm, nm, anode))
        return roots, app_names

    if scope == "all":
        return [(nm, nm, anode) for nm, anode in apps], app_names

    # scope == "active" or "app": locate the single active top-level frame first
    active_hits: list[tuple[str, str, Any]] = []
    title_hits: list[tuple[str, str, Any]] = []
    pid_hits: list[tuple[str, str, Any]] = []
    for nm, anode in apps:
        cc = int(_safe_call(anode.get_child_count, 0) or 0)
        if active_pid:
            apid = _safe_call(anode.get_process_id, 0) or 0
            if apid == active_pid:
                for j in range(min(cc, 12)):
                    w = _safe_call(lambda idx=j, a=anode: a.get_child_at_index(idx))
                    if w is None:
                        continue
                    wtitle = (_safe_call(w.get_name, "") or "").strip()
                    pid_hits.append((nm, wtitle, w))
        for j in range(min(cc, 12)):
            w = _safe_call(lambda idx=j, a=anode: a.get_child_at_index(idx))
            if w is None:
                continue
            wtitle = (_safe_call(w.get_name, "") or "").strip()
            if _is_active_frame(w):
                active_hits.append((nm, wtitle, w))
            elif at and wtitle and (at in wtitle.lower() or wtitle.lower() in at):
                title_hits.append((nm, wtitle, w))

    if active_hits:
        return active_hits[:1], app_names
    if title_hits:
        return title_hits[:1], app_names
    if pid_hits:
        return pid_hits[:1], app_names
    if scope == "active" and (at or active_pid):
        # Active X11 window is not registered on AT-SPI2 (e.g., Xlib/SDL/Electron without a11y)
        return [], app_names
    useful = [
        (nm, "", anode)
        for nm, anode in apps
        if nm and not any(nm.lower().startswith(p) for p in NOISE_APP_PREFIXES)
    ]
    return useful[:4], app_names


def _node_record(node, app_name: str, win_title: str, role: str, st_set, include_extra: bool = True) -> dict[str, Any]:
    name = (_safe_call(node.get_name, "") or "").strip()
    desc = (_safe_call(node.get_description, "") or "").strip() if include_extra else ""
    text_val = _get_text(node, role) if include_extra else ""
    val = _get_value(node, role) if include_extra else None
    bounds, center = _get_extents(node)
    actions = _get_actions(node)
    states = _state_labels(st_set)
    rec: dict[str, Any] = {
        "app": app_name,
        "role": role,
        "name": name[:140],
    }
    if win_title and win_title != app_name:
        rec["window"] = win_title[:100]
    if text_val and text_val != name:
        rec["text"] = text_val[:160]
    if desc and desc != name:
        rec["description"] = desc[:100]
    if val is not None:
        rec["value"] = val
    if bounds:
        rec["bounds"] = bounds
        rec["center"] = center
    if states:
        rec["states"] = states
    if actions:
        rec["actions"] = actions
    return rec


def _format_compact(elements: list[dict[str, Any]]) -> str:
    lines: list[str] = []
    for el in elements:
        parts = [f"[{el['ref']}]", el["role"]]
        if el.get("name"):
            parts.append(f'"{el["name"]}"')
        if el.get("text"):
            parts.append(f'txt="{el["text"]}"')
        if "value" in el:
            parts.append(f"val={el['value']}")
        if el.get("center"):
            c = el["center"]
            parts.append(f"({c['x']},{c['y']})")
        st = el.get("states")
        if st:
            short = [s for s in st if s != "enabled"]
            if short:
                parts.append("[" + ",".join(short) + "]")
        acts = el.get("actions")
        if acts:
            parts.append("{" + ",".join(acts[:3]) + "}")
        lines.append(" ".join(parts))
    return "\n".join(lines)


def _handle_snapshot(params: dict[str, Any]) -> dict[str, Any]:
    t0 = time.monotonic()
    scope = str(params.get("scope", "active")).lower()
    app_filter = str(params.get("app") or "")
    query = str(params.get("query") or "").strip().lower()
    role_f = str(params.get("role") or "").strip().lower()
    only_inter = bool(params.get("only_interactive", True))
    only_vis = bool(params.get("only_visible", True))
    max_items = max(1, min(250, int(params.get("max_items", 80))))
    max_depth = max(2, min(22, int(params.get("max_depth", 14))))
    deadline = t0 + max(0.5, min(10.0, float(params.get("deadline", 3.0))))
    fmt = str(params.get("format", "compact")).lower()
    active_title = str(params.get("active_title") or "")
    active_pid = int(params["active_pid"]) if params.get("active_pid") else None

    roots, all_apps = _select_roots(scope, app_filter, active_title, active_pid)
    REFS.clear()
    elements: list[dict[str, Any]] = []
    next_id = 1
    truncated = False

    def walk(node, app_name: str, win_title: str, depth: int) -> None:
        nonlocal next_id, truncated
        if len(elements) >= max_items or depth > max_depth or time.monotonic() > deadline:
            if len(elements) >= max_items or time.monotonic() > deadline:
                truncated = True
            return
        st_set = _safe_call(node.get_state_set)
        if only_vis and depth >= 2 and st_set:
            if not _safe_call(lambda: st_set.contains(Atspi.StateType.SHOWING), False):
                return
        role = (_safe_call(node.get_role_name, "") or "").lower()
        is_inter = role in INTERACTIVE_ROLES
        actions = _get_actions(node) if (not only_inter or is_inter) else []
        include = True
        if only_inter and not is_inter and not actions:
            include = False
        if role_f and role_f not in role:
            include = False

        if include:
            name = (_safe_call(node.get_name, "") or "").strip()
            text_val = _get_text(node, role)
            if not name and not text_val:
                name = _synthesize_label(node, role)
            if name or text_val or is_inter or actions:
                desc = (_safe_call(node.get_description, "") or "").strip()
                hay = f"{name} {desc} {text_val} {role}".lower()
                if not query or query in hay:
                    bounds, center = _get_extents(node)
                    if not only_vis or bounds is not None or depth < 2:
                        ref = f"e{next_id}"
                        next_id += 1
                        val = _get_value(node, role)
                        states = _state_labels(st_set)
                        rec: dict[str, Any] = {
                            "ref": ref,
                            "app": app_name,
                            "role": role,
                            "name": name[:140],
                        }
                        if text_val and text_val != name:
                            rec["text"] = text_val[:160]
                        if desc and desc != name:
                            rec["description"] = desc[:100]
                        if val is not None:
                            rec["value"] = val
                        if bounds:
                            rec["bounds"] = bounds
                            rec["center"] = center
                        if states:
                            rec["states"] = states
                        if actions:
                            rec["actions"] = actions
                        REFS[ref] = {
                            "node": node,
                            "app": app_name,
                            "role": role,
                            "name": rec["name"],
                            "bounds": bounds,
                            "center": center,
                            "actions": actions,
                        }
                        elements.append(rec)

        cc = int(_safe_call(node.get_child_count, 0) or 0)
        for k in range(min(cc, 150)):
            if len(elements) >= max_items or time.monotonic() > deadline:
                truncated = True
                break
            ch = _safe_call(lambda idx=k, nd=node: nd.get_child_at_index(idx))
            if ch is not None:
                walk(ch, app_name, win_title, depth + 1)

    for aname, wtitle, rnode in roots:
        walk(rnode, aname, wtitle, 0)
        if len(elements) >= max_items or time.monotonic() > deadline:
            break

    res: dict[str, Any] = {
        "ok": True,
        "scope": scope,
        "apps": all_apps,
        "target_app": roots[0][0] if roots else None,
        "target_window": roots[0][1] if roots else None,
        "count": len(elements),
        "truncated": truncated,
        "duration_ms": round((time.monotonic() - t0) * 1000, 2),
    }
    if not roots and scope == "active" and (active_title or active_pid):
        res["active_window_not_accessible"] = True
        if active_title:
            res["active_window_title"] = active_title
    if fmt == "json":
        res["elements"] = elements
    else:
        res["tree"] = _format_compact(elements)
    return res


def _resolve_node(params: dict[str, Any]) -> tuple[dict[str, Any] | None, str | None]:
    ref = str(params.get("ref") or "").strip().lstrip("[]")
    if ref:
        entry = REFS.get(ref)
        if not entry:
            return None, f"Stale or unknown ref '{ref}'. Call ui_snapshot first."
        # Refresh live bounds quickly
        bounds, center = _get_extents(entry["node"])
        if bounds:
            entry["bounds"] = bounds
            entry["center"] = center
        return {**entry, "ref": ref}, None

    query = str(params.get("query") or "").strip().lower()
    role_f = str(params.get("role") or "").strip().lower()
    if not query and not role_f:
        return None, "Provide either 'ref' (from ui_snapshot) or 'query'/'role'."

    scope = str(params.get("scope", "active")).lower()
    app_filter = str(params.get("app") or "")
    target_idx = max(0, int(params.get("index", 0)))
    active_title = str(params.get("active_title") or "")
    active_pid = int(params["active_pid"]) if params.get("active_pid") else None
    deadline = time.monotonic() + max(0.5, min(6.0, float(params.get("deadline", 2.5))))

    roots, _ = _select_roots(scope, app_filter, active_title, active_pid)
    seen = 0
    found: dict[str, Any] | None = None

    def search(node, app_name: str, depth: int) -> None:
        nonlocal seen, found
        if found is not None or depth > 16 or time.monotonic() > deadline:
            return
        st_set = _safe_call(node.get_state_set)
        if depth >= 2 and st_set and not _safe_call(lambda: st_set.contains(Atspi.StateType.SHOWING), False):
            return
        role = (_safe_call(node.get_role_name, "") or "").lower()
        name = (_safe_call(node.get_name, "") or "").strip()
        desc = (_safe_call(node.get_description, "") or "").strip()
        text_val = _get_text(node, role)
        if not name and not text_val and role in SYNTH_NAME_ROLES:
            name = _synthesize_label(node, role)
        role_ok = (not role_f) or (role_f in role)
        q_ok = (not query) or (query in f"{name} {desc} {text_val}".lower())
        if role_ok and q_ok and (name or text_val or role_f):
            if seen == target_idx:
                bounds, center = _get_extents(node)
                found = {
                    "node": node,
                    "app": app_name,
                    "role": role,
                    "name": name[:140],
                    "bounds": bounds,
                    "center": center,
                    "actions": _get_actions(node),
                    "states": _state_labels(st_set),
                    "text": text_val,
                }
                return
            seen += 1
        cc = int(_safe_call(node.get_child_count, 0) or 0)
        for k in range(min(cc, 150)):
            if found is not None or time.monotonic() > deadline:
                break
            ch = _safe_call(lambda idx=k, nd=node: nd.get_child_at_index(idx))
            if ch is not None:
                search(ch, app_name, depth + 1)

    for aname, _wtitle, rnode in roots:
        search(rnode, aname, 0)
        if found is not None:
            break
    if found is None:
        return None, f"No visible element matching query={query!r} role={role_f!r}"
    return found, None


def _handle_do_action(params: dict[str, Any]) -> dict[str, Any]:
    t0 = time.monotonic()
    entry, err = _resolve_node(params)
    if err or not entry:
        return {"ok": False, "error": err or "Element not found"}
    node = entry["node"]
    verb = str(params.get("action", "click")).strip().lower()
    center = entry.get("center")

    if verb == "focus":
        comp = _safe_call(node.get_component_iface)
        ok = bool(comp and _safe_call(comp.grab_focus, False))
        return {
            "ok": ok,
            "method": "atspi_focus",
            "name": entry["name"],
            "role": entry["role"],
            "center": center,
            "duration_ms": round((time.monotonic() - t0) * 1000, 2),
        }

    if verb == "scroll_to":
        comp = _safe_call(node.get_component_iface)
        ok = False
        if comp and hasattr(comp, "scroll_to"):
            ok = bool(_safe_call(lambda: comp.scroll_to(Atspi.ScrollType.ANYWHERE), False))
        return {
            "ok": ok,
            "method": "atspi_scroll_to",
            "name": entry["name"],
            "role": entry["role"],
            "center": center,
            "duration_ms": round((time.monotonic() - t0) * 1000, 2),
        }

    if verb == "get_value":
        vi = _safe_call(node.get_value_iface)
        if not vi:
            return {"ok": False, "error": "Element has no value interface"}
        return {
            "ok": True,
            "value": _safe_call(vi.get_current_value),
            "min": _safe_call(vi.get_minimum_value),
            "max": _safe_call(vi.get_maximum_value),
            "duration_ms": round((time.monotonic() - t0) * 1000, 2),
        }

    if verb == "set_value":
        vi = _safe_call(node.get_value_iface)
        if not vi or params.get("value") is None:
            return {"ok": False, "error": "Element has no value interface or missing value"}
        ok = bool(_safe_call(lambda: vi.set_current_value(float(params["value"])), False))
        return {
            "ok": ok,
            "value": _safe_call(vi.get_current_value),
            "duration_ms": round((time.monotonic() - t0) * 1000, 2),
        }

    # Try AT-SPI2 Action interface (click/press/activate/toggle/expand/etc.)
    ai = _safe_call(node.get_action_iface)
    if ai:
        n = int(_safe_call(ai.get_n_actions, 0) or 0)
        if n > 0:
            pref_words = (verb, "click", "press", "activate", "toggle", "jump", "open") if verb in {"click", "activate", "press"} else (verb,)
            chosen_idx = -1
            chosen_name = ""
            for i in range(n):
                an = (_safe_call(lambda idx=i: ai.get_action_name(idx), "") or "").strip().lower()
                if an == verb:
                    chosen_idx, chosen_name = i, an
                    break
            if chosen_idx < 0:
                for i in range(n):
                    an = (_safe_call(lambda idx=i: ai.get_action_name(idx), "") or "").strip().lower()
                    if any(w in an for w in pref_words):
                        chosen_idx, chosen_name = i, an
                        break
            if chosen_idx < 0 and verb in {"click", "activate", "press"}:
                chosen_idx = 0
                chosen_name = (_safe_call(lambda: ai.get_action_name(0), "") or "default").strip().lower()
            if chosen_idx >= 0:
                ok = bool(_safe_call(lambda: ai.do_action(chosen_idx), False))
                if ok:
                    return {
                        "ok": True,
                        "method": f"atspi_action:{chosen_name}",
                        "name": entry["name"],
                        "role": entry["role"],
                        "center": center,
                        "duration_ms": round((time.monotonic() - t0) * 1000, 2),
                    }

    if center:
        return {
            "ok": True,
            "needs_x11_click": True,
            "name": entry["name"],
            "role": entry["role"],
            "center": center,
            "duration_ms": round((time.monotonic() - t0) * 1000, 2),
        }
    return {"ok": False, "error": f"Element '{entry['name']}' has no AT-SPI2 action or screen bounds"}


def _handle_set_text(params: dict[str, Any]) -> dict[str, Any]:
    t0 = time.monotonic()
    entry, err = _resolve_node(params)
    if err or not entry:
        return {"ok": False, "error": err or "Element not found"}
    node = entry["node"]
    text = str(params.get("text", ""))
    clear = bool(params.get("clear", True))
    center = entry.get("center")

    comp = _safe_call(node.get_component_iface)
    if comp:
        _safe_call(comp.grab_focus)

    ed = _safe_call(node.get_editable_text_iface)
    if ed:
        if clear:
            ok = bool(_safe_call(lambda: ed.set_text_contents(text), False))
        else:
            ti = _safe_call(node.get_text_iface)
            old = ""
            if ti:
                cnt = int(_safe_call(ti.get_character_count, 0) or 0)
                if cnt > 0:
                    old = _safe_call(lambda: ti.get_text(0, cnt), "") or ""
            ok = bool(_safe_call(lambda: ed.set_text_contents(old + text), False))
        if ok:
            return {
                "ok": True,
                "method": "atspi_editable_text",
                "name": entry["name"],
                "role": entry["role"],
                "chars": len(text),
                "center": center,
                "duration_ms": round((time.monotonic() - t0) * 1000, 2),
            }

    if center:
        return {
            "ok": True,
            "needs_x11_type": True,
            "name": entry["name"],
            "role": entry["role"],
            "center": center,
            "clear": clear,
            "duration_ms": round((time.monotonic() - t0) * 1000, 2),
        }
    return {"ok": False, "error": f"Element '{entry['name']}' is not editable and has no bounds"}


def _handle_wait_for(params: dict[str, Any]) -> dict[str, Any]:
    t0 = time.monotonic()
    condition = str(params.get("condition", "exists")).strip().lower()
    timeout = max(0.2, min(20.0, float(params.get("timeout", 5.0))))
    poll = max(0.04, min(0.5, float(params.get("interval", 0.06))))
    deadline = t0 + timeout
    expect_text = str(params.get("text_contains") or "").strip().lower()

    while time.monotonic() <= deadline:
        entry, _ = _resolve_node({**params, "deadline": 0.8})
        if condition == "gone":
            if entry is None:
                return {"ok": True, "condition": condition, "duration_ms": round((time.monotonic() - t0) * 1000, 1)}
        elif entry is not None:
            states = entry.get("states", [])
            if condition in {"exists", "showing", "visible"}:
                return {
                    "ok": True,
                    "condition": condition,
                    "element": {k: v for k, v in entry.items() if k != "node"},
                    "duration_ms": round((time.monotonic() - t0) * 1000, 1),
                }
            if condition in {"focused", "enabled", "checked", "selected"} and condition in states:
                return {
                    "ok": True,
                    "condition": condition,
                    "element": {k: v for k, v in entry.items() if k != "node"},
                    "duration_ms": round((time.monotonic() - t0) * 1000, 1),
                }
            if condition == "text_contains":
                hay = f"{entry.get('name', '')} {entry.get('text', '')}".lower()
                if expect_text in hay:
                    return {
                        "ok": True,
                        "condition": condition,
                        "element": {k: v for k, v in entry.items() if k != "node"},
                        "duration_ms": round((time.monotonic() - t0) * 1000, 1),
                    }
        time.sleep(poll)

    return {"ok": False, "error": f"Timed out after {timeout}s waiting for condition='{condition}'"}


def _handle_status() -> dict[str, Any]:
    apps = _list_desktop_apps()
    summary = []
    for nm, node in apps:
        cc = int(_safe_call(node.get_child_count, 0) or 0)
        summary.append({"name": nm, "windows": cc})
    return {"ok": True, "app_count": len(summary), "apps": summary, "refs_cached": len(REFS)}


def main() -> int:
    sys.stdout.write(json.dumps({"ready": True}) + "\n")
    sys.stdout.flush()
    while True:
        ready, _, _ = select.select([sys.stdin], [], [], IDLE_EXIT_SECONDS)
        if not ready:
            # Free ~23 MB RAM when idle; a11y.py respawns transparently in ~65 ms on demand
            return 0
        raw = sys.stdin.readline()
        if not raw:
            return 0
        line = raw.strip()
        if not line:
            continue
        try:
            req = json.loads(line)
            cmd = req.get("cmd", "")
            params = req.get("params") or {}
            if cmd == "ping":
                resp: dict[str, Any] = {"ok": True}
            elif cmd == "status":
                resp = _handle_status()
            elif cmd == "snapshot":
                resp = _handle_snapshot(params)
            elif cmd == "do_action":
                resp = _handle_do_action(params)
            elif cmd == "set_text":
                resp = _handle_set_text(params)
            elif cmd == "wait_for":
                resp = _handle_wait_for(params)
            else:
                resp = {"ok": False, "error": f"Unknown worker cmd: {cmd}"}
        except Exception as exc:
            resp = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
