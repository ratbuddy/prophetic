// End-to-end checks of the built plugin through its VST2 interface (a minimal host, like the MPC):
// parameter edits change the sound, a saved project restores its edits, a preset change clears
// edits but keeps Volume, OSC Set loads the oscillator-model defaults and the model displays follow,
// the arpeggiator latches, the Performance Editor knobs edit and restore, NRPN switches work, the
// wheels sound like their MIDI messages, the MODEL pages edit, a project saved with a MODEL page
// edit, a wheel position or by 0.1.x restores, MIDI CC 102-119 turn the skin pages' controls (absolute
// or relative), PLAY > FOLLOW follows them, the own MIDI port (its Windows stand-in) works grid B and
// sends values back, and SysEx from the track reaches MIDI In and the MIDI log.
// Usage: plugin_test <path to the native plugin library>
#include "mpc_vst2_abi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
static void *open_lib(const char *p) { return (void *)LoadLibraryA(p); }
static void *sym(void *h, const char *n) { return (void *)GetProcAddress((HMODULE)h, n); }
#else
#include <dlfcn.h>
static void *open_lib(const char *p) { return dlopen(p, RTLD_NOW); }
static void *sym(void *h, const char *n) { return dlsym(h, n); }
#endif

namespace {

int fails = 0;
constexpr int kp_max_voices() { return 8; }   // the Voices parameter's range: 1..8 (kp::PolySynth::kMaxVoices)
void check(bool ok, const char *what)
{
	std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		fails++;
}

// audioMasterAutomate (op 0) per parameter: how often the plugin told the host a value moved, and the last value
std::atomic<int> automated[4096];
std::atomic<float> automated_value[4096];

VstIntPtr host_cb(AEffect *, VstInt32 op, VstInt32 index, VstIntPtr, void *, float opt)
{
	if (op == 0 && index >= 0 && index < 4096)
	{
		automated_value[index].store(opt);
		automated[index]++;
	}
	return op == 1 /* audioMasterVersion */ ? 2400 : 0;
}

struct Instance
{
	AEffect *e = nullptr;
	std::vector<float> l = std::vector<float>(128), r = std::vector<float>(128);

	explicit Instance(AEffect *(*entry)(audioMasterCallback))
	{
		e = entry(host_cb);
		disp(effOpen);
		disp(effSetSampleRate, 0, 0, nullptr, 44100.0f);
		disp(effSetBlockSize, 0, 128);
		disp(effMainsChanged, 0, 1);
	}
	~Instance() { disp(effMainsChanged, 0, 0); disp(effClose); }
	VstIntPtr disp(VstInt32 op, VstInt32 idx = 0, VstIntPtr v = 0, void *p = nullptr, float o = 0) { return e->dispatcher(e, op, idx, v, p, o); }
	int param(const char *name)
	{
		for (int i = 0; i < e->numParams; i++)
		{
			char b[256] = {};
			disp(effGetParamName, i, 0, b);
			if (!std::strcmp(b, name))
				return i;
		}
		std::printf("no parameter %s\n", name);
		return 0;
	}
	std::string display(int i)
	{
		char b[256] = {};
		disp(effGetParamDisplay, i, 0, b);
		return b;
	}
	void midi(int s, int d1, int d2)
	{
		VstMidiEvent m = {};
		m.type = kVstMidiType;
		m.byteSize = sizeof m;
		m.midiData[0] = char(s);
		m.midiData[1] = char(d1);
		m.midiData[2] = char(d2);
		VstEvents ev = {};
		ev.numEvents = 1;
		ev.events[0] = reinterpret_cast<VstEvent *>(&m);
		disp(effProcessEvents, 0, 0, &ev);
	}
	double run(double seconds)   // returns the RMS of the rendered audio
	{
		float *out[2] = { l.data(), r.data() };
		double sum = 0;
		long n = 0;
		for (int b = int(seconds * 44100 / 128); b > 0; b--)
		{
			e->processReplacing(e, nullptr, out, 128);
			for (int i = 0; i < 128; i++) { sum += double(l[i]) * l[i] + double(r[i]) * r[i]; n += 2; }
		}
		return std::sqrt(sum / (n ? n : 1));
	}
	double note(int key)   // hold a note: RMS of 0.3 s after 0.3 s
	{
		midi(0x90, key, 100);
		run(0.3);
		const double v = run(0.3);
		midi(0x80, key, 0);
		run(0.6);
		return v;
	}
	std::vector<char> chunk()
	{
		void *p = nullptr;
		const VstIntPtr n = disp(effGetChunk, 0, 0, &p);
		return std::vector<char>((char *)p, (char *)p + n);
	}
};

// A saved project ("MPCP" | u32 version | u32 count | {u8 idLen, id, f32 plain[, f32 normalised]}* | u32
// extraLen | extra) with only its first `keep` parameters (what an older version saved), and parameter
// `id` given the plain value `plain` (no normalised value: the loader then uses the plain one).
std::vector<char> edit_chunk(const std::vector<char> &c, std::uint32_t keep, const char *id = nullptr, float plain = 0)
{
	std::uint32_t version = 0, n = 0, kept = 0;
	std::memcpy(&version, &c[4], 4);
	std::memcpy(&n, &c[8], 4);
	std::vector<char> out(c.begin(), c.begin() + 12);
	size_t pos = 12;
	for (std::uint32_t k = 0; k < n; k++)
	{
		const size_t len = size_t(std::uint8_t(c[pos])), size = 1 + len + (version >= 2 ? 8 : 4);
		std::vector<char> e(c.begin() + long(pos), c.begin() + long(pos + size));
		pos += size;
		if (k >= keep)
			continue;
		if (id && std::string(&e[1], len) == id)
		{
			const float none = -1.0f;
			std::memcpy(&e[1 + len], &plain, 4);
			if (version >= 2)
				std::memcpy(&e[1 + len + 4], &none, 4);
		}
		out.insert(out.end(), e.begin(), e.end());
		kept++;
	}
	std::memcpy(&out[8], &kept, 4);
	out.insert(out.end(), c.begin() + long(pos), c.end());   // the plugin's own state
	return out;
}

} // namespace

// The MPC keeps its own copy of every parameter: a value the plugin changes itself (a CC turn of a page's
// control) is told to it with audioMasterAutomate, from the port thread; a display-only one (MIDI In) is not.
// Save turned step by step past its middle, as the MPC's data wheel does, writes one file, not one a step;
// a press comes back to 0, told to the host. Alone: plugin_test <library> notify
void host_notify_tests(AEffect *(*entry)(audioMasterCallback))
{
	namespace fs = std::filesystem;
	const fs::path user = "../../Content/User";
	auto newest = [&] {
		fs::path n;
		std::error_code ec;
		if (fs::exists(user, ec))
			for (const auto &f : fs::directory_iterator(user, ec))
				if (f.path().filename().string().rfind("Prophetic_", 0) == 0 && f.path().filename() > n.filename())
					n = f.path();
		return n;
	};
	auto files = [&] {
		int n = 0;
		std::error_code ec;
		if (fs::exists(user, ec))
			for (const auto &f : fs::directory_iterator(user, ec))
				if (f.path().filename().string().rfind("Prophetic_", 0) == 0)
					n++;
		return n;
	};
	Instance a(entry);
	a.disp(effSetProgram, 0, 0);
	a.run(0.3);
	const int cut = a.param("F1 Cutoff"), in1 = a.param("MIDI In 1"), save = a.param("Save");
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	for (auto &n : automated)
		n.store(0);
	a.midi(0xb0, 119, 1);    // CC Mode Rel 64
	a.midi(0xb0, 118, 11);   // grid A: FILTER > FILTER1
	a.midi(0xb0, 103, 65);   // its control 2 (F1 Cutoff) one step up
	a.run(0.01);
	for (int i = 0; i < 50 && automated[cut].load() == 0; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	const float told = automated_value[cut].load(), now = a.e->getParameter(a.e, cut);
	std::printf("     CC 103 +1 on FILTER1: F1 Cutoff told to the host %d time(s), %.4f (the plugin holds %.4f); MIDI In 1 told %d time(s)\n",
	            automated[cut].load(), told, now, automated[in1].load());
	check(automated[cut].load() >= 1 && std::fabs(told - now) < 1e-6f && automated[in1].load() == 0,
	      "a control a CC turns is told to the host (audioMasterAutomate); MIDI In is not");
	const int had = files();
	for (float v : { 0.45f, 0.55f, 0.65f, 0.75f, 0.85f })   // the wheel: the host's value, step by step
	{
		a.e->setParameter(a.e, save, v);
		a.run(0.01);
	}
	for (int i = 0; i < 100 && files() < had + 1; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	std::this_thread::sleep_for(std::chrono::milliseconds(500));   // the log thread: any further file
	const int turn = files() - had;
	// one press and nothing after it: Save back at 0, and the host told so
	a.e->setParameter(a.e, save, 0.2f);
	a.run(0.01);
	automated[save].store(0);
	a.e->setParameter(a.e, save, 0.9f);
	a.run(0.01);
	for (int i = 0; i < 100 && files() < had + turn + 1; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	for (int i = 0; i < 50 && automated[save].load() == 0; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	const int press = files() - had - turn;
	std::printf("     Save turned 0.45 -> 0.85 in five steps: %d file(s); then down and one press to 0.9: %d file(s), Save told to the host %d time(s), last %.2f, holds %.2f\n",
	            turn, press, automated[save].load(), automated_value[save].load(), a.e->getParameter(a.e, save));
	check(turn == 1, "Save turned past its middle step by step writes one file, not one a step");
	check(press == 1 && automated[save].load() >= 1 && automated_value[save].load() == 0.0f && a.e->getParameter(a.e, save) == 0.0f,
	      "a press of Save comes back to 0, told to the host");
	std::error_code ec;
	for (int k = 0; k < turn + press; k++)   // the test's own files
	{
		const fs::path f = newest();
		if (!f.empty())
			fs::remove(f, ec);
	}
}

// Voices changed while keys are down (MPC, 2026-12-05: Voices raised during a held note, a second note added,
// both released, and a note went on sounding): every note released leaves silence, whatever Voices did while
// it was down. Alone: plugin_test <library> voices
void voice_change_tests(AEffect *(*entry)(audioMasterCallback))
{
	struct Step { double at; int status, note; };   // a note on (0x90) / off (0x80), or Voices (0xff: note = count)
	auto play = [&](const char *what, const std::vector<Step> &steps) {
		Instance v(entry);
		for (int i = 0; i < 3000 && v.disp(effVendorSpecific, 0x4b50766c) < 8; i++)   // the voices load in the background
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		const int voices = v.param("Voices");
		v.disp(effSetProgram, 0, 19);
		v.run(0.8);
		double t = 0, during = 0;
		for (const Step &s : steps)
		{
			if (s.at > t)
			{
				during = std::max(during, v.run(s.at - t));
				t = s.at;
			}
			if (s.status == 0xff)
				v.e->setParameter(v.e, voices, float(s.note - 1) / float(kp_max_voices() - 1));
			else
				v.midi(s.status, s.note, s.status == 0x90 ? 100 : 0);
		}
		v.run(3.0);   // the release
		const double after = v.run(1.0);
		std::printf("     %s: rms while playing %.4f, 3 s after the last note-off %.6f\n", what, during, after);
		check(during > 1e-3 && after < 1e-4, (std::string("every note released is silent: ") + what).c_str());
	};
	// the MPC's log: 59 held, Voices 1 -> 4, 57 added, 59 released, 57 released
	play("Voices 1 -> 4 under a held note, a second note, both released",
	     { { 0.0, 0x90, 59 }, { 0.5, 0xff, 4 }, { 1.0, 0x90, 57 }, { 1.5, 0x80, 59 }, { 2.0, 0x80, 57 } });
	// and the rest of it: 59 again, 57 released, 71 added, both released
	play("Voices 1 -> 4, then notes over one another as on the MPC",
	     { { 0.0, 0x90, 59 }, { 0.5, 0xff, 4 }, { 1.0, 0x90, 57 }, { 1.5, 0x80, 59 }, { 1.8, 0x90, 59 }, { 2.3, 0x80, 57 },
	       { 2.8, 0x90, 71 }, { 3.3, 0x80, 71 }, { 3.4, 0x80, 59 } });
	// two keys down on one voice (legato), then Voices up: releasing them in either order is silent
	play("two keys held on one voice, Voices 1 -> 4, released first-down first",
	     { { 0.0, 0x90, 59 }, { 0.3, 0x90, 57 }, { 0.6, 0xff, 4 }, { 1.0, 0x80, 59 }, { 1.5, 0x80, 57 } });
	// and down again: Voices 4 -> 1 with three notes, released
	play("Voices 4 -> 1 under three notes, released",
	     { { 0.0, 0xff, 4 }, { 0.3, 0x90, 60 }, { 0.4, 0x90, 64 }, { 0.5, 0x90, 67 }, { 1.0, 0xff, 1 }, { 1.5, 0x80, 60 },
	       { 1.6, 0x80, 64 }, { 1.7, 0x80, 67 } });
}

// Brass (program 19) and the mod wheel, as on the Prophecy. Wheel 2 sends CC#1 in every factory program, and on the
// brass programs it works as breath: down (0, where a program change leaves Prophetic's Wheel 2), a note two octaves
// below the one before takes over a second to sound; up, at once. The Prophecy itself (MAME, korgpro20, the same V55
// messages, CC1 = 0 after the program): 59 0.9 s after 83 silent for 1.4 s; with the wheel at 64: at once (MPC,
// 2026-12-05: the pads a bank down). Alone: plugin_test <library> jump
void note_jump_tests(AEffect *(*entry)(audioMasterCallback))
{
	auto onset = [&](int before, float wheel2) {   // seconds from note 59's note-on to half its level
		Instance v(entry);
		v.disp(effSetProgram, 0, 19);
		v.run(1.0);
		v.e->setParameter(v.e, v.param("Wheel 2"), wheel2);
		v.run(0.2);
		if (before >= 0)
		{
			v.midi(0x90, before, 127);
			v.run(1.9);
			v.midi(0x80, before, 64);
			v.run(0.9);
		}
		v.midi(0x90, 59, 127);
		std::vector<double> w;
		for (int k = 0; k < 50; k++)
			w.push_back(v.run(0.05));
		const double level = w.back();
		for (size_t k = 0; k < w.size(); k++)
			if (w[k] > 0.5 * level)
				return 0.05 * double(k + 1);
		return 99.0;
	};
	const double down0 = onset(83, 0.0f), alone0 = onset(-1, 0.0f), down64 = onset(83, 64.0f / 127.0f), up64 = onset(47, 64.0f / 127.0f);
	std::printf("     program 19, note 59 at half level: Wheel 2 at 0: %.2f s after 83, %.2f s alone; at 64: %.2f s after 83, %.2f s after 47\n",
	            down0, alone0, down64, up64);
	check(down0 > 0.8 && down0 < 3.0, "Wheel 2 down: a brass note two octaves below the one before sounds late, as on the Prophecy");
	check(down64 <= 0.3 && up64 <= 0.3, "Wheel 2 up: it sounds at once, as on the Prophecy");
}

int main(int argc, char **argv)
{
	if (argc < 2) { std::fprintf(stderr, "usage: %s <plugin library>\n", argv[0]); return 2; }
	void *lib = open_lib(argv[1]);
	auto entry = lib ? (AEffect *(*)(audioMasterCallback))sym(lib, "VSTPluginMain") : nullptr;
	if (!entry) { std::fprintf(stderr, "cannot load %s\n", argv[1]); return 2; }
	if (argc > 2 && std::strcmp(argv[2], "jump") == 0)
	{
		note_jump_tests(entry);
		std::printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
		return fails ? 1 : 0;
	}
	if (argc > 2 && std::strcmp(argv[2], "voices") == 0)
	{
		voice_change_tests(entry);
		std::printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
		return fails ? 1 : 0;
	}
	if (argc > 2 && std::strcmp(argv[2], "notify") == 0)
	{
		host_notify_tests(entry);
		std::printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
		return fails ? 1 : 0;
	}

	std::vector<char> saved;
	double stock = 0;
	{
		Instance a(entry);
		std::printf("%d parameters, %d programs\n", a.e->numParams, a.e->numPrograms);
		const int out = a.param("Out Level"), oscset = a.param("OSC Set");
		a.disp(effSetProgram, 0, 0);
		a.run(0.8);
		std::printf("     A00: Out Level %s, OSC Set %s, OSC1 Model %s\n", a.display(out).c_str(), a.display(oscset).c_str(),
		            a.display(a.param("OSC1 Model")).c_str());
		stock = a.note(60);
		a.e->setParameter(a.e, out, 0.0f);   // Out Level 0
		a.run(0.2);
		const double edited = a.note(60);
		std::printf("     note rms: stock %.4f, Out Level 0 %.4f\n", stock, edited);
		check(stock > 1e-3, "program sounds");
		check(edited < 0.05 * stock, "Out Level edit silences it");
		saved = a.chunk();
	}
	{
		Instance b(entry);
		b.disp(effSetChunk, 0, VstIntPtr(saved.size()), saved.data());
		b.run(0.8);
		const int out = b.param("Out Level");
		const double restored = b.note(60);
		std::printf("     restored project: Out Level %s, note rms %.4f\n", b.display(out).c_str(), restored);
		check(b.display(out) == "0", "restored project keeps the edited value");
		check(restored < 0.05 * stock, "restored project sounds edited");

		const int vol = b.param("Volume");
		b.e->setParameter(b.e, vol, 0.25f);   // -12 dB
		const std::string vol_text = b.display(vol);
		b.disp(effSetProgram, 0, 1);
		b.run(0.8);
		std::printf("     program 1: Volume %s (was %s), Out Level %s\n", b.display(vol).c_str(), vol_text.c_str(), b.display(out).c_str());
		check(b.display(vol) == vol_text, "preset change keeps Volume");
		check(b.display(out) != "0", "preset change clears the edit");
		check(b.note(60) > 1e-4, "program 1 sounds");

		const int oscset = b.param("OSC Set"), noise = b.param("O1C Noise"), m1 = b.param("OSC1 Model");
		b.e->setParameter(b.e, oscset, 4.0f / 11.0f);   // set 5: Comb / Comb
		b.run(0.6);
		std::printf("     OSC Set %s: OSC1 Model %s, O1C Noise %s\n", b.display(oscset).c_str(), b.display(m1).c_str(), b.display(noise).c_str());
		check(b.display(m1) == "Comb", "model display follows OSC Set");
		check(b.display(noise) == "99", "OSC1 Comb parameters hold the model defaults");
		check(b.note(64) > 1e-4, "Comb/Comb sounds");
	}
	{
		Instance c(entry);
		c.disp(effSetProgram, 0, 0);
		c.run(0.8);
		const int on = c.param("Arp On"), latch = c.param("Arp Latch");
		// no tails: amp EG release 0, effects dry (A00 rings on for seconds otherwise)
		c.e->setParameter(c.e, c.param("AEG Rel Time"), 0.0f);
		for (const char *fx : { "Dly Bal", "Rev Bal", "Cho Bal", "Dist Bal", "Wah Bal" })
			c.e->setParameter(c.e, c.param(fx), 0.0f);
		c.run(0.3);
		c.midi(0x90, 60, 100);   // without the arpeggiator: release ends the note
		c.run(0.3);
		c.midi(0x80, 60, 0);
		c.run(1.5);
		const double plain_tail = c.run(0.3);
		c.e->setParameter(c.e, on, 1.0f);
		c.e->setParameter(c.e, latch, 1.0f);
		c.run(0.1);
		c.midi(0x90, 60, 100);
		c.midi(0x90, 67, 100);
		c.run(0.3);
		c.midi(0x80, 60, 0);
		c.midi(0x80, 67, 0);
		c.run(1.5);
		const double latched = c.run(0.3);
		std::printf("     arp latch: rms 1.5 s after release %.4f (no arp %.4f)\n", latched, plain_tail);
		check(latched > 4 * plain_tail + 1e-4, "latched arpeggio keeps playing after release");
		c.e->setParameter(c.e, latch, 0.0f);
		c.run(2.0);
		const double unlatched = c.run(0.3);
		check(unlatched < 0.5 * latched, "releasing latch stops the arpeggio");
		// a user pattern brings its own settings (PAT1: velocity and gate per step) and plays
		const int pat = c.param("Arp Pattern"), vel = c.param("Arp Velocity"), gate = c.param("Arp Gate");
		c.e->setParameter(c.e, pat, 5.0f / 9.0f);   // Pat1
		c.run(0.1);
		std::printf("     Arp Pattern %s: Velocity %s, Gate %s, Step %s\n", c.display(pat).c_str(), c.display(vel).c_str(),
		            c.display(gate).c_str(), c.display(c.param("Arp Step")).c_str());
		check(c.display(pat) == "Pat1" && c.display(vel) == "Step" && c.display(gate) == "Step", "Pat1 loads its settings (Step velocity / gate)");
		c.midi(0x90, 60, 100);
		c.midi(0x90, 64, 100);
		c.midi(0x90, 67, 100);
		const double pat1 = c.run(1.0);
		c.midi(0x80, 60, 0); c.midi(0x80, 64, 0); c.midi(0x80, 67, 0);
		c.run(0.5);
		check(pat1 > 1e-3, "Pat1 arpeggio plays");
	}
	{
		// Performance Editor: Perf Knob 1 on A00 edits the parameters its PE sets are assigned to,
		// the edits show in those parameters, a project keeps them, CC19 is the same knob, PE switches
		// gate it, NRPN switches PE sets and the arpeggiator
		Instance d(entry);
		d.disp(effSetProgram, 0, 0);
		d.run(0.8);
		const int k1 = d.param("Perf Knob 1"), pe[4] = { d.param("PE1 On"), d.param("PE2 On"), d.param("PE3 On"), d.param("PE4 On") };
		const int first = d.param("Hold"), last = d.param("Porta SW");   // the program parameters
		auto snapshot = [&](Instance &x) {
			std::vector<std::string> v;
			for (int i = first; i < last; i++) v.push_back(x.display(i));
			return v;
		};
		const auto at0 = snapshot(d);
		std::printf("     A00: Perf Knob 1 %s, PE1-4 %s %s %s %s\n", d.display(k1).c_str(), d.display(pe[0]).c_str(),
		            d.display(pe[1]).c_str(), d.display(pe[2]).c_str(), d.display(pe[3]).c_str());
		d.e->setParameter(d.e, k1, 1.0f);   // knob 1 to 127
		d.run(0.3);
		const auto at127 = snapshot(d);
		int changed = 0;
		for (size_t i = 0; i < at0.size(); i++)
			if (at0[i] != at127[i])
			{
				char n[256] = {};
				d.disp(effGetParamName, first + int(i), 0, n);
				std::printf("     knob 1 -> 127: %s %s -> %s\n", n, at0[i].c_str(), at127[i].c_str());
				changed++;
			}
		check(changed > 0, "Perf Knob 1 edits its assigned parameters, and they show it");
		auto saved_pe = d.chunk();
		{
			Instance r(entry);
			r.disp(effSetChunk, 0, VstIntPtr(saved_pe.size()), saved_pe.data());
			r.run(0.8);
			check(r.display(k1) == "127" && snapshot(r) == at127, "a project restores the knob and its edits");
		}
		d.midi(0xB0, 19, 0);   // CC19 = Perf Knob 1
		d.run(0.3);
		check(d.display(k1) == "0", "CC19 moves Perf Knob 1");
		const auto back = snapshot(d);   // the knob-0 values (not necessarily the stored ones)
		check(back != at127, "knob 1 back to 0 edits again");
		for (int s = 0; s < 4; s++) d.e->setParameter(d.e, pe[s], 0.0f);
		d.run(0.1);
		d.midi(0xB0, 19, 127);
		d.run(0.3);
		check(snapshot(d) == back, "with PE1-4 off the knob edits nothing");
		d.midi(0xB0, 99, 0); d.midi(0xB0, 98, 6); d.midi(0xB0, 6, 127);   // NRPN 00 06: PE1 on
		d.run(0.1);
		check(d.display(pe[0]) == "On" && d.display(pe[1]) == "Off", "NRPN PE1 On");
		const int arp = d.param("Arp On");
		d.midi(0xB0, 98, 2); d.midi(0xB0, 6, 127);   // NRPN 00 02: arpeggiator on
		d.run(0.1);
		check(d.display(arp) == "On", "NRPN Arpeggio On");
		d.midi(0xB0, 97, 0);   // data decrement: off
		d.run(0.1);
		check(d.display(arp) == "Off", "NRPN data decrement turns it off");
		const int kc1 = d.param("Knob1 Ctrl");
		d.e->setParameter(d.e, kc1, 25.0f / 100.0f);   // CC#20 (Off, 4 bend/AT choices, then CC#0..95)
		d.run(0.1);
		d.midi(0xB0, 20, 100);
		d.run(0.2);
		std::printf("     Knob1 Ctrl %s, after CC20 100: Perf Knob 1 %s\n", d.display(kc1).c_str(), d.display(k1).c_str());
		check(d.display(kc1) == "CC#20" && d.display(k1) == "100", "Knob1 Ctrl CC#20: CC20 turns Perf Knob 1");
		d.e->setParameter(d.e, kc1, 24.0f / 100.0f);   // back to CC#19
		d.run(0.1);
	}
	{
		// Define editors: PE Param of set 1 / knob 1 redirected to F1 Cutoff takes effect on the next
		// knob move; a pattern step edit; a project keeps both
		Instance d(entry);
		d.disp(effSetProgram, 0, 0);
		d.run(0.8);
		const int k1 = d.param("Perf Knob 1"), pp = d.param("PE Param"), cut = d.param("F1 Cutoff"), wf = d.param("O1S WaveForm");
		d.e->setParameter(d.e, d.param("PE Ed Set"), 0.0f);
		d.e->setParameter(d.e, d.param("PE Ed Knob"), 0.0f);
		d.run(0.1);
		const std::string stored = d.display(pp);
		d.e->setParameter(d.e, pp, 28.0f / 255.0f);   // PE #28
		d.run(0.1);
		const std::string cut0 = d.display(cut), wf0 = d.display(wf);
		d.e->setParameter(d.e, k1, 1.0f);
		d.run(0.3);
		std::printf("     PE1 knob 1: %s -> %s; knob to 127: F1 Cutoff %s -> %s, O1S WaveForm %s -> %s\n", stored.c_str(),
		            d.display(pp).c_str(), cut0.c_str(), d.display(cut).c_str(), wf0.c_str(), d.display(wf).c_str());
		check(d.display(pp) == "F1 Cutoff" && d.display(cut) != cut0, "PE Define: knob 1 now edits F1 Cutoff");
		const int pat = d.param("Arp Pattern"), step = d.param("Pat Ed Step"), pv = d.param("Pat Velocity");
		d.e->setParameter(d.e, pat, 5.0f / 9.0f);   // Pat1
		d.run(0.1);
		d.e->setParameter(d.e, step, 2.0f / 23.0f); // step 3
		d.run(0.1);
		d.e->setParameter(d.e, pv, 32.0f / 126.0f); // velocity 33
		d.run(0.1);
		check(d.display(pv) == "33", "Pat1 step 3 velocity edited");
		auto saved = d.chunk();
		Instance r(entry);
		r.disp(effSetChunk, 0, VstIntPtr(saved.size()), saved.data());
		r.run(0.8);
		r.e->setParameter(r.e, r.param("PE Ed Knob"), 1.0f / 4.0f);   // look elsewhere, then back
		r.run(0.1);
		r.e->setParameter(r.e, r.param("PE Ed Knob"), 0.0f);
		r.e->setParameter(r.e, r.param("Pat Ed Step"), 0.0f);
		r.run(0.1);
		r.e->setParameter(r.e, r.param("Pat Ed Step"), 2.0f / 23.0f);
		r.run(0.1);
		std::printf("     restored: PE1 knob 1 %s, Pat1 step 3 velocity %s\n", r.display(r.param("PE Param")).c_str(), r.display(r.param("Pat Velocity")).c_str());
		check(r.display(r.param("PE Param")) == "F1 Cutoff" && r.display(r.param("Pat Velocity")) == "33",
		      "a project keeps the PE Define and pattern edits");
		// polyphonic aftertouch on the held key turns a knob assigned to aftertouch (Knob1 Ctrl = ATouch)
		r.e->setParameter(r.e, r.param("Knob1 Ctrl"), 4.0f / 100.0f);
		r.run(0.1);
		r.midi(0x90, 60, 100);
		r.midi(0xA0, 60, 127);
		r.run(0.2);
		std::printf("     poly aftertouch 127 on the held key: Perf Knob 1 %s\n", r.display(r.param("Perf Knob 1")).c_str());
		check(r.display(r.param("Perf Knob 1")) == "31", "poly aftertouch acts as the Prophecy's aftertouch (knob on ATouch: first ramp step 31)");
		r.midi(0x80, 60, 0);
		r.midi(0xB0, 74, 33);
		r.run(0.05);
		std::printf("     MIDI In 1..3: %s | %s | %s\n", r.display(r.param("MIDI In 1")).c_str(), r.display(r.param("MIDI In 2")).c_str(),
		            r.display(r.param("MIDI In 3")).c_str());
		check(r.display(r.param("MIDI In 1")) == "B0 4A 21" && r.display(r.param("MIDI In 2")) == "80 3C 00", "MIDI In shows the last messages, newest first");
		// MIDI Log: a background thread appends what arrives to Content/midi_log.txt
		r.e->setParameter(r.e, r.param("MIDI Log"), 1.0f);
		r.run(0.02);
		r.midi(0xB9, 0x18, 0x42);
		r.run(0.02);
		r.midi(0x90, 60, 100);
		r.run(1.2);   // a full second of audio: a LOAD line
		r.midi(0x80, 60, 0);
		std::this_thread::sleep_for(std::chrono::milliseconds(700));
		r.e->setParameter(r.e, r.param("MIDI Log"), 0.0f);
		r.run(0.02);
		bool logged = false, load_line = false;
		for (const char *dir : { "Content", "../Content", "../../Content" })
		{
			std::ifstream f(std::string(dir) + "/midi_log.txt");
			std::string line, last, load;
			while (std::getline(f, line))
			{
				if (line.find("B9 18 42") != std::string::npos) last = line;
				if (line.find(" LOAD avg ") != std::string::npos) load = line;
			}
			if (!last.empty())
			{
				std::printf("     %s/midi_log.txt: %s | %s\n", dir, last.c_str(), load.c_str());
				logged = true;
				load_line = !load.empty();
				break;
			}
		}
		check(logged, "MIDI Log writes the received messages to Content/midi_log.txt");
		check(load_line, "MIDI Log writes the engine load once a second (LOAD lines)");
		char mpe[] = "MPE";
		check(r.disp(effCanDo, 0, 0, mpe) == 1, "the plugin tells the host it takes MPE");
		r.midi(0xB0, 120, 0);   // All Sound Off
		r.run(0.1);
	}
	{
		// Stop on the MPC: the host suspends and resumes the plugin (no MIDI). A held note on the
		// program that keeps sounding longest after All Sound Off goes quiet; the next note plays.
		Instance s(entry);
		s.disp(effSetProgram, 0, 0);
		s.run(0.8);
		const int load = s.param("Engine Load");
		s.midi(0x90, 60, 110);
		const double held = s.run(1.5);
		const float load_playing = s.e->getParameter(s.e, load);
		s.disp(effMainsChanged, 0, 0);
		s.disp(effMainsChanged, 0, 1);
		s.run(0.05);
		const double after = s.run(0.3);
		s.run(2.5);   // the program keeps decaying for ~11 s behind the fade; the engine sleeps 1 s after it
		const float load_stopped = s.e->getParameter(s.e, load);
		std::printf("     Stop: Engine Load playing %.2f%%, 2.8 s after Stop %.2f%%\n", 100.0 * load_playing, 100.0 * load_stopped);
		check(load_stopped < 0.25f * load_playing, "after Stop the engine sleeps (Engine Load drops) although the program still decays");
		s.midi(0x90, 64, 110);
		s.run(0.05);
		const double next = s.run(0.3);
		s.midi(0x80, 64, 0);
		std::printf("     Stop (suspend / resume): held note rms %.4f, after %.6f, next note %.4f\n", held, after, next);
		check(held > 1e-3 && after < 1e-6 && next > 1e-3, "host reset (MPC Stop) silences a held note; the next note sounds");
	}
	{
		// Voices: the voices switched on take the program's edits (Out Level 0 stays silent on all of
		// them); then a chord on 3 voices sounds as three notes
		Instance v(entry);
		const int voices = v.param("Voices"), out = v.param("Out Level");
		v.disp(effSetProgram, 0, 21);
		v.run(0.8);
		auto chord = [&](std::initializer_list<int> notes) {
			for (int n : notes) v.midi(0x90, n, 100);
			v.run(0.3);
			const double r = v.run(0.3);
			for (int n : notes) v.midi(0x80, n, 0);
			v.run(1.0);
			return r;
		};
		const double one = chord({ 60 });
		const float out_level = v.e->getParameter(v.e, out);
		v.e->setParameter(v.e, out, 0.0f);   // an edit while one voice plays
		v.run(0.2);
		v.e->setParameter(v.e, voices, (3 - 1) / float(kp_max_voices() - 1));
		const std::string shown = v.display(voices);
		v.run(1.0);   // the new voices take the current state
		const double edited = chord({ 60, 64, 67 });
		v.e->setParameter(v.e, out, out_level);
		v.run(0.3);
		const double three = chord({ 60, 64, 67 });
		std::printf("     Voices %s: one note rms %.4f; chord with Out Level 0 %.6f; chord %.4f\n", shown.c_str(), one, edited, three);
		check(shown == "3" && edited < 0.05 * one, "Voices 1 -> 3: the voices switched on take the program's edits");
		check(three > 1.4 * one, "Voices 3: a three-note chord sounds as three notes");
	}
	{
		// The Perf Knobs show where they agree with the program's own values (program 60: knob 1 is
		// stored at 0, where a first move would change its parameters; it agrees at 2-3): turning
		// it away and back to the shown position gives the program's values back
		Instance g(entry);
		g.disp(effSetProgram, 0, 60);
		g.run(0.8);
		const int k1 = g.param("Perf Knob 1"), first = g.param("Hold"), last = g.param("Porta SW");
		auto snapshot = [&] {
			std::vector<std::string> v;
			for (int i = first; i < last; i++) v.push_back(g.display(i));
			return v;
		};
		const std::string shown = g.display(k1);
		const int x = std::atoi(shown.c_str());
		const auto loaded = snapshot();
		g.e->setParameter(g.e, k1, float(x + 40) / 127.0f);
		g.run(0.3);
		const auto away = snapshot();
		g.e->setParameter(g.e, k1, float(x) / 127.0f);
		g.run(0.3);
		const auto back = snapshot();
		std::printf("     program 60: Perf Knob 1 shows %s\n", shown.c_str());
		check(x != 0 && away != loaded && back == loaded, "Perf Knob 1 shows the position that agrees with the program (back there, its values return)");
	}
	{
		// Voices raised while a note plays (Perf Knob 1 moved first): the note plays on
		// undisturbed: the output equals a run without the change, sample for sample
		Instance a(entry), b(entry);
		std::this_thread::sleep_for(std::chrono::seconds(2));   // the other voices load in the background
		auto capture = [](Instance &v, double seconds) {
			std::vector<float> o;
			float *out[2] = { v.l.data(), v.r.data() };
			for (int k = int(seconds * 44100 / 128); k > 0; k--)
			{
				v.e->processReplacing(v.e, nullptr, out, 128);
				o.insert(o.end(), v.l.begin(), v.l.end());
				o.insert(o.end(), v.r.begin(), v.r.end());
			}
			return o;
		};
		for (Instance *v : { &a, &b })
		{
			v->disp(effSetProgram, 0, 21);
			v->run(0.8);
			v->e->setParameter(v->e, v->param("Perf Knob 1"), 1.0f);
			v->run(0.2);
			v->midi(0x90, 60, 100);
			v->run(0.4);
		}
		a.e->setParameter(a.e, a.param("Voices"), (4 - 1) / float(kp_max_voices() - 1));
		const auto oa = capture(a, 1.0), ob = capture(b, 1.0);
		double diff = 0, peak = 0;
		for (size_t i = 0; i < oa.size(); i++)
		{
			diff = std::max(diff, double(std::fabs(oa[i] - ob[i])));
			peak = std::max(peak, double(std::fabs(ob[i])));
		}
		std::printf("     Voices 1 -> %s during a note: largest difference %.3g (peak %.3f)\n", a.display(a.param("Voices")).c_str(), diff, peak);
		check(peak > 1e-3 && oa == ob, "Voices raised during a note: no dropout, the note plays on sample for sample");
	}
	{
		// the panel controllers: a Wheel 1 / Wheel 2 parameter move sounds exactly like the MIDI message the
		// program assigns to it (every factory program: Wheel 1 pitch bend, Wheel 2 CC#1)
		auto capture = [](Instance &v, double seconds) {
			std::vector<float> o;
			float *out[2] = { v.l.data(), v.r.data() };
			for (int k = int(seconds * 44100 / 128); k > 0; k--)
			{
				v.e->processReplacing(v.e, nullptr, out, 128);
				o.insert(o.end(), v.l.begin(), v.l.end());
				o.insert(o.end(), v.r.begin(), v.r.end());
			}
			return o;
		};
		struct Case { const char *param; float norm; int s, d1, d2; const char *what; };
		const Case cases[] = {
			{ "Wheel 2", 1.0f, 0xB0, 1, 127, "Wheel 2 at 127 sounds the same as MIDI CC#1 127" },
			{ "Wheel 1", 1.0f, 0xE0, 0, 8192 / 128 + 63, "Wheel 1 at +63 sounds the same as pitch bend +63/64" },
		};
		for (const Case &c : cases)
		{
			Instance p(entry), m(entry), still(entry);
			for (Instance *v : { &p, &m, &still })
			{
				v->disp(effSetProgram, 0, 60);
				v->run(0.8);
				v->midi(0x90, 60, 100);
				v->run(0.3);
			}
			p.e->setParameter(p.e, p.param(c.param), c.norm);
			if (c.s == 0xE0)
				m.midi(0xE0, (8192 + 63 * 128) & 127, (8192 + 63 * 128) >> 7);
			else
				m.midi(c.s, c.d1, c.d2);
			const auto op = capture(p, 1.0), om = capture(m, 1.0), os = capture(still, 1.0);
			double diff = 0, peak = 0, moved = 0;
			for (size_t i = 0; i < op.size(); i++)
			{
				diff = std::max(diff, double(std::fabs(op[i] - om[i])));
				moved = std::max(moved, double(std::fabs(op[i] - os[i])));
				peak = std::max(peak, double(std::fabs(om[i])));
			}
			std::printf("     %s %s: largest difference %.3g from the MIDI message, %.3g from not moving it (peak %.3f)\n", c.param,
			            p.display(p.param(c.param)).c_str(), diff, moved, peak);
			check(peak > 1e-3 && op == om && moved > 1e-3, c.what);
		}
	}
	{
		// Model1/Model2 Ctrl 1-16 (MODEL > OSC1 / OSC2) edit and show the active model's parameters
		Instance m(entry);
		m.disp(effSetProgram, 0, 0);
		m.run(0.5);
		const int oscset = m.param("OSC Set"), h1 = m.param("Model1 Ctrl 1"), h2 = m.param("Model2 Ctrl 1");
		m.e->setParameter(m.e, oscset, 9 / 11.0f);   // 10 Brass: OSC1 Brass, no OSC2
		m.run(0.3);
		const int instr = m.param("O1B Instr");
		std::printf("     OSC Set %s: Model1 Ctrl 1 %s (O1B Instr %s), Model2 Ctrl 1 %s\n", m.display(oscset).c_str(),
		            m.display(h1).c_str(), m.display(instr).c_str(), m.display(h2).c_str());
		check(m.display(h1) == m.display(instr) && m.display(h2) == "-", "Brass: Model1 Ctrl 1 shows the Brass instrument, OSC2's helpers none");
		m.e->setParameter(m.e, h1, 1.0f);
		m.run(0.2);
		std::printf("     Model1 Ctrl 1 to the end: O1B Instr %s, Model1 Ctrl 1 %s\n", m.display(instr).c_str(), m.display(h1).c_str());
		check(m.display(instr) == "Horn" && m.display(h1) == "Horn", "turning Model1 Ctrl 1 edits the Brass instrument");
		m.e->setParameter(m.e, oscset, 0.0f);   // 1 Std/Std
		m.run(0.3);
		const int wave = m.param("O1S Wave");
		std::printf("     OSC Set %s: Model1 Ctrl 1 %s (O1S Wave %s)\n", m.display(oscset).c_str(), m.display(h1).c_str(), m.display(wave).c_str());
		check(m.display(h1) == m.display(wave) && m.display(h2) == m.display(m.param("O2S Wave")), "Std/Std: the helpers follow OSC Set to the Standard models");
	}
	{
		// a project saved with a MODEL page edit and Wheel 2 up reopens with both; a project saved by
		// 0.1.x (none of the wheel, help and MODEL page parameters) reopens with its edits
		Instance a(entry);
		a.disp(effSetProgram, 0, 60);
		a.run(0.5);
		const int oscset = a.param("OSC Set"), h1 = a.param("Model1 Ctrl 1"), instr = a.param("O1B Instr");
		const int w1 = a.param("Wheel 1"), w2 = a.param("Wheel 2"), help = a.param("Help");
		a.e->setParameter(a.e, oscset, 9 / 11.0f);   // 10 Brass
		a.run(0.3);
		a.e->setParameter(a.e, h1, 1.0f);            // MODEL > OSC1: Instrument to the end (Horn)
		a.e->setParameter(a.e, w2, 1.0f);            // Wheel 2 at 127
		a.run(0.3);
		const auto saved = a.chunk();
		{
			Instance b(entry);
			b.disp(effSetChunk, 0, VstIntPtr(saved.size()), (void *)saved.data());
			b.run(0.8);
			std::printf("     restored: OSC Set %s, O1B Instr %s, Model1 Ctrl 1 %s, Wheel 2 %s\n", b.display(oscset).c_str(),
			            b.display(instr).c_str(), b.display(h1).c_str(), b.display(w2).c_str());
			check(b.display(oscset) == a.display(oscset) && b.display(instr) == "Horn" && b.display(h1) == "Horn",
			      "a project restores a MODEL page edit, and the page shows it");
		}
		{
			// restored at 127, Wheel 2 sounds exactly like the same project with Wheel 2 at 0 and CC#1 127 sent
			const auto at0 = edit_chunk(saved, ~0u, "wheel2", 0.0f);
			Instance p(entry), m(entry), still(entry);
			p.disp(effSetChunk, 0, VstIntPtr(saved.size()), (void *)saved.data());
			m.disp(effSetChunk, 0, VstIntPtr(at0.size()), (void *)at0.data());
			still.disp(effSetChunk, 0, VstIntPtr(at0.size()), (void *)at0.data());
			m.midi(0xB0, 1, 127);
			std::vector<float> o[3];
			Instance *v[3] = { &p, &m, &still };
			for (int i = 0; i < 3; i++)
			{
				v[i]->run(0.8);
				v[i]->midi(0x90, 60, 100);
				float *out[2] = { v[i]->l.data(), v[i]->r.data() };
				for (int k = int(1.0 * 44100 / 128); k > 0; k--)
				{
					v[i]->e->processReplacing(v[i]->e, nullptr, out, 128);
					o[i].insert(o[i].end(), v[i]->l.begin(), v[i]->l.end());
					o[i].insert(o[i].end(), v[i]->r.begin(), v[i]->r.end());
				}
			}
			double diff = 0, moved = 0, peak = 0;
			for (size_t i = 0; i < o[0].size(); i++)
			{
				diff = std::max(diff, double(std::fabs(o[0][i] - o[1][i])));
				moved = std::max(moved, double(std::fabs(o[0][i] - o[2][i])));
				peak = std::max(peak, double(std::fabs(o[1][i])));
			}
			std::printf("     restored Wheel 2 %s: largest difference %.3g from CC#1 127, %.3g from Wheel 2 at 0 (peak %.3f)\n",
			            p.display(w2).c_str(), diff, moved, peak);
			check(p.display(w2) == "127" && peak > 1e-3 && o[0] == o[1] && moved > 1e-3, "a project restores Wheel 2's position and sends it");
		}
		{
			const auto old = edit_chunk(saved, std::uint32_t(w1));   // the parameters before Wheel 1: a 0.1.x project
			Instance c(entry);
			c.disp(effSetChunk, 0, VstIntPtr(old.size()), (void *)old.data());
			c.run(0.8);
			std::printf("     0.1.x project (%d of %d parameters): O1B Instr %s, Model1 Ctrl 1 %s, Wheel 2 %s, Help %s\n", w1,
			            c.e->numParams, c.display(instr).c_str(), c.display(h1).c_str(), c.display(w2).c_str(), c.display(help).c_str());
			check(c.display(oscset) == a.display(oscset) && c.display(instr) == "Horn" && c.display(h1) == "Horn" &&
			          c.display(w2) == "0" && c.display(help) == a.display(help),
			      "a 0.1.x project restores its edits, the MODEL page shows them, the new parameters start at their defaults");
		}
	}
	{
		// MIDI CC 118 picks a skin page, CC 102-117 turn its 16 controls (page_slots.inc): the values and the sound
		// of the same edit on the screen. A CC edit reaches the engine one block after a host edit (MIDI is read
		// after the block's edits are sent), so the screen edit below is made one block later.
		auto capture = [](Instance &v, double seconds) {
			std::vector<float> o;
			float *out[2] = { v.l.data(), v.r.data() };
			for (int k = int(seconds * 44100 / 128); k > 0; k--)
			{
				v.e->processReplacing(v.e, nullptr, out, 128);
				o.insert(o.end(), v.l.begin(), v.l.end());
				o.insert(o.end(), v.r.begin(), v.r.end());
			}
			return o;
		};
		struct Case { int program, page, slot, value; const char *helper, *param; float norm; const char *what; };
		const Case cases[] = {
			{ 0, 11, 1, 127, nullptr, "F1 Cutoff", 1.0f, "FILTER1 control 2 (CC 103) at 127 sounds the same as F1 Cutoff turned to the end" },
			{ 60, 7, 0, 127, "Model1 Ctrl 1", "O1B Instr", 1.0f, "MODEL > OSC1 control 1 (CC 102) at 127 edits the Brass instrument like the page's knob" },
		};
		for (const Case &c : cases)
		{
			Instance p(entry), m(entry), still(entry);
			for (Instance *v : { &p, &m, &still })
			{
				v->disp(effSetProgram, 0, c.program);
				v->run(0.5);
				if (c.helper)
				{
					v->e->setParameter(v->e, v->param("OSC Set"), 9 / 11.0f);   // 10 Brass
					v->run(0.3);
				}
				v->midi(0x90, 60, 100);
				v->run(0.3);
			}
			p.midi(0xB0, 118, c.page);
			p.midi(0xB0, 102 + c.slot, c.value);
			const auto first = capture(p, 128 / 44100.0), mfirst = capture(m, 128 / 44100.0);
			capture(still, 128 / 44100.0);
			m.e->setParameter(m.e, m.param(c.helper ? c.helper : c.param), c.norm);
			const auto op = capture(p, 1.0), om = capture(m, 1.0), os = capture(still, 1.0);
			double diff = 0, moved = 0, peak = 0;
			for (size_t i = 0; i < op.size(); i++)
			{
				diff = std::max(diff, double(std::fabs(op[i] - om[i])));
				moved = std::max(moved, double(std::fabs(op[i] - os[i])));
				peak = std::max(peak, double(std::fabs(om[i])));
			}
			const int t = p.param(c.param);
			std::printf("     CC 118 %d, CC %d %d: %s %s (screen: %s); largest difference %.3g from the screen edit, %.3g from none (peak %.3f)\n",
			            c.page, 102 + c.slot, c.value, c.param, p.display(t).c_str(), m.display(t).c_str(), diff, moved, peak);
			check(first == mfirst && p.display(t) == m.display(t) && peak > 1e-3 && op == om && moved > 1e-3, c.what);
		}
		Instance a(entry);
		a.disp(effSetProgram, 0, 0);
		a.run(0.3);
		const int w1 = a.param("Wheel 1");
		int shown[3] = {};
		const int vals[3] = { 0, 64, 127 };
		a.midi(0xB0, 118, 0);   // PLAY > PERF: control 13 is Wheel 1 (-64..+63)
		for (int k = 0; k < 3; k++)
		{
			a.midi(0xB0, 114, vals[k]);
			a.run(0.05);
			shown[k] = std::atoi(a.display(w1).c_str());
		}
		std::printf("     PERF control 13 (CC 114) at 0, 64, 127: Wheel 1 %d, %d, %d\n", shown[0], shown[1], shown[2]);
		check(shown[0] == -64 && shown[1] == 0 && shown[2] == 63, "a range around 0 has 0 at CC value 64");
		a.midi(0xB0, 118, 19);   // EG/LFO > LFO1: control 12 is empty
		a.run(0.05);
		std::vector<float> before(size_t(a.e->numParams));
		for (int i = 0; i < a.e->numParams; i++)
			before[size_t(i)] = a.e->getParameter(a.e, i);
		a.midi(0xB0, 113, 127);
		a.run(0.05);
		std::string changed;   // Engine Load and MIDI In 1-3 are readouts: they move by themselves
		const int load = a.param("Engine Load"), in1 = a.param("MIDI In 1");
		for (int i = 0; i < a.e->numParams; i++)
			if (i != load && (i < in1 || i > in1 + 2) && a.e->getParameter(a.e, i) != before[size_t(i)])
			{
				char b[256] = {};
				a.disp(effGetParamName, i, 0, b);
				changed += std::string(" ") + b;
			}
		std::printf("     CC 118 19, CC 113 127 (LFO1 control 12, empty): parameters changed:%s\n", changed.empty() ? " none" : changed.c_str());
		check(changed.empty(), "a CC for an empty slot changes no parameter");
	}
	{
		// Transpose (the Prophecy's global Key Transpose, `90 vv` to the H8; not part of a program): with
		// Transpose Position Post-KBD (the default) +12 on key 60 sounds sample for sample like key 72; Pre-TG shown
		auto note = [&](int transpose, int key, int pos) {
			Instance x(entry);
			x.disp(effSetProgram, 0, 0);
			x.e->setParameter(x.e, x.param("Transpose"), float(transpose + 12) / 24.0f);
			x.e->setParameter(x.e, x.param("Transp Pos"), float(pos));
			x.run(0.6);
			x.midi(0x90, key, 100);
			std::vector<float> o;
			float *out[2] = { x.l.data(), x.r.data() };
			for (int k = int(0.8 * 44100 / 128); k > 0; k--)
			{
				x.e->processReplacing(x.e, nullptr, out, 128);
				o.insert(o.end(), x.l.begin(), x.l.end());
			}
			return o;
		};
		auto diff = [](const std::vector<float> &a, const std::vector<float> &b) {
			double d = 0;
			for (size_t i = 0; i < a.size() && i < b.size(); i++)
				d = std::max(d, double(std::fabs(a[i] - b[i])));
			return d;
		};
		const auto t12k60 = note(12, 60, 0), t0k72 = note(0, 72, 0), t0k60 = note(0, 60, 0), pre12k60 = note(12, 60, 1);
		double peak = 0;
		for (float v : t0k72)
			peak = std::max(peak, double(std::fabs(v)));
		std::printf("     Transpose +12 key 60 vs key 72: largest difference %.3g; vs key 60 untransposed: %.3g; Pre-TG +12 key 60 vs key 72: %.3g, vs Post-KBD: %.3g (peak %.3f)\n",
		            diff(t12k60, t0k72), diff(t12k60, t0k60), diff(pre12k60, t0k72), diff(pre12k60, t12k60), peak);
		check(peak > 1e-3 && t12k60 == t0k72 && diff(t12k60, t0k60) > 1e-3, "Transpose +12 (Post-KBD) plays key 60 exactly as key 72");
		check(pre12k60 == t0k72, "Transpose +12 (Pre-TG) plays key 60 exactly as key 72 too");
		// a Transpose change while a key is held: its note-off still ends the note it started
		auto held = [&](bool change) {
			Instance x(entry);
			x.disp(effSetProgram, 0, 0);
			x.run(0.6);
			x.midi(0x90, 60, 100);
			x.run(0.3);
			if (change)
				x.e->setParameter(x.e, x.param("Transpose"), 24.0f / 24.0f);   // +12
			x.run(0.1);
			x.midi(0x80, 60, 0);
			std::vector<float> o;
			float *out[2] = { x.l.data(), x.r.data() };
			for (int k = int(2.0 * 44100 / 128); k > 0; k--)
			{
				x.e->processReplacing(x.e, nullptr, out, 128);
				o.insert(o.end(), x.l.begin(), x.l.end());
			}
			return o;
		};
		const auto kept = held(false), moved = held(true);
		std::printf("     key 60 held, Transpose 0 -> +12, released: largest difference %.3g from not changing it\n", diff(kept, moved));
		check(kept == moved, "a Transpose change while a key is held does not change or hang its note");
	}
	{
		// Morph (PLAY > PERF / MORPH): Capture keeps the sound you play; Morph blends from your sound (0%) to
		// Morph To's (100%). The same OSC Set: one engine, the numbers glide. A different one: a second voice plays
		// the target and the two crossfade. Every instance below runs the same time before its note, so the
		// engines' free-running parts agree and the output can be compared sample for sample.
		auto loaded = [](std::initializer_list<Instance *> xs) {   // each instance loads its other voices in the background
			for (Instance *x : xs)
				for (int i = 0; i < 3000 && x->disp(effVendorSpecific, 0x4b50766c) < 8; i++)
					std::this_thread::sleep_for(std::chrono::milliseconds(10));
		};
		auto note_out = [](Instance &x) {
			x.midi(0x90, 60, 100);
			std::vector<float> o;
			float *out[2] = { x.l.data(), x.r.data() };
			for (int k = int(0.6 * 44100 / 128); k > 0; k--)
			{
				x.e->processReplacing(x.e, nullptr, out, 128);
				o.insert(o.end(), x.l.begin(), x.l.end());
			}
			x.midi(0x80, 60, 0);
			x.run(0.3);
			return o;
		};
		auto diff = [](const std::vector<float> &u, const std::vector<float> &v) {
			double d = 0;
			for (size_t i = 0; i < u.size() && i < v.size(); i++)
				d = std::max(d, double(std::fabs(u[i] - v[i])));
			return d;
		};
		auto peak = [](const std::vector<float> &u) {
			double p = 0;
			for (float v : u)
				p = std::max(p, double(std::fabs(v)));
			return p;
		};
		Instance probe(entry);
		const int count = probe.e->numPrograms, to_max = 4 + count - 1;
		const int morph = probe.param("Morph"), capture = probe.param("Capture"), to = probe.param("Morph To");
		const int cut = probe.param("F1 Cutoff"), reso = probe.param("F1 Reso"), oscset = probe.param("OSC Set");
		auto set_to = [&](Instance &x, int v) { x.e->setParameter(x.e, to, float(v) / float(to_max)); };
		// 1. the same OSC Set: program 0 captured, then edited; Morph 100% sounds like program 0, 0% like the edits
		auto edited = [&](Instance &x, bool cap, int m) {
			x.disp(effSetProgram, 0, 0);
			x.run(0.3);
			if (cap)
				x.e->setParameter(x.e, capture, 1.0f);
			x.run(0.05);
			if (m >= 0)
			{
				x.e->setParameter(x.e, cut, 0.2f);
				x.e->setParameter(x.e, reso, 0.8f);
			}
			x.run(0.05);
			if (m > 0)
				x.e->setParameter(x.e, morph, float(m) / 100.0f);
			x.run(0.5);
		};
		Instance a1(entry), plain(entry), edits(entry), a0(entry), half(entry), undo(entry);
		loaded({ &a1, &plain, &edits, &a0, &half, &undo });
		{   // the two edits made and set back by hand, no Morph
			undo.disp(effSetProgram, 0, 0);
			undo.run(0.3);
			const float c0 = undo.e->getParameter(undo.e, cut), r0 = undo.e->getParameter(undo.e, reso);
			undo.run(0.05);
			undo.e->setParameter(undo.e, cut, 0.2f);
			undo.e->setParameter(undo.e, reso, 0.8f);
			undo.run(0.05);
			undo.e->setParameter(undo.e, cut, c0);
			undo.e->setParameter(undo.e, reso, r0);
			undo.run(0.5);
		}
		edited(a1, true, 100);
		edited(plain, false, -1);   // program 0 as it is
		edited(edits, false, 0);    // the edits, no Morph
		edited(a0, true, 0);        // captured, edited, Morph 0
		edited(half, true, 50);
		const std::string shown_to = a1.display(to), shown_cut = a1.display(cut), edits_cut = edits.display(cut);
		const auto o1 = note_out(a1), op = note_out(plain), oe = note_out(edits), o0 = note_out(a0), oh = note_out(half), ou = note_out(undo);
		std::printf("     the two edits set back by hand (no Morph): difference from program 0 as it is %.3g; from Morph 100%%: %.3g\n", diff(ou, op), diff(ou, o1));
		std::printf("     Capture, F1 Cutoff and Reso edited: Morph To \"%s\"; Morph 100%%: F1 Cutoff still shows %s (edited %s); difference from program 0 as it is %.3g; Morph 0%%: from the edits %.3g; 50%%: %.3g from 0%%, %.3g from 100%% (peak %.3f)\n",
		            shown_to.c_str(), shown_cut.c_str(), edits_cut.c_str(), diff(o1, op), diff(o0, oe), diff(oh, o0), diff(oh, o1), peak(op));
		check(shown_to == "Capture 1" && shown_cut == edits_cut, "Capture keeps the sound in Capture 1 and Morph To shows it; Morph leaves your settings as they are");
		check(peak(op) > 1e-3 && o1 == ou && o0 == oe, "the same OSC Set: Morph 100% plays the captured sound (as setting it back by hand does), 0% yours, sample for sample");
		check(diff(oh, o0) > 1e-3 && diff(oh, o1) > 1e-3, "Morph 50% is between the two");
		{
			// 1b. the same OSC Set with a chain switch differing (F1 Type): a second voice runs the captured sound's
			// filters and effects on the same oscillators and the two outputs crossfade, so the switch blends: Morph
			// changes the sound as much from 49% to 51% as from 40% to 42% (switched at 50%, it would jump there)
			const int ftype = probe.param("F1 Type");
			auto typed = [&](Instance &x, int m) {
				x.disp(effSetProgram, 0, 0);
				x.run(0.3);
				x.e->setParameter(x.e, capture, 1.0f);
				x.run(0.05);
				x.e->setParameter(x.e, ftype, x.e->getParameter(x.e, ftype) < 0.5f ? 1.0f : 0.0f);
				x.run(0.05);
				x.e->setParameter(x.e, morph, float(m) / 100.0f);
				x.run(0.5);
			};
			Instance m40(entry), m42(entry), m49(entry), m51(entry), m0(entry);
			loaded({ &m40, &m42, &m49, &m51, &m0 });
			typed(m40, 40);
			typed(m42, 42);
			typed(m49, 49);
			typed(m51, 51);
			typed(m0, 0);
			const std::string shown = m51.display(ftype);
			const auto q40 = note_out(m40), q42 = note_out(m42), q49 = note_out(m49), q51 = note_out(m51), q0 = note_out(m0);
			const double d0 = diff(q40, q42), d1 = diff(q49, q51);
			std::printf("     F1 Type edited (shows %s), Morph toward the capture: 40 -> 42%% changes the output by %.4g, 49 -> 51%% by %.4g; 0%% vs 51%%: %.4g\n",
			            shown.c_str(), d0, d1, diff(q0, q51));
			check(d0 > 1e-4 && d1 < 1.5 * d0, "a chain switch (F1 Type) blends across Morph: no step at 50%");
		}
		// 2. a different OSC Set: a second voice plays the target and the two crossfade
		probe.disp(effSetProgram, 0, 0);
		probe.run(0.05);
		const std::string set0 = probe.display(oscset);
		int other = -1;
		for (int q = 1; q < count && other < 0; q++)
		{
			probe.disp(effSetProgram, 0, q);
			probe.run(0.02);
			if (probe.display(oscset) != set0)
				other = q;
		}
		auto toward = [&](Instance &x, int m) {
			x.disp(effSetProgram, 0, 0);
			x.run(0.3);
			set_to(x, 4 + other);
			x.run(0.05);
			x.e->setParameter(x.e, morph, float(m) / 100.0f);
			x.run(0.55);
		};
		Instance b100(entry), b0(entry), target(entry), mine(entry), sw(entry);
		loaded({ &b100, &b0, &target, &mine, &sw });
		toward(b100, 100);
		toward(b0, 0);
		for (Instance *x : { &target, &mine })   // the same blocks as toward()
		{
			x->disp(effSetProgram, 0, x == &target ? other : 0);
			x->run(0.3);
			x->run(0.05);
			x->run(0.55);
		}
		const auto t100 = note_out(b100), t0 = note_out(b0), ot = note_out(target), om = note_out(mine);
		// the second voice starts when Morph leaves 0, so its oscillators' and LFOs' phases differ from a fresh
		// instance's: the same sound, not the same samples. Compared by spectrum (2048 samples from 0.2 s, Hann)
		auto spectrum = [](const std::vector<float> &u) {
			const int n = 2048, start = 8820;
			const double tau = 2.0 * 3.14159265358979323846;
			std::vector<double> mag(512);
			for (int b = 1; b <= 512; b++)
			{
				double re = 0, im = 0;
				for (int i = 0; i < n; i++)
				{
					const double x = (0.5 - 0.5 * std::cos(tau * i / (n - 1))) * u[size_t(start + i)];
					re += x * std::cos(tau * b * i / n);
					im -= x * std::sin(tau * b * i / n);
				}
				mag[size_t(b - 1)] = std::sqrt(re * re + im * im);
			}
			return mag;
		};
		auto similar = [](const std::vector<double> &x, const std::vector<double> &y) {
			double d = 0, nx = 0, ny = 0;
			for (size_t i = 0; i < x.size(); i++)
			{
				d += x[i] * y[i];
				nx += x[i] * x[i];
				ny += y[i] * y[i];
			}
			return nx > 0 && ny > 0 ? d / std::sqrt(nx * ny) : 0.0;
		};
		const auto s100 = spectrum(t100), st = spectrum(ot), sm = spectrum(om);
		const double to_target = similar(s100, st), to_mine = similar(s100, sm), apart = similar(st, sm);
		std::printf("     program %d (OSC Set %s, program 0: %s): Morph 100%%: spectrum like that program's %.3f, like program 0's %.3f (the two programs: %.3f); peak %.3f; Morph 0%%: from program 0 %.3g\n",
		            other, target.display(oscset).c_str(), set0.c_str(), to_target, to_mine, apart, peak(ot), diff(t0, om));
		check(other > 0 && peak(t100) > 1e-3 && to_target > 0.9 && to_target > to_mine + 0.1 && t0 == om,
		      "a different OSC Set: Morph 100% sounds as the target program (a second voice), 0% as yours");
		// a sweep 0 -> 100% while the note holds: no jump (the largest step between samples, against the endpoints')
		sw.disp(effSetProgram, 0, 0);
		sw.run(0.3);
		set_to(sw, 4 + other);
		sw.run(0.05);
		sw.midi(0x90, 60, 100);
		sw.run(0.3);
		double step = 0, prev = 0;
		float *out[2] = { sw.l.data(), sw.r.data() };
		for (int k = 0; k <= 100; k++)
		{
			sw.e->setParameter(sw.e, morph, float(k) / 100.0f);
			sw.e->processReplacing(sw.e, nullptr, out, 128);
			for (int i = 0; i < 128; i++)
			{
				if (k > 0 || i > 0)
					step = std::max(step, double(std::fabs(sw.l[size_t(i)] - prev)));
				prev = sw.l[size_t(i)];
			}
		}
		auto steps = [](const std::vector<float> &u) {
			double d = 0;
			for (size_t i = 1; i < u.size(); i++)
				d = std::max(d, double(std::fabs(u[i] - u[i - 1])));
			return d;
		};
		std::printf("     sweep 0 -> 100%% over 101 blocks: largest step between samples %.3g; program 0's own %.3g, the target's %.3g\n", step, steps(om), steps(ot));
		check(step <= 1.5 * std::max(steps(om), steps(ot)), "a sweep across OSC Sets has no step larger than the two sounds' own");
		{
			// 2b. a target picked at 100% right after a sweep plays at once: every Morph move edits hundreds of
			// parameters, and queued one by one behind the UART they held the second voice's new program back by
			// seconds (an edit not yet sent now takes the latest value: Synth::edit_locked)
			int third = -1;
			const std::string set_other = target.display(oscset);
			for (int q = 1; q < count && third < 0; q++)
			{
				probe.disp(effSetProgram, 0, q);
				probe.run(0.02);
				if (q != other && probe.display(oscset) != set0 && probe.display(oscset) != set_other)
					third = q;
			}
			Instance fast(entry), alone(entry);
			loaded({ &fast, &alone });
			fast.disp(effSetProgram, 0, 0);
			fast.run(0.3);
			set_to(fast, 4 + other);
			fast.run(0.05);
			float *fo[2] = { fast.l.data(), fast.r.data() };
			for (int k = 0; k <= 100; k++)
			{
				fast.e->setParameter(fast.e, morph, float(k) / 100.0f);
				fast.e->processReplacing(fast.e, nullptr, fo, 128);
			}
			set_to(fast, 4 + third);
			fast.run(0.5);
			alone.disp(effSetProgram, 0, third);
			alone.run(0.85);
			const auto of = note_out(fast), oa3 = note_out(alone);
			const double to_third = similar(spectrum(of), spectrum(oa3)), to_other = similar(spectrum(of), spectrum(ot));
			std::printf("     after a sweep to program %d, Morph To program %d at 100%%: a note 0.5 s later is like that program's %.3f, like program %d's %.3f\n",
			            other, third, to_third, other, to_other);
			check(third > 0 && to_third > 0.9 && to_third > to_other, "a target picked at Morph 100% plays within half a second, after a sweep");
			// 2c. a held note, Morph 0 -> 100% -> 0 in 0.6 s, then 10 s of it against the same note never morphed: the
			// same sound (spectrum averaged over 10 s, level). Not sample for sample: an LFO whose rate moved goes on
			// from another point of its cycle, and an envelope still decaying took the target's sustain level.
			Instance back(entry), still(entry);
			loaded({ &back, &still });
			std::vector<float> ob, os;
			for (Instance *x : { &back, &still })
			{
				x->disp(effSetProgram, 0, 0);
				x->run(0.3);
				set_to(*x, 4 + other);
				x->run(0.05);
				x->midi(0x90, 60, 100);
				x->run(0.5);
				float *xo[2] = { x->l.data(), x->r.data() };
				for (int k = 0; k <= 200; k++)
				{
					if (x == &back)
						x->e->setParameter(x->e, morph, float(k <= 100 ? k : 200 - k) / 100.0f);
					x->e->processReplacing(x->e, nullptr, xo, 128);
				}
				auto &o = x == &back ? ob : os;
				for (int k = int(10.0 * 44100 / 128); k > 0; k--)
				{
					x->e->processReplacing(x->e, nullptr, xo, 128);
					o.insert(o.end(), x->l.begin(), x->l.end());
				}
				x->midi(0x80, 60, 0);
			}
			auto avg = [&](const std::vector<float> &u) {   // 2048-sample windows every 0.1 s over the 10 s
				std::vector<double> m(512, 0.0);
				for (size_t s = 0; s + 2048 + 8820 < u.size(); s += 4410)
				{
					const std::vector<float> w(u.begin() + long(s), u.begin() + long(s + 2048 + 8820));
					const auto x = spectrum(w);
					for (size_t i = 0; i < m.size(); i++)
						m[i] += x[i];
				}
				return m;
			};
			auto level = [](const std::vector<float> &u) {
				double e = 0;
				for (float v : u)
					e += double(v) * v;
				return 10.0 * std::log10(e + 1e-30);
			};
			const double same = similar(avg(ob), avg(os)), db = level(ob) - level(os);
			std::printf("     held note, Morph 0 -> 100%% -> 0 toward program %d in 0.6 s: the next 10 s against the note never morphed: spectrum %.3f, level %+.2f dB\n",
			            other, same, db);
			check(same > 0.95 && std::fabs(db) < 2.0, "after Morph goes up and back to 0, a held note sounds as it did");
			// 2d. a held note at Morph 100%, Morph To changed from program `other` to `third`: how soon the note
			// sounds as `third` (50 ms windows against `third` alone, steady)
			{
				Instance sw2(entry), ref3(entry);
				loaded({ &sw2, &ref3 });
				sw2.disp(effSetProgram, 0, 0);
				sw2.run(0.3);
				set_to(sw2, 4 + other);
				sw2.run(0.05);
				sw2.e->setParameter(sw2.e, morph, 1.0f);
				sw2.run(0.3);
				sw2.midi(0x90, 60, 100);
				sw2.run(1.0);
				ref3.disp(effSetProgram, 0, third);
				ref3.run(0.3);
				ref3.midi(0x90, 60, 100);
				ref3.run(1.0);
				std::vector<float> o3;
				float *ro[2] = { ref3.l.data(), ref3.r.data() };
				for (int k = int(0.5 * 44100 / 128); k > 0; k--)
				{
					ref3.e->processReplacing(ref3.e, nullptr, ro, 128);
					o3.insert(o3.end(), ref3.l.begin(), ref3.l.end());
				}
				set_to(sw2, 4 + third);
				std::vector<float> oc;
				float *so[2] = { sw2.l.data(), sw2.r.data() };
				for (int k = int(2.0 * 44100 / 128); k > 0; k--)
				{
					sw2.e->processReplacing(sw2.e, nullptr, so, 128);
					oc.insert(oc.end(), sw2.l.begin(), sw2.l.end());
				}
				auto spec_at = [](const std::vector<float> &u, size_t s) {
					std::vector<double> m(256);
					for (int b = 1; b <= 256; b++)
					{
						double re = 0, im = 0;
						for (int i = 0; i < 2048; i++)
						{
							const double x = (0.5 - 0.5 * std::cos(2 * 3.14159265358979 * i / 2047)) * u[s + size_t(i)];
							re += x * std::cos(2 * 3.14159265358979 * b * i / 2048);
							im -= x * std::sin(2 * 3.14159265358979 * b * i / 2048);
						}
						m[size_t(b - 1)] = std::sqrt(re * re + im * im);
					}
					return m;
				};
				const auto r3 = spec_at(o3, 4410);
				double t_like = -1, quiet = 0;
				std::string line;
				for (size_t s = 0; s + 2048 <= oc.size(); s += 2205)
				{
					const double sim = similar(spec_at(oc, s), r3);
					double e = 0;
					for (size_t i = s; i < s + 2048; i++)
						e += double(oc[i]) * oc[i];
					const double t = double(s) / 44100.0;
					if (sim > 0.9 && t_like < 0)
						t_like = t;
					if (sim <= 0.9)
						t_like = -1;
					if (t < 1.0 && std::sqrt(e / 2048) < 1e-3)
						quiet += 0.05;
					char c[32];
					std::snprintf(c, sizeof c, " %.2f:%.2f", t, sim);
					if (s % (2205 * 2) == 0 && t < 1.0)
						line += c;
				}
				auto big_step = [](const std::vector<float> &u, size_t from, size_t to) {
					double d = 0;
					for (size_t i = from + 1; i < to && i < u.size(); i++)
						d = std::max(d, double(std::fabs(u[i] - u[i - 1])));
					return d;
				};
				// the sounds' own: the target's note from its start (its attack: program 2 is a pluck), held, and after
				const double jump = big_step(oc, 0, 44100),
				             own = std::max({ big_step(oa3, 0, oa3.size()), big_step(o3, 0, o3.size()), big_step(oc, 66150, oc.size()) });
				size_t at = 0;
				for (size_t i = 1; i < 44100 && i < oc.size(); i++)
					if (std::fabs(oc[i] - oc[i - 1]) >= jump)
						at = i;
				std::printf("     (largest step at %.1f ms after Morph To changed)\n", at / 44.1);
				std::printf("     held note at Morph 100%%, Morph To program %d -> %d: like program %d from %.2f s (near silent %.2f s); largest step "
				            "between samples in the second after %.3f (the sounds' own %.3f);%s\n", other, third, third, t_like, quiet, jump, own, line.c_str());
				check(t_like >= 0 && t_like < 0.5, "a held note at Morph 100% sounds as a new Morph To within half a second");
				check(quiet < 0.1 && jump <= 1.5 * own, "a new Morph To on a held note: no silence and no click on the way");
				// Morph To turned through 20 programs, one a block, to `third`: the programs passed over are never
				// sent (the newest waits for the second layer's last program), so `third` sounds soon after
				Instance sw3(entry);
				loaded({ &sw3 });
				sw3.disp(effSetProgram, 0, 0);
				sw3.run(0.3);
				set_to(sw3, 4 + other);
				sw3.run(0.05);
				sw3.e->setParameter(sw3.e, morph, 1.0f);
				sw3.run(0.3);
				sw3.midi(0x90, 60, 100);
				sw3.run(1.0);
				float *s3o[2] = { sw3.l.data(), sw3.r.data() };
				for (int k = 0; k < 20; k++)
				{
					const int q = k == 19 ? third : 10 + k;
					set_to(sw3, 4 + q);
					sw3.e->processReplacing(sw3.e, nullptr, s3o, 128);
				}
				std::vector<float> os3;
				for (int k = int(2.0 * 44100 / 128); k > 0; k--)
				{
					sw3.e->processReplacing(sw3.e, nullptr, s3o, 128);
					os3.insert(os3.end(), sw3.l.begin(), sw3.l.end());
				}
				double t3 = -1;
				for (size_t s = 0; s + 2048 <= os3.size(); s += 2205)
				{
					const double sim = similar(spec_at(os3, s), r3);
					if (sim > 0.9 && t3 < 0)
						t3 = double(s) / 44100.0;
					if (sim <= 0.9)
						t3 = -1;
				}
				std::printf("     Morph To turned through 20 programs in 20 blocks (58 ms) to program %d: like it from %.2f s after the last step\n", third, t3);
				check(t3 >= 0 && t3 < 0.4, "turning Morph To through many programs: the last one sounds soon after (the ones passed over are never sent)");
			}
		}
		// 3. Capture while Morph To is a program: Capture 1, and Morph To shows it; a project keeps captures and Morph
		Instance c(entry);
		c.disp(effSetProgram, 0, 0);
		c.run(0.3);
		set_to(c, 4 + other);
		c.run(0.05);
		c.e->setParameter(c.e, capture, 1.0f);
		c.run(0.05);
		const std::string after_cap = c.display(to);
		c.e->setParameter(c.e, morph, 0.4f);
		c.run(0.05);
		const auto saved = c.chunk();
		Instance d(entry);
		d.disp(effSetChunk, 0, VstIntPtr(saved.size()), (void *)saved.data());
		d.run(0.3);
		std::printf("     Capture with Morph To on a program: Morph To \"%s\"; restored project: Morph To \"%s\", Morph %s\n", after_cap.c_str(), d.display(to).c_str(), d.display(morph).c_str());
		check(after_cap == "Capture 1" && d.display(to) == "Capture 1" && d.display(morph) == "40%", "Capture on a program target uses Capture 1; a project keeps the captures and Morph");
	}
	{
		// CC Mode (CC 119 0/1/2 or the parameter): relative encoders step from the parameter's own value
		Instance a(entry);
		a.disp(effSetProgram, 0, 0);
		a.run(0.3);
		auto cc = [&](int n, int v) { a.midi(0xB0, n, v); a.run(128 / 44100.0); };
		const int mode = a.param("CC Mode"), cut = a.param("F1 Cutoff"), type = a.param("F1 Type");
		auto num = [&](int i) { return std::atoi(a.display(i).c_str()); };
		cc(118, 11);   // FILTER > FILTER1: control 1 F1 Type (CC 102), control 2 F1 Cutoff (CC 103)
		cc(103, 64);   // Absolute (the default): half way
		cc(102, 0);    // the first filter type
		const std::string mode0 = a.display(mode), type0 = a.display(type);
		const int c0 = num(cut);
		cc(119, 1);    // Rel 64
		const std::string mode1 = a.display(mode);
		for (int v : { 65, 65, 65, 63 })
			cc(103, v);
		const int c1 = num(cut);
		cc(103, 70);   // +6 at once (an encoder turned fast)
		const int c2 = num(cut);
		cc(102, 65);
		const std::string type1 = a.display(type);
		cc(102, 63);
		const std::string type2 = a.display(type);
		cc(119, 2);    // Rel 2s
		const std::string mode2 = a.display(mode);
		for (int v : { 127, 1, 1 })
			cc(103, v);
		const int c3 = num(cut);
		cc(119, 64);   // not a mode: ignored
		const std::string mode3 = a.display(mode);
		cc(119, 0);
		cc(103, 127);  // Absolute again: the end of the range
		cc(119, 1);
		cc(103, 69);   // +5 past the end
		const int c4 = num(cut);
		std::printf("     CC Mode %s -> %s -> %s (CC 119 64: %s); F1 Cutoff %d, +3-1 -> %d, +6 -> %d, Rel 2s -1+1+1 -> %d, end +5 -> %d; F1 Type %s, +1 %s, -1 %s\n",
		            mode0.c_str(), mode1.c_str(), mode2.c_str(), mode3.c_str(), c0, c1, c2, c3, c4, type0.c_str(), type1.c_str(), type2.c_str());
		check(mode0 == "Absolute" && mode1 == "Rel 64" && mode2 == "Rel 2s" && mode3 == "Rel 2s", "CC 119 sets CC Mode; other values leave it");
		check(c1 == c0 + 2 && c2 == c1 + 6 && c3 == c2 + 1, "Rel 64 and Rel 2s step F1 Cutoff from its value, one number per step");
		check(type1 != type0 && type2 == type0, "a relative step moves a choice list one entry");
		check(c4 == 99, "a relative step stops at the end of the range");
		cc(119, 2);
		const auto saved = a.chunk();
		Instance b(entry);
		b.disp(effSetChunk, 0, VstIntPtr(saved.size()), (void *)saved.data());
		b.run(0.3);
		check(b.display(mode) == "Rel 2s", "a project keeps CC Mode");
	}
	{
		// PLAY > FOLLOW shows the page of the last control turned: the labels and values of its controls, which
		// its helpers (Follow Ctrl 1-16) edit; on MODEL > OSC1 the active model's
		Instance a(entry);
		a.disp(effSetProgram, 0, 60);
		a.run(0.3);
		const int fp = a.param("Follow Page"), ga = a.param("Grid A Page"), fc1 = a.param("Follow Ctrl 1"), fc2 = a.param("Follow Ctrl 2");
		const int fn1 = a.param("Follow Name 1"), fn2 = a.param("Follow Name 2"), cut = a.param("F1 Cutoff");
		const std::string page0 = a.display(fp);
		a.midi(0xB0, 118, 11);   // FILTER > FILTER1
		a.run(0.02);
		const std::string page1 = a.display(fp), grid1 = a.display(ga), name2 = a.display(fn2), val2 = a.display(fc2), cut1 = a.display(cut);
		a.e->setParameter(a.e, fc2, 0.0f);   // FOLLOW's control 2: F1 Cutoff to 0
		a.run(0.02);
		const std::string cut2 = a.display(cut);
		std::printf("     FOLLOW %s, CC 118 11 -> %s (Grid A Page %s): control 2 \"%s\" %s (F1 Cutoff %s); Follow Ctrl 2 to 0: F1 Cutoff %s\n",
		            page0.c_str(), page1.c_str(), grid1.c_str(), name2.c_str(), val2.c_str(), cut1.c_str(), cut2.c_str());
		check(page0 == "PERF" && page1 == "FILTER1" && grid1 == "FILTER1", "CC 118 sets Grid A Page, and FOLLOW shows that page");
		check(name2 == "CUTOFF" && val2 == cut1 && cut2 == "0", "FOLLOW shows the page's labels and values, and its controls edit them");
		a.e->setParameter(a.e, a.param("OSC Set"), 9 / 11.0f);   // 10 Brass
		a.run(0.3);
		a.midi(0xB0, 118, 7);    // MODEL > OSC1
		a.run(0.02);
		const int instr = a.param("O1B Instr");
		const std::string name1 = a.display(fn1), val1 = a.display(fc1);
		a.e->setParameter(a.e, fc1, 1.0f);
		a.run(0.02);
		std::printf("     FOLLOW %s (Brass): control 1 \"%s\" %s (O1B Instr %s); to the end: %s\n", a.display(fp).c_str(), name1.c_str(),
		            val1.c_str(), a.display(instr).c_str(), a.display(instr).c_str());
		check(name1 == "INSTRUMENT" && a.display(instr) == "Horn", "FOLLOW on MODEL > OSC1 shows and edits the active model's controls");
		const auto saved = a.chunk();
		Instance b(entry);
		b.disp(effSetChunk, 0, VstIntPtr(saved.size()), (void *)saved.data());
		b.run(0.3);
		check(b.display(ga) == "MODEL OSC1" && b.display(fp) == "MODEL OSC1", "a project keeps Grid A Page and Follow Page");
	}
	{
		// the own MIDI port (the Windows build's stand-in for the MPC's ALSA port: the same thread and logic):
		// channel 2 turns grid B, In+Out sends the grids' values back, and the MPC's echo of them is ignored
		const VstInt32 kIn = 0x4b50696e, kOut = 0x4b506f75, kState = 0x4b507374;
		auto port_in = [&](Instance &x, int s, int d1, int d2) { x.disp(effVendorSpecific, kIn, VstIntPtr(s | d1 << 8 | d2 << 16)); };
		auto port_out = [&](Instance &x) {
			std::vector<std::uint32_t> v(1024);
			const VstIntPtr n = x.disp(effVendorSpecific, kOut, 1024, v.data());
			v.resize(size_t(n > 0 ? n : 0));
			return v;
		};
		auto settle = [](int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); };
		Instance a(entry);
		a.disp(effSetProgram, 0, 0);
		a.run(0.3);
		const int port = a.param("MIDI Port"), ga = a.param("Grid A Page"), gb = a.param("Grid B Page"), fp = a.param("Follow Page");
		const int cut = a.param("F1 Cutoff"), pk2 = a.param("Perf Knob 2");
		a.e->setParameter(a.e, port, 1.0f);   // In+Out
		int state = 0;
		for (int i = 0; i < 300 && state != 2; i++)
		{
			settle(10);
			state = int(a.disp(effVendorSpecific, kState));
		}
		settle(150);
		int ch[2] = {};
		for (std::uint32_t m : port_out(a))
			if ((m & 0xfe) == 0xb0 && ((m >> 8) & 127) >= 102 && ((m >> 8) & 127) <= 117)
				ch[m & 1]++;
		std::printf("     MIDI Port %s: state %d, first values sent: %d on channel 1, %d on channel 2\n", a.display(port).c_str(), state, ch[0], ch[1]);
		check(state == 2 && ch[0] == 16 && ch[1] == 16, "MIDI Port In+Out opens and sends both grids' 16 values (channels 1 and 2)");
		const std::string c0 = a.display(cut), k0 = a.display(pk2);
		port_in(a, 0xB1, 103, 127);   // grid B (channel 2) on FILTER1: control 2, F1 Cutoff, to the end
		settle(50);
		a.run(0.02);
		const std::string c1 = a.display(cut), f1 = a.display(fp);
		settle(80);
		bool back = false;
		for (std::uint32_t m : port_out(a))
			back = back || m == (0xB1u | 103u << 8 | 127u << 16);
		a.midi(0xB0, 103, 127);       // that value coming back into the track (grid A on PERF: Perf Knob 2)
		a.run(0.02);
		const std::string k1 = a.display(pk2);
		a.midi(0xB0, 103, 40);        // a real turn
		a.run(0.02);
		const std::string k2 = a.display(pk2);
		std::printf("     port channel 2 CC 103 127: F1 Cutoff %s -> %s, FOLLOW %s, sent back %s; track CC 103 127 (echo): Perf Knob 2 %s -> %s, then 40: %s\n",
		            c0.c_str(), c1.c_str(), f1.c_str(), back ? "yes" : "no", k0.c_str(), k1.c_str(), k2.c_str());
		check(c0 != "99" && c1 == "99" && f1 == "FILTER1", "the port's channel 2 turns grid B's page, and FOLLOW shows it");
		check(back, "In+Out sends the changed value back on channel 2");
		check(k0 != "127" && k1 == k0 && k2 == "40", "the echo of a value the port sent is ignored, a real turn is not");
		port_in(a, 0xB0, 118, 13);    // channel 1 on the port: grid A to AMP > AMP
		port_in(a, 0xB1, 118, 19);    // channel 2: grid B to EG/LFO > LFO1
		settle(50);
		a.run(0.02);
		std::printf("     port CC 118 13 (channel 1), 19 (channel 2): Grid A Page %s, Grid B Page %s\n", a.display(ga).c_str(), a.display(gb).c_str());
		check(a.display(ga) == "AMP" && a.display(gb) == "LFO1", "the port's CC 118 picks grid A's page on channel 1, grid B's on channel 2");
		a.e->setParameter(a.e, port, 0.0f);
		for (int i = 0; i < 300 && state != 0; i++)
		{
			settle(10);
			state = int(a.disp(effVendorSpecific, kState));
		}
		check(state == 0, "MIDI Port Off closes the port");
	}
	{
		// SysEx from the track (the SDK framework drops it; the plugin's dispatcher takes it first): shown in
		// MIDI In 1 and written whole to the MIDI log, Content/midi_log.txt of the staged project (run from
		// build/native: the plugin's folder is the one with plugin.json, two levels up)
		Instance a(entry);
		a.disp(effSetProgram, 0, 0);
		a.run(0.3);
		const int log = a.param("MIDI Log"), in1 = a.param("MIDI In 1");
		a.e->setParameter(a.e, log, 1.0f);
		a.run(0.05);
		const char *path = "../../Content/midi_log.txt";
		long start = 0;
		if (std::FILE *f = std::fopen(path, "rb"))
		{
			std::fseek(f, 0, SEEK_END);
			start = std::ftell(f);
			std::fclose(f);
		}
		auto sysex = [&](const std::vector<unsigned char> &bytes) {
			VstMidiSysexEvent s = {};
			s.type = kVstSysExType;
			s.byteSize = sizeof s;
			s.dumpBytes = VstInt32(bytes.size());
			s.sysexDump = (char *)bytes.data();
			VstEvents ev = {};
			ev.numEvents = 1;
			ev.events[0] = reinterpret_cast<VstEvent *>(&s);
			a.disp(effProcessEvents, 0, 0, &ev);
			a.run(128 / 44100.0);
		};
		sysex({ 0xF0, 0x7D, 0x01, 0x02, 0x03, 0x04, 0xF7 });
		const std::string shown = a.display(in1);
		std::vector<unsigned char> big(600, 0x11);
		big.front() = 0xF0, big[1] = 0x7D, big.back() = 0xF7;
		sysex(big);
		a.midi(0xB0, 7, 100);   // a short message after them
		a.run(0.05);
		std::this_thread::sleep_for(std::chrono::milliseconds(500));   // the log thread writes every 200 ms
		std::string text;
		if (std::FILE *f = std::fopen(path, "rb"))
		{
			std::fseek(f, start, SEEK_SET);
			char b[4096];
			size_t n;
			while ((n = std::fread(b, 1, sizeof b, f)) > 0)
				text.append(b, n);
			std::fclose(f);
		}
		const size_t small = text.find(" F0 7D 01 02 03 04 F7"), large = text.find(" F0 7D 11 11"), cut = text.find(" ... (600 bytes)");
		const size_t cc = text.find(" B0 07 64");
		size_t kept = 0;
		if (large != std::string::npos && cut != std::string::npos && cut > large)
			for (size_t i = large; i < cut; i += 3)
				kept++;
		std::printf("     SysEx F0 7D 01 02 03 04 F7: MIDI In 1 \"%s\"; log: short %s, 600-byte %s (%zu bytes kept), CC after it %s\n", shown.c_str(),
		            small != std::string::npos ? "yes" : "no", cut != std::string::npos ? "yes" : "no", kept, cc != std::string::npos ? "yes" : "no");
		check(shown == "F0 7D 01 ..", "SysEx from the track reaches the plugin and shows in MIDI In 1");
		check(small != std::string::npos && kept == 512 && cc != std::string::npos && cc > cut,
		      "the MIDI log writes SysEx whole (a long one: 512 bytes and its length) and the messages after it");
	}
	{
		// Save (PLAY > MORPH): the sound you play as Content/User/Prophetic_NNN.syx (the staged plugin folder's, two
		// levels up from build/native); a new instance loads it as a user program with every value as saved
		namespace fs = std::filesystem;
		const fs::path user = "../../Content/User";
		auto files = [&] {
			int n = 0;
			std::error_code ec;
			if (fs::exists(user, ec))
				for (const auto &f : fs::directory_iterator(user, ec))
					if (f.path().filename().string().rfind("Prophetic_", 0) == 0)
						n++;
			return n;
		};
		Instance a(entry);
		a.disp(effSetProgram, 0, 0);
		a.run(0.3);
		const int had = files(), programs = a.e->numPrograms, save = a.param("Save");
		const int first = a.param("Volume") + 2;
		a.e->setParameter(a.e, a.param("F1 Cutoff"), 0.2f);
		a.e->setParameter(a.e, a.param("F1 Reso"), 0.8f);
		a.e->setParameter(a.e, a.param("EG1 Atk Time"), 0.6f);
		a.run(0.05);
		a.e->setParameter(a.e, save, 1.0f);
		a.run(0.05);
		for (int i = 0; i < 300 && files() != had + 1; i++)
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		for (int i = 0; i < 300 && a.display(save) == "Save"; i++)   // the log thread shows the number just after the file
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		const std::string shown = a.display(save);
		Instance b(entry);
		const int now = b.e->numPrograms;
		b.disp(effSetProgram, 0, now - 1);
		b.run(0.3);
		int differ = 0;
		std::string which;
		for (int i = 0; i < 525; i++)   // as shown: a holds the host's 0.2, b the whole Prophecy value it was saved as
			if (a.display(first + i) != b.display(first + i))
			{
				differ++;
				char nm[64] = {};
				a.disp(effGetParamName, first + i, 0, nm);
				if (differ <= 5)
					which += std::string(" ") + nm;
			}
		auto both = [&](const char *n) { return std::string(n) + " " + a.display(a.param(n)) + "/" + b.display(a.param(n)); };
		std::printf("     Save: files %d -> %d, Save shows \"%s\"; a new instance has %d programs (was %d); the last one differs from the saved sound in %d of 525 parameters%s (%s, %s, %s)\n",
		            had, files(), shown.c_str(), now, programs, differ, which.c_str(), both("F1 Cutoff").c_str(), both("F1 Reso").c_str(),
		            both("EG1 Atk Time").c_str());
		check(files() == had + 1 && shown.rfind("Saved ", 0) == 0 && now == programs + 1 && differ == 0,
		      "Save writes a SysEx file that loads back as a user program with the same values");
		{   // the test's own file (the newest Prophetic_NNN.syx), so the staged folder ships no test programs
			std::error_code ec;
			fs::path newest;
			if (fs::exists(user, ec))
				for (const auto &f : fs::directory_iterator(user, ec))
					if (f.path().filename().string().rfind("Prophetic_", 0) == 0 && f.path().filename() > newest.filename())
						newest = f.path();
			if (files() == had + 1 && !newest.empty())
				fs::remove(newest, ec);
		}
	}
	voice_change_tests(entry);
	note_jump_tests(entry);
	host_notify_tests(entry);
	std::printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
