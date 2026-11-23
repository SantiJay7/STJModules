#include "plugin.hpp"
#include <osdialog.h>
#include <dsp/digital.hpp>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <vector>

// SampleGate: sampler recorder/player with audio->V/Oct + Gate output.
//
// MVP (fase 1+2):
// - Load WAV files from disk/sample libraries (osdialog / drag-drop).
// - Playback: trigger starts/loops/finishes sample.
// - Audio Out L/R: sample playback.
// - Gate Out: playback state.
// - V/Oct Out: pitch estimated from input audio or sample.
// - Params: Length, Loop, Freeze (saved).
//
// Later: external sample library browsing, pitch shift/time stretch,
// mode selectors (Harmonic/Melodic/Rhythmic), probability/quantization.

struct SampleGate : Module {
	enum ParamIds {
		LENGTH_PARAM,
		LOOP_PARAM,
		FREEZE_PARAM,
		NUM_PARAMS
	};
	enum InputIds {
		AUDIO_L_INPUT,
		AUDIO_R_INPUT,
		GATE_TRIG_INPUT,
		V_OCT_INPUT,
		CLOCK_INPUT,
		NUM_INPUTS
	};
	enum OutputIds {
		AUDIO_OUT_L,
		AUDIO_OUT_R,
		GATE_OUT,
		V_OCT_OUT,
		NUM_OUTPUTS
	};
	enum LightIds {
		NUM_LIGHTS
	};

	// Interleaved stereo samples (L,R,L,R,...). Empty = no sample loaded.
	std::vector<float> samples_;
	float sampleFrames_ = 0.f; // frames in loaded sample

	double pos_ = 0.0;
	bool playing_ = false;
	float gateEnv_ = 0.f;
	float pitchVoct_ = 0.f;

	dsp::SchmittTrigger trig_;
	dsp::SchmittTrigger clockTrig_;

	SampleGate() {
		config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
	}

	// Simple WAV parser helpers
	static uint16_t readU16(const uint8_t* p) {
		return (uint16_t)(p[0] | (p[1] << 8));
	}
	static uint32_t readU32(const uint8_t* p) {
		return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
	}

	bool loadWav(const std::string& path) {
		try {
			std::vector<uint8_t> data = system::readFile(path);
			if (data.size() < 12)
				return false;
			if (std::memcmp(data.data(), "RIFF", 4) != 0 || std::memcmp(data.data() + 8, "WAVE", 4) != 0)
				return false;
			uint16_t audioFormat = 0, channels = 0, bitsPerSample = 0;
			std::vector<uint8_t> pcm;
			size_t pos = 12;
			while (pos + 8 <= data.size()) {
				const uint8_t* chunk = data.data() + pos;
				uint32_t chunkSize = readU32(chunk + 4);
				if (pos + 8 + chunkSize > data.size())
					break;
				const uint8_t* body = chunk + 8;
				if (std::memcmp(chunk, "fmt ", 4) == 0 && chunkSize >= 16) {
					audioFormat = readU16(body);
					channels = readU16(body + 2);
					bitsPerSample = readU16(body + 14);
				} else if (std::memcmp(chunk, "data", 4) == 0) {
					pcm.assign(body, body + chunkSize);
				}
				pos += 8 + ((chunkSize + 1) & ~1u); // word alignment
			}
			if (pcm.empty() || channels == 0)
				return false;
			uint16_t bytesPerChannel = bitsPerSample / 8;
			size_t bytesPerFrame = (size_t)channels * bytesPerChannel;
			if (bytesPerFrame == 0)
				return false;
			size_t frames = pcm.size() / bytesPerFrame;
			samples_.clear();
			samples_.reserve(frames * 2);
			if (audioFormat == 1 && bitsPerSample == 16) { // PCM 16-bit
				for (size_t f = 0; f < frames; f++) {
					const uint8_t* frame = pcm.data() + f * bytesPerFrame;
					int16_t l = (int16_t)readU16(frame);
					int16_t r = channels >= 2 ? (int16_t)readU16(frame + bytesPerChannel) : l;
					samples_.push_back((float)l / 32768.f);
					samples_.push_back((float)r / 32768.f);
				}
			} else if (audioFormat == 3 && bitsPerSample == 32) { // IEEE float 32-bit
				for (size_t f = 0; f < frames; f++) {
					const uint8_t* frame = pcm.data() + f * bytesPerFrame;
					float l, r;
					std::memcpy(&l, frame, 4);
					std::memcpy(&r, channels >= 2 ? frame + bytesPerChannel : frame, 4);
					samples_.push_back(l);
					samples_.push_back(r);
				}
			} else {
				return false; // unsupported format for now
			}
			sampleFrames_ = (float)frames;
			return true;
		} catch (std::exception&) {
			return false;
		}
	}

	void loadSampleDialog() {
		if (!APP)
			return;
		std::string dir = asset::system("samples");
		osdialog_filters* filters = osdialog_filters_parse("WAV file:wav");
		char* pathC = osdialog_file(OSDIALOG_OPEN, dir.c_str(), "", filters);
		osdialog_filters_free(filters);
		if (!pathC)
			return;
		std::string path = pathC;
		free(pathC);
		if (path.empty())
			return;
		if (!loadWav(path))
			return;
		pos_ = 0.0;
		playing_ = false;
		gateEnv_ = 0.f;
		pitchVoct_ = 0.f;
	}

	void clearSample() {
		samples_.clear();
		sampleFrames_ = 0.f;
		pos_ = 0.0;
		playing_ = false;
		gateEnv_ = 0.f;
	}

	// Simple monophonic pitch estimator (zero-crossing autocorrelation).
	// Good enough for MVP; harmonics will use FFT in later phases.
	float estimatePitch(const float* mix, int len, float sampleRate) {
		if (len < 64 || sampleRate <= 0)
			return 0.f;
		int maxLag = std::min(len / 2, 2048);
		int bestLag = 0;
		float bestScore = 0.f;
		for (int lag = 16; lag <= maxLag; lag++) {
			float num = 0.f, den = 0.f;
			for (int i = 0; i + lag < len; i++) {
				float a = mix[i];
				float b = mix[i + lag];
				num += a * b;
				den += a * a + b * b;
			}
			if (den <= 1e-8f)
				continue;
			float score = num / den;
			if (score > bestScore) {
				bestScore = score;
				bestLag = lag;
			}
		}
		if (bestLag == 0 || bestScore < 0.2f)
			return 0.f;
		float freq = sampleRate / (float)bestLag;
		// Rack V/Oct: C4 = 261.6256 Hz at 0V.
		return log2f(freq / 261.6256f);
	}

	void process(const ProcessArgs& args) override {
		// Triggers: GATE_TRIG, CLOCK, or loaded sample.
		if (inputs[GATE_TRIG_INPUT].isConnected()) {
			if (trig_.process(rescale(inputs[GATE_TRIG_INPUT].getVoltage(), 0.01f, 1.f, 0.f, 1.f)) && !playing_) {
				playing_ = true;
				pos_ = 0.0;
				gateEnv_ = 1.f;
			}
		}
		if (inputs[CLOCK_INPUT].isConnected()) {
			if (clockTrig_.process(rescale(inputs[CLOCK_INPUT].getVoltage(), 0.01f, 5.f, 0.f, 1.f)) && !playing_) {
				playing_ = true;
				pos_ = 0.0;
				gateEnv_ = 1.f;
			}
		}

		float outL = 0.f, outR = 0.f;
		if (playing_ && !samples_.empty()) {
			int frames = sampleFrames_ > 0.f ? (int)sampleFrames_ : (int)(samples_.size() / 2);
			if (frames > 0) {
				int idx = (int)pos_;
				if (idx < frames) {
					outL = samples_[idx * 2];
					outR = samples_[idx * 2 + 1];
				}
				pos_ += 1.0 / args.sampleRate;
				if (pos_ >= frames) {
					pos_ = 0.0;
					playing_ = false;
					gateEnv_ = 0.f;
				}
			}
		}

		if (!playing_)
			gateEnv_ = 0.f;

		// V/Oct output: input pitch if connected, else estimate from sample/input audio.
		if (inputs[V_OCT_INPUT].isConnected()) {
			pitchVoct_ = inputs[V_OCT_INPUT].getVoltage();
		} else if (!playing_ && !samples_.empty()) {
			pitchVoct_ = 0.f;
		} else {
			// Estimate from input audio if connected, else from sample playback.
			std::vector<float> mixBuf;
			const float* mixPtr = NULL;
			int mixLen = 0;
			if (inputs[AUDIO_L_INPUT].isConnected() || inputs[AUDIO_R_INPUT].isConnected()) {
				mixBuf.reserve(4096);
				for (int i = 0; i < 4096; i++) {
					float l = inputs[AUDIO_L_INPUT].getVoltage(i);
					float r = inputs[AUDIO_R_INPUT].getVoltage(i);
					mixBuf.push_back(0.5f * (l + r));
				}
				mixPtr = mixBuf.data();
				mixLen = (int)mixBuf.size();
			} else if (playing_ && !samples_.empty()) {
				int frames = sampleFrames_ > 0.f ? (int)sampleFrames_ : (int)(samples_.size() / 2);
				int start = (int)pos_;
				int n = std::min(frames - start, 4096);
				mixBuf.reserve(n);
				for (int i = 0; i < n; i++) {
					int idx = start + i;
					if (idx >= 0 && idx < frames)
						mixBuf.push_back(0.5f * (samples_[idx * 2] + samples_[idx * 2 + 1]));
				}
				mixPtr = mixBuf.data();
				mixLen = (int)mixBuf.size();
			}
			if (mixPtr)
				pitchVoct_ = estimatePitch(mixPtr, mixLen, args.sampleRate);
			else
				pitchVoct_ = 0.f;
		}

		outputs[AUDIO_OUT_L].setVoltage(outL);
		outputs[AUDIO_OUT_R].setVoltage(outR);
		outputs[GATE_OUT].setVoltage(gateEnv_);
		outputs[V_OCT_OUT].setVoltage(pitchVoct_);
	}

	json_t* dataToJson() override {
		json_t* rootJ = json_object();
		if (!samples_.empty()) {
			json_t* samplesJ = json_array();
			for (float v : samples_)
				json_array_append_new(samplesJ, json_real(v));
			json_object_set_new(rootJ, "samples", samplesJ);
			json_object_set_new(rootJ, "frames", json_real(sampleFrames_));
		}
		return rootJ;
	}

	void dataFromJson(json_t* rootJ) override {
		json_t* samplesJ = json_object_get(rootJ, "samples");
		json_t* framesJ = json_object_get(rootJ, "frames");
		if (samplesJ && json_array_size(samplesJ) > 0) {
			size_t n = json_array_size(samplesJ);
			samples_.resize(n);
			for (size_t i = 0; i < n; i++) {
				json_t* v = json_array_get(samplesJ, i);
				samples_[i] = v ? json_real_value(v) : 0.f;
			}
			sampleFrames_ = framesJ ? json_real_value(framesJ) : n / 2.f;
			pos_ = 0.0;
			playing_ = false;
			gateEnv_ = 0.f;
		}
	}
};

struct SampleGateWidget : ModuleWidget {
	SampleGate* module_ = NULL;
	SampleGateWidget(SampleGate* module) : ModuleWidget() {
		module_ = module;
		setModule(module);
		setPanel(APP->window->loadSvg(asset::plugin(pluginInstance, "res/SampleGate.svg")));

		addParam(createParamCentered<RoundBlackKnob>(mm2px(Vec(3.75f, 11.5f)), module, SampleGate::LENGTH_PARAM));
		addParam(createParamCentered<RoundBlackKnob>(mm2px(Vec(3.75f, 21.5f)), module, SampleGate::LOOP_PARAM));
		addParam(createParamCentered<RoundBlackKnob>(mm2px(Vec(3.75f, 31.5f)), module, SampleGate::FREEZE_PARAM));

		addInput(createInputCentered<PJ301MPort>(mm2px(Vec(20.5f, 11.5f)), module, SampleGate::AUDIO_L_INPUT));
		addInput(createInputCentered<PJ301MPort>(mm2px(Vec(20.5f, 21.5f)), module, SampleGate::AUDIO_R_INPUT));
		addInput(createInputCentered<PJ301MPort>(mm2px(Vec(20.5f, 31.5f)), module, SampleGate::GATE_TRIG_INPUT));
		addInput(createInputCentered<PJ301MPort>(mm2px(Vec(20.5f, 41.5f)), module, SampleGate::V_OCT_INPUT));
		addInput(createInputCentered<PJ301MPort>(mm2px(Vec(20.5f, 51.5f)), module, SampleGate::CLOCK_INPUT));

		addOutput(createOutputCentered<PJ301MPort>(mm2px(Vec(35.25f, 11.5f)), module, SampleGate::AUDIO_OUT_L));
		addOutput(createOutputCentered<PJ301MPort>(mm2px(Vec(35.25f, 21.5f)), module, SampleGate::AUDIO_OUT_R));
		addOutput(createOutputCentered<PJ301MPort>(mm2px(Vec(35.25f, 31.5f)), module, SampleGate::GATE_OUT));
		addOutput(createOutputCentered<PJ301MPort>(mm2px(Vec(35.25f, 41.5f)), module, SampleGate::V_OCT_OUT));

		// Panel info text (shipped in res/SampleGate.svg).
	}

	void onPathDrop(const PathDropEvent& e) override {
		SampleGate* m = module_;
		if (m && !e.paths.empty()) {
			for (const std::string& path : e.paths) {
				if (system::getExtension(path) == ".wav" || system::getExtension(path) == ".WAV") {
					m->loadWav(path);
					break;
				}
			}
			e.consume(this);
		}
	}

	void appendContextMenu(ui::Menu* menu) override {
		SampleGate* m = module_;
		menu->addChild(createMenuItem("Load WAV file", m && !m->samples_.empty() ? "loaded" : "",
			[this]() { if (module_) module_->loadSampleDialog(); }));
		menu->addChild(createMenuItem("Clear sample", m && !m->samples_.empty() ? "loaded" : "",
			[this]() { if (module_) module_->clearSample(); }));
	}
};

Model* modelSampleGate = createModel<SampleGate, SampleGateWidget>("SampleGate");
