// Prophecy.cpp - KP Sim "Prophetic": the native Korg Prophecy engine as an MPC instrument.
//
// Signal flow: MIDI -> kp::Synth (V55-format messages -> translated H8 control layer -> bit-exact
// 3-DSP board, 48 kHz) -> 32-tap windowed-sinc resampler (48 kHz -> host rate, 44.1 kHz on the MPC)
// -> volume -> both outputs.
//
// Parameters (order is permanent; append only):
//   0  Volume (dB; parameter 0 is nudged by the host, so it must stay harmless; preset changes keep it)
//   1  Engine Load (display only: the engine's worst recent render time as % of real time)
//   2.. every Prophecy program parameter that reaches the sound engine (engine/src/control/
//      params.h: 525 of them, in Parameter Guide order), raw values as the Prophecy stores them
//   then Porta SW (CC65), OSC1 Model / OSC2 Model (display only, follow OSC Set; they drive the
//      model pages' visibility), then the global settings (not part of a program): Transpose and
//      the arpeggiator (On, Pattern, Octave, Latch, KeySync, Step, Gate, Velocity, Sort, scan zone,
//      BPM when the host gives no tempo; engine/src/arp.h), then the Performance Editor: Perf Knob
//      1-5 and PE1-4 On (set by each program; turning a knob edits the parameters its switched-on
//      PE sets are assigned to, exactly as the Prophecy's V55 computes them: engine/src/control/perf.h),
//      then Master Tune (430-450 Hz), Dly/Rev On (the Global Delay/Reverb bypass) and User Scale 1
//      (12 notes, -100..+100 cents; Scale Type User1), the arpeggiator's controllers (Vel / Gate Ctrl:
//      Global Arpeggiator Controller Assign; Vel / Gate Int: the pattern's intensities), Knob1-5 Ctrl
//      (Global Knob Controller Assign: the MIDI message that turns each PE knob, default CC19-23),
//      Transpose Position and User Scale 2 (128 notes), then per program the Controller Assignment
//      (wheels, ribbon, pedal, foot switch), and the two Define editors: Performance Editor Define
//      (PE Ed Set / Knob select a slot; PE Param / Left / Right / Curve edit it) and Arpeggio Pattern
//      Define (Pat Ed Step selects a step of the selected pattern; Pat Tone / Velocity / Gate / Offset
//      edit it; Arp Type / Oct Alt). Projects save the Define edits and all 10 patterns. The velocity / aftertouch curves are not
//      needed: the Prophecy applies them only to its own keyboard, never to MIDI input.
// Programs: the 128 factory programs (bank A 0-63, bank B 64-127), named and valued from Content/.
// Editing: a parameter whose value differs from what the engine holds is sent as the V55's
// parameter edit (OSC Set first, as it resets the oscillator-model settings). Program changes
// reload the program and take its values; a project restores its program and then re-applies
// every edited value.
// MIDI: notes, CC (as the V55 maps them; CC19-23 = Perf Knob 1-5), NRPN 00 01-00 09 (arpeggiator
// pattern/on/octave/latch/key sync, PE1-4 on/off), pitch bend, channel aftertouch, bank select
// (CC0 0 + CC32 1 = bank B) + program change. CC 102-117 turn the 16 controls of the skin page that
// CC 118 picks (page_slots.inc), absolute or relative as CC Mode (also CC 119) says; CCs the Prophecy
// cannot route, kept from the engine. That is grid A (Grid A Page); MIDI Port opens Prophetic's own ALSA
// MIDI port (port_loop), whose channel 2 is grid B (Grid B Page) and which with In+Out sends both grids'
// values back. PLAY > FOLLOW shows the page of the last control turned (Follow Page, Follow Ctrl / Name).
// SysEx from the track is taken before the SDK framework drops it, shown in MIDI In and logged; nothing
// acts on it yet.
//
// Content/ (generated locally from the user's own ROM, never distributed): ic22.bin, ic12.bin,
// state.bin, ram.bin (programs/NNN.uart + NNN.name only without ic12.bin). Without it the plugin
// stays silent. Content/User/*.syx: your Prophecy SysEx libraries (programs, banks, all-data and
// arpeggio pattern dumps): their programs follow the factory ones as presets "Unnn", reachable by
// MIDI bank select CC32 = 2, 3, ... + program change.
#include "mpc_plugin.h"
#include "arp.h"
#include "poly.h"
#include "synth.h"
#include "sysex.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <vector>
#include <thread>
#include <chrono>
#if defined(__linux__)
#include <dlfcn.h>
#include <poll.h>
#include <sched.h>
#endif
#if defined(_WIN32)
#include <deque>
#include <mutex>
#endif

#include "model_slots.inc"   // kModelSlots: what Model1/Model2 Ctrl 1-16 edit per model (tools/gen_prophecy_skin.py)
#include "page_slots.inc"    // kPageSlots: what each skin page's 16 controls edit, for MIDI CC 102-118 (same generator)

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace {

// Windowed-sinc fractional resampler (Kaiser, 32 taps, 256 phases), stereo, 48 kHz in -> any rate out.
class Resampler
{
public:
	void configure(double in_rate, double out_rate)
	{
		step_ = in_rate / out_rate;
		bypass_ = std::fabs(step_ - 1.0) < 1e-9;
		const double cutoff = 0.45 * std::fmin(1.0, out_rate / in_rate);   // cycles per input sample
		table_.assign(size_t(kPhases + 1) * kTaps, 0.0f);
		for (int p = 0; p <= kPhases; p++)
		{
			const double frac = double(p) / kPhases;
			double sum = 0;
			for (int k = 0; k < kTaps; k++)
			{
				const double x = double(k - kTaps / 2 + 1) - frac;
				const double s = x == 0 ? 2 * cutoff : std::sin(2 * M_PI * cutoff * x) / (M_PI * x);
				const double t = x / (kTaps / 2);
				const double w = std::fabs(t) >= 1 ? 0.0 : bessel0(kBeta * std::sqrt(1 - t * t)) / bessel0(kBeta);
				table_[size_t(p) * kTaps + k] = float(s * w);
				sum += s * w;
			}
			for (int k = 0; k < kTaps; k++)
				table_[size_t(p) * kTaps + k] = float(table_[size_t(p) * kTaps + k] / sum);
		}
		inL_.assign(kTaps, 0.0f);   // pre-roll: kTaps/2 samples of latency
		inR_.assign(kTaps, 0.0f);
		inL_.reserve(16384);        // no reallocation in the audio thread
		inR_.reserve(16384);
		pos_ = 0.0;
	}
	// Input frames needed before producing n more outputs. Output i reads buffer[base .. base+kTaps-1]
	// with base = floor(pos + i*step).
	int needed(int n) const
	{
		if (bypass_) return n - int(inL_.size());
		const double last = pos_ + (n - 1) * step_;
		return int(std::floor(last)) + kTaps - int(inL_.size());
	}
	void push(const float *l, const float *r, int n) { inL_.insert(inL_.end(), l, l + n); inR_.insert(inR_.end(), r, r + n); }
	void pull(float *l, float *r, int n)
	{
		if (bypass_)
		{
			for (int i = 0; i < n; i++) { l[i] = inL_[i]; r[i] = inR_[i]; }
			inL_.erase(inL_.begin(), inL_.begin() + n);
			inR_.erase(inR_.begin(), inR_.begin() + n);
			return;
		}
		for (int i = 0; i < n; i++)
		{
			const int base = int(std::floor(pos_));
			const double frac = pos_ - base;
			const float *h = &table_[size_t(frac * kPhases + 0.5) * kTaps];
			float a = 0, b = 0;
			for (int k = 0; k < kTaps; k++) { a += inL_[base + k] * h[k]; b += inR_[base + k] * h[k]; }
			l[i] = a;
			r[i] = b;
			pos_ += step_;
		}
		const int drop = int(std::floor(pos_));   // keep kTaps of history before the read position
		if (drop > 0)
		{
			inL_.erase(inL_.begin(), inL_.begin() + drop);
			inR_.erase(inR_.begin(), inR_.begin() + drop);
			pos_ -= drop;
		}
	}

private:
	static constexpr int kTaps = 32, kPhases = 256;
	static constexpr double kBeta = 8.0;
	static double bessel0(double x)
	{
		double s = 1, t = 1;
		for (int k = 1; k < 30; k++) { t *= (x / (2 * k)) * (x / (2 * k)); s += t; }
		return s;
	}
	std::vector<float> table_, inL_, inR_;
	double step_ = 1.0, pos_ = 0.0;
	bool bypass_ = true;
};

const std::vector<std::string> kModelNames = { "None", "Std", "Comb", "VPM", "Mod", "Brass", "Reed", "Pluck" };

// Prophetic's own MIDI port (MIDI Port In / In+Out). The MPC discards a plugin's VST MIDI output and hands a
// track's MIDI to its plugin on channel 1, so a second controller grid and value feedback need a port of their
// own: on the MPC an ALSA sequencer client "Prophetic" with a writable "MIDI In" and a readable "MIDI Out"
// port, libasound loaded at run time (as other MPC plugins do; the MPC lists such ports as MIDI devices). Only
// the port thread uses it, never the audio thread.
class MidiPort
{
public:
	virtual ~MidiPort() = default;
	virtual void wait(int ms) = 0;                        // until input may be there, at most ms
	virtual bool read(std::uint8_t (&m)[3]) = 0;          // the next message received (status, data 1, data 2)
	virtual void write(const std::uint8_t (&m)[3]) = 0;   // a controller change out (In+Out)
};

#if defined(__linux__)
class SeqPort final : public MidiPort
{
public:
	~SeqPort() override
	{
		if (seq_ != nullptr)
			close_(seq_);
	}
	bool open(bool out)
	{
		static void *const lib = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
		if (lib == nullptr)
			return false;
		open_ = reinterpret_cast<int (*)(void **, const char *, int, int)>(dlsym(lib, "snd_seq_open"));
		name_ = reinterpret_cast<int (*)(void *, const char *)>(dlsym(lib, "snd_seq_set_client_name"));
		port_ = reinterpret_cast<int (*)(void *, const char *, unsigned, unsigned)>(dlsym(lib, "snd_seq_create_simple_port"));
		input_ = reinterpret_cast<int (*)(void *, Event **)>(dlsym(lib, "snd_seq_event_input"));
		output_ = reinterpret_cast<int (*)(void *, Event *)>(dlsym(lib, "snd_seq_event_output_direct"));
		close_ = reinterpret_cast<int (*)(void *)>(dlsym(lib, "snd_seq_close"));
		fds_ = reinterpret_cast<int (*)(void *, pollfd *, unsigned, short)>(dlsym(lib, "snd_seq_poll_descriptors"));
		if (!open_ || !name_ || !port_ || !input_ || !output_ || !close_)
			return false;
		if (open_(&seq_, "default", out ? kOpenDuplex : kOpenInput, kNonBlock) < 0)
		{
			seq_ = nullptr;
			return false;
		}
		name_(seq_, "Prophetic");
		in_ = port_(seq_, "MIDI In", kCapWrite | kCapSubsWrite, kTypeMidiGeneric | kTypeApplication);
		if (out)
			out_ = port_(seq_, "MIDI Out", kCapRead | kCapSubsRead, kTypeMidiGeneric | kTypeApplication);
		return in_ >= 0;
	}
	void wait(int ms) override
	{
		pollfd fd[4];
		const int n = fds_ != nullptr ? fds_(seq_, fd, 4, POLLIN) : 0;
		if (n > 0)
			::poll(fd, nfds_t(n), ms);
		else
			std::this_thread::sleep_for(std::chrono::milliseconds(ms));
	}
	bool read(std::uint8_t (&m)[3]) override
	{
		Event *ev = nullptr;
		while (input_(seq_, &ev) >= 0)   // non-blocking: -EAGAIN when there is nothing
			if (ev != nullptr && ev->type == kController)
			{
				const std::int32_t v = ev->data.control.value;
				m[0] = std::uint8_t(0xb0 | (ev->data.control.channel & 15));
				m[1] = std::uint8_t(ev->data.control.param & 127);
				m[2] = std::uint8_t(v < 0 ? 0 : (v > 127 ? 127 : v));
				return true;
			}
		return false;
	}
	void write(const std::uint8_t (&m)[3]) override
	{
		if (out_ < 0 || (m[0] & 0xf0) != 0xb0)
			return;
		Event ev{};   // snd_seq_ev_clear, _set_source(out), _set_subs, _set_direct, _set_controller
		ev.type = kController;
		ev.queue = kQueueDirect;
		ev.source.port = std::uint8_t(out_);
		ev.dest.client = kAddressSubscribers;
		ev.dest.port = kAddressUnknown;
		ev.data.control.channel = std::uint8_t(m[0] & 15);
		ev.data.control.param = m[1];
		ev.data.control.value = m[2];
		output_(seq_, &ev);
	}

private:
	struct Addr { std::uint8_t client, port; };
	struct Event   // snd_seq_event_t (alsa/seq_event.h)
	{
		std::uint8_t type, flags, tag, queue;
		std::uint32_t time[2];
		Addr source, dest;
		union
		{
			struct { std::uint8_t channel, unused[3]; std::uint32_t param; std::int32_t value; } control;
			std::uint8_t raw8[12];
		} data;
	};
	static_assert(sizeof(Event) == 28, "snd_seq_event_t is 28 bytes");
	static constexpr int kOpenInput = 2, kOpenDuplex = 3, kNonBlock = 1;   // SND_SEQ_OPEN_*, SND_SEQ_NONBLOCK
	static constexpr unsigned kCapRead = 1u << 0, kCapWrite = 1u << 1, kCapSubsRead = 1u << 5, kCapSubsWrite = 1u << 6;
	static constexpr unsigned kTypeMidiGeneric = 1u << 1, kTypeApplication = 1u << 20;
	static constexpr std::uint8_t kController = 10, kQueueDirect = 253, kAddressSubscribers = 254, kAddressUnknown = 253;
	void *seq_ = nullptr;
	int in_ = -1, out_ = -1;
	int (*open_)(void **, const char *, int, int) = nullptr;
	int (*name_)(void *, const char *) = nullptr;
	int (*port_)(void *, const char *, unsigned, unsigned) = nullptr;
	int (*input_)(void *, Event **) = nullptr;
	int (*output_)(void *, Event *) = nullptr;
	int (*close_)(void *) = nullptr;
	int (*fds_)(void *, pollfd *, unsigned, short) = nullptr;
};
#endif

#if defined(_WIN32)
// plugin_test's stand-in for the port (the Windows test build): it hands messages in and takes them out
// through the dispatcher (prophecy_dispatcher, effVendorSpecific)
class TestPort final : public MidiPort
{
public:
	TestPort(std::mutex &mu, std::deque<std::uint32_t> &in, std::deque<std::uint32_t> &out) : mu_(mu), in_(in), out_(out) {}
	void wait(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms < 2 ? ms : 2)); }
	bool read(std::uint8_t (&m)[3]) override
	{
		std::lock_guard<std::mutex> lk(mu_);
		if (in_.empty())
			return false;
		const std::uint32_t v = in_.front();
		in_.pop_front();
		m[0] = std::uint8_t(v), m[1] = std::uint8_t((v >> 8) & 127), m[2] = std::uint8_t((v >> 16) & 127);
		return true;
	}
	void write(const std::uint8_t (&m)[3]) override
	{
		std::lock_guard<std::mutex> lk(mu_);
		out_.push_back(std::uint32_t(m[0]) | std::uint32_t(m[1]) << 8 | std::uint32_t(m[2]) << 16);
	}

private:
	std::mutex &mu_;
	std::deque<std::uint32_t> &in_, &out_;
};
constexpr VstInt32 kTestPortIn = 0x4b50696e, kTestPortOut = 0x4b506f75, kTestPortState = 0x4b507374;   // 'KPin' 'KPou' 'KPst'
constexpr VstInt32 kTestVoices = 0x4b50766c;   // 'KPvl': how many voices have loaded (the tests wait for them)
#endif

} // namespace

class Prophecy : public mpc::Plugin
{
public:
	// Fixed parameters around the Prophecy program parameters (see the file comment).
	static constexpr int kVolume = 0, kLoad = 1, kFirstProgParam = 2;
	static constexpr int kPorta = kFirstProgParam + 525;
	static constexpr int kOsc1Model = kPorta + 1, kOsc2Model = kPorta + 2;
	static constexpr int kPresetParams = kOsc2Model + 1;   // presets set parameters 0..kPresetParams-1
	static constexpr int kTranspose = kPresetParams;
	// arpeggiator (global, Performance-mode settings)
	static constexpr int kArpOn = kTranspose + 1, kArpPattern = kArpOn + 1, kArpOctave = kArpOn + 2,
	                     kArpLatch = kArpOn + 3, kArpKeySync = kArpOn + 4, kArpStep = kArpOn + 5,
	                     kArpGate = kArpOn + 6, kArpVelocity = kArpOn + 7, kArpSort = kArpOn + 8,
	                     kArpZoneLo = kArpOn + 9, kArpZoneHi = kArpOn + 10, kArpBpm = kArpOn + 11;
	// Performance Editor: knob positions and set switches (set from each program, saved with projects)
	static constexpr int kKnob1 = kArpBpm + 1;                  // Perf Knob 1..5
	static constexpr int kPeSw1 = kKnob1 + kp::pe::kKnobs;      // PE1..PE4
	// more global settings (Prophecy Global mode)
	static constexpr int kMasterTune = kPeSw1 + kp::pe::kSets;  // 430.0..450.0 Hz
	static constexpr int kDlyRev = kMasterTune + 1;             // Delay/Reverb on (off = bypassed)
	static constexpr int kUserScale1 = kDlyRev + 1;             // User Scale 1, C..B, -100..+100 cents
	static constexpr int kArpVelCtrl = kUserScale1 + 12;        // Global Arpeggiator Controller Assign: velocity
	static constexpr int kArpGateCtrl = kArpVelCtrl + 1;        //   and gate (Off, PBend, ATouch, CC#0..95)
	static constexpr int kArpVelInt = kArpGateCtrl + 1;         // the pattern's Velocity / Gate Controller Intensity
	static constexpr int kArpGateInt = kArpVelInt + 1;
	static constexpr int kKnobCtl1 = kArpGateInt + 1;           // Global Knob Controller Assign, knobs 1..5
	static constexpr int kTransposePos = kKnobCtl1 + kp::pe::kKnobs;   // Post-KBD / Pre-TG
	static constexpr int kUserScale2 = kTransposePos + 1;       // User Scale 2, C-1..G9, -100..+100 cents
	// per program (V55-only data): Controller Assignment of the wheels, ribbon, pedal and foot switch
	static constexpr int kCtlAssign1 = kUserScale2 + 128;       // 9: Wheel1..Pedal, Foot SW, RibX Center
	// editors (as the Prophecy's Define modes): a selection, then the selected slot's fields
	static constexpr int kPeEdSet = kCtlAssign1 + 9, kPeEdKnob = kPeEdSet + 1;   // Performance Editor Define
	static constexpr int kPeParam = kPeEdSet + 2, kPeLeft = kPeEdSet + 3, kPeRight = kPeEdSet + 4, kPeCurve = kPeEdSet + 5;
	static constexpr int kPatEdStep = kPeCurve + 1;              // Arpeggio Pattern Define (the selected pattern)
	static constexpr int kPatTone = kPatEdStep + 1, kPatVel = kPatEdStep + 2, kPatGate = kPatEdStep + 3,
	                     kPatOffset = kPatEdStep + 4, kArpType = kPatEdStep + 5, kArpOctAlt = kPatEdStep + 6;
	static constexpr int kMidiIn1 = kArpOctAlt + 1;              // display only: the last 3 MIDI messages received
	static constexpr int kMidiLog = kMidiIn1 + 3;                // on: every MIDI message received goes to Content/midi_log.txt
	static constexpr int kIdleSleep = kMidiLog + 1;              // stop the engine during silence (saves CPU)
	static constexpr int kVoices = kIdleSleep + 1;               // polyphony: engines, one per voice (1 = the Prophecy)
	// the panel's performance controllers: Wheel 1, Wheel 2, the log's sprung Wheel 3 and its ribbon
	// (X position, Z pressure); each sends what the program's Controller Assignment gives it
	static constexpr int kWheel1 = kVoices + 1, kWheel2 = kWheel1 + 1, kWheel3 = kWheel2 + 1;
	static constexpr int kRibbonX = kWheel3 + 1, kRibbonZ = kRibbonX + 1;
	// the skin's HELP switch and the control whose help shows (0 none, 1-16 the page's slots): the MPC skin
	// draws and switches only what is bound to a parameter, so these UI-only values are parameters; no sound
	static constexpr int kHelp = kRibbonZ + 1, kHelpItem = kHelp + 1;
	// Model1 Ctrl 1-16, Model2 Ctrl 1-16 (0..1): the skin's MODEL > OSC1 / OSC2 pages. Each edits the parameter
	// its slot's active model has at that position (kModelSlots) and shows its value; they follow OSC Set
	static constexpr int kModelCtl1 = kHelpItem + 1;
	// how CC 102-117 move the page controls: Absolute (0..127 = the range) or relative, as endless encoders send
	// (Rel 64: 64 +- steps, binary offset; Rel 2s: 1.. up, 127.. down, two's complement); CC 119 sets it
	static constexpr int kCcMode = kModelCtl1 + 32;
	// hardware controllers (PLAY > MIDI, FOLLOW): the pages grid A (the track's CC 102-118, or the own MIDI port
	// on any channel but 2) and grid B (the own port, channel 2) turn; the own MIDI port (Off, In, In+Out); the
	// page PLAY > FOLLOW shows; its 16 helpers (0..1, like Model<s> Ctrl) and their labels (page * 8 + model)
	static constexpr int kGridAPage = kCcMode + 1, kGridBPage = kGridAPage + 1;
	static constexpr int kMidiPort = kGridBPage + 1;
	static constexpr int kFollowPage = kMidiPort + 1;
	static constexpr int kFollowCtl1 = kFollowPage + 1;
	static constexpr int kFollowName1 = kFollowCtl1 + 16;
	// Morph (PLAY > PERF, PLAY > MORPH): 0..100 % from the sound you play toward Morph To's (morph_update);
	// Capture (a button) keeps the sound you play in a capture slot; Morph To: Capture 1-4, then every
	// program (added once the programs are loaded, so its range is your library's)
	static constexpr int kMorph = kFollowName1 + 16;
	static constexpr int kCapture = kMorph + 1;
	static constexpr int kMorphTo = kCapture + 1;
	// Save (PLAY > MORPH, a button): the sound you play as a Prophecy SysEx file, Content/User/Prophetic_NNN.syx
	// (a user program, and a Morph To target, the next time the plugin loads)
	static constexpr int kSave = kMorphTo + 1;
	static constexpr int kNumParams = kSave + 1;
	static constexpr int kCaptures = 4;
	struct Capture   // a capture slot: the program it was made on (-1: empty) and every program parameter's raw value
	{
		std::int32_t base = -1;
		std::array<std::int16_t, kp::prm::kCount> raw{};
	};
	enum PortMode { kPortOff, kPortIn, kPortInOut };
	// MIDI control of the skin's pages: CC 102-117 turn the 16 controls of the page CC 118 picks (page_cc)
	static constexpr int kCcFirst = 102, kCcPage = 118, kCcModeCc = 119;
	enum CcMode { kAbsolute, kRel64, kRel2s };

	static mpc::PluginInfo makeInfo()
	{
		mpc::PluginInfo i;
		i.name = "Prophetic";   // must match "name" in plugin.json (the internal names stay Prophecy)
		i.vendor = "KP Sim";
		i.uniqueId = MPC_FOURCC('K', 'p', 'P', 'r');   // must match "uid" in plugin.json
		i.version = 110;
		i.isInstrument = true;
		i.numInputs = 0;
		i.numOutputs = 2;
		return i;
	}

	Prophecy() : mpc::Plugin(makeInfo())
	{
		static_assert(kPorta == kFirstProgParam + 525, "parameter table size changed: parameter order is permanent");
		addParam(mpc::floatParam("vol", "Volume", -24.0f, 24.0f, 12.0f, "dB", 1));
		{
			mpc::Param p = mpc::floatParam("load", "Engine Load", 0.0f, 100.0f, 0.0f, "%", 0);
			p.automatable = true;   // the MPC leaves non-automatable parameters off its pages
			addParam(p);
		}
		for (int i = 0; i < kp::prm::kCount; i++)
		{
			const kp::prm::Def &d = kp::prm::kDefs[i];
			if (d.fmt == kp::prm::Fmt::Choice)
			{
				std::vector<std::string> c(d.list, d.list + d.nlist);
				addParam(mpc::choiceParam(d.key, d.name, c, 0));
			}
			else
				addParam(mpc::intParam(d.key, d.name, d.lo, d.hi, d.lo < 0 ? 0 : d.lo));
		}
		addParam(mpc::boolParam("porta", "Porta SW", false));
		for (int s = 1; s <= 2; s++)
		{
			mpc::Param p = mpc::choiceParam(s == 1 ? "osc1model" : "osc2model", s == 1 ? "OSC1 Model" : "OSC2 Model", kModelNames, 0);
			p.automatable = true;   // the MPC leaves non-automatable parameters off its pages
			addParam(p);
		}
		addParam(mpc::intParam("transpose", "Transpose", -12, 12, 0, "st"));
		addParam(mpc::boolParam("arp_on", "Arp On", false));
		addParam(mpc::choiceParam("arp_pattern", "Arp Pattern", { "Up", "Down", "Alt1", "Alt2", "Random", "Pat1", "Pat2", "Pat3", "Pat4", "Pat5" }, 0));
		addParam(mpc::intParam("arp_octave", "Arp Octave", 1, 4, 1));
		addParam(mpc::boolParam("arp_latch", "Arp Latch", false));
		addParam(mpc::boolParam("arp_keysync", "Arp KeySync", false));   // the Prophecy's default
		addParam(mpc::choiceParam("arp_step", "Arp Step", { "1/4", "1/4T", "1/8", "1/8T", "1/16", "1/16T" }, 2));
		addParam(mpc::intParam("arp_gate", "Arp Gate", 1, kp::Arp::kGateStep, 80, "%"));   // 101 = Step
		addParam(mpc::intParam("arp_velocity", "Arp Velocity", 0, kp::Arp::kVelStep, 0));   // 0 = Key, 128 = Step
		addParam(mpc::boolParam("arp_sort", "Arp Sort", true));
		addParam(mpc::intParam("arp_zone_lo", "Arp Zone Lo", 0, 127, 0));
		addParam(mpc::intParam("arp_zone_hi", "Arp Zone Hi", 0, 127, 127));
		addParam(mpc::intParam("arp_bpm", "Arp BPM", 40, 300, 120));
		for (int k = 1; k <= kp::pe::kKnobs; k++)
		{
			const std::string id = "pe_knob" + std::to_string(k), name = "Perf Knob " + std::to_string(k);
			addParam(mpc::intParam(id.c_str(), name.c_str(), 0, 127, 0));
		}
		for (int s = 1; s <= kp::pe::kSets; s++)
		{
			const std::string id = "pe_sw" + std::to_string(s), name = "PE" + std::to_string(s) + " On";
			addParam(mpc::boolParam(id.c_str(), name.c_str(), true));
		}
		addParam(mpc::floatParam("master_tune", "Master Tune", 430.0f, 450.0f, 440.0f, "Hz", 1));
		addParam(mpc::boolParam("dlyrev", "Dly/Rev On", true));
		{
			static const char *const n[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
			for (int k = 0; k < 12; k++)
			{
				const std::string id = "us1_" + std::to_string(k), name = std::string("User1 ") + n[k];
				addParam(mpc::intParam(id.c_str(), name.c_str(), -100, 100, 0, "ct"));
			}
		}
		{
			std::vector<std::string> arpc = { "Off", "PBend", "ATouch" }, knobc = { "Off", "PBend+/-", "PBend+", "PBend-", "ATouch" };
			for (int n = 0; n < 96; n++)
			{
				arpc.push_back("CC#" + std::to_string(n));
				knobc.push_back("CC#" + std::to_string(n));
			}
			addParam(mpc::choiceParam("arp_velctrl", "Arp Vel Ctrl", arpc, 0));
			addParam(mpc::choiceParam("arp_gatectrl", "Arp Gate Ctrl", arpc, 0));
			addParam(mpc::intParam("arp_velint", "Arp Vel Int", -99, 99, 99));
			addParam(mpc::intParam("arp_gateint", "Arp Gate Int", -99, 99, 99));
			for (int k = 1; k <= kp::pe::kKnobs; k++)
			{
				const std::string id = "knob" + std::to_string(k) + "_ctrl", name = "Knob" + std::to_string(k) + " Ctrl";
				addParam(mpc::choiceParam(id.c_str(), name.c_str(), knobc, 5 + 18 + k));   // CC#19..23
			}
			addParam(mpc::choiceParam("transpose_pos", "Transp Pos", { "Post-KBD", "Pre-TG" }, 0));
			static const char *const nn[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
			for (int k = 0; k < 128; k++)
			{
				const std::string id = "us2_" + std::to_string(k), name = "User2 " + std::string(nn[k % 12]) + std::to_string(k / 12 - 1);
				addParam(mpc::intParam(id.c_str(), name.c_str(), -100, 100, 0, "ct"));
			}
			static const char *const ca[7][2] = { { "ca_wheel1", "Wheel1 Ctrl" }, { "ca_wheel2", "Wheel2 Ctrl" },
				{ "ca_wheel3p", "Wheel3+ Ctrl" }, { "ca_wheel3m", "Wheel3- Ctrl" }, { "ca_ribbonx", "RibbonX Ctrl" },
				{ "ca_ribbonz", "RibbonZ Ctrl" }, { "ca_pedal", "Pedal Ctrl" } };
			static const int ca_def[7] = { 1, 6, 7, 8, 21, 22, 23 };   // what most factory programs use
			for (int k = 0; k < 7; k++)
				addParam(mpc::choiceParam(ca[k][0], ca[k][1], knobc, ca_def[k]));
			addParam(mpc::choiceParam("ca_footsw", "Foot SW", { "Off", "Sustain", "Octave Up", "Octave Down", "Porta SW",
				"Dist SW", "Wah SW", "Delay SW", "Chorus SW", "Reverb SW", "Arp On/Off", "Wheel3 Hold" }, 1));
			addParam(mpc::boolParam("ca_ribxcenter", "RibX Center", false));
			addParam(mpc::intParam("peed_set", "PE Ed Set", 1, kp::pe::kSets, 1));
			addParam(mpc::intParam("peed_knob", "PE Ed Knob", 1, kp::pe::kKnobs, 1));
			std::vector<std::string> pen = { "Off" };   // PE numbers by the parameter they edit
			for (int n = 1; n < 256; n++)
			{
				const int i = kp::prm::index_of(kp::prm::kPeAssign[n]);
				pen.push_back(i >= 0 ? kp::prm::kDefs[i].name : "#" + std::to_string(n));
			}
			addParam(mpc::choiceParam("pe_param", "PE Param", pen, 0));
			addParam(mpc::intParam("pe_left", "PE Left", 0, 100, 0, "%"));
			addParam(mpc::intParam("pe_right", "PE Right", 0, 100, 100, "%"));
			addParam(mpc::choiceParam("pe_curve", "PE Curve", { "Linear", "Exp", "Log" }, 0));
			addParam(mpc::intParam("pated_step", "Pat Ed Step", 1, kp::Arp::kSteps, 1));
			addParam(mpc::intParam("pat_tone", "Pat Tone", 1, kp::Arp::kLoop, 1));        // 13 = Loop
			addParam(mpc::intParam("pat_velocity", "Pat Velocity", 1, 127, 100));
			addParam(mpc::intParam("pat_gate", "Pat Gate", 0, 100, 80, "%"));            // 0 = Off (rest)
			addParam(mpc::intParam("pat_offset", "Pat Offset", -49, 49, 0, "%"));
			addParam(mpc::choiceParam("arp_type", "Arp Type", { "As Played", "Fill", "Running Up", "Up&Down" }, 2));
			addParam(mpc::choiceParam("arp_octalt", "Arp Oct Alt", { "Up", "Down", "Up&Down" }, 0));
			for (int k = 1; k <= 3; k++)   // what the MPC sends (pads, Q-Links, controllers): newest first
			{
				const std::string id = "midi_in" + std::to_string(k), name = "MIDI In " + std::to_string(k);
				mpc::Param m = mpc::intParam(id.c_str(), name.c_str(), 0, 999, 0);
				m.automatable = true;   // (see Engine Load)
				addParam(m);
			}
			{
				mpc::Param m = mpc::boolParam("midi_log", "MIDI Log", false);
				m.automatable = true;   // (see Engine Load)
				addParam(m);
			}
			addParam(mpc::boolParam("idle_sleep", "Idle Sleep", true));
			addParam(mpc::intParam("voices", "Voices", 1, kp::PolySynth::kMaxVoices, 1));
			addParam(mpc::intParam("wheel1", "Wheel 1", -64, 63, 0));
			addParam(mpc::intParam("wheel2", "Wheel 2", 0, 127, 0));
			addParam(mpc::intParam("wheel3", "Wheel 3", -64, 63, 0));
			addParam(mpc::intParam("ribbon_x", "Ribbon X", 0, 127, 0));
			addParam(mpc::intParam("ribbon_z", "Ribbon Z", 0, 127, 0));
			{
				mpc::Param h = mpc::boolParam("help", "Help", false);
				h.automatable = true;   // (see Engine Load)
				addParam(h);
				std::vector<std::string> items = { "None" };
				for (int k = 1; k <= 16; k++)
					items.push_back(std::to_string(k));
				mpc::Param hi = mpc::choiceParam("help_item", "Help Item", items, 0);
				hi.automatable = true;
				addParam(hi);
			}
			for (int s = 1; s <= 2; s++)
				for (int k = 1; k <= 16; k++)
				{
					const std::string id = "m" + std::to_string(s) + "_" + std::to_string(k);
					const std::string name = "Model" + std::to_string(s) + " Ctrl " + std::to_string(k);
					addParam(mpc::floatParam(id.c_str(), name.c_str(), 0.0f, 1.0f, 0.0f, "", 3));
				}
			addParam(mpc::choiceParam("cc_mode", "CC Mode", { "Absolute", "Rel 64", "Rel 2s" }, kAbsolute));
			{
				const std::vector<std::string> pages(kPageShort, kPageShort + kPageCount);
				addParam(mpc::choiceParam("grid_a_page", "Grid A Page", pages, 0));
				addParam(mpc::choiceParam("grid_b_page", "Grid B Page", pages, 11));   // FILTER > FILTER1
				addParam(mpc::choiceParam("midi_port", "MIDI Port", { "Off", "In", "In+Out" }, kPortOff));
				addParam(mpc::choiceParam("follow_page", "Follow Page", pages, 0));
				for (int k = 1; k <= 16; k++)
				{
					const std::string id = "f_" + std::to_string(k), name = "Follow Ctrl " + std::to_string(k);
					addParam(mpc::floatParam(id.c_str(), name.c_str(), 0.0f, 1.0f, 0.0f, "", 3));
				}
				for (int k = 1; k <= 16; k++)   // display only: the label of control k of the followed page
				{
					const std::string id = "fn_" + std::to_string(k), name = "Follow Name " + std::to_string(k);
					addParam(mpc::intParam(id.c_str(), name.c_str(), 0, kPageCount * 8 - 1, 0));
				}
			}
			addParam(mpc::intParam("morph", "Morph", 0, 100, 0, "%"));
			addParam(mpc::boolParam("capture", "Capture", false));
			for (int s = 0; s < 2; s++)
				for (int m = 0; m < 8; m++)
					for (int k = 0; k < 16; k++)
					{
						helper_target_[s][m][k] = -1;
						if (const char *n = kModelSlots[s][m][k])
						{
							for (int i = 0; i < kp::prm::kCount; i++)
								if (!std::strcmp(kp::prm::kDefs[i].name, n))
									helper_target_[s][m][k] = i;
							if (helper_target_[s][m][k] < 0)
								std::fprintf(stderr, "KP Sim Prophetic: model_slots.inc names %s, which is no parameter\n", n);
						}
					}
			for (int pg = 0; pg < kPageCount; pg++)
				for (int k = 0; k < 16; k++)
				{
					page_param_[pg][k] = -1;
					if (const char *n = kPageSlots[pg][k])
					{
						for (int i = 0; i < numParams() && page_param_[pg][k] < 0; i++)
							if (param(i).name == n)
								page_param_[pg][k] = i;
						if (page_param_[pg][k] < 0)
							std::fprintf(stderr, "KP Sim Prophetic: page_slots.inc names %s, which is no parameter\n", n);
					}
				}
		}
#ifdef __linux__
		// the device's processor, for tuning the build (Content/device_info.txt, written at load)
		if (std::FILE *ci = std::fopen("/proc/cpuinfo", "r"))
		{
			if (std::FILE *o = std::fopen((std::filesystem::path(mpc::contentFolder()) / "device_info.txt").string().c_str(), "w"))
			{
				char line[512];
				while (std::fgets(line, sizeof line, ci))
					std::fputs(line, o);
				if (std::FILE *v = std::fopen("/proc/version", "r"))
				{
					if (std::fgets(line, sizeof line, v)) std::fputs(line, o);
					std::fclose(v);
				}
				std::fclose(o);
			}
			std::fclose(ci);
		}
#endif
		log_path_ = (std::filesystem::path(mpc::contentFolder()) / "midi_log.txt").string();

		std::string err;
		ok_ = synth_.load(mpc::contentFolder(), err);
		if (ok_ && synth_.booted())   // no snapshot in Content: booted the firmware natively, keep it for next time
			synth_.save_snapshot(mpc::contentFolder());
		if (ok_)   // your own SysEx libraries: Content/User/*.syx (programs after the factory ones)
		{
			std::string report;
			synth_.load_user_sysex((std::filesystem::path(mpc::contentFolder()) / "User").string(), &report);
			// Edits, controllers and notes reach each engine as fast as its DSPs take them, not at the
			// Prophecy's 31.25 kbaud (a Morph sweep edits a couple of hundred parameters every block); a
			// program's burst goes a byte every 3 frames, 0.036 s (Synth::set_link_bytes, set_burst_gap)
			synth_.set_link_bytes(64, 2);
			synth_.load_voices_async();   // the other voices load in the background (Voices takes them as they arrive)
			if (!report.empty())
				std::fprintf(stderr, "KP Sim Prophetic: User SysEx\n%s", report.c_str());
		}
		if (!ok_)
			std::fprintf(stderr, "KP Sim Prophetic: cannot load %s: %s\n", mpc::contentFolder().c_str(), err.c_str());
		if (ok_ && !synth_.has_model_defaults())
			std::fprintf(stderr, "KP Sim Prophetic: no ic12.bin in Content/: OSC Set changes keep the old model settings\n");
		for (int i = 0; i < kp::Arp::kPatterns; i++)
			if (const std::uint8_t *b = synth_.arp_pattern(i))
			{
				std::memcpy(pattern_bytes_[size_t(i)].data(), b, 128);
				arp_patterns_[size_t(i)] = kp::Arp::PatternData::from_bytes(b);
			}
		if (ok_ && !synth_.has_perf())
			std::fprintf(stderr, "KP Sim Prophetic: no usable ic12.bin in Content/: the Performance Editor knobs do nothing\n");
		preset_raw_.resize(size_t(synth_.program_count()));
		preset_perf_.resize(size_t(synth_.program_count()));
		preset_assign_.resize(size_t(synth_.program_count()));
		for (int p = 0; p < synth_.program_count(); p++)
		{
			preset_perf_[p] = synth_.program_perf(p);
			for (int k = 0; k < kp::pe::kKnobs; k++)   // the knobs show where they agree with the program
				if (const int x = synth_.program_knob_match(p, k); x >= 0)
					preset_perf_[p].knob[k] = std::uint8_t(x);
			std::uint8_t dump[kp::pe::kDumpSize];
			if (synth_.program_dump(p, dump))
				std::memcpy(preset_assign_[p].data(), &dump[435], 9);
			else
				preset_assign_[p] = { 1, 6, 7, 8, 21, 22, 23, 1, 0 };
			preset_raw_[p] = synth_.program_params(p);
			std::vector<float> v(kPresetParams, 0.0f);
			v[kVolume] = 12.0f;
			for (int i = 0; i < kp::prm::kCount; i++)
				v[kFirstProgParam + i] = plain_of(i, preset_raw_[p][i]);
			v[kPorta] = synth_.program_porta(p) ? 1.0f : 0.0f;
			const int oscset = preset_raw_[p][osc_set_index()];
			v[kOsc1Model] = float(kp::prm::model_of(oscset, 1));
			v[kOsc2Model] = float(kp::prm::model_of(oscset, 2));
			addProgram(synth_.program_name(p).c_str(), v);
		}
		// Morph To: Capture 1-4, then the programs (their count is known now); the last parameter
		addParam(mpc::intParam("morph_to", "Morph To", 0, kCaptures + std::max(0, synth_.program_count()) - 1, 0));
		addParam(mpc::boolParam("save", "Save", false));
		if (numParams() != kNumParams)   // the index constants above must match the declarations
			std::fprintf(stderr, "KP Sim Prophetic: %d parameters declared, %d expected\n", numParams(), kNumParams);
		// the threads read parameters: started once all are declared
		log_thread_ = std::thread([this] { log_loop(); });
		port_thread_ = std::thread([this] { port_loop(); });
	}

	// after a state or preset load (audio thread, before the next block): keep the loaded arpeggiator values
	// The host resets the plugin on a state load and when it restarts the audio stream; the MPC
	// does the latter on Stop (measured: the MIDI Log's FF markers, no MIDI message arrives). Both
	// mean "silence": the audio thread stops the arpeggiator, releases every key, sends the
	// Prophecy's All Notes Off and All Sound Off, and fades the output out (panic()).
	void reset() override
	{
		arp_pattern_ = -1;
		pattern_load_ = -1;
		panic_.store(true);
		log_marker(0xff, 0, 0);   // MIDI Log: the host reset the plugin (Stop, state or preset load)
	}

	void prepare(double sampleRate, int maxBlockSize) override
	{
		rs_.configure(kp::Synth::kSampleRate, sampleRate);
		scratchL_.assign(size_t(maxBlockSize) * 2 + 64, 0.0f);
		scratchR_.assign(size_t(maxBlockSize) * 2 + 64, 0.0f);
	}

	// A value the plugin changes itself (a controller's CC, NRPN or SysEx edits, the PE knobs, the MODEL and FOLLOW
	// helpers, Save and Capture coming back up): the MPC keeps its own copy of every parameter and does not read
	// ours back while a page is shown, so it is told with audioMasterAutomate, from the port thread (notify_host),
	// never the audio thread. The framework's writes (the host, a project, a program) do not come through here.
	void set(int i, float plain)
	{
		mpc::Plugin::set(i, plain);
		if (i >= 0 && i < kNumParams && !display_only(i))
			notify_[size_t(i) >> 5].fetch_or(1u << (i & 31), std::memory_order_relaxed);
	}

	// shown text, not values: not told to the host (it would write them into automation while recording)
	static bool display_only(int i)
	{
		return (i >= kMidiIn1 && i < kMidiIn1 + 3) || (i >= kFollowName1 && i < kFollowName1 + 16);
	}

	// port thread: tell the host about the values changed since the last call (once the host runs the plugin)
	void notify_host()
	{
		if (!running_.load(std::memory_order_acquire))
			return;
		for (size_t w = 0; w < notify_.size(); w++)
			for (std::uint32_t x = notify_[w].exchange(0, std::memory_order_relaxed), b = 0; x != 0; x >>= 1, b++)
				if (x & 1)
					notifyHostParameterChanged(int(w * 32 + b));
	}

	// Save and Capture back up after a press: a write of the plugin's own, not a press of the host's
	void own_reset(int i)
	{
		own_reset_.store(true, std::memory_order_relaxed);
		set(i, 0.0f);
		own_reset_.store(false, std::memory_order_relaxed);
	}

	void parameterChanged(int index, float plain) override
	{
		// Save (a knob on PLAY > MORPH) and Capture (a toggle): a press is the host's value going from below the
		// middle to above it. The plugin puts it back to 0 and tells the host; a host that keeps its own value
		// anyway sends the next steps of a turn from above the middle, which are no press.
		if ((index == kSave || index == kCapture) && !own_reset_.load(std::memory_order_relaxed))
		{
			auto &last = index == kSave ? host_save_ : host_capture_;
			if (last.exchange(plain) < 0.5f && plain >= 0.5f)
				(index == kSave ? save_req_ : capture_req_).store(true, std::memory_order_release);
			return;
		}
		if (index != kVolume)
			return;
		if (currentProgram() != ui_program_)
		{
			ui_program_ = currentProgram();
			revert_volume_.store(true);
		}
		else
			user_volume_.store(plain);
	}

	bool formatValue(int index, float plain, std::string &out) override
	{
		if (index >= kMidiIn1 && index < kMidiIn1 + 3)
		{
			const std::uint32_t m = midi_log_[size_t(index - kMidiIn1)].load(std::memory_order_relaxed);
			const int n = int(m >> 24);
			char b[16] = "-";
			if (n == 1) std::snprintf(b, sizeof b, "%02X", unsigned(m & 0xff));
			else if (n == 2) std::snprintf(b, sizeof b, "%02X %02X", unsigned(m & 0xff), unsigned((m >> 8) & 0xff));
			else if (n == 3) std::snprintf(b, sizeof b, "%02X %02X %02X", unsigned(m & 0xff), unsigned((m >> 8) & 0xff), unsigned((m >> 16) & 0xff));
			else if (n == 4) std::snprintf(b, sizeof b, "%02X %02X %02X ..", unsigned(m & 0xff), unsigned((m >> 8) & 0xff), unsigned((m >> 16) & 0xff));   // SysEx
			out = b;
			return true;
		}
		if (index >= kModelCtl1 && index < kModelCtl1 + 32)
		{
			const int s = (index - kModelCtl1) / 16, k = (index - kModelCtl1) % 16;
			const int os = shown_oscset_.load(std::memory_order_relaxed);
			const int m = os < 0 ? 0 : kp::prm::model_of(os, s + 1);
			const int t = m > 0 && m < 8 ? helper_target_[s][m][k] : -1;
			out = t >= 0 ? kp::prm::text(kp::prm::kDefs[t], raw_of(t)) : "-";
			return true;
		}
		if (index == kSave)   // the last file written (Save comes back to 0 after a press)
		{
			const int n = saved_number_.load();
			char b[24] = "Save";
			if (n > 0)
				std::snprintf(b, sizeof b, "Saved %03d", n);
			else if (n < 0)
				std::snprintf(b, sizeof b, "Not saved");
			out = b;
			return true;
		}
		if (index == kMorph)
		{
			out = std::to_string(int(std::lround(plain))) + "%";
			return true;
		}
		if (index == kMorphTo)   // Capture 1-4 (and whether it holds a sound), then the programs by name
		{
			const int v = int(std::lround(plain));
			if (v < kCaptures)
				out = "Capture " + std::to_string(v + 1) + (read_captures()[size_t(v)].base >= 0 ? "" : " -");
			else
				out = v - kCaptures < synth_.program_count() ? synth_.program_name(v - kCaptures) : "-";
			return true;
		}
		if (index >= kFollowCtl1 && index < kFollowCtl1 + 16)   // the followed control's own text
		{
			const int t = page_target(getInt(kFollowPage), index - kFollowCtl1);
			out = t >= 0 ? displayText(t) : "";
			return true;
		}
		if (index >= kFollowName1 && index < kFollowName1 + 16)   // its label: page * 8 + model
		{
			const int code = int(std::lround(plain)), p = code / 8, m = code % 8, k = index - kFollowName1;
			const char *s = nullptr;
			if (p >= 0 && p < kPageCount)
				s = kPageModelSlot[p] > 0 ? kModelLabels[kPageModelSlot[p] - 1][m][k] : kPageLabels[p][k];
			out = s != nullptr ? s : "";
			return true;
		}
		if (index == kLoad)
		{
			char b[16];
			std::snprintf(b, sizeof b, "%.0f/%.0f%%", avg_load_, worst_load_);   // average / peak
			out = b;
			return true;
		}
		const int i = index - kFirstProgParam;
		if (i >= 0 && i < kp::prm::kCount && kp::prm::kDefs[i].fmt != kp::prm::Fmt::Choice)
		{
			out = kp::prm::text(kp::prm::kDefs[i], int(std::lround(plain)));
			return true;
		}
		if (index == kArpVelocity && (std::lround(plain) == kp::Arp::kVelKey || std::lround(plain) == kp::Arp::kVelStep))
		{
			out = std::lround(plain) == kp::Arp::kVelKey ? "Key" : "Step";
			return true;
		}
		if (index == kPatTone && std::lround(plain) == kp::Arp::kLoop)
		{
			out = "Loop";
			return true;
		}
		if (index == kPatGate && std::lround(plain) == 0)
		{
			out = "Off";
			return true;
		}
		if (index == kArpGate && std::lround(plain) == kp::Arp::kGateStep)
		{
			out = "Step";
			return true;
		}
		if (index == kArpZoneLo || index == kArpZoneHi)
		{
			static const char *const n[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };
			const int v = int(std::lround(plain));
			char b[16];
			std::snprintf(b, sizeof b, "%s%d", n[v % 12], v / 12 - 1);
			out = b;
			return true;
		}
		if (index == kTranspose)
		{
			char b[16];
			std::snprintf(b, sizeof b, "%+d", int(std::lround(plain)));
			out = b;
			return true;
		}
		return false;
	}

	// version 2: version, program the edits are relative to, the loaded program's Performance Editor
	// Define (80 bytes), the 10 arpeggio patterns (10 x 128)
	static constexpr size_t kExtraV2 = 8 + 80 + 10 * 128;
	// then (0.3) Morph's captures: "CAPT", and per slot its program (int32, -1 none) and the raw values (int16 each)
	static constexpr size_t kCaptureBytes = 4 + size_t(kCaptures) * (4 + 2 * size_t(kp::prm::kCount));
	void saveExtraState(std::vector<uint8_t> &out) override
	{
		const int pending = restore_program_.load();
		const int32_t v[2] = { 2, pending >= 0 ? pending : applied_program_ };
		out.resize(kExtraV2 + kCaptureBytes);
		std::memcpy(out.data(), v, sizeof v);
		const auto caps = captures_staged_.load() ? staged_captures_ : read_captures();
		std::uint8_t *c = out.data() + kExtraV2;
		std::memcpy(c, "CAPT", 4);
		c += 4;
		for (const Capture &k : caps)
		{
			std::memcpy(c, &k.base, 4);
			std::memcpy(c + 4, k.raw.data(), 2 * k.raw.size());
			c += 4 + 2 * k.raw.size();
		}
		if (staged_valid_.load())   // a loaded state not yet applied by the audio thread: save that one
		{
			std::memcpy(out.data() + 8, staged_extra_.data(), staged_extra_.size());
			return;
		}
		for (int k = 0; k < 80; k++)
			out[8 + size_t(k)] = std::uint8_t(synth_.program_extra(444 + k));
		for (int i = 0; i < 10; i++)
			std::memcpy(&out[88 + 128 * size_t(i)], pattern_bytes_[size_t(i)].data(), 128);
	}

	void loadExtraState(const uint8_t *data, size_t size) override
	{
		int32_t v[2] = {};
		if (size >= sizeof v)
		{
			std::memcpy(v, data, sizeof v);
			if (v[0] == 2 && size >= kExtraV2)
			{
				std::memcpy(staged_extra_.data(), data + 8, kExtraV2 - 8);
				staged_valid_.store(true);
			}
			if ((v[0] == 1 || v[0] == 2) && v[1] >= 0)
				restore_program_.store(v[1]);
			std::array<Capture, kCaptures> caps{};   // none in an older project: the slots are empty
			if (v[0] == 2 && size >= kExtraV2 + kCaptureBytes && std::memcmp(data + kExtraV2, "CAPT", 4) == 0)
			{
				const std::uint8_t *c = data + kExtraV2 + 4;
				for (Capture &k : caps)
				{
					std::memcpy(&k.base, c, 4);
					std::memcpy(k.raw.data(), c + 4, 2 * k.raw.size());
					c += 4 + 2 * k.raw.size();
				}
			}
			staged_captures_ = caps;
			captures_staged_.store(true);
		}
	}

	void process(mpc::ProcessContext &ctx) override
	{
		if (!ok_)
			return;
		running_.store(true, std::memory_order_release);
		const auto t_start = std::chrono::steady_clock::now();   // Engine Load: this whole block
		// Voices: as many as have loaded (the rest join as they arrive); the voices added are
		// brought up to date after this block's edits (resync_voices), the others play on
		const int voices = getInt(kVoices), voices_before = synth_.voices();
		if (voices != voices_before)
			synth_.set_voices(voices);
		const int first_added = synth_.voices() > voices_before ? voices_before : 0;
		log_on_.store(getBool(kMidiLog), std::memory_order_relaxed);
		synth_.set_idle_sleep(getBool(kIdleSleep));
		log_transport(ctx.transport);
		if (panic_.exchange(false))
			panic();
		if (ctx.sampleRate > 0)
			log_rate_.store(ctx.sampleRate);
		const int restore = restore_program_.exchange(-1);
		if (restore >= 0)
		{
			load_hold_ = int(0.5 * (ctx.sampleRate > 0 ? ctx.sampleRate : 44100.0));   // Engine Load keeps its value for 0.5 s
			host_program_ = currentProgram();
			load_program(restore, true);            // project: program, then its edited values
			if (staged_valid_.exchange(false))      // and its Define edits and arpeggio patterns
			{
				for (int k = 0; k < 80; k++)
					synth_.set_program_extra(444 + k, staged_extra_[size_t(k)]);
				for (int i = 0; i < 10; i++)
				{
					std::memcpy(pattern_bytes_[size_t(i)].data(), &staged_extra_[80 + 128 * size_t(i)], 128);
					arp_patterns_[size_t(i)] = kp::Arp::PatternData::from_bytes(pattern_bytes_[size_t(i)].data());
				}
				pe_refresh_ = pat_refresh_ = true;
			}
		}
		else if (currentProgram() != host_program_)
		{
			host_program_ = currentProgram();       // preset chosen on the host
			load_program(host_program_, false);     // the program's own values
		}
		if (revert_volume_.exchange(false))
			set(kVolume, user_volume_.load());      // the master volume is not part of a program
		if (captures_staged_.exchange(false))       // a project's captures (loadExtraState)
			write_captures(staged_captures_);
		model_helpers_in();
		follow_helpers_in();
		morph_update(ctx.numFrames);
		sync_edits();
		sync_controllers();
		model_helpers_out();
		follow_helpers_out();
		if (first_added > 0)
			resync_voices(first_added);
		update_arp();
		port_messages();
		sysex_messages();
		for (int e = 0; e < ctx.numMidiEvents; ++e)
			handle(ctx.midi[e]);
		{
			const auto &t = ctx.transport;
			const double tempo = t.valid && t.tempoValid ? t.bpm : 0.0;
			const double ppq = t.valid && t.playing && t.ppqValid ? t.ppqPos : -1.0;
			arp_.run(arp_set_, ctx.numFrames, ctx.sampleRate > 0 ? ctx.sampleRate : 44100.0, tempo, ppq, [this](const kp::Arp::Out &o) {
				if (o.on) synth_.note_on(o.note, o.velocity);
				else synth_.note_off(o.note, o.velocity);
			});
		}

		const int n = ctx.numFrames;
		frames_ += std::uint64_t(n > 0 ? n : 0);   // MIDI Log time base
		int need = rs_.needed(n);
		while (need > 0)
		{
			const int chunk = need < int(scratchL_.size()) ? need : int(scratchL_.size());
			synth_.render(scratchL_.data(), scratchR_.data(), chunk);
			rs_.push(scratchL_.data(), scratchR_.data(), chunk);
			need -= chunk;
		}
		float *L = ctx.outputs[0];
		float *R = ctx.numOutputs > 1 ? ctx.outputs[1] : nullptr;
		rs_.pull(L, R ? R : scratchR_.data(), n);
		// Volume, then a soft knee above 0.85 so overloads round off instead of clipping hard
		// (the same output stage as the Windows test app).
		const float g = std::pow(10.0f, get(kVolume) / 20.0f);
		auto knee = [](float v) {
			const float a = std::fabs(v);
			return a > 0.85f ? std::copysign(0.85f + 0.15f * std::tanh((a - 0.85f) / 0.15f), v) : v;
		};
		if (gate_ == 1.0f && gate_target_ == 1.0f)
			for (int i = 0; i < n; i++)
			{
				L[i] = knee(L[i] * g);
				if (R) R[i] = knee(R[i] * g);
			}
		else
		{
			// Stop fade (down over kFadeMs, back up over 2 ms at the next note)
			const double sr = ctx.sampleRate > 0 ? ctx.sampleRate : 44100.0;
			const float down = float(1000.0 / (kFadeMs * sr)), up = float(1000.0 / (2.0 * sr));
			for (int i = 0; i < n; i++)
			{
				gate_ = gate_target_ > gate_ ? std::min(gate_target_, gate_ + up) : std::max(gate_target_, gate_ - down);
				L[i] = knee(L[i] * g * gate_);
				if (R) R[i] = knee(R[i] * g * gate_);
			}
			// faded out: what the engine still plays is not heard, so it may sleep (1 s from here)
			synth_.set_muted(gate_target_ == 0.0f && gate_ == 0.0f);
		}
		// Engine Load: time spent in this block / the block's real-time length (one core), as a
		// running average (about 1 s) and a decaying peak; the value changes so the screen redraws
		if (n > 0 && ctx.sampleRate > 0)
		{
			const double used = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
			const double pct = 100.0 * used * ctx.sampleRate / n;
			if (load_hold_ > 0)   // a project / state load reloads the program: that spike is not the engine's load
				load_hold_ -= n;
			else
			{
				avg_load_ += (pct - avg_load_) * std::min(1.0, n / ctx.sampleRate);
				worst_load_ = pct > worst_load_ ? pct : worst_load_ - (worst_load_ - avg_load_) * std::min(1.0, n / (3.0 * ctx.sampleRate));
				set(kLoad, float(avg_load_ < 100.0 ? avg_load_ : 100.0));
			}
			// MIDI Log: one load line per second (exact over that second, the log thread writes it)
			acc_used_ += used;
			acc_real_ += n / ctx.sampleRate;
			acc_peak_ = pct > acc_peak_ ? pct : acc_peak_;
			if (synth_.sleeping())
				acc_asleep_ += n / ctx.sampleRate;
			if (acc_real_ >= 1.0)
			{
				pub_avg_.store(100.0 * acc_used_ / acc_real_, std::memory_order_relaxed);
				pub_peak_.store(acc_peak_, std::memory_order_relaxed);
				pub_asleep_.store(100.0 * acc_asleep_ / acc_real_, std::memory_order_relaxed);
#if defined(__linux__)
				pub_cpu_.store(sched_getcpu(), std::memory_order_relaxed);   // which core runs the audio
#endif
				pub_time_.store(double(frames_) / ctx.sampleRate, std::memory_order_relaxed);
				pub_seq_.fetch_add(1, std::memory_order_release);
				acc_used_ = acc_real_ = acc_peak_ = acc_asleep_ = 0;
			}
		}
	}

private:
	static int osc_set_index()
	{
		static const int i = kp::prm::index_of(kp::prm::kOscSetId);
		return i;
	}
	// plugin plain value <-> Prophecy raw value
	static float plain_of(int i, int raw)
	{
		const kp::prm::Def &d = kp::prm::kDefs[i];
		raw = raw < d.lo ? d.lo : (raw > d.hi ? d.hi : raw);
		return float(d.fmt == kp::prm::Fmt::Choice ? raw - d.base : raw);
	}
	int raw_of(int i) const
	{
		const kp::prm::Def &d = kp::prm::kDefs[i];
		const int v = int(std::lround(get(kFirstProgParam + i)));
		return d.fmt == kp::prm::Fmt::Choice ? v + d.base : v;
	}

	void load_program(int p, bool keep_values)
	{
		if (p < 0 || p >= synth_.program_count())
			return;
		if (synth_.layer())
			synth_.set_layer(false);   // Morph's second layer starts again with the next block
		applied_program_ = p;
		helpers_fresh_ = true;   // the model helpers take the program's values, nothing is written back this block
		restoring_ = keep_values;
		// the values below are not told to the host (mpc::Plugin::set): it picked the program or restored the
		// project, and reads them itself
		synth_.program(p);
		synth_.midi_cc(1, mod_);
		for (int i = 0; i < kp::prm::kCount; i++)
		{
			baseline_[i] = preset_raw_[p][i];
			if (!keep_values)
				mpc::Plugin::set(kFirstProgParam + i, plain_of(i, baseline_[i]));
		}
		porta_ = synth_.program_porta(p);
		if (!keep_values)
			mpc::Plugin::set(kPorta, porta_ ? 1.0f : 0.0f);
		// Performance Editor: the engine now has the program's set switches and stored knob positions.
		// The knobs show, and the engine takes as its knob positions without applying anything (the
		// sound stays the program's), the positions that agree best with the program's own values
		// (Synth::program_knob_match): the stored ones need not (the V55 applies a knob's sets only
		// when it moves), so a first move from them would jump. A restored project then moves them
		// to its saved values, again without applying them (sync_edits).
		const kp::pe::Program &pe = preset_perf_[p];
		for (int k = 0; k < kp::pe::kKnobs; k++)
		{
			knob_pos_[k] = pe.valid ? pe.knob[k] : 0;
			synth_.set_perf_position(k, knob_pos_[k]);
			if (!keep_values)
				mpc::Plugin::set(kKnob1 + k, float(knob_pos_[k]));
		}
		for (int s = 0; s < kp::pe::kSets; s++)
		{
			pe_on_[s] = pe.valid && ((pe.sw >> s) & 1);
			if (!keep_values)
				mpc::Plugin::set(kPeSw1 + s, pe_on_[s] ? 1.0f : 0.0f);
		}
		for (int k = 0; k < 9; k++)
		{
			ca_shown_[k] = preset_assign_[p][k];
			if (!keep_values)
				mpc::Plugin::set(kCtlAssign1 + k, float(ca_shown_[k]));
		}
		ctl_sent_.fill(0);   // the program change set the assigned controllers to 0: re-send the positions
		pe_refresh_ = true;   // the Define editor shows the new program's slot
		update_models();
	}

	// A Performance Editor knob moved (parameter, Q-Link or MIDI CC19..23): the engine applies the
	// knob's PE sets, and the edited parameters show their new values.
	void knob_moved(int k, int v)
	{
		knob_pos_[k] = v;
		kp::pe::Edit e[kp::pe::kSets];
		const int n = synth_.perf_knob(k, v, e);
		for (int i = 0; i < n; i++)
		{
			baseline_[e[i].index] = e[i].value;
			set(kFirstProgParam + e[i].index, plain_of(e[i].index, e[i].value));
		}
	}

	// NRPN arpeggiator / PE switch changes (Parameter Guide 2-1), as parameter changes.
	void apply_nrpn(const kp::Synth::Nrpn &n)
	{
		auto sw = [&](int index) {
			const bool on = n.step != 0 ? n.step > 0 : n.value >= 0x40;
			set(index, on ? 1.0f : 0.0f);
		};
		auto step = [&](int index, int lo, int hi, int value) {
			const int v = n.step != 0 ? getInt(index) + n.step : value;
			if (v >= lo && v <= hi)
				set(index, float(v));
		};
		switch (n.number)
		{
		case 1: step(kArpPattern, 0, 9, n.value); break;   // 0..4 preset patterns, 5..9 PAT1-5
		case 2: sw(kArpOn); break;
		case 3: step(kArpOctave, 1, 4, n.value + 1); break;
		case 4: sw(kArpLatch); break;
		case 5: sw(kArpKeySync); break;
		case 6: case 7: case 8: case 9:
		{
			const int s = n.number - 6;   // the engine has switched it already
			pe_on_[s] = synth_.pe_switch_on(s);
			set(kPeSw1 + s, pe_on_[s] ? 1.0f : 0.0f);
			break;
		}
		default: break;
		}
	}

	// the parameter control k (0..15) of page p edits (-1: none); on MODEL > OSC1 / OSC2 the one the slot's
	// active model has there, as the page's helper does
	int page_target(int p, int k) const
	{
		if (p < 0 || p >= kPageCount || k < 0 || k > 15)
			return -1;
		int i = page_param_[p][k];
		if (i >= kModelCtl1 && i < kModelCtl1 + 32)
		{
			const int t = model_target((i - kModelCtl1) / 16, (i - kModelCtl1) % 16);
			i = t < 0 ? -1 : kFirstProgParam + t;
		}
		return i;
	}

	// MIDI CC 102-117 turn the 16 controls of a skin page (row by row from the top left), CC 118 picks the
	// page (0 = PLAY > PERF, in the skin's order: kPageNames), CC 119 sets CC Mode (0 Absolute, 1 Rel 64,
	// 2 Rel 2s). Grid g 0 (A: the track, or the own port on any channel but 2) turns Grid A Page, 1 (B: the
	// own port, channel 2) Grid B Page; PLAY > FOLLOW then shows that page. The Prophecy routes only
	// CC#0-95, so no program hears these; they do not reach the engine.
	void grid_cc(int g, int cc, int v)
	{
		const int page = g == 0 ? kGridAPage : kGridBPage;
		if (cc == kCcPage)
		{
			const int p = std::min(v, kPageCount - 1);
			set(page, float(p));
			set(kFollowPage, float(p));
			return;
		}
		if (cc == kCcModeCc)
		{
			if (v <= kRel2s)
				set(kCcMode, float(v));
			return;
		}
		const int p = getInt(page), i = page_target(p, cc - kCcFirst);
		if (i < 0)
			return;
		set(kFollowPage, float(p));
		const int mode = getInt(kCcMode);
		if (mode == kAbsolute)
			set(i, cc_plain(param(i), v));
		else
		{
			const int d = mode == kRel64 ? v - 64 : (v < 64 ? v : v - 128);   // steps, + up
			if (d != 0)
				set(i, cc_step(param(i), get(i), d));
		}
	}

	// d relative steps from plain value x: one step is one number, one choice, or 1/127 of a continuous
	// range; a switch turns on going up and off going down
	static float cc_step(const mpc::Param &p, float x, int d)
	{
		using K = mpc::Param::Kind;
		if (p.kind == K::Bool)
			return d > 0 ? 1.0f : 0.0f;
		if (p.kind == K::Choice)
			return float(std::clamp(int(std::lround(x)) + d, 0, std::max(0, int(p.choices.size()) - 1)));
		if (p.kind == K::Int)
			return std::clamp(std::round(x) + float(d), p.min, p.max);
		return std::clamp(x + float(d) * (p.max - p.min) / 127.0f, p.min, p.max);
	}

	// a CC value 0..127 across a parameter's range: a range around 0 has 0 at 64 (as a bipolar wheel),
	// a choice list takes equal shares, a switch is on from 64
	static float cc_plain(const mpc::Param &p, int v)
	{
		using K = mpc::Param::Kind;
		if (p.kind == K::Bool)
			return v >= 64 ? 1.0f : 0.0f;
		if (p.kind == K::Choice)
		{
			const int n = int(p.choices.size());
			return float(std::clamp(v * n / 128, 0, n > 0 ? n - 1 : 0));
		}
		float x;
		if (p.min < 0.0f && p.max > 0.0f)
			x = v >= 64 ? p.max * float(v - 64) / 63.0f : p.min * float(64 - v) / 64.0f;
		else
			x = p.min + (p.max - p.min) * float(v) / 127.0f;
		return p.kind == K::Int ? std::round(x) : x;
	}

	// Morph: the value engine A (the voices you play) gets for parameter i, from your value a and the target's b
	// at Morph m. Numbers glide (a + (b - a) m). A second layer of voices (morph_update) runs the target when the
	// OSC Sets differ or a chain switch does: the two engines share one blend of their oscillators
	// (PolySynth::render_layered), each takes it through its own mixer, filters, amps and effects, and the two
	// outputs crossfade. An oscillator slot whose model differs between the two sounds crossfades in that
	// blend, its models' parameters staying with their engine; a slot with the same model, the sub and the
	// noise come from engine A, their parameters gliding. The switches that reach the oscillator DSP
	// (osc_switch) switch at 50% in A, so that at 100% A's oscillators are the target's (its sub sample for
	// sample, measured); the second engine keeps all of the target's switches; the chain switches stay yours in
	// A, and the output crossfade blends them. One engine (same OSC Set, no chain switch differing; or no spare
	// voice, Voices above 4): every switch switches at 50%, and differing models stay yours.
	static int glide(int a, int b, float m) { return int(std::lround(float(a) + float(b - a) * m)); }
	// a switch whose setting reaches the oscillator DSP (measured on programs 0 and 21: OSC1 / OSC2's pitch LFO
	// and modulation selects, Sub Source and Wave, the LFOs' wave, mode and source selects, the bend steps; the
	// rest of VOICE, LFO and BEND taken with them, and the models'). The others (mixer, wave shapers, filters,
	// amps, distortion / wah, delay / reverb, EQ) leave DSP1's outputs as they are (DlyRev Sel, switched, only
	// shifts the oscillators' phase).
	static bool osc_switch(int i)
	{
		static const std::array<bool, kp::prm::kCount> t = [] {
			std::array<bool, kp::prm::kCount> s{};
			static const char *const osc[] = { "VOICE", "LFO1", "LFO2", "LFO3", "LFO4", "BEND", "OSC", "OSC1", "OSC2", "SUB/NOISE", "PITCH EG" };
			for (int k = 0; k < kp::prm::kCount; k++)
			{
				const kp::prm::Def &d = kp::prm::kDefs[k];
				s[size_t(k)] = d.model != kp::prm::kNone;
				for (const char *n : osc)
					s[size_t(k)] = s[size_t(k)] || !std::strcmp(d.section, n);
			}
			return s;
		}();
		return t[size_t(i)];
	}
	// DlyRev Sel (the delay / reverb effect type): switched, the H8 reloads the effects DSP and a held note ends
	// (morph_return probe: programs 0 -> 2, 0 -> 5, 5 -> 21). Morph never switches it in engine A; the second
	// engine has the target's, and the output crossfade blends the two.
	static int dlyrev_sel()
	{
		static const int i = [] {
			for (int k = 0; k < kp::prm::kCount; k++)
				if (!std::strcmp(kp::prm::kDefs[k].name, "DlyRev Sel"))
					return k;
			return -1;
		}();
		return i;
	}
	// a chain switch (not osc_switch) differs between the sound you play and the target
	bool chains_differ() const
	{
		for (int i = 0; i < kp::prm::kCount; i++)
			if (kp::prm::kDefs[i].fmt == kp::prm::Fmt::Choice && !osc_switch(i) && raw_of(i) != target_raw_[size_t(i)])
				return true;
		return false;
	}
	// slot s has different models in the two sounds (so two oscillators crossfade there)
	bool slot_differs(int s) const
	{
		const int os = osc_set_index();
		return kp::prm::model_of(raw_of(os), s) != kp::prm::model_of(target_raw_[size_t(os)], s);
	}
	int engine_a_value(int i) const
	{
		const int a = raw_of(i);
		if (morph_m_ <= 0.0f || target_base_ < 0)
			return a;
		const kp::prm::Def &d = kp::prm::kDefs[i];
		const bool choice = d.fmt == kp::prm::Fmt::Choice, model = d.model != kp::prm::kNone;
		const int b = target_raw_[size_t(i)];
		if (i == osc_set_index())
			return a;
		if (model && slot_differs(d.slot))
			return a;
		if (i == dlyrev_sel())   // switching it reloads the effects DSP and ends a held note (measured): always yours
			return a;
		if (choice)
			return (synth_.layer() && !osc_switch(i)) || morph_m_ < 0.5f ? a : b;
		return glide(a, b, morph_m_);
	}
	// the second layer's: every switch and its differing models' parameters the target's, the numbers as A has them
	int engine_b_value(int i) const
	{
		const kp::prm::Def &d = kp::prm::kDefs[i];
		if (d.fmt == kp::prm::Fmt::Choice || (d.model != kp::prm::kNone && slot_differs(d.slot)))
			return target_raw_[size_t(i)];
		return engine_a_value(i);
	}

	// Save: the sound you play as a 535-byte Prophecy program dump (Parameter Guide 2-4): the loaded program's
	// dump, every parameter's value in the record (OSC Set first: the oscillator models share their slot's
	// bytes, so only the active models' parameters are written), the program's Controller Assignment and
	// Performance Editor data as edited, and the name "Prophetic". Into save_buf_ for the log thread.
	void save_program()
	{
		if (save_pending_.load(std::memory_order_acquire) || applied_program_ < 0)
			return;   // the last one is still being written
		auto &d = save_buf_;
		if (!synth_.program_dump(applied_program_, d.data()))
			return;
		kp::prm::Record r{};
		std::memcpy(r.data(), d.data(), r.size());
		const int os = osc_set_index();
		kp::prm::put(r, kp::prm::kDefs[os], raw_of(os));
		for (int i = 0; i < kp::prm::kCount; i++)
			if (i != os && kp::prm::active(r, kp::prm::kDefs[i]))
				kp::prm::put(r, kp::prm::kDefs[i], raw_of(i));
		static const char name[16] = { 'P', 'r', 'o', 'p', 'h', 'e', 't', 'i', 'c', ' ', ' ', ' ', ' ', ' ', ' ', ' ' };
		std::memcpy(r.data(), name, 16);
		std::memcpy(d.data(), r.data(), r.size());
		for (int o = kp::Synth::kExtraFirst; o <= kp::Synth::kExtraLast; o++)
			d[size_t(o)] = std::uint8_t(synth_.program_extra(o));
		save_pending_.store(true, std::memory_order_release);
	}

	// the log thread: the dump as a Current Program Data Dump file, the next free Content/User/Prophetic_NNN.syx
	void write_saved_program()
	{
		namespace fs = std::filesystem;
		const fs::path dir = fs::path(mpc::contentFolder()) / "User";
		std::error_code ec;
		fs::create_directories(dir, ec);
		const auto m = kp::syx::current_program_dump(save_buf_.data());
		for (int n = 1; n <= 999; n++)
		{
			char file[32];
			std::snprintf(file, sizeof file, "Prophetic_%03d.syx", n);
			const fs::path path = dir / file;
			if (fs::exists(path, ec))
				continue;
			if (std::FILE *f = std::fopen(path.string().c_str(), "wb"))
			{
				const bool ok = std::fwrite(m.data(), 1, m.size(), f) == m.size();
				std::fclose(f);
				saved_number_.store(ok ? n : -1);
			}
			else
				saved_number_.store(-1);
			break;
		}
		save_pending_.store(false, std::memory_order_release);
	}

	// Morph, each block before the edits go out: Capture, the target, the second layer and its gains
	void morph_update(int frames)
	{
		if (save_req_.exchange(false, std::memory_order_acquire))   // a press (parameterChanged): the sound you play into a SysEx file (written by the log thread)
		{
			own_reset(kSave);
			save_program();
		}
		const int os = osc_set_index();
		if (capture_req_.exchange(false, std::memory_order_acquire))   // the sound you play into the capture slot Morph To shows (a program: Capture 1)
		{
			own_reset(kCapture);
			const int to = getInt(kMorphTo), slot = to < kCaptures ? to : 0;
			auto c = captures_;
			c[size_t(slot)].base = applied_program_;
			for (int i = 0; i < kp::prm::kCount; i++)
				c[size_t(slot)].raw[size_t(i)] = std::int16_t(raw_of(i));
			write_captures(c);
			if (to != slot)
				set(kMorphTo, float(slot));
		}
		const int to = getInt(kMorphTo);
		const std::uint32_t seq = capture_seq_.load(std::memory_order_relaxed);
		bool retarget = false;
		const int nv0 = synth_.voices();
		// a new target; while the second layer still takes in the last one's program (a quick turn of Morph To),
		// the newest waits for it: the programs passed over are never sent
		if ((to != target_key_ || (to < kCaptures && seq != target_seq_)) && !(synth_.layer() && synth_.queued_bytes(nv0, 2 * nv0) > 0))
		{
			target_key_ = to;
			target_seq_ = seq;
			target_base_ = -1;
			if (to < kCaptures)
			{
				const Capture &c = captures_[size_t(to)];
				if (c.base >= 0 && c.base < synth_.program_count())
				{
					target_base_ = c.base;
					for (int i = 0; i < kp::prm::kCount; i++)
						target_raw_[size_t(i)] = c.raw[size_t(i)];
				}
			}
			else if (to - kCaptures < synth_.program_count())
			{
				target_base_ = to - kCaptures;
				for (int i = 0; i < kp::prm::kCount; i++)
					target_raw_[size_t(i)] = preset_raw_[size_t(target_base_)][size_t(i)];
			}
			retarget = synth_.layer();   // the second layer takes the new program below, without stopping first
		}
		morph_m_ = float(getInt(kMorph)) / 100.0f;
		morph_same_set_ = target_base_ >= 0 && target_raw_[size_t(os)] == raw_of(os);
		const bool chains = target_base_ >= 0 && chains_differ();   // two chains to blend (else A's alone is heard)
		const bool want = target_base_ >= 0 && (!morph_same_set_ || chains) && morph_m_ > 0.0f;
		if (want && !synth_.layer() && synth_.set_layer(true))
			start_layer();
		else if (!want && synth_.layer())
			synth_.set_layer(false);   // its notes released, faded out over 20 ms
		else if (want && retarget)
			start_layer();   // a program change ends a held note (measured): the held keys start again right behind it
		if (!synth_.layer())
			return;
		// the oscillator lanes (OSC1, OSC2, sub, noise): a slot whose models differ crossfades at equal power
		// (two different oscillators); the rest is engine A's alone, its parameters gliding. The outputs: with a
		// chain switch differing, linearly (the two chains take the same signal), else engine A's alone
		const float h = morph_m_ * 1.5707963f;
		const float c = morph_m_ >= 1.0f ? 0.0f : std::cos(h), sn = morph_m_ >= 1.0f ? 1.0f : std::sin(h);   // 100%: the target's alone
		const bool x1 = slot_differs(1), x2 = slot_differs(2);
		const float m = morph_m_ > 1.0f ? 1.0f : morph_m_;
		// The second layer is silent while it takes in a program (start_layer) and for 30 ms after its last byte:
		// its oscillator outputs, which your filters take, jump when the firmware loads a program (measured: a step
		// of 0.458 against the sounds' own 0.007). The new program's note starts about 0.1 s after the last byte.
		if (synth_.queued_bytes(synth_.voices(), 2 * synth_.voices()) > 0)
			b_settle_ = 0;
		else if (b_settle_ < kSettleFrames)
			b_settle_ += frames;
		const float b_on = b_settle_ >= kSettleFrames ? 1.0f : 0.0f;
		const float ga[5] = { x1 ? c : 1.0f, x2 ? c : 1.0f, 1.0f, 1.0f, chains ? 1.0f - m : 1.0f };
		const float gb[5] = { x1 ? sn * b_on : 0.0f, x2 ? sn * b_on : 0.0f, 0.0f, 0.0f, chains ? m * b_on : 0.0f };
		synth_.set_layer_gains(ga, gb);
		const int nv = synth_.voices();
		synth_.only(nv, 2 * nv);
		for (int i = 0; i < kp::prm::kCount; i++)
		{
			if (i == os)
				continue;
			const int v = engine_b_value(i);
			if (v == b_baseline_[size_t(i)])
				continue;
			b_baseline_[size_t(i)] = v;
			if (synth_.param_active(i))
				synth_.set_param(i, v);
		}
		synth_.only_from(0);
	}

	// the second layer's voices take the target: its program (and OSC Set), what is not part of a program as the
	// voices you play have it, their controllers, and the keys held now (at about 0 gain: no click)
	void start_layer()
	{
		b_settle_ = 0;   // silent until its program has arrived (morph_update)
		const int nv = synth_.voices(), os = osc_set_index();
		synth_.only(nv, 2 * nv);
		synth_.program(target_base_);
		for (int i = 0; i < kp::prm::kCount; i++)
			b_baseline_[size_t(i)] = preset_raw_[size_t(target_base_)][size_t(i)];
		if (target_raw_[size_t(os)] != b_baseline_[size_t(os)])   // a capture whose OSC Set is not its program's
		{
			synth_.set_param(os, target_raw_[size_t(os)]);
			for (int i = 0; i < kp::prm::kCount; i++)
				b_baseline_[size_t(i)] = synth_.param(i);
		}
		if (transpose_ >= -12 && transpose_ <= 12)
			synth_.set_transpose(transpose_);
		if (transpose_pos_ >= 0)
			synth_.set_transpose_position(transpose_pos_);
		if (master_tune_ >= -100 && master_tune_ <= 100)
			synth_.set_master_tune(master_tune_);
		if (dlyrev_ >= 0)
			synth_.set_delay_reverb(dlyrev_ != 0);
		for (int k = 0; k < 12; k++)
			if (user_scale_[k] != 0 && user_scale_[k] >= -100 && user_scale_[k] <= 100)
				synth_.set_user_scale(1, k, user_scale_[k]);
		for (int k = 0; k < 128; k++)
			if (user_scale2_[k] != 0 && user_scale2_[k] >= -100 && user_scale2_[k] <= 100)
				synth_.set_user_scale(2, k, user_scale2_[k]);
		for (int k = 0; k < kp::pe::kKnobs; k++)
			if (knob_ctl_[k] >= 0)
				synth_.set_knob_assign(k, knob_ctl_[k]);
		for (int k = 0; k < 9; k++)
			synth_.set_program_extra(kp::Synth::kExtraFirst + k, ca_shown_[k]);
		synth_.midi_cc(65, porta_ ? 127 : 0);
		synth_.only_from(0);
		synth_.match_controllers(nv);
		for (int n = 0; n < 128; n++)
			if (held_[n])
				synth_.layer_note_on(n, note_vel_[size_t(n)] ? note_vel_[size_t(n)] : 100);
	}

	// the captures, written by the audio thread under a sequence lock (odd while writing) so the state save
	// (another thread) copies a whole set
	void write_captures(const std::array<Capture, kCaptures> &c)
	{
		capture_seq_.fetch_add(1, std::memory_order_acq_rel);
		captures_ = c;
		capture_seq_.fetch_add(1, std::memory_order_acq_rel);
	}
	std::array<Capture, kCaptures> read_captures() const
	{
		for (;;)
		{
			const std::uint32_t a = capture_seq_.load(std::memory_order_acquire);
			if (a & 1u)
				continue;
			const auto c = captures_;
			std::atomic_thread_fence(std::memory_order_acquire);
			if (capture_seq_.load(std::memory_order_relaxed) == a)
				return c;
		}
	}

	// Transpose with Transp Pos Post-KBD: the notes Prophetic receives are its keyboard, so they move before
	// the arpeggiator and the engine (the engine moves only Pre-TG, as the Prophecy's tone generator does)
	int keyboard_shift() const { return getInt(kTransposePos) == 0 ? getInt(kTranspose) : 0; }

	// a parameter's value as an absolute CC value (cc_plain the other way): what the grids' LED rings show
	static int cc_abs(const mpc::Param &p, float x)
	{
		using K = mpc::Param::Kind;
		if (p.kind == K::Bool)
			return x >= 0.5f ? 127 : 0;
		float v = 0.0f;
		if (p.kind == K::Choice)
		{
			const int n = int(p.choices.size());
			v = n > 1 ? std::clamp(x, 0.0f, float(n - 1)) * 127.0f / float(n - 1) : 0.0f;
		}
		else if (p.min < 0.0f && p.max > 0.0f)
			v = x >= 0.0f ? 64.0f + 63.0f * x / p.max : 64.0f - 64.0f * x / p.min;
		else if (p.max > p.min)
			v = 127.0f * (x - p.min) / (p.max - p.min);
		return std::clamp(int(std::lround(v)), 0, 127);
	}

	static std::uint32_t now_ms()
	{
		return std::uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	// port thread: a CC value it sends; the MPC may route the port's output back into the track (it enables a
	// plugin's port for track input), and that echo must not move grid A
	void remember_sent(int cc, int v)
	{
		echo_[echo_next_++ & 63].store(0x80000000u | std::uint32_t(cc & 127) << 24 | std::uint32_t(v & 127) << 16 | (now_ms() & 0xffff),
		                               std::memory_order_release);
	}

	// audio thread: the track's CC is the echo of one the port sent within the last second (each is taken once)
	bool is_echo(int cc, int v)
	{
		if (port_state_.load(std::memory_order_relaxed) != kPortInOut)
			return false;
		const std::uint32_t now = now_ms();
		for (auto &e : echo_)
		{
			std::uint32_t x = e.load(std::memory_order_acquire);
			if ((x >> 31) && int((x >> 24) & 127) == cc && int((x >> 16) & 127) == v && ((now - x) & 0xffff) < 1000 &&
			    e.compare_exchange_strong(x, 0))
				return true;
		}
		return false;
	}

	// port thread, In+Out: the values of the grids' pages as CC 102-117, grid A on channel 1, B on channel 2,
	// whenever one changes (from any source); everything again when a grid changes page or the port opens
	void feedback(MidiPort &port, int (&page)[2], int (&val)[2][16])
	{
		for (int g = 0; g < 2; g++)
		{
			const int p = std::clamp(getInt(g == 0 ? kGridAPage : kGridBPage), 0, kPageCount - 1);
			if (p != page[g])
			{
				page[g] = p;
				for (int &v : val[g])
					v = -1;
			}
			for (int k = 0; k < 16; k++)
			{
				const int t = page_target(p, k);
				const int v = t < 0 ? 0 : cc_abs(param(t), get(t));
				if (v == val[g][k])
					continue;
				val[g][k] = v;
				remember_sent(kCcFirst + k, v);   // before it goes: the echo can be back at once
				const std::uint8_t m[3] = { std::uint8_t(0xb0 | g), std::uint8_t(kCcFirst + k), std::uint8_t(v) };
				port.write(m);
			}
		}
	}

	// The own MIDI port's thread: opens and closes the port as MIDI Port says, passes the controller changes it
	// receives to the audio thread (port_in_), and with In+Out sends the grids' values every 20 ms. The audio
	// thread never touches the port.
	void port_loop()
	{
		std::unique_ptr<MidiPort> port;
		int open = kPortOff, failed = kPortOff;
		int fb_page[2] = { -1, -1 }, fb_val[2][16] = {};
		auto next_fb = std::chrono::steady_clock::now();
		while (!log_quit_.load())
		{
			const int want = getInt(kMidiPort);
			if (want == kPortOff)
				failed = kPortOff;   // a mode that would not open is tried again once it is picked again
			if (want != open && (want == kPortOff || want != failed))
			{
				port.reset();
				open = failed = kPortOff;
				fb_page[0] = fb_page[1] = -1;
				if (want != kPortOff)
				{
#if defined(__linux__)
					auto s = std::make_unique<SeqPort>();
					if (s->open(want == kPortInOut))
						port = std::move(s);
#elif defined(_WIN32)
					port = std::make_unique<TestPort>(test_mu_, test_in_, test_out_);
#endif
					(port ? open : failed) = want;
				}
				port_state_.store(open);
			}
			if (!port)
			{
				notify_host();   // the values the plugin changed: on the MPC's screen within 20 ms
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
				continue;
			}
			port->wait(10);
			std::uint8_t m[3];
			for (int n = 0; n < int(kPortRing) && port->read(m); n++)
			{
				if ((m[0] & 0xf0) != 0xb0)
					continue;
				const std::uint32_t h = port_in_head_.load(std::memory_order_relaxed);
				if (h - port_in_tail_.load(std::memory_order_acquire) >= kPortRing)
					break;   // the audio thread is not running: drop
				port_in_[h & (kPortRing - 1)] = std::uint32_t(m[0]) | std::uint32_t(m[1]) << 8 | std::uint32_t(m[2]) << 16;
				port_in_head_.store(h + 1, std::memory_order_release);
			}
			const auto now = std::chrono::steady_clock::now();
			if (open == kPortInOut && now >= next_fb)
			{
				feedback(*port, fb_page, fb_val);
				next_fb = now + std::chrono::milliseconds(20);
			}
			notify_host();
		}
		port.reset();
		port_state_.store(kPortOff);
	}

	// audio thread: what the own port received since the last block
	void port_messages()
	{
		std::uint32_t t = port_in_tail_.load(std::memory_order_relaxed);
		const std::uint32_t h = port_in_head_.load(std::memory_order_acquire);
		for (; t != h; t++)
		{
			const std::uint32_t m = port_in_[t & (kPortRing - 1)];
			mpc::MidiEvent ev;
			ev.data[0] = std::uint8_t(m), ev.data[1] = std::uint8_t(m >> 8), ev.data[2] = std::uint8_t(m >> 16);
			ev.size = 3;
			log_midi(ev);   // shown in MIDI In 1-3 and the MIDI log like the track's MIDI
			if (ev.controller() >= kCcFirst && ev.controller() <= kCcModeCc)
				grid_cc(ev.channel() == 1 ? 1 : 0, ev.controller(), ev.controllerValue());
		}
		port_in_tail_.store(t, std::memory_order_release);
	}

	// PLAY > FOLLOW: Follow Ctrl k moved (screen, Q-Link, automation): control k of the followed page takes it
	void follow_helpers_in()
	{
		const int p = getInt(kFollowPage);
		if (helpers_fresh_ || p != follow_page_seen_)   // a new page: the helpers show it first
			return;
		for (int k = 0; k < 16; k++)
		{
			const int t = page_target(p, k);
			const float h = get(kFollowCtl1 + k);
			if (t < 0 || std::fabs(h - follow_written_[k]) < 1e-5f)
				continue;
			set(t, param(t).toPlain(std::clamp(h, 0.0f, 1.0f)));
		}
	}

	// the helpers show the followed page's values, their labels its controls' (by page and model: Follow Name)
	void follow_helpers_out()
	{
		const int p = std::clamp(getInt(kFollowPage), 0, kPageCount - 1);
		follow_page_seen_ = p;
		const int s = kPageModelSlot[p];
		const int code = p * 8 + (s > 0 ? kp::prm::model_of(raw_of(osc_set_index()), s) : 0);
		for (int k = 0; k < 16; k++)
		{
			const int t = page_target(p, k);
			const float h = t >= 0 ? param(t).toNormalised(get(t)) : 0.0f;
			if (std::fabs(h - get(kFollowCtl1 + k)) > 1e-5f)
				set(kFollowCtl1 + k, h);
			follow_written_[k] = h;
			if (getInt(kFollowName1 + k) != code)
				set(kFollowName1 + k, float(code));
		}
	}

	void update_models()
	{
		const int oscset = baseline_[osc_set_index()];
		set(kOsc1Model, float(kp::prm::model_of(oscset, 1)));
		set(kOsc2Model, float(kp::prm::model_of(oscset, 2)));
	}

	// Send every parameter that differs from what the engine holds (cheap: one compare each).
	void sync_edits()
	{
		const bool layered = synth_.layer();   // Morph's second layer keeps its own program and edits
		if (layered)
			synth_.only(0, synth_.voices());
		const int os = osc_set_index();
		const int oscset = raw_of(os);
		if (oscset != baseline_[os])
		{
			synth_.set_param(os, oscset);   // reloads the program; changed slots get the model defaults
			baseline_[os] = oscset;
			for (int i = 0; i < kp::prm::kCount; i++)
				if (kp::prm::kDefs[i].model != kp::prm::kNone && synth_.param_active(i))
				{
					baseline_[i] = synth_.param(i);
					// A live OSC Set change shows the defaults; a restored project keeps its values (sent below).
					if (!restoring_)
						set(kFirstProgParam + i, plain_of(i, baseline_[i]));
				}
			update_models();
		}
		for (int i = 0; i < kp::prm::kCount; i++)
		{
			if (i == os)
				continue;
			const int v = engine_a_value(i);   // your value, or Morph's blend
			if (v == baseline_[i])
				continue;
			baseline_[i] = v;
			if (synth_.param_active(i))
				synth_.set_param(i, v);   // inactive model parameters have no effect (as on the Prophecy)
		}
		for (int k = 0; k < 9; k++)   // Controller Assignment (per program)
		{
			const int v = getInt(kCtlAssign1 + k);
			if (v != ca_shown_[k])
			{
				ca_shown_[k] = v;
				synth_.set_program_extra(kp::Synth::kExtraFirst + k, v);
				if (k < 6)
					ctl_sent_[size_t(k)] = 0;   // reassigned (the old controller was reset): send the position to the new one
			}
		}
		sync_pe_define();
		for (int s = 0; s < kp::pe::kSets; s++)
		{
			const bool on = getBool(kPeSw1 + s);
			if (on != pe_on_[s])
			{
				pe_on_[s] = on;
				synth_.pe_switch(s, on);
			}
		}
		for (int k = 0; k < kp::pe::kKnobs; k++)
		{
			const int v = getInt(kKnob1 + k);
			if (v == knob_pos_[k])
				continue;
			if (restoring_)
			{
				knob_pos_[k] = v;
				synth_.set_perf_position(k, v);   // the saved parameter values already include its effect
			}
			else
				knob_moved(k, v);
		}
		if (layered)
			synth_.only_from(0);   // what follows is not part of a program: every voice
		restoring_ = false;
		const bool porta = getBool(kPorta);
		if (porta != porta_)
		{
			porta_ = porta;
			synth_.midi_cc(65, porta ? 127 : 0);
		}
		const int tr = getInt(kTranspose);
		if (tr != transpose_)
		{
			transpose_ = tr;
			synth_.set_transpose(tr);
		}
		// global settings: sent once at start (the engine's snapshot has the Prophecy's own), then on change
		const int mt = int(std::lround((get(kMasterTune) - 440.0f) * 10.0f));
		if (mt != master_tune_)
		{
			master_tune_ = mt;
			synth_.set_master_tune(mt);
		}
		const int dr = getBool(kDlyRev) ? 1 : 0;
		if (dr != dlyrev_)
		{
			dlyrev_ = dr;
			synth_.set_delay_reverb(dr != 0);
		}
		for (int k = 0; k < 12; k++)
		{
			const int c = getInt(kUserScale1 + k);
			if (c != user_scale_[k])
			{
				user_scale_[k] = c;
				synth_.set_user_scale(1, k, c);
			}
		}
		for (int k = 0; k < 128; k++)
		{
			const int c = getInt(kUserScale2 + k);
			if (c != user_scale2_[k])
			{
				user_scale2_[k] = c;
				synth_.set_user_scale(2, k, c);
			}
		}
		const int tp = getInt(kTransposePos);
		if (tp != transpose_pos_)
		{
			transpose_pos_ = tp;
			synth_.set_transpose_position(tp);
		}
		for (int k = 0; k < kp::pe::kKnobs; k++)
		{
			const int c = getInt(kKnobCtl1 + k);
			if (c != knob_ctl_[k])
			{
				knob_ctl_[k] = c;
				synth_.set_knob_assign(k, c);   // which MIDI message turns the knob (and what it sends)
			}
		}
		// display-only model parameters follow OSC Set
		const int m1 = kp::prm::model_of(baseline_[os], 1), m2 = kp::prm::model_of(baseline_[os], 2);
		if (getInt(kOsc1Model) != m1) set(kOsc1Model, float(m1));
		if (getInt(kOsc2Model) != m2) set(kOsc2Model, float(m2));
	}

	// Performance Editor Define: the selected set / knob's PE number, left, right, curve; edits go to
	// the loaded program (from the next knob move, as on the Prophecy)
	void sync_pe_define()
	{
		const int es = getInt(kPeEdSet) - 1, ek = getInt(kPeEdKnob) - 1;
		const int base = 444 + 20 * es + 4 * ek;
		if (pe_refresh_ || es != pe_sel_[0] || ek != pe_sel_[1])
		{
			pe_refresh_ = false;
			pe_sel_[0] = es;
			pe_sel_[1] = ek;
			for (int f = 0; f < 4; f++)
			{
				pe_shown_[f] = synth_.program_extra(base + f);
				set(kPeParam + f, float(pe_shown_[f]));
			}
			return;
		}
		for (int f = 0; f < 4; f++)
		{
			const int v = getInt(kPeParam + f);
			if (v != pe_shown_[f])
			{
				pe_shown_[f] = v;
				synth_.set_program_extra(base + f, v);
			}
		}
	}

	// Arpeggio Pattern Define for the selected pattern: the edited step (tone, velocity, gate, offset)
	// and the pattern's type / octave alternation; the pattern also keeps the Step / Sort / zone /
	// Velocity / Gate / intensities set while it is selected (each pattern has its own, as on the
	// Prophecy)
	void sync_pattern_define(int pattern)
	{
		auto &b = pattern_bytes_[size_t(pattern)];
		const int st = getInt(kPatEdStep) - 1, at = 32 + 4 * st;
		if (pat_refresh_ || pattern != pat_sel_[0] || st != pat_sel_[1])
		{
			pat_refresh_ = false;
			pat_sel_[0] = pattern;
			pat_sel_[1] = st;
			pat_shown_ = { b[at + 1] < 1 ? 1 : (b[at + 1] > kp::Arp::kLoop ? kp::Arp::kLoop : b[at + 1]), b[at + 2] < 1 ? 1 : (b[at + 2] > 127 ? 127 : b[at + 2]),
			               b[at + 3] > 100 ? 100 : b[at + 3], int(std::int8_t(b[at])), b[27] > 3 ? 3 : b[27], b[28] > 2 ? 2 : b[28] };
			for (int f = 0; f < 6; f++)
				set(kPatTone + f, float(pat_shown_[size_t(f)]));
			return;
		}
		bool changed = false;
		for (int f = 0; f < 6; f++)
		{
			const int v = getInt(kPatTone + f);
			if (v == pat_shown_[size_t(f)])
				continue;
			pat_shown_[size_t(f)] = v;
			changed = true;
			switch (f)
			{
			case 0: b[at + 1] = std::uint8_t(v); break;
			case 1: b[at + 2] = std::uint8_t(v); break;
			case 2: b[at + 3] = std::uint8_t(v); break;
			case 3: b[at] = std::uint8_t(std::int8_t(v)); break;
			case 4: b[27] = std::uint8_t(v); break;
			default: b[28] = std::uint8_t(v); break;
			}
		}
		// the pattern's own settings follow the arpeggiator parameters while it is selected
		const int vel = getInt(kArpVelocity);
		const std::uint8_t base[8] = { std::uint8_t(getInt(kArpStep)), std::uint8_t(getBool(kArpSort)), std::uint8_t(getInt(kArpZoneLo)),
		                               std::uint8_t(getInt(kArpZoneHi)),
		                               std::uint8_t(vel == kp::Arp::kVelKey ? 128 : (vel == kp::Arp::kVelStep ? 129 : vel)),
		                               std::uint8_t(std::int8_t(getInt(kArpVelInt))), std::uint8_t(getInt(kArpGate)),
		                               std::uint8_t(std::int8_t(getInt(kArpGateInt))) };
		static const int pos[8] = { 17, 18, 19, 20, 21, 23, 24, 26 };
		for (int k = 0; k < 8; k++)
			if (b[size_t(pos[k])] != base[k])
			{
				b[size_t(pos[k])] = base[k];
				changed = true;
			}
		if (changed)
			arp_patterns_[size_t(pattern)] = kp::Arp::PatternData::from_bytes(b.data());
	}

	// Silence (host reset, see reset()): All Sound Off clears the voices and the delay / reverb
	// lines within about 50 ms on most programs, but not everything (factory program 000 keeps
	// decaying for about 11 s, the hardware's own behaviour), so the output also fades out over
	// kFadeMs and stays muted until the next note on, and once faded the engine counts as silent
	// for idle sleep (Synth::set_muted): it sleeps 1 s after the Stop. The next note wakes it where
	// it stopped, the way idle sleep always resumes.
	// Voices added (first.. on): they take the current state, as for a project load, while the
	// voices already playing are left alone (only_from): the program with its edits (sync_edits
	// sends what differs from the program), the Performance Editor Define edits, the global
	// settings (the caches forget what was sent, so the sync re-sends them), then voice 0's
	// controllers (wheels, pedals, bend, aftertouch, the PE knobs' CCs). The caches end as before:
	// the playing voices already hold every value the sync sends.
	void resync_voices(int first)
	{
		if (applied_program_ < 0)
			return;
		std::array<int, 80> define{};
		for (int k = 0; k < 80; k++)   // voice 0's
			define[size_t(k)] = synth_.program_extra(444 + k);
		synth_.only_from(first);
		load_program(applied_program_, true);
		for (int k = 0; k < 80; k++)
			synth_.set_program_extra(444 + k, define[size_t(k)]);
		master_tune_ = -1000;
		dlyrev_ = -1;
		transpose_ = 1000;
		transpose_pos_ = -1;
		for (auto &u : user_scale_)
			u = -1000;
		user_scale2_ = make_unsent();
		for (auto &c : knob_ctl_)
			c = -1;
		sync_edits();
		synth_.match_controllers(first);
		synth_.only_from(0);
	}

	static constexpr float kFadeMs = 30.0f;
	void panic()
	{
		stop_arp();
		key_note_.fill(kKeyUp);
		for (int n = 0; n < 128; n++)
			if (held_[n]) { synth_.note_off(n); held_[n] = false; }
		synth_.midi_cc(123, 0);
		synth_.midi_cc(120, 0);
		gate_target_ = 0.0f;
	}

	void stop_arp()
	{
		arp_.stop([this](const kp::Arp::Out &o) { if (!o.on) synth_.note_off(o.note, o.velocity); });
	}

	void update_arp()
	{
		kp::Arp::Settings s;
		s.on = getBool(kArpOn);
		s.pattern = getInt(kArpPattern);
		// Selecting a pattern loads its own settings, as on the Prophecy. Applied one block later so
		// that a project or preset load (reset() runs after it) keeps the values it restored.
		if (pattern_load_ >= 0 && pattern_load_ == s.pattern)
		{
			const kp::Arp::PatternData &pd = arp_patterns_[size_t(s.pattern)];
			if (pd.valid)
			{
				set(kArpStep, float(pd.step));
				set(kArpSort, pd.sort ? 1.0f : 0.0f);
				set(kArpZoneLo, float(pd.zone_lo));
				set(kArpZoneHi, float(pd.zone_hi));
				set(kArpVelocity, float(pd.velocity));
				set(kArpGate, float(pd.gate));
				set(kArpVelInt, float(pd.vel_int));
				set(kArpGateInt, float(pd.gate_int));
			}
		}
		const bool loaded = pattern_load_ >= 0;
		pattern_load_ = -1;
		if (s.pattern != arp_pattern_)
		{
			if (arp_pattern_ >= 0)
				pattern_load_ = s.pattern;   // a change (not the first look after a load)
			arp_pattern_ = s.pattern;
		}
		else if (!loaded && pattern_load_ < 0)
			sync_pattern_define(s.pattern);
		s.user = s.pattern >= kp::Arp::kPat1 ? &arp_patterns_[size_t(s.pattern)] : nullptr;
		s.octaves = getInt(kArpOctave);
		s.latch = getBool(kArpLatch);
		s.key_sync = getBool(kArpKeySync);
		s.step = getInt(kArpStep);
		s.gate = getInt(kArpGate);
		s.velocity = getInt(kArpVelocity);
		s.sort = getBool(kArpSort);
		s.zone_lo = getInt(kArpZoneLo);
		s.zone_hi = getInt(kArpZoneHi);
		s.bpm = getInt(kArpBpm);
		s.vel_int = getInt(kArpVelInt);
		s.gate_int = getInt(kArpGateInt);
		s.vel_ctrl = arp_controller(getInt(kArpVelCtrl));
		s.gate_ctrl = arp_controller(getInt(kArpGateCtrl));
		if ((arp_set_.on && !s.on) || (arp_set_.latch && !s.latch))
			stop_arp();   // switched off, or latch released: the arpeggio stops
		arp_set_ = s;
	}

	// current value of an Arpeggiator Controller Assign choice (0 Off, 1 PBend, 2 ATouch, 3 + n CC#n)
	int arp_controller(int c) const
	{
		if (c <= 0) return 0;
		if (c == 1) return synth_.controller_value(0x0e);
		if (c == 2) return synth_.controller_value(0x0f);
		return synth_.controller_value(0x10 + c - 3);
	}

	// Wheel 1, Wheel 2, Wheel 3 (its + and - halves are separate controllers) and the ribbon: a
	// position that changed goes out as what the program's Controller Assignment gives it, as the V55
	// sends the panel's. Positions start at 0, which is where a program change leaves them.
	void sync_controllers()
	{
		const int w3 = getInt(kWheel3);
		const std::array<int, 6> v = { getInt(kWheel1), getInt(kWheel2), w3 > 0 ? std::min(127, w3 * 2) : 0,
		                               w3 < 0 ? std::min(127, -w3 * 2) : 0, getInt(kRibbonX), getInt(kRibbonZ) };
		for (int k = 0; k < 6; k++)
			if (v[size_t(k)] != ctl_sent_[size_t(k)])
			{
				ctl_sent_[size_t(k)] = v[size_t(k)];
				send_assigned(ca_shown_[k], v[size_t(k)], k == 0);
			}
	}

	// code: Controller Assignment (0 Off, 1 PBend+/-, 2 PBend+, 3 PBend-, 4 ATouch, 5.. CC#0..95);
	// v: -64..63 for a centred controller (bipolar), else 0..127
	void send_assigned(int code, int v, bool bipolar)
	{
		if (code <= 0 || code > 100)
			return;
		if (code <= 3)
		{
			int b = bipolar ? v : v / 2;   // -64..63
			if (code == 2) b = std::max(0, b);
			if (code == 3) b = bipolar ? std::min(0, b) : -b;
			synth_.pitch_bend(std::clamp(8192 + b * 128, 0, 16383));
			return;
		}
		kp::Synth::KnobMoves m;
		if (code == 4)
			synth_.aftertouch(bipolar ? std::min(127, std::abs(v) * 2) : v, &m);
		else
			apply_nrpn(synth_.midi_cc(code - 5, bipolar ? v + 64 : v, &m));
		apply_moves(m);
	}

	// Model1/Model2 Ctrl k: the parameter the slot's active model has at position k (-1: none)
	int model_target(int s, int k) const
	{
		const int m = kp::prm::model_of(raw_of(osc_set_index()), s + 1);
		return m > 0 && m < 8 ? helper_target_[s][m][k] : -1;
	}

	// a helper moved (screen, Q-Link, automation): its parameter takes the value, scaled to its range
	void model_helpers_in()
	{
		if (helpers_fresh_)
			return;
		for (int s = 0; s < 2; s++)
			for (int k = 0; k < 16; k++)
			{
				const int t = model_target(s, k);
				const float h = get(kModelCtl1 + 16 * s + k);
				if (t < 0 || std::fabs(h - helper_written_[s][k]) < 1e-5f)
					continue;
				const kp::prm::Def &d = kp::prm::kDefs[t];
				const int raw = d.lo + int(std::lround(std::clamp(h, 0.0f, 1.0f) * float(d.hi - d.lo)));
				set(kFirstProgParam + t, plain_of(t, raw));
			}
	}

	// the helpers show their parameters' values (after a program change, OSC Set, an edit, a Perf Knob ...)
	void model_helpers_out()
	{
		helpers_fresh_ = false;
		shown_oscset_.store(raw_of(osc_set_index()), std::memory_order_relaxed);
		for (int s = 0; s < 2; s++)
			for (int k = 0; k < 16; k++)
			{
				const int t = model_target(s, k);
				float h = 0.0f;
				if (t >= 0)
				{
					const kp::prm::Def &d = kp::prm::kDefs[t];
					h = d.hi > d.lo ? float(raw_of(t) - d.lo) / float(d.hi - d.lo) : 0.0f;
				}
				const int i = kModelCtl1 + 16 * s + k;
				if (std::fabs(h - get(i)) > 1e-5f)
					set(i, h);
				helper_written_[s][k] = h;
			}
	}

	// knobs a MIDI message turned: their parameters and the edits they made follow
	void apply_moves(const kp::Synth::KnobMoves &m)
	{
		for (int i = 0; i < m.count; i++)
		{
			const auto &mv = m.m[i];
			knob_pos_[mv.knob] = mv.value;
			set(kKnob1 + mv.knob, float(mv.value));
			for (int j = 0; j < mv.n; j++)
			{
				baseline_[mv.e[j].index] = mv.e[j].value;
				set(kFirstProgParam + mv.e[j].index, plain_of(mv.e[j].index, mv.e[j].value));
			}
		}
	}

	// MIDI Log markers for host events (status bytes the MIDI stream never carries to a plugin):
	// FA transport start, FC stop, F2 locate (song position in 16ths, 14 bits), FF reset
	void log_marker(int status, int d1, int d2)
	{
		if (!log_on_.load(std::memory_order_relaxed))
			return;
		const std::uint32_t h = log_head_.load(std::memory_order_relaxed);
		log_msg_[h & (kLogRing - 1)] = std::uint32_t(status) | (std::uint32_t(d1 & 0x7f) << 8) | (std::uint32_t(d2 & 0x7f) << 16) | (3u << 24);
		log_frame_[h & (kLogRing - 1)] = std::uint32_t(frames_);
		log_head_.store(h + 1, std::memory_order_release);
	}

	void log_transport(const mpc::Transport &t)
	{
		const bool playing = t.valid && t.playing;
		const double ppq = t.valid && t.ppqValid ? t.ppqPos : -1.0;
		if (playing != log_playing_)
			log_marker(playing ? 0xfa : 0xfc, 0, 0);
		else if (!playing && ppq != log_ppq_ && ppq >= 0)
		{
			const int sixteenths = int(ppq * 4.0) & 0x3fff;
			log_marker(0xf2, sixteenths & 0x7f, sixteenths >> 7);
		}
		log_playing_ = playing;
		log_ppq_ = ppq;
	}

	// SysEx from the track (the host passes it as its own event type, which the SDK framework drops; the
	// dispatcher wrapper hands it here): shown in MIDI In 1-3 as its first bytes and written whole to the
	// MIDI log. Nothing acts on it yet: this is how to see whether a controller's SysEx reaches the plugin.
	void sysex_messages()
	{
		std::uint32_t t = sysex_tail_.load(std::memory_order_relaxed);
		const std::uint32_t h = sysex_head_.load(std::memory_order_acquire);
		for (; t != h; t++)
		{
			const Sysex &s = sysex_[t & (kSysexSlots - 1)];
			const std::uint32_t kept = std::min<std::uint32_t>(s.len, kSysexKeep);
			auto byte = [&](std::uint32_t i) { return i < kept ? std::uint32_t(s.data[i]) : 0u; };
			if (log_on_.load(std::memory_order_relaxed))   // chunks of up to 3 bytes: 0x2n starts the line, 0x3n goes on
			{
				std::uint32_t lh = log_head_.load(std::memory_order_relaxed);
				for (std::uint32_t i = 0; i < kept; i += 3)
				{
					const std::uint32_t n = std::min<std::uint32_t>(3, kept - i);
					log_msg_[lh & (kLogRing - 1)] = byte(i) | byte(i + 1) << 8 | byte(i + 2) << 16 | ((i == 0 ? 0x20u : 0x30u) | n) << 24;
					log_frame_[lh & (kLogRing - 1)] = std::uint32_t(frames_ + s.offset);
					lh++;
				}
				if (s.len > kept)   // the rest is not kept: the full length
				{
					log_msg_[lh & (kLogRing - 1)] = (s.len & 0xffffff) | 0x40u << 24;
					log_frame_[lh & (kLogRing - 1)] = std::uint32_t(frames_ + s.offset);
					lh++;
				}
				log_head_.store(lh, std::memory_order_release);   // the whole message at once
			}
			const std::uint32_t m = byte(0) | byte(1) << 8 | byte(2) << 16 | 4u << 24;   // size 4: SysEx, "F0 xx xx .."
			for (int k = 2; k > 0; k--)
				midi_log_[size_t(k)].store(midi_log_[size_t(k - 1)].load(std::memory_order_relaxed), std::memory_order_relaxed);
			midi_log_[0].store(m, std::memory_order_relaxed);
			midi_count_ = (midi_count_ + 1) % 1000;
			for (int k = 0; k < 3; k++)
				set(kMidiIn1 + k, float((midi_count_ + k) % 1000));
		}
		sysex_tail_.store(t, std::memory_order_release);
	}

	void log_midi(const mpc::MidiEvent &ev)
	{
		if (ev.data[0] >= 0xf8)   // clock, active sensing...: not shown
			return;
		const std::uint32_t m = std::uint32_t(ev.data[0]) | (std::uint32_t(ev.data[1]) << 8) | (std::uint32_t(ev.data[2]) << 16) |
		                        (std::uint32_t(ev.size < 1 ? 1 : (ev.size > 3 ? 3 : ev.size)) << 24);
		if (log_on_.load(std::memory_order_relaxed))   // for the log thread: a lock-free single-producer ring
		{
			const std::uint32_t h = log_head_.load(std::memory_order_relaxed);
			log_msg_[h & (kLogRing - 1)] = m;
			log_frame_[h & (kLogRing - 1)] = std::uint32_t(frames_ + std::uint64_t(ev.sampleOffset));
			log_head_.store(h + 1, std::memory_order_release);
		}
		for (int k = 2; k > 0; k--)
			midi_log_[size_t(k)].store(midi_log_[size_t(k - 1)].load(std::memory_order_relaxed), std::memory_order_relaxed);
		midi_log_[0].store(m, std::memory_order_relaxed);
		midi_count_ = (midi_count_ + 1) % 1000;
		for (int k = 0; k < 3; k++)   // a changing value so the host redraws the text
			set(kMidiIn1 + k, float((midi_count_ + k) % 1000));
	}

	// MIDI Log: a background thread (never the audio thread) appends the logged messages to
	// Content/midi_log.txt every 200 ms while the switch is on
	// Every second while the switch is on it also writes the engine's load over that second:
	//   <seconds> LOAD avg <% of one core> peak <% of the worst block> asleep <% idle sleep> cpu <core>
	void log_loop()
	{
		std::uint32_t tail = 0, seq = pub_seq_.load();
		std::FILE *f = nullptr;
		while (!log_quit_.load())
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
			if (save_pending_.load(std::memory_order_acquire))   // Save (save_program): the file is written here
				write_saved_program();
			const std::uint32_t h = log_head_.load(std::memory_order_acquire);
			const std::uint32_t s = pub_seq_.load(std::memory_order_acquire);
			const bool load_line = s != seq && log_on_.load(std::memory_order_relaxed);
			seq = s;
			if (h == tail && !load_line)
				continue;
			if (!f && (f = std::fopen(log_path_.c_str(), "a")) != nullptr)
				std::fprintf(f, "# KP Sim Prophetic MIDI log: seconds (host frames / rate), status, data; LOAD lines once a second\n");
			if (f && load_line)
				std::fprintf(f, "%10.4f LOAD avg %.2f peak %.2f asleep %.0f cpu %d\n", pub_time_.load(), pub_avg_.load(), pub_peak_.load(),
				             pub_asleep_.load(), pub_cpu_.load());
			if (h - tail > kLogRing)
				tail = h - kLogRing;   // overrun: keep the newest
			bool line = false;   // a line is open (a SysEx message goes on over several entries)
			for (; tail != h; tail++)
			{
				const std::uint32_t m = log_msg_[tail & (kLogRing - 1)];
				const unsigned n = m >> 24, kind = n & 0xf0, count = n & 0x0f;
				if (!f)
					continue;
				if (kind == 0x30 || kind == 0x40)   // SysEx: its next bytes, or the length of what was not kept
				{
					if (kind == 0x40)
						std::fprintf(f, " ... (%u bytes)", unsigned(m & 0xffffff));
					else
						for (unsigned i = 0; i < count; i++)
							std::fprintf(f, " %02X", unsigned((m >> (8 * i)) & 0xff));
					continue;
				}
				if (line)
					std::fprintf(f, "\n");
				std::fprintf(f, "%10.4f", log_frame_[tail & (kLogRing - 1)] / log_rate_.load());
				const unsigned bytes = kind == 0x20 ? count : (n < 1 ? 1 : (n > 3 ? 3 : n));
				for (unsigned i = 0; i < bytes; i++)
					std::fprintf(f, " %02X", unsigned((m >> (8 * i)) & 0xff));
				line = true;
			}
			if (f && line)
				std::fprintf(f, "\n");
			if (f)
				std::fflush(f);
		}
		if (f)
			std::fclose(f);
	}

	void handle(const mpc::MidiEvent &ev)
	{
		log_midi(ev);
		const int st = ev.status();
		if (ev.isNoteOn())
			last_key_ = ev.note() & 127;   // the key polyphonic pressure follows (the Prophecy is monophonic)
		if (st == 0xa0)
		{
			// polyphonic aftertouch (the MPC's pads): one voice: the pressure on the last key played is
			// the Prophecy's aftertouch; more voices: each pad's pressure goes to the voice playing it
			kp::Synth::KnobMoves m;
			const int key = ev.data[1] & 127;
			if (synth_.voices() > 1)
				synth_.poly_pressure(key_note_[key] >= 0 ? key_note_[key] : key, ev.data[2], &m);
			else if (key == last_key_)
				synth_.aftertouch(ev.data[2], &m);
			apply_moves(m);
			return;
		}
		if (ev.isNoteOn())
		{
			// the note this key plays (Transpose Post-KBD), kept until its note-off: a Transpose change
			// while it is held must not leave it hanging; a key moved outside 0..127 plays nothing
			const int key = ev.note() & 127, n = key + keyboard_shift();
			key_note_[key] = std::int8_t(n >= 0 && n <= 127 ? n : kKeyDropped);
			if (key_note_[key] == kKeyDropped)
				return;
			gate_target_ = 1.0f;   // a note after a Stop: sound again
			synth_.set_muted(false);
			if (!arp_.note_on(arp_set_, n, ev.velocity()))
			{
				synth_.note_on(n, ev.velocity());
				held_[n] = true;
				note_vel_[size_t(n)] = std::uint8_t(ev.velocity());
			}
		}
		else if (st == 0x80 || (st == 0x90 && ev.velocity() == 0))
		{
			const int key = ev.note() & 127;
			int n = key_note_[key];
			key_note_[key] = kKeyUp;
			if (n == kKeyDropped)
				return;
			if (n < 0)   // no note-on seen for it: as the key is now
			{
				n = key + keyboard_shift();
				if (n < 0 || n > 127)
					return;
			}
			if (!arp_.note_off(arp_set_, n))
			{
				synth_.note_off(n, st == 0x80 ? ev.data[2] : 0);   // release velocity
				held_[n] = false;
			}
		}
		else if (ev.isAllNotesOff())
		{
			stop_arp();
			key_note_.fill(kKeyUp);
			for (int n = 0; n < 128; n++)
				if (held_[n]) { synth_.note_off(n); held_[n] = false; }
			synth_.midi_cc(ev.data[1], 0);   // and the Prophecy's own All Notes Off / All Sound Off
		}
		else if (ev.isController())
		{
			const int cc = ev.controller(), v = ev.controllerValue();
			if (cc >= kCcFirst && cc <= kCcModeCc)   // the skin's pages (not the Prophecy's), grid A
			{
				if (cc >= kCcPage || !is_echo(cc, v))
					grid_cc(0, cc, v);
			}
			else if (cc == 32) bank_ = v;   // 0 A, 1 B, 2.. the user programs (64 per bank)
			else
			{
				if (cc == 1) mod_ = v;
				kp::Synth::KnobMoves m;   // CC19..23 (Knob Controller Assign) turn the PE knobs
				apply_nrpn(synth_.midi_cc(cc, v, &m));
				apply_moves(m);
			}
		}
		else if (ev.isPitchBend()) synth_.pitch_bend(ev.pitchBend() + 8192);
		else if (st == 0xd0)
		{
			kp::Synth::KnobMoves m;
			synth_.aftertouch(ev.data[1], &m);
			apply_moves(m);
		}
		else if (ev.isProgramChange())
		{
			const int p = bank_ * 64 + (ev.data[1] & 63);
			if (p < synth_.program_count())
				load_program(p, false);
		}
	}

	kp::PolySynth synth_;   // voices: one Prophecy engine each (Voices 1: the Prophecy itself)
	kp::Arp arp_;
	kp::Arp::Settings arp_set_;
	std::array<kp::Arp::PatternData, kp::Arp::kPatterns> arp_patterns_{};   // from ic12 (UP..RANDOM, PAT1-5)
	int arp_pattern_ = -1;    // pattern the arpeggiator settings belong to (-1: adopt the current one)
	std::array<std::array<std::uint8_t, 128>, kp::Arp::kPatterns> pattern_bytes_{};   // the 10 patterns (edited)
	std::vector<std::array<std::uint8_t, 9>> preset_assign_;   // per program: Controller Assignment
	int ca_shown_[9] = { 1, 6, 7, 8, 21, 22, 23, 1, 0 };      // Controller Assignment the engine has
	std::array<int, 6> ctl_sent_{};
	int helper_target_[2][8][16];            // Model<s> Ctrl <k> -> kDefs index per model (-1 none)
	float helper_written_[2][16] = {};          // helper values as last set from their parameters
	bool helpers_fresh_ = true;                 // until the first sync: take values, write nothing back
	std::atomic<int> shown_oscset_{ -1 };       // OSC Set the helpers show (read by formatValue)   // Wheel 1, Wheel 2, Wheel 3+, Wheel 3-, Ribbon X, Ribbon Z as last sent
	int pe_sel_[2] = { -1, -1 }, pe_shown_[4] = {};
	bool pe_refresh_ = true, pat_refresh_ = true;
	int pat_sel_[2] = { -1, -1 };
	std::array<int, 6> pat_shown_{};
	std::array<std::uint8_t, kExtraV2 - 8> staged_extra_{};
	std::atomic<bool> staged_valid_{ false };
	int pattern_load_ = -1;   // pattern whose stored settings load on the next block
	Resampler rs_;
	std::vector<float> scratchL_, scratchR_;
	std::vector<std::vector<int>> preset_raw_;   // per program: raw parameter values after loading it
	std::vector<kp::pe::Program> preset_perf_;   // per program: Performance Editor settings
	int baseline_[kp::prm::kCount] = {};          // raw values the engine holds
	int knob_pos_[kp::pe::kKnobs] = {};          // Performance Editor state the engine holds
	bool pe_on_[kp::pe::kSets] = {};
	bool ok_ = false;
	bool restoring_ = false;
	std::atomic<int> restore_program_{ -1 };
	std::atomic<bool> panic_{ false };   // host reset: silence on the audio thread
	float gate_ = 1.0f, gate_target_ = 1.0f;
	int applied_program_ = -1;   // program the engine has (edits are relative to it)
	int host_program_ = -1;      // last host preset seen (MIDI program changes do not move it)
	int bank_ = 0, mod_ = 0, transpose_ = 0;
	int page_param_[kPageCount][16];   // kPageSlots as parameter indices (-1: empty)
	int master_tune_ = -1000, dlyrev_ = -1, user_scale_[12] = { -1000, -1000, -1000, -1000, -1000, -1000,
	                                                            -1000, -1000, -1000, -1000, -1000, -1000 };   // unsent
	std::array<int, 128> user_scale2_ = make_unsent();
	int transpose_pos_ = -1;
	int knob_ctl_[kp::pe::kKnobs] = { 5 + 19, 5 + 20, 5 + 21, 5 + 22, 5 + 23 };   // what the engine has
	static std::array<int, 128> make_unsent() { std::array<int, 128> a; a.fill(-1000); return a; }
	// Presets carry a Volume value (parameter 0); the SDK switches the program number first and then
	// writes the values, so a Volume write that comes with a new program number is a preset's.
	std::atomic<float> user_volume_{ 12.0f };
	std::atomic<bool> revert_volume_{ false };
	int ui_program_ = 0;
	bool porta_ = false;
	bool held_[128] = {};
	int last_key_ = -1;
	static constexpr std::int8_t kKeyUp = -1, kKeyDropped = -2;
	std::array<std::int8_t, 128> key_note_ = [] { std::array<std::int8_t, 128> a{}; a.fill(kKeyUp); return a; }();   // per key: the note it plays
	// Morph: the capture slots, the ones a project brought (applied by the audio thread), the target and the
	// second layer
	std::array<Capture, kCaptures> captures_{}, staged_captures_{};
	std::atomic<std::uint32_t> capture_seq_{ 0 };
	std::atomic<bool> captures_staged_{ false };
	std::array<int, kp::prm::kCount> target_raw_{}, b_baseline_{};
	int target_base_ = -1, target_key_ = -1;
	std::uint32_t target_seq_ = ~0u;
	float morph_m_ = 0.0f;
	bool morph_same_set_ = true;
	// frames (host rate) since the second layer's last V55 byte went out; it is heard from kSettleFrames (about 30 ms)
	static constexpr int kSettleFrames = 1440;
	int b_settle_ = kSettleFrames;
	std::array<std::uint8_t, 128> note_vel_{};   // the velocity each held note started with (the second layer's)
	// Save: the dump the audio thread built, waiting for the log thread; the number of the last file written
	// (0 none yet, -1 it could not be written)
	std::array<std::uint8_t, kp::syx::kProgramBytes> save_buf_{};
	std::atomic<bool> save_pending_{ false };
	std::atomic<int> saved_number_{ 0 };
	std::array<std::atomic<std::uint32_t>, 3> midi_log_{};   // status | d1 << 8 | d2 << 16 | size << 24
	int midi_count_ = 0;
	static constexpr std::uint32_t kLogRing = 8192;
	std::array<std::uint32_t, kLogRing> log_msg_{}, log_frame_{};
	std::atomic<std::uint32_t> log_head_{ 0 };
	std::atomic<bool> log_on_{ false }, log_quit_{ false };
	std::array<std::atomic<std::uint32_t>, (kNumParams + 31) / 32> notify_{};   // set(): values to tell the host
	std::atomic<bool> running_{ false };                               // process() has run: the host takes notifications
	std::atomic<bool> own_reset_{ false };                             // own_reset() is writing Save / Capture
	std::atomic<float> host_save_{ 0.0f }, host_capture_{ 0.0f };      // the host's last Save / Capture values
	std::atomic<bool> save_req_{ false }, capture_req_{ false };       // a press, for the audio thread
	std::atomic<double> log_rate_{ 44100.0 };
	std::uint64_t frames_ = 0;
	bool log_playing_ = false;
	double log_ppq_ = -1.0;
	std::string log_path_;
	std::thread log_thread_;
	// the own MIDI port (port_loop): its thread, what it received (for the audio thread: a single-producer ring
	// of status | d1 << 8 | d2 << 16), what it sent (so the MPC's echo of it is not taken as a turn: 1 << 31 |
	// cc << 24 | value << 16 | the time in ms), and its state (0 closed, 1 In, 2 In+Out)
	std::thread port_thread_;
	static constexpr std::uint32_t kPortRing = 256;
	std::array<std::uint32_t, kPortRing> port_in_{};
	std::atomic<std::uint32_t> port_in_head_{ 0 }, port_in_tail_{ 0 };
	std::array<std::atomic<std::uint32_t>, 64> echo_{};
	std::uint32_t echo_next_ = 0;
	std::atomic<int> port_state_{ 0 };
	// SysEx from the track (receive_sysex -> the audio thread's sysex_messages): a single-producer ring of
	// messages, each kept up to kSysexKeep bytes with its full length
	static constexpr std::uint32_t kSysexSlots = 8, kSysexKeep = 512;
	struct Sysex
	{
		std::uint32_t offset = 0, len = 0;
		std::uint8_t data[kSysexKeep] = {};
	};
	std::array<Sysex, kSysexSlots> sysex_{};
	std::atomic<std::uint32_t> sysex_head_{ 0 }, sysex_tail_{ 0 };
	float follow_written_[16] = {};   // Follow Ctrl values as last set from their parameters
	int follow_page_seen_ = -1;       // the page the Follow Ctrl helpers show
#if defined(_WIN32)
	std::mutex test_mu_;
	std::deque<std::uint32_t> test_in_, test_out_;
#endif

public:
	~Prophecy() override
	{
		log_quit_.store(true);
		if (log_thread_.joinable())
			log_thread_.join();
		if (port_thread_.joinable())
			port_thread_.join();
	}

	// a SysEx event the host passed with the block's MIDI (the dispatcher wrapper, before the SDK framework,
	// which keeps only short messages); no allocation: copied into a free slot, or dropped when all are full
	void receive_sysex(const VstMidiSysexEvent &e)
	{
		if (e.sysexDump == nullptr || e.dumpBytes <= 0)
			return;
		const std::uint32_t h = sysex_head_.load(std::memory_order_relaxed);
		if (h - sysex_tail_.load(std::memory_order_acquire) >= kSysexSlots)
			return;
		Sysex &s = sysex_[h & (kSysexSlots - 1)];
		s.len = std::uint32_t(e.dumpBytes);
		s.offset = std::uint32_t(e.deltaFrames < 0 ? 0 : e.deltaFrames);
		std::memcpy(s.data, e.sysexDump, std::min<std::uint32_t>(s.len, kSysexKeep));
		sysex_head_.store(h + 1, std::memory_order_release);
	}

#if defined(_WIN32)
	// plugin_test's way to the MIDI port (Windows test build): a message the port receives, the ones it sent
	void test_port_in(std::uint32_t m)
	{
		std::lock_guard<std::mutex> lk(test_mu_);
		test_in_.push_back(m);
	}
	int test_port_out(std::uint32_t *buf, int cap)
	{
		std::lock_guard<std::mutex> lk(test_mu_);
		int n = 0;
		for (; n < cap && !test_out_.empty(); n++)
		{
			buf[n] = test_out_.front();
			test_out_.pop_front();
		}
		return n;
	}
	int test_port_state() const { return port_state_.load(); }
	int test_loaded_voices() const { return synth_.loaded_voices(); }
#endif

private:
	double worst_load_ = 0, avg_load_ = 0;
	int load_hold_ = 0;   // frames left in which Engine Load keeps its value (after a state load)
	double acc_used_ = 0, acc_real_ = 0, acc_peak_ = 0, acc_asleep_ = 0;   // the current second (audio thread)
	std::atomic<double> pub_avg_{ 0 }, pub_peak_{ 0 }, pub_asleep_{ 0 }, pub_time_{ 0 };   // the last full second
	std::atomic<int> pub_cpu_{ -1 };
	std::atomic<std::uint32_t> pub_seq_{ 0 };
};

// The SDK's entry, plus one answer it does not give: the MPC asks plugins whether they take MPE (per-note
// pitch bend / pressure / slide, how multi-dimensional pads reach a synth); this plugin says yes.
namespace {
AEffectDispatcherProc g_sdk_dispatcher = nullptr;
VstIntPtr prophecy_dispatcher(AEffect *e, VstInt32 op, VstInt32 index, VstIntPtr value, void *ptr, float opt)
{
	if (op == effCanDo && ptr != nullptr && std::strcmp(static_cast<const char *>(ptr), "MPE") == 0)
		return 1;
	if (op == effProcessEvents && ptr != nullptr && e != nullptr && e->object != nullptr)   // SysEx: the SDK drops it
	{
		const VstEvents *ev = static_cast<const VstEvents *>(ptr);
		auto *p = static_cast<Prophecy *>(static_cast<mpc::Plugin *>(e->object));
		for (VstInt32 i = 0; i < ev->numEvents; i++)
			if (ev->events[i] != nullptr && ev->events[i]->type == kVstSysExType)
				p->receive_sysex(*reinterpret_cast<const VstMidiSysexEvent *>(ev->events[i]));
	}
#if defined(_WIN32)
	if (op == effVendorSpecific && e != nullptr && e->object != nullptr &&
	    (index == kTestPortIn || index == kTestPortOut || index == kTestPortState || index == kTestVoices))
	{
		auto *p = static_cast<Prophecy *>(static_cast<mpc::Plugin *>(e->object));
		if (index == kTestVoices)
			return p->test_loaded_voices();
		if (index == kTestPortIn)
		{
			p->test_port_in(std::uint32_t(value));
			return 1;
		}
		if (index == kTestPortOut)
			return p->test_port_out(static_cast<std::uint32_t *>(ptr), int(value));
		return p->test_port_state();
	}
#endif
	return g_sdk_dispatcher(e, op, index, value, ptr, opt);
}
} // namespace

extern "C" MPC_EXPORT AEffect *VSTPluginMain(audioMasterCallback host)
{
	if (host != nullptr && host(nullptr, audioMasterVersion, 0, 0, nullptr, 0.0f) == 0)
		return nullptr;   // host is VST1 only
	AEffect *e = mpc::detail::createEffect(new Prophecy(), host);
	if (e != nullptr)
	{
		g_sdk_dispatcher = e->dispatcher;
		e->dispatcher = &prophecy_dispatcher;
	}
	return e;
}
