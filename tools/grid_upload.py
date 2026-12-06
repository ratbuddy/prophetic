"""Write a Grid Editor profile (.json, e.g. docs/en16/*.json) to one page of an Intech Grid module over USB,
store it, and read every event back. No Grid Editor needed (Windows; see grid_serial.py).

    py tools/grid_upload.py COM4 "docs/en16/Prophetic EN16.json" --page 1 [--backup out/en16_backup.json]
    py tools/grid_upload.py COM4 --dump --page 1          (print a page's events)

--page counts from 0 (the page the module starts on); the module's side button steps through pages 0-3.
The firmware takes config writes only on its active page and allows no page change until the page is stored
(grid-fw grid_decode.c), and only an editor heartbeat unlocks page changes again: the tool switches to --page, writes, stores (PAGESTORE), verifies (CONFIG FETCH), then
switches back to the page the module was on. On a refused write it discards the page's changes (PAGEDISCARD).
"""
import argparse
import json
import sys
import time

import grid_serial as g

HEARTBEAT, CONFIG, PAGEACTIVE, PAGESTORE, PAGEDISCARD = 0x010, 0x060, 0x030, 0x061, 0x063
EXECUTE, FETCH = 0xE, 0xF


def hello(port):
    """(sx, sy, active page, heartbeat params) of the module on this port"""
    pos = page = hb = None
    for pk in port.packets(1.5):
        for name, instr, prm in pk["classes"]:
            if name == "HEARTBEAT" and hb is None:
                hb, pos = prm, (pk["sx"], pk["sy"])
            if name == "PAGEACTIVE" and instr == "REPORT":
                page = int(prm[:2], 16)
        if pos is not None and page is not None:
            break
    if pos is None:
        sys.exit("no Grid heartbeat on this port")
    return pos[0], pos[1], page, hb


def wait(port, seconds, match):
    for pk in port.packets(seconds):
        for name, instr, prm in pk["classes"]:
            r = match(name, instr, prm)
            if r is not None:
                return r
    return None


def unlock_pages(port):
    """an editor heartbeat (TYPE 255): the firmware allows page changes again; a config write had locked them
    (grid_decode.c: page_change_enabled = type == 255), and only this or a power cycle unlocks them"""
    port.write(g.packet(None, None, [(HEARTBEAT, EXECUTE, b"ffff" + b"%02x%02x%02x" % g.PROTOCOL_VERSION + b"0000")]))
    time.sleep(0.3)


def set_page(port, page):
    unlock_pages(port)
    port.write(g.packet(None, None, [(PAGEACTIVE, EXECUTE, f"{page:02x}".encode())]))
    return wait(port, 3.0, lambda n, i, p: True if n == "PAGEACTIVE" and int(p[:2], 16) == page else None)


def fetch(port, sx, sy, page, el, ev):
    port.write(g.packet(sx, sy, [(CONFIG, FETCH, g.config_params(page, el, ev))]))

    def m(n, i, p):
        if n == "CONFIG" and i == "REPORT" and (int(p[6:8], 16), int(p[8:10], 16), int(p[10:12], 16)) == (page, el, ev):
            return p[16:16 + int(p[12:16], 16)].decode("ascii", "replace")
        return None
    return wait(port, 1.0, m)


def write_event(port, sx, sy, page, el, ev, action):
    pkt = g.packet(sx, sy, [(CONFIG, EXECUTE, g.config_params(page, el, ev, action))])
    pid = g._id[0]
    port.write(pkt)

    def m(n, i, p):
        if n == "CONFIG" and i in ("ACK", "NACK") and int(p[:2], 16) == pid:
            return i
        return None
    return wait(port, 1.0, m)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port")
    ap.add_argument("profile", nargs="?")
    ap.add_argument("--page", type=int, required=True)
    ap.add_argument("--dump", action="store_true")
    args = ap.parse_args()

    port = g.Port(args.port)
    sx, sy, start_page, hb = hello(port)
    print(f"module at {sx},{sy}, hwcfg {int(hb[2:4], 16)}, firmware {int(hb[4:6], 16)}.{int(hb[6:8], 16)}."
          f"{int(hb[8:10], 16)}, on page {start_page}")

    if args.dump:
        # CONFIG FETCH reads the active page only (another page reads back empty), so switch to it first
        if start_page != args.page and not set_page(port, args.page):
            sys.exit(f"the module did not switch to page {args.page}")
        time.sleep(1.5)   # the page load
        for el in list(range(16)) + [255]:
            for ev in ([0, 4, 6] if el == 255 else [0, 2, 3, 6]):
                print(el, ev, fetch(port, sx, sy, args.page, el, ev))
        if start_page is not None and start_page != args.page:
            set_page(port, start_page)
        return

    prof = json.load(open(args.profile, encoding="utf-8"))
    events = [(c["controlElementNumber"], int(e["event"]), e["config"]) for c in prof["configs"] for e in c["events"]]
    # the system element last: its events run as they are written
    events.sort(key=lambda t: (t[0] == 255, t[0], t[1]))

    if start_page != args.page and not set_page(port, args.page):
        sys.exit(f"the module did not switch to page {args.page}")
    for el, ev, action in events:
        r = write_event(port, sx, sy, args.page, el, ev, action) or write_event(port, sx, sy, args.page, el, ev, action)
        if r != "ACK":
            port.write(g.packet(None, None, [(PAGEDISCARD, EXECUTE, b"")]))
            sys.exit(f"element {el} event {ev}: {r or 'no answer'}; page changes discarded")
    print(f"wrote {len(events)} events to page {args.page}; storing")
    port.write(g.packet(None, None, [(PAGESTORE, EXECUTE, b"")]))
    if wait(port, 8.0, lambda n, i, p: i if n == "PAGESTORE" and i in ("ACK", "NACK") else None) != "ACK":
        sys.exit("the module did not confirm the store")
    time.sleep(0.5)
    bad = [(el, ev) for el, ev, action in events if fetch(port, sx, sy, args.page, el, ev) != action]
    print("stored; read back:", "all match" if not bad else f"differs at {bad}")
    unlock_pages(port)   # or the side button cannot change pages until the module is replugged
    if start_page is not None and start_page != args.page:
        print("back on page", start_page) if set_page(port, start_page) else print("still on page", args.page)
    port.close()
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
