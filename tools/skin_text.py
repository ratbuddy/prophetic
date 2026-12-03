"""Skin labels and help text for the Prophetic skin (tools/gen_prophecy_skin.py): this project's own
wording, written from the Prophecy Parameter Guide's meanings (no firmware text). Labels are at most 15
characters (they fit a 272 px slot at 30 px capitals); where the page header already names the
section, the label leaves it out. Help text: None where the meaning is not yet certain.
"""
import re

EG = {
    "Start": ("START LEVEL", "Level the envelope starts from when a note begins."),
    "Atk Time": ("ATTACK TIME", "Time to rise from the start level to the attack level."),
    "Atk Level": ("ATTACK LEVEL", "Level reached at the end of the attack."),
    "Dcy Time": ("DECAY TIME", "Time to move from the attack level to the break level."),
    "Break Pt": ("BREAK LEVEL", "Level where the decay ends and the slope begins."),
    "Slp Time": ("SLOPE TIME", "Time to move from the break level to the sustain level."),
    "Sus Level": ("SUSTAIN LEVEL", "Level held for as long as the key stays down."),
    "Rel Time": ("RELEASE TIME", "Time to reach the release level after the key is let go."),
    "Rel Level": ("RELEASE LEVEL", "Level the envelope ends at once released."),
    "KT Atk": ("ATTACK KEY TRK", "Makes the attack time shorter or longer as you play higher up the keyboard."),
    "KT Dcy": ("DECAY KEY TRK", "Makes the decay time shorter or longer as you play higher up the keyboard."),
    "KT Slope": ("SLOPE KEY TRK", "Makes the slope time shorter or longer as you play higher up the keyboard."),
    "KT Rel": ("RELEASE KEY TRK", "Makes the release time shorter or longer as you play higher up the keyboard."),
    "Vel Level": ("LEVEL VEL", "How much key velocity scales the envelope's levels."),
    "Vel Atk": ("ATTACK VEL", "How much key velocity shortens or lengthens the attack."),
    "Vel Dcy": ("DECAY VEL", "How much key velocity shortens or lengthens the decay."),
    "Vel Slope": ("SLOPE VEL", "How much key velocity shortens or lengthens the slope."),
    "Vel Rel": ("RELEASE VEL", "How much key velocity shortens or lengthens the release."),
    "KT Lvl": ("LEVEL KEY TRK", "Makes the pitch envelope deeper or shallower as you play higher up the keyboard."),
    "KT Time": ("TIME KEY TRK", "Makes the pitch envelope faster or slower as you play higher up the keyboard."),
    "Vel Lvl": ("LEVEL VEL", "How much key velocity scales the depth of the pitch envelope."),
    "Vel Tim": ("TIME VEL", "How much key velocity speeds up or slows down the pitch envelope."),
}
LFO = {
    "Wave": ("WAVEFORM", "LFO waveform, with the phase it starts from in degrees."),
    "Freq": ("FREQUENCY", "LFO speed."),
    "Mode": ("MODE", None),
    "KeySync": ("KEY SYNC", "On: the LFO restarts with every new note."),
    "FrqKT": ("FREQ KEY TRK", "Makes the LFO faster or slower as you play higher up the keyboard."),
    "FrqCC1": ("FREQ CC#1", "How much MIDI CC#1 speeds the LFO up or slows it down."),
    "FrqSrc": ("FREQ MOD SRC", "A source that changes the LFO speed. Its amount is FREQ MOD INT."),
    "FrqInt": ("FREQ MOD INT", "How much FREQ MOD SRC changes the LFO speed."),
    "Offset": ("OFFSET", "Shifts the LFO wave up or down so it swings more one way than the other."),
    "AmpSrc": ("AMP MOD SRC", "A source that changes the LFO depth. Its amount is AMP MOD INT."),
    "AmpInt": ("AMP MOD INT", "How much AMP MOD SRC changes the LFO depth."),
    "Delay": ("DELAY", "How long after a note begins the LFO starts."),
    "FadeIn": ("FADE IN", "How gradually the LFO comes in after the delay."),
}
FILTER = {
    "Type": ("TYPE", "Thru (no filtering), low-pass, high-pass, band-pass or band-reject."),
    "Cutoff": ("CUTOFF", "Cutoff frequency: where the filter starts to act."),
    "Reso": ("RESONANCE", "Emphasis around the cutoff frequency. High settings ring."),
    "InTrim": ("INPUT TRIM", "Level going into the filter."),
    "EG": ("MOD EG", "The envelope that moves the cutoff."),
    "EG Int": ("MOD EG INT", "How far, and in which direction, that envelope moves the cutoff."),
    "LFO": ("MOD LFO", "The LFO that moves the cutoff."),
    "LFO Int": ("MOD LFO INT", "How much that LFO moves the cutoff."),
    "ModSrc": ("MOD SOURCE", "A further source that moves the cutoff. Its amount is MOD INT."),
    "ModInt": ("MOD INT", "How much MOD SOURCE moves the cutoff."),
    "ResoSrc": ("RESO MOD SRC", "A source that changes the resonance."),
    "ResoInt": ("RESO MOD INT", "How much RESO MOD SRC changes the resonance."),
    "KT LoKey": ("KEY TRK LO KEY", "Below this key, the low key-tracking amount applies."),
    "KT HiKey": ("KEY TRK HI KEY", "Above this key, the high key-tracking amount applies."),
    "KT LoInt": ("KEY TRK LO INT", "How much the cutoff follows the notes you play below the low key."),
    "KT HiInt": ("KEY TRK HI INT", "How much the cutoff follows the notes you play above the high key."),
}
AMP = {
    "Level": ("LEVEL", "Output level of amplifier {n}."),
    "EG": ("EG", "The envelope that shapes amplifier {n}'s level."),
    "EG Int": ("EG INT", "How strongly that envelope shapes amplifier {n}'s level."),
    "ModSrc": ("MOD SRC", "A source that changes amplifier {n}'s level."),
    "ModInt": ("MOD INT", "How much MOD SRC changes amplifier {n}'s level."),
    "KT LoInt": ("KT LO INT", "Level change for notes below the key-tracking low key."),
    "KT HiInt": ("KT HI INT", "Level change for notes above the key-tracking high key."),
}
OSC = {
    "Octave": ("OCTAVE", "Octave of oscillator {n}, from 32' (lowest) to 4' (highest)."),
    "Semi": ("SEMITONE", "Tunes oscillator {n} up or down in semitones."),
    "Fine": ("FINE", "Fine tuning of oscillator {n} in cents."),
    "FreqOfs": ("FREQ OFS", "Shifts oscillator {n} by a fixed number of Hz, so it beats at the same rate on every note."),
    "P.LFO": ("PITCH LFO", "The LFO used for vibrato on oscillator {n}."),
    "P.LFOInt": ("P.LFO INT", "Vibrato depth on oscillator {n}."),
    "P.ModSrc": ("P.MOD SRC", "A source that bends oscillator {n}'s pitch."),
    "P.ModInt": ("P.MOD INT", "How far P.MOD SRC bends oscillator {n}'s pitch."),
    "SlpLoKey": ("LO KEY", "Below this key, the low pitch slope applies."),
    "SlpHiKey": ("HI KEY", "Above this key, the high pitch slope applies."),
    "LoSlope": ("LO SLOPE", "Pitch tracking below the low key: +1.00 follows the keyboard, 0 keeps one pitch."),
    "HiSlope": ("HI SLOPE", "Pitch tracking above the high key: +1.00 follows the keyboard, 0 keeps one pitch."),
    "P.LFO AT": ("P.LFO AT", "How much aftertouch adds vibrato to oscillator {n}."),
    "P.LFOCC1": ("P.LFO CC#1", "How much MIDI CC#1 adds vibrato to oscillator {n}."),
}
WS = {
    "InGain": ("INPUT GAIN", "Level into wave shaper {n}."),
    "InOffs": ("IN OFFSET", "Offset added before shaping, so the shaping becomes uneven."),
    "Table": ("TABLE", "Shaping curve: Clip or Reso."),
    "Shape": ("SHAPE", "Amount of shaping."),
    "Fdback": ("FEEDBACK", "Feedback around wave shaper {n}."),
    "XLoop": ("CROSS LOOP", "Signal fed in from the other wave shaper."),
    "OutGain": ("OUTPUT GAIN", "Level out of wave shaper {n}."),
    "Thru": ("THRU GAIN", "Unshaped signal mixed back in."),
}
MODEL = {  # oscillator-model pages: labels only, help to be written
    "Wave": "WAVE", "Edge": "EDGE", "WaveLvl": "WAVE LEVEL", "RampLvl": "RAMP LEVEL", "WaveForm": "WAVEFORM",
    "WF LFO": "FORM LFO", "WF LFOInt": "FORM LFO INT", "WF Int": "FORM MOD INT",
    "Noise": "NOISE", "InWave": "INPUT WAVE", "InWvLvl": "IN WAVE LVL", "InGain": "INPUT GAIN", "Feedback": "FEEDBACK",
    "FB EG": "FDBK EG", "FB EGInt": "FDBK EG INT", "LoopLPF": "LOOP LPF",
    "Type": "TYPE", "Input": "INPUT", "RingCar": "RING CARRIER", "XCar": "XMOD CARRIER", "XDepth": "XMOD DEPTH",
    "XDepEGInt": "XMOD EG INT", "SyncWave": "SYNC WAVE", "SyncShape": "SYNC SHAPE",
    "CarWave": "CARRIER WAVE", "CarLvl": "CARRIER LEVEL", "CarEGInt": "CARRIER EG INT", "CarInt": "CARRIER MOD INT",
    "TblShape": "TABLE SHAPE", "TblLFOInt": "TABLE LFO INT", "TblInt": "TABLE MOD INT", "FB Gain": "FEEDBACK GAIN",
    "ModSemi": "MOD SEMITONE", "ModFine": "MOD FINE", "ModPchKT": "MOD PITCH KT", "ModPInt": "MOD PITCH INT",
    "ModWave": "MOD WAVE", "ModLvl": "MOD LEVEL", "ModEGInt": "MOD EG INT", "ModLInt": "MOD LEVEL INT",
    "Instr": "INSTRUMENT", "BendCtl": "BEND CTRL", "BendInt": "BEND INT", "BendDir": "BEND DIR",
    "PrsEG": "PRESSURE EG", "PrsEGInt": "PRESS EG INT", "PrsLFO": "PRESSURE LFO", "PrsLFOInt": "PRESS LFO INT",
    "PrsSrc": "PRESS MOD SRC", "PrsInt": "PRESS MOD INT", "Lip": "LIP", "LipInt": "LIP MOD INT", "Bell": "BELL TYPE",
    "BellTone": "BELL TONE", "BellReso": "BELL RESONANCE", "PrsEGSrc": "PRESS EG SRC", "PrsEGMod": "PRESS EG MOD",
    "ReedSrc": "REED MOD SRC", "ReedInt": "REED MOD INT",
    "AtkLvl": "ATTACK LEVEL", "AtkLvlVel": "ATK LEVEL VEL", "AtkNoise": "ATTACK NOISE", "AtkNzVel": "ATK NOISE VEL",
    "NzFilter": "NOISE FILTER", "NzCutoff": "NOISE CUTOFF", "NzReso": "NOISE RESO", "AtkEdge": "ATTACK EDGE",
    "StrPos": "STRING POS", "StrPosVel": "STR POS VEL", "StrLoss": "STRING LOSS", "StrLossKT": "STR LOSS KT",
    "Inharm": "INHARMONIC", "InharmKT": "INHARM KT", "Decay": "DECAY", "Release": "RELEASE",
}
SRC_OF = "A source that changes {what}."
INT_OF = "How much that source changes {what}."
EXPLICIT = {
    # PLAY > PERF
    "Volume": ("VOLUME", "Master volume. It stays where you set it when you change programs."),
    "Transpose": ("TRANSPOSE", "Shifts every note you play up or down in semitones (12 is an octave). Not part of a program: it stays when you change programs."),
    "Transp Pos": ("TRANSPOSE POS", "Post-KBD: Transpose moves the notes Prophetic receives, before the arpeggiator. Pre-TG: it moves the sound engine instead. Both sound the same for single notes."),
    "Morph": ("MORPH", "Slides each knob from your sound (0%) to Morph To's (100%). Filter, amp and effect switches blend too; oscillator and LFO ones flip at 50% (all of them with Voices 5-8)."),
    "Morph To": ("MORPH TO", "What Morph blends toward: Capture 1-4 (sounds you kept with Capture; '-' when empty), then every program."),
    "Save": ("SAVE", "Writes the sound you play to Content/User/Prophetic_NNN.syx. From the next plugin load it is a user program and a Morph To target."),
    "Capture": ("CAPTURE", "Keeps the sound you play (program and edits) in the capture slot Morph To shows (or Capture 1), with the project. Then edit and Morph back to it."),
    "Voices": ("VOICES", "How many notes can play at once. Each voice is a whole Prophecy engine, so more voices use more CPU."),
    "Porta SW": ("PORTAMENTO", "Portamento (glide between notes) on or off."),
    "OSC Set": ("OSC SET", "The pair of oscillator models in slots 1 and 2."),
    "Out Level": ("OUTPUT LEVEL", "The program's output level."),
    "Idle Sleep": ("IDLE SLEEP", "Stops the engine during silence to save CPU. It wakes on the next note."),
    # PLAY > DEFINE
    "PE Ed Set": ("EDIT PE SET", "The Performance Editor set (1-4) you are editing."),
    "PE Ed Knob": ("EDIT PE KNOB", "The Perf Knob of that set you are editing."),
    "PE Param": ("PE PARAMETER", "The parameter that knob moves in that set."),
    "PE Curve": ("PE CURVE", "How the knob sweeps between its two values: linear, exponential or logarithmic."),
    "PE Left": ("PE VALUE AT 0", "The value at knob position 0, as a percentage of the parameter's range."),
    "PE Right": ("PE VALUE AT 127", "The value at knob position 127, as a percentage of the parameter's range."),
    "Arp Type": ("ARP TYPE", "How the selected pattern plays: As Played, Fill, Running Up or Up&Down."),
    "Arp Oct Alt": ("ARP OCT ALT", "The order of the octaves when Arp Octave is more than 1: up, down, or up and down."),
    "Pat Ed Step": ("EDIT STEP", "The step of the selected pattern you are editing."),
    "Pat Tone": ("STEP TONE", "Which held note this step plays (1-12), or Loop."),
    "Pat Velocity": ("STEP VELOCITY", "Velocity of this step."),
    "Pat Gate": ("STEP GATE", "Length of this step's note, as a percentage of the step. Off makes it a rest."),
    "Pat Offset": ("STEP OFFSET", "Moves this step earlier or later, as a percentage of a step."),
    "MIDI In 1": ("MIDI IN 1", "Display only: the latest MIDI message received."),
    "MIDI In 2": ("MIDI IN 2", "Display only: the MIDI message before that."),
    "MIDI Log": ("MIDI LOG", "On: every MIDI message received is written to midi_log.txt in the plugin's Content folder."),
    # PLAY > MIDI: hardware controllers (docs/UI.md, "MIDI control of the pages")
    "Grid A Page": ("GRID A PAGE", "The page a controller's CC 102-117 turn, on the track's MIDI (its CC 118 picks it). Also MIDI Port messages on any channel but 2."),
    "Grid B Page": ("GRID B PAGE", "The page a second grid turns: CC 102-117 on channel 2 of Prophetic's own MIDI port (MIDI Port on). Its CC 118 picks it."),
    "CC Mode": ("CC MODE", "How CC 102-117 move controls. Absolute: 0-127 is the whole range. Rel 64: 65 up, 63 down. Rel 2s: 1 up, 127 down. CC 119 sets it (0, 1, 2)."),
    "MIDI Port": ("MIDI PORT", "Prophetic's own MIDI port on the MPC. In: takes the grids' CCs. In+Out: also sends the grids' values back (CC 102-117, channels 1 and 2)."),
    "MIDI In 3": ("MIDI IN 3", "Display only: the MIDI message before MIDI In 2."),
    "Follow Page": ("FOLLOW PAGE", "The page PLAY > FOLLOW shows: the page of the last control turned on a controller. Pick one here to show it there."),
    # PLAY > ARP/GLB
    "Arp On": ("ARP ON", "Turns the arpeggiator on."),
    "Arp Pattern": ("ARP PATTERN", "Up, Down, Alt1, Alt2, Random, or one of the five stored patterns."),
    "Arp Octave": ("ARP OCTAVE", "How many octaves the pattern spans."),
    "Arp Step": ("ARP STEP", "Note value of each step."),
    "Arp Gate": ("ARP GATE", "Length of each note as a percentage of the step. Step uses each pattern step's own length."),
    "Arp Velocity": ("ARP VELOCITY", "Key: the velocity you played. 1-127: a fixed velocity. Step: each step's own velocity."),
    "Arp Latch": ("ARP LATCH", "Keeps the pattern playing after you let go of the keys."),
    "Arp KeySync": ("ARP KEY SYNC", "Restarts the pattern from its first step with each new chord."),
    "Arp Sort": ("ARP SORT", "On: the notes play in pitch order. Off: in the order you played them."),
    "Arp Zone Lo": ("ARP ZONE LOW", "The lowest key the arpeggiator responds to."),
    "Arp Zone Hi": ("ARP ZONE HIGH", "The highest key the arpeggiator responds to."),
    "Arp BPM": ("ARP BPM", "Tempo used when the MPC is not sending one."),
    "Master Tune": ("MASTER TUNE", "Tuning of A4, from 430 to 450 Hz."),
    "Dly/Rev On": ("DELAY/REV ON", "Off bypasses the chorus, delay and reverb effects."),
    "Arp Vel Int": ("ARP VEL INT", "How much the Arp Vel controller changes each step's velocity."),
    "Arp Gate Int": ("ARP GATE INT", "How much the Arp Gate controller changes each step's length."),
    # OSC > OSC KT
    "Sub Source": ("SUB SOURCE", None),
    "Sub Semi": ("SUB SEMITONE", "Tunes the sub oscillator in semitones."),
    "Sub Fine": ("SUB FINE", "Fine tuning of the sub oscillator."),
    "Sub Wave": ("SUB WAVE", "Waveform of the sub oscillator."),
    # OSC > PITCH EG (bend)
    "Bend +X": ("BEND RANGE +", "Pitch change, in semitones, when you bend fully up."),
    "Bend -X": ("BEND RANGE -", "Pitch change, in semitones, when you bend fully down."),
    "Bend Step+": ("BEND STEP +", "Bending up moves smoothly (Contin) or in steps of this size."),
    "Bend Step-": ("BEND STEP -", "Bending down moves smoothly (Contin) or in steps of this size."),
    # OSC > VOICE
    "AT Bend": ("AT BEND", "Pitch change from aftertouch, in semitones."),
    "Porta Mode": ("PORTA MODE", "Normal: always glide. Fingered: glide only between overlapping notes."),
    "Porta Time": ("PORTA TIME", "Glide time between notes."),
    "Porta VelCtl": ("PORTA VEL", "How key velocity changes the glide time."),
    "Key Prio": ("KEY PRIORITY", "Which note sounds when you hold several: the lowest, the highest or the last."),
    "Trigger": ("TRIGGER", None),
    "Trig Vel": ("TRIGGER VEL", None),
    "Trig Above": ("TRIG ABOVE", None),
    "Scale Key": ("SCALE KEY", "Root key of the scale type."),
    "Scale Type": ("SCALE TYPE", "Tuning: equal temperament, pure, historical or other scales, or a user scale."),
    "Rand Pitch": ("RANDOM PITCH", "Random pitch variation on each note."),
    "F Routing": ("FILTER ROUTING", "How the two filters are connected: two serial layouts or parallel."),
    "Noise LPF": ("NOISE LPF", "Low-pass filter on the noise generator."),
    "Noise LPF KT": ("NOISE LPF KT", "How the noise filter follows the keyboard."),
    "OSC1 Model": ("OSC1 MODEL", "Display only: the model in slot 1, set by OSC Set."),
    "OSC2 Model": ("OSC2 MODEL", "Display only: the model in slot 2, set by OSC Set."),
    # MIX > MIXER
    "Engine Load": ("ENGINE LOAD", "Display only: CPU the plugin uses, average and peak."),
    # FX
    "Dist Gain": ("DIST GAIN", "Drive into the distortion."),
    "Dist Tone": ("DIST TONE", "Brightness of the distortion."),
    "Dist Level": ("DIST LEVEL", "Output level of the distortion."),
    "Dist Bal": ("DIST BALANCE", "Dry/wet mix of the distortion."),
    "Dist BalSrc": ("DIST BAL SRC", SRC_OF.format(what="the distortion mix")),
    "Dist BalInt": ("DIST BAL INT", INT_OF.format(what="the distortion mix")),
    "Wah Reso": ("WAH RESONANCE", "Sharpness of the wah's peak."),
    "Wah LoFreq": ("WAH LOW FREQ", "Lowest frequency of the wah sweep."),
    "Wah HiFreq": ("WAH HIGH FREQ", "Highest frequency of the wah sweep."),
    "Wah SwpDir": ("WAH SWEEP DIR", "Which way the sweep source moves the wah."),
    "Wah SwpSrc": ("WAH SWEEP SRC", "The source that sweeps the wah."),
    "Wah Level": ("WAH LEVEL", "Output level of the wah."),
    "Wah Bal": ("WAH BALANCE", "Dry/wet mix of the wah."),
    "Wah BalSrc": ("WAH BAL SRC", SRC_OF.format(what="the wah mix")),
    "Wah BalInt": ("WAH BAL INT", INT_OF.format(what="the wah mix")),
    "DlyRev Sel": ("CHO/DLY OR REV", "Which effects run: chorus and delay, or reverb."),
    "Cho Time": ("CHORUS TIME", "Delay time of the chorus."),
    "Cho Fdback": ("CHORUS FDBK", "Feedback of the chorus."),
    "Cho Depth": ("CHORUS DEPTH", "Depth of the chorus modulation."),
    "Cho LFO": ("CHORUS LFO", "The LFO that modulates the chorus."),
    "Cho DepSrc": ("CHO DEPTH SRC", SRC_OF.format(what="the chorus depth")),
    "Cho DepInt": ("CHO DEPTH INT", INT_OF.format(what="the chorus depth")),
    "Cho Bal": ("CHORUS BALANCE", "Dry/wet mix of the chorus."),
    "Cho BalSrc": ("CHO BAL SRC", SRC_OF.format(what="the chorus mix")),
    "Cho BalInt": ("CHO BAL INT", INT_OF.format(what="the chorus mix")),
    "Dly Time": ("DELAY TIME", "Time between repeats."),
    "Dly Fdback": ("DELAY FEEDBACK", "How much of the output feeds back: more means more repeats."),
    "Dly HiDamp": ("DELAY HIGH DAMP", "How quickly the repeats lose their treble."),
    "Dly Bal": ("DELAY BALANCE", "Dry/wet mix of the delay."),
    "Dly BalSrc": ("DLY BAL SRC", SRC_OF.format(what="the delay mix")),
    "Dly BalInt": ("DLY BAL INT", INT_OF.format(what="the delay mix")),
    "Rev PreDly": ("REV PRE-DELAY", "Gap before the reverb starts."),
    "Rev Time": ("REVERB TIME", "Length of the reverb tail."),
    "Rev HiDamp": ("REV HIGH DAMP", "How quickly the reverb tail loses its treble."),
    "Rev Bal": ("REVERB BALANCE", "Dry/wet mix of the reverb."),
    "Rev BalSrc": ("REV BAL SRC", SRC_OF.format(what="the reverb mix")),
    "Rev BalInt": ("REV BAL INT", INT_OF.format(what="the reverb mix")),
    "EQ Lo Freq": ("EQ LOW FREQ", "Frequency of the low EQ band."),
    "EQ Lo Q": ("EQ LOW Q", "Width of the low EQ band."),
    "EQ Lo Gain": ("EQ LOW GAIN", "Boost or cut of the low EQ band."),
    "EQ Hi Freq": ("EQ HIGH FREQ", "Frequency of the high EQ band."),
    "EQ Hi Q": ("EQ HIGH Q", "Width of the high EQ band."),
    "EQ Hi Gain": ("EQ HIGH GAIN", "Boost or cut of the high EQ band."),
    "Pan Src": ("PAN MOD SRC", SRC_OF.format(what="the pan position")),
    "Pan Int": ("PAN MOD INT", INT_OF.format(what="the pan position")),
    "Pan": ("PAN", "Stereo position."),
}
SINGLE = {"EG1", "EG2", "EG3", "EG4", "LFO1", "LFO2", "LFO3", "LFO4", "FILTER1", "FILTER2", "AMP EG", "PITCH EG",
          "O1 VPM", "O2 VPM", "BRASS", "REED", "PLUCK"}
MIXSRC = {"O1": "OSC1", "O2": "OSC2", "Sub": "SUB", "Nz": "NOISE", "FB": "FDBK"}


FOLLOW_HELP = ("Control %d of the page named above: the page of the last control turned on a MIDI controller, "
               "or the one picked in Follow Page. Its Q-Link turns it too.")


def label_help(page, n):
    if n in EXPLICIT:
        return EXPLICIT[n]
    m = re.fullmatch(r"Perf Knob (\d)", n)
    if m:
        k = int(m.group(1))
        return (f"PERF KNOB {k}", f"Performance knob {k}, also MIDI CC {18 + k}. Sweeps the parameters its PE sets point to; set them up on PLAY > DEFINE.")
    m = re.fullmatch(r"PE(\d) On", n)
    if m:
        return (f"PE{m.group(1)} ON", f"Switches Performance Editor set {m.group(1)} on or off for all five knobs.")
    m = re.fullmatch(r"(EG\d|AEG|PEG) (.+)", n)
    if m and m.group(2) in EG:
        return EG[m.group(2)]
    m = re.fullmatch(r"LFO(\d) (.+)", n)
    if m and m.group(2) in LFO:
        return LFO[m.group(2)]
    m = re.fullmatch(r"F(\d) (.+)", n)
    if m and m.group(2) in FILTER:
        return FILTER[m.group(2)]
    m = re.fullmatch(r"A(\d) (.+)", n)
    if m and m.group(2) in AMP:
        lb, hp = AMP[m.group(2)]
        return (f"AMP{m.group(1)} {lb}", hp.format(n=m.group(1)) if hp else None)
    m = re.fullmatch(r"O(\d) (.+)", n)
    if m and m.group(2) in OSC:
        lb, hp = OSC[m.group(2)]
        return (f"OSC{m.group(1)} {lb}", hp.format(n=m.group(1)) if hp else None)
    m = re.fullmatch(r"WS(\d) (.+)", n)
    if m and m.group(2) in WS:
        lb, hp = WS[m.group(2)]
        return (f"WS{m.group(1)} {lb}", hp.format(n=m.group(1)) if hp else None)
    m = re.fullmatch(r"Mx (O1|O2|Sub|Nz|FB)>(\d) (Lvl|Src|Int)", n)
    if m:
        s, f, kind = MIXSRC[m.group(1)], m.group(2), m.group(3)
        if kind == "Lvl":
            what = {"OSC1": "oscillator 1", "OSC2": "oscillator 2", "SUB": "the sub oscillator", "NOISE": "noise",
                    "FDBK": "the feedback signal"}[s]
            return (f"{s} TO FLT{f}", f"Level of {what} into filter {f}.")
        lb = f"{s}>F{f} {'SRC' if kind == 'Src' else 'INT'}"
        what = f"the {s.lower()} level into filter {f}"
        return (lb, SRC_OF.format(what=what) if kind == "Src" else INT_OF.format(what=what))
    m = re.fullmatch(r"O(\d)[SCMVBRP] (.+)", n)
    if m and m.group(2) in MODEL:
        lb = MODEL[m.group(2)]
        if page not in SINGLE:
            lb = f"OSC{m.group(1)} {lb}" if len(lb) <= 10 else f"O{m.group(1)} {lb}"
        return (lb, None)
    return (n.upper(), None)


NOTES = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]


def fmtv(f, v):
    if f == "S": return f"+{v}" if v > 0 else str(v)
    if f == "NOTE": return NOTES[v % 12] + str(v // 12 - 1)
    if f == "CENT": return (f"+{v}" if v > 0 else str(v)) + "c"
    if f == "PCT": return f"{v}%"
    if f == "SLOPE": return f"{v * 0.02:+.2f}"
    if f == "DB": return (f"+{v}" if v > 0 else str(v)) + " dB"
    if f == "HZ": return f"{v / 10:+.1f} Hz"
    if f == "TUNE": return f"{v:.1f} Hz"
    if f == "OCT": return ["32'", "16'", "8'", "4'"][v] if 0 <= v < 4 else str(v)
    return str(v)

