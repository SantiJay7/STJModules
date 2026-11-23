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
// - UI: bigger panel, labels for inputs/outputs, waveform display.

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
		RESET_INPUT,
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
	std::string sampleName_;

	double pos_ = 0.0;
	bool playing_ = false;
	float gateEnv_ = 0.f;
	float pitchVoct_ = 0.f;
	std::vector<float> pitchHistory_;

	void pushPitch(float voct) {
		if (pitchHistory_.size() >= 32)
			pitchHistory_.erase(pitchHistory_.begin());
		pitchHistory_.push_back(voct);
	}
	float pitchEst() {
		if (pitchHistory_.empty()) return 0.f;
		float sum = 0.f;
		for (float v : pitchHistory_) sum += v;
		return sum / pitchHistory_.size();
	}
	void updatePitchEstimate(const float* mix, int len, float sampleRate) {
		float v = estimatePitch(mix, len, sampleRate);
		if (v != 0.f || pitchHistory_.empty())
			pushPitch(v);
		else
			pushPitch(pitchEst());
	}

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
			sampleName_ = system::getFilename(path);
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
		sampleName_.clear();
		pos_ = 0.0;
		playing_ = false;
		gateEnv_ = 0.f;
	}

	// Simple monophonic pitch estimator (autocorrelation). Good enough for MVP;
	// harmonics will use FFT in later phases.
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
		if (inputs[RESET_INPUT].isConnected()) {
			if (trig_.process(rescale(inputs[RESET_INPUT].getVoltage(), 0.01f, 1.f, 0.f, 1.f)) && !playing_) {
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

		if (inputs[V_OCT_INPUT].isConnected()) {
			pitchVoct_ = inputs[V_OCT_INPUT].getVoltage();
			pushPitch(pitchVoct_);
		} else {
			float mixBuf[4096];
			int n = 0;
			if (inputs[AUDIO_L_INPUT].isConnected() || inputs[AUDIO_R_INPUT].isConnected()) {
				while (n < 4096) {
					float l = inputs[AUDIO_L_INPUT].getVoltage(n);
					float r = inputs[AUDIO_R_INPUT].getVoltage(n);
					mixBuf[n++] = 0.5f * (l + r);
				}
			} else if (playing_ && !samples_.empty()) {
				int frames = sampleFrames_ > 0.f ? (int)sampleFrames_ : (int)(samples_.size() / 2);
				int start = (int)pos_;
				while (n < 4096 && start + n < frames) {
					int idx = start + n;
					if (idx >= 0 && idx < frames)
						mixBuf[n] = 0.5f * (samples_[idx * 2] + samples_[idx * 2 + 1]);
					n++;
				}
			}
			updatePitchEstimate(mixBuf, n, args.sampleRate);
			pitchVoct_ = pitchEst();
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

// Direct-draw text label (same approach as BY).
struct SampleGateTextLabel : Widget {
	std::string text;
	float fontSize;
	NVGcolor color;
	SampleGateTextLabel(std::string t, float fs, NVGcolor c) : text(t), fontSize(fs), color(c) {}
	void draw(const DrawArgs& args) override {
		if (!APP->window->uiFont) return;
		nvgFontFaceId(args.vg, APP->window->uiFont->handle);
		nvgFontSize(args.vg, fontSize);
		nvgTextAlign(args.vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
		nvgFillColor(args.vg, color);
		nvgText(args.vg, 0, 0, text.c_str(), NULL);
	}
};

// Waveform/playing-position display drawn from the loaded sample.
struct SampleGateDisplay : Widget {
	SampleGate* module_;
	SampleGateDisplay(SampleGate* m) : module_(m) {
		box.size = Vec(80.f, 35.f);
	}
	void draw(const DrawArgs& args) override {
		NVGcontext* vg = args.vg;
		nvgBeginPath(vg);
		nvgRect(vg, 0, 0, box.size.x, box.size.y);
		nvgFillColor(vg, nvgRGBA(0x0f, 0x11, 0x18, 0xff));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGBA(0x3a, 0x3a, 0x4a, 0xff));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);

		SampleGate* m = module_;
		if (!m || m->samples_.empty()) {
			if (APP->window->uiFont) {
				nvgFontFaceId(vg, APP->window->uiFont->handle);
				nvgFontSize(vg, 9);
				nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
				nvgFillColor(vg, nvgRGB(0x9a, 0x9a, 0xa8));
				nvgText(vg, box.size.x / 2, box.size.y / 2, "Load WAV", NULL);
			}
			return;
		}

		int frames = m->sampleFrames_ > 0.f ? (int)m->sampleFrames_ : (int)(m->samples_.size() / 2);
		float margin = 8.f;
		float width = box.size.x - margin * 2.f;
		float height = box.size.y - margin * 2.f;
		nvgBeginPath(vg);
		for (int i = 0; i < (int)width; i++) {
			int idx = frames > 0 ? (int)((float)i / width * frames) : 0;
			idx = std::min(frames - 1, std::max(0, idx));
			float v = 0.5f * (m->samples_[idx * 2] + m->samples_[idx * 2 + 1]);
			if (v > 1.f) v = 1.f;
			if (v < -1.f) v = -1.f;
			float y = margin + height / 2.f - v * height / 2.2f;
			if (i == 0) nvgMoveTo(vg, margin, y);
			else nvgLineTo(vg, margin + i, y);
		}
		nvgStrokeColor(vg, nvgRGB(0x7a, 0xb2, 0xd8));
		nvgStrokeWidth(vg, 1.2f);
		nvgStroke(vg);

		// Playing position line.
		if (m->playing_) {
			int frames2 = frames > 0 ? frames : 1;
			float posPx = margin + (float)std::min(frames - 1, (int)m->pos_) / (float)frames2 * width;
			nvgBeginPath(vg);
			nvgMoveTo(vg, posPx, margin);
			nvgLineTo(vg, posPx, margin + height);
			nvgStrokeColor(vg, nvgRGB(0xff, 0xd1, 0x66));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
		}
	}
};

struct SampleGateWidget : ModuleWidget {
	SampleGate* module_ = NULL;
	SampleGateWidget(SampleGate* module) : ModuleWidget() {
		module_ = module;
		setModule(module);
		setPanel(APP->window->loadSvg(asset::plugin(pluginInstance, "res/SampleGate.svg")));
		box.size = Vec(270.f, 400.f);

		// BY-like 18HP layout: taller panel, inputs/outputs shifted down a full row.
		// Row 1 (y=30): 4 inputs and 2 outputs.
		addInput(createInputCentered<PJ301MPort>(Vec(30, 30), module, SampleGate::AUDIO_L_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(60, 30), module, SampleGate::AUDIO_R_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(90, 30), module, SampleGate::CLOCK_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(120, 30), module, SampleGate::RESET_INPUT));
		addOutput(createOutputCentered<PJ301MPort>(Vec(150, 30), module, SampleGate::AUDIO_OUT_L));
		addOutput(createOutputCentered<PJ301MPort>(Vec(180, 30), module, SampleGate::AUDIO_OUT_R));

		// Row 2 (y=90): V/Oct and Gate/Trigger outputs, leaving separation from bottom line.
		addInput(createInputCentered<PJ301MPort>(Vec(30, 90), module, SampleGate::V_OCT_INPUT));
		addOutput(createOutputCentered<PJ301MPort>(Vec(60, 90), module, SampleGate::V_OCT_OUT));
		addInput(createInputCentered<PJ301MPort>(Vec(90, 90), module, SampleGate::GATE_TRIG_INPUT));
		addOutput(createOutputCentered<PJ301MPort>(Vec(120, 90), module, SampleGate::GATE_OUT));

		// Controls below display (row y=350, bottom BY-like area).
		addParam(createParamCentered<RoundBlackKnob>(Vec(40, 350), module, SampleGate::LENGTH_PARAM));
		addParam(createParamCentered<RoundBlackKnob>(Vec(90, 350), module, SampleGate::LOOP_PARAM));
		addParam(createParamCentered<RoundBlackKnob>(Vec(140, 350), module, SampleGate::FREEZE_PARAM));
	}

	void draw(const DrawArgs& args) override {
		ModuleWidget::draw(args);
		NVGcontext* vg = args.vg;

		auto drawText = [&](float x, float y, const char* text, NVGcolor color, float fs = 8.f) {
			if (!APP->window->uiFont) return;
			nvgFontFaceId(vg, APP->window->uiFont->handle);
			nvgFontSize(vg, fs);
			nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
			nvgFillColor(vg, color);
			nvgText(vg, x, y, text, NULL);
		};

		// Title with underline, BY-like top area.
		drawText(135, 10, "SampleGate", nvgRGB(0xe8, 0xb3, 0x4a), 10.f);
		nvgBeginPath(vg);
		nvgRect(vg, 110, 14, 50, 2);
		nvgFillColor(vg, nvgRGB(0xe8, 0xb3, 0x4a));
		nvgFill(vg);

		// Port labels row 1 (y=42).
		drawText(30, 42, "Audio L In", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(60, 42, "Audio R In", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(90, 42, "Clock", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(120, 42, "Reset", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(150, 42, "Audio L Out", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(180, 42, "Audio R Out", nvgRGB(0xdf, 0xdf, 0xe9));

		// Port labels row 2 (y=102).
		drawText(30, 102, "V/Oct In", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(60, 102, "V/Oct Out", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(90, 102, "Gate/Trig In", nvgRGB(0xdf, 0xdf, 0xe9));
		drawText(120, 102, "Gate Out", nvgRGB(0xdf, 0xdf, 0xe9));

		// Display panel, wide and tall, well separated.
		nvgBeginPath(vg);
		nvgRect(vg, 10, 125, 250, 170);
		nvgFillColor(vg, nvgRGBA(0x0f, 0x11, 0x18, 0xff));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGB(0x3a, 0x3a, 0x4a));
		nvgStrokeWidth(vg, 1);
		nvgStroke(vg);

		SampleGate* m = module_;
		if (!m || m->samples_.empty()) {
			drawText(135, 160, "No sample loaded", nvgRGB(0x9a, 0x9a, 0xa8));
			return;
		}

		drawText(135, 155, m->sampleName_.c_str(), nvgRGB(0xdf, 0xdf, 0xe9), 7.f);

		int frames = m->sampleFrames_ > 0.f ? (int)m->sampleFrames_ : (int)(m->samples_.size() / 2);
		float margin = 8.f;
		float width = 250 - margin * 2.f;
		float height = 170 - margin * 2.f;
		nvgBeginPath(vg);
		for (int i = 0; i < (int)width; i++) {
			int idx = frames > 0 ? (int)((float)i / width * frames) : 0;
			idx = std::min(frames - 1, std::max(0, idx));
			float v = 0.5f * (m->samples_[idx * 2] + m->samples_[idx * 2 + 1]);
			if (v > 1.f) v = 1.f;
			if (v < -1.f) v = -1.f;
			float y = 125 + margin + height / 2.f - v * height / 2.2f;
			if (i == 0) nvgMoveTo(vg, 10 + margin, y);
			else nvgLineTo(vg, 10 + margin + i, y);
		}
		nvgStrokeColor(vg, nvgRGB(0x7a, 0xb2, 0xd8));
		nvgStrokeWidth(vg, 1.2f);
		nvgStroke(vg);
		if (m->playing_) {
			int frames2 = frames > 0 ? frames : 1;
			float posPx = 10 + margin + (float)std::min(frames - 1, (int)m->pos_) / (float)frames2 * width;
			nvgBeginPath(vg);
			nvgMoveTo(vg, posPx, 125 + margin);
			nvgLineTo(vg, posPx, 125 + margin + height);
			nvgStrokeColor(vg, nvgRGB(0xff, 0xd1, 0x66));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
		}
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

	SampleGateTextLabel* addLabel(const std::string& text, math::Vec pos, float fontSize, NVGcolor color) {
		SampleGateTextLabel* label = new SampleGateTextLabel(text, fontSize, color);
		label->box.pos = pos;
		addChild(label);
		return label;
	}
};

Model* modelSampleGate = createModel<SampleGate, SampleGateWidget>("SampleGate");
