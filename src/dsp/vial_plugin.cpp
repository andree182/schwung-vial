/*
 * Vial DSP Plugin for Move Anything / Schwung
 *
 * GPL-3.0 License
 */

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <vector>

/* Plugin API definitions */
extern "C" {
#include <stdint.h>

#define MOVE_PLUGIN_API_VERSION 1
#define MOVE_SAMPLE_RATE 44100
#define MOVE_FRAMES_PER_BLOCK 128

typedef struct host_api_v1 {
  uint32_t api_version;
  int sample_rate;
  int frames_per_block;
  uint8_t *mapped_memory;
  int audio_out_offset;
  int audio_in_offset;
  void (*log)(const char *msg);
  int (*midi_send_internal)(const uint8_t *msg, int len);
  int (*midi_send_external)(const uint8_t *msg, int len);
} host_api_v1_t;

#define MOVE_PLUGIN_API_VERSION_2 2

typedef struct plugin_api_v2 {
  uint32_t api_version;
  void *(*create_instance)(const char *module_dir, const char *json_defaults);
  void (*destroy_instance)(void *instance);
  void (*on_midi)(void *instance, const uint8_t *msg, int len, int source);
  void (*set_param)(void *instance, const char *key, const char *val);
  int (*get_param)(void *instance, const char *key, char *buf, int buf_len);
  int (*get_error)(void *instance, char *buf, int buf_len);
  void (*render_block)(void *instance, int16_t *out_interleaved_lr, int frames);
} plugin_api_v2_t;

typedef plugin_api_v2_t *(*move_plugin_init_v2_fn)(const host_api_v1_t *host);
#define MOVE_PLUGIN_INIT_V2_SYMBOL "move_plugin_init_v2"
}

/* Vial headers */
#include <JuceHeader.h>
#include "json/json.h"
#include "load_save.h"
#include "midi_manager.h"
#include "synth_base.h"
#include "synth_parameters.h"
#include "synth_engine/sound_engine.h"
#include "wavetable_creator.h"
#include "lookups/wave_frame.h"
#include "modules/modulation_connection_processor.h"
#include "amino_wavetables.h"

using json = nlohmann::json;

/* Minimal JUCE stubs for headless build without juce_graphics/FreeType */
namespace juce {
const char *juce_compilationDate = __DATE__;
const char *juce_compilationTime = __TIME__;

Colour::Colour(uint32 col) noexcept
    : argb(static_cast<uint8>((col >> 24) & 0xff),
           static_cast<uint8>((col >> 16) & 0xff),
           static_cast<uint8>((col >> 8) & 0xff),
           static_cast<uint8>(col & 0xff)) {}
}

/* Host API reference */
static const host_api_v1_t *g_host = nullptr;

extern "C" void plugin_log(const char *msg) {
  if (g_host && g_host->log) {
    char buf[1024];
    snprintf(buf, sizeof(buf), "[vial] %s", msg);
    g_host->log(buf);
  }
}

/* Curated Vial parameters exposed to Schwung UI & chain_params */
static const char *kUiVialParams[] = {
    /* Oscillator 1 */
    "osc_1_on", "osc_1_level", "osc_1_transpose", "osc_1_tune", "osc_1_pan",
    "osc_1_unison_voices", "osc_1_unison_detune", "osc_1_wave_frame",
    "osc_1_distortion_type", "osc_1_distortion_amount",
    "osc_1_spectral_morph_type", "osc_1_spectral_morph_amount",
    "osc_1_destination",
    /* Oscillator 2 */
    "osc_2_on", "osc_2_level", "osc_2_transpose", "osc_2_tune", "osc_2_pan",
    "osc_2_unison_voices", "osc_2_unison_detune", "osc_2_wave_frame",
    "osc_2_distortion_type", "osc_2_distortion_amount",
    "osc_2_spectral_morph_type", "osc_2_spectral_morph_amount",
    "osc_2_destination",
    /* Oscillator 3 */
    "osc_3_on", "osc_3_level", "osc_3_transpose", "osc_3_tune", "osc_3_pan",
    "osc_3_unison_voices", "osc_3_unison_detune", "osc_3_wave_frame",
    "osc_3_distortion_type", "osc_3_distortion_amount",
    "osc_3_spectral_morph_type", "osc_3_spectral_morph_amount",
    "osc_3_destination",
    /* Sample / Noise */
    "sample_on", "sample_level", "sample_transpose", "sample_tune",
    "sample_pan", "sample_keytrack", "sample_loop", "sample_destination",
    /* Filter 1 */
    "filter_1_on", "filter_1_model", "filter_1_style", "filter_1_cutoff",
    "filter_1_resonance", "filter_1_drive", "filter_1_blend", "filter_1_mix",
    "filter_1_keytrack", "filter_1_osc1_input", "filter_1_osc2_input",
    "filter_1_osc3_input", "filter_1_sample_input",
    /* Filter 2 */
    "filter_2_on", "filter_2_model", "filter_2_style", "filter_2_cutoff",
    "filter_2_resonance", "filter_2_drive", "filter_2_blend", "filter_2_mix",
    "filter_2_keytrack", "filter_2_osc1_input", "filter_2_osc2_input",
    "filter_2_osc3_input", "filter_2_sample_input", "filter_2_filter_input",
    /* Envelopes 1-3 */
    "env_1_attack", "env_1_decay", "env_1_sustain", "env_1_release",
    "env_1_delay", "env_1_hold",
    "env_2_attack", "env_2_decay", "env_2_sustain", "env_2_release",
    "env_2_delay", "env_2_hold",
    "env_3_attack", "env_3_decay", "env_3_sustain", "env_3_release",
    "env_3_delay", "env_3_hold",
    /* LFOs 1-2 */
    "lfo_1_frequency", "lfo_1_sync", "lfo_1_tempo", "lfo_1_sync_type",
    "lfo_1_phase", "lfo_1_fade_time", "lfo_1_smooth_time",
    "lfo_2_frequency", "lfo_2_sync", "lfo_2_tempo", "lfo_2_sync_type",
    "lfo_2_phase", "lfo_2_fade_time", "lfo_2_smooth_time",
    /* Effects */
    "chorus_on", "chorus_dry_wet", "chorus_feedback", "chorus_frequency",
    "chorus_mod_depth", "chorus_voices",
    "flanger_on", "flanger_dry_wet", "flanger_feedback", "flanger_frequency",
    "flanger_mod_depth", "flanger_center",
    "phaser_on", "phaser_dry_wet", "phaser_feedback", "phaser_frequency",
    "phaser_mod_depth", "phaser_center",
    "distortion_on", "distortion_type", "distortion_drive", "distortion_mix",
    "delay_on", "delay_dry_wet", "delay_feedback", "delay_frequency",
    "delay_sync", "delay_tempo", "delay_style",
    "reverb_on", "reverb_dry_wet", "reverb_decay_time", "reverb_size",
    "reverb_high_shelf_gain", "reverb_low_shelf_gain",
    "compressor_on", "compressor_mix", "compressor_attack",
    "compressor_release", "compressor_low_gain", "compressor_band_gain",
    "compressor_high_gain",
    /* Macros */
    "macro_control_1", "macro_control_2", "macro_control_3", "macro_control_4",
    /* Settings */
    "polyphony", "portamento_time", "portamento_slope", "legato",
    "pitch_bend_range", "velocity_track", "voice_tune"
};

static std::string json_escape(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '"' || c == '\\')
      out += '\\';
    out += c;
  }
  return out;
}

/* Built-in Vial PredefinedWaveFrames names (indices 1..6 after 0="Preset") */
static const char *const kVialPredefinedWaveNames[6] = {
    "Vial Sin", "Vial Sat Sin", "Vial Triangle",
    "Vial Square", "Vial Pulse", "Vial Saw"
};
static constexpr int kNumWavetableChoices = 1 + 6 + AMINO_NUM_TABLES; /* 81 */

/* LFO shape options (0="Preset", 1..6=LineGenerator shapes) */
static const char *const kLfoShapeOptions[7] = {
    "Preset", "Triangle", "Sine", "Saw Up", "Saw Down", "Square", "Ramp"
};
static constexpr int kNumLfoShapeChoices = 7;

/* 8-Slot Modulation Matrix Sources & Destinations */
static constexpr int kNumModSlots = 8;

static const char *const kModSources[] = {
    "none",
    "env_1",
    "env_2",
    "env_3",
    "lfo_1",
    "lfo_2",
    "lfo_3",
    "velocity",
    "aftertouch",
    "mod_wheel",
    "pitch_wheel",
    "note",
    "macro_control_1",
    "macro_control_2",
    "macro_control_3",
    "macro_control_4"
};
static constexpr int kNumModSources = (int)(sizeof(kModSources) / sizeof(kModSources[0]));

static const char *const kModDestinations[] = {
    "filter_1_cutoff",
    "filter_1_resonance",
    "filter_1_drive",
    "filter_1_blend",
    "filter_2_cutoff",
    "filter_2_resonance",
    "osc_1_level",
    "osc_1_transpose",
    "osc_1_tune",
    "osc_1_pan",
    "osc_1_wave_frame",
    "osc_1_unison_detune",
    "osc_1_distortion_amount",
    "osc_1_spectral_morph_amount",
    "osc_2_level",
    "osc_2_transpose",
    "osc_2_tune",
    "osc_2_pan",
    "osc_2_wave_frame",
    "osc_2_unison_detune",
    "osc_2_distortion_amount",
    "osc_2_spectral_morph_amount",
    "osc_3_level",
    "osc_3_transpose",
    "osc_3_tune",
    "osc_3_wave_frame",
    "sample_level",
    "volume",
    "voice_tune",
    "lfo_1_frequency",
    "lfo_2_frequency",
    "delay_dry_wet",
    "delay_feedback",
    "reverb_dry_wet",
    "reverb_decay_time",
    "chorus_dry_wet",
    "distortion_drive"
};
static constexpr int kNumModDestinations = (int)(sizeof(kModDestinations) / sizeof(kModDestinations[0]));

/* =====================================================================
 * Headless Vial instance class
 * ===================================================================== */
class VialMoveInstance : public HeadlessSynth {
public:
  VialMoveInstance()
      : HeadlessSynth(), current_time_seconds_(0.0), silent_blocks_(0) {}
  ~VialMoveInstance() override {}

  using SynthBase::getConnection;
  using SynthBase::controls_;

  void wakeFromSleep() { silent_blocks_ = 0; }
  bool isSleeping() const { return silent_blocks_ >= 150; }

  void prepare(double sample_rate, int buffer_size) {
    (void)buffer_size;
    juce::ScopedLock lock(getCriticalSection());
    engine_->setSampleRate(sample_rate);
    engine_->updateAllModulationSwitches();
    midi_manager_->setSampleRate(sample_rate);
  }

  void allSoundsOff() {
    juce::ScopedLock lock(getCriticalSection());
    engine_->allSoundsOff();
  }

  void setBpm(float bpm) {
    juce::ScopedLock lock(getCriticalSection());
    engine_->setBpm(bpm);
  }

  void applyOversampling(int level) {
    juce::ScopedLock lock(getCriticalSection());
    auto it = controls_.find("oversampling");
    if (it != controls_.end() && it->second != nullptr) {
      it->second->set((float)std::clamp(level, 0, 3));
    }
    checkOversampling();
  }

  bool hasControl(const std::string &name) const {
    auto it = controls_.find(name);
    return it != controls_.end() && it->second != nullptr;
  }

  void setControl(const std::string &name, float val) {
    juce::ScopedLock lock(getCriticalSection());
    silent_blocks_ = 0;
    auto it = controls_.find(name);
    if (it != controls_.end() && it->second != nullptr) {
      it->second->set(val);
    }
  }

  float getControl(const std::string &name, float fallback = 0.0f) {
    juce::ScopedLock lock(getCriticalSection());
    auto it = controls_.find(name);
    if (it != controls_.end() && it->second != nullptr) {
      return it->second->value();
    }
    return fallback;
  }

  void process(juce::AudioSampleBuffer *buffer, juce::MidiBuffer &midi_messages,
               int num_samples) {
    /* Non-blocking lock on the audio thread: if a preset is mid-load on the UI
     * thread, output silence for this 128-frame block instead of racing or xrunning. */
    juce::ScopedTryLock lock(getCriticalSection());
    if (!lock.isLocked())
      return;

    if (!midi_messages.isEmpty()) {
      silent_blocks_ = 0;
    } else if (silent_blocks_ >= 150 && engine_->getNumActiveVoices() == 0) {
      /* Engine and FX tails have decayed to silence; skip DSP until next MIDI/param event */
      return;
    }

    processModulationChanges();
    if (num_samples > 0)
      processKeyboardEvents(midi_messages, num_samples);

    double sample_rate = getSampleRate();
    if (sample_rate <= 0.0)
      sample_rate = (double)MOVE_SAMPLE_RATE;
    double sample_time = 1.0 / sample_rate;

    for (int sample_offset = 0; sample_offset < num_samples;) {
      int chunk = std::min<int>(num_samples - sample_offset, vial::kMaxBufferSize);

      engine_->correctToTime(current_time_seconds_);
      processMidi(midi_messages, sample_offset, sample_offset + chunk);
      processAudio(buffer, 2, chunk, sample_offset);

      current_time_seconds_ += chunk * sample_time;
      sample_offset += chunk;
    }

    if (midi_messages.isEmpty() && engine_->getNumActiveVoices() == 0) {
      float peak = buffer->getMagnitude(0, num_samples);
      if (peak < 1e-5f)
        silent_blocks_++;
      else
        silent_blocks_ = 0;
    } else {
      silent_blocks_ = 0;
    }
  }

  void setOscillatorShape(int osc_index, int helm_wave) {
    WavetableCreator *creator = getWavetableCreator(osc_index);
    if (!creator)
      return;

    creator->clear();
    WavetableGroup *group = new WavetableGroup();
    WaveSource *source = new WaveSource();
    source->insertNewKeyframe(0);
    WaveSourceKeyframe *keyframe = source->getKeyframe(0);

    /* Helm waveform indices:
     * 0=Sine, 1=Triangle, 2=Square, 3=Saw Down, 4=Saw Up,
     * 5..7=Step waves, 8..10=Pyramid waves */
    vial::PredefinedWaveFrames::Shape shape = vial::PredefinedWaveFrames::kSaw;
    if (helm_wave == 0)
      shape = vial::PredefinedWaveFrames::kSin;
    else if (helm_wave == 1 || (helm_wave >= 8 && helm_wave <= 10))
      shape = vial::PredefinedWaveFrames::kTriangle;
    else if (helm_wave == 2 || (helm_wave >= 5 && helm_wave <= 7))
      shape = vial::PredefinedWaveFrames::kSquare;
    else if (helm_wave == 11)
      shape = vial::PredefinedWaveFrames::kPulse;
    else
      shape = vial::PredefinedWaveFrames::kSaw;

    keyframe->wave_frame()->copy(vial::PredefinedWaveFrames::getWaveFrame(shape));
    group->addComponent(source);
    creator->addGroup(group);
    creator->render();
  }

  void setOscillatorPulseWidth(int osc_index, float pulse_width) {
    WavetableCreator *creator = getWavetableCreator(osc_index);
    if (!creator)
      return;
    float pw = std::clamp(pulse_width, 0.05f, 0.95f);
    creator->clear();
    WavetableGroup *group = new WavetableGroup();
    WaveSource *source = new WaveSource();
    source->insertNewKeyframe(0);
    WaveSourceKeyframe *keyframe = source->getKeyframe(0);
    vial::WaveFrame *wf = keyframe->wave_frame();
    int high_samples = std::clamp((int)std::round(pw * (float)vial::WaveFrame::kWaveformSize),
                                  1, vial::WaveFrame::kWaveformSize - 1);
    for (int i = 0; i < vial::WaveFrame::kWaveformSize; ++i) {
      wf->time_domain[i] = (i < high_samples) ? 1.0f : -1.0f;
    }
    wf->toFrequencyDomain();
    wf->removedDc();
    group->addComponent(source);
    creator->addGroup(group);
    creator->render();
  }

  bool loadSurgeWavetableIntoOsc(int osc_index, const uint8_t *ptr, size_t avail,
                                 size_t &consumed, float morph_pos,
                                 float wt_vskew = 0.0f, float wt_saturate = 0.0f) {
    consumed = 0;
    WavetableCreator *creator = getWavetableCreator(osc_index);
    if (!creator || avail < 12)
      return false;

    uint32_t n_samples = 0;
    uint16_t n_tables = 0;
    uint16_t flags = 0;
    memcpy(&n_samples, ptr + 4, 4);
    memcpy(&n_tables, ptr + 8, 2);
    memcpy(&flags, ptr + 10, 2);

    if (n_samples < 4 || n_samples > 4096 || n_tables < 1 || n_tables > 512)
      return false;

    bool is_int16 = (flags & 4) != 0;
    size_t sample_bytes = is_int16 ? 2 : 4;
    size_t data_bytes = (size_t)n_samples * (size_t)n_tables * sample_bytes;
    if (12 + data_bytes > avail)
      return false;

    consumed = 12 + data_bytes;
    const uint8_t *pcm = ptr + 12;

    creator->clear();
    WavetableGroup *group = new WavetableGroup();
    WaveSource *source = new WaveSource();

    /* Compute peak amplitude across int16 wavetable (Surge stores int16 WTs at +/-16384 = 0.5) */
    float wt_gain = 1.0f;
    if (is_int16) {
      int16_t max_abs = 0;
      const int16_t *p16 = reinterpret_cast<const int16_t *>(pcm);
      size_t total_samp = (size_t)n_samples * (size_t)n_tables;
      for (size_t s = 0; s < total_samp; ++s) {
        int32_t a = std::abs((int32_t)p16[s]);
        if (a > max_abs) max_abs = (int16_t)std::min<int32_t>(a, 32767);
      }
      if (max_abs > 1024 && max_abs < 24576) {
        wt_gain = std::min(2.0f, 32767.0f / (float)max_abs);
      }
    }

    /* Sample up to 16 evenly spaced frames across the Surge wavetable */
    int num_kf = std::min<int>((int)n_tables, 16);
    for (int kf = 0; kf < num_kf; ++kf) {
      int src_frame = (num_kf == 1) ? 0 : (kf * ((int)n_tables - 1)) / (num_kf - 1);
      int pos = (num_kf == 1) ? 0 : (kf * (vial::kNumOscillatorWaveFrames - 1)) / (num_kf - 1);
      source->insertNewKeyframe(pos);
      WaveSourceKeyframe *keyframe = source->getKeyframe(kf);
      vial::WaveFrame *wf = keyframe->wave_frame();

      const uint8_t *frame_ptr = pcm + (size_t)src_frame * n_samples * sample_bytes;
      float vskew_a = std::clamp(wt_vskew, -1.0f, 1.0f) * 0.5f;
      float sat_c = std::clamp(wt_saturate, 0.0f, 1.0f);
      float sat_clip = -8.0f * sat_c * sat_c * sat_c;
      bool apply_wt_shaper = (std::abs(vskew_a) > 1e-4f || sat_c > 1e-4f);
      for (int i = 0; i < vial::WaveFrame::kWaveformSize; ++i) {
        float src_pos = ((float)i * (float)n_samples) / (float)vial::WaveFrame::kWaveformSize;
        int idx0 = (int)src_pos % (int)n_samples;
        int idx1 = (idx0 + 1) % (int)n_samples;
        float frac = src_pos - std::floor(src_pos);

        float s0 = 0.0f, s1 = 0.0f;
        if (is_int16) {
          int16_t v0, v1;
          memcpy(&v0, frame_ptr + idx0 * 2, 2);
          memcpy(&v1, frame_ptr + idx1 * 2, 2);
          s0 = v0 * (wt_gain / 32768.0f);
          s1 = v1 * (wt_gain / 32768.0f);
        } else {
          memcpy(&s0, frame_ptr + idx0 * 4, 4);
          memcpy(&s1, frame_ptr + idx1 * 4, 4);
        }
        float x = std::clamp(s0 + frac * (s1 - s0), -1.0f, 1.0f);
        if (apply_wt_shaper) {
          x = x - vskew_a * x * x + vskew_a;
          x = std::clamp(x * (1.0f - sat_clip) + sat_clip * x * x * x, -1.0f, 1.0f);
        }
        wf->time_domain[i] = x;
      }
      wf->toFrequencyDomain();
      if (std::abs(vskew_a) > 1e-4f) {
        wf->removedDc();
      }
    }

    group->addComponent(source);
    creator->addGroup(group);
    creator->render();

    std::string vkey = "osc_" + std::to_string(osc_index + 1);
    setControl(vkey + "_wave_frame",
               std::clamp(morph_pos, 0.0f, 1.0f) * (float)(vial::kNumOscillatorWaveFrames - 1));
    return true;
  }

  void applyWavetableChoice(int osc_index, int wt_choice) {
    if (osc_index < 0 || osc_index >= vial::kNumOscillators || wt_choice <= 0)
      return;
    juce::ScopedLock lock(getCriticalSection());
    silent_blocks_ = 0;
    WavetableCreator *creator = getWavetableCreator(osc_index);
    if (!creator)
      return;

    creator->clear();
    WavetableGroup *group = new WavetableGroup();
    WaveSource *source = new WaveSource();

    if (wt_choice >= 1 && wt_choice <= 6) {
      source->insertNewKeyframe(0);
      WaveSourceKeyframe *kf = source->getKeyframe(0);
      vial::PredefinedWaveFrames::Shape shape =
          (vial::PredefinedWaveFrames::Shape)(wt_choice - 1);
      kf->wave_frame()->copy(vial::PredefinedWaveFrames::getWaveFrame(shape));
    } else if (wt_choice >= 7 && wt_choice < 7 + AMINO_NUM_TABLES) {
      int table_idx = wt_choice - 7;
      for (int kf = 0; kf < 16; ++kf) {
        int src_frame = (kf * (AMINO_NUM_FRAMES - 1)) / 15;
        int pos = (kf * (vial::kNumOscillatorWaveFrames - 1)) / 15;
        source->insertNewKeyframe(pos);
        WaveSourceKeyframe *keyframe = source->getKeyframe(kf);
        vial::WaveFrame *wf = keyframe->wave_frame();
        const signed char *pcm = amino_wavetable_data[table_idx][src_frame];
        for (int i = 0; i < vial::WaveFrame::kWaveformSize; ++i) {
          float src_pos = ((float)i * (float)AMINO_FRAME_LEN) /
                          (float)vial::WaveFrame::kWaveformSize;
          int idx0 = (int)src_pos % AMINO_FRAME_LEN;
          int idx1 = (idx0 + 1) % AMINO_FRAME_LEN;
          float frac = src_pos - std::floor(src_pos);
          float s0 = (float)pcm[idx0] * (1.0f / 127.0f);
          float s1 = (float)pcm[idx1] * (1.0f / 127.0f);
          wf->time_domain[i] = s0 + frac * (s1 - s0);
        }
        wf->toFrequencyDomain();
      }
    }

    group->addComponent(source);
    creator->addGroup(group);
    creator->render();
  }

  bool sampleOscWaveform64(int osc_index, int frame_index, uint8_t *out64) {
    if (osc_index < 0 || osc_index >= vial::kNumOscillators)
      return false;
    juce::ScopedLock lock(getCriticalSection());
    vial::Wavetable *wt = getWavetable(osc_index);
    if (!wt)
      return false;
    const vial::Wavetable::WavetableData *data = wt->getAllData();
    if (!data || data->num_frames <= 0 || !data->wave_data)
      return false;
    int f = std::clamp(frame_index, 0, data->num_frames - 1);
    const vial::mono_float *pcm = data->wave_data[f];
    float peak = 0.0f;
    constexpr int stride = vial::Wavetable::kWaveformSize / 64;
    for (int i = 0; i < 64; ++i) {
      float s = pcm[i * stride];
      if (std::abs(s) > peak) peak = std::abs(s);
    }
    float norm = (peak > 1e-4f) ? (1.0f / peak) : 1.0f;
    for (int i = 0; i < 64; ++i) {
      float s = pcm[i * stride] * norm;
      int v = (int)std::round(std::clamp(s, -1.0f, 1.0f) * 127.0f) + 128;
      out64[i] = (uint8_t)std::clamp(v, 0, 255);
    }
    return true;
  }

  void applyLfoShapeChoice(int lfo_index, int shape_choice) {
    if (lfo_index < 0 || lfo_index >= vial::kNumLfos || shape_choice <= 0)
      return;
    juce::ScopedLock lock(getCriticalSection());
    silent_blocks_ = 0;
    LineGenerator *lfo = getLfoSource(lfo_index);
    if (!lfo)
      return;
    switch (shape_choice) {
      case 1: lfo->initTriangle(); break;
      case 2: lfo->initSin(); break;
      case 3: lfo->initSawUp(); break;
      case 4: lfo->initSawDown(); break;
      case 5: lfo->initSquare(); break;
      case 6: lfo->initLinear(); break;
      default: break;
    }
  }

  void disconnectModulationSafe(const std::string &src, const std::string &dst) {
    if (src.empty() || dst.empty())
      return;
    juce::ScopedLock lock(getCriticalSection());
    silent_blocks_ = 0;
    disconnectModulation(src, dst);
    processModulationChanges();
    engine_->updateAllModulationSwitches();
  }

  void updateModulationSlot(const std::string &src, const std::string &dst, float amount) {
    if (src.empty() || dst.empty())
      return;
    juce::ScopedLock lock(getCriticalSection());
    silent_blocks_ = 0;
    if (connectModulationSafe(src, dst, amount)) {
      processModulationChanges();
      engine_->updateAllModulationSwitches();
    }
  }

  bool connectModulationSafe(const std::string &src, const std::string &dst, float amount) {
    if (src.empty() || dst.empty())
      return false;
    if (!engine_->getModulationSource(src))
      return false;
    if (!engine_->getMonoModulationDestination(dst))
      return false;
    if (!engine_->getMonoModulationSwitch(dst))
      return false;

    connectModulation(src, dst);
    vial::ModulationConnection *conn = getConnection(src, dst);
    if (conn && conn->modulation_processor) {
      conn->modulation_processor->setBaseValue(std::clamp(amount, -1.0f, 1.0f));
      return true;
    }
    return false;
  }

  bool loadNativePreset(const juce::File &file, std::string &error) {
    juce::ScopedLock lock(getCriticalSection());
    bool ok = loadFromFile(file, error);
    if (ok) {
      processModulationChanges();
      engine_->updateAllModulationSwitches();
    }
    return ok;
  }

  bool loadHelmPreset(const juce::File &file, std::string &error) {
    if (!file.existsAsFile()) {
      error = "File does not exist: " + file.getFullPathName().toStdString();
      return false;
    }

    juce::String content = file.loadFileAsString();
    json helm_json;
    try {
      helm_json = json::parse(content.toStdString(), nullptr);
    } catch (const json::exception &e) {
      error = std::string("JSON parse error: ") + e.what();
      return false;
    }

    if (!helm_json.count("settings") || !helm_json["settings"].is_object()) {
      error = "Missing settings object in Helm preset";
      return false;
    }

    const json &settings = helm_json["settings"];

    juce::ScopedLock lock(getCriticalSection());
    loadInitPreset();

    // Oscillators
    int osc1_wave = settings.value("osc_1_waveform", 2);
    setOscillatorShape(0, osc1_wave);
    float osc1_vol = settings.value("osc_1_volume", 0.7f);
    setControl("osc_1_on", osc1_vol > 0.001f ? 1.0f : 0.0f);
    setControl("osc_1_level", std::sqrt(std::clamp(osc1_vol, 0.0f, 1.0f)));
    setControl("osc_1_transpose", settings.value("osc_1_transpose", 0.0f));
    setControl("osc_1_tune", settings.value("osc_1_tune", 0.0f));
    setControl("osc_1_unison_voices", (float)std::clamp((int)settings.value("osc_1_unison_voices", 1.0f), 1, 16));
    setControl("osc_1_unison_detune", std::clamp(settings.value("osc_1_unison_detune", 0.0f) * 0.1f, 0.0f, 10.0f));

    int osc2_wave = settings.value("osc_2_waveform", 2);
    setOscillatorShape(1, osc2_wave);
    float osc2_vol = settings.value("osc_2_volume", 0.0f);
    setControl("osc_2_on", osc2_vol > 0.001f ? 1.0f : 0.0f);
    setControl("osc_2_level", std::sqrt(std::clamp(osc2_vol, 0.0f, 1.0f)));
    setControl("osc_2_transpose", settings.value("osc_2_transpose", 0.0f));
    setControl("osc_2_tune", settings.value("osc_2_tune", 0.0f));
    setControl("osc_2_unison_voices", (float)std::clamp((int)settings.value("osc_2_unison_voices", 1.0f), 1, 16));
    setControl("osc_2_unison_detune", std::clamp(settings.value("osc_2_unison_detune", 0.0f) * 0.1f, 0.0f, 10.0f));

    // Cross modulation (one-way FM: Osc 2 -> Osc 1; mutual FM in Vial destabilizes pitch)
    float cross_mod = std::clamp((float)settings.value("cross_modulation", 0.0f), 0.0f, 0.5f);
    if (cross_mod > 0.001f) {
      setControl("osc_1_distortion_type", 7.0f);   // kFmOscillatorA (FM <- Osc 2)
      setControl("osc_1_distortion_amount", std::clamp(cross_mod * 0.6f, 0.0f, 0.5f));
    }

    // Sub oscillator -> mapped onto Vial's Oscillator 3 (Vial has no separate sub module)
    float sub_vol = settings.value("sub_volume", 0.0f);
    int sub_wave = settings.value("sub_waveform", 0);
    float sub_octave = settings.value("sub_octave", 0.0f);
    setOscillatorShape(2, sub_wave);
    setControl("osc_3_on", sub_vol > 0.001f ? 1.0f : 0.0f);
    setControl("osc_3_level", std::sqrt(std::clamp(sub_vol, 0.0f, 1.0f)));
    setControl("osc_3_transpose", -12.0f - (sub_octave > 0.5f ? 12.0f : 0.0f));
    setControl("osc_3_unison_voices", 1.0f);

    // Noise/sample
    float noise_vol = settings.value("noise_volume", 0.0f);
    setControl("sample_on", noise_vol > 0.001f ? 1.0f : 0.0f);
    setControl("sample_level", noise_vol);

    // LFOs: poly_lfo -> lfo_1, mono_lfo_1 -> lfo_2, mono_lfo_2 -> lfo_3
    auto mapHelmLfo = [&](const std::string &h_prefix, const std::string &v_prefix, int lfo_idx, bool is_mono) {
      float freq = settings.value(h_prefix + "_frequency", 1.0f);
      float sync = settings.value(h_prefix + "_sync", 1.0f);
      float tempo = settings.value(h_prefix + "_tempo", 7.0f);
      float retrig = settings.value(h_prefix + "_retrigger", is_mono ? 0.0f : 1.0f);
      int wave = (int)settings.value(h_prefix + "_waveform", 0.0f);
      setControl(v_prefix + "_frequency", std::clamp(freq, -7.0f, 9.0f));
      setControl(v_prefix + "_sync", std::clamp(sync, 0.0f, 3.0f));
      setControl(v_prefix + "_tempo", std::clamp(tempo, 0.0f, 12.0f));
      setControl(v_prefix + "_sync_type", (retrig > 0.5f) ? 0.0f : 1.0f); // 0=Trigger, 1=Sync
      if (LineGenerator *lfo = getLfoSource(lfo_idx)) {
        if (wave == 0) lfo->initSin();
        else if (wave == 1) lfo->initTriangle();
        else if (wave == 2 || (wave >= 5 && wave <= 7)) lfo->initSquare();
        else if (wave == 3) lfo->initSawDown();
        else if (wave == 4) lfo->initSawUp();
        else lfo->initTriangle();
      }
    };
    mapHelmLfo("poly_lfo", "lfo_1", 0, false);
    mapHelmLfo("mono_lfo_1", "lfo_2", 1, true);
    mapHelmLfo("mono_lfo_2", "lfo_3", 2, true);

    // Envelopes (Helm uses quadratic time t = x^2, Vial uses quartic t = y^4 -> y = sqrt(x))
    auto helmEnvTimeToVial = [](float x) -> float {
      return std::clamp(std::sqrt(std::max(0.0f, x)), 0.0f, 2.37842f);
    };
    setControl("env_1_attack", helmEnvTimeToVial(settings.value("amp_attack", 0.01f)));
    setControl("env_1_decay", helmEnvTimeToVial(settings.value("amp_decay", 1.0f)));
    setControl("env_1_sustain", std::clamp((float)settings.value("amp_sustain", 1.0f), 0.0f, 1.0f));
    setControl("env_1_release", helmEnvTimeToVial(settings.value("amp_release", 0.3f)));

    setControl("env_2_attack", helmEnvTimeToVial(settings.value("fil_attack", 0.01f)));
    setControl("env_2_decay", helmEnvTimeToVial(settings.value("fil_decay", 1.0f)));
    setControl("env_2_sustain", std::clamp((float)settings.value("fil_sustain", 0.5f), 0.0f, 1.0f));
    setControl("env_2_release", helmEnvTimeToVial(settings.value("fil_release", 0.5f)));

    setControl("env_3_attack", helmEnvTimeToVial(settings.value("mod_attack", 0.01f)));
    setControl("env_3_decay", helmEnvTimeToVial(settings.value("mod_decay", 1.0f)));
    setControl("env_3_sustain", std::clamp((float)settings.value("mod_sustain", 0.5f), 0.0f, 1.0f));
    setControl("env_3_release", helmEnvTimeToVial(settings.value("mod_release", 0.5f)));

    // Filter
    float filter_on = settings.value("filter_on", 1.0f);
    setControl("filter_1_on", filter_on);
    setControl("filter_1_cutoff", std::clamp((float)settings.value("cutoff", 60.0f), 8.0f, 136.0f));
    setControl("filter_1_resonance", std::clamp((float)settings.value("resonance", 0.0f), 0.0f, 1.0f));
    setControl("filter_1_drive", std::clamp((float)settings.value("filter_drive", 0.0f), 0.0f, 20.0f));
    setControl("filter_1_keytrack", std::clamp((float)settings.value("keytrack", 0.0f), -1.0f, 1.0f));
    setControl("filter_1_osc1_input", 1.0f);
    setControl("filter_1_osc2_input", 1.0f);
    setControl("filter_1_osc3_input", 1.0f);
    setControl("filter_1_sample_input", 1.0f);

    // Filter style & blend mapping (Helm: style 0=12dB, 1=24dB, 2=Shelf; blend 0=LP, 1=BP, 2=HP)
    int filter_style = settings.value("filter_style", 0);
    float filter_blend = std::clamp((float)settings.value("filter_blend", 0.0f), 0.0f, 2.0f);
    setControl("filter_1_model", 0.0f); // Analog
    setControl("filter_1_style", (filter_style == 1) ? 1.0f : 0.0f); // 0=12dB, 1=24dB
    setControl("filter_1_blend", filter_blend);

    // Delay
    setControl("delay_on", settings.value("delay_on", 0.0f));
    setControl("delay_dry_wet", settings.value("delay_dry_wet", 0.3f));
    setControl("delay_feedback", settings.value("delay_feedback", 0.5f));
    setControl("delay_sync", settings.value("delay_sync", 1.0f));
    setControl("delay_tempo", settings.value("delay_tempo", 7.0f));

    // Reverb
    setControl("reverb_on", settings.value("reverb_on", 0.0f));
    setControl("reverb_dry_wet", settings.value("reverb_dry_wet", 0.3f));
    setControl("reverb_decay_time", settings.value("reverb_feedback", 0.5f));
    setControl("reverb_high_shelf_gain", -6.0f * settings.value("reverb_damping", 0.5f));

    // Distortion
    setControl("distortion_on", settings.value("distortion_on", 0.0f));
    setControl("distortion_drive", settings.value("distortion_drive", 0.0f));
    setControl("distortion_mix", settings.value("distortion_mix", 1.0f));

    // Master Volume: Vial uses kSquareRoot scale with -80 dB offset: val = (dB + 80)^2, max 7399.44 (+6 dB)
    float master_vol = settings.value("volume", 0.7f);
    float db = (master_vol > 0.0001f) ? (20.0f * log10f(master_vol)) : -80.0f;
    float clamped_db = std::clamp(db, -80.0f, 6.0f);
    float vial_vol = std::clamp((clamped_db + 80.0f) * (clamped_db + 80.0f), 0.0f, 7399.4404f);
    setControl("volume", vial_vol);

    // Polyphony, Portamento, Legato, Pitch Bend, Velocity Track
    setControl("polyphony", (float)std::clamp((int)settings.value("polyphony", 8.0f), 1, 32));
    int portamento_type = (int)settings.value("portamento_type", 0.0f);
    float portamento = settings.value("portamento", -10.0f);
    if (portamento_type == 0) { // Off
      setControl("portamento_time", -10.0f);
      setControl("portamento_force", 0.0f);
    } else if (portamento_type == 1) { // Auto (legato only)
      setControl("portamento_time", std::clamp(portamento, -10.0f, 4.0f));
      setControl("portamento_force", 0.0f);
    } else { // Always glide
      setControl("portamento_time", std::clamp(portamento, -10.0f, 4.0f));
      setControl("portamento_force", 1.0f);
    }
    setControl("legato", settings.value("legato", 0.0f));
    setControl("pitch_bend_range", std::clamp((float)settings.value("pitch_bend_range", 2.0f), 0.0f, 48.0f));
    setControl("velocity_track", std::clamp((float)settings.value("velocity_track", 0.0f), -1.0f, 1.0f));

    // Modulation routings (validated before connecting!)
    clearModulations();

    float fil_env_depth = settings.value("fil_env_depth", 0.0f);
    if (std::abs(fil_env_depth) > 0.001f) {
      connectModulationSafe("env_2", "filter_1_cutoff", fil_env_depth / 64.0f);
    }

    if (settings.count("modulations") && settings["modulations"].is_array()) {
      for (const auto &m : settings["modulations"]) {
        std::string src = m.value("source", "");
        std::string dst = m.value("destination", "");
        float amount = m.value("amount", 0.0f);

        std::string vial_src = translateModSource(src);
        std::string vial_dst = translateModDest(dst);

        if (!vial_src.empty() && !vial_dst.empty()) {
          float scaled_amount = amount;
          if (vial_src == "env_1" && (vial_dst == "osc_1_level" || vial_dst == "osc_2_level") && amount < -0.5f) {
            scaled_amount = amount * 0.45f;
          } else if (vial_dst == "osc_1_distortion_amount") {
            scaled_amount = amount * 0.5f;
          }
          connectModulationSafe(vial_src, vial_dst, scaled_amount);
        }
      }
    }

    processModulationChanges();
    engine_->updateAllModulationSwitches();

    setPresetName(file.getFileNameWithoutExtension());
    active_file_ = file;
    return true;
  }

  bool loadSurgePreset(const juce::File &file, std::string &error) {
    if (!file.existsAsFile()) {
      error = "File does not exist: " + file.getFullPathName().toStdString();
      return false;
    }

    juce::MemoryBlock mb;
    if (!file.loadFileAsData(mb) || mb.getSize() < 100) {
      error = "Failed to read Surge FXP file";
      return false;
    }

    const char *raw = static_cast<const char *>(mb.getData());
    size_t len = mb.getSize();
    const char *xml_start = nullptr;
    for (size_t i = 0; i + 5 < len; ++i) {
      if (raw[i] == '<' && raw[i + 1] == '?' && raw[i + 2] == 'x' &&
          raw[i + 3] == 'm' && raw[i + 4] == 'l') {
        xml_start = raw + i;
        break;
      }
    }
    if (!xml_start) {
      error = "No XML payload found in Surge FXP";
      return false;
    }

    const char *xml_end = nullptr;
    const char *end_tag = "</patch>";
    size_t start_off = (size_t)(xml_start - raw);
    for (size_t i = start_off; i + 8 <= len; ++i) {
      if (memcmp(raw + i, end_tag, 8) == 0) {
        xml_end = raw + i + 8;
        break;
      }
    }
    if (!xml_end) {
      error = "Incomplete XML payload in Surge FXP";
      return false;
    }

    juce::String xml_str = juce::String::fromUTF8(xml_start, (int)(xml_end - xml_start));
    std::unique_ptr<juce::XmlElement> root(juce::XmlDocument::parse(xml_str));
    if (!root) {
      error = "XML parse error in Surge FXP";
      return false;
    }

    juce::XmlElement *params_el = root->getChildByName("parameters");
    if (!params_el) {
      error = "Missing <parameters> in Surge FXP";
      return false;
    }

    struct SurgeMod {
      int source;
      std::string target;
      float depth;
    };
    std::map<std::string, float> sp;
    std::map<std::string, bool> sp_temposync;
    std::map<std::string, bool> sp_deactivated;
    std::vector<SurgeMod> smods;

    for (auto *el : params_el->getChildIterator()) {
      std::string tag = el->getTagName().toStdString();
      if (el->hasAttribute("value")) {
        sp[tag] = (float)el->getDoubleAttribute("value", 0.0);
      }
      if (el->getIntAttribute("temposync", 0) != 0) {
        sp_temposync[tag] = true;
      }
      if (el->getIntAttribute("deactivated", 0) != 0) {
        sp_deactivated[tag] = true;
      }
      for (auto *mod : el->getChildWithTagNameIterator("modrouting")) {
        SurgeMod m;
        m.source = mod->getIntAttribute("source", 0);
        m.target = tag;
        m.depth = (float)mod->getDoubleAttribute("depth", 0.0);
        smods.push_back(m);
      }
    }

    auto getP = [&](const std::string &k, float def = 0.0f) -> float {
      auto it = sp.find(k);
      return (it != sp.end()) ? it->second : def;
    };
    auto isTempoSynced = [&](const std::string &k) -> bool {
      auto it = sp_temposync.find(k);
      return (it != sp_temposync.end()) && it->second;
    };
    auto isDeactivated = [&](const std::string &k) -> bool {
      auto it = sp_deactivated.find(k);
      return (it != sp_deactivated.end()) && it->second;
    };

    // In Single mode (scenemode==0), use scene_active; in Split/Dual/ChSplit mode, prefer Scene A
    // unless Scene A has no unmuted oscillators and Scene B does.
    int scenemode = (int)std::round(getP("scenemode", 0.0f));
    std::string sc = "a_";
    if (scenemode == 0) {
      sc = (getP("scene_active", 0.0f) > 0.5f) ? "b_" : "a_";
    } else {
      bool a_has_osc = false;
      for (int o = 1; o <= 3; ++o) {
        if (getP("a_mute_o" + std::to_string(o), (o == 1) ? 0.0f : 1.0f) < 0.5f &&
            getP("a_level_o" + std::to_string(o), (o == 1) ? 1.0f : 0.0f) > 0.001f)
          a_has_osc = true;
      }
      if (!a_has_osc) sc = "b_";
    }
    float scene_oct = getP(sc + "octave", 0.0f) * 12.0f;
    float scene_pitch = getP(sc + "pitch", 0.0f);

    juce::ScopedLock lock(getCriticalSection());
    loadInitPreset();

    // 3 Oscillators (a_osc1..3 -> osc_1..3), consuming any embedded Surge wavetable chunks after </patch>
    const uint8_t *wt_cursor = reinterpret_cast<const uint8_t *>(xml_end);
    size_t wt_remaining = (size_t)((raw + len) - xml_end);
    float noise_level = 0.0f;
    bool osc_active[3] = {false, false, false};
    bool osc_is_wt[3] = {false, false, false};
    int fm_mod_target_osc = -1;
    float fm_mod_ratio = 1.0f;
    float fm_mod_amount = 0.0f;
    int classic_sub_src_osc = -1;
    float classic_sub_mix = 0.0f;
    float osc_total_pitch[3] = {0.0f, 0.0f, 0.0f};

    int ws_type_pre = (int)std::round(getP(sc + "ws_type", 0.0f));
    bool ws_is_asymmetric = (ws_type_pre == 3 || ws_type_pre == 11 ||
                             ws_type_pre == 27 || ws_type_pre == 28);
    auto hasModTarget = [&](const std::string &tgt) -> bool {
      for (const auto &m : smods) {
        if (m.target == tgt && std::abs(m.depth) > 0.001f) return true;
      }
      return false;
    };

    for (int o = 1; o <= 3; ++o) {
      std::string okey = sc + "osc" + std::to_string(o);
      std::string vkey = "osc_" + std::to_string(o);
      bool muted = (getP(sc + "mute_o" + std::to_string(o), (o == 1) ? 0.0f : 1.0f) > 0.5f);
      float level = std::clamp(getP(sc + "level_o" + std::to_string(o), (o == 1) ? 1.0f : 0.0f), 0.0f, 1.0f);
      bool level_modulated = !muted && hasModTarget(sc + "level_o" + std::to_string(o));
      int otype = (int)std::round(getP(okey + "_type", 0.0f));

      bool loaded_wt = false;
      if ((otype == 2 || otype == 7) && wt_remaining >= 12) {
        size_t consumed = 0;
        float morph = std::clamp(getP(okey + "_param0", 0.0f), 0.0f, 1.0f);
        float vskew = (otype == 2) ? getP(okey + "_param1", 0.0f) : 0.0f;
        float wtsat = (otype == 2) ? getP(okey + "_param2", 0.0f) : 0.0f;
        if (loadSurgeWavetableIntoOsc(o - 1, wt_cursor, wt_remaining, consumed, morph, vskew, wtsat)) {
          wt_cursor += consumed;
          wt_remaining -= consumed;
          loaded_wt = true;
          osc_is_wt[o - 1] = true;
        }
      }

      if (!muted && (level > 0.001f || level_modulated) && otype == 3) {
        // S&H Noise oscillator -> route to sample noise
        noise_level = std::max(noise_level, std::pow(std::max(level, 0.25f), 1.5f) * 0.5f);
        setControl(vkey + "_on", 0.0f);
        continue;
      }

      if (!loaded_wt) {
        int helm_wave = 3; // Default Saw
        bool set_custom_pw = false;
        if (otype == 1 || otype == 5 || otype == 6) {
          helm_wave = 0; // Sine / FM3 / FM2
        } else if (otype == 0) {
          // Classic osc: param0 is shape (-1 = pulse/square, 0 = saw, +1 = sharp saw),
          // param1 is pulse width (0..1, 0.5 = 50% square).
          float shape = getP(okey + "_param0", 0.0f);
          float pw = std::clamp(getP(okey + "_param1", 0.5f), 0.05f, 0.95f);
          if (shape < -0.35f) {
            if (std::abs(pw - 0.5f) > 0.03f) {
              setOscillatorPulseWidth(o - 1, pw);
              set_custom_pw = true;
            } else {
              helm_wave = ws_is_asymmetric ? 11 : 2;
            }
          } else {
            helm_wave = 3;
          }
        } else if (otype == 9) {
          helm_wave = 1; // String -> Triangle
        }
        if (!set_custom_pw) {
          setOscillatorShape(o - 1, helm_wave);
        }
      }

      bool is_on = (!muted && (level > 0.001f || level_modulated));
      osc_active[o - 1] = is_on;
      setControl(vkey + "_on", is_on ? 1.0f : 0.0f);
      // Surge osc level is cubic (x^3), Vial osc_level is quadratic (x^2) -> x^1.5
      setControl(vkey + "_level", std::clamp(std::pow(level, 1.5f), 0.0f, 1.0f));

      float oct = getP(okey + "_octave", 0.0f) * 12.0f + scene_oct;
      float pitch = getP(okey + "_pitch", 0.0f) + scene_pitch;
      float total_st = oct + pitch;
      osc_total_pitch[o - 1] = total_st;

      // Classic osc param3 is Sub Mix (0..1); if heavily sub-dominant, remember for sub-osc or shift
      if (is_on && otype == 0) {
        float sub_mix = std::clamp(getP(okey + "_param3", 0.0f), 0.0f, 1.0f);
        if (sub_mix > 0.85f) {
          total_st -= 12.0f;
          osc_total_pitch[o - 1] = total_st;
        } else if (sub_mix > 0.25f && classic_sub_src_osc < 0) {
          classic_sub_src_osc = o - 1;
          classic_sub_mix = sub_mix;
        }
      }

      int semi = (int)std::round(total_st);
      float fine = total_st - (float)semi;
      setControl(vkey + "_transpose", std::clamp((float)semi, -48.0f, 48.0f));
      setControl(vkey + "_tune", std::clamp(fine, -1.0f, 1.0f));

      // Only oscillator types with Unison Detune/Voices in param5/param6:
      // 0=Classic, 1=Sine, 2=Wavetable, 3=S&H, 7=Window, 8=Modern, 11=Alias
      // (FM3=5, FM2=6, String=9, Twist=10 use param5/param6 for FM/physical params!)
      bool has_unison_p56 = (otype == 0 || otype == 1 || otype == 2 || otype == 3 ||
                             otype == 7 || otype == 8 || otype == 11);
      if (has_unison_p56) {
        int uni_voices = std::clamp((int)std::round(getP(okey + "_param6", 1.0f)), 1, 16);
        float uni_detune = std::clamp(getP(okey + "_param5", 0.1f) * 8.0f, 0.0f, 10.0f);
        setControl(vkey + "_unison_voices", (float)uni_voices);
        setControl(vkey + "_unison_detune", uni_detune);
      } else {
        setControl(vkey + "_unison_voices", 1.0f);
        setControl(vkey + "_unison_detune", 0.0f);
      }

      // FM3 (otype==5) / FM2 (otype==6): record M1 amount & ratio to wire silent modulator if possible
      if (is_on && (otype == 5 || otype == 6) && o == 1) {
        float m1_amt = std::abs(getP(okey + "_param0", 0.0f));
        float m1_rat = std::max(0.25f, getP(okey + "_param1", 1.0f));
        if (m1_amt > 0.01f) {
          fm_mod_target_osc = 0;
          fm_mod_amount = std::clamp(m1_amt * 0.45f, 0.0f, 0.45f);
          fm_mod_ratio = m1_rat;
        }
      }
    }

    // Wire FM modulator onto Osc 2 (silent carrier) when Osc 1 is FM2/FM3 and Osc 2 is unused
    if (fm_mod_target_osc == 0 && !osc_active[1]) {
      setOscillatorShape(1, 0); // Sine modulator
      setControl("osc_2_on", 1.0f);
      setControl("osc_2_level", 0.0f); // Silent direct output, feeds kFmOscillatorA pre-level
      float mod_st = osc_total_pitch[0] + 12.0f * std::log2(fm_mod_ratio);
      int semi = (int)std::round(mod_st);
      setControl("osc_2_transpose", std::clamp((float)semi, -48.0f, 48.0f));
      setControl("osc_2_tune", std::clamp(mod_st - (float)semi, -1.0f, 1.0f));
      setControl("osc_2_unison_voices", 1.0f);
      setControl("osc_1_distortion_type", 7.0f); // kFmOscillatorA (FM <- Osc 2)
      setControl("osc_1_distortion_amount", fm_mod_amount);
    }

    // Spawn Classic sub-oscillator on unused Osc 3 if present
    if (classic_sub_src_osc >= 0 && !osc_active[2]) {
      setOscillatorShape(2, 2); // Square sub
      setControl("osc_3_on", 1.0f);
      setControl("osc_3_level", std::clamp(classic_sub_mix * 0.8f, 0.0f, 0.85f));
      float sub_st = osc_total_pitch[classic_sub_src_osc] - 12.0f;
      int semi = (int)std::round(sub_st);
      setControl("osc_3_transpose", std::clamp((float)semi, -48.0f, 48.0f));
      setControl("osc_3_tune", std::clamp(sub_st - (float)semi, -1.0f, 1.0f));
      setControl("osc_3_unison_voices", 1.0f);
    }

    // Scene-level Oscillator FM (a_fm_switch: 1=O2->O1, 2=O3->O2->O1, 3=O2+O3->O1; a_fm_depth in dB)
    int fm_sw = (int)std::round(getP(sc + "fm_switch", 0.0f));
    float fm_db = getP(sc + "fm_depth", -60.0f);
    if (fm_sw >= 1 && fm_sw <= 3 && fm_db > -24.0f && osc_active[0] &&
        getControl("osc_1_distortion_type") < 0.5f) {
      float fm_lin = std::pow(10.0f, std::clamp(fm_db, -24.0f, 12.0f) / 20.0f);
      float fm_amt = std::clamp(fm_lin * 0.40f, 0.02f, 0.55f);
      if (!osc_active[1]) {
        setControl("osc_2_on", 1.0f);
        setControl("osc_2_level", 0.0f); // Silent FM modulator
      }
      setControl("osc_1_distortion_type", 7.0f); // kFmOscillatorA (FM <- Osc 2)
      setControl("osc_1_distortion_amount", fm_amt);
      if (fm_sw == 2) {
        if (!osc_active[2]) {
          setControl("osc_3_on", 1.0f);
          setControl("osc_3_level", 0.0f);
        }
        setControl("osc_2_distortion_type", 8.0f); // kFmOscillatorB (FM <- Osc 3)
        setControl("osc_2_distortion_amount", fm_amt);
      }
    }

    // Ring Modulators (ring12 / ring23): wire Vial kRmOscillatorA/B when direct oscs are muted
    bool ring12_on = (getP(sc + "mute_ring12", 1.0f) < 0.5f);
    float ring12_lvl = std::clamp(getP(sc + "level_ring12", 0.0f), 0.0f, 1.0f);
    if (ring12_on && ring12_lvl > 0.01f && !osc_active[0]) {
      setControl("osc_1_on", 1.0f);
      setControl("osc_1_level", std::clamp(std::pow(ring12_lvl, 1.5f), 0.0f, 1.0f));
      osc_active[0] = true;
      if (!osc_active[1]) {
        setControl("osc_2_on", 1.0f);
        setControl("osc_2_level", 0.0f); // Silent RM modulator
      }
      setControl("osc_1_distortion_type", 10.0f); // kRmOscillatorA (RM <- Osc 2)
      setControl("osc_1_distortion_amount", 1.0f);
    }
    bool ring23_on = (getP(sc + "mute_ring23", 1.0f) < 0.5f);
    float ring23_lvl = std::clamp(getP(sc + "level_ring23", 0.0f), 0.0f, 1.0f);
    if (ring23_on && ring23_lvl > 0.01f && !osc_active[1]) {
      setControl("osc_2_on", 1.0f);
      setControl("osc_2_level", std::clamp(std::pow(ring23_lvl, 1.5f), 0.0f, 1.0f));
      osc_active[1] = true;
      if (!osc_active[2]) {
        setControl("osc_3_on", 1.0f);
        setControl("osc_3_level", 0.0f); // Silent RM modulator
      }
      setControl("osc_2_distortion_type", 11.0f); // kRmOscillatorB (RM <- Osc 3)
      setControl("osc_2_distortion_amount", 1.0f);
    }

    // Scene Noise -> Vial Sample
    bool noise_muted = (getP(sc + "mute_noise", 1.0f) > 0.5f);
    bool noise_modulated = !noise_muted && hasModTarget(sc + "level_noise");
    if (!noise_muted) {
      float nl = std::clamp(getP(sc + "level_noise", 0.0f), 0.0f, 1.0f);
      noise_level = std::max(noise_level, std::pow(nl, 1.5f));
    }
    setControl("sample_on", (noise_level > 0.001f || noise_modulated) ? 1.0f : 0.0f);
    setControl("sample_level", noise_level);

    // Envelopes: Surge env1 = Amp EG -> Vial env_1; Surge env2 = Filter EG -> Vial env_2
    auto surgeEnvToVial = [](float log2_sec) -> float {
      if (log2_sec <= -7.99f) return 0.0f;
      float sec = std::pow(2.0f, std::clamp(log2_sec, -8.0f, 5.0f));
      return std::clamp(std::pow(sec, 0.25f), 0.0f, 2.37842f);
    };
    // Surge ADSR decay/release shapes: 0=linear, 1=quadratic (phase^2), 2=cubic (phase^3)
    auto surgeEnvShapeToPower = [](float shape) -> float {
      int s = (int)std::round(shape);
      if (s <= 0) return 0.0f;
      if (s == 1) return -2.5f;
      return -5.5f;
    };
    setControl("env_1_attack", surgeEnvToVial(getP(sc + "env1_attack", -8.0f)));
    setControl("env_1_decay", surgeEnvToVial(getP(sc + "env1_decay", 0.0f)));
    setControl("env_1_sustain", std::clamp(getP(sc + "env1_sustain", 1.0f), 0.0f, 1.0f));
    setControl("env_1_release", surgeEnvToVial(getP(sc + "env1_release", -2.0f)));
    setControl("env_1_decay_power", surgeEnvShapeToPower(getP(sc + "env1_decay_shape", 1.0f)));
    setControl("env_1_release_power", surgeEnvShapeToPower(getP(sc + "env1_release_shape", 1.0f)));

    setControl("env_2_attack", surgeEnvToVial(getP(sc + "env2_attack", -8.0f)));
    setControl("env_2_decay", surgeEnvToVial(getP(sc + "env2_decay", 0.0f)));
    setControl("env_2_sustain", std::clamp(getP(sc + "env2_sustain", 0.5f), 0.0f, 1.0f));
    setControl("env_2_release", surgeEnvToVial(getP(sc + "env2_release", -2.0f)));
    setControl("env_2_decay_power", surgeEnvShapeToPower(getP(sc + "env2_decay_shape", 1.0f)));
    setControl("env_2_release_power", surgeEnvShapeToPower(getP(sc + "env2_release_shape", 1.0f)));

    // Dual Filters (a_filter1 / a_filter2 -> filter_1 / filter_2)
    // Surge sst::filters::FilterType enum:
    //   0=Off, 1=LP12, 2=LP24, 3=LPMoog(24), 4=HP12, 5=HP24, 6=BP12, 7=Notch12,
    //   10=VintageLadder(LP24), 11=OBXd12LP, 12=OBXd24LP, 13=K35LP, 14=K35HP,
    //   15=DiodeLP, 16=CutoffWarpLP, 17=HP, 18=Notch, 19=BP,
    //   20=OBXdHP, 21=OBXdNotch, 22=OBXdBP, 23=BP24, 24=Notch24
    float ktrk_root = getP(sc + "ktrkroot", 60.0f);
    bool f2_is_offset = (getP(sc + "f2_cf_is_offset", 0.0f) > 0.5f);
    float f1_raw_cut = getP(sc + "filter1_cutoff", 0.0f);
    auto mapSurgeFilter = [&](int fidx) {
      std::string fk = sc + "filter" + std::to_string(fidx);
      std::string vk = "filter_" + std::to_string(fidx);
      int ftype = (int)std::round(getP(fk + "_type", 0.0f));
      if (ftype <= 0 || isDeactivated(fk + "_type")) {
        setControl(vk + "_on", 0.0f);
        return;
      }
      setControl(vk + "_on", 1.0f);
      float kt = std::clamp(getP(fk + "_keytrack", 0.0f), -1.0f, 1.0f);
      float raw_cut = getP(fk + "_cutoff", 0.0f);
      if (fidx == 2 && f2_is_offset) {
        raw_cut += f1_raw_cut;
      }
      // Surge cutoff = 69 + f_cut + kt*(note - ktrk_root); Vial kMidiTrackCenter = 60
      float cutoff = std::clamp(69.0f + raw_cut + kt * (60.0f - ktrk_root), 8.0f, 136.0f);
      float res = std::clamp(getP(fk + "_resonance", 0.0f), 0.0f, 0.92f);
      setControl(vk + "_cutoff", cutoff);
      setControl(vk + "_resonance", res);
      setControl(vk + "_keytrack", kt);
      setControl(vk + "_osc1_input", 1.0f);
      setControl(vk + "_osc2_input", 1.0f);
      setControl(vk + "_osc3_input", 1.0f);
      setControl(vk + "_sample_input", 1.0f);

      if (ftype == 8 || ftype == 25) {
        // Vial CombFilter style 0 (kComb): resonance [0..1] maps to feedback [-1..+1] with sqrt curve
        // (0.5 = zero feedback). Squaring res cancels the sqrt so feedback_ ~= +/-0.916 * res.
        float comb_res = (ftype == 8) ? (0.5f + 0.42f * res * res) : (0.5f - 0.42f * res * res);
        setControl(vk + "_model", 6.0f); // Vial Comb filter (kComb)
        setControl(vk + "_style", 0.0f); // Low High Comb (clean unity at res=0, bounded feedback)
        setControl(vk + "_resonance", std::clamp(comb_res, 0.05f, 0.95f));
        setControl(vk + "_blend", 0.0f);
      } else if (ftype == 3 || ftype == 10) {
        setControl(vk + "_model", 2.0f); // Ladder (Moog / Vintage Ladder)
        setControl(vk + "_blend", 0.0f);
        setControl(vk + "_style", 1.0f);
      } else if (ftype == 15) {
        setControl(vk + "_model", 4.0f); // Diode
        setControl(vk + "_blend", 0.0f);
        setControl(vk + "_style", 0.0f);
      } else {
        setControl(vk + "_model", 0.0f); // Analog
        bool is_hp = (ftype == 4 || ftype == 5 || ftype == 14 || ftype == 17 ||
                      ftype == 20 || ftype == 29);
        bool is_bp = (ftype == 6 || ftype == 19 || ftype == 22 || ftype == 23 ||
                      ftype == 31);
        bool is_notch = (ftype == 7 || ftype == 18 || ftype == 21 || ftype == 24 ||
                         ftype == 30);
        bool is_24 = (ftype == 2 || ftype == 5 || ftype == 12 || ftype == 23 ||
                      ftype == 24);
        if (is_hp) {
          setControl(vk + "_blend", 2.0f);
          setControl(vk + "_style", is_24 ? 1.0f : 0.0f);
        } else if (is_bp) {
          setControl(vk + "_blend", 1.0f);
          setControl(vk + "_style", is_24 ? 1.0f : 0.0f);
        } else if (is_notch) {
          setControl(vk + "_blend", 1.0f);
          setControl(vk + "_style", 2.0f); // Notch
        } else {
          setControl(vk + "_blend", 0.0f);
          setControl(vk + "_style", is_24 ? 1.0f : 0.0f);
        }
      }
    };
    mapSurgeFilter(1);
    mapSurgeFilter(2);

    // Self-oscillating / Comb filter fallback (e.g., Keys/Circus 2, Plucks/Simple Waveguide):
    // When all 3 oscillators are muted and a filter has self-oscillating resonance (>= 0.92) or
    // Comb type (8 / 25), synthesize the ringing filter pitch on Osc 1 as a Sine wave.
    if (!osc_active[0] && !osc_active[1] && !osc_active[2]) {
      int f1t = (int)std::round(getP(sc + "filter1_type", 0.0f));
      float f1r = getP(sc + "filter1_resonance", 0.0f);
      int f2t = (int)std::round(getP(sc + "filter2_type", 0.0f));
      float f2r = getP(sc + "filter2_resonance", 0.0f);
      bool has_noise_exciter = (noise_level > 0.001f || noise_modulated);
      bool f1_self = (f1t > 0 && (f1r >= 0.92f || (!has_noise_exciter && (f1t == 8 || f1t == 25))));
      bool f2_self = (f2t > 0 && (f2r >= 0.92f || (!has_noise_exciter && (f2t == 8 || f2t == 25))));
      if (f1_self || f2_self) {
        std::string fk = f1_self ? (sc + "filter1") : (sc + "filter2");
        // Surge filter cutoff=0 is A4 (MIDI 69); with keytrack=1, C4 (60) plays cutoff + 9 st
        float cut_rel = getP(fk + "_cutoff", 0.0f);
        float pitch_st = cut_rel + 9.0f + scene_pitch;
        int semi = (int)std::round(pitch_st);
        setOscillatorShape(0, 0); // Pure Sine (self-oscillating filter tone)
        setControl("osc_1_on", 1.0f);
        setControl("osc_1_level", 0.70f);
        setControl("osc_1_transpose", std::clamp((float)semi, -48.0f, 48.0f));
        setControl("osc_1_tune", std::clamp(pitch_st - (float)semi, -1.0f, 1.0f));
        setControl("osc_1_unison_voices", 1.0f);
        osc_active[0] = true;
        // Bypass the self-oscillating filter itself so HP/Comb doesn't attenuate the synthesized tone
        if (f1_self) setControl("filter_1_on", 0.0f);
        if (f2_self) setControl("filter_2_on", 0.0f);
      }
    }

    // Wire oscillator & sample destinations properly into Filter 1 / Filter 2
    // (Vial defaults osc_2_destination=1 and osc_3_destination=3, which bypassed Filter 1!)
    bool f1_on = (getControl("filter_1_on") > 0.5f);
    bool f2_on = (getControl("filter_2_on") > 0.5f);
    int fcfg = (int)std::round(getP(sc + "fb_config", 0.0f));
    float f_bal = getP(sc + "f_balance", 0.0f);
    // Surge filter_config: 0=serial1, 1=serial2, 2=serial3 (serial); 3=dual1, 4=dual2, 5=stereo, 6=ring, 7=wide (parallel)
    bool serial_filters = (fcfg == 0 || fcfg == 1 || fcfg == 2);
    float default_dest = 3.0f; // kEffects (bypass filters)
    if (f1_on && f2_on) {
      if (serial_filters) {
        default_dest = 0.0f; // kFilter1 -> Filter 2 via filter_2_filter_input
        setControl("filter_2_filter_input", 1.0f);
      } else {
        setControl("filter_2_filter_input", 0.0f);
        if (f_bal < -0.75f) default_dest = 0.0f;      // Heavily weighted to Filter 1
        else if (f_bal > 0.75f) default_dest = 1.0f;  // Heavily weighted to Filter 2
        else default_dest = 2.0f;                     // kDualFilters (parallel)
      }
    } else if (f1_on) {
      default_dest = 0.0f; // kFilter1
      setControl("filter_2_filter_input", 0.0f);
    } else if (f2_on) {
      default_dest = 1.0f; // kFilter2
      setControl("filter_2_filter_input", 0.0f);
    } else {
      setControl("filter_2_filter_input", 0.0f);
    }
    setControl("osc_1_destination", default_dest);
    setControl("osc_2_destination", default_dest);
    setControl("osc_3_destination", default_dest);
    setControl("sample_destination", default_dest);

    // LFOs 1-3 (a_lfo1..3 -> lfo_1..3)
    for (int l = 1; l <= 3; ++l) {
      std::string lk = sc + "lfo" + std::to_string(l);
      std::string vk = "lfo_" + std::to_string(l);
      setControl(vk + "_frequency", std::clamp(getP(lk + "_rate", 0.0f), -7.0f, 9.0f));
      setControl(vk + "_sync", 0.0f); // Seconds/Hz
      int trig = (int)std::round(getP(lk + "_trigmode", 1.0f));
      setControl(vk + "_sync_type", (trig == 0) ? 1.0f : 0.0f);
      int lshape = (int)std::round(getP(lk + "_shape", 0.0f));
      if (LineGenerator *lfo = getLfoSource(l - 1)) {
        if (lshape == 0) lfo->initSin();
        else if (lshape == 1) lfo->initTriangle();
        else if (lshape == 2) lfo->initSquare();
        else if (lshape == 3) lfo->initSawUp();
        else lfo->initTriangle();
      }
    }

    // FX Slots (fx1..fx8 -> Vial FX chain)
    // Surge slot layout:
    //   1,2 = Scene A inserts; 3,4 = Scene B inserts;
    //   5 = Send FX 1; 6 = Send FX 2; 7,8 = Global FX 1,2
    // Surge fx_bypass: 0=all, 1=no_sends, 2=scene_fx_only, 3=no_fx
    // Surge fx_disable: bitmask (bit = slot - 1)
    int fx_bypass_mode = (int)std::round(getP("fx_bypass", 0.0f));
    int fx_disable_mask = (int)std::round(getP("fx_disable", 0.0f));
    float extra_fx_gain_db = 0.0f;
    float best_delay_wet = 0.0f;
    float best_reverb_wet = 0.0f;

    auto ampToLin = [](float x) -> float {
      float c = std::clamp(x, 0.0f, 2.0f);
      return c * c * c;
    };
    // Convert parallel send wet gain (wet/dry ratio) to Vial equal-power dry_wet [0..1]
    auto sendGainToWet = [](float wet_ratio) -> float {
      if (wet_ratio <= 0.001f) return 0.0f;
      return std::clamp((2.0f / 3.14159265f) * std::atan(wet_ratio), 0.0f, 0.75f);
    };

    if (fx_bypass_mode < 3) {
      for (int slot = 1; slot <= 8; ++slot) {
        if (fx_disable_mask & (1 << (slot - 1)))
          continue;

        bool is_scene_a_ins = (slot == 1 || slot == 2);
        bool is_scene_b_ins = (slot == 3 || slot == 4);
        bool is_send = (slot == 5 || slot == 6);
        bool is_global = (slot == 7 || slot == 8);

        if (sc == "a_" && is_scene_b_ins) continue;
        if (sc == "b_" && is_scene_a_ins) continue;
        if (is_send && fx_bypass_mode != 0) continue;
        if (is_global && fx_bypass_mode > 1) continue;

        float bus_scale = 1.0f;
        if (is_send) {
          int sidx = (slot == 5) ? 1 : 2;
          float send_lvl = getP(sc + "send_fx_" + std::to_string(sidx), 0.0f);
          float ret_lvl = getP("volume_FX" + std::to_string(sidx), 1.0f);
          bus_scale = ampToLin(send_lvl) * ampToLin(ret_lvl);
          if (bus_scale < 0.01f)
            continue;
        }

        std::string fxk = "fx" + std::to_string(slot);
        int fx_type = (int)std::round(getP(fxk + "_type", 0.0f));
        if (fx_type <= 0)
          continue;

        auto mapWet = [&](float raw_mix) -> float {
          float m = std::clamp(raw_mix, 0.0f, 1.0f);
          return is_send ? sendGainToWet(bus_scale * m) : std::clamp(m, 0.0f, 0.85f);
        };

        if (fx_type == 1) { // Delay: p0=timeL, p1=timeR, p2=feedback, p10=mix
          float wet = mapWet(getP(fxk + "_p10", 0.25f));
          if (wet > 0.01f && wet >= best_delay_wet) {
            best_delay_wet = wet;
            setControl("delay_on", 1.0f);
            setControl("delay_dry_wet", wet);
            setControl("delay_feedback", std::clamp(getP(fxk + "_p2", 0.0f), -0.85f, 0.85f));

            float tL = getP(fxk + "_p0", -2.0f);
            bool syncL = isTempoSynced(fxk + "_p0");
            bool r_linked = isDeactivated(fxk + "_p1");
            float tR = r_linked ? tL : getP(fxk + "_p1", tL);
            bool syncR = r_linked ? syncL : isTempoSynced(fxk + "_p1");

            auto setDelayTime = [&](const std::string &prefix, float t_log2, bool synced) {
              if (synced && std::abs(t_log2 - std::round(t_log2)) < 0.08f) {
                setControl(prefix + "_sync", 1.0f);
                setControl(prefix + "_tempo", std::clamp(8.0f - std::round(t_log2), 4.0f, 12.0f));
              } else {
                // Seconds mode: Vial frequency = log2(Hz) = -log2(seconds)
                // If tempo-synced non-integer beat at 120 BPM (1 beat = 0.5s): -t_log2 + 1.0
                float freq_log2 = synced ? (-t_log2 + 1.0f) : (-t_log2);
                setControl(prefix + "_sync", 0.0f);
                setControl(prefix + "_frequency", std::clamp(freq_log2, -2.0f, 9.0f));
              }
            };
            setDelayTime("delay", tL, syncL);
            setDelayTime("delay_aux", tR, syncR);
            setControl("delay_style", (std::abs(tL - tR) > 0.05f) ? 1.0f : 0.0f);
          }
        } else if (fx_type == 2 || fx_type == 11) { // Reverb 1 (p9=mix, p3=decay) / Reverb 2 (p9=mix, p2=decay)
          float wet = mapWet(getP(fxk + "_p9", 0.25f));
          if (wet > 0.01f && wet >= best_reverb_wet) {
            best_reverb_wet = wet;
            setControl("reverb_on", 1.0f);
            setControl("reverb_dry_wet", wet);
            float dec_log2 = getP(fxk + (fx_type == 2 ? "_p3" : "_p2"), 0.5f);
            float dec_sec = std::clamp(std::pow(2.0f, std::clamp(dec_log2, -3.0f, 4.0f)), 0.1f, 8.0f);
            setControl("reverb_decay_time", dec_sec);
          }
        } else if (fx_type == 3) { // Phaser: p1=fb, p3=rate, p4=depth, p6=mix
          float wet = mapWet(getP(fxk + "_p6", 0.4f));
          if (wet > 0.01f) {
            setControl("phaser_on", 1.0f);
            setControl("phaser_dry_wet", wet);
            setControl("phaser_feedback", std::clamp(std::abs(getP(fxk + "_p1", 0.3f)), 0.0f, 0.85f));
          }
        } else if (fx_type == 4) { // Rotary Speaker -> Vial Chorus (matched to Surge ~1.6ms*doppler swing)
          float wet = is_send ? sendGainToWet(bus_scale) : 0.45f;
          if (wet > 0.01f) {
            float doppler = std::clamp(getP(fxk + "_p1", 0.35f), 0.0f, 1.0f);
            setControl("chorus_on", 1.0f);
            setControl("chorus_sync", 0.0f);
            setControl("chorus_frequency", std::clamp(getP(fxk + "_p0", 1.0f), -6.0f, 3.0f));
            // Vial kMaxChorusModulation = 30ms (half-amp 15ms); Surge Rotary half-amp ~= 1.62ms * doppler
            setControl("chorus_mod_depth", std::clamp(doppler * 0.11f, 0.01f, 0.15f));
            setControl("chorus_delay_1", -10.0f);
            setControl("chorus_delay_2", -9.2f);
            setControl("chorus_dry_wet", wet);
            setControl("chorus_voices", 1.0f);
          }
        } else if (fx_type == 5) { // Distortion: p4=drive(dB), p10=post_gain(dB), p11=model
          float drive_db = getP(fxk + "_p4", 0.0f);
          float post_db = getP(fxk + "_p10", 0.0f);
          if (!is_send) {
            extra_fx_gain_db += std::clamp(post_db, -18.0f, 6.0f);
          }
          if (drive_db > 0.5f) {
            setControl("distortion_on", 1.0f);
            setControl("distortion_type", 0.0f); // Soft Clip
            setControl("distortion_drive", std::clamp(drive_db, 0.0f, 18.0f));
            setControl("distortion_mix", is_send ? sendGainToWet(bus_scale) : 0.85f);
          }
        } else if (fx_type == 6) { // 3-Band Parametric EQ: p0/p3/p6=gains(dB), p1/p4/p7=freqs(st vs A4=69), p9=eq3_gain(dB)
          if (!is_send) {
            float g1 = isDeactivated(fxk + "_p0") ? 0.0f : std::clamp(getP(fxk + "_p0", 0.0f), -15.0f, 15.0f);
            float g2 = isDeactivated(fxk + "_p3") ? 0.0f : std::clamp(getP(fxk + "_p3", 0.0f), -15.0f, 15.0f);
            float g3 = isDeactivated(fxk + "_p6") ? 0.0f : std::clamp(getP(fxk + "_p6", 0.0f), -15.0f, 15.0f);
            if (std::abs(g1) > 0.25f || std::abs(g2) > 0.25f || std::abs(g3) > 0.25f) {
              setControl("eq_on", 1.0f);
              setControl("eq_low_mode", 0.0f);  // Low shelf
              setControl("eq_band_mode", 0.0f); // Peak bell
              setControl("eq_high_mode", 0.0f); // High shelf
              setControl("eq_low_cutoff", std::clamp(69.0f + getP(fxk + "_p1", -24.0f), 8.0f, 136.0f));
              setControl("eq_band_cutoff", std::clamp(69.0f + getP(fxk + "_p4", 0.0f), 8.0f, 136.0f));
              setControl("eq_high_cutoff", std::clamp(69.0f + getP(fxk + "_p7", 36.0f), 8.0f, 136.0f));
              // Surge bands 1 & 3 are narrow peak bells; scale by 0.7 for Vial's wider shelves
              setControl("eq_low_gain", std::clamp(g1 * 0.7f, -12.0f, 9.0f));
              setControl("eq_band_gain", std::clamp(g2, -12.0f, 12.0f));
              setControl("eq_high_gain", std::clamp(g3 * 0.7f, -12.0f, 9.0f));
            }
            extra_fx_gain_db += std::clamp(getP(fxk + "_p9", 0.0f), -18.0f, 6.0f);
          }
        } else if (fx_type == 8) { // Conditioner: p6=cond_gain (dB)
          if (!is_send) {
            extra_fx_gain_db += std::clamp(getP(fxk + "_p6", 0.0f), -24.0f, 12.0f);
          }
        } else if (fx_type == 9) { // Chorus: p1=rate, p2=depth, p3=fb, p6=mix
          float wet = mapWet(getP(fxk + "_p6", 0.35f));
          if (wet > 0.01f) {
            setControl("chorus_on", 1.0f);
            setControl("chorus_dry_wet", wet);
            setControl("chorus_feedback", std::clamp(std::abs(getP(fxk + "_p3", 0.2f)), 0.0f, 0.8f));
          }
        } else if (fx_type == 12) { // Flanger: p2=rate, p3=depth, p7=fb, p10=mix
          float wet = mapWet(getP(fxk + "_p10", 0.35f));
          if (wet > 0.01f) {
            setControl("flanger_on", 1.0f);
            setControl("flanger_dry_wet", wet);
            setControl("flanger_feedback", std::clamp(std::abs(getP(fxk + "_p7", 0.3f)), 0.0f, 0.8f));
          }
        }
      }
    }

    // Surge per-voice Waveshaper (a_ws_type / a_ws_drive) -> Vial Distortion (if not already set by FX slot)
    int ws_type = (int)std::round(getP(sc + "ws_type", 0.0f));
    if (ws_type > 0 && getControl("distortion_on") < 0.5f) {
      float ws_drive = getP(sc + "ws_drive", 0.0f);
      // Map Surge waveshaper families to Vial Distortion::Type:
      // 0=SoftClip (Soft, Asymmetric, OJD, Tube), 1=HardClip (Hard, Fuzz, Clip),
      // 3=SinFold (Sine, Fold, Chebyshev, Wavefolders), 4=BitCrush (Digital, Bitcrusher)
      float dist_type = 0.0f;
      if (ws_type == 2 || ws_type == 7 || ws_type == 8 ||
          ws_type == 10 || ws_type == 11 || ws_type == 14 ||
          (ws_type >= 25 && ws_type <= 32)) {
        dist_type = 1.0f; // HardClip
      } else if (ws_type == 4 || ws_type == 15 ||
                 (ws_type >= 18 && ws_type <= 24) ||
                 (ws_type >= 33 && ws_type <= 38)) {
        dist_type = 3.0f; // SinFold
      } else if (ws_type == 5 || ws_type >= 39) {
        dist_type = 4.0f; // BitCrush
      }
      // Scale drive per Vial distortion mode (BitCrush maps -30..+30 to 0..100% crush!)
      float vial_drive = 0.0f;
      if (dist_type == 4.0f) {
        vial_drive = std::clamp(ws_drive - 10.0f, -24.0f, 4.0f);
      } else if (dist_type == 3.0f) {
        vial_drive = std::clamp(ws_drive + 4.0f, -6.0f, 18.0f);
      } else {
        vial_drive = std::clamp(ws_drive + 12.0f, 0.0f, 24.0f);
      }
      setControl("distortion_on", 1.0f);
      setControl("distortion_type", dist_type);
      setControl("distortion_drive", vial_drive);
      setControl("distortion_mix", (dist_type == 4.0f) ? 0.65f : 0.90f);
      // In Surge the waveshaper sits before Filter 2; enable Vial's post-distortion LP filter
      // when a lowpass filter is active so upper distortion buzz rolls off like Surge.
      bool f2_is_lp = f2_on && (getControl("filter_2_blend") < 0.5f);
      bool f1_is_lp = f1_on && (getControl("filter_1_blend") < 0.5f);
      if (f2_is_lp || f1_is_lp) {
        float post_cut = f2_is_lp
                             ? std::clamp(getControl("filter_2_cutoff") + 24.0f, 70.0f, 118.0f)
                             : std::clamp(getControl("filter_1_cutoff") + 34.0f, 84.0f, 122.0f);
        setControl("distortion_filter_order", 2.0f); // Post
        setControl("distortion_filter_blend", 0.0f); // LP
        setControl("distortion_filter_cutoff", post_cut);
        setControl("distortion_filter_resonance", 0.12f);
      }
      // Compensate for distortion makeup gain so overall volume stays matched
      if (dist_type != 4.0f) {
        extra_fx_gain_db -= std::clamp((vial_drive - 2.0f) * 0.65f, 0.0f, 10.0f);
      }
    }

    // Velocity sensitivity: Surge vca_velsense (dB at vel=0, typically -24..0 dB) -> Vial velocity_track [0..1]
    float vca_velsense = getP(sc + "vca_velsense", 0.0f);
    setControl("velocity_track", std::clamp(-vca_velsense / 18.0f, 0.0f, 1.0f));

    // Master Volume, Polyphony, Portamento, Legato
    // Surge a_volume is cubic (amp_to_linear = x^3 -> 60*log10(x) dB); a_vca_level & volume are dB
    // Compensate for Surge output_gain (0.5) vs Vial output_gain (0.8), Vial parallel dual-filter
    // summing (+3.5 dB when both filters run in parallel), and cap at 0 dB to prevent int16 clipping.
    if (default_dest == 2.0f) {
      extra_fx_gain_db -= 3.5f;
    }
    float scene_vol = std::clamp(getP(sc + "volume", 0.85f), 0.05f, 1.5f);
    float vca_db = std::clamp(getP(sc + "vca_level", 0.0f), -36.0f, 9.0f);
    float global_db = std::clamp(getP("volume", 0.0f), -48.0f, 6.0f);
    float total_db = std::clamp(global_db + 60.0f * log10f(scene_vol) + vca_db + extra_fx_gain_db - 7.5f,
                                -80.0f, 0.0f);
    float vial_vol = std::clamp((total_db + 80.0f) * (total_db + 80.0f), 0.0f, 7399.4404f);
    setControl("volume", vial_vol);

    int polymode = (int)std::round(getP(sc + "polymode", 0.0f));
    int polylimit = std::clamp((int)std::round(getP("polylimit", 8.0f)), 1, 32);
    if (polymode == 1 || polymode == 2 || polymode == 4) {
      setControl("polyphony", 1.0f);
      setControl("legato", (polymode == 2 || polymode == 4) ? 1.0f : 0.0f);
    } else {
      setControl("polyphony", (float)polylimit);
      setControl("legato", 0.0f);
    }

    float porta = getP(sc + "portamento", -8.0f);
    if (porta <= -7.95f) {
      setControl("portamento_time", -10.0f);
      setControl("portamento_force", 0.0f);
    } else {
      setControl("portamento_time", std::clamp(porta, -10.0f, 4.0f));
      setControl("portamento_force", (polymode == 1) ? 1.0f : 0.0f);
    }

    // Modulations: Filter Env Depth + XML <modrouting> entries
    clearModulations();
    float f1_envmod = getP(sc + "filter1_envmod", 0.0f);
    float f2_envmod = getP(sc + "filter2_envmod", 0.0f);
    // When velocity (source 1) modulates filter1_envmod/filter2_envmod, fold 75% into env_2 depth
    // so notes get the intended punchy filter-envelope attack instead of a static cutoff offset.
    for (const auto &m : smods) {
      if (m.source == 1 && m.target == sc + "filter1_envmod") f1_envmod += 0.75f * m.depth;
      if (m.source == 1 && m.target == sc + "filter2_envmod") f2_envmod += 0.75f * m.depth;
    }
    if (std::abs(f1_envmod) > 0.1f) {
      connectModulationSafe("env_2", "filter_1_cutoff", std::clamp(f1_envmod / 128.0f, -1.0f, 1.0f));
    }
    if (std::abs(f2_envmod) > 0.1f) {
      connectModulationSafe("env_2", "filter_2_cutoff", std::clamp(f2_envmod / 128.0f, -1.0f, 1.0f));
    }

    for (const auto &m : smods) {
      std::string vsrc = translateSurgeModSource(m.source);
      std::string vdst = translateSurgeModDest(sc, m.target);
      if (vdst.empty()) {
        if (m.target == sc + "osc1_param0" && osc_is_wt[0]) vdst = "osc_1_wave_frame";
        else if (m.target == sc + "osc2_param0" && osc_is_wt[1]) vdst = "osc_2_wave_frame";
        else if (m.target == sc + "osc3_param0" && osc_is_wt[2]) vdst = "osc_3_wave_frame";
      }
      if (!vsrc.empty() && !vdst.empty() && std::abs(m.depth) > 0.001f) {
        float amt = m.depth;
        if (vdst == "filter_1_cutoff" || vdst == "filter_2_cutoff") {
          bool is_envmod_tgt = (m.target == sc + "filter1_envmod" || m.target == sc + "filter2_envmod");
          float scale = is_envmod_tgt ? (m.source == 1 ? 0.15f : 0.65f) : 1.0f;
          amt = std::clamp((m.depth * scale) / 128.0f, -1.0f, 1.0f);
        } else if (vdst == "distortion_drive") {
          amt = std::clamp(m.depth / 60.0f, -1.0f, 1.0f);
        } else {
          amt = std::clamp(m.depth, -1.0f, 1.0f);
        }
        connectModulationSafe(vsrc, vdst, amt);
      }
    }

    processModulationChanges();
    engine_->updateAllModulationSwitches();

    setPresetName(file.getFileNameWithoutExtension());
    active_file_ = file;
    return true;
  }

private:
  static std::string translateModSource(const std::string &helm_src) {
    if (helm_src == "fil_envelope") return "env_2";
    if (helm_src == "amp_envelope") return "env_1";
    if (helm_src == "mod_envelope") return "env_3";
    if (helm_src == "poly_lfo")     return "lfo_1";
    if (helm_src == "mono_lfo_1")   return "lfo_2";
    if (helm_src == "mono_lfo_2")   return "lfo_3";
    if (helm_src == "mod_wheel")    return "mod_wheel";
    if (helm_src == "pitch_wheel")  return "pitch_wheel";
    if (helm_src == "aftertouch")   return "aftertouch";
    if (helm_src == "velocity")     return "velocity";
    return "";
  }

  static std::string translateModDest(const std::string &helm_dst) {
    if (helm_dst == "cutoff")           return "filter_1_cutoff";
    if (helm_dst == "resonance")        return "filter_1_resonance";
    if (helm_dst == "volume")           return "volume";
    if (helm_dst == "osc_1_volume")     return "osc_1_level";
    if (helm_dst == "osc_2_volume")     return "osc_2_level";
    if (helm_dst == "sub_volume")       return "osc_3_level";
    if (helm_dst == "cross_modulation") return "osc_1_distortion_amount";
    if (helm_dst == "delay_dry_wet")    return "delay_dry_wet";
    if (helm_dst == "reverb_dry_wet")   return "reverb_dry_wet";
    if (helm_dst == "distortion_drive") return "distortion_drive";
    return "";
  }

  static std::string translateSurgeModSource(int ms) {
    switch (ms) {
      case 1: return "velocity";
      case 2: return "note";
      case 3:
      case 4: return "aftertouch";
      case 5: return "pitch_wheel";
      case 6: return "mod_wheel";
      case 7: return "macro_control_1";
      case 8: return "macro_control_2";
      case 9: return "macro_control_3";
      case 10: return "macro_control_4";
      case 15: return "env_1";
      case 16: return "env_2";
      case 17: return "lfo_1";
      case 18: return "lfo_2";
      case 19: return "lfo_3";
      default: return "";
    }
  }

  static std::string translateSurgeModDest(const std::string &sc, const std::string &target) {
    if (target == sc + "filter1_cutoff")    return "filter_1_cutoff";
    if (target == sc + "filter1_envmod")    return "filter_1_cutoff";
    if (target == sc + "filter1_resonance") return "filter_1_resonance";
    if (target == sc + "filter2_cutoff")    return "filter_2_cutoff";
    if (target == sc + "filter2_envmod")    return "filter_2_cutoff";
    if (target == sc + "filter2_resonance") return "filter_2_resonance";
    if (target == sc + "ws_drive")          return "distortion_drive";
    if (target == sc + "volume")            return "volume";
    if (target == sc + "level_o1")          return "osc_1_level";
    if (target == sc + "level_o2")          return "osc_2_level";
    if (target == sc + "level_o3")          return "osc_3_level";
    if (target == sc + "level_noise")       return "sample_level";
    if (target == sc + "osc1_pitch")        return "osc_1_tune";
    if (target == sc + "osc2_pitch")        return "osc_2_tune";
    if (target == sc + "osc3_pitch")        return "osc_3_tune";
    return "";
  }

  double current_time_seconds_;
  int silent_blocks_;
};

/* =====================================================================
 * Instance structure
 * ===================================================================== */
typedef struct vial_instance_t {
  char module_dir[256];
  char error_msg[256];

  VialMoveInstance *synth;
  VialMoveInstance *synth_aux; /* Secondary voice engine running on Core 2 */

  int current_preset;
  int preset_count;
  int octave_transpose;
  float output_gain;
  float bpm;
  char preset_name[64];

  /* Preset list (sorted by category then name) */
  struct patch_entry {
    juce::File file;
    std::string category;
    std::string name;
  };
  std::vector<patch_entry> patches;

  /* Patch Categories (e.g., Vial-ESW - Origins, Vial-GM Feb-25-Bass, Helm-Bass) */
  struct category_entry {
    char name[64];
    int first_idx;
  };
  std::vector<category_entry> categories;

  /* Thread-safe MIDI queues (engine 0 on Core 3, engine 1 on Core 2) */
  juce::CriticalSection midi_lock;
  juce::MidiBuffer midi_queue;
  juce::MidiBuffer midi_queue_aux;
  int8_t note_owner[128];
  int held_count[2];

  /* CPU optimization settings (Move defaults: 1x oversampling, 4 voices, 3 unison, multi-core on) */
  int oversampling;
  int max_polyphony;
  int max_unison;
  bool fx_bypass;
  bool multi_core;
  float saved_fx_on[7];

  /* Pre-allocated audio render buffers (avoids per-block heap allocation) */
  juce::AudioSampleBuffer float_buffer;
  juce::AudioSampleBuffer float_buffer_aux;
  juce::MidiBuffer local_midi_aux;

  /* Persistent Core 2 worker thread for synth_aux (SCHED_OTHER, explicit sched) */
  pthread_t worker_thread;
  bool worker_started;
  pthread_mutex_t worker_mutex;
  pthread_cond_t worker_cond;
  pthread_cond_t worker_done_cond;
  bool worker_has_work;
  bool worker_exit;
  int worker_frames;

  /* Auto BPM Sync */
  bool sync_bpm;
  double last_clock_time;
  int clock_count;
  double clock_time_sum;

  /* Custom Wavetable & LFO shape choices (0 = Preset) */
  int osc_wavetable[3];
  int lfo_shape[2];

  /* 8-Slot Modulation Matrix */
  struct mod_slot_t {
    bool enabled;
    int source_idx;
    int dest_idx;
    float amount;
    std::string active_src;
    std::string active_dst;
  } mod_slots[kNumModSlots];

  /* Pre-built JSON strings */
  char *ui_hierarchy_json;
  char *chain_params_json;
  char *presets_index_json;

  vial_instance_t()
      : float_buffer(2, MOVE_FRAMES_PER_BLOCK),
        float_buffer_aux(2, MOVE_FRAMES_PER_BLOCK) {
    memset(module_dir, 0, sizeof(module_dir));
    memset(error_msg, 0, sizeof(error_msg));
    synth = nullptr;
    synth_aux = nullptr;
    current_preset = 0;
    preset_count = 0;
    octave_transpose = 0;
    output_gain = 0.8f;
    bpm = 120.0f;
    memset(preset_name, 0, sizeof(preset_name));
    memset(note_owner, -1, sizeof(note_owner));
    held_count[0] = 0;
    held_count[1] = 0;
    oversampling = 0;   /* 1x (Draft) */
    max_polyphony = 4;  /* Cap polyphony (split across 2 cores when multi_core=true) */
    max_unison = 3;     /* Cap unison voices per osc */
    fx_bypass = false;
    multi_core = false; /* Default off: 1 core is faster up to 4 voices due to futex wake overhead; turn On for 6-16 voices */
    memset(saved_fx_on, 0, sizeof(saved_fx_on));
    worker_started = false;
    pthread_mutex_init(&worker_mutex, nullptr);
    pthread_cond_init(&worker_cond, nullptr);
    pthread_cond_init(&worker_done_cond, nullptr);
    worker_has_work = false;
    worker_exit = false;
    worker_frames = MOVE_FRAMES_PER_BLOCK;
    sync_bpm = true;
    last_clock_time = 0.0;
    clock_count = 0;
    clock_time_sum = 0.0;
    osc_wavetable[0] = osc_wavetable[1] = osc_wavetable[2] = 0;
    lfo_shape[0] = lfo_shape[1] = 0;
    for (int i = 0; i < kNumModSlots; ++i) {
      mod_slots[i].enabled = false;
      mod_slots[i].source_idx = 0;
      mod_slots[i].dest_idx = 0;
      mod_slots[i].amount = 0.0f;
    }
    ui_hierarchy_json = nullptr;
    chain_params_json = nullptr;
    presets_index_json = nullptr;
  }

  ~vial_instance_t() {
    pthread_cond_destroy(&worker_done_cond);
    pthread_cond_destroy(&worker_cond);
    pthread_mutex_destroy(&worker_mutex);
  }
} vial_instance_t;

static void *aux_worker_main(void *arg) {
  vial_instance_t *inst = (vial_instance_t *)arg;
#ifdef __linux__
  pthread_setname_np(pthread_self(), "vial-dsp-1");
  /* Pin to Core 2 (Move SPI Audio Main is on Core 3) */
  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);
  CPU_SET(2, &cpuset);
  pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#endif

  pthread_mutex_lock(&inst->worker_mutex);
  while (!inst->worker_exit) {
    while (!inst->worker_has_work && !inst->worker_exit) {
      pthread_cond_wait(&inst->worker_cond, &inst->worker_mutex);
    }
    if (inst->worker_exit)
      break;

    int frames = inst->worker_frames;
    pthread_mutex_unlock(&inst->worker_mutex);

    if (inst->synth_aux) {
      if (inst->float_buffer_aux.getNumSamples() < frames) {
        inst->float_buffer_aux.setSize(2, frames, false, false, true);
      }
      inst->float_buffer_aux.clear();
      inst->synth_aux->process(&inst->float_buffer_aux, inst->local_midi_aux, frames);
    }

    pthread_mutex_lock(&inst->worker_mutex);
    inst->worker_has_work = false;
    pthread_cond_signal(&inst->worker_done_cond);
  }
  pthread_mutex_unlock(&inst->worker_mutex);
  return nullptr;
}

static void start_aux_worker(vial_instance_t *inst) {
  if (inst->worker_started)
    return;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  /* Explicitly use SCHED_OTHER so we never inherit SPI's SCHED_FIFO 90 */
  pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
  pthread_attr_setschedpolicy(&attr, SCHED_OTHER);
  if (pthread_create(&inst->worker_thread, &attr, aux_worker_main, inst) == 0) {
    inst->worker_started = true;
    plugin_log("Started Core 2 worker thread (vial-dsp-1, SCHED_OTHER)");
  } else {
    plugin_log("Warning: failed to create Core 2 worker thread; falling back to single-core");
    inst->multi_core = false;
  }
  pthread_attr_destroy(&attr);
}

static void stop_aux_worker(vial_instance_t *inst) {
  if (!inst->worker_started)
    return;
  pthread_mutex_lock(&inst->worker_mutex);
  inst->worker_exit = true;
  pthread_cond_signal(&inst->worker_cond);
  pthread_mutex_unlock(&inst->worker_mutex);
  pthread_join(inst->worker_thread, nullptr);
  inst->worker_started = false;
}

/* =====================================================================
 * CPU-saver limits applied after preset load or setting change
 * ===================================================================== */
static const char *kFxOnKeys[7] = {
    "reverb_on", "delay_on", "chorus_on", "flanger_on",
    "phaser_on", "distortion_on", "compressor_on"
};

static void snapshot_fx_state(vial_instance_t *inst) {
  if (!inst || !inst->synth)
    return;
  for (int i = 0; i < 7; ++i) {
    inst->saved_fx_on[i] = inst->synth->getControl(kFxOnKeys[i], 0.0f);
  }
}

static void set_control_both(vial_instance_t *inst, const std::string &key, float val) {
  if (inst->synth)
    inst->synth->setControl(key, val);
  if (inst->synth_aux)
    inst->synth_aux->setControl(key, val);
}

static void apply_fx_bypass(vial_instance_t *inst) {
  if (!inst || !inst->synth)
    return;
  for (int i = 0; i < 7; ++i) {
    set_control_both(inst, kFxOnKeys[i], inst->fx_bypass ? 0.0f : inst->saved_fx_on[i]);
  }
}

static void apply_cpu_limits(vial_instance_t *inst) {
  if (!inst || !inst->synth)
    return;

  inst->synth->applyOversampling(inst->oversampling);
  if (inst->synth_aux)
    inst->synth_aux->applyOversampling(inst->oversampling);

  /* Disable per-unison-pair spectral IFFTs (massive CPU win on spectral-morph pads) */
  set_control_both(inst, "osc_1_spectral_unison", 0.0f);
  set_control_both(inst, "osc_2_spectral_unison", 0.0f);
  set_control_both(inst, "osc_3_spectral_unison", 0.0f);

  float cur_poly = inst->synth->getControl("polyphony", (float)inst->max_polyphony);
  int target_poly = std::min((int)std::round(cur_poly), inst->max_polyphony);
  if (target_poly < 1) target_poly = 1;
  if (inst->multi_core && inst->synth_aux && target_poly > 2) {
    int p0 = (target_poly + 1) / 2;
    int p1 = target_poly - p0;
    inst->synth->setControl("polyphony", (float)p0);
    inst->synth_aux->setControl("polyphony", (float)p1);
  } else {
    inst->synth->setControl("polyphony", (float)target_poly);
    if (inst->synth_aux)
      inst->synth_aux->setControl("polyphony", (float)target_poly);
  }

  const char *unison_keys[3] = {
      "osc_1_unison_voices", "osc_2_unison_voices", "osc_3_unison_voices"};
  for (int i = 0; i < 3; ++i) {
    float cur_u = inst->synth->getControl(unison_keys[i], 1.0f);
    if (cur_u > (float)inst->max_unison) {
      set_control_both(inst, unison_keys[i], (float)inst->max_unison);
    }
  }

  /* Cap Chorus to 2 stereo voice pairs (4 voices instead of 8) to save ~50% Chorus CPU */
  if (inst->synth->getControl("chorus_voices", 2.0f) > 2.0f) {
    set_control_both(inst, "chorus_voices", 2.0f);
  }

  if (inst->fx_bypass) {
    apply_fx_bypass(inst);
  }
}

/* =====================================================================
 * Category formatting helper (Helm-Bass, Helm-Keys, Vial-XXX)
 * ===================================================================== */
static std::string format_category_name(const juce::File &file) {
  juce::String ext = file.getFileExtension().toLowerCase();
  if (ext == ".helm") {
    std::string dir_name = file.getParentDirectory().getFileName().toStdString();
    if (dir_name.empty() || dir_name == "patches")
      dir_name = "Factory";
    return "Helm-" + dir_name;
  }

  if (ext == ".fxp") {
    std::string dir_name = file.getParentDirectory().getFileName().toStdString();
    if (dir_name.empty() || dir_name == "patches" || dir_name == "surge")
      dir_name = "Factory";
    return "Surge-" + dir_name;
  }

  /* Native .vital / .vial presets:
   * - <Bank>/Presets/<Preset>.vital            -> Vial-<Bank>
   * - <Bank>/Presets/<Pack>/<Cat>/<Preset>.vital -> Vial-<Pack>-<Cat>
   * - <Cat>/<Preset>.vital                     -> Vial-<Cat>
   */
  juce::File parent = file.getParentDirectory();
  std::string dir_name = parent.getFileName().toStdString();
  if (dir_name == "Presets" || dir_name == "presets") {
    std::string bank_name = parent.getParentDirectory().getFileName().toStdString();
    if (!bank_name.empty() && bank_name != "patches")
      return "Vial-" + bank_name;
    return "Vial-Factory";
  }

  juce::File grand = parent.getParentDirectory();
  std::string grand_name = grand.getFileName().toStdString();
  if (!grand_name.empty() && grand_name != "patches" &&
      grand_name != "Presets" && grand_name != "presets" &&
      grand_name != "Factory Presets") {
    return "Vial-" + grand_name + "-" + dir_name;
  }

  if (dir_name.empty() || dir_name == "patches")
    dir_name = "Factory";
  return "Vial-" + dir_name;
}

/* =====================================================================
 * Modulation Matrix Sync & Apply
 * ===================================================================== */
static int find_mod_source_index(const std::string &src) {
  for (int i = 1; i < kNumModSources; ++i) {
    if (src == kModSources[i])
      return i;
  }
  return -1;
}

static int find_mod_dest_index(const std::string &dst) {
  for (int i = 0; i < kNumModDestinations; ++i) {
    if (dst == kModDestinations[i])
      return i;
  }
  return -1;
}

static void sync_mod_slots_from_engine(vial_instance_t *inst) {
  if (!inst || !inst->synth)
    return;

  for (int i = 0; i < kNumModSlots; ++i) {
    inst->mod_slots[i].enabled = false;
    inst->mod_slots[i].source_idx = 0;
    inst->mod_slots[i].dest_idx = 0;
    inst->mod_slots[i].amount = 0.0f;
    inst->mod_slots[i].active_src.clear();
    inst->mod_slots[i].active_dst.clear();
  }

  int slot = 0;
  auto conns = inst->synth->getModulationConnections();
  for (vial::ModulationConnection *conn : conns) {
    if (!conn || conn->source_name.empty() || conn->destination_name.empty())
      continue;
    int s_idx = find_mod_source_index(conn->source_name);
    int d_idx = find_mod_dest_index(conn->destination_name);
    if (s_idx <= 0 || d_idx < 0)
      continue;
    float amt = conn->modulation_processor
                    ? (float)conn->modulation_processor->currentBaseValue()
                    : 0.0f;
    if (std::abs(amt) < 1e-4f)
      continue;
    inst->mod_slots[slot].enabled = true;
    inst->mod_slots[slot].source_idx = s_idx;
    inst->mod_slots[slot].dest_idx = d_idx;
    inst->mod_slots[slot].amount = std::clamp(amt, -1.0f, 1.0f);
    inst->mod_slots[slot].active_src = conn->source_name;
    inst->mod_slots[slot].active_dst = conn->destination_name;
    slot++;
    if (slot >= kNumModSlots)
      break;
  }
}

static void apply_mod_slot(vial_instance_t *inst, int slot_idx) {
  if (!inst || !inst->synth || slot_idx < 0 || slot_idx >= kNumModSlots)
    return;

  auto &slot = inst->mod_slots[slot_idx];
  std::string new_src = (slot.enabled && slot.source_idx > 0 && slot.source_idx < kNumModSources)
                            ? kModSources[slot.source_idx]
                            : "";
  std::string new_dst = (slot.dest_idx >= 0 && slot.dest_idx < kNumModDestinations)
                            ? kModDestinations[slot.dest_idx]
                            : "";

  /* Disconnect previous connection if source/dest changed or slot disabled */
  if (!slot.active_src.empty() && !slot.active_dst.empty()) {
    if (new_src != slot.active_src || new_dst != slot.active_dst) {
      inst->synth->disconnectModulationSafe(slot.active_src, slot.active_dst);
      if (inst->synth_aux)
        inst->synth_aux->disconnectModulationSafe(slot.active_src, slot.active_dst);
      slot.active_src.clear();
      slot.active_dst.clear();
    }
  }

  /* Connect or update active connection */
  if (!new_src.empty() && !new_dst.empty()) {
    inst->synth->updateModulationSlot(new_src, new_dst, slot.amount);
    if (inst->synth_aux)
      inst->synth_aux->updateModulationSlot(new_src, new_dst, slot.amount);
    slot.active_src = new_src;
    slot.active_dst = new_dst;
  }
}

/* =====================================================================
 * Preset loading
 * ===================================================================== */
static void load_preset_by_index(vial_instance_t *inst, int idx) {
  if (!inst || !inst->synth || idx < 0 || idx >= inst->preset_count) {
    char msg[128];
    snprintf(msg, sizeof(msg), "load_preset_by_index ignored: idx=%d count=%d",
             idx, inst ? inst->preset_count : -1);
    plugin_log(msg);
    return;
  }

  const auto &entry = inst->patches[idx];
  const juce::File &file = entry.file;

  char start_msg[256];
  snprintf(start_msg, sizeof(start_msg), "Loading preset [%d] (%s): %s",
           idx, entry.category.c_str(), entry.name.c_str());
  plugin_log(start_msg);

  std::string error;
  bool ok = false;

  juce::String ext = file.getFileExtension().toLowerCase();
  if (ext == ".helm") {
    ok = inst->synth->loadHelmPreset(file, error);
    if (ok && inst->synth_aux) {
      std::string err2;
      inst->synth_aux->loadHelmPreset(file, err2);
    }
  } else if (ext == ".fxp") {
    ok = inst->synth->loadSurgePreset(file, error);
    if (ok && inst->synth_aux) {
      std::string err2;
      inst->synth_aux->loadSurgePreset(file, err2);
    }
  } else {
    ok = inst->synth->loadNativePreset(file, error);
    if (ok && inst->synth_aux) {
      std::string err2;
      inst->synth_aux->loadNativePreset(file, err2);
    }
  }

  if (ok) {
    {
      juce::ScopedLock l(inst->midi_lock);
      memset(inst->note_owner, -1, sizeof(inst->note_owner));
      inst->held_count[0] = 0;
      inst->held_count[1] = 0;
    }
    inst->osc_wavetable[0] = inst->osc_wavetable[1] = inst->osc_wavetable[2] = 0;
    inst->lfo_shape[0] = inst->lfo_shape[1] = 0;
    sync_mod_slots_from_engine(inst);
    snapshot_fx_state(inst);
    apply_cpu_limits(inst);
    inst->current_preset = idx;
    strncpy(inst->preset_name, entry.name.c_str(), sizeof(inst->preset_name) - 1);
    inst->preset_name[sizeof(inst->preset_name) - 1] = '\0';

    /* Write compact 3-osc x 16-frame x 64-sample preview for Remote Web UI */
    if (inst->module_dir[0] != '\0') {
      uint8_t preview[3 * 16 * 64];
      memset(preview, 128, sizeof(preview));
      for (int o = 0; o < 3; ++o) {
        for (int f = 0; f < 16; ++f) {
          int frame_idx = (f * (vial::kNumOscillatorWaveFrames - 1)) / 15;
          inst->synth->sampleOscWaveform64(o, frame_idx, &preview[(o * 16 + f) * 64]);
        }
      }
      char wp[512];
      snprintf(wp, sizeof(wp), "%s/osc_waves.bin", inst->module_dir);
      FILE *fp = fopen(wp, "wb");
      if (fp) {
        fwrite(preview, 1, sizeof(preview), fp);
        fclose(fp);
      }
    }

    char msg[256];
    snprintf(msg, sizeof(msg), "Loaded preset [%d]: %s (%s)",
             idx, inst->preset_name, entry.category.c_str());
    plugin_log(msg);
  } else {
    char msg[512];
    snprintf(msg, sizeof(msg), "Failed to load preset [%d] %s: %s",
             idx, file.getFileName().toRawUTF8(), error.c_str());
    plugin_log(msg);
  }
}

/* =====================================================================
 * Scan presets recursively
 * ===================================================================== */
static void scan_directory_presets(const juce::File &dir,
                                   std::vector<vial_instance_t::patch_entry> &out_list) {
  juce::Array<juce::File> files = dir.findChildFiles(
      juce::File::findFiles, false, "*.vital;*.vial;*.helm;*.fxp");
  files.sort();
  for (int i = 0; i < files.size(); ++i) {
    vial_instance_t::patch_entry e;
    e.file = files[i];
    e.category = format_category_name(files[i]);
    e.name = files[i].getFileNameWithoutExtension().toStdString();
    out_list.push_back(e);
  }

  juce::Array<juce::File> subdirs = dir.findChildFiles(
      juce::File::findDirectories, false);
  subdirs.sort();
  for (int i = 0; i < subdirs.size(); ++i)
    scan_directory_presets(subdirs[i], out_list);
}

/* =====================================================================
 * JSON builders for ui_hierarchy, chain_params, and presets_index
 * ===================================================================== */
static std::string get_mod_sources_options_json() {
  std::string s = "[";
  for (int i = 0; i < kNumModSources; ++i) {
    if (i > 0) s += ",";
    s += "\"" + json_escape(kModSources[i]) + "\"";
  }
  s += "]";
  return s;
}

static std::string get_mod_destinations_options_json() {
  std::string s = "[";
  for (int i = 0; i < kNumModDestinations; ++i) {
    if (i > 0) s += ",";
    s += "\"" + json_escape(kModDestinations[i]) + "\"";
  }
  s += "]";
  return s;
}

static std::string get_wavetable_options_json() {
  std::string s = "[\"Preset\"";
  for (int i = 0; i < 6; ++i) {
    s += ",\"" + json_escape(kVialPredefinedWaveNames[i]) + "\"";
  }
  for (int i = 0; i < AMINO_NUM_TABLES; ++i) {
    s += ",\"" + json_escape(amino_table_names[i]) + "\"";
  }
  s += "]";
  return s;
}

static std::string get_lfo_shape_options_json() {
  std::string s = "[";
  for (int i = 0; i < kNumLfoShapeChoices; ++i) {
    if (i > 0) s += ",";
    s += "\"" + json_escape(kLfoShapeOptions[i]) + "\"";
  }
  s += "]";
  return s;
}

static void build_ui_hierarchy(vial_instance_t *inst) {
  std::string j =
      "{"
        "\"modes\":null,"
        "\"levels\":{"
          "\"root\":{"
            "\"list_param\":\"preset\","
            "\"count_param\":\"preset_count\","
            "\"name_param\":\"preset_name\","
            "\"children\":\"main\","
            "\"knobs\":[\"filter_1_cutoff\",\"filter_1_resonance\",\"filter_1_drive\",\"env_1_attack\","
              "\"env_1_decay\",\"env_1_sustain\",\"env_1_release\",\"volume\"],"
            "\"params\":["
              "{\"level\":\"category_jump\",\"label\":\"Jump to Category\"}"
            "]"
          "},"
          "\"main\":{"
            "\"children\":null,"
            "\"knobs\":[\"filter_1_cutoff\",\"filter_1_resonance\",\"filter_1_drive\",\"env_1_attack\","
              "\"env_1_decay\",\"env_1_sustain\",\"env_1_release\",\"volume\"],"
            "\"params\":["
              "{\"level\":\"category_jump\",\"label\":\"Jump to Category\"},"
              "{\"level\":\"osc1\",\"label\":\"Oscillator 1\"},"
              "{\"level\":\"osc2\",\"label\":\"Oscillator 2\"},"
              "{\"level\":\"osc3\",\"label\":\"Oscillator 3\"},"
              "{\"level\":\"sample\",\"label\":\"Sampler / Noise\"},"
              "{\"level\":\"filter1\",\"label\":\"Filter 1\"},"
              "{\"level\":\"filter2\",\"label\":\"Filter 2\"},"
              "{\"level\":\"env1\",\"label\":\"Amp Envelope\"},"
              "{\"level\":\"env2\",\"label\":\"Envelope 2\"},"
              "{\"level\":\"env3\",\"label\":\"Envelope 3\"},"
              "{\"level\":\"lfo1\",\"label\":\"LFO 1\"},"
              "{\"level\":\"lfo2\",\"label\":\"LFO 2\"},"
              "{\"level\":\"chorus\",\"label\":\"Chorus\"},"
              "{\"level\":\"flanger\",\"label\":\"Flanger\"},"
              "{\"level\":\"phaser\",\"label\":\"Phaser\"},"
              "{\"level\":\"distortion\",\"label\":\"Distortion\"},"
              "{\"level\":\"delay\",\"label\":\"Delay\"},"
              "{\"level\":\"reverb\",\"label\":\"Reverb\"},"
              "{\"level\":\"compressor\",\"label\":\"Compressor\"},"
              "{\"level\":\"macros\",\"label\":\"Macros\"},"
              "{\"level\":\"modulations\",\"label\":\"Modulations\"},"
              "{\"level\":\"settings\",\"label\":\"Settings\"}"
            "]"
          "},"
          "\"category_jump\":{"
            "\"label\":\"Jump to Category\","
            "\"items_param\":\"category_list\","
            "\"select_param\":\"jump_to_category\","
            "\"navigate_to\":\"root\","
            "\"children\":null,"
            "\"knobs\":[],"
            "\"params\":[]"
          "},"
          "\"osc1\":{"
            "\"children\":null,"
            "\"knobs\":[\"osc_1_on\",\"osc_1_level\",\"osc_1_transpose\",\"osc_1_tune\","
              "\"osc_1_unison_voices\",\"osc_1_unison_detune\",\"osc_1_wavetable\",\"osc_1_wave_frame\"],"
            "\"params\":[\"osc_1_on\",\"osc_1_wavetable\",\"osc_1_wave_frame\",\"osc_1_level\",\"osc_1_transpose\",\"osc_1_tune\",\"osc_1_pan\","
              "\"osc_1_unison_voices\",\"osc_1_unison_detune\","
              "\"osc_1_distortion_type\",\"osc_1_distortion_amount\","
              "\"osc_1_spectral_morph_type\",\"osc_1_spectral_morph_amount\",\"osc_1_destination\"]"
          "},"
          "\"osc2\":{"
            "\"children\":null,"
            "\"knobs\":[\"osc_2_on\",\"osc_2_level\",\"osc_2_transpose\",\"osc_2_tune\","
              "\"osc_2_unison_voices\",\"osc_2_unison_detune\",\"osc_2_wavetable\",\"osc_2_wave_frame\"],"
            "\"params\":[\"osc_2_on\",\"osc_2_wavetable\",\"osc_2_wave_frame\",\"osc_2_level\",\"osc_2_transpose\",\"osc_2_tune\",\"osc_2_pan\","
              "\"osc_2_unison_voices\",\"osc_2_unison_detune\","
              "\"osc_2_distortion_type\",\"osc_2_distortion_amount\","
              "\"osc_2_spectral_morph_type\",\"osc_2_spectral_morph_amount\",\"osc_2_destination\"]"
          "},"
          "\"osc3\":{"
            "\"children\":null,"
            "\"knobs\":[\"osc_3_on\",\"osc_3_level\",\"osc_3_transpose\",\"osc_3_tune\","
              "\"osc_3_unison_voices\",\"osc_3_unison_detune\",\"osc_3_wavetable\",\"osc_3_wave_frame\"],"
            "\"params\":[\"osc_3_on\",\"osc_3_wavetable\",\"osc_3_wave_frame\",\"osc_3_level\",\"osc_3_transpose\",\"osc_3_tune\",\"osc_3_pan\","
              "\"osc_3_unison_voices\",\"osc_3_unison_detune\","
              "\"osc_3_distortion_type\",\"osc_3_distortion_amount\","
              "\"osc_3_spectral_morph_type\",\"osc_3_spectral_morph_amount\",\"osc_3_destination\"]"
          "},"
          "\"sample\":{"
            "\"children\":null,"
            "\"knobs\":[\"sample_on\",\"sample_level\",\"sample_transpose\",\"sample_tune\","
              "\"sample_pan\",\"sample_keytrack\",\"sample_loop\",\"sample_destination\"],"
            "\"params\":[\"sample_on\",\"sample_level\",\"sample_transpose\",\"sample_tune\","
              "\"sample_pan\",\"sample_keytrack\",\"sample_loop\",\"sample_destination\"]"
          "},"
          "\"filter1\":{"
            "\"children\":null,"
            "\"knobs\":[\"filter_1_on\",\"filter_1_model\",\"filter_1_style\",\"filter_1_cutoff\","
              "\"filter_1_resonance\",\"filter_1_drive\",\"filter_1_blend\",\"filter_1_mix\"],"
            "\"params\":[\"filter_1_on\",\"filter_1_model\",\"filter_1_style\",\"filter_1_cutoff\","
              "\"filter_1_resonance\",\"filter_1_drive\",\"filter_1_blend\",\"filter_1_mix\","
              "\"filter_1_keytrack\",\"filter_1_osc1_input\",\"filter_1_osc2_input\","
              "\"filter_1_osc3_input\",\"filter_1_sample_input\"]"
          "},"
          "\"filter2\":{"
            "\"children\":null,"
            "\"knobs\":[\"filter_2_on\",\"filter_2_model\",\"filter_2_style\",\"filter_2_cutoff\","
              "\"filter_2_resonance\",\"filter_2_drive\",\"filter_2_blend\",\"filter_2_mix\"],"
            "\"params\":[\"filter_2_on\",\"filter_2_model\",\"filter_2_style\",\"filter_2_cutoff\","
              "\"filter_2_resonance\",\"filter_2_drive\",\"filter_2_blend\",\"filter_2_mix\","
              "\"filter_2_keytrack\",\"filter_2_osc1_input\",\"filter_2_osc2_input\","
              "\"filter_2_osc3_input\",\"filter_2_sample_input\",\"filter_2_filter_input\"]"
          "},"
          "\"env1\":{"
            "\"children\":null,"
            "\"knobs\":[\"env_1_attack\",\"env_1_decay\",\"env_1_sustain\",\"env_1_release\",\"env_1_delay\",\"env_1_hold\"],"
            "\"params\":[\"env_1_attack\",\"env_1_decay\",\"env_1_sustain\",\"env_1_release\",\"env_1_delay\",\"env_1_hold\"]"
          "},"
          "\"env2\":{"
            "\"children\":null,"
            "\"knobs\":[\"env_2_attack\",\"env_2_decay\",\"env_2_sustain\",\"env_2_release\",\"env_2_delay\",\"env_2_hold\"],"
            "\"params\":[\"env_2_attack\",\"env_2_decay\",\"env_2_sustain\",\"env_2_release\",\"env_2_delay\",\"env_2_hold\"]"
          "},"
          "\"env3\":{"
            "\"children\":null,"
            "\"knobs\":[\"env_3_attack\",\"env_3_decay\",\"env_3_sustain\",\"env_3_release\",\"env_3_delay\",\"env_3_hold\"],"
            "\"params\":[\"env_3_attack\",\"env_3_decay\",\"env_3_sustain\",\"env_3_release\",\"env_3_delay\",\"env_3_hold\"]"
          "},"
          "\"lfo1\":{"
            "\"children\":null,"
            "\"knobs\":[\"lfo_1_shape\",\"lfo_1_frequency\",\"lfo_1_sync\",\"lfo_1_tempo\",\"lfo_1_sync_type\",\"lfo_1_phase\",\"lfo_1_fade_time\",\"lfo_1_smooth_time\"],"
            "\"params\":[\"lfo_1_shape\",\"lfo_1_frequency\",\"lfo_1_sync\",\"lfo_1_tempo\",\"lfo_1_sync_type\",\"lfo_1_phase\",\"lfo_1_fade_time\",\"lfo_1_smooth_time\"]"
          "},"
          "\"lfo2\":{"
            "\"children\":null,"
            "\"knobs\":[\"lfo_2_shape\",\"lfo_2_frequency\",\"lfo_2_sync\",\"lfo_2_tempo\",\"lfo_2_sync_type\",\"lfo_2_phase\",\"lfo_2_fade_time\",\"lfo_2_smooth_time\"],"
            "\"params\":[\"lfo_2_shape\",\"lfo_2_frequency\",\"lfo_2_sync\",\"lfo_2_tempo\",\"lfo_2_sync_type\",\"lfo_2_phase\",\"lfo_2_fade_time\",\"lfo_2_smooth_time\"]"
          "},"
          "\"chorus\":{"
            "\"children\":null,"
            "\"knobs\":[\"chorus_on\",\"chorus_dry_wet\",\"chorus_feedback\",\"chorus_frequency\",\"chorus_mod_depth\",\"chorus_voices\"],"
            "\"params\":[\"chorus_on\",\"chorus_dry_wet\",\"chorus_feedback\",\"chorus_frequency\",\"chorus_mod_depth\",\"chorus_voices\"]"
          "},"
          "\"flanger\":{"
            "\"children\":null,"
            "\"knobs\":[\"flanger_on\",\"flanger_dry_wet\",\"flanger_feedback\",\"flanger_frequency\",\"flanger_mod_depth\",\"flanger_center\"],"
            "\"params\":[\"flanger_on\",\"flanger_dry_wet\",\"flanger_feedback\",\"flanger_frequency\",\"flanger_mod_depth\",\"flanger_center\"]"
          "},"
          "\"phaser\":{"
            "\"children\":null,"
            "\"knobs\":[\"phaser_on\",\"phaser_dry_wet\",\"phaser_feedback\",\"phaser_frequency\",\"phaser_mod_depth\",\"phaser_center\"],"
            "\"params\":[\"phaser_on\",\"phaser_dry_wet\",\"phaser_feedback\",\"phaser_frequency\",\"phaser_mod_depth\",\"phaser_center\"]"
          "},"
          "\"distortion\":{"
            "\"children\":null,"
            "\"knobs\":[\"distortion_on\",\"distortion_type\",\"distortion_drive\",\"distortion_mix\"],"
            "\"params\":[\"distortion_on\",\"distortion_type\",\"distortion_drive\",\"distortion_mix\"]"
          "},"
          "\"delay\":{"
            "\"children\":null,"
            "\"knobs\":[\"delay_on\",\"delay_dry_wet\",\"delay_feedback\",\"delay_frequency\",\"delay_sync\",\"delay_tempo\",\"delay_style\"],"
            "\"params\":[\"delay_on\",\"delay_dry_wet\",\"delay_feedback\",\"delay_frequency\",\"delay_sync\",\"delay_tempo\",\"delay_style\"]"
          "},"
          "\"reverb\":{"
            "\"children\":null,"
            "\"knobs\":[\"reverb_on\",\"reverb_dry_wet\",\"reverb_decay_time\",\"reverb_size\",\"reverb_high_shelf_gain\",\"reverb_low_shelf_gain\"],"
            "\"params\":[\"reverb_on\",\"reverb_dry_wet\",\"reverb_decay_time\",\"reverb_size\",\"reverb_high_shelf_gain\",\"reverb_low_shelf_gain\"]"
          "},"
          "\"compressor\":{"
            "\"children\":null,"
            "\"knobs\":[\"compressor_on\",\"compressor_mix\",\"compressor_attack\",\"compressor_release\",\"compressor_low_gain\",\"compressor_band_gain\",\"compressor_high_gain\"],"
            "\"params\":[\"compressor_on\",\"compressor_mix\",\"compressor_attack\",\"compressor_release\",\"compressor_low_gain\",\"compressor_band_gain\",\"compressor_high_gain\"]"
          "},"
          "\"macros\":{"
            "\"children\":null,"
            "\"knobs\":[\"macro_control_1\",\"macro_control_2\",\"macro_control_3\",\"macro_control_4\"],"
            "\"params\":[\"macro_control_1\",\"macro_control_2\",\"macro_control_3\",\"macro_control_4\"]"
          "},"
          "\"modulations\":{"
            "\"children\":null,"
            "\"knobs\":[],"
            "\"params\":[";

  for (int i = 0; i < kNumModSlots; ++i) {
    char buf[128];
    snprintf(buf, sizeof(buf), "%s{\"level\":\"mod_%d\",\"label\":\"Slot %d\"}",
             (i > 0) ? "," : "", i, i + 1);
    j += buf;
  }
  j += "]},";

  std::string src_opts = get_mod_sources_options_json();
  std::string dst_opts = get_mod_destinations_options_json();
  for (int i = 0; i < kNumModSlots; ++i) {
    char buf[2048];
    snprintf(buf, sizeof(buf),
             "\"mod_%d\":{"
               "\"children\":null,"
               "\"knobs\":[\"mod_%d_enable\",\"mod_%d_source\",\"mod_%d_dest\",\"mod_%d_amount\"],"
               "\"params\":["
                 "{\"key\":\"mod_%d_enable\",\"name\":\"Enabled\",\"type\":\"enum\",\"options\":[\"Off\",\"On\"]},"
                 "{\"key\":\"mod_%d_source\",\"name\":\"Source\",\"type\":\"enum\",\"options\":%s},"
                 "{\"key\":\"mod_%d_dest\",\"name\":\"Destination\",\"type\":\"enum\",\"options\":%s},"
                 "{\"key\":\"mod_%d_amount\",\"name\":\"Amount\",\"type\":\"float\",\"min\":-1.0,\"max\":1.0,\"step\":0.02}"
               "]"
             "},",
             i, i, i, i, i, i, i, src_opts.c_str(), i, dst_opts.c_str(), i);
    j += buf;
  }

  j +=
          "\"settings\":{"
            "\"children\":null,"
            "\"knobs\":[\"oversampling\",\"multi_core\",\"fft_cache\",\"max_polyphony\",\"max_unison\",\"fx_bypass\",\"volume\",\"bpm\"],"
            "\"params\":[\"oversampling\",\"multi_core\",\"fft_cache\",\"max_polyphony\",\"max_unison\",\"fx_bypass\",\"bpm\",\"sync_bpm\",\"volume\",\"polyphony\",\"portamento_time\",\"portamento_slope\",\"legato\",\"pitch_bend_range\",\"velocity_track\",\"voice_tune\"]"
          "}"
        "}"
      "}";

  free(inst->ui_hierarchy_json);
  inst->ui_hierarchy_json = strdup(j.c_str());

  char msg[128];
  snprintf(msg, sizeof(msg), "Built ui_hierarchy (%d bytes)", (int)j.size());
  plugin_log(msg);
}

static void build_chain_params(vial_instance_t *inst) {
  std::string j = "[";
  j += "{\"key\":\"preset\",\"name\":\"Preset\",\"type\":\"int\",\"min\":0,\"max\":9999}";
  j += ",{\"key\":\"preset_count\",\"name\":\"Preset Count\",\"type\":\"int\",\"min\":0,\"max\":9999,\"access\":\"read\"}";
  j += ",{\"key\":\"preset_name\",\"name\":\"Preset Name\",\"type\":\"string\",\"access\":\"read\"}";
  j += ",{\"key\":\"bank_name\",\"name\":\"Category\",\"type\":\"string\",\"access\":\"read\"}";
  j += ",{\"key\":\"octave_transpose\",\"name\":\"Octave\",\"type\":\"int\",\"min\":-3,\"max\":3}";
  j += ",{\"key\":\"bpm\",\"name\":\"BPM\",\"type\":\"int\",\"min\":20,\"max\":300}";
  j += ",{\"key\":\"sync_bpm\",\"name\":\"Auto BPM\",\"type\":\"enum\",\"options\":[\"Off\",\"On\"]}";
  j += ",{\"key\":\"volume\",\"name\":\"Volume\",\"type\":\"float\",\"min\":0.0,\"max\":1.0,\"step\":0.02}";
  j += ",{\"key\":\"oversampling\",\"name\":\"Oversampling\",\"type\":\"enum\",\"options\":[\"1x (Draft)\",\"2x\",\"4x\",\"8x\"]}";
  j += ",{\"key\":\"multi_core\",\"name\":\"Multi-Core\",\"type\":\"enum\",\"options\":[\"Off\",\"On\"]}";
  j += ",{\"key\":\"fft_cache\",\"name\":\"FFT Cache\",\"type\":\"enum\",\"options\":[\"Off\",\"On\"]}";
  j += ",{\"key\":\"max_polyphony\",\"name\":\"Max Polyphony\",\"type\":\"int\",\"min\":1,\"max\":16}";
  j += ",{\"key\":\"max_unison\",\"name\":\"Max Unison\",\"type\":\"int\",\"min\":1,\"max\":16}";
  j += ",{\"key\":\"fx_bypass\",\"name\":\"Bypass FX\",\"type\":\"enum\",\"options\":[\"Off\",\"On\"]}";

  std::string wt_opts = get_wavetable_options_json();
  for (int o = 1; o <= 3; ++o) {
    char buf[128];
    snprintf(buf, sizeof(buf),
             ",{\"key\":\"osc_%d_wavetable\",\"name\":\"Osc %d Wavetable\",\"type\":\"enum\",\"options\":",
             o, o);
    j += buf;
    j += wt_opts + "}";
  }

  std::string lfo_opts = get_lfo_shape_options_json();
  for (int l = 1; l <= 2; ++l) {
    char buf[128];
    snprintf(buf, sizeof(buf),
             ",{\"key\":\"lfo_%d_shape\",\"name\":\"LFO %d Shape\",\"type\":\"enum\",\"options\":",
             l, l);
    j += buf;
    j += lfo_opts + "}";
  }

  size_t num_ui_params = sizeof(kUiVialParams) / sizeof(kUiVialParams[0]);
  for (size_t i = 0; i < num_ui_params; ++i) {
    std::string key = kUiVialParams[i];
    if (!vial::Parameters::isParameter(key)) {
      char warn[128];
      snprintf(warn, sizeof(warn), "Warning: UI param '%s' not in Vial Parameters", key.c_str());
      plugin_log(warn);
      continue;
    }

    const vial::ValueDetails &details = vial::Parameters::getDetails(key);
    std::string disp = details.display_name.empty() ? key : details.display_name;

    if (details.value_scale == vial::ValueDetails::kIndexed && details.string_lookup != nullptr) {
      int count = (int)std::round(details.max - details.min) + 1;
      j += ",{\"key\":\"" + json_escape(key) + "\",\"name\":\"" + json_escape(disp) + "\",\"type\":\"enum\",\"options\":[";
      for (int opt = 0; opt < count; ++opt) {
        if (opt > 0) j += ",";
        j += "\"" + json_escape(details.string_lookup[opt]) + "\"";
      }
      j += "]}";
    } else if (details.value_scale == vial::ValueDetails::kIndexed) {
      char buf[256];
      snprintf(buf, sizeof(buf),
               ",{\"key\":\"%s\",\"name\":\"%s\",\"type\":\"int\",\"min\":%d,\"max\":%d}",
               json_escape(key).c_str(), json_escape(disp).c_str(),
               (int)std::round(details.min), (int)std::round(details.max));
      j += buf;
    } else {
      float range = details.max - details.min;
      float step = (range > 0.0f) ? (range / 100.0f) : 0.01f;
      char buf[256];
      snprintf(buf, sizeof(buf),
               ",{\"key\":\"%s\",\"name\":\"%s\",\"type\":\"float\",\"min\":%.4f,\"max\":%.4f,\"step\":%.4f}",
               json_escape(key).c_str(), json_escape(disp).c_str(),
               details.min, details.max, step);
      j += buf;
    }
  }

  for (int i = 0; i < kNumModSlots; ++i) {
    char buf[512];
    snprintf(buf, sizeof(buf),
             ",{\"key\":\"mod_%d_enable\",\"name\":\"Mod %d On\",\"type\":\"int\",\"min\":0,\"max\":1}"
             ",{\"key\":\"mod_%d_source\",\"name\":\"Mod %d Src\",\"type\":\"int\",\"min\":0,\"max\":%d}"
             ",{\"key\":\"mod_%d_dest\",\"name\":\"Mod %d Dst\",\"type\":\"int\",\"min\":0,\"max\":%d}"
             ",{\"key\":\"mod_%d_amount\",\"name\":\"Mod %d Amt\",\"type\":\"float\",\"min\":-1.0,\"max\":1.0,\"step\":0.02}",
             i, i + 1, i, i + 1, kNumModSources - 1, i, i + 1, kNumModDestinations - 1, i, i + 1);
    j += buf;
  }

  j += "]";
  free(inst->chain_params_json);
  inst->chain_params_json = strdup(j.c_str());

  char msg[128];
  snprintf(msg, sizeof(msg), "Built chain_params (%d bytes)", (int)j.size());
  plugin_log(msg);
}

static void build_presets_index(vial_instance_t *inst) {
  std::string j = "{\"categories\":[";
  for (size_t c = 0; c < inst->categories.size(); ++c) {
    if (c > 0) j += ",";
    j += "{\"name\":\"" + json_escape(inst->categories[c].name) +
         "\",\"first\":" + std::to_string(inst->categories[c].first_idx) + "}";
  }
  j += "],\"presets\":[";
  for (int i = 0; i < inst->preset_count; ++i) {
    if (i > 0) j += ",";
    j += "{\"i\":" + std::to_string(i) +
         ",\"name\":\"" + json_escape(inst->patches[i].name) +
         "\",\"cat\":\"" + json_escape(inst->patches[i].category) + "\"}";
  }
  j += "]}";

  free(inst->presets_index_json);
  inst->presets_index_json = strdup(j.c_str());

  if (inst->module_dir[0] != '\0') {
    char index_path[512];
    snprintf(index_path, sizeof(index_path), "%s/presets_index.json", inst->module_dir);
    FILE *fp = fopen(index_path, "wb");
    if (fp) {
      fwrite(j.data(), 1, j.size(), fp);
      fclose(fp);
    }
  }
}

/* =====================================================================
 * Instance lifecycle
 * ===================================================================== */
static void *v2_create_instance(const char *module_dir, const char *json_defaults) {
  (void)json_defaults;
  plugin_log("Creating Vial instance...");

  vial_instance_t *inst = new vial_instance_t();
  strncpy(inst->module_dir, module_dir ? module_dir : "",
          sizeof(inst->module_dir) - 1);
  inst->module_dir[sizeof(inst->module_dir) - 1] = '\0';
  inst->error_msg[0] = '\0';
  inst->octave_transpose = 0;

  /* Redirect JUCE HOME and config paths to writable directory on Move */
  char vial_home_path[512];
  snprintf(vial_home_path, sizeof(vial_home_path),
           "/data/UserData/schwung/vial-config");
  setenv("HOME", vial_home_path, 1);
  setenv("XDG_DATA_HOME", vial_home_path, 1);

  try {
    inst->synth = new VialMoveInstance();
    inst->synth_aux = new VialMoveInstance();
    plugin_log("VialMoveInstance (dual-core) created OK");
  } catch (const std::exception &e) {
    char msg[256];
    snprintf(msg, sizeof(msg), "Exception creating Vial instance: %s", e.what());
    plugin_log(msg);
    delete inst->synth_aux;
    delete inst->synth;
    delete inst;
    return nullptr;
  } catch (...) {
    plugin_log("Unknown exception creating Vial instance");
    delete inst->synth_aux;
    delete inst->synth;
    delete inst;
    return nullptr;
  }

  /* Configure engines for Move specs (44.1kHz, 128 frames) */
  inst->synth->prepare((double)MOVE_SAMPLE_RATE, MOVE_FRAMES_PER_BLOCK);
  inst->synth->setBpm(inst->bpm);
  if (inst->synth_aux) {
    inst->synth_aux->prepare((double)MOVE_SAMPLE_RATE, MOVE_FRAMES_PER_BLOCK);
    inst->synth_aux->setBpm(inst->bpm);
  }
  start_aux_worker(inst);

  /* Scan and load presets */
  char patches_path[512];
  snprintf(patches_path, sizeof(patches_path), "%s/vial-data/patches", module_dir);
  juce::File patches_dir(patches_path);

  if (!patches_dir.exists()) {
    snprintf(patches_path, sizeof(patches_path), "%s/helm-data/patches", module_dir);
    patches_dir = juce::File(patches_path);
  }

  inst->patches.clear();
  if (patches_dir.exists()) {
    scan_directory_presets(patches_dir, inst->patches);
  }

  /* Sort patches: Vial-* first, then Helm-*, then Surge-*, then category & name */
  std::sort(inst->patches.begin(), inst->patches.end(),
            [](const vial_instance_t::patch_entry &a,
               const vial_instance_t::patch_entry &b) {
              auto groupRank = [](const std::string &cat) {
                if (cat.rfind("Vial-", 0) == 0) return 0;
                if (cat.rfind("Helm-", 0) == 0) return 1;
                return 2; /* Surge-* */
              };
              int ra = groupRank(a.category);
              int rb = groupRank(b.category);
              if (ra != rb)
                return ra < rb;
              if (a.category != b.category)
                return a.category < b.category;
              return a.name < b.name;
            });

  inst->preset_count = (int)inst->patches.size();

  inst->categories.clear();
  std::string last_cat_name = "";
  for (int i = 0; i < inst->preset_count; i++) {
    const std::string &cat_name = inst->patches[i].category;
    if (cat_name != last_cat_name) {
      vial_instance_t::category_entry entry;
      strncpy(entry.name, cat_name.c_str(), sizeof(entry.name) - 1);
      entry.name[sizeof(entry.name) - 1] = '\0';
      entry.first_idx = i;
      inst->categories.push_back(entry);
      last_cat_name = cat_name;
    }
  }

  char msg[768];
  snprintf(msg, sizeof(msg), "Scanned %d presets and %d categories in %s",
           inst->preset_count, (int)inst->categories.size(), patches_path);
  plugin_log(msg);

  int default_idx = 0;
  for (int i = 0; i < inst->preset_count; i++) {
    if (inst->patches[i].name == "Move Organ") {
      default_idx = i;
      break;
    }
  }

  if (inst->preset_count > 0) {
    load_preset_by_index(inst, default_idx);
  }

  build_ui_hierarchy(inst);
  build_chain_params(inst);
  build_presets_index(inst);
  return inst;
}

static void v2_destroy_instance(void *instance) {
  vial_instance_t *inst = (vial_instance_t *)instance;
  if (!inst)
    return;

  stop_aux_worker(inst);
  free(inst->ui_hierarchy_json);
  free(inst->chain_params_json);
  free(inst->presets_index_json);
  delete inst->synth_aux;
  delete inst->synth;
  delete inst;
  plugin_log("Vial instance destroyed");
}

static void v2_on_midi(void *instance, const uint8_t *msg, int len, int source) {
  vial_instance_t *inst = (vial_instance_t *)instance;
  if (!inst || !inst->synth || len < 1)
    return;
  (void)source;

  uint8_t status = msg[0] & 0xF0;
  uint8_t data1 = (len > 1) ? msg[1] : 0;
  uint8_t data2 = (len > 2) ? msg[2] : 0;

  /* Auto BPM Sync calculation */
  if (msg[0] == 0xF8) {
    double now = juce::Time::getMillisecondCounterHiRes() / 1000.0;
    if (inst->last_clock_time > 0.0) {
      double delta = now - inst->last_clock_time;
      if (delta > 0.005 && delta < 0.2) {
        inst->clock_time_sum += delta;
        inst->clock_count++;
        if (inst->clock_count >= 24) {
          double avg_delta = inst->clock_time_sum / inst->clock_count;
          double bpm = 60.0 / (avg_delta * 24.0);
          if (bpm >= 20.0 && bpm <= 300.0) {
            if (inst->sync_bpm && inst->synth) {
              inst->bpm = (float)bpm;
              inst->synth->setBpm(inst->bpm);
              if (inst->synth_aux)
                inst->synth_aux->setBpm(inst->bpm);
            }
          }
          inst->clock_time_sum = 0.0;
          inst->clock_count = 0;
        }
      } else {
        inst->clock_time_sum = 0.0;
        inst->clock_count = 0;
      }
    }
    inst->last_clock_time = now;
  }

  /* Octave transpose + Dual-Core Note Allocator for Note On / Note Off */
  if (status == 0x90 || status == 0x80) {
    int note = data1 + inst->octave_transpose * 12;
    if (note < 0)
      note = 0;
    if (note > 127)
      note = 127;

    uint8_t mod_msg[3] = {msg[0], (uint8_t)note, data2};
    bool is_note_on = (status == 0x90 && data2 > 0);
    juce::ScopedLock l(inst->midi_lock);

    if (inst->multi_core && inst->synth_aux && inst->worker_started && inst->max_polyphony > 2) {
      if (is_note_on) {
        /* Pack 2 notes onto Engine 0 first (1 full 4-wide NEON AggregateVoice),
         * then balance voices across Engine 0 (Core 3) and Engine 1 (Core 2). */
        int target = (inst->held_count[0] < 2 || inst->held_count[0] <= inst->held_count[1]) ? 0 : 1;
        int prev_owner = inst->note_owner[note];
        if (prev_owner == 0 && inst->held_count[0] > 0) inst->held_count[0]--;
        if (prev_owner == 1 && inst->held_count[1] > 0) inst->held_count[1]--;
        inst->note_owner[note] = (int8_t)target;
        inst->held_count[target]++;
        if (target == 0)
          inst->midi_queue.addEvent(juce::MidiMessage(mod_msg, len), 0);
        else
          inst->midi_queue_aux.addEvent(juce::MidiMessage(mod_msg, len), 0);
      } else {
        int owner = inst->note_owner[note];
        if (owner == 1) {
          inst->midi_queue_aux.addEvent(juce::MidiMessage(mod_msg, len), 0);
          if (inst->held_count[1] > 0) inst->held_count[1]--;
        } else if (owner == 0) {
          inst->midi_queue.addEvent(juce::MidiMessage(mod_msg, len), 0);
          if (inst->held_count[0] > 0) inst->held_count[0]--;
        } else {
          inst->midi_queue.addEvent(juce::MidiMessage(mod_msg, len), 0);
          inst->midi_queue_aux.addEvent(juce::MidiMessage(mod_msg, len), 0);
        }
        inst->note_owner[note] = -1;
      }
    } else {
      inst->midi_queue.addEvent(juce::MidiMessage(mod_msg, len), 0);
    }
  } else {
    juce::ScopedLock l(inst->midi_lock);
    inst->midi_queue.addEvent(juce::MidiMessage(msg, len), 0);
    if (inst->synth_aux)
      inst->midi_queue_aux.addEvent(juce::MidiMessage(msg, len), 0);
  }
}

static int parse_wavetable_choice(const char *val) {
  if (!val || !val[0])
    return 0;
  if ((val[0] >= '0' && val[0] <= '9') || val[0] == '-')
    return std::clamp(atoi(val), 0, kNumWavetableChoices - 1);
  if (strcmp(val, "Preset") == 0)
    return 0;
  for (int i = 0; i < 6; ++i) {
    if (strcmp(val, kVialPredefinedWaveNames[i]) == 0)
      return 1 + i;
  }
  for (int i = 0; i < AMINO_NUM_TABLES; ++i) {
    if (strcmp(val, amino_table_names[i]) == 0)
      return 7 + i;
  }
  return 0;
}

static int parse_lfo_shape_choice(const char *val) {
  if (!val || !val[0])
    return 0;
  if ((val[0] >= '0' && val[0] <= '9') || val[0] == '-')
    return std::clamp(atoi(val), 0, kNumLfoShapeChoices - 1);
  for (int i = 0; i < kNumLfoShapeChoices; ++i) {
    if (strcmp(val, kLfoShapeOptions[i]) == 0)
      return i;
  }
  return 0;
}

static void v2_set_param(void *instance, const char *key, const char *val) {
  vial_instance_t *inst = (vial_instance_t *)instance;
  if (!inst || !inst->synth || !key || !val)
    return;

  if (strcmp(key, "state") == 0) {
    try {
      json st = json::parse(val, nullptr);
      if (st.is_object()) {
        if (st.count("preset") && st["preset"].is_number()) {
          int idx = st["preset"].get<int>();
          if (idx >= 0 && idx < inst->preset_count && idx != inst->current_preset) {
            load_preset_by_index(inst, idx);
          }
        }
        if (st.count("octave_transpose") && st["octave_transpose"].is_number()) {
          inst->octave_transpose = std::clamp(st["octave_transpose"].get<int>(), -3, 3);
        }
        if (st.count("sync_bpm") && st["sync_bpm"].is_number()) {
          inst->sync_bpm = (st["sync_bpm"].get<int>() != 0);
        }
        if (st.count("bpm") && st["bpm"].is_number()) {
          float b = std::clamp(st["bpm"].get<float>(), 20.0f, 300.0f);
          inst->bpm = b;
          inst->synth->setBpm(b);
          if (inst->synth_aux) inst->synth_aux->setBpm(b);
        }
        if (st.count("volume") && st["volume"].is_number()) {
          float v = std::clamp(st["volume"].get<float>(), 0.0f, 1.0f);
          set_control_both(inst, "volume", v * v * 7399.4404f);
        }
        for (int o = 0; o < 3; ++o) {
          std::string wk = "osc_" + std::to_string(o + 1) + "_wavetable";
          if (st.count(wk) && st[wk].is_number()) {
            int wt = std::clamp(st[wk].get<int>(), 0, kNumWavetableChoices - 1);
            inst->osc_wavetable[o] = wt;
            if (wt > 0) {
              inst->synth->applyWavetableChoice(o, wt);
              if (inst->synth_aux) inst->synth_aux->applyWavetableChoice(o, wt);
            }
          }
        }
        for (int l = 0; l < 2; ++l) {
          std::string lk = "lfo_" + std::to_string(l + 1) + "_shape";
          if (st.count(lk) && st[lk].is_number()) {
            int sh = std::clamp(st[lk].get<int>(), 0, kNumLfoShapeChoices - 1);
            inst->lfo_shape[l] = sh;
            if (sh > 0) {
              inst->synth->applyLfoShapeChoice(l, sh);
              if (inst->synth_aux) inst->synth_aux->applyLfoShapeChoice(l, sh);
            }
          }
        }
        for (int i = 0; i < kNumModSlots; ++i) {
          std::string pfx = "mod_" + std::to_string(i) + "_";
          bool mod_changed = false;
          if (st.count(pfx + "enable") && st[pfx + "enable"].is_number()) {
            inst->mod_slots[i].enabled = (st[pfx + "enable"].get<int>() != 0);
            mod_changed = true;
          }
          if (st.count(pfx + "source") && st[pfx + "source"].is_number()) {
            inst->mod_slots[i].source_idx = std::clamp(st[pfx + "source"].get<int>(), 0, kNumModSources - 1);
            mod_changed = true;
          }
          if (st.count(pfx + "dest") && st[pfx + "dest"].is_number()) {
            inst->mod_slots[i].dest_idx = std::clamp(st[pfx + "dest"].get<int>(), 0, kNumModDestinations - 1);
            mod_changed = true;
          }
          if (st.count(pfx + "amount") && st[pfx + "amount"].is_number()) {
            inst->mod_slots[i].amount = std::clamp(st[pfx + "amount"].get<float>(), -1.0f, 1.0f);
            mod_changed = true;
          }
          if (mod_changed) {
            apply_mod_slot(inst, i);
          }
        }
        for (auto it = st.begin(); it != st.end(); ++it) {
          const std::string &k = it.key();
          if (k == "preset" || k == "octave_transpose" || k == "sync_bpm" ||
              k == "bpm" || k == "volume")
            continue;
          if (it.value().is_number() && inst->synth->hasControl(k)) {
            set_control_both(inst, k, it.value().get<float>());
          }
        }
      }
    } catch (...) {
      plugin_log("Failed to parse state JSON in set_param");
    }
    return;
  }

  if (strcmp(key, "preset") == 0) {
    int idx = atoi(val);
    char msg[128];
    snprintf(msg, sizeof(msg), "set_param preset=%s (idx=%d, cur=%d)", val, idx, inst->current_preset);
    plugin_log(msg);
    if (idx >= 0 && idx < inst->preset_count && idx != inst->current_preset) {
      load_preset_by_index(inst, idx);
    }
    return;
  }

  if (strcmp(key, "jump_to_category") == 0) {
    int idx = atoi(val);
    char msg[128];
    snprintf(msg, sizeof(msg), "set_param jump_to_category=%d", idx);
    plugin_log(msg);
    if (idx >= 0 && idx < (int)inst->categories.size()) {
      load_preset_by_index(inst, inst->categories[idx].first_idx);
    }
    return;
  }

  if (strcmp(key, "octave_transpose") == 0) {
    inst->octave_transpose = std::clamp(atoi(val), -3, 3);
    return;
  }

  if (strcmp(key, "all_notes_off") == 0) {
    plugin_log("set_param all_notes_off");
    {
      juce::ScopedLock l(inst->midi_lock);
      inst->midi_queue.clear();
      inst->midi_queue_aux.clear();
      memset(inst->note_owner, -1, sizeof(inst->note_owner));
      inst->held_count[0] = 0;
      inst->held_count[1] = 0;
    }
    inst->synth->allSoundsOff();
    if (inst->synth_aux)
      inst->synth_aux->allSoundsOff();
    return;
  }

  if (strcmp(key, "volume") == 0) {
    float v = std::clamp((float)atof(val), 0.0f, 1.0f);
    set_control_both(inst, "volume", v * v * 7399.4404f);
    return;
  }

  if (strcmp(key, "bpm") == 0) {
    float bpm = (float)atof(val);
    if (bpm >= 20.0f && bpm <= 300.0f) {
      inst->bpm = bpm;
      inst->synth->setBpm(bpm);
      if (inst->synth_aux)
        inst->synth_aux->setBpm(bpm);
    }
    return;
  }

  if (strcmp(key, "sync_bpm") == 0) {
    inst->sync_bpm = (atoi(val) != 0 || strcmp(val, "On") == 0);
    return;
  }

  if (strcmp(key, "oversampling") == 0) {
    inst->oversampling = std::clamp(atoi(val), 0, 3);
    inst->synth->applyOversampling(inst->oversampling);
    if (inst->synth_aux)
      inst->synth_aux->applyOversampling(inst->oversampling);
    return;
  }

  if (strcmp(key, "multi_core") == 0) {
    bool new_mc = (atoi(val) != 0 || strcmp(val, "On") == 0);
    if (new_mc != inst->multi_core) {
      inst->multi_core = new_mc && inst->worker_started;
      if (!inst->multi_core && inst->synth_aux) {
        inst->synth_aux->allSoundsOff();
      }
      apply_cpu_limits(inst);
    }
    return;
  }

  if (strcmp(key, "fft_cache") == 0) {
    bool enabled = (atoi(val) != 0 || strcmp(val, "On") == 0);
    juce::dsp::fftCacheEnabled().store(enabled, std::memory_order_relaxed);
    plugin_log(enabled ? "FFT Cache enabled" : "FFT Cache disabled");
    return;
  }

  if (strcmp(key, "max_polyphony") == 0) {
    inst->max_polyphony = std::clamp(atoi(val), 1, 16);
    apply_cpu_limits(inst);
    return;
  }

  if (strcmp(key, "max_unison") == 0) {
    inst->max_unison = std::clamp(atoi(val), 1, 16);
    apply_cpu_limits(inst);
    return;
  }

  if (strcmp(key, "fx_bypass") == 0) {
    bool new_bypass = (atoi(val) != 0 || strcmp(val, "On") == 0);
    if (new_bypass != inst->fx_bypass) {
      if (new_bypass) {
        snapshot_fx_state(inst);
      }
      inst->fx_bypass = new_bypass;
      apply_fx_bypass(inst);
    }
    return;
  }

  /* Oscillator wavetable selector (osc_1_wavetable, osc_2_wavetable, osc_3_wavetable) */
  if (strcmp(key, "osc_1_wavetable") == 0 ||
      strcmp(key, "osc_2_wavetable") == 0 ||
      strcmp(key, "osc_3_wavetable") == 0) {
    int osc_idx = key[4] - '1';
    int wt = parse_wavetable_choice(val);
    inst->osc_wavetable[osc_idx] = wt;
    if (wt > 0) {
      inst->synth->applyWavetableChoice(osc_idx, wt);
      if (inst->synth_aux)
        inst->synth_aux->applyWavetableChoice(osc_idx, wt);
    }
    return;
  }

  /* LFO shape selector (lfo_1_shape, lfo_2_shape) */
  if (strcmp(key, "lfo_1_shape") == 0 || strcmp(key, "lfo_2_shape") == 0) {
    int lfo_idx = key[4] - '1';
    int sh = parse_lfo_shape_choice(val);
    inst->lfo_shape[lfo_idx] = sh;
    if (sh > 0) {
      inst->synth->applyLfoShapeChoice(lfo_idx, sh);
      if (inst->synth_aux)
        inst->synth_aux->applyLfoShapeChoice(lfo_idx, sh);
    }
    return;
  }

  /* 8-Slot Modulation Matrix (mod_0..mod_7) */
  if (strncmp(key, "mod_", 4) == 0) {
    int slot_idx = -1;
    char param_name[32] = {0};
    if (sscanf(key, "mod_%d_%31s", &slot_idx, param_name) == 2 &&
        slot_idx >= 0 && slot_idx < kNumModSlots) {
      if (strcmp(param_name, "enable") == 0) {
        inst->mod_slots[slot_idx].enabled = (atoi(val) != 0 || strcmp(val, "On") == 0);
        apply_mod_slot(inst, slot_idx);
        return;
      }
      if (strcmp(param_name, "source") == 0) {
        int s_idx = 0;
        if ((val[0] >= '0' && val[0] <= '9') || val[0] == '-') {
          s_idx = std::clamp(atoi(val), 0, kNumModSources - 1);
        } else {
          int found = find_mod_source_index(val);
          s_idx = (found >= 0) ? found : 0;
        }
        inst->mod_slots[slot_idx].source_idx = s_idx;
        apply_mod_slot(inst, slot_idx);
        return;
      }
      if (strcmp(param_name, "dest") == 0) {
        int d_idx = 0;
        if ((val[0] >= '0' && val[0] <= '9') || val[0] == '-') {
          d_idx = std::clamp(atoi(val), 0, kNumModDestinations - 1);
        } else {
          int found = find_mod_dest_index(val);
          d_idx = (found >= 0) ? found : 0;
        }
        inst->mod_slots[slot_idx].dest_idx = d_idx;
        apply_mod_slot(inst, slot_idx);
        return;
      }
      if (strcmp(param_name, "amount") == 0) {
        inst->mod_slots[slot_idx].amount = std::clamp((float)atof(val), -1.0f, 1.0f);
        apply_mod_slot(inst, slot_idx);
        return;
      }
    }
  }

  /* Generic Vial parameter setter */
  if (inst->synth->hasControl(key)) {
    float v = (float)atof(val);
    set_control_both(inst, key, v);
    return;
  }
}

static int v2_get_param(void *instance, const char *key, char *buf, int buf_len) {
  vial_instance_t *inst = (vial_instance_t *)instance;
  if (!inst || !key || !buf || buf_len < 1)
    return -1;

  if (strcmp(key, "state") == 0) {
    int offset = 0;
    float vial_vol = inst->synth->getControl("volume", 5473.0404f);
    float ui_vol = std::sqrt(std::clamp(vial_vol / 7399.4404f, 0.0f, 1.0f));
    offset += snprintf(buf + offset, buf_len - offset,
                       "{\"preset\":%d,\"octave_transpose\":%d,\"sync_bpm\":%d,\"bpm\":%.2f,\"volume\":%.4f"
                       ",\"osc_1_wavetable\":%d,\"osc_2_wavetable\":%d,\"osc_3_wavetable\":%d"
                       ",\"lfo_1_shape\":%d,\"lfo_2_shape\":%d",
                       inst->current_preset, inst->octave_transpose,
                       inst->sync_bpm ? 1 : 0, inst->bpm, ui_vol,
                       inst->osc_wavetable[0], inst->osc_wavetable[1], inst->osc_wavetable[2],
                       inst->lfo_shape[0], inst->lfo_shape[1]);

    for (int i = 0; i < kNumModSlots && offset < buf_len - 128; ++i) {
      offset += snprintf(buf + offset, buf_len - offset,
                         ",\"mod_%d_enable\":%d,\"mod_%d_source\":%d,\"mod_%d_dest\":%d,\"mod_%d_amount\":%.4f",
                         i, inst->mod_slots[i].enabled ? 1 : 0,
                         i, inst->mod_slots[i].source_idx,
                         i, inst->mod_slots[i].dest_idx,
                         i, inst->mod_slots[i].amount);
    }

    size_t num_ui_params = sizeof(kUiVialParams) / sizeof(kUiVialParams[0]);
    for (size_t i = 0; i < num_ui_params && offset < buf_len - 96; ++i) {
      const char *pname = kUiVialParams[i];
      if (inst->synth->hasControl(pname)) {
        float val = inst->synth->getControl(pname);
        offset += snprintf(buf + offset, buf_len - offset, ",\"%s\":%.4f", pname, val);
      }
    }
    offset += snprintf(buf + offset, buf_len - offset, "}");
    return offset;
  }

  if (strcmp(key, "name") == 0)
    return snprintf(buf, buf_len, "Vial");

  if (strcmp(key, "preset") == 0)
    return snprintf(buf, buf_len, "%d", inst->current_preset);

  if (strcmp(key, "preset_count") == 0)
    return snprintf(buf, buf_len, "%d", inst->preset_count);

  if (strcmp(key, "preset_name") == 0)
    return snprintf(buf, buf_len, "%s", inst->preset_name);

  if (strcmp(key, "octave_transpose") == 0)
    return snprintf(buf, buf_len, "%d", inst->octave_transpose);

  if (strcmp(key, "bpm") == 0)
    return snprintf(buf, buf_len, "%d", (int)std::round(inst->bpm));

  if (strcmp(key, "sync_bpm") == 0)
    return snprintf(buf, buf_len, "%d", inst->sync_bpm ? 1 : 0);

  if (strcmp(key, "oversampling") == 0)
    return snprintf(buf, buf_len, "%d", inst->oversampling);

  if (strcmp(key, "multi_core") == 0)
    return snprintf(buf, buf_len, "%d", inst->multi_core ? 1 : 0);

  if (strcmp(key, "fft_cache") == 0)
    return snprintf(buf, buf_len, "%d",
                    juce::dsp::fftCacheEnabled().load(std::memory_order_relaxed) ? 1 : 0);

  if (strcmp(key, "osc_1_wavetable") == 0 ||
      strcmp(key, "osc_2_wavetable") == 0 ||
      strcmp(key, "osc_3_wavetable") == 0) {
    int osc_idx = key[4] - '1';
    return snprintf(buf, buf_len, "%d", inst->osc_wavetable[osc_idx]);
  }

  if (strcmp(key, "lfo_1_shape") == 0 || strcmp(key, "lfo_2_shape") == 0) {
    int lfo_idx = key[4] - '1';
    return snprintf(buf, buf_len, "%d", inst->lfo_shape[lfo_idx]);
  }

  if (strncmp(key, "mod_", 4) == 0) {
    int slot_idx = -1;
    char param_name[32] = {0};
    if (sscanf(key, "mod_%d_%31s", &slot_idx, param_name) == 2 &&
        slot_idx >= 0 && slot_idx < kNumModSlots) {
      if (strcmp(param_name, "enable") == 0)
        return snprintf(buf, buf_len, "%d", inst->mod_slots[slot_idx].enabled ? 1 : 0);
      if (strcmp(param_name, "source") == 0)
        return snprintf(buf, buf_len, "%d", inst->mod_slots[slot_idx].source_idx);
      if (strcmp(param_name, "dest") == 0)
        return snprintf(buf, buf_len, "%d", inst->mod_slots[slot_idx].dest_idx);
      if (strcmp(param_name, "amount") == 0)
        return snprintf(buf, buf_len, "%.4f", inst->mod_slots[slot_idx].amount);
    }
  }

  if (strcmp(key, "jump_to_category") == 0) {
    int cur_cat = 0;
    for (int i = 0; i < (int)inst->categories.size(); ++i) {
      if (inst->categories[i].first_idx <= inst->current_preset)
        cur_cat = i;
      else
        break;
    }
    return snprintf(buf, buf_len, "%d", cur_cat);
  }

  if (strcmp(key, "max_polyphony") == 0)
    return snprintf(buf, buf_len, "%d", inst->max_polyphony);

  if (strcmp(key, "max_unison") == 0)
    return snprintf(buf, buf_len, "%d", inst->max_unison);

  if (strcmp(key, "fx_bypass") == 0)
    return snprintf(buf, buf_len, "%d", inst->fx_bypass ? 1 : 0);

  if (strcmp(key, "volume") == 0) {
    float vial_vol = inst->synth->getControl("volume", 5473.0404f);
    float ui_vol = std::sqrt(std::clamp(vial_vol / 7399.4404f, 0.0f, 1.0f));
    return snprintf(buf, buf_len, "%.4f", ui_vol);
  }

  if (strcmp(key, "bank_name") == 0) {
    if (inst->current_preset >= 0 && inst->current_preset < inst->preset_count) {
      return snprintf(buf, buf_len, "%s", inst->patches[inst->current_preset].category.c_str());
    }
    return snprintf(buf, buf_len, "Vial-Factory");
  }

  if (strcmp(key, "preset_list") == 0 && inst->presets_index_json) {
    int len = (int)strlen(inst->presets_index_json);
    if (len < buf_len) {
      strcpy(buf, inst->presets_index_json);
      return len;
    }
    return -1;
  }

  if (strcmp(key, "category_list") == 0) {
    std::string j = "[";
    for (size_t i = 0; i < inst->categories.size(); i++) {
      if (i > 0) j += ",";
      j += "{\"index\":" + std::to_string(i) + ",\"label\":\"" +
           json_escape(inst->categories[i].name) + "\"}";
    }
    j += "]";
    int len = (int)j.size();
    if (len < buf_len) {
      strcpy(buf, j.c_str());
      return len;
    }
    return -1;
  }

  if (strcmp(key, "ui_hierarchy") == 0 && inst->ui_hierarchy_json) {
    int len = (int)strlen(inst->ui_hierarchy_json);
    if (len < buf_len) {
      strcpy(buf, inst->ui_hierarchy_json);
      return len;
    }
    return -1;
  }

  if (strcmp(key, "chain_params") == 0 && inst->chain_params_json) {
    int len = (int)strlen(inst->chain_params_json);
    if (len < buf_len) {
      strcpy(buf, inst->chain_params_json);
      return len;
    }
    return -1;
  }

  if (strcmp(key, "all_notes_off") == 0)
    return snprintf(buf, buf_len, "0");

  /* Generic Vial parameter getter */
  if (inst->synth->hasControl(key)) {
    float val = inst->synth->getControl(key);
    if (vial::Parameters::isParameter(key)) {
      const vial::ValueDetails &details = vial::Parameters::getDetails(key);
      if (details.value_scale == vial::ValueDetails::kIndexed) {
        return snprintf(buf, buf_len, "%d", (int)std::round(val));
      }
    }
    return snprintf(buf, buf_len, "%.4f", val);
  }

  return -1;
}

static void v2_render_block(void *instance, int16_t *out_interleaved_lr, int frames) {
  vial_instance_t *inst = (vial_instance_t *)instance;
  if (!inst || !inst->synth) {
    memset(out_interleaved_lr, 0, frames * 4);
    return;
  }

  /* Thread-safe retrieval of MIDI events for both engines */
  juce::MidiBuffer local_midi;
  inst->local_midi_aux.clear();
  {
    juce::ScopedLock l(inst->midi_lock);
    local_midi.addEvents(inst->midi_queue, 0, frames, 0);
    inst->midi_queue.clear();
    if (inst->synth_aux) {
      inst->local_midi_aux.addEvents(inst->midi_queue_aux, 0, frames, 0);
      inst->midi_queue_aux.clear();
    }
  }

  /* Kick off secondary voice engine on Core 2 ONLY if it has MIDI or is awake */
  bool run_aux = inst->multi_core && inst->synth_aux && inst->worker_started &&
                 (!inst->local_midi_aux.isEmpty() || !inst->synth_aux->isSleeping());
  if (run_aux) {
    pthread_mutex_lock(&inst->worker_mutex);
    inst->worker_frames = frames;
    inst->worker_has_work = true;
    pthread_cond_signal(&inst->worker_cond);
    pthread_mutex_unlock(&inst->worker_mutex);
  }

  /* Render primary voice engine on Core 3 (SPI thread) simultaneously */
  if (inst->float_buffer.getNumSamples() < frames) {
    inst->float_buffer.setSize(2, frames, false, false, true);
  }
  inst->float_buffer.clear();
  inst->synth->process(&inst->float_buffer, local_midi, frames);

  /* Wait for Core 2 worker to finish if it was dispatched */
  if (run_aux) {
    pthread_mutex_lock(&inst->worker_mutex);
    while (inst->worker_has_work) {
      pthread_cond_wait(&inst->worker_done_cond, &inst->worker_mutex);
    }
    pthread_mutex_unlock(&inst->worker_mutex);
  }

  /* Sum stereo float outputs and interleave with clamping */
  const float *left_chan = inst->float_buffer.getReadPointer(0);
  const float *right_chan = inst->float_buffer.getReadPointer(1);
  const float *left_aux = run_aux ? inst->float_buffer_aux.getReadPointer(0) : nullptr;
  const float *right_aux = run_aux ? inst->float_buffer_aux.getReadPointer(1) : nullptr;

  for (int i = 0; i < frames; i++) {
    float left = (left_chan[i] + (left_aux ? left_aux[i] : 0.0f)) * inst->output_gain;
    float right = (right_chan[i] + (right_aux ? right_aux[i] : 0.0f)) * inst->output_gain;

    int32_t l = (int32_t)(left * 32767.0f);
    int32_t r = (int32_t)(right * 32767.0f);
    if (l > 32767) l = 32767;
    if (l < -32768) l = -32768;
    if (r > 32767) r = 32767;
    if (r < -32768) r = -32768;

    out_interleaved_lr[i * 2] = (int16_t)l;
    out_interleaved_lr[i * 2 + 1] = (int16_t)r;
  }
}

static int v2_get_error(void *instance, char *buf, int buf_len) {
  vial_instance_t *inst = (vial_instance_t *)instance;
  if (!inst || inst->error_msg[0] == '\0')
    return 0;
  return snprintf(buf, buf_len, "%s", inst->error_msg);
}

/* =====================================================================
 * Plugin API v2 export
 * ===================================================================== */
static plugin_api_v2_t g_plugin_api_v2;

extern "C" plugin_api_v2_t *move_plugin_init_v2(const host_api_v1_t *host) {
  g_host = host;

  memset(&g_plugin_api_v2, 0, sizeof(g_plugin_api_v2));
  g_plugin_api_v2.api_version = MOVE_PLUGIN_API_VERSION_2;
  g_plugin_api_v2.create_instance = v2_create_instance;
  g_plugin_api_v2.destroy_instance = v2_destroy_instance;
  g_plugin_api_v2.on_midi = v2_on_midi;
  g_plugin_api_v2.set_param = v2_set_param;
  g_plugin_api_v2.get_param = v2_get_param;
  g_plugin_api_v2.get_error = v2_get_error;
  g_plugin_api_v2.render_block = v2_render_block;

  plugin_log("Vial plugin_api_v2 initialized");
  return &g_plugin_api_v2;
}
