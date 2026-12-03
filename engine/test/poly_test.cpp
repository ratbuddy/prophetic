// Polyphony (engine/src/poly.h): one voice is the Prophecy exactly (= a plain Synth, sample for
// sample); N voices are N Prophecies, each playing its own note (= the sum of separate Synths fed
// the same program and one note each, sample for sample); a note beyond N takes the voice held
// longest. Also the render cost per voice.
// Usage: poly_test <data dir>
#include "poly.h"
#include "synth.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

int fails = 0;
void check(bool ok, const std::string &what)
{
	std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what.c_str());
	if (!ok)
		fails++;
}

constexpr int kBlock = 480;

// A timeline of events at block boundaries, played on anything with note_on / note_off / render.
struct Ev { int block; bool on; int note, vel; };

template <class S> std::vector<float> play(S &s, const std::vector<Ev> &evs, int blocks)
{
	std::vector<float> out;
	out.reserve(size_t(blocks) * kBlock * 2);
	float l[kBlock], r[kBlock];
	size_t e = 0;
	for (int b = 0; b < blocks; b++)
	{
		for (; e < evs.size() && evs[e].block == b; e++)
			evs[e].on ? s.note_on(evs[e].note, evs[e].vel) : s.note_off(evs[e].note);
		s.render(l, r, kBlock);
		for (int i = 0; i < kBlock; i++) { out.push_back(l[i]); out.push_back(r[i]); }
	}
	return out;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc < 2) { std::fprintf(stderr, "usage: %s <data dir>\n", argv[0]); return 2; }
	std::string err;
	auto t0 = std::chrono::steady_clock::now();
	auto poly = std::make_unique<kp::PolySynth>();
	if (!poly->load(argv[1], err)) { std::fprintf(stderr, "%s\n", err.c_str()); return 2; }
	poly->load_all();
	const double load_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
	std::printf("     %d voices loaded in %.2f s\n", kp::PolySynth::kMaxVoices, load_s);

	for (int prog : { 21, 0 })
	{
		// 1. one voice = the Prophecy (a legato line: a mono synth's own behaviour)
		{
			auto fresh = std::make_unique<kp::PolySynth>();   // both sides from the snapshot
			fresh->load(argv[1], err);
			fresh->load_all();
			kp::PolySynth &p = *fresh;
			p.set_voices(1);
			p.program(prog);
			kp::Synth s;
			s.load(argv[1], err);
			s.program(prog);
			const std::vector<Ev> line = { { 40, true, 60, 100 }, { 70, true, 64, 90 }, { 90, false, 60, 0 }, { 120, false, 64, 0 } };
			const auto a = play(p, line, 200), b = play(s, line, 200);
			check(a == b, "program " + std::to_string(prog) + ", 1 voice: the output equals the Prophecy's (a plain engine), sample for sample");
		}
		// 2. four voices, a chord, then a fifth note: = separate engines, one note each
		{
			auto pp = std::make_unique<kp::PolySynth>();
			pp->load(argv[1], err);
			pp->load_all();
			pp->set_voices(4);
			pp->program(prog);
			const std::vector<Ev> chord = { { 40, true, 48, 100 }, { 45, true, 55, 90 }, { 50, true, 60, 80 }, { 55, true, 64, 70 },
			                                { 120, true, 67, 100 },   // fifth note: takes voice 0 (held longest)
			                                { 160, false, 55, 0 }, { 160, false, 60, 0 }, { 160, false, 64, 0 }, { 160, false, 67, 0 } };
			const auto mixed = play(*pp, chord, 260);
			// the reference: voice k plays only what the allocator gave it
			const std::vector<std::vector<Ev>> per = {
				{ { 40, true, 48, 100 }, { 120, false, 48, 0 }, { 120, true, 67, 100 }, { 160, false, 67, 0 } },
				{ { 45, true, 55, 90 }, { 160, false, 55, 0 } },
				{ { 50, true, 60, 80 }, { 160, false, 60, 0 } },
				{ { 55, true, 64, 70 }, { 160, false, 64, 0 } } };
			std::vector<std::vector<float>> outs;
			for (int k = 0; k < 4; k++)
			{
				kp::Synth s;
				s.load(argv[1], err);
				s.program(prog);
				outs.push_back(play(s, per[size_t(k)], 260));
			}
			std::vector<float> sum(outs[0]);
			for (int k = 1; k < 4; k++)
				for (size_t i = 0; i < sum.size(); i++)
					sum[i] += outs[size_t(k)][i];
			check(mixed == sum, "program " + std::to_string(prog) + ", 4 voices: a chord + a fifth note = 4 engines with one note each (the fifth on the voice held longest), summed");
			double peak = 0, sq = 0, sq1 = 0;
			for (float v : mixed) { peak = v > peak ? v : (-v > peak ? -v : peak); sq += double(v) * v; }
			for (float v : outs[1]) sq1 += double(v) * v;
			std::printf("     program %d: chord peak %.3f, rms %.4f (one of its voices alone: rms %.4f)\n", prog, peak,
			            std::sqrt(sq / double(mixed.size())), std::sqrt(sq1 / double(outs[1].size())));
		}
	}
	// 3. voices added while a note plays, brought up to date the way the plugin does it (only_from:
	// the program on the new voices only, then voice 0's controllers): the playing voice goes on
	// undisturbed, sample for sample; the new ones take its controllers. Then voices dropped: they
	// fade out over kFadeFrames (no hard cut), the kept voice plays on.
	for (int prog : { 21, 0 })
	{
		const std::string tag = "program " + std::to_string(prog);
		auto make = [&] {
			auto p = std::make_unique<kp::PolySynth>();
			p->load(argv[1], err);
			p->load_all();
			p->program(prog);
			return p;
		};
		auto a = make(), b = make();
		float l[kBlock], r[kBlock];
		auto run = [&](kp::PolySynth &s, int blocks, std::vector<float> *out) {
			for (int k = 0; k < blocks; k++)
			{
				s.render(l, r, kBlock);
				if (out)
					for (int i = 0; i < kBlock; i++) { out->push_back(l[i]); out->push_back(r[i]); }
			}
		};
		for (auto *s : { a.get(), b.get() })
		{
			run(*s, 150, nullptr);   // the program change done
			s->midi_cc(1, 90);         // mod wheel and pitch bend moved, then a held note
			s->pitch_bend(12000);
			s->note_on(60, 100);
			run(*s, 60, nullptr);
		}
		a->set_voices(3);
		a->only_from(1);
		a->program(prog);
		a->match_controllers(1);
		a->only_from(0);
		std::vector<float> oa, ob;
		run(*a, 150, &oa);
		run(*b, 150, &ob);
		double diff = 0;
		for (size_t i = 0; i < oa.size(); i++) diff = std::max(diff, double(std::fabs(oa[i] - ob[i])));
		std::printf("     %s: 1 -> 3 voices during a note: largest output difference %.3g\n", tag.c_str(), diff);
		check(oa == ob, tag + ": voices added during a note: the output is unchanged, sample for sample (the new voices are silent)");
		bool same = true;
		for (int id = 0; id < 128; id++)
			for (int k = 1; k < 3; k++)
				same = same && a->voice(k).controller_value(id) == a->voice(0).controller_value(id);
		check(same, tag + ": the voices added take voice 0's controllers (mod wheel, pitch bend, ...)");

		// dropped: 2 voices, a note on each, then 1 voice; reference = voice 0's note alone
		auto c = std::make_unique<kp::PolySynth>();
		c->load(argv[1], err);
		c->load_all();
		c->set_voices(2);
		c->program(prog);
		kp::Synth s;
		s.load(argv[1], err);
		s.program(prog);
		float sl[kBlock], sr[kBlock];
		std::vector<float> oc, os;
		auto both = [&](int blocks) {
			for (int k = 0; k < blocks; k++)
			{
				c->render(l, r, kBlock);
				s.render(sl, sr, kBlock);
				for (int i = 0; i < kBlock; i++) { oc.push_back(l[i]); os.push_back(sl[i]); }
			}
		};
		both(150);
		c->note_on(60, 100);   // voice 0
		s.note_on(60, 100);
		c->note_on(67, 100);   // voice 1
		both(60);
		const size_t at = oc.size();
		c->set_voices(1);
		both(10);
		std::vector<double> d(oc.size());
		for (size_t i = 0; i < oc.size(); i++) d[i] = double(oc[i]) - os[i];   // voice 1's part
		double step = 0, before = 0, rest = 0;
		for (size_t i = at - 4800; i < at; i++) step = std::max(step, std::fabs(d[i] - d[i - 1]));
		for (size_t i = at - 480; i < at; i++) before = std::max(before, std::fabs(d[i]));
		for (size_t i = at + kp::PolySynth::kFadeFrames; i < d.size(); i++) rest = std::max(rest, std::fabs(d[i]));
		const double jump = std::fabs(d[at] - d[at - 1]);
		std::printf("     %s: 2 -> 1 voices: dropped voice level %.4f, step at the drop %.4f (its largest step before %.4f), after the fade %.3g\n",
		            tag.c_str(), before, jump, step, rest);
		check(before > 1e-3 && jump <= step && rest == 0.0, tag + ": a dropped voice fades out over 20 ms (no click), then is silent; the kept voice plays on");
	}
	// 4. idle sleep: a silent engine stays asleep through a mod wheel sweep, a pitch bend and a Perf
	// Knob move (with several voices, every voice gets them), and its next note sounds exactly as
	// if only the final values had been sent together with that note
	for (int prog : { 21, 0 })
	{
		const std::string tag = "program " + std::to_string(prog);
		kp::Synth a, b;
		float l[kBlock], r[kBlock];
		for (kp::Synth *s : { &a, &b })
		{
			s->load(argv[1], err);
			s->set_idle_sleep(true);
			s->program(prog);
			for (int k = 0; k < 300; k++) s->render(l, r, kBlock);   // program done, then 1 s of silence
		}
		const bool slept = a.sleeping() && b.sleeping();
		kp::pe::Edit e[kp::pe::kSets];
		for (int v = 0; v <= 127; v++) a.midi_cc(1, v);
		a.pitch_bend(12000);
		a.perf_knob(0, 100, e);
		bool stayed = true, silent = true;
		for (int k = 0; k < 50; k++)
		{
			a.render(l, r, kBlock);
			b.render(l, r, kBlock);
			stayed = stayed && a.sleeping();
			for (int i = 0; i < kBlock; i++) silent = silent && l[i] == 0.0f;
		}
		check(slept && stayed && silent, tag + ": a sleeping engine stays asleep through a mod wheel sweep, a bend and a Perf Knob move");
		a.note_on(60, 100);
		b.midi_cc(1, 127);   // the final values, sent with the note
		b.pitch_bend(12000);
		b.perf_knob(0, 100, e);
		b.note_on(60, 100);
		std::vector<float> oa, ob;
		for (int k = 0; k < 100; k++)
		{
			a.render(l, r, kBlock);
			oa.insert(oa.end(), l, l + kBlock);
			b.render(l, r, kBlock);
			ob.insert(ob.end(), l, l + kBlock);
		}
		double peak = 0;
		for (float v : oa) peak = std::max(peak, double(std::fabs(v)));
		check(peak > 1e-3 && oa == ob && a.controller_value(0x11) == b.controller_value(0x11),
		      tag + ": its next note = the final values sent with the note, sample for sample (nothing lost)");
	}
	// 5. Morph's second layer: voice 1's oscillators (program 1: another OSC Set) blended lane by lane into
	// voice 0's mixer, filters and effects (program 0); voice 1's own mixer, filters and effects unheard
	{
		auto idx = [](const char *n) {
			for (int i = 0; i < kp::prm::kCount; i++)
				if (!std::strcmp(kp::prm::kDefs[i].name, n))
					return i;
			return -1;
		};
		const char *mix[] = { "Mx O1>1 Lvl", "Mx O1>2 Lvl", "Mx O2>1 Lvl", "Mx O2>2 Lvl", "Mx Sub>1 Lvl",
		                      "Mx Sub>2 Lvl", "Mx Nz>1 Lvl", "Mx Nz>2 Lvl", "Mx FB>1 Lvl", "Mx FB>2 Lvl",
		                      "Mx O1>1 Int", "Mx O1>2 Int", "Mx O2>1 Int", "Mx O2>2 Int", "Mx Sub>1 Int",   // their modulation
		                      "Mx Sub>2 Int", "Mx Nz>1 Int", "Mx Nz>2 Int", "Mx FB>1 Int", "Mx FB>2 Int" };
		// voice 0 program 0, voice 1 program 1, a mixer (levels and their modulation) at 0 where asked, lane gains ga / gb, a note: its output
		auto blend = [&](bool layer, bool a_mixer, bool b_mixer, float ga, float gb) {
			auto pp = std::make_unique<kp::PolySynth>();
			pp->load(argv[1], err);
			pp->load_all();
			kp::PolySynth &p = *pp;
			std::vector<float> out;
			float l[kBlock], r[kBlock];
			auto run = [&](int blocks, bool keep) {
				for (int b = 0; b < blocks; b++)
				{
					p.render(l, r, kBlock);
					for (int i = 0; keep && i < kBlock; i++) { out.push_back(l[i]); out.push_back(r[i]); }
				}
			};
			p.program(0);
			run(50, false);
			if (!a_mixer)
				for (const char *m : mix)
					p.set_param(idx(m), 0);
			if (layer)
			{
				p.set_layer(true);
				p.only(1, 2);
				p.program(1);
				if (!b_mixer)
					for (const char *m : mix)
						p.set_param(idx(m), 0);
				p.only_from(0);
				const float a[5] = { ga, ga, ga, ga, 1 }, b[5] = { gb, gb, gb, gb, 0 };   // voice 0's filters and effects heard
				p.set_layer_gains(a, b);
			}
			run(50, false);
			p.note_on(60, 100);
			run(40, true);
			return out;
		};
		auto rms = [](const std::vector<float> &v) {
			double e = 0;
			for (float x : v) e += double(x) * x;
			return v.empty() ? 0.0 : std::sqrt(e / double(v.size()));
		};
		const auto alone = blend(false, true, true, 1, 0), a_only = blend(true, true, true, 1, 0);
		const auto b_own_mixer = blend(true, false, true, 0, 1), b_through_a = blend(true, true, false, 0, 1);
		const auto half = blend(true, true, true, 0.7071068f, 0.7071068f), a_mixer_0 = blend(false, false, true, 1, 0);
		std::printf("     second layer: voice 0 alone rms %.4f; lanes 1/0 %.4f; lanes 0/1 with voice 0's mixer at 0 %.6f "
		            "(voice 0 alone with its mixer at 0: %.6f), with voice 1's at 0 %.4f; 0.707/0.707 %.4f\n",
		            rms(alone), rms(a_only), rms(b_own_mixer), rms(a_mixer_0), rms(b_through_a), rms(half));
		check(alone == a_only && rms(alone) > 1e-3, "Morph layer, lane gains 1 / 0: voice 0's output, sample for sample (nothing of voice 1 leaks)");
		check(b_own_mixer == a_mixer_0 && rms(b_through_a) > 1e-3,
		      "Morph layer, lane gains 0 / 1: voice 1's oscillators sound through voice 0's mixer (at 0: voice 0 alone, sample for sample), not its own");
		// Morph 100% plays the sub and noise from voice 0, with every value but its models' the target's: they are
		// the target's own (the sub sample for sample but for a few frames; the noise, random, at the same level)
		{
			// a chain switch blends: both voices program 0 (the layer on before anything renders, so they run in
			// step), voice 1 with another F1 Type; the oscillators voice 0's, the outputs 0.5 / 0.5: the output is
			// the mean of program 0 alone with each F1 Type, sample for sample (but float rounding)
			const int ft = idx("F1 Type");
			auto pp = std::make_unique<kp::PolySynth>();
			pp->load(argv[1], err);
			pp->load_all();
			kp::PolySynth &p = *pp;
			p.set_layer(true);
			const float a[5] = { 1, 1, 1, 1, 0.5f }, b[5] = { 0, 0, 0, 0, 0.5f };
			p.set_layer_gains(a, b);
			kp::Synth x, y;
			x.load(argv[1], err);
			y.load(argv[1], err);
			p.program(0);
			x.program(0);
			y.program(0);
			const int t0 = p.param(ft), t1 = t0 == kp::prm::kDefs[ft].lo ? kp::prm::kDefs[ft].hi : kp::prm::kDefs[ft].lo;
			p.only(1, 2);
			p.set_param(ft, t1);
			p.only_from(0);
			y.set_param(ft, t1);
			float l[kBlock], r[kBlock], xl[kBlock], xr[kBlock], yl[kBlock], yr[kBlock];
			double err_max = 0, xy = 0, e = 0;
			for (int blk = 0; blk < 140; blk++)
			{
				if (blk == 100)
				{
					p.note_on(60, 100);
					x.note_on(60, 100);
					y.note_on(60, 100);
				}
				p.render(l, r, kBlock);
				x.render(xl, xr, kBlock);
				y.render(yl, yr, kBlock);
				for (int i = 0; blk >= 100 && i < kBlock; i++)
				{
					const double ml = 0.5 * (double(xl[i]) + double(yl[i])), mr = 0.5 * (double(xr[i]) + double(yr[i]));
					err_max = std::max(err_max, std::max(std::fabs(double(l[i]) - ml), std::fabs(double(r[i]) - mr)));
					xy += (double(xl[i]) - double(yl[i])) * (double(xl[i]) - double(yl[i]));
					e += double(xl[i]) * xl[i];
				}
			}
			std::printf("     F1 Type %d / %d at 0.5 / 0.5: largest difference from the mean of the two %.2e (the two differ by %.3f of the first's rms)\n",
			            t0, t1, err_max, std::sqrt(xy / e));
			check(err_max < 1e-6 && xy > 1e-3 * e, "Morph layer, outputs 0.5 / 0.5: a chain switch (F1 Type) blends, the mean of each setting alone");
		}
		for (auto [pa, pb] : { std::pair<int, int>{ 0, 1 }, { 1, 0 }, { 0, 5 } })
		{
			kp::Synth a, b;
			a.load(argv[1], err);
			b.load(argv[1], err);
			const int os = kp::prm::index_of(kp::prm::kOscSetId);
			float l[kBlock], r[kBlock];
			auto both = [&](int blocks) { for (int k = 0; k < blocks; k++) { a.render(l, r, kBlock); b.render(l, r, kBlock); } };
			a.program(pa);
			b.program(pb);
			both(50);
			const auto vb = b.program_params(pb);
			for (int i = 0; i < kp::prm::kCount; i++)
				if (i != os && kp::prm::kDefs[i].model == kp::prm::kNone && a.param(i) != vb[size_t(i)])
					a.set_param(i, vb[size_t(i)]);
			both(200);
			a.note_on(60, 100);
			b.note_on(60, 100);
			int same = 0;
			double na = 0, nb = 0;
			const int frames = 48000;
			for (int f = 0; f < frames; f++)
			{
				a.render(l, r, 1);
				b.render(l, r, 1);
				const auto &oa = a.board().outputs(0), &ob = b.board().outputs(0);
				same += oa[2] == ob[2];
				const double x = double(std::int32_t(oa[3] << 8) >> 8), y = double(std::int32_t(ob[3] << 8) >> 8);
				na += x * x;
				nb += y * y;
			}
			const double level = std::sqrt(na / nb);
			std::printf("     programs %d -> %d at Morph 100%%: sub identical in %d of %d frames; noise level %.4f of the target's\n", pa, pb, same, frames, level);
			check(same >= frames * 999 / 1000 && std::fabs(level - 1.0) < 0.01,
			      "programs " + std::to_string(pa) + " -> " + std::to_string(pb) + ": Morph 100%'s sub and noise (voice 0's) are the target's");
		}
	}
	// 6. cost: N voices each holding a note, render time per second of audio
	{
		float l[kBlock], r[kBlock];
		for (int n : { 1, 2, 4, 8 })
		{
			auto pp = std::make_unique<kp::PolySynth>();
			pp->load(argv[1], err);
			pp->load_all();
			pp->set_voices(n);
			pp->program(10);
			for (int b = 0; b < 60; b++) pp->render(l, r, kBlock);
			for (int k = 0; k < n; k++) pp->note_on(48 + 3 * k, 100);
			for (int b = 0; b < 30; b++) pp->render(l, r, kBlock);
			const auto t = std::chrono::steady_clock::now();
			for (int b = 0; b < 300; b++) pp->render(l, r, kBlock);
			const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
			std::printf("     %d voice%s sounding: %.1f%% of one core\n", n, n > 1 ? "s" : "", 100.0 * s / 3.0);
		}
		{
			auto pp = std::make_unique<kp::PolySynth>();   // one voice and Morph's second layer (another OSC Set)
			pp->load(argv[1], err);
			pp->load_all();
			pp->program(0);
			pp->set_layer(true);
			pp->only(1, 2);
			pp->program(1);
			pp->only_from(0);
			const float a[5] = { 0.7071068f, 0.7071068f, 1, 1, 0.5f }, b[5] = { 0.7071068f, 0.7071068f, 0, 0, 0.5f };
			pp->set_layer_gains(a, b);
			for (int b2 = 0; b2 < 60; b2++) pp->render(l, r, kBlock);
			pp->note_on(48, 100);
			for (int b2 = 0; b2 < 30; b2++) pp->render(l, r, kBlock);
			const auto t = std::chrono::steady_clock::now();
			for (int b2 = 0; b2 < 300; b2++) pp->render(l, r, kBlock);
			const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
			std::printf("     1 voice + Morph's second layer sounding: %.1f%% of one core\n", 100.0 * s / 3.0);
		}
	}
	std::printf("%s (%d failures)\n", fails ? "FAIL" : "PASS", fails);
	return fails ? 1 : 0;
}
