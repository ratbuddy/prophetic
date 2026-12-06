"""Write the Intech EN16 profiles for Prophetic (docs/EN16.md) as Grid Editor config files.

    py tools/en16_profiles.py [out_dir]        (default docs/en16)

Grid Editor lists every .json in Documents/grid-userdata/configs as a local profile; load one onto a module page.

  Prophetic EN16.json            module page 1 (--page 0): encoders send CC 102-117 on channel 1, relative
                                 (64 +- steps); pushing encoder 1-8 sends CC 118 = a page (the same push again: the
                                 key's next page); every key push and the first detent after a page load
                                 send CC 119 = 1 first (CC Mode Rel 64).
                                 LEDs: top two rows amber, bottom two blue, brighter while turning; the key last
                                 pushed white
  Prophetic EN16 MIDI Learn.json module page 2 (--page 1): CC 102-117 on channel 2, relative, for MIDI Learn;
                                 LEDs green, brighter while turning
  Both: the side (utility) button switches between page 1 and page 2.
  tools/grid_upload.py writes one to a page over USB, without Grid Editor.

Lua uses the firmware's short names (grid-fw common/src/c/grid_protocol.h): ind element_index, est encoder_state
(64 + the steps of this turn, in every encoder mode), bst button_state, gms midi_send, gpc page_current, gpl
page_load, gtt/gtp timer_start/stop, glc/glp led_color/led_value, glag led_address_get; emo/ev0/emi/ema/ese the encoder mode, velocity, min, max, sensitivity. Event numbers: 0 init,
2 encoder, 3 button, 4 utility, 6 timer. The system element is 255.
"""
import json
import sys
import uuid
from pathlib import Path

# pages per key, PLAY to FX (CC 118 values in docs/EN16.md; 26 pages = kPageCount)
PAGES_PER_KEY = [3, 4, 2, 2, 2, 2, 8, 3]
assert sum(PAGES_PER_KEY) == 26

# relative (binary offset) with Grid's acceleration (encoder velocity; grid-fw grid_ui_encoder.c:
# steps = 1 + (625 - ms^2) / 75 * velocity / 100, ms the time since the last detent, 1-25), and an accelerated step
# (more than 1) times BOOST: detents more than 25 ms apart stay one step each (fine control), a twist of the fingers
# (about 11 detents 10-20 ms apart) gives 6-16 a detent, the whole of 0-127 or so. Prophetic takes any 64 +- n.
# Velocity 0 and no boost: 127 detents (5 turns) for 0-127; Grid's default 50: 3-4 twists (tried 2026-12-05)
VELOCITY, BOOST = 100, 2
ENC_MODE = f"--[[@sec]]self:emo(1)self:ev0({VELOCITY})self:emi(0)self:ema(127)self:ese(100)"
UTILITY = "--[[@cb]]if gpc()==0 then gpl(1) else gpl(0) end"   # page 1 <-> page 2

# LEDs (grid-fw simplecolor.lua): layer 2 (encoder) a colour per row at REST brightness, FLASH for FLASH_MS after
# each detent (the element's timer brings it back); layer 1 (button) white on the key last pushed. A one-colour
# glc() gives min 1/20, mid 1/2, max the colour; glp() is the brightness 0-255 along that curve.
REST, FLASH, FLASH_MS, KEY_LIT = 12, 200, 150, 110
KEY_COLOUR, CTL_COLOUR, LEARN_COLOUR = (255, 120, 0), (0, 100, 255), (0, 255, 60)

NP = "{" + ",".join(str(n) for n in PAGES_PER_KEY) + "}"
KEY_PUSH = (
    "--[[@cb]]if self:bst()>0 and self:ind()<8 then "
    f"Np=Np or {NP} Sub=Sub or {{1,1,1,1,1,1,1,1}} Key=Key or 0 "
    "local k=self:ind()+1 "
    "if k==Key then Sub[k]=Sub[k]%Np[k]+1 else Key=k end "
    "local p=Sub[k]-1 for i=1,k-1 do p=p+Np[i] end "
    "gms(0,176,119,1) gms(0,176,118,p) "
    f"for i=0,7 do glp(glag(i,0),1,0) end self:glp(1,{KEY_LIT}) end"
)
# CC 119 = 1: Prophetic's CC Mode Rel 64 (it starts at Absolute in a new project), with every key push and before
# the first detent after a page load (the encoders' init events clear Rel; the system element's init event sends
# no MIDI on a page change, tried on firmware 1.5.6)


def profile(name, description, channel, buttons):
    rel = "if not Rel then Rel=1 gms(0,176,119,1) end " if buttons else ""
    # a page load runs every encoder's turn script once with no movement (grid-fw grid_ui_encoder.h post_init_cb:
    # init, button, encoder); est() is 64 then, so the guard keeps a load from sending MIDI or flashing
    turn = (f"--[[@cb]]if self:est()~=64 then {rel}local d=self:est()-64 "
            f"if d>1 or d<-1 then d=math.max(-63,math.min(63,d*{BOOST})) end "
            f"gms({channel},176,102+self:ind(),64+d) self:glp(2,{FLASH}) gtt(self:ind(),{FLASH_MS}) end")
    rest = f"--[[@cb]]gtp(self:ind()) self:glp(2,{REST})"

    def init(i):
        r, g, b = (KEY_COLOUR if i < 8 else CTL_COLOUR) if buttons else LEARN_COLOUR
        leds = f"self:glc(2,{{{{{r},{g},{b},1}}}}) self:glp(2,{REST}) self:glc(1,{{{{255,255,255,1}}}}) "
        lit = f"(Key==self:ind()+1) and {KEY_LIT} or 0" if buttons and i < 8 else "0"
        return f"{ENC_MODE}--[[@cb]]{leds}self:glp(1,{lit}){' Rel=nil' if buttons else ''}"

    configs = [
        {
            "controlElementNumber": i,
            "events": [
                {"event": 0, "config": init(i)},
                {"event": 2, "config": turn},
                {"event": 3, "config": KEY_PUSH if buttons else "--[[@cb]]--[[no push]]"},
                {"event": 6, "config": rest},
            ],
        }
        for i in range(16)
    ]
    configs.append(
        {
            "controlElementNumber": 255,
            "events": [
                {"event": 0, "config": "--[[@cb]]--[[page init]]"},
                {"event": 4, "config": UTILITY},
                {"event": 6, "config": "--[[@cb]]--[[no timer]]"},
            ],
        }
    )
    for c in configs:
        for e in c["events"]:
            assert len(e["config"]) < 909, (name, c["controlElementNumber"], e["event"])
    return {
        "id": str(uuid.uuid5(uuid.NAMESPACE_URL, "prophetic/en16/" + name)),
        "modifiedAt": "2026-12-05T00:00:00.000Z",
        "name": name,
        "description": description,
        "type": "EN16",
        "version": {"major": "1", "minor": "6", "patch": "2"},
        "configType": "profile",
        "configs": configs,
    }


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else Path(__file__).resolve().parent.parent / "docs" / "en16")
    out.mkdir(parents=True, exist_ok=True)
    for p in (
        profile(
            "Prophetic EN16",
            "Prophetic: turn CC 102-117 ch 1 relative, push 1-8 CC 118 pages; side button: MIDI Learn page",
            0,
            True,
        ),
        profile(
            "Prophetic EN16 MIDI Learn",
            "16 relative encoders, CC 102-117 ch 2, for the MPC's MIDI Learn; side button: Prophetic page",
            1,
            False,
        ),
    ):
        f = out / (p["name"] + ".json")
        f.write_text(json.dumps(p, indent=4) + "\n", encoding="utf-8", newline="\n")
        print("wrote", f)


if __name__ == "__main__":
    main()
