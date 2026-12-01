#!/usr/bin/env python3
"""Generate plugins/Prophecy/skins/: the Prophetic skin (TUI.json, Q-Links.json and its images).

The SDK's build.py copies a project's skins/ folder as it is (gen_ui.py is not run), so this replaces
the ui.json pages with:
  - 8 function keys, each holding its pages as sub-pages (32 pages, the MPC maximum);
  - Q-Link banks by row, top row first (an 8-knob Force gets the top two rows);
  - a hardware look: knurled knobs with an amber value arc, faders, LED buttons and ladders, the
    wheels and the ribbon, readout windows with large values;
  - text sized for the 6.9" screen at about 50 cm (labels 30 px, values 32-36 px; see docs/UI.md);
  - this project's own labels and help text (tools/skin_text.py), with a HELP switch on every page.
Nothing here comes from the ROMs: the images are drawn by this script (tools/make_ui_kit.py's
raster helpers) and the text is our own.

Usage: py tools/gen_prophecy_skin.py [params.json] [-o plugins/Prophecy/skins]
  params.json: the plugin's parameters as host_sim dumps them (the SDK build writes
  out/mpc/Prophecy/build/params.json: py tools/stage_mpc.py --no-build, then
  py extern/mpc-plugin-builder-sdk/tools/build.py out/mpc/Prophecy --target native).
"""
from __future__ import annotations

import argparse
import json
import math
import os
import runpy
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SDK_TOOLS = REPO / "extern" / "mpc-plugin-builder-sdk" / "tools"
sys.path.insert(0, str(SDK_TOOLS))
sys.path.insert(0, str(REPO / "tools"))
import gen_ui as G          # noqa: E402  (TUI.json building blocks)
import make_ui_kit as K     # noqa: E402  (raster helpers, PNG writer)
import skin_text as T       # noqa: E402  (labels, help text)

obj, Obj = G.obj, G.Obj

# ---- look ----------------------------------------------------------------------------------------
FONT = "Titillium Web"
LINE = 1.521           # JUCE font height = ascent + descent; Titillium Web: 1.133 + 0.388 em
C_BG = "ff141517"
C_PLATE = "ff1f2023"
C_PLATE_HI = "ff2d2e33"
C_SILK = "ffe9e4da"
C_ACCENT = "ffffae3d"
C_LCD = "ff0b1411"
C_LCD_TEXT = "ff9df3d4"
C_DIM = "ffa39f97"
C_MUTED = "ff8f8b84"
C_PANEL = "ff0f1012"
RGB = lambda a: K.parse_argb(a)


def jh(css_px):
    """JUCE font height for a CSS-style font size (px)."""
    return float(round(css_px * LINE))


# ---- geometry (tab coordinates: 1280 x 628) ---------------------------------------------------
HEADER_H = 52
ROW_Y = [60, 202, 344, 486]
ROW_H = 134
SLOT_X = [40, 340, 640, 940]
SLOT_W = 300
PLATE_X, PLATE_W = 16, 1248
LABEL_Y, LABEL_H = 3, 46          # inside a slot
CTRL_Y = 52                       # control row, 80 px tall

KEYS = [("PLAY", ["PERF", "DEFINE", "ARP/GLB"]),
        ("OSC", ["OSC", "OSC KT", "PITCH EG", "VOICE"]),
        ("MODEL", ["STD", "COMB", "MOD", "O1 VPM", "O2 VPM", "BRASS", "REED", "PLUCK"]),
        ("MIX", ["MIXER", "SHAPE"]),
        ("FILTER", ["FILTER1", "FILTER2"]),
        ("AMP", ["AMP", "AMP EG"]),
        ("EG/LFO", ["EG1", "EG2", "EG3", "EG4", "LFO1", "LFO2", "LFO3", "LFO4"]),
        ("FX", ["DIST/WAH", "CHO/DLY", "REV/EQ"])]

PERF = ["Perf Knob 1", "Perf Knob 2", "Perf Knob 3", "Perf Knob 4",
        "Perf Knob 5", "Volume", "Transpose", "Voices",
        "PE1 On", "PE2 On", "PE3 On", "PE4 On",
        "Wheel 1", "Wheel 2", "Wheel 3", "Ribbon"]
VOICE = ["Porta SW", "Porta Mode", "Porta Time", "Porta VelCtl",
         "Key Prio", "Trigger", "Trig Vel", "Trig Above",
         "Scale Key", "Scale Type", "Rand Pitch", "F Routing",
         "AT Bend", "Noise LPF", "Noise LPF KT", "OSC Set"]
NEW_TEXT = {
    "Wheel 1": ("WHEEL 1", "Sends what the program assigns to Wheel 1: pitch bend in every factory program. It does not spring back to the centre."),
    "Wheel 2": ("WHEEL 2", "Sends what the program assigns to Wheel 2: MIDI CC#1 in every factory program."),
    "Wheel 3": ("WHEEL 3 (LOG)", "The log's sprung wheel. Up sends Wheel3+, down Wheel3- (CC#2 and CC#3 in most factory programs). It does not spring back."),
    "Ribbon": ("RIBBON (LOG)", "The ribbon on the log. Slide left and right for position (Ribbon X, CC#16 in most programs); drag up for pressure (Ribbon Z, CC#17)."),
}


# ---- JSON helpers ------------------------------------------------------------------------------
def dump_compact(v):
    if isinstance(v, Obj):
        return "{" + ",".join(json.dumps(str(k)) + ":" + dump_compact(x) for k, x in v) + "}"
    if isinstance(v, dict):
        return dump_compact(Obj(v.items()))
    if isinstance(v, (list, tuple)):
        return "[" + ",".join(dump_compact(x) for x in v) + "]"
    if isinstance(v, bool):
        return "true" if v else "false"
    if v is None:
        return "null"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return repr(v)
    return json.dumps(v, ensure_ascii=False)


def rect(x, y, w, h):
    return "%d %d %d %d" % (round(x), round(y), round(w), round(h))


def text_style(px, colour, style="SemiBold", just="left verticallyCentred", case="Original"):
    return obj(("version", 1), ("font", obj(("version", 1), ("name", FONT), ("style", style), ("height", jh(px)))),
               ("colour", colour), ("justification", just), ("case", case))


def label(kind, px, colour, style="SemiBold", just="left verticallyCentred", text=None, handle=None, case="Original"):
    # A label draws only while its handle exists, fixed text included (device test, 0.2.0): text bound to
    # "Invalid" or to "Data" on a page (no Data there) stays blank. Page-level fixed text therefore binds
    # to Parameter 0 (Volume, always there); inside a control definition pass handle="Data".
    handle = handle or ("Parameter 0" if kind == "Text" else "Data")
    pairs = [("version", 1), ("textStyle", text_style(px, colour, style, just, case)), ("type", kind), ("handleName", handle)]
    if text is not None:
        pairs.append(("text", text))
    return Obj(pairs)


def fill(colour, image=""):
    return obj(("version", 1), ("colour", colour), ("image", image))


def button(on, off, bid, n, handle="Data"):
    return obj(("version", 2), ("onImage", on), ("offImage", off), ("buttonId", bid), ("numButtonsInGroup", n),
               ("handleName", handle), ("gestureBehaviour", "Instant"))


def E(name, type_name, data, bounds, focus="No", invalid="Show", when="Always", remap=(), inv=None):
    return G.entry(name, type_name, data, bounds, focus, invalid, when, remap, inv)


# ---- images ------------------------------------------------------------------------------------
FRAMES = 64


def stripes_knurl(cx, cy):
    a_dark, a_light = RGB("ff1b1c1f"), RGB("ff2e2f34")

    def f(px, py):
        a = math.atan2(px - cx, -(py - cy)) % (2 * math.pi)
        return a_dark if int(a / (2 * math.pi) * 36) % 2 == 0 else a_light
    return f


def render_knob(size, bipolar):
    s = size / 104.0
    cx = cy = size / 2.0
    st = K.Canvas(size, size)
    for i in range(11):
        a = math.radians(-135 + 27 * i)
        K.capsule(st, cx + 47 * s * math.sin(a), cy - 47 * s * math.cos(a), cx + 51 * s * math.sin(a), cy - 51 * s * math.cos(a),
                  2.0 * s, RGB("ff5c5d63"))
    K.arc(st, cx, cy, 38.5 * s, 45.5 * s, math.radians(-135), math.radians(135), RGB("ff34353a"))
    K.circle(st, cx, cy + 3 * s, 35.5 * s, K.with_alpha(RGB("ff000000"), 150))
    K.circle(st, cx, cy, 35 * s, stripes_knurl(cx, cy))
    K.circle(st, cx, cy, 28 * s, K.vgrad(cy - 28 * s, cy + 28 * s, RGB("ff55565c"), RGB("ff202125")))
    rows = []
    for i in range(FRAMES):
        t = i / (FRAMES - 1.0)
        c = st.copy()
        a = -135 + 270 * t
        z = 0.0 if bipolar else -135.0
        if abs(a - z) > 0.5:
            K.arc(c, cx, cy, 38.5 * s, 45.5 * s, math.radians(min(a, z)), math.radians(max(a, z)), RGB(C_ACCENT))
        r = math.radians(a)
        K.capsule(c, cx + 7 * s * math.sin(r), cy - 7 * s * math.cos(r), cx + 27 * s * math.sin(r), cy - 27 * s * math.cos(r),
                  4.0 * s, RGB("fff4f0e8"))
        rows.extend(c.rows())
    return rows


def render_ladder(w, h, n=12):
    """n + 1 frames: 0..n segments lit"""
    seg_w = (w - (n - 1) * 2) / float(n)
    rows = []
    for lit in range(n + 1):
        c = K.Canvas(w, h)
        for k in range(n):
            sh = 24 + k * (h - 26) / (n - 1)
            x = k * (seg_w + 2)
            K.rrect(c, x, h - 2 - sh, seg_w, sh, 2.0, RGB(C_ACCENT) if k < lit else RGB("ff2a2b2f"))
        rows.extend(c.rows())
    return rows


def render_wheel(bipolar):
    w, h = 80, 80
    rows = []
    for i in range(FRAMES):
        t = i / (FRAMES - 1.0)
        c = K.Canvas(w, h)
        K.rrect(c, 0, 0, 60, 80, 6.0, RGB("ff0a0a0b"))
        off = -t * 70

        def ridge(px, py, off=off):
            base = RGB("ff4a4b51") if (py - off) % 7 < 3 else RGB("ff26272b")
            edge = min(1.0, abs(px - 30.0) / 24.0) ** 2 * 0.65
            vert = min(1.0, max(0.0, (abs(py - 40.0) - 22) / 14.0)) * 0.6
            return K.mix(base, RGB("ff000000"), min(1.0, edge + vert))
        K.rrect(c, 6, 5, 48, 70, 4.0, ridge)
        K.rrect(c, 2, 4 + (1 - t) * 66, 56, 3, 1.5, RGB("fff4f0e8"))
        K.rrect(c, 66, 0, 10, 80, 3.0, RGB("ff0a0a0b"))
        y = 76 - t * 72
        z = 40.0 if bipolar else 76.0
        if abs(y - z) > 0.5:
            K.rrect(c, 68, min(y, z), 6, abs(y - z), 2.0, RGB(C_ACCENT))
        rows.extend(c.rows())
    return rows


def led_button(w, h, on, led_y=None, body=True, led=True):
    """A push button: body (rubber, drop shadow) and LED. A switch's segments draw the body as a separate
    image under their caption and the LED as the button's own (transparent) image above it, so the caption
    never sits on top of the button (text above a button can take its touches)."""
    c = K.Canvas(w, h)
    if body:
        K.rrect(c, 1, 3, w - 2, h - 4, 7.0, K.with_alpha(RGB("ff000000"), 150))
        K.rrect(c, 1, 1, w - 2, h - 4, 7.0, K.vgrad(1, h - 3, RGB("ff3d3e44"), RGB("ff2a2b30")))
        K.rrect_outline(c, 1, 1, w - 2, h - 4, 7.0, 1.0, RGB("ff0c0c0d"))
    if led:
        ly = led_y if led_y is not None else (h - 4) / 2.0 + 1
        if on:
            K.circle(c, w / 2.0, ly, 11, K.with_alpha(RGB(C_ACCENT), 70))
        K.circle(c, w / 2.0, ly, 6, RGB(C_ACCENT) if on else RGB("ff4a2d14"))
    return c.rows()


def outline_box(w, h, colour, thick, fill_c=None, radius=6.0):
    c = K.Canvas(w, h)
    if fill_c:
        K.rrect(c, 1, 1, w - 2, h - 2, radius, fill_c)
    K.rrect_outline(c, 1, 1, w - 2, h - 2, radius, thick, colour)
    return c.rows()


def render_images(out):
    th = K.make_theme("amber", accent=C_ACCENT)
    imgs = {}

    def put(name, width, rows, frames=1):
        K.write_png(str(out / name), width, rows)
        imgs[name] = frames
    put("knob_uni.png", 96, render_knob(96, False), FRAMES)
    put("knob_bi.png", 96, render_knob(96, True), FRAMES)
    put("fader_uni.png", 126, K.render_fader(126, 44, FRAMES, th, False, False), FRAMES)
    put("fader_bi.png", 126, K.render_fader(126, 44, FRAMES, th, True, False), FRAMES)
    put("ladder.png", 126, render_ladder(126, 56), 13)
    put("wheel_uni.png", 80, render_wheel(False), FRAMES)
    put("wheel_bi.png", 80, render_wheel(True), FRAMES)
    put("toggle_on.png", 120, led_button(120, 62, True))
    put("toggle_off.png", 120, led_button(120, 62, False))
    for n in (2, 3, 4):
        w = seg_width(n)
        put("segbody%d.png" % n, w, led_button(w, 72, False, led=False))
        put("seg%d_on.png" % n, w, led_button(w, 72, True, led_y=16, body=False))
        put("seg%d_off.png" % n, w, led_button(w, 72, False, led_y=16, body=False))
    put("help_off.png", 150, outline_box(150, 44, RGB(C_ACCENT), 2.0))
    put("help_on.png", 150, outline_box(150, 44, RGB(C_ACCENT), 4.0, K.with_alpha(RGB(C_ACCENT), 60)))
    put("target_off.png", 294, outline_box(294, 128, K.with_alpha(RGB("ffffffff"), 45), 2.0, K.with_alpha(RGB("ff000000"), 46)))
    put("target_on.png", 294, outline_box(294, 128, RGB(C_ACCENT), 3.0, K.with_alpha(RGB(C_ACCENT), 30)))
    put("close.png", 150, outline_box(150, 46, RGB(C_ACCENT), 2.0))
    ch = K.Canvas(24, 24)
    K.capsule(ch, 5, 9, 12, 16, 2.5, RGB(C_LCD_TEXT))
    K.capsule(ch, 12, 16, 19, 9, 2.5, RGB(C_LCD_TEXT))
    put("chevron.png", 24, ch.rows())
    rb = K.Canvas(272, 80)
    K.rrect(rb, 0, 0, 272, 80, 6.0, RGB("ff0b0c0d"))
    for x in range(34, 272, 34):
        K.rrect(rb, x, 4, 1, 72, 0.0, K.with_alpha(RGB("ffffffff"), 16))
    put("ribbon.png", 272, rb.rows())
    pk = K.Canvas(28, 28)
    K.circle(pk, 14, 14, 13, K.with_alpha(RGB(C_ACCENT), 70))
    K.circle(pk, 14, 14, 8, RGB(C_ACCENT))
    put("puck.png", 28, pk.rows())
    return imgs


def seg_width(n):
    return int((272 - 6 * (n - 1)) // n)


# ---- slot components (shared definitions) ------------------------------------------------------
def focus_child():
    return E("focus", "Focus", G.focus_data(C_ACCENT), rect(0, 0, SLOT_W, ROW_H), when="WhenFocussed")


def lcd(x, y, w, h, px, just="right verticallyCentred", handle="Data"):
    pad = 10
    return [E("lcd", "Image", fill(C_LCD), rect(x, y, w, h)),
            E("value", "Label", label("Value", px, C_LCD_TEXT, "SemiBold", just, handle=handle), rect(x + pad, y, w - 2 * pad, h))]


def actions(overlay, double=True):
    return G.control_actions(overlay, double_click=double)


def comp(acts, children):
    return G.component_definition(acts, children, "00000000")


def slot_defs(imgs):
    d = {}
    for pol in ("uni", "bi"):
        ov = "knob overlay bipolar" if pol == "bi" else "knob overlay"
        d["pkKnob_" + pol] = comp(actions(ov), [focus_child(),
            E("knob", "Knob", G.knob_filmstrip_data("knob_%s.png" % pol, imgs["knob_%s.png" % pol]), rect(14, CTRL_Y, 80, 80)),
            *lcd(108, CTRL_Y + 11, 178, 58, 36)])
        d["pkFader_" + pol] = comp(actions(ov), [focus_child(),
            E("fader", "Knob", G.knob_filmstrip_data("fader_%s.png" % pol, FRAMES, "Horizontal"), rect(14, CTRL_Y + 18, 126, 44)),
            *lcd(154, CTRL_Y + 13, 132, 54, 32)])
        d["pkWheel_" + pol] = comp(actions(ov), [focus_child(),
            E("wheel", "Knob", G.knob_filmstrip_data("wheel_%s.png" % pol, FRAMES, "Vertical"), rect(14, CTRL_Y, 80, 80)),
            *lcd(108, CTRL_Y + 11, 178, 58, 36)])
    d["pkBar"] = comp(actions("knob overlay"), [focus_child(),
        E("bar", "Knob", G.knob_filmstrip_data("ladder.png", imgs["ladder.png"], "Horizontal"), rect(14, CTRL_Y + 12, 126, 56)),
        *lcd(154, CTRL_Y + 13, 132, 54, 32)])
    d["pkToggle"] = comp(actions("knob overlay", double=False), [focus_child(),
        E("toggle", "Button", button("toggle_on.png", "toggle_off.png", 1, 1), rect(14, CTRL_Y + 9, 120, 62)),
        *lcd(148, CTRL_Y + 12, 138, 56, 32)])
    for n in (2, 3, 4):
        w = seg_width(n)
        kids = [focus_child()]
        for i in range(n):
            kids.append(E("seg %d" % i, "Button", button("seg%d_on.png" % n, "seg%d_off.png" % n, i, n), rect(14 + i * (w + 6), CTRL_Y + 4, w, 72)))
        d["pkSeg%d" % n] = comp(actions("menu overlay", double=False), kids)
    d["pkMenu"] = comp(actions("menu overlay"), [focus_child(),
        *lcd(14, CTRL_Y + 9, 272, 62, 36, "left verticallyCentred"),
        E("chevron", "Image", fill("0", "chevron.png"), rect(252, CTRL_Y + 28, 24, 24))])
    d["pkRibbon"] = comp([G.action("Mouse Down", "Q-Link", "X", "")], [focus_child(),
        E("strip", "Image", fill("0", "ribbon.png"), rect(14, CTRL_Y, 272, 80)),
        E("xname", "Label", label("Text", 22, C_DIM, text="X", handle="Data"), rect(170, CTRL_Y + 2, 20, 32)),
        E("xval", "Label", label("Value", 26, C_LCD_TEXT, handle="X"), rect(190, CTRL_Y + 2, 44, 32)),
        E("zname", "Label", label("Text", 22, C_DIM, text="Z", handle="Data"), rect(234, CTRL_Y + 2, 20, 32)),
        E("zval", "Label", label("Value", 26, C_LCD_TEXT, handle="Z"), rect(252, CTRL_Y + 2, 34, 32)),
        E("pad", "XYPad", obj(("version", 1), ("xPositionHandle", "X"), ("yPositionHandle", "Z"), ("image", "puck.png")), rect(14, CTRL_Y, 272, 80))])
    # The help switch, its tap targets and CLOSE: buttons inside definitions bound to Data, which the page
    # maps to the Help / Help Item parameters, as every working switch is built; a Button placed on the page
    # itself did nothing on the device. Their text sits under the button (the images are see-through there).
    d["pkHelp"] = comp([], [
        E("text", "Label", label("Text", 24, C_ACCENT, "Bold", "horizontallyCentred verticallyCentred", text="? HELP", handle="Data"), rect(0, 0, 150, 44)),
        E("button", "Button", button("help_on.png", "help_off.png", 1, 1), rect(0, 0, 150, 44))])
    for k in range(1, 17):
        d["pkTarget%d" % k] = comp([], [E("button", "Button", button("target_on.png", "target_off.png", k, 17), rect(0, 0, 294, 128))])
    d["pkClose"] = comp([], [
        E("text", "Label", label("Text", 24, C_ACCENT, "Bold", "horizontallyCentred verticallyCentred", text="X  CLOSE", handle="Data"), rect(0, 0, 150, 46)),
        E("button", "Button", button("close.png", "close.png", 0, 17), rect(0, 0, 150, 46))])
    return d


# ---- pages -------------------------------------------------------------------------------------
def load_base_pages():
    tmp = Path(tempfile.gettempdir()) / "prophetic_ui_base.json"
    argv = sys.argv
    sys.argv = ["gen_prophecy_ui.py", str(tmp)]
    try:
        g = runpy.run_path(str(REPO / "tools" / "gen_prophecy_ui.py"))
    finally:
        sys.argv = argv
    return g


def control_kind(c, base, params_by_name):
    """kind and details for one ui.json control"""
    n = c["param"]
    p = params_by_name[n]
    w = c.get("widget")
    bi = c.get("polarity") == "bipolar"
    if w == "knob":
        return "knob", bi
    if w == "fader":
        return "fader", bi
    if w == "switch":
        return ("toggle", False) if p["kind"] == "bool" else ("seg", False)
    if w == "slider":
        return ("menu", False) if c.get("overlay") == "menu" else ("bar", False)
    return "knob", bi


def seg_captions(choices):
    """the captions an n-way switch shows, or None when they do not fit (the switch becomes a menu)"""
    n = len(choices)
    if n < 2 or n > 4:
        return None
    room = seg_width(n) - 10
    fits = lambda names: all(len(t) * 0.55 * 26 <= room for t in names)
    if fits(choices):
        return list(choices)
    pre = os.path.commonprefix(choices)
    if len(pre) >= 2 and all(0 < len(x) - len(pre) <= 3 for x in choices):
        tails = [x[len(pre):] for x in choices]
        if fits(tails):
            return tails
    return None


def range_text(name, base, choices):
    if choices:
        return ", ".join(choices) if len(choices) <= 6 else "%d choices, %s to %s" % (len(choices), choices[0], choices[-1])
    if name in base["PARAMS"]:
        p = base["PARAMS"][name]
        f = p["fmt"]
        return "%s to %s" % (T.fmtv(f, p["lo"]), T.fmtv(f, p["hi"]))
    if name == "Volume":
        return "-24 to +24 dB"
    if name == "Master Tune":
        return "430.0 to 450.0 Hz"
    if name in base["EXTRA"]:
        _, lo, hi = base["EXTRA"][name]
        return "%s to %s" % (T.fmtv("S" if lo < 0 else "N", lo), T.fmtv("S" if lo < 0 else "N", hi))
    if name in ("Wheel 1", "Wheel 3"):
        return "-64 to +63"
    return "0 to 127"


def build_pages(base, params_by_name):
    src = {p["name"]: p["controls"] for p in base["pages"]}
    ctl = {c["param"]: c for cs in src.values() for c in cs if "param" in c}
    pages = []
    for key, subs in KEYS:
        for sub in subs:
            if sub == "PERF":
                spec = [ctl.get(n, {"param": n}) for n in PERF]
            elif sub == "VOICE":
                spec = [ctl[n] for n in VOICE]
            else:
                spec = list(src[sub])
                if sub == "MIXER":
                    spec = [c if c.get("widget") != "empty" else ctl["Idle Sleep"] for c in spec]
            controls = []
            for c in spec:
                if c.get("widget") == "empty" or "param" not in c:
                    controls.append(None)
                    continue
                n = c["param"]
                if n in ("Wheel 1", "Wheel 2", "Wheel 3"):
                    kind, bi = "wheel", n != "Wheel 2"
                    lb, hp = NEW_TEXT[n]
                    params = [params_by_name[n]]
                elif n == "Ribbon":
                    kind, bi = "ribbon", False
                    lb, hp = NEW_TEXT[n]
                    params = [params_by_name["Ribbon X"], params_by_name["Ribbon Z"]]
                else:
                    kind, bi = control_kind(c, base, params_by_name)
                    lb, hp = T.label_help(sub, n)
                    params = [params_by_name[n]]
                choices = params[0].get("choices") if params[0]["kind"] in ("choice", "bool") else None
                caps = None
                if kind == "seg":
                    caps = seg_captions(choices)
                    if caps is None:
                        kind = "menu"
                vis = None
                if "visibleWhen" in c:
                    mp = params_by_name[c["visibleWhen"]["param"]]
                    vis = (mp, mp["choices"].index(c["visibleWhen"]["choice"]))
                controls.append({"kind": kind, "bi": bi, "params": params, "label": lb, "help": hp, "captions": caps,
                                 "choices": choices, "vis": vis, "name": n,
                                 "range": range_text(n, base, choices) if n != "Ribbon" else "X 0 to 127, Z 0 to 127"})
            assert len(controls) == 16, (sub, len(controls))
            pages.append({"key": key, "name": sub, "subs": subs, "controls": controls})
    return pages


# ---- tabs --------------------------------------------------------------------------------------
def text_width(text, px, bold=False):
    return len(text) * px * (0.6 if bold else 0.55)


def wrap(text, chars):
    words, lines, cur = text.split(), [], ""
    for w in words:
        if cur and len(cur) + 1 + len(w) > chars:
            lines.append(cur)
            cur = w
        else:
            cur = (cur + " " + w).strip()
    if cur:
        lines.append(cur)
    return lines


def slot_def_name(c):
    k = c["kind"]
    if k in ("knob", "fader", "wheel"):
        return {"knob": "pkKnob_", "fader": "pkFader_", "wheel": "pkWheel_"}[k] + ("bi" if c["bi"] else "uni")
    if k == "seg":
        return "pkSeg%d" % len(c["choices"])
    return {"toggle": "pkToggle", "menu": "pkMenu", "bar": "pkBar", "ribbon": "pkRibbon"}[k]


# the HELP switch and the selected control are plugin parameters (Help, Help Item: None, 1-16): on the
# device a page-local "Local/..." handle did not switch, as text bound to a missing handle did not draw
HELP_ON = HSEL = HELP = None   # set by build() from params.json


def tab_component(page):
    kids = []
    # header: key > page, the key's pages, HELP
    x = 16
    kids.append(E("key", "Label", label("Text", 30, C_ACCENT, "Bold", text=page["key"]), rect(x, 2, text_width(page["key"], 30, True) + 8, 48)))
    x += text_width(page["key"], 30, True) + 14
    kids.append(E("sep", "Label", label("Text", 26, C_MUTED, "Regular", text=">"), rect(x, 2, 20, 48)))
    x += 26
    kids.append(E("page", "Label", label("Text", 30, C_SILK, "SemiBold", text=page["name"]), rect(x, 2, text_width(page["name"], 30) + 8, 48)))
    right = 1264 - 150
    kids.append(E("help", "pkHelp", obj(("version", 1), ("handleName", "Data")), rect(right, 4, 150, 44), focus="Yes", remap=[("Data", HELP)]))
    if len(page["subs"]) > 1:
        x = right - 14
        for s in reversed(page["subs"]):
            w = text_width(s, 24) + 16
            x -= w
            cur = s == page["name"]
            kids.append(E("sub " + s, "Label", label("Text", 24, C_ACCENT if cur else C_DIM, "SemiBold", "horizontallyCentred verticallyCentred", text=s), rect(x, 4, w, 42)))
            if cur:
                kids.append(E("sub line", "Image", fill(C_ACCENT), rect(x + 6, 46, w - 12, 3)))
    kids.append(E("rule", "Image", fill(C_PLATE_HI), rect(16, HEADER_H - 1, 1248, 1)))
    # row plates
    for r, y in enumerate(ROW_Y):
        kids.append(E("plate %d" % r, "Image", fill(C_PLATE), rect(PLATE_X, y, PLATE_W, ROW_H)))
        kids.append(E("plate hi %d" % r, "Image", fill(C_PLATE_HI), rect(PLATE_X, y, PLATE_W, 1)))
    # controls
    for i, c in enumerate(page["controls"]):
        if c is None:
            continue
        r, col = divmod(i, 4)
        sx, sy = SLOT_X[col], ROW_Y[r]
        inv = ["IndexedEnabling/%d/%d/%s" % (c["vis"][1], len(c["vis"][0]["choices"]), "Parameter %d" % c["vis"][0]["index"])] if c["vis"] else None
        if c["kind"] == "ribbon":
            remap = [("Data", "Parameter %d" % c["params"][0]["index"]), ("X", "Parameter %d" % c["params"][0]["index"]),
                     ("Z", "Parameter %d" % c["params"][1]["index"])]
        else:
            remap = [("Data", "Parameter %d" % c["params"][0]["index"])]
        # text first, the control (and its buttons) above it: text on top of a button can take its touches
        kids.append(E(c["name"] + " label", "Label", label("Text", 30, C_SILK, "SemiBold", text=c["label"], case="Upper Case"),
                      rect(sx + 14, sy + LABEL_Y, 272, LABEL_H), invalid="Hide", inv=inv))
        if c["kind"] == "seg":
            n = len(c["choices"])
            w = seg_width(n)
            for k, cap in enumerate(c["captions"]):
                bx = sx + 14 + k * (w + 6)
                kids.append(E("%s body %d" % (c["name"], k), "Image", fill("0", "segbody%d.png" % n), rect(bx, sy + CTRL_Y + 4, w, 72), invalid="Hide", inv=inv))
                kids.append(E("%s cap %d" % (c["name"], k), "Label", label("Text", 26, C_SILK, "SemiBold", "horizontallyCentred verticallyCentred", text=cap),
                              rect(bx, sy + CTRL_Y + 4 + 30, w, 40), invalid="Hide", inv=inv))
        kids.append(E(c["name"], slot_def_name(c), obj(("version", 1), ("handleName", "Data")), rect(sx, sy, SLOT_W, ROW_H),
                      focus="Yes", invalid="Hide", remap=remap, inv=inv))
    # help: tap targets, then the two panel frames, then each control's text
    for i, c in enumerate(page["controls"]):
        if c is None:
            continue
        r, col = divmod(i, 4)
        kids.append(E("target %d" % i, "pkTarget%d" % (i + 1), obj(("version", 1), ("handleName", "Data")),
                      rect(SLOT_X[col] + 3, ROW_Y[r] + 3, 294, 128), focus="Yes", invalid="Hide", remap=[("Data", HSEL)], inv=[HELP_ON]))
    for top, lo_k, hi_k in ((ROW_Y[2], 1, 8), (ROW_Y[0], 9, 16)):
        inv = [HELP_ON, "RangedEnabling/%d/%d/17/%s" % (lo_k, hi_k, HSEL)]
        kids.append(E("panel edge %d" % top, "Image", fill(C_ACCENT), rect(16, top, 1248, 276), invalid="Hide", inv=inv))
        kids.append(E("panel %d" % top, "Image", fill(C_PANEL), rect(18, top + 2, 1244, 272), invalid="Hide", inv=inv))
        kids.append(E("panel hint %d" % top, "Label", label("Text", 22, C_DIM, "Regular", "right verticallyCentred",
                      text="Tap another control, or close this to reach the ones underneath"), rect(500, top + 14, 560, 46), invalid="Hide", inv=inv))
        kids.append(E("close %d" % top, "pkClose", obj(("version", 1), ("handleName", "Data")), rect(1090, top + 14, 150, 46),
                      focus="Yes", invalid="Hide", remap=[("Data", HSEL)], inv=inv))
    for i, c in enumerate(page["controls"]):
        if c is None:
            continue
        top = ROW_Y[2] if i < 8 else ROW_Y[0]
        inv = [HELP_ON, "IndexedEnabling/%d/17/%s" % (i + 1, HSEL)]
        kids.append(E("help title %d" % i, "Label", label("Text", 30, C_ACCENT, "Bold", text=c["label"]), rect(42, top + 14, 520, 46), invalid="Hide", inv=inv))
        lines = wrap(c["help"], 60) if c["help"] else ["Description to come."]
        for k, line in enumerate(lines[:3]):
            kids.append(E("help line %d %d" % (i, k), "Label", label("Text", 36, C_SILK if c["help"] else C_MUTED, "Regular", text=line),
                          rect(42, top + 64 + 55 * k, 1196, 55), invalid="Hide", inv=inv))
        pname = " / ".join(p["name"] for p in c["params"])
        kids.append(E("help meta %d" % i, "Label", label("Text", 22, C_DIM, "Regular", text="Parameter  %s      Range  %s" % (pname, c["range"])),
                      rect(42, top + 232, 1196, 36), invalid="Hide", inv=inv))
    return G.component_definition([], kids, C_BG)


def qlink_rects():
    return [rect(PLATE_X - 2, y - 3, PLATE_W + 4, ROW_H + 6) for y in ROW_Y]


def build(params_path, out):
    params = json.loads(Path(params_path).read_text(encoding="utf-8"))["params"]
    by_name = {}
    for p in params:
        by_name.setdefault(p["name"], p)
    global HELP_ON, HSEL, HELP
    HELP = "Parameter %d" % by_name["Help"]["index"]
    HSEL = "Parameter %d" % by_name["Help Item"]["index"]
    assert len(by_name["Help Item"]["choices"]) == 17, by_name["Help Item"]
    HELP_ON = "IndexedEnabling/1/2/%s" % HELP
    base = load_base_pages()
    pages = build_pages(base, by_name)
    out.mkdir(parents=True, exist_ok=True)
    for f in out.glob("*.png"):
        f.unlink()
    imgs = render_images(out)
    defs = slot_defs(imgs)
    defs["knob overlay"] = G.overlay_component("KnobOverlay", G.knob_overlay_data(False), C_BG)
    defs["knob overlay bipolar"] = G.overlay_component("KnobOverlay", G.knob_overlay_data(True), C_BG)
    defs["menu overlay"] = G.overlay_component("MenuOverlay", G.menu_overlay_data(), C_BG)

    referenced = {}
    for pg in pages:
        for c in pg["controls"]:
            if c is None:
                continue
            for p in c["params"]:
                referenced[p["index"]] = p
            if c["vis"]:
                referenced[c["vis"][0]["index"]] = c["vis"][0]
    for n in ("Help", "Help Item"):
        referenced[by_name[n]["index"]] = by_name[n]
    repl = [obj(("key", "Parameter %d" % i), ("value", list(p["choices"] if p["kind"] == "choice" else (p.get("choices") or ["Off", "On"]))))
            for i, p in sorted(referenced.items()) if p["kind"] in ("choice", "bool")]

    tabs, qmaps, program = [], [], None
    for pg in pages:
        ki = [k for k, _ in KEYS].index(pg["key"])
        si = pg["subs"].index(pg["name"])
        tabs.append(obj(("version", 1), ("tabName", pg["name"]), ("fnKeyIndex", ki), ("fnKeySubIndex", si),
                        ("componentDefinition", tab_component(pg)), ("qlinkBoundsData", qlink_rects())))
        assigned = {}
        for i, c in enumerate(pg["controls"]):
            if c is not None:
                r, col = divmod(i, 4)
                assigned[G.slot_qlink(r, col)] = c["params"][0]["index"]
        qmap = Obj(("Q-Link %d" % q, assigned.get(q, -1)) for q in range(1, 17))
        qmaps.append(obj(("Tab", ki + 1), ("SubTab", si + 1), ("Bank Direction", "RowTopDown"), ("Q-Links", qmap)))
        if pg["name"] == "PERF":
            program = Obj(("Q-Link %d" % q, assigned.get(q, -1)) for q in range(1, 17))

    tui = obj(("pageData", obj(
        ("version", 1),
        ("componentDefinitions", obj(("version", 2), ("importFiles", []),
                                     ("localComponentDefinitions", [obj(("key", k), ("value", v)) for k, v in defs.items()]))),
        ("replacementStrings", repl),
        ("info", obj(("version", 1), ("type", "CompleteDescription"))),
        ("tabs", tabs))))
    qlinks = obj(("version", 4), ("info", obj(("version", 1), ("type", "CompleteDescription"))),
                 ("Screen Mode Q-Links", obj(("version", 4), ("map", qmaps))), ("Program Mode Q-Links", program))
    (out / "TUI.json").write_text(dump_compact(tui), encoding="utf-8", newline="\n")
    (out / "Q-Links.json").write_text(G.dump_json(qlinks) + "\n", encoding="utf-8", newline="\n")
    n_ctl = sum(1 for pg in pages for c in pg["controls"] if c)
    print("wrote %s: %d pages under %d keys, %d controls, %d images, TUI.json %d KB" % (
        out, len(pages), len(KEYS), n_ctl, len(imgs), (out / "TUI.json").stat().st_size // 1024))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("params", nargs="?", default=str(REPO / "out" / "mpc" / "Prophecy" / "build" / "params.json"))
    ap.add_argument("-o", "--out", default=str(REPO / "plugins" / "Prophecy" / "skins"))
    a = ap.parse_args()
    build(a.params, Path(a.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
