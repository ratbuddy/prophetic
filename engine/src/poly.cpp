#include "poly.h"

namespace kp {

PolySynth::PolySynth()
{
	for (auto &v : v_)
		v = std::make_unique<Synth>();
	note_.fill(-1);
}

PolySynth::~PolySynth()
{
	quit_.store(true);
	if (loader_.joinable())
		loader_.join();
}

bool PolySynth::load(const std::string &dir, std::string &error)
{
	if (!v_[0]->load(dir, error))
		return false;
	if (v_[0]->booted())
		v_[0]->save_snapshot(dir);   // the other voices load it instead of booting again
	dir_ = dir;
	loaded_.store(1, std::memory_order_release);
	return true;
}

int PolySynth::load_user_sysex(const std::string &dir, std::string *report)
{
	user_dir_ = dir;
	return v_[0]->load_user_sysex(dir, report);
}

void PolySynth::load_rest()
{
	for (int k = loaded_.load(); k < kMaxVoices && !quit_.load(); k++)
	{
		std::string err;
		if (!v_[k]->load(dir_, err))
			return;
		if (!user_dir_.empty())
			v_[k]->load_user_sysex(user_dir_, nullptr);
		v_[k]->set_link_bytes(link_bytes_.load(std::memory_order_acquire));
		v_[k]->set_burst_gap(burst_gap_.load(std::memory_order_acquire));
		loaded_.store(k + 1, std::memory_order_release);   // voice k is ready for the audio thread
	}
}

void PolySynth::set_link_bytes(int n, int burst_gap)
{
	link_bytes_.store(n, std::memory_order_release);
	burst_gap_.store(burst_gap, std::memory_order_release);
	for (int k = 0; k < loaded_.load(std::memory_order_acquire); k++)
	{
		v_[k]->set_link_bytes(n);
		v_[k]->set_burst_gap(burst_gap);
	}
}

void PolySynth::load_voices_async()
{
	if (loaded_.load() < 1 || loader_.joinable())
		return;
	loader_ = std::thread([this] { load_rest(); });
}

void PolySynth::load_all()
{
	if (loader_.joinable())
		loader_.join();
	load_rest();
}

void PolySynth::set_voices(int n)
{
	set_layer(false);
	const int have = loaded_.load(std::memory_order_acquire);
	n = n < 1 ? 1 : (n > have ? have : n);
	if (n != voices_ && blend_fade_ > 0)   // the pairs change: the second layer's oscillators stop here
	{
		blend_fade_ = 0;
		gain_ = gain_target_;
	}
	for (int k = n; k < voices_; k++)   // dropped: released (every key it holds), silenced, faded out (render)
	{
		release_all(k);
		note_[k] = -1;
		v_[k]->midi_cc(123, 0);
		v_[k]->midi_cc(120, 0);
		if (fade_[k] == 0)
			fading_++;
		fade_[k] = kFadeFrames;
	}
	for (int k = voices_; k < n; k++)   // added (the caller brings them up to date)
	{
		if (fade_[k] > 0)
		{
			fade_[k] = 0;
			fading_--;
		}
		when_[k] = ++clock_;   // as if just released: a free voice that is ready takes the next note first
	}
	voices_ = n;
	from_ = 0;
	to_ = active();
}

void PolySynth::only(int first, int last)
{
	const int a = active();
	from_ = first < 0 ? 0 : (first >= a ? a - 1 : first);
	to_ = last <= from_ ? from_ + 1 : (last > a ? a : last);
}

bool PolySynth::set_layer(bool on)
{
	if (on == layer_)
		return true;
	if (on)
	{
		if (2 * voices_ > loaded_.load(std::memory_order_acquire))
			return false;
		for (int k = voices_; k < 2 * voices_; k++)
		{
			if (fade_[k] > 0)
			{
				fade_[k] = 0;
				fading_--;
			}
			held_[k] = false;
			keys_[k].reset();
			note_[k] = -1;
			when_[k] = ++clock_;
		}
		layer_ = true;
		blend_fade_ = 0;
		gain_[0].fill(1.0f);   // the second layer's oscillators come in from silence
		gain_[1].fill(0.0f);
	}
	else
	{
		for (int k = voices_; k < 2 * voices_; k++)   // released and silenced; their oscillators fade out (render)
		{
			release_all(k);
			note_[k] = -1;
			v_[k]->midi_cc(123, 0);
			v_[k]->midi_cc(120, 0);
		}
		layer_ = false;
		blend_fade_ = kFadeFrames;
		gain_target_[0].fill(1.0f);
		gain_target_[1].fill(0.0f);
	}
	from_ = 0;
	to_ = active();
	return true;
}

void PolySynth::layer_note_on(int note, int velocity)
{
	if (!layer_)
		return;
	for (int k = 0; k < voices_; k++)   // the voice holding the key (one voice: voice 0), mirrored
		if (keys_[k].test(size_t(note & 127)))
		{
			press(k + voices_, note, velocity);
			return;
		}
}

void PolySynth::match_controllers(int first)
{
	for (int k = first < 1 ? 1 : first; k < active(); k++)
		v_[k]->match_controllers(*v_[0]);
}

void PolySynth::press(int k, int note, int velocity)
{
	v_[k]->note_on(note, velocity);
	keys_[k].set(size_t(note & 127));
	note_[k] = note;
	held_[k] = true;
	when_[k] = ++clock_;
}

void PolySynth::release(int k, int note, int velocity)
{
	if (!keys_[k].test(size_t(note & 127)))
		return;
	v_[k]->note_off(note, velocity);
	keys_[k].reset(size_t(note & 127));
	if (keys_[k].none())
	{
		held_[k] = false;
		when_[k] = ++clock_;
	}
}

void PolySynth::release_all(int k)
{
	for (int n = 0; n < 128 && keys_[k].any(); n++)
		release(k, n, 0);
	held_[k] = false;
}

void PolySynth::note_on(int note, int velocity)
{
	if (voices_ == 1)   // every note to voice 0, as the Prophecy (its keys kept: see keys_)
	{
		press(0, note, velocity);
		if (layer_)
			press(1, note, velocity);
		return;
	}
	int k = -1;
	for (int i = 0; i < voices_; i++)   // the same key again: its voice retriggers
		if (keys_[i].test(size_t(note & 127)))
		{
			k = i;
			break;
		}
	if (k < 0)
		for (int i = 0; i < voices_; i++)   // a free voice: the one released longest ago
			if (!held_[i] && (k < 0 || when_[i] < when_[k]))
				k = i;
	if (k < 0)   // every voice held: the one holding its note longest, released (every key it holds)
	{
		k = 0;
		for (int i = 1; i < voices_; i++)
			if (when_[i] < when_[k])
				k = i;
		release_all(k);
		if (layer_)
			release_all(k + voices_);
	}
	press(k, note, velocity);
	if (layer_)   // the second layer: the same note on the voice mirroring it
		press(k + voices_, note, velocity);
}

void PolySynth::note_off(int note, int velocity)
{
	for (int k = 0; k < voices_; k++)   // every voice holding the key (see keys_)
	{
		release(k, note, velocity);
		if (layer_)
			release(k + voices_, note, velocity);
	}
}

void PolySynth::poly_pressure(int note, int value, Synth::KnobMoves *moved)
{
	if (voices_ == 1)
	{
		v_[0]->aftertouch(value, moved);
		if (layer_)
			v_[1]->aftertouch(value, nullptr);
		return;
	}
	if (moved)
		moved->count = 0;
	for (int k = 0; k < voices_; k++)
		if (keys_[k].test(size_t(note & 127)))
		{
			v_[k]->aftertouch(value, k == 0 ? moved : nullptr);
			if (layer_)
				v_[k + voices_]->aftertouch(value, nullptr);
			return;
		}
}

#define KP_ALL(call)                         \
	for (int k = from_; k < to_; k++)    \
		v_[k]->call;

void PolySynth::program(int index) { KP_ALL(program(index)) }
void PolySynth::set_param(int index, int raw) { KP_ALL(set_param(index, raw)) }
void PolySynth::set_program_extra(int offset, int value) { KP_ALL(set_program_extra(offset, value)) }
void PolySynth::set_user_scale(int scale, int key, int cents) { KP_ALL(set_user_scale(scale, key, cents)) }
void PolySynth::set_transpose(int semitones) { KP_ALL(set_transpose(semitones)) }
void PolySynth::set_transpose_position(int pos) { KP_ALL(set_transpose_position(pos)) }
void PolySynth::set_master_tune(int tenths_hz) { KP_ALL(set_master_tune(tenths_hz)) }
void PolySynth::set_delay_reverb(bool on) { KP_ALL(set_delay_reverb(on)) }
void PolySynth::set_knob_assign(int knob, int code) { KP_ALL(set_knob_assign(knob, code)) }
void PolySynth::set_perf_position(int knob, int value) { KP_ALL(set_perf_position(knob, value)) }
void PolySynth::pe_switch(int set, bool on) { KP_ALL(pe_switch(set, on)) }
void PolySynth::set_idle_sleep(bool on) { KP_ALL(set_idle_sleep(on)) }
void PolySynth::set_muted(bool on) { KP_ALL(set_muted(on)) }
void PolySynth::pitch_bend(int value14) { KP_ALL(pitch_bend(value14)) }

#undef KP_ALL

void PolySynth::aftertouch(int value, Synth::KnobMoves *moved)
{
	v_[from_]->aftertouch(value, moved);
	for (int k = from_ + 1; k < to_; k++)
		v_[k]->aftertouch(value, nullptr);
}

Synth::Nrpn PolySynth::midi_cc(int cc, int value, Synth::KnobMoves *moved)
{
	const Synth::Nrpn n = v_[from_]->midi_cc(cc, value, moved);
	for (int k = from_ + 1; k < to_; k++)
		v_[k]->midi_cc(cc, value, nullptr);
	if (cc == 120 || cc == 123)   // All Sound / Notes Off: the engines let go of every key
		for (int k = from_; k < to_; k++)
		{
			keys_[size_t(k)].reset();
			held_[size_t(k)] = false;
		}
	return n;
}

int PolySynth::perf_knob(int knob, int value, pe::Edit out[pe::kSets])
{
	const int n = v_[from_]->perf_knob(knob, value, out);
	pe::Edit scratch[pe::kSets];
	for (int k = from_ + 1; k < to_; k++)
		v_[k]->perf_knob(knob, value, scratch);
	return n;
}

void PolySynth::render(float *left, float *right, int n)
{
	if (layer_ || blend_fade_ > 0)
	{
		render_layered(left, right, n);
		return;
	}
	if (voices_ == 1 && fading_ == 0)
	{
		v_[0]->render(left, right, n);
		return;
	}
	for (int off = 0; off < n;)
	{
		const int c = n - off < int(mix_l_.size()) ? n - off : int(mix_l_.size());
		v_[0]->render(left + off, right + off, c);
		for (int k = 1; k < voices_; k++)
		{
			v_[k]->render(mix_l_.data(), mix_r_.data(), c);
			for (int i = 0; i < c; i++)
			{
				left[off + i] += mix_l_[size_t(i)];
				right[off + i] += mix_r_[size_t(i)];
			}
		}
		for (int k = voices_; fading_ > 0 && k < kMaxVoices; k++)   // dropped voices: a linear fade to silence
		{
			if (fade_[k] == 0)
				continue;
			v_[k]->render(mix_l_.data(), mix_r_.data(), c);
			for (int i = 0; i < c && fade_[k] > 0; i++)
			{
				const float g = float(fade_[k]--) / float(kFadeFrames);
				left[off + i] += g * mix_l_[size_t(i)];
				right[off + i] += g * mix_r_[size_t(i)];
			}
			if (fade_[k] == 0)
				fading_--;
		}
		off += c;
	}
}

// Two layers (Morph): each voice and the one mirroring it render as one sound (Synth::render_blend: one blend
// of their oscillators through both one's filters and effects, mixed), the gains moving linearly from
// where they were to their targets over these n frames (no zipper noise as Morph turns), or, the layer off,
// to (1, 0) over the fade's frames left; then voices dropped fading out.
void PolySynth::render_layered(float *left, float *right, int n)
{
	const int span = layer_ ? n : (blend_fade_ > n ? blend_fade_ : n);   // frames to the targets
	std::array<std::array<float, 5>, 2> start = gain_, end = gain_;
	for (int l = 0; l < 2; l++)
		for (int k = 0; k < 5; k++)
			end[size_t(l)][size_t(k)] += (gain_target_[size_t(l)][size_t(k)] - gain_[size_t(l)][size_t(k)]) * float(n) / float(span);
	for (int off = 0; off < n;)
	{
		const int c = n - off < int(mix_l_.size()) ? n - off : int(mix_l_.size());
		float g0[2][5], g1[2][5];   // this chunk's gains, start and end
		for (int l = 0; l < 2; l++)
			for (int k = 0; k < 5; k++)
			{
				const float s0 = start[size_t(l)][size_t(k)], d = end[size_t(l)][size_t(k)] - s0;
				g0[l][k] = s0 + d * float(off) / float(n);
				g1[l][k] = s0 + d * float(off + c) / float(n);
			}
		for (int i = 0; i < c; i++)
			left[off + i] = right[off + i] = 0.0f;
		for (int k = 0; k < voices_; k++)
		{
			Synth::render_blend(*v_[k], *v_[k + voices_], g0[0], g0[1], g1[0], g1[1], mix_l_.data(), mix_r_.data(), c);
			for (int i = 0; i < c; i++)
			{
				left[off + i] += mix_l_[size_t(i)];
				right[off + i] += mix_r_[size_t(i)];
			}
		}
		for (int k = 2 * voices_; fading_ > 0 && k < kMaxVoices; k++)
		{
			if (fade_[k] == 0)
				continue;
			v_[k]->render(mix_l_.data(), mix_r_.data(), c);
			for (int i = 0; i < c && fade_[k] > 0; i++)
			{
				const float g = float(fade_[k]--) / float(kFadeFrames);
				left[off + i] += g * mix_l_[size_t(i)];
				right[off + i] += g * mix_r_[size_t(i)];
			}
			if (fade_[k] == 0)
				fading_--;
		}
		off += c;
	}
	gain_ = end;
	if (!layer_)
	{
		blend_fade_ = blend_fade_ > n ? blend_fade_ - n : 0;
		if (blend_fade_ == 0)
			gain_ = gain_target_;
	}
}

bool PolySynth::sleeping() const
{
	for (int k = 0; k < active(); k++)
		if (!v_[k]->sleeping())
			return false;
	return true;
}

} // namespace kp
