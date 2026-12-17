#include "plugin.hpp"
#include "SampleGateStretch.hpp"
#include <osdialog.h>
#include <dsp/digital.hpp>
#include <dsp/fft.hpp>
#include <ui/Slider.hpp>
#include <patch.hpp>
#include <GLFW/glfw3.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <ctime>
#include <exception>
#include <functional>
#include <vector>
#include <algorithm>
#include <string>
#include <mutex>

// SampleGate 2.13.3: 18HP sampler/recorder with audio -> V/Oct + Gate.
// UI from the user's 2026-11-24 sketch. Transport buttons are toggles with
// lit rings; the Gate/CV converter modes are wired but still a work in progress.

static constexpr float SG_MAX_RECORD_SECONDS = 30.f;
// Analysis window for the pitch estimator. 4096 samples (~85 ms) keeps the
// autocorrelation resolvable for low fundamentals (sustained bass) and small
// pitch moves (semitone-scale changes) that a 1024-sample window could not.
static constexpr int SG_PITCH_WINDOW = 4096;
static constexpr int SG_PITCH_FFT = SG_PITCH_WINDOW * 2;
static constexpr int SG_PITCH_UPDATE = 1024;
// Median filter over the last estimates. Five is short enough to follow a
// melody, long enough to reject a single octave error.
static constexpr int SG_PITCH_HISTORY = 5;
// Minimum pitch move (in octaves) accepted by the continuous Melody tracking.
// ~0.6 semitone: fast waveform oscillation (FM, vibrato artifacts) is not read
// as a note change, while real intervals pass through.
static constexpr float SG_PITCH_DEADBAND = 0.05f;
// YIN pitch detection: cumulative-mean-normalized difference threshold. Lower
// is stricter (more confidence required); the fallback accepts a weaker
// minimum before declaring the frame unpitched.
static constexpr float SG_PITCH_YIN_THRESHOLD = 0.12f;
static constexpr float SG_PITCH_YIN_FALLBACK = 0.25f;
// A second, independent confidence check: the waveform at the chosen period
// must actually correlate with itself. Rejects noise that happens to produce a
// low YIN minimum.
static constexpr float SG_PITCH_MIN_CORRELATION = 0.35f;
static constexpr float SG_PITCH_MIN_HZ = 30.f;
static constexpr float SG_PITCH_MAX_HZ = 3000.f;
// Time given to the pitch estimator to settle on a new note before its pitch
// is committed to the CV template. The YIN window is ~85 ms and the median
// history needs a few updates, so 120 ms covers the transition.
static constexpr float SG_RECORD_PITCH_SETTLE = 0.12f;
static constexpr int SG_MAX_SLICES = 128;
// Fade-in/fade-out controls in the audio strip. The value is milliseconds of
// output time; zero disables the corresponding fade.
static constexpr float SG_MAX_FADE_MS = 5000.f;

// Human-readable sync length. 4 beats = 1 bar in 4/4.
static std::string sgSyncLengthName(int beats) {
	if (beats == 1) return "1 BEAT";
	if (beats == 2) return "2 BEATS";
	int bars = beats / 4;
	if (bars == 1) return "1 BAR";
	return std::to_string(bars) + " BARS";
}

// Optional recording export. The destination is a per-user preference, not a
// patch setting: it can point to an external drive and is shared by every
// SampleGate instance. Only audio captured with REC is written there; loaded
// WAV files are never copied or overwritten.
static std::string sgRecordingSettingsPath() {
	return system::join(asset::user(""), "STJModules-recordings.json");
}

static std::string sgRecordingBasePath() {
	json_error_t error;
	json_t* rootJ = json_load_file(sgRecordingSettingsPath().c_str(), 0, &error);
	if (!rootJ)
		return "";
	const char* path = json_string_value(json_object_get(rootJ, "recordingPath"));
	std::string result = path ? path : "";
	json_decref(rootJ);
	return result;
}

static bool sgSetRecordingBasePath(const std::string& path) {
	json_t* rootJ = json_object();
	json_object_set_new(rootJ, "recordingPath", json_string(path.c_str()));
	int result = json_dump_file(rootJ, sgRecordingSettingsPath().c_str(), JSON_INDENT(2));
	json_decref(rootJ);
	return result == 0;
}

static std::string sgSafeFileName(std::string name) {
	for (char& c : name) {
		unsigned char u = (unsigned char)c;
		if (!std::isalnum(u) && c != '-' && c != '_')
			c = '_';
	}
	if (name.empty())
		name = "Unsaved";
	return name;
}

static void sgAppendU16(std::vector<uint8_t>& data, uint16_t v) {
	data.push_back(v & 0xff);
	data.push_back((v >> 8) & 0xff);
}
static void sgAppendU32(std::vector<uint8_t>& data, uint32_t v) {
	data.push_back(v & 0xff);
	data.push_back((v >> 8) & 0xff);
	data.push_back((v >> 16) & 0xff);
	data.push_back((v >> 24) & 0xff);
}
static void sgAppendTag(std::vector<uint8_t>& data, const char* tag) {
	data.insert(data.end(), tag, tag + 4);
}

// Standard stereo 24-bit PCM WAV, readable by Rack and by other audio apps.
static void sgWriteRecordingWav(const std::string& path, const std::vector<float>& samples, int sampleRate) {
	if (samples.empty() || sampleRate <= 0)
		throw std::runtime_error("No audio to save");
	size_t frames = samples.size() / 2;
	uint32_t dataBytes = (uint32_t)(frames * 6); // two channels, 3 bytes each
	std::vector<uint8_t> data;
	data.reserve(44 + dataBytes);
	sgAppendTag(data, "RIFF");
	sgAppendU32(data, 36 + dataBytes);
	sgAppendTag(data, "WAVE");
	sgAppendTag(data, "fmt ");
	sgAppendU32(data, 16);
	sgAppendU16(data, 1); // PCM
	sgAppendU16(data, 2);
	sgAppendU32(data, (uint32_t)sampleRate);
	sgAppendU32(data, (uint32_t)sampleRate * 6);
	sgAppendU16(data, 6);
	sgAppendU16(data, 24);
	sgAppendTag(data, "data");
	sgAppendU32(data, dataBytes);
	for (size_t i = 0; i < frames * 2; i++) {
		float v = samples[i];
		v = v < -1.f ? -1.f : (v > 1.f ? 1.f : v);
		uint32_t u = (uint32_t)(int32_t)std::lround(v * 8388607.0);
		data.push_back(u & 0xff);
		data.push_back((u >> 8) & 0xff);
		data.push_back((u >> 16) & 0xff);
	}
	system::writeFile(path, data);
}

// Offline onset detector for Slice mode. The same fast/slow envelope idea as
// the live Groove detector is used, but with a user-controlled threshold and
// cooldown. A 3 ms look-back places the marker just before the detected rise.
static std::vector<float> sgDetectSliceMarkers(const std::vector<float>& samples, float sampleRate, float sensitivity) {
	std::vector<float> markers;
	size_t frames = samples.size() / 2;
	if (frames < 2 || sampleRate <= 0.f)
		return markers;
	markers.push_back(0.f);
	float sens = clamp(sensitivity, 0.f, 100.f) / 100.f;
	float ratio = 3.2f - 2.0f * sens;
	float absThreshold = 0.012f - 0.010f * sens;
	float cooldownSeconds = 0.090f - 0.065f * sens;
	int cooldown = 0;
	int cooldownFrames = std::max(1, (int)(cooldownSeconds * sampleRate));
	float fast = 0.f, slow = 0.f;
	float fastCoeff = 1.f - expf(-1.f / (0.0015f * sampleRate));
	float slowCoeff = 1.f - expf(-1.f / (0.080f * sampleRate));
	bool armed = true;
	float rearmRatio = 1.15f - 0.10f * sens;
	size_t minSpacing = std::max(1, (int)(cooldownSeconds * sampleRate * 0.5f));
	for (size_t i = 0; i < frames; i++) {
		float level = std::max(std::fabs(samples[i * 2]), std::fabs(samples[i * 2 + 1]));
		fast += (level - fast) * fastCoeff;
		slow += (level - slow) * slowCoeff;
		if (cooldown > 0)
			cooldown--;
		if (fast < slow * rearmRatio + 0.0015f)
			armed = true;
		if (armed && cooldown <= 0 && fast > absThreshold && fast > slow * ratio + 0.004f) {
			size_t lookBack = (size_t)(0.003f * sampleRate);
			size_t onset = i > lookBack ? i - lookBack : 0;
			if (onset + minSpacing >= frames)
				onset = frames > minSpacing + 1 ? frames - minSpacing - 1 : 0;
			float phase = (float)onset / (float)(frames - 1);
			float last = markers.empty() ? -1.f : markers.back();
			float minPhase = (float)minSpacing / (float)(frames - 1);
			if (phase > last + minPhase && markers.size() < SG_MAX_SLICES)
				markers.push_back(phase);
			armed = false;
			cooldown = cooldownFrames;
		}
	}
	return markers;
}

struct SampleGate : Module {
	enum ParamIds {
		START_PARAM,
		END_PARAM,
		REC_PARAM,
		PLAY_PARAM,
		LOOP_PARAM,
		FREEZE_PARAM,
		MODE_PARAM,
		SH_PARAM,
		PROB_PARAM,
		REVERSE_PARAM,
		NUM_PARAMS
	};
	enum InputIds {
		AUDIO_L_INPUT,
		AUDIO_R_INPUT,
		CLOCK_INPUT,
		RESET_INPUT,
		REC_TRIG_INPUT,
		PLAY_TRIG_INPUT,
		LOOP_TRIG_INPUT,
		GATE_TRIG_INPUT, // reserved hole; no longer on the panel
		V_OCT_INPUT,
		SH_INPUT,
		NUM_INPUTS
	};
	enum OutputIds {
		AUDIO_OUT_L,
		AUDIO_OUT_R,
		V_OCT_OUT,
		GATE_OUT,
		VELOCITY_OUT,
		NUM_OUTPUTS
	};
	enum LightIds {
		NUM_LIGHTS
	};

	// Interleaved stereo samples (L,R,L,R,...). Empty = no sample loaded.
	// mutex_ protects samples_ and the display state shared with the UI thread.
	std::recursive_mutex mutex_;
	std::vector<float> samples_;
	float sampleFrames_ = 0.f;
	float wavSampleRate_ = 48000.f;
	std::string sampleName_;
	std::string samplePath_;
	// Peak-normalize the sample to full scale. Non-destructive: the source
	// samples stay untouched and the gain is applied to playback, analysis and
	// the waveform, so unchecking the option restores the original audio.
	bool normalizeAudio_ = false;
	float normalizeGain_ = 1.f;
	// Audio-only fades at the beginning and end of each playback pass.
	// Stored as milliseconds of output time; zero disables the fade.
	float fadeInMs_ = 0.f;
	float fadeOutMs_ = 0.f;
	// Optional export of REC captures as WAV files referenced by the patch.
	// The actual disk write is deferred to the UI thread; only the flag and a
	// generation counter cross from the audio thread.
	bool saveRecordingWithPatch_ = false;
	bool recordingSavePending_ = false;
	uint64_t recordingGeneration_ = 0;

	// Slice engine: onset markers are normalized to the whole sample, so they
	// survive sample-rate changes and START/END edits. Detection is deferred to
	// the UI thread. The zoom/hover fields are UI-only and are not persisted.
	std::vector<float> sliceStarts_;
	float sliceSensitivity_ = 50.f;
	bool sliceEdited_ = false;
	bool sliceAnalysisPending_ = false;
	int sliceAnalysisDelayFrames_ = 0;
	int sliceLastIndex_ = -1;
	int slicePlayEvent_ = -1;
	int sliceHover_ = -1;
	int sliceDrag_ = -1;
	float audioZoom_ = 1.f;
	float audioScroll_ = 0.f;

	double pos_ = 0.0;
	bool playing_ = false;
	bool recording_ = false;
	// Playback direction, mirrored from REVERSE_PARAM each block. In reverse
	// the playhead travels from END to START; loopPhase() still advances from
	// 0 to 1 so templates and captured notes keep their musical time.
	bool reverse_ = false;
	float pitchVoct_ = 0.f;

	// Smoothed pitch history.
	float pitchHist_[SG_PITCH_HISTORY] = {};
	int pitchHistPos_ = 0;
	int pitchHistCount_ = 0;

	// Ring buffer for the pitch estimator, updated at a much lower rate than
	// the audio process loop.
	float pitchRing_[SG_PITCH_WINDOW] = {};
	int pitchRingPos_ = 0;
	int pitchRingCount_ = 0;
	int pitchUpdateCounter_ = 0;
	float pitchTarget_ = 0.f;

	// FFT scratch for the YIN detector. PFFFT requires 16-byte alignment.
	alignas(16) float pitchFftIn_[SG_PITCH_FFT] = {};
	alignas(16) float pitchFftSpec_[SG_PITCH_FFT * 2] = {};
	alignas(16) float pitchFftAcf_[SG_PITCH_FFT] = {};
	dsp::RealFFT pitchFft_{SG_PITCH_FFT};

	// Polyphonic chord detection (Harmony). Up to 4 voices.
	static constexpr int SG_MAX_CHORD_VOICES = 4;
	// Default to a single Harmony voice; the context menu can enable more.
	int chordVoices_ = 1;
	float chordVoct_[SG_MAX_CHORD_VOICES] = {};
	int chordCount_ = 0;
	float stableChordVoct_[SG_MAX_CHORD_VOICES] = {};
	int stableChordCount_ = 0;

	// Gate/CV converter state.
	float convEnv_ = 0.f;
	float fastEnv_ = 0.f;
	float slowEnv_ = 0.f;
	float shValue_ = 0.f;
	float velocity_ = 1.f;

	// CV template: recorded note events from one START/END cycle.
	// start/duration are fractions of the loop (0..1), so the template follows
	// the loop when the tempo changes. Bars are capped at 16; the event budget
	// still allows 16th notes across all 16 bars.
	static constexpr int SG_MAX_TEMPLATE_NOTES = 256;
	static constexpr int SG_MAX_TEMPLATE_BARS = 16;
	struct NoteEvent {
		float start = 0.f;
		float duration = 0.f; // musical duration until the next onset
		float gateEnd = 0.f;  // gate off time (start + configured gate duration)
		// One event per articulation. Melody/Groove use one voice; Harmony
		// stores the whole chord. Timing and gate are shared by all voices.
		int voices = 1;
		float pitch[SG_MAX_CHORD_VOICES] = {};
		// Event velocity, normalized to 0..1 (0..10 V at VELOCITY OUT).
		// Like timing and gate, it is shared by all voices in the chord.
		float velocity = 1.f;
	};
	NoteEvent template_[SG_MAX_TEMPLATE_NOTES];
	int templateNoteCount_ = 0;
	int templateBars_ = 1;
	// Captured templates follow the audio region by default. Choosing a bar
	// count in the editor makes the template an independent transport instead.
	bool templateIndependent_ = false;
	// Fallback seconds per bar when no clock is available. Captured from the
	// audio region so changing bar count preserves the notes' absolute beats.
	float templateBarSeconds_ = 2.f;
	// In Slice+Groove, pitch C0 + N semitones identifies templateSliceBase_+N.
	// This lets a region start at any slice while retaining the staircase UI.
	int templateSliceBase_ = 0;
	bool templateValid_ = false;
	bool templateSnapSemitones_ = true;
	// Temporal snap for note starts, in beats. 0 = free, 4 = 1 bar,
	// 2 = 1/2, 1 = 1/4, 0.5 = 1/8, 0.25 = 1/16, 0.125 = 1/32.
	float templateSnapBeats_ = 0.f;

	// Undo/redo history for template edits. It lives in the module instead of
	// the overlay so closing and reopening the piano roll keeps the history.
	struct TemplateSnapshot {
		int count = 0;
		bool valid = false;
		int bars = 1;
		bool independent = false;
		float barSeconds = 2.f;
		int sliceBase = 0;
		std::vector<NoteEvent> notes;
	};
	std::vector<TemplateSnapshot> undoStack_;
	std::vector<TemplateSnapshot> redoStack_;
	// Bumped whenever the template is replaced wholesale (capture, clear).
	// Stale undo entries are discarded when the revision does not match.
	int templateRevision_ = 0;
	int undoRevision_ = 0;
	static constexpr size_t SG_MAX_UNDO = 64;

	// Editor note preview: briefly overrides the CV outputs with the clicked
	// note so a patched synth sounds. It never touches the transport or the
	// template, and it expires on its own. In Harmony the clicked voice is
	// placed on channel 0 (so mono destinations hear it) while the rest of
	// the chord stays polyphonic with its gate low, which prevents a
	// polyphonic destination from collapsing every open voice onto one pitch.
	bool previewActive_ = false;
	float previewPitch_ = 0.f;
	float previewVelocity_ = 1.f;
	int previewChordVoices_ = 1;
	float previewChordPitch_[SG_MAX_CHORD_VOICES] = {};
	float previewRemaining_ = 0.f;
	float previewDelay_ = 0.f;

	// Live recorder: one START->END cycle at a time. The last complete cycle
	// is copied to template_ and is what FREEZE plays back.
	NoteEvent recordNotes_[SG_MAX_TEMPLATE_NOTES];
	int recordNoteCount_ = 0;
	int recordOpenNote_ = -1;
	// Age of the open note in seconds. The pitch is allowed to settle for the
	// first fraction of the note before it is committed to the template.
	float recordNoteAge_ = 0.f;
	bool templateCycleActive_ = false;
	// FREEZE arms a capture: the next full cycle is recorded and then frozen.
	bool freezeArmed_ = false;
	bool templateFrozen_ = false;

	// Editor-only audition loop, expressed as fractions of the START/END
	// region. It is never persisted: closing the piano roll restores normal
	// playback, even if the sample was not playing before the editor opened.
	bool auditionActive_ = false;
	float auditionStartPhase_ = 0.f;
	float auditionEndPhase_ = 1.f;

	double templatePhase_ = 0.0;
	double prevTemplatePhase_ = 0.0;
	bool templatePrevGate_ = false;
	// Held V/Oct of the template. The gate follows gateEnd, but pitches are
	// held for the whole event, exactly like the live converter does.
	float templatePitch_[SG_MAX_CHORD_VOICES] = {};
	int templateVoiceCount_ = 1;
	float templateVelocity_ = 1.f;
	int templatePrevNote_ = -1;
	// Per-note PROB evaluation for template playback: 0 = pending,
	// 1 = accepted, 2 = rejected. Reset on each loop wrap.
	uint8_t templateNoteState_[SG_MAX_TEMPLATE_NOTES] = {};
	float grooveCooldown_ = 0.f;
	bool onsetArmed_ = true;
	float grooveGateTimer_ = 0.f;
	float retrigGap_ = 0.f;
	float harmonyLockout_ = 0.f;
	float harmonyChordRefresh_ = 0.f;
	int harmonyRefreshPending_ = 0;
	bool gateOpen_ = false;
	bool gateBlocked_ = false;
	float gateHold_ = 0.f;
	bool pitchTargetSet_ = false;
	uint32_t rngState_ = 0x9e3779b9u;

	// Last Gate/CV mode seen by the audio thread; resets the converter
	// state when the cyclic mode switch moves to another mode.
	int lastMode_ = -1;

	bool wasRec_ = false, wasPlay_ = false;
	bool firstProcess_ = true;
	dsp::SchmittTrigger recTrig_, playTrig_, loopTrig_, gateTrig_, clockTrig_, resetTrig_;

	// Clock tempo detection and tempo sync.
	// clockMode_: 0 = tempo sync (varispeed), 1 = retrigger, 2 = ignore.
	int clockMode_ = 0;
	int clockSyncBeats_ = 4; // 1, 2, 4, 8, 16, 32 or 64 beats.
	int clockPpqn_ = 1;      // Pulses per quarter note coming from CLOCK.
	float clockBpm_ = 0.f;
	bool clockActive_ = false;
	bool clockHaveEdge_ = false;
	float clockPulse_ = 0.f;
	double clockSinceEdge_ = 0.0;
	double clockPeriods_[4] = {};
	int clockPeriodPos_ = 0;
	int clockPeriodCount_ = 0;
	float syncRate_ = 1.f;

	// Quantized audio recording. With Quantize Record enabled, REC arms the
	// recorder: capture starts on the next bar (time 1) of the incoming clock
	// and stops automatically after clockSyncBeats_ beats. This replaces a
	// pre-roll countdown with a musically aligned start and length.
	bool quantizeRecord_ = false;
	bool recordWaitBar_ = false;
	bool recordQuantized_ = false;
	int recordPulseCount_ = 0;
	int recordPulseTarget_ = 0;
	// A RESET that lands while the clock is already high is itself the
	// downbeat (Clocked holds its outputs high at time 1). A rising edge in
	// that same sample belongs to the same downbeat and is not a pulse.
	bool recordSkipEdge_ = false;
	// Clock pulses within the current bar. 0 means the next edge is time 1.
	int clockBarPulse_ = 0;

	// Time-stretch playback. 0 = tape/varispeed, 1 = WSOLA, 2 = phase vocoder
	// (disabled), 3 = Slice (continuous audio with slice-driven onsets).
	int stretchMode_ = 0;
	SGStretcher stretcher_;
	bool stretchNeedsReset_ = true;
	bool freezeWasOn_ = false;
	int stretchLastMode_ = -1;
	int stretchLastS_ = -1;
	int stretchLastE_ = -1;
	bool stretchLastLoop_ = false;
	float stretchLastR_ = 0.f;
	bool stretchLastReverse_ = false;

	// Gate/CV converter output gate length. 0 = envelope follow, >0 = fixed
	// trigger/gate duration in seconds.
	float gateDuration_ = 0.012f;

	// Pitch sensitivity, 0..100 %. 0 = Stable (median of 5), 100 = Fast (1).
	// New modules default to the fastest response; saved patches keep theirs.
	float pitchSensitivity_ = 100.f;
	int pitchHistoryLen() {
		int n = 5 - (int)std::floor(pitchSensitivity_ / 25.f);
		return clamp(n, 1, 5);
	}

	SampleGate() {
		config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
		configParam(START_PARAM, 0.f, 1.f, 0.f, "Sample start", "%", 0.f, 100.f);
		configParam(END_PARAM, 0.f, 1.f, 1.f, "Sample end", "%", 0.f, 100.f);
		configSwitch(REC_PARAM, 0.f, 1.f, 0.f, "Record", {"Off", "On"});
		configSwitch(PLAY_PARAM, 0.f, 1.f, 0.f, "Play", {"Off", "On"});
		configSwitch(LOOP_PARAM, 0.f, 1.f, 0.f, "Loop", {"Off", "On"});
		configSwitch(FREEZE_PARAM, 0.f, 1.f, 0.f, "Freeze", {"Off", "On"});
		configSwitch(MODE_PARAM, 0.f, 2.f, 0.f, "Gate/CV mode", {"Melody", "Harmony", "Groove"});
		configParam(PROB_PARAM, 0.f, 1.f, 1.f, "Gate probability", "%", 0.f, 100.f);
		configSwitch(REVERSE_PARAM, 0.f, 1.f, 0.f, "Reverse playback", {"Off", "On"});

		configInput(SH_INPUT, "Sample & hold");

		configInput(AUDIO_L_INPUT, "Audio left");
		configInput(AUDIO_R_INPUT, "Audio right");
		configInput(CLOCK_INPUT, "Clock");
		configInput(RESET_INPUT, "Reset");
		configInput(REC_TRIG_INPUT, "Record trigger");
		configInput(PLAY_TRIG_INPUT, "Play trigger");
		configInput(LOOP_TRIG_INPUT, "Loop trigger");
		configInput(GATE_TRIG_INPUT, "Gate");
		configInput(V_OCT_INPUT, "Transpose");

		configOutput(AUDIO_OUT_L, "Audio left");
		configOutput(AUDIO_OUT_R, "Audio right");
		configOutput(V_OCT_OUT, "V/Oct");
		configOutput(GATE_OUT, "Gate");
		configOutput(VELOCITY_OUT, "Velocity");
	}

	bool paramOn(int id) { return params[id].getValue() > 0.5f; }
	void setParam(int id, float v) { params[id].setValue(v); }

	void resetClockTracking() {
		clockBpm_ = 0.f;
		clockActive_ = false;
		clockHaveEdge_ = false;
		clockPulse_ = 0.f;
		clockSinceEdge_ = 0.0;
		clockPeriodPos_ = 0;
		clockPeriodCount_ = 0;
		clockBarPulse_ = 0;
	}

	double clockMedianPeriod() {
		int count = clockPeriodCount_;
		if (count <= 0)
			return 0.0;
		if (count > 4)
			count = 4;
		double a[4] = {clockPeriods_[0], clockPeriods_[1], clockPeriods_[2], clockPeriods_[3]};
		// Fixed 4-element sorting network; unused slots go to the end.
		if (count < 2) a[1] = 1e9;
		if (count < 3) a[2] = 1e9;
		if (count < 4) a[3] = 1e9;
		if (a[0] > a[1]) std::swap(a[0], a[1]);
		if (a[2] > a[3]) std::swap(a[2], a[3]);
		if (a[0] > a[2]) std::swap(a[0], a[2]);
		if (a[1] > a[3]) std::swap(a[1], a[3]);
		if (a[1] > a[2]) std::swap(a[1], a[2]);
		if (count == 1) return a[0];
		if (count == 2) return 0.5 * (a[0] + a[1]);
		if (count == 3) return a[1];
		return 0.5 * (a[1] + a[2]);
	}

	bool clockSyncActive() {
		return clockMode_ == 0 && inputs[CLOCK_INPUT].isConnected() && clockBpm_ > 0.f;
	}

	// Playback rate multiplier needed to fit the selected region into
	// clockSyncBeats_ beats. >1 plays faster (higher pitch), <1 slower.
	float clockSyncRatio() {
		if (!clockSyncActive())
			return 1.f;
		int f = frames();
		if (f <= 0)
			return 1.f;
		int s = startFrame();
		int e = endFrameClamped();
		double regionFrames = (double)(e - s);
		if (regionFrames <= 0.0 || wavSampleRate_ <= 0.f)
			return 1.f;
		double natural = regionFrames / (double)wavSampleRate_;
		double target = (60.0 / (double)clockBpm_) * (double)std::max(1, clockSyncBeats_);
		if (target <= 0.0)
			return 1.f;
		return clampF((float)(natural / target), 0.125f, 8.f);
	}

	bool hasSample() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		return !samples_.empty();
	}

	int frames() {
		int n = (int)(samples_.size() / 2);
		int f = sampleFrames_ > 0.f ? (int)sampleFrames_ : n;
		if (f > n) f = n;
		return f;
	}
	int startFrame() {
		int f = frames();
		if (f <= 0) return 0;
		int i = (int)(params[START_PARAM].getValue() * (float)(f - 1));
		if (i < 0) i = 0;
		if (i >= f) i = f - 1;
		return i;
	}
	int endFrame() {
		int f = frames();
		if (f <= 0) return 0;
		int i = (int)(params[END_PARAM].getValue() * (float)f);
		if (i < 1) i = 1;
		if (i > f) i = f;
		return i;
	}
	int endFrameClamped() {
		int f = frames();
		int s = startFrame();
		int e = endFrame();
		if (e <= s) e = std::min(f, s + 1);
		return e;
	}

	double regionSeconds() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (wavSampleRate_ <= 0.f)
			return 0.0;
		int f = frames();
		if (f <= 0)
			return 0.0;
		int s = startFrame();
		int e = endFrameClamped();
		return (double)(e - s) / (double)wavSampleRate_;
	}

	static float clampF(float x, float lo, float hi) {
		return x < lo ? lo : (x > hi ? hi : x);
	}

	void resetMarkers() {
		setParam(START_PARAM, 0.f);
		setParam(END_PARAM, 1.f);
	}

	void resetConverter() {
		slicePlayEvent_ = -1;
		convEnv_ = fastEnv_ = slowEnv_ = 0.f;
		grooveCooldown_ = 0.f;
		onsetArmed_ = true;
		grooveGateTimer_ = 0.f;
		retrigGap_ = 0.f;
		harmonyLockout_ = 0.f;
		harmonyChordRefresh_ = 0.f;
		harmonyRefreshPending_ = 0;
		gateOpen_ = false;
		gateBlocked_ = false;
		gateHold_ = 0.f;
		pitchTarget_ = 0.f;
		pitchTargetSet_ = false;
		velocity_ = 1.f;
		chordCount_ = 0;
		for (int i = 0; i < SG_MAX_CHORD_VOICES; i++)
			chordVoct_[i] = 0.f;
		stableChordCount_ = 0;
		for (int i = 0; i < SG_MAX_CHORD_VOICES; i++)
			stableChordVoct_[i] = 0.f;
	}

	void clearTemplate() {
		templateRevision_++;
		previewActive_ = false;
		previewRemaining_ = 0.f;
		previewDelay_ = 0.f;
		templateValid_ = false;
		templateNoteCount_ = 0;
		templateBars_ = 1;
		templateIndependent_ = false;
		templateBarSeconds_ = 2.f;
		templateSliceBase_ = 0;
		templatePhase_ = 0.0;
		templatePrevGate_ = false;
		templateVoiceCount_ = 1;
		templateVelocity_ = 1.f;
		for (int i = 0; i < SG_MAX_CHORD_VOICES; i++)
			templatePitch_[i] = 0.f;
		templatePrevNote_ = -1;
		slicePlayEvent_ = -1;
		templateCycleActive_ = false;
		recordNoteCount_ = 0;
		recordOpenNote_ = -1;
		for (int i = 0; i < SG_MAX_TEMPLATE_NOTES; i++)
			template_[i] = NoteEvent();
	}

	// Bars spanned by the START/END region, capped at 16 so the corrector
	// stays readable. With a clock, one bar = 4 beats at the detected BPM;
	// without a clock, use 120 BPM as reference.
	int computeTemplateBars() {
		double seconds = regionSeconds();
		if (seconds <= 0.0)
			return 1;
		double secondsPerBar;
		if (clockMode_ == 0 && clockBpm_ > 0.f && clockActive_)
			secondsPerBar = (60.0 / (double)clockBpm_) * 4.0;
		else
			secondsPerBar = 2.0; // 120 BPM => 0.5 s per beat, 2 s per bar
		int bars = (int)std::max(1.0, std::round(seconds / secondsPerBar));
		return std::min(SG_MAX_TEMPLATE_BARS, bars);
	}

	double currentTemplateBarSeconds() {
		// An independent template still follows the DAW clock when available,
		// including Rack's held tempo when the clock stops. Without a clock,
		// the captured region supplies a stable musical reference.
		if (clockMode_ == 0 && inputs[CLOCK_INPUT].isConnected() && clockBpm_ > 0.f)
			return (60.0 / (double)clockBpm_) * 4.0;
		return (double)clampF(templateBarSeconds_, 0.05f, 60.f);
	}

	double templateLengthSeconds() {
		if (templateIndependent_)
			return currentTemplateBarSeconds() * (double)std::max(1, templateBars_);
		double seconds = regionSeconds();
		// Linked Slice playback follows the clock ratio just like Tape. The
		// individual slices in Groove still play at their natural pitch; only
		// the event timing speeds up or slows down.
		if (stretchMode_ == SGStretcher::SLICE && syncRate_ > 0.001)
			seconds /= (double)syncRate_;
		return seconds;
	}

	// Real duration of one playback pass, matching the engine that is
	// currently producing audio. Slice+Groove follows its pattern length;
	// Tape, WSOLA and plain Slice follow the START/END region after clock
	// sync. Used by both the fade envelope and its waveform overlay.
	double fadePassSeconds() {
		int mode = clamp((int)std::lround(params[MODE_PARAM].getValue()), 0, 2);
		if (stretchMode_ == SGStretcher::SLICE && templateFrozen_ && templateValid_ &&
				templateNoteCount_ > 0 && mode == 2)
			return templateLengthSeconds();
		if (wavSampleRate_ <= 0.f || syncRate_ <= 0.f)
			return 0.0;
		return regionSeconds() / (double)syncRate_;
	}

	void resetTemplateNoteStates() {
		templatePrevNote_ = -1;
		sliceLastIndex_ = -1;
		slicePlayEvent_ = -1;
		prevTemplatePhase_ = templateIndependent_ ? templatePhase_ : loopPhase(pos_);
		for (int i = 0; i < SG_MAX_TEMPLATE_NOTES; i++)
			templateNoteState_[i] = 0;
	}

	// Change the number of bars without changing any note's position in beats.
	// Growing adds empty bars at the end; shrinking drops events beyond the new
	// end and clips a final crossing event. The whole operation is one undo step.
	void setTemplateBars(int newBars, bool independent) {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		newBars = clamp(newBars, 1, SG_MAX_TEMPLATE_BARS);
		if (newBars == templateBars_ && independent == templateIndependent_)
			return;
		pushUndoSnapshot();
		int oldBars = std::max(1, templateBars_);
		float ratio = (float)oldBars / (float)newBars;
		int out = 0;
		for (int i = 0; i < templateNoteCount_; i++) {
			NoteEvent ev = template_[i];
			ev.start *= ratio;
			ev.duration *= ratio;
			ev.gateEnd *= ratio;
			if (ev.start >= 1.f - 1e-6f)
				continue;
			ev.duration = std::min(ev.duration, 1.f - ev.start);
			if (ev.duration < 0.0005f)
				continue;
			ev.gateEnd = clampF(ev.gateEnd, ev.start + 0.0005f, ev.start + ev.duration);
			template_[out++] = ev;
		}
		templateNoteCount_ = out;
		templateValid_ = out > 0;
		templateBars_ = newBars;
		templateIndependent_ = independent;
		if (independent) {
			templatePhase_ = std::fmod(std::max(0.0, templatePhase_) * (double)ratio, 1.0);
			if (templatePhase_ < 0.0)
				templatePhase_ += 1.0;
		} else {
			double seconds = regionSeconds();
			if (seconds > 0.0)
				templateBarSeconds_ = clampF((float)(seconds / newBars), 0.05f, 60.f);
			templatePhase_ = loopPhase(pos_);
		}
		resetTemplateNoteStates();
	}

	void linkTemplateToAudio() {
		setTemplateBars(computeTemplateBars(), false);
	}

	// Frozen Slice+Groove playback: the template is the audio sequencer. The
	// event position selects when to play and its staircase pitch selects which
	// source slice to jump to. Each slice runs at natural rate and never reads
	// beyond its own original end marker.
	bool renderSliceSequence(float& outL, float& outR, float dt) {
		bool audition = auditionActive_ && templateFrozen_ && !samples_.empty();
		int mode = clamp((int)std::lround(params[MODE_PARAM].getValue()), 0, 2);
		if (stretchMode_ != SGStretcher::SLICE || mode != 2 || !templateFrozen_ ||
				!templateValid_ || templateNoteCount_ <= 0 || !(playing_ || audition))
			return false;
		outL = outR = 0.f;
		double length = templateLengthSeconds();
		if (length <= 0.0)
			return true;
		templatePhase_ += dt / length;
		bool wrapped = templatePhase_ >= 1.0;
		if (wrapped) {
			if (!paramOn(LOOP_PARAM) && !audition) {
				playing_ = false;
				setParam(PLAY_PARAM, 0.f);
				templatePhase_ = 0.0;
				slicePlayEvent_ = -1;
				pos_ = (double)startFrame();
				return true;
			}
			templatePhase_ = std::fmod(templatePhase_, 1.0);
		}
		float phase = (float)templatePhase_;
		int current = -1;
		for (int i = 0; i < templateNoteCount_; i++) {
			const NoteEvent& ev = template_[i];
			if (phase >= ev.start && phase < ev.start + ev.duration) {
				current = i;
				break;
			}
		}
		if (current < 0) {
			slicePlayEvent_ = -1;
			return true;
		}
		const NoteEvent& ev = template_[current];
		int localSlice = (int)std::lround((ev.pitch[0] + 4.f) * 12.f);
		int slice = templateSliceBase_ + localSlice;
		if (slice < 0 || slice >= (int)sliceStarts_.size()) {
			slicePlayEvent_ = current;
			return true;
		}
		double sliceStart = (double)sliceStarts_[slice] * (double)(frames() - 1);
		double sliceEnd = slice + 1 < (int)sliceStarts_.size()
			? (double)sliceStarts_[slice + 1] * (double)(frames() - 1)
			: (double)frames();
		if (current != slicePlayEvent_ || wrapped) {
			pos_ = reverse_ ? sliceEnd - 1.0 : sliceStart;
			slicePlayEvent_ = current;
		}
		if (pos_ < sliceStart || pos_ >= sliceEnd)
			return true;
		int i0 = clamp((int)std::floor(pos_), 0, frames() - 1);
		int i1 = clamp(i0 + 1, 0, std::max(i0, (int)sliceEnd - 1));
		float frac = clampF((float)(pos_ - std::floor(pos_)), 0.f, 1.f);
		outL = (samples_[i0 * 2] * (1.f - frac) + samples_[i1 * 2] * frac) * 5.f;
		outR = (samples_[i0 * 2 + 1] * (1.f - frac) + samples_[i1 * 2 + 1] * frac) * 5.f;
		double rate = (double)wavSampleRate_ * (double)dt;
		pos_ += reverse_ ? -rate : rate;
		return true;
	}

	// Start a fresh recording cycle when playback crosses START.
	void beginTemplateCycle() {
		templateBars_ = computeTemplateBars();
		recordNoteCount_ = 0;
		recordOpenNote_ = -1;
		recordNoteAge_ = 0.f;
		templateCycleActive_ = true;
	}

	double loopPhase(double pos) {
		int s = startFrame();
		int e = endFrameClamped();
		double span = (double)(e - s);
		if (span <= 0.0)
			return 0.0;
		// Reverse playback runs from END to START, but the template timeline
		// must still advance forwards: its first event belongs at time zero.
		double elapsed = reverse_ ? ((double)(e - 1) - pos) : (pos - (double)s);
		return clampF(elapsed / span, 0.0, 1.0);
	}

	// Smooth fade curve: zero slope at both ends, so a fade starts and reaches
	// full level without a visible corner in the envelope.
	static float fadeCurve(float t) {
		if (t <= 0.f)
			return 0.f;
		if (t >= 1.f)
			return 1.f;
		return 0.5f - 0.5f * std::cos((float)M_PI * t);
	}

	// progress: 0 at the beginning of the pass, 1 at its end. passSeconds is
	// the real duration of the pass after clock sync and engine mode, so the
	// fade times stay in wall-clock milliseconds regardless of sample rate or
	// playback speed.
	float fadeGain(double progress, double passSeconds) const {
		if (passSeconds <= 0.0)
			return 1.f;
		float gain = 1.f;
		if (fadeInMs_ > 0.f) {
			double t = progress * passSeconds / ((double)fadeInMs_ * 0.001);
			gain *= fadeCurve((float)t);
		}
		if (fadeOutMs_ > 0.f) {
			double t = (1.0 - progress) * passSeconds / ((double)fadeOutMs_ * 0.001);
			gain *= fadeCurve((float)t);
		}
		return gain;
	}

	// Progress of the playhead inside the current region. Reverse playback
	// starts at END and ends at START, so the fade labels follow the audible
	// direction rather than the sample coordinates.
	double playbackProgress(double pos, int s, int e) const {
		if (e <= s)
			return 0.0;
		double progress = reverse_ ? ((double)(e - 1) - pos) : (pos - (double)s);
		progress /= (double)(e - s);
		if (progress < 0.0) return 0.0;
		if (progress > 1.0) return 1.0;
		return progress;
	}

	void closeRecordNoteAtPhase(double phase) {
		if (recordOpenNote_ < 0)
			return;
		NoteEvent& ev = recordNotes_[recordOpenNote_];
		// Do not re-read the pitch here: at the next onset the estimator is
		// already transitioning. The settle updates in process() keep the last
		// good estimate of this note.
		ev.duration = std::max(0.f, (float)(phase - (double)ev.start));
		if (ev.gateEnd <= 0.f)
			ev.gateEnd = ev.start + ev.duration;
		recordOpenNote_ = -1;
	}
	void closeRecordNote(double pos) {
		closeRecordNoteAtPhase(loopPhase(pos));
	}

	// Copy the pitches heard by the live converter into one template event.
	// Harmony uses the stabilized chord when available; the monophonic pitch
	// is only a fallback for the very first analysis frames.
	void captureEventPitches(NoteEvent& ev, float monoPitch) {
		int mode = clamp((int)std::lround(params[MODE_PARAM].getValue()), 0, 2);
		if (mode == 1) {
			const float* src = stableChordCount_ > 0 ? stableChordVoct_ : chordVoct_;
			int count = stableChordCount_ > 0 ? stableChordCount_ : chordCount_;
			if (count > 0) {
				ev.voices = std::max(1, std::min(count, SG_MAX_CHORD_VOICES));
				for (int v = 0; v < ev.voices; v++)
					ev.pitch[v] = src[v];
				return;
			}
		}
		ev.voices = 1;
		ev.pitch[0] = monoPitch;
		for (int v = 1; v < SG_MAX_CHORD_VOICES; v++)
			ev.pitch[v] = 0.f;
	}

	// Envelope gates are not a fixed length: store the moment the live gate
	// really closed. Without this the template would stay open until the next
	// note and FREEZE playback would sound legato where the live converter
	// released each note.
	void recordEnvelopeGateEnd(double pos) {
		if (recordOpenNote_ < 0)
			return;
		NoteEvent& ev = recordNotes_[recordOpenNote_];
		if (ev.gateEnd > 0.f)
			return;
		double phase = loopPhase(pos);
		if (phase > (double)ev.start + 1e-6)
			ev.gateEnd = clampF((float)phase, 0.f, 1.f);
	}

	// The live converter inserts a short gate-low gap on a legato onset so an
	// ADSR retriggers even when the envelope never reached zero. Put the end of
	// the previous template gate just before the new onset so frozen playback
	// has the same re-articulation edge. The gap is 5 ms of real time, like
	// retrigGap_ below.
	void recordEnvelopeRetrigger(double pos) {
		if (recordOpenNote_ < 0)
			return;
		NoteEvent& ev = recordNotes_[recordOpenNote_];
		if (ev.gateEnd > 0.f)
			return;
		double phase = loopPhase(pos);
		double loopSec = regionSeconds();
		if (loopSec > 0.0)
			phase -= 0.005 / loopSec;
		if (phase <= (double)ev.start + 1e-6)
			phase = loopPhase(pos);
		ev.gateEnd = clampF((float)phase, 0.f, 1.f);
	}

	void recordTemplateOnset(double pos, float pitch) {
		if (!templateCycleActive_)
			return;
		closeRecordNote(pos);
		if (recordNoteCount_ >= SG_MAX_TEMPLATE_NOTES)
			return;
		NoteEvent& ev = recordNotes_[recordNoteCount_++];
		ev = NoteEvent();
		ev.start = (float)loopPhase(pos);
		ev.duration = 0.f;
		ev.velocity = velocity_;
		captureEventPitches(ev, pitch);
		// Melody Envelope follows the live level, so its gate end is stored
		// when the gate closes. The other modes always emit a pulse: Harmony
		// and Groove use the 12 ms default even when the menu shows Envelope.
		int recMode = clamp((int)std::lround(params[MODE_PARAM].getValue()), 0, 2);
		bool envelope = recMode == 0 && gateDuration_ <= 0.f;
		double loopSec = regionSeconds();
		if (!envelope && loopSec > 0.0) {
			float gateSec = gateDuration_ > 0.f ? gateDuration_ : 0.012f;
			ev.gateEnd = clampF(ev.start + (float)(gateSec / loopSec), 0.f, 1.f);
		} else {
			ev.gateEnd = 0.f;
		}
		recordOpenNote_ = recordNoteCount_ - 1;
		recordNoteAge_ = 0.f;
	}

	// Slice+Groove does not need a realtime gate recording: each marker in the
	// START/END region becomes one staircase event. C0 + N semitones selects
	// slice templateSliceBase_ + N when the frozen template drives the audio.
	void buildGrooveSliceTemplate() {
		templateCycleActive_ = false;
		recordOpenNote_ = -1;
		templateNoteCount_ = 0;
		templateSliceBase_ = 0;
		int f = frames();
		if (f < 2 || sliceStarts_.empty()) {
			templateValid_ = false;
			return;
		}
		int s = startFrame();
		int e = endFrameClamped();
		float regionStart = (float)s / (float)(f - 1);
		float regionEnd = (float)e / (float)(f - 1);
		float regionSpan = regionEnd - regionStart;
		if (regionSpan <= 0.f) {
			templateValid_ = false;
			return;
		}
		int first = (int)(std::lower_bound(sliceStarts_.begin(), sliceStarts_.end(), regionStart) - sliceStarts_.begin());
		int out = 0;
		const int maxStaircase = 96; // C0 through the editor's eight octaves.
		for (int i = first; i < (int)sliceStarts_.size() && out < maxStaircase; i++) {
			float marker = sliceStarts_[i];
			if (marker >= regionEnd)
				break;
			NoteEvent ev;
			ev.start = clampF((marker - regionStart) / regionSpan, 0.f, 1.f);
			ev.voices = 1;
			ev.pitch[0] = -4.f + (float)out / 12.f;
			ev.velocity = 1.f;
			template_[out++] = ev;
		}
		templateSliceBase_ = first;
		templateNoteCount_ = out;
		for (int i = 0; i < out; i++) {
			float next = i + 1 < out ? template_[i + 1].start : 1.f;
			template_[i].duration = std::max(0.0005f, next - template_[i].start);
			template_[i].gateEnd = next;
		}
		templateValid_ = out > 0;
		templateIndependent_ = false;
		double seconds = regionSeconds();
		if (seconds > 0.0)
			templateBarSeconds_ = clampF((float)(seconds / std::max(1, templateBars_)), 0.05f, 60.f);
		templatePhase_ = 0.0;
		templatePrevGate_ = false;
		resetTemplateNoteStates();
	}

	// Finish the cycle at END: close the last note and publish it as the
	// template that FREEZE will play back. Every note start produced by the
	// live converter is kept: repeated notes at the same pitch must not be
	// merged, because the live gate re-triggers on each of them.
	void endTemplateCycle() {
		if (!templateCycleActive_)
			return;
		int mode = clamp((int)std::lround(params[MODE_PARAM].getValue()), 0, 2);
		if (stretchMode_ == SGStretcher::SLICE && mode == 2) {
			buildGrooveSliceTemplate();
			return;
		}
		closeRecordNoteAtPhase(1.0);
		templateCycleActive_ = false;
		recordOpenNote_ = -1;
		// Drop ghost micro-notes from detector noise. The threshold is in
		// milliseconds, not a loop fraction, so it behaves the same in short
		// and long loops. 5 ms is far below any musical note.
		double loopSec = regionSeconds();
		float minDur = loopSec > 0.0 ? (float)(0.005 / loopSec) : 0.0001f;
		minDur = clampF(minDur, 0.0001f, 0.01f);
		int n = 0;
		for (int i = 0; i < recordNoteCount_; i++) {
			if (recordNotes_[i].duration <= minDur)
				continue;
			template_[n++] = recordNotes_[i];
		}
		templateNoteCount_ = n;
		// Gates must never overlap the next onset. If the configured gate is
		// longer than the note spacing, clamp it to the next note start so the
		// playback re-triggers exactly where the live converter did.
		// Apply the editor's semitone setting to the final settled pitches as
		// well. Otherwise a captured C-20 cents appears below the C row even
		// though pitch snapping is enabled for subsequent edits.
		if (templateSnapSemitones_) {
			for (int i = 0; i < templateNoteCount_; i++) {
				for (int v = 0; v < template_[i].voices; v++)
					template_[i].pitch[v] = std::round(template_[i].pitch[v] * 12.f) / 12.f;
			}
		}
		for (int i = 0; i < templateNoteCount_; i++) {
			float nextStart = (i + 1 < templateNoteCount_) ? template_[i + 1].start : 1.0f;
			if (nextStart < template_[i].start)
				nextStart = template_[i].start;
			template_[i].duration = std::max(0.f, nextStart - template_[i].start);
			if (template_[i].gateEnd > nextStart || template_[i].gateEnd <= template_[i].start)
				template_[i].gateEnd = nextStart;
		}
		templateValid_ = templateNoteCount_ > 0;
		templateIndependent_ = false;
		double capturedSeconds = regionSeconds();
		if (capturedSeconds > 0.0)
			templateBarSeconds_ = clampF((float)(capturedSeconds / std::max(1, templateBars_)), 0.05f, 60.f);
		templatePhase_ = 0.0;
		templatePrevGate_ = false;
	}

	// Called when playback reaches the end of the current direction (END in
	// forward playback, START in reverse). With FREEZE off it publishes the
	// cycle that just ended and starts a new one. With FREEZE armed it waits
	// for the next cycle boundary to begin the capture, then freezes at the
	// following boundary so the whole cycle is always recorded, regardless of
	// when the button was pressed.
	void handleLoopWrap(bool willLoop) {
		if (stretchMode_ == SGStretcher::SLICE)
			sliceLastIndex_ = -1;
		if (!paramOn(FREEZE_PARAM)) {
			endTemplateCycle();
			if (willLoop)
				beginTemplateCycle();
		} else if (freezeArmed_) {
			if (templateCycleActive_) {
				endTemplateCycle();
				templateFrozen_ = true;
				templateRevision_++;
				freezeArmed_ = false;
				templatePrevGate_ = false;
				templatePrevNote_ = -1;
				prevTemplatePhase_ = 0.0;
				for (int i = 0; i < SG_MAX_TEMPLATE_NOTES; i++)
					templateNoteState_[i] = 0;
			} else if (willLoop) {
				beginTemplateCycle();
			}
		}
	}

	float random01() {
		rngState_ = rngState_ * 1664525u + 1013904223u;
		return (float)(rngState_ >> 8) * (1.f / 16777216.f);
	}

	void pushPitch(float voct) {
		pitchHist_[pitchHistPos_] = voct;
		pitchHistPos_ = (pitchHistPos_ + 1) % SG_PITCH_HISTORY;
		if (pitchHistCount_ < SG_PITCH_HISTORY) pitchHistCount_++;
	}
	float pitchEst() {
		if (pitchHistCount_ <= 0) return 0.f;
		float vals[SG_PITCH_HISTORY];
		int count = std::min(pitchHistCount_, pitchHistoryLen());
		// Take the most recent estimates in ring order.
		for (int i = 0; i < count; i++)
			vals[i] = pitchHist_[(pitchHistPos_ - count + i + SG_PITCH_HISTORY) % SG_PITCH_HISTORY];
		// Small fixed-size insertion sort; also avoids optimizer warnings
		// from std::sort's unguarded internals on a five-element array.
		for (int i = 1; i < count; i++) {
			float v = vals[i];
			int j = i - 1;
			while (j >= 0 && vals[j] > v) {
				vals[j + 1] = vals[j];
				j--;
			}
			vals[j + 1] = v;
		}
		if (count & 1)
			return vals[count / 2];
		return 0.5f * (vals[count / 2 - 1] + vals[count / 2]);
	}
	void resetPitchTracking() {
		pitchHistPos_ = 0;
		pitchHistCount_ = 0;
		pitchRingPos_ = 0;
		pitchRingCount_ = 0;
		pitchUpdateCounter_ = 0;
		pitchVoct_ = 0.f;
	}

	void startRecording(float sampleRate) {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (recording_) return;
		recordingGeneration_++;
		recordingSavePending_ = false;
		sliceStarts_.clear();
		sliceEdited_ = false;
		sliceAnalysisPending_ = false;
		sliceLastIndex_ = -1;
		samples_.clear();
		size_t maxFrames = (size_t)(SG_MAX_RECORD_SECONDS * sampleRate);
		if (maxFrames > 0) samples_.reserve(maxFrames * 2);
		sampleFrames_ = 0.f;
		normalizeGain_ = 1.f;
		sampleName_ = "Recording...";
		samplePath_.clear();
		wavSampleRate_ = sampleRate;
		pos_ = 0.0;
		playing_ = false;
		recording_ = true;
		resetMarkers();
		resetPitchTracking();
		resetConverter();
	}
	void beginQuantizedRecording(float sampleRate) {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		startRecording(sampleRate);
		recordWaitBar_ = false;
		recordQuantized_ = true;
		recordPulseCount_ = 0;
		recordPulseTarget_ = std::max(1, clockSyncBeats_) * std::max(1, clockPpqn_);
	}
	void stopRecording() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		recordWaitBar_ = false;
		recordQuantized_ = false;
		recordSkipEdge_ = false;
		if (!recording_) return;
		recording_ = false;
		int f = (int)(samples_.size() / 2);
		if (f > 0) {
			sampleFrames_ = (float)f;
			sampleName_ = "Recorded";
			if (normalizeAudio_)
				normalizeSample();
			else
				normalizeGain_ = 1.f;
			if (saveRecordingWithPatch_)
				recordingSavePending_ = true;
			if (stretchMode_ == SGStretcher::SLICE)
				requestSliceAnalysis(true, true);
		} else {
			sampleFrames_ = 0.f;
			normalizeGain_ = 1.f;
			sampleName_.clear();
		}
		pos_ = 0.0;
		playing_ = false;
		resetConverter();
	}

	// Compute the peak-normalization gain from the untouched source samples.
	// Both channels share one gain, so the stereo balance is preserved. Silent
	// and already-normalized samples stay untouched (gain 1).
	void normalizeSample() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (samples_.empty()) {
			normalizeGain_ = 1.f;
			return;
		}
		float peak = 0.f;
		for (size_t i = 0; i < samples_.size(); i++)
			peak = std::max(peak, std::fabs(samples_[i]));
		if (peak < 1e-6f) {
			normalizeGain_ = 1.f;
			return;
		}
		float gain = 1.f / peak;
		if (std::fabs(gain - 1.f) < 1e-4f)
			gain = 1.f;
		normalizeGain_ = gain;
	}

	// Called from SampleGateWidget::step(), never from process(). Returns true
	// if a pending capture was handled; `error` is set when it could not be
	// written. The audio buffer is copied under the lock, but the disk write
	// itself happens without it so the audio thread is not held by disk I/O.
	bool processPendingRecordingSave(std::string& error) {
		error.clear();
		std::vector<float> audio;
		float sampleRate = 0.f;
		uint64_t generation = 0;
		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			if (!recordingSavePending_)
				return false;
			recordingSavePending_ = false;
			if (samples_.empty())
				return false;
			audio = samples_;
			float gain = normalizeGain_;
			if (gain != 1.f) {
				for (size_t i = 0; i < audio.size(); i++)
					audio[i] *= gain;
			}
			sampleRate = wavSampleRate_;
			generation = recordingGeneration_;
		}

		std::string base = sgRecordingBasePath();
		if (base.empty()) {
			error = "SampleGate: choose a recordings folder in the module menu first. The recording is still available for this session.";
			return true;
		}
		std::string project = "Unsaved";
		if (APP && APP->patch && !APP->patch->path.empty())
			project = system::getStem(APP->patch->path);
		project = sgSafeFileName(project);

		char stamp[32] = {};
		std::time_t now = std::time(NULL);
		std::tm tmNow = {};
		if (std::tm* tmPtr = std::localtime(&now))
			tmNow = *tmPtr;
		std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tmNow);
		std::string filename = string::f("%s-SampleGate-%lld-%s-r%llu.wav",
			project.c_str(), (long long)id, stamp, (unsigned long long)generation);
		std::string path = system::join(system::join(base, project), filename);
		try {
			system::createDirectories(system::join(base, project));
			sgWriteRecordingWav(path, audio, (int)std::lround(sampleRate));
		} catch (const std::exception& e) {
			error = string::f("SampleGate: could not save the recording: %s", e.what());
			WARN("%s", error.c_str());
			return true;
		}

		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			// If another recording or a WAV load started meanwhile, keep the
			// exported file but do not attach it to the newer audio.
			if (generation == recordingGeneration_ && !samples_.empty()) {
				samplePath_ = path;
				sampleName_ = filename;
			}
		}
		INFO("SampleGate: recording saved to %s", path.c_str());
		return true;
	}

	void requestSliceAnalysis(bool force, bool immediate) {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (frames() <= 0)
			return;
		if (force)
			sliceEdited_ = false;
		if (sliceEdited_ && !force)
			return;
		sliceAnalysisPending_ = true;
		sliceAnalysisDelayFrames_ = immediate ? 0 : 12;
	}

	void processPendingSliceAnalysis() {
		std::vector<float> audio;
		float sampleRate = 0.f, sensitivity = 50.f;
		uint64_t generation = 0;
		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			if (!sliceAnalysisPending_)
				return;
			if (sliceAnalysisDelayFrames_ > 0) {
				sliceAnalysisDelayFrames_--;
				return;
			}
			sliceAnalysisPending_ = false;
			if (samples_.empty()) {
				sliceStarts_.clear();
				return;
			}
			audio = samples_;
			float gain = normalizeGain_;
			if (gain != 1.f) {
				for (size_t i = 0; i < audio.size(); i++)
					audio[i] *= gain;
			}
			sampleRate = wavSampleRate_;
			sensitivity = sliceSensitivity_;
			generation = recordingGeneration_;
		}
		std::vector<float> detected = sgDetectSliceMarkers(audio, sampleRate, sensitivity);
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (generation == recordingGeneration_) {
			sliceStarts_.swap(detected);
			sliceEdited_ = false;
			sliceLastIndex_ = -1;
		}
	}

	// Current slice under the playback head, using whole-sample normalized
	// markers. A binary search keeps this cheap even with 128 slices.
	int sliceIndexAtPosition(double pos) {
		if (sliceStarts_.empty() || frames() < 2)
			return -1;
		float phase = clampF((float)(pos / (double)(frames() - 1)), 0.f, 1.f);
		auto it = std::upper_bound(sliceStarts_.begin(), sliceStarts_.end(), phase);
		return (int)(it - sliceStarts_.begin()) - 1;
	}

	// PLAY is the only transport that starts the sample. LOOP is a mode:
	// it makes playback repeat while PLAY is running, but never starts it.
	void startPlayback() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (samples_.empty()) {
			playing_ = false;
			setParam(PLAY_PARAM, 0.f);
			return;
		}
		playing_ = true;
		int e = endFrameClamped();
		pos_ = paramOn(REVERSE_PARAM) ? (double)(e - 1) : (double)startFrame();
		syncRate_ = clockSyncRatio();
		setParam(PLAY_PARAM, 1.f);
		stretchNeedsReset_ = true;
		// A fresh start always begins at the first template event. Normal
		// linked templates are re-read from the audio phase on every block,
		// but Slice+Groove advances its own phase, so without this it would
		// resume mid-pattern (and possibly in a silent gap) after a stop.
		templatePhase_ = 0.0;
		templatePrevGate_ = false;
		resetTemplateNoteStates();
		if (!paramOn(FREEZE_PARAM) || freezeArmed_)
			beginTemplateCycle();
	}
	void stopPlayback() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		playing_ = false;
		int e = endFrameClamped();
		pos_ = paramOn(REVERSE_PARAM) ? (double)(e - 1) : (double)startFrame();
		stretchNeedsReset_ = true;
	}
	void retrigger() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (recording_ || samples_.empty()) return;
		playing_ = true;
		int e = endFrameClamped();
		pos_ = paramOn(REVERSE_PARAM) ? (double)(e - 1) : (double)startFrame();
		syncRate_ = clockSyncRatio();
		setParam(PLAY_PARAM, 1.f);
		stretchNeedsReset_ = true;
		// RESET and retriggers restart the sequence from its first event too.
		templatePhase_ = 0.0;
		templatePrevGate_ = false;
		resetTemplateNoteStates();
		if (!paramOn(FREEZE_PARAM) || freezeArmed_)
			beginTemplateCycle();
	}

	// Editor audition: loop a slice of the sample without changing START, END,
	// LOOP or PLAY. The module keeps the full-region phase for the template, so
	// the CV follows the same absolute position while the audio loops.
	int auditionFrameStart() {
		int s = startFrame();
		int e = endFrameClamped();
		if (e <= s)
			return s;
		int f = s + (int)std::lround((e - s) * (double)clampF(auditionStartPhase_, 0.f, 1.f));
		return clamp(f, s, e - 1);
	}
	int auditionFrameEnd() {
		int s = startFrame();
		int e = endFrameClamped();
		if (e <= s)
			return e;
		int f = s + (int)std::lround((e - s) * (double)clampF(auditionEndPhase_, 0.f, 1.f));
		if (f <= s)
			f = std::min(e, s + 1);
		return clamp(f, s + 1, e);
	}
	void setAuditionLoop(float startPhase, float endPhase, bool restart) {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (samples_.empty() || !templateFrozen_)
			return;
		startPhase = clampF(startPhase, 0.f, 1.f);
		endPhase = clampF(endPhase, 0.f, 1.f);
		if (endPhase <= startPhase + 0.001f)
			return;
		bool rangeChanged = !auditionActive_ ||
			fabsf(startPhase - auditionStartPhase_) > 1e-4f ||
			fabsf(endPhase - auditionEndPhase_) > 1e-4f;
		auditionActive_ = true;
		auditionStartPhase_ = startPhase;
		auditionEndPhase_ = endPhase;
		int s = auditionFrameStart();
		int e = auditionFrameEnd();
		// A new range starts at its beginning; dragging an edge while playing
		// only restarts if the current position has fallen outside the slice.
		double begin = reverse_ ? (double)(e - 1) : (double)s;
		bool forcedStart = !playing_ || restart || pos_ < (double)s || pos_ >= (double)e;
		if (forcedStart)
			pos_ = begin;
		if (rangeChanged || forcedStart)
			stretchNeedsReset_ = true;
		resetTemplateNoteStates();
	}
	void clearAuditionLoop() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (!auditionActive_)
			return;
		auditionActive_ = false;
		stretchNeedsReset_ = true;
		if (!playing_) {
			int e = endFrameClamped();
			pos_ = reverse_ ? (double)(e - 1) : (double)startFrame();
		}
		resetTemplateNoteStates();
	}

	TemplateSnapshot makeTemplateSnapshot() const {
		TemplateSnapshot s;
		s.count = templateNoteCount_;
		s.valid = templateValid_;
		s.bars = templateBars_;
		s.independent = templateIndependent_;
		s.barSeconds = templateBarSeconds_;
		s.sliceBase = templateSliceBase_;
		if (templateNoteCount_ > 0)
			s.notes.assign(template_, template_ + templateNoteCount_);
		return s;
	}

	void restoreTemplateSnapshot(const TemplateSnapshot& s) {
		int count = std::max(0, std::min(s.count, (int)SG_MAX_TEMPLATE_NOTES));
		int available = (int)s.notes.size();
		for (int i = 0; i < count; i++)
			template_[i] = i < available ? s.notes[i] : NoteEvent();
		for (int i = count; i < SG_MAX_TEMPLATE_NOTES; i++)
			template_[i] = NoteEvent();
		templateNoteCount_ = count;
		templateValid_ = s.valid && count > 0;
		templateBars_ = clamp(s.bars, 1, SG_MAX_TEMPLATE_BARS);
		templateIndependent_ = s.independent;
		templateBarSeconds_ = clampF(s.barSeconds, 0.05f, 60.f);
		templateSliceBase_ = std::max(0, s.sliceBase);
		templatePhase_ = 0.0;
		templatePrevNote_ = -1;
		prevTemplatePhase_ = 0.0;
		for (int i = 0; i < SG_MAX_TEMPLATE_NOTES; i++)
			templateNoteState_[i] = 0;
	}

	void syncUndoRevision() {
		if (undoRevision_ != templateRevision_) {
			undoStack_.clear();
			redoStack_.clear();
			undoRevision_ = templateRevision_;
		}
	}

	void pushUndoSnapshot() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		syncUndoRevision();
		undoStack_.push_back(makeTemplateSnapshot());
		if (undoStack_.size() > SG_MAX_UNDO)
			undoStack_.erase(undoStack_.begin());
		redoStack_.clear();
	}

	bool undoTemplate() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		syncUndoRevision();
		if (undoStack_.empty())
			return false;
		redoStack_.push_back(makeTemplateSnapshot());
		TemplateSnapshot s = undoStack_.back();
		undoStack_.pop_back();
		restoreTemplateSnapshot(s);
		return true;
	}

	bool redoTemplate() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		syncUndoRevision();
		if (redoStack_.empty())
			return false;
		undoStack_.push_back(makeTemplateSnapshot());
		TemplateSnapshot s = redoStack_.back();
		redoStack_.pop_back();
		restoreTemplateSnapshot(s);
		return true;
	}

	void startPreview(int note, int voice) {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		if (!templateFrozen_ || note < 0 || note >= templateNoteCount_)
			return;
		const NoteEvent& ev = template_[note];
		if (ev.voices <= 0)
			return;
		if (voice < 0 || voice >= ev.voices)
			voice = 0;
		previewPitch_ = clampF(ev.pitch[voice], -4.f, 4.f);
		previewVelocity_ = clampF(ev.velocity, 0.f, 1.f);
		previewChordVoices_ = 1;
		previewChordPitch_[0] = previewPitch_;
		int mode = clamp((int)std::lround(params[MODE_PARAM].getValue()), 0, 2);
		if (mode == 1 && ev.voices > 1) {
			// Channel 0 is the clicked voice; the remaining chord voices keep
			// their pitch but their gate stays low during the preview.
			int ch = std::min(ev.voices, (int)SG_MAX_CHORD_VOICES);
			int w = 1;
			for (int v = 0; v < ch; v++) {
				if (v == voice || w >= (int)SG_MAX_CHORD_VOICES)
					continue;
				previewChordPitch_[w++] = clampF(ev.pitch[v], -4.f, 4.f);
			}
			previewChordVoices_ = w;
		}
		float gateSeconds = 0.12f;
		double region = templateLengthSeconds();
		if (region > 0.0)
			gateSeconds = (float)((ev.gateEnd - ev.start) * region);
		previewRemaining_ = clampF(gateSeconds, 0.06f, 1.5f);
		previewDelay_ = 0.002f;
		previewActive_ = true;
	}

	void stopPreview() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		previewActive_ = false;
		previewRemaining_ = 0.f;
		previewDelay_ = 0.f;
	}

	static uint16_t readU16(const uint8_t* p) {
		return (uint16_t)(p[0] | (p[1] << 8));
	}
	static uint32_t readU32(const uint8_t* p) {
		return (uint32_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24));
	}

	bool loadWav(const std::string& path, bool resetMarkersOnLoad = true) {
		try {
			std::vector<uint8_t> data = system::readFile(path);
			if (data.size() < 12)
				return false;
			if (std::memcmp(data.data(), "RIFF", 4) != 0 || std::memcmp(data.data() + 8, "WAVE", 4) != 0)
				return false;

			uint16_t audioFormat = 0, channels = 0, bitsPerSample = 0;
			uint32_t sampleRate = 0;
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
					sampleRate = readU32(body + 4);
					bitsPerSample = readU16(body + 14);
					// WAVE_FORMAT_EXTENSIBLE stores the real format in the
					// SubFormat GUID, used by many 24/32-bit DAW exports.
					if (audioFormat == 0xFFFE && chunkSize >= 40) {
						uint16_t subFormat = readU16(body + 24);
						if (subFormat == 1 || subFormat == 3)
							audioFormat = subFormat;
					}
				} else if (std::memcmp(chunk, "data", 4) == 0) {
					pcm.assign(body, body + chunkSize);
				}
				pos += 8 + ((chunkSize + 1) & ~1u);
			}
			if (pcm.empty() || channels == 0 || sampleRate == 0)
				return false;

			uint16_t bytesPerChannel = bitsPerSample / 8;
			size_t bytesPerFrame = (size_t)channels * bytesPerChannel;
			if (bytesPerFrame == 0)
				return false;
			size_t frameCount = pcm.size() / bytesPerFrame;
			if (frameCount == 0)
				return false;

			std::vector<float> newSamples;
			newSamples.reserve(frameCount * 2);
			auto readFrame = [&](const uint8_t* frame, float& l, float& r) {
				const uint8_t* right = channels >= 2 ? frame + bytesPerChannel : frame;
				if (audioFormat == 1 && bitsPerSample == 8) {
					l = ((float)frame[0] - 128.f) / 128.f;
					r = ((float)right[0] - 128.f) / 128.f;
				} else if (audioFormat == 1 && bitsPerSample == 16) {
					l = (float)(int16_t)readU16(frame) / 32768.f;
					r = (float)(int16_t)readU16(right) / 32768.f;
				} else if (audioFormat == 1 && bitsPerSample == 24) {
					int32_t vl = (int32_t)(frame[0] | (frame[1] << 8) | (frame[2] << 16));
					int32_t vr = (int32_t)(right[0] | (right[1] << 8) | (right[2] << 16));
					if (vl & 0x800000) vl |= (int32_t)0xff000000;
					if (vr & 0x800000) vr |= (int32_t)0xff000000;
					l = (float)vl / 8388608.f;
					r = (float)vr / 8388608.f;
				} else if (audioFormat == 1 && bitsPerSample == 32) {
					l = (float)(int32_t)readU32(frame) / 2147483648.f;
					r = (float)(int32_t)readU32(right) / 2147483648.f;
				} else if (audioFormat == 3 && bitsPerSample == 32) {
					std::memcpy(&l, frame, 4);
					std::memcpy(&r, right, 4);
				} else {
					l = r = 0.f;
					return false;
				}
				return true;
			};
			for (size_t f = 0; f < frameCount; f++) {
				float l = 0.f, r = 0.f;
				if (!readFrame(pcm.data() + f * bytesPerFrame, l, r))
					return false;
				newSamples.push_back(clampF(l, -1.f, 1.f));
				newSamples.push_back(clampF(r, -1.f, 1.f));
			}

			{
				std::lock_guard<std::recursive_mutex> lock(mutex_);
				recordingGeneration_++;
				recordingSavePending_ = false;
				sliceStarts_.clear();
				sliceEdited_ = false;
				sliceAnalysisPending_ = false;
				sliceLastIndex_ = -1;
				samples_.swap(newSamples);
				sampleFrames_ = (float)frameCount;
				wavSampleRate_ = (float)sampleRate;
				sampleName_ = system::getFilename(path);
				samplePath_ = path;
				playing_ = false;
				recording_ = false;
				// A load replaces the current sample; never leave REC lit over
				// the new file. A UI load also starts stopped, so PLAY must not
				// stay lit over a sample that is no longer running.
				setParam(REC_PARAM, 0.f);
				if (resetMarkersOnLoad) {
					resetMarkers();
					setParam(PLAY_PARAM, 0.f);
				}
				pos_ = resetMarkersOnLoad ? 0.0 : (double)startFrame();
				resetPitchTracking();
				resetConverter();
				recordWaitBar_ = false;
				recordQuantized_ = false;
				recordSkipEdge_ = false;
				if (normalizeAudio_)
					normalizeSample();
				else
					normalizeGain_ = 1.f;
				if (stretchMode_ == SGStretcher::SLICE)
					requestSliceAnalysis(true, true);
			}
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
		if (!path.empty())
			loadWav(path);
	}

	void clearSample() {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		recordingGeneration_++;
		recordingSavePending_ = false;
		sliceStarts_.clear();
		sliceEdited_ = false;
		sliceAnalysisPending_ = false;
		sliceLastIndex_ = -1;
		samples_.clear();
		sampleFrames_ = 0.f;
		normalizeGain_ = 1.f;
		wavSampleRate_ = 48000.f;
		sampleName_.clear();
		samplePath_.clear();
		pos_ = 0.0;
		playing_ = false;
		recording_ = false;
		recordWaitBar_ = false;
		recordQuantized_ = false;
		recordSkipEdge_ = false;
		setParam(REC_PARAM, 0.f);
		setParam(PLAY_PARAM, 0.f);
		setParam(LOOP_PARAM, 0.f);
		resetMarkers();
		resetPitchTracking();
		resetConverter();
	}

	void detectChordPeaks(float sampleRate) {
		chordCount_ = 0;
		if (sampleRate <= 0.f)
			return;
		const int nfft = SG_PITCH_FFT;
		const int half = nfft / 2;
		int minBin = std::max(1, (int)(SG_PITCH_MIN_HZ * nfft / sampleRate));
		int maxBin = std::min(half - 1, (int)(SG_PITCH_MAX_HZ * nfft / sampleRate));
		if (maxBin <= minBin + 2)
			return;

		auto binPower = [&](int k) -> float {
			if (k <= 0) return pitchFftSpec_[0];
			if (k >= half) return pitchFftSpec_[1];
			return pitchFftSpec_[2 * k];
		};

		float maxPow = 1e-12f;
		for (int k = minBin; k <= maxBin; k++)
			maxPow = std::max(maxPow, binPower(k));

		struct Peak { float power; float voct; int bin; };
		Peak peaks[32];
		int peakCount = 0;
		for (int k = minBin + 1; k < maxBin && peakCount < 32; k++) {
			float p0 = binPower(k - 1);
			float p1 = binPower(k);
			float p2 = binPower(k + 1);
			if (p1 < p0 || p1 < p2)
				continue;
			if (p1 < maxPow * 0.02f)
				continue;
			// Parabolic interpolation on log-power for bin frequency.
			float lp0 = logf(p0 + 1e-12f);
			float lp1 = logf(p1 + 1e-12f);
			float lp2 = logf(p2 + 1e-12f);
			float denom = lp0 - 2.f * lp1 + lp2;
			float delta = 0.f;
			if (fabsf(denom) > 1e-9f)
				delta = clampF(0.5f * (lp0 - lp2) / denom, -0.5f, 0.5f);
			float freq = ((float)k + delta) * sampleRate / (float)nfft;
			if (freq < SG_PITCH_MIN_HZ || freq > SG_PITCH_MAX_HZ)
				continue;
			Peak pk;
			pk.power = p1;
			pk.voct = log2f(freq / 261.6256f);
			pk.bin = k;
			peaks[peakCount++] = pk;
		}
		if (peakCount <= 0)
			return;

		std::sort(peaks, peaks + peakCount, [sampleRate, nfft](const Peak& a, const Peak& b) {
			// Bias slightly toward lower frequencies to favor fundamentals
			// over their harmonics when powers are close.
			float fa = std::max(20.f, ((float)a.bin) * sampleRate / (float)nfft);
			float fb = std::max(20.f, ((float)b.bin) * sampleRate / (float)nfft);
			float sa = a.power * (1.f + 40.f / fa);
			float sb = b.power * (1.f + 40.f / fb);
			return sa > sb;
		});

		// Pick strongest peaks, suppress obvious harmonics and duplicate
		// semitones. Prefer lower octave when the same pitch class appears.
		for (int i = 0; i < peakCount && chordCount_ < chordVoices_; i++) {
			float voct = roundf(peaks[i].voct * 12.f) / 12.f;
			// If the lower octave has meaningful energy, prefer it. This
			// counters the common case where harmonics dominate fundamentals.
			float lowerVoct = voct - 1.f;
			float lowerFreq = 261.6256f * powf(2.f, lowerVoct);
			if (lowerFreq >= SG_PITCH_MIN_HZ) {
				int lk = (int)roundf(lowerFreq * (float)nfft / sampleRate);
				if (lk >= minBin && lk <= maxBin) {
					float lp = binPower(lk);
					if (lp > peaks[i].power * 0.15f)
						voct = lowerVoct;
				}
			}
			bool skip = false;
			int octaveConflict = -1;
			for (int j = 0; j < chordCount_; j++) {
				float diff = voct - chordVoct_[j];
				float semis = fabsf(diff) * 12.f;
				float nearestSemi = roundf(semis);
				if (fabsf(semis - nearestSemi) < 0.6f && (int)nearestSemi % 12 == 0) {
					if (diff < -0.5f) {
						// Same pitch class but lower: prefer the lower one.
						octaveConflict = j;
					} else {
						skip = true;
					}
					break;
				}
			}
			if (skip)
				continue;
			// Harmonic suppression: skip if near an integer multiple of an
			// already-selected lower note. If it's a subharmonic of a selected
			// higher note, replace the higher note.
			int harmonicReplace = -1;
			for (int j = 0; j < chordCount_; j++) {
				float baseFreq = 261.6256f * powf(2.f, chordVoct_[j]);
				float freq = 261.6256f * powf(2.f, voct);
				if (baseFreq <= 0.f)
					continue;
				float ratio = freq / baseFreq;
				float nearest = roundf(ratio);
				if (nearest >= 2.f && nearest <= 6.f && fabsf(ratio - nearest) < 0.08f) {
					skip = true; // this is a harmonic of an already-selected lower note
					break;
				}
				// Check if the already-selected note is a harmonic of this one.
				float invRatio = baseFreq / freq;
				float invNearest = roundf(invRatio);
				if (invNearest >= 2.f && invNearest <= 6.f && fabsf(invRatio - invNearest) < 0.08f) {
					harmonicReplace = j;
				}
			}
			if (skip)
				continue;
			if (octaveConflict >= 0) {
				chordVoct_[octaveConflict] = voct;
			} else if (harmonicReplace >= 0) {
				chordVoct_[harmonicReplace] = voct;
			} else {
				chordVoct_[chordCount_++] = voct;
			}
		}
		if (chordCount_ > 1)
			std::sort(chordVoct_, chordVoct_ + chordCount_);
	}

	void commitStableChord(const float* src, int count) {
		int n = std::max(0, std::min(count, SG_MAX_CHORD_VOICES));
		if (n <= 0)
			return;
		float next[SG_MAX_CHORD_VOICES];
		for (int i = 0; i < n; i++)
			next[i] = src[i];
		if (stableChordCount_ > 0) {
			for (int i = 0; i < n; i++) {
				// Shift by octaves to be closest to the nearest previous
				// stable voice, preventing octave-jump artifacts.
				float best = next[i];
				float bestDist = 1e9f;
				for (int oct = -1; oct <= 1; oct++) {
					float cand = next[i] + (float)oct;
					float d = 1e9f;
					for (int j = 0; j < stableChordCount_; j++)
						d = std::min(d, fabsf(cand - stableChordVoct_[j]));
					if (d < bestDist) {
						bestDist = d;
						best = cand;
					}
				}
				next[i] = clampF(best, -4.f, 4.f);
			}
			std::sort(next, next + n);
		}
		stableChordCount_ = n;
		for (int i = 0; i < n; i++)
			stableChordVoct_[i] = next[i];
	}

	// Monophonic YIN pitch detector. Runs every SG_PITCH_UPDATE samples on a
	// SG_PITCH_WINDOW window, never per process block. YIN's cumulative mean
	// normalized difference rejects most octave-up errors that plain
	// autocorrelation produces on harmonic-rich instruments.
	float estimatePitch(const float* mix, int len, float sampleRate, float& voct) {
		chordCount_ = 0;
		if (len < 128 || sampleRate <= 0.f || len > SG_PITCH_WINDOW)
			return false;

		// Remove DC and reject silence before looking for a period.
		double mean = 0.0;
		for (int i = 0; i < len; i++)
			mean += (double)mix[i];
		mean /= (double)len;
		double energy = 0.0;
		for (int i = 0; i < len; i++) {
			double v = (double)mix[i] - mean;
			energy += v * v;
		}
		if (energy < 1e-8)
			return false;

		const int minLag = std::max(16, (int)(sampleRate / SG_PITCH_MAX_HZ));
		int maxLag = std::min(len / 2, (int)(sampleRate / SG_PITCH_MIN_HZ));
		if (maxLag <= minLag + 1)
			return false;

		// Autocorrelation through the FFT. The 4096-sample window is
		// zero-padded to 8192 so the circular correlation equals the linear
		// one for every lag we inspect. PFFFT output order is
		// [DC, Nyquist, Re/Im pairs].
		for (int i = 0; i < SG_PITCH_FFT; i++)
			pitchFftIn_[i] = 0.f;
		for (int i = 0; i < len; i++)
			pitchFftIn_[i] = (float)((double)mix[i] - mean);
		pitchFft_.rfft(pitchFftIn_, pitchFftSpec_);
		pitchFftSpec_[0] *= pitchFftSpec_[0];
		pitchFftSpec_[1] *= pitchFftSpec_[1];
		for (int k = 2; k < SG_PITCH_FFT; k += 2) {
			float re = pitchFftSpec_[k];
			float im = pitchFftSpec_[k + 1];
			pitchFftSpec_[k] = re * re + im * im;
			pitchFftSpec_[k + 1] = 0.f;
		}
		detectChordPeaks(sampleRate);
		pitchFft_.irfft(pitchFftSpec_, pitchFftAcf_);

		// Prefix energy for the overlap-corrected difference function.
		float ePrefix[SG_PITCH_WINDOW + 1];
		ePrefix[0] = 0.f;
		for (int i = 0; i < len; i++) {
			float v = (float)((double)mix[i] - mean);
			ePrefix[i + 1] = ePrefix[i] + v * v;
		}

		float diff[SG_PITCH_WINDOW / 2 + 2] = {};
		float dPrime[SG_PITCH_WINDOW / 2 + 2] = {};
		const float fftScale = 1.f / (float)SG_PITCH_FFT;

		// Difference function d(tau) = sum (x[i] - x[i+tau])^2.
		for (int lag = 1; lag <= maxLag; lag++) {
			float e1 = ePrefix[len - lag];
			float e2 = ePrefix[len] - ePrefix[lag];
			float acf = pitchFftAcf_[lag] * fftScale;
			float d = e1 + e2 - 2.f * acf;
			diff[lag] = d > 0.f ? d : 0.f;
		}

		// Cumulative mean normalized difference d'(tau).
		double running = 0.0;
		dPrime[0] = 1.f;
		for (int lag = 1; lag <= maxLag; lag++) {
			running += diff[lag];
			dPrime[lag] = running > 1e-12 ? (float)((double)diff[lag] * (double)lag / running) : 1.f;
		}

		// First local minimum below the confidence threshold is the period.
		int tau = -1;
		for (int lag = minLag + 1; lag < maxLag; lag++) {
			if (dPrime[lag] < SG_PITCH_YIN_THRESHOLD &&
					dPrime[lag] <= dPrime[lag - 1] &&
					dPrime[lag] <= dPrime[lag + 1]) {
				tau = lag;
				break;
			}
		}
		if (tau < 0) {
			// Weak but usable minimum (noisy or heavily damped notes).
			float best = 1e9f;
			for (int lag = minLag; lag <= maxLag; lag++) {
				if (dPrime[lag] < best) {
					best = dPrime[lag];
					tau = lag;
				}
			}
			if (tau < 0 || best > SG_PITCH_YIN_FALLBACK)
				return false;
		}

		// Verify periodicity at the chosen lag. This rejects noise and
		// inharmonic material even when the normalized difference has a
		// chance minimum. The autocorrelation is already available.
		float e1 = ePrefix[len - tau];
		float e2 = ePrefix[len] - ePrefix[tau];
		float acf = pitchFftAcf_[tau] * fftScale;
		float correlation = acf / std::sqrt(e1 * e2 + 1e-12f);
		if (correlation < SG_PITCH_MIN_CORRELATION)
			return false;

		// YIN can lock onto 2x/4x the true period on harmonic material,
		// putting the note one or two octaves too low. If half the period
		// correlates noticeably better, climb to that octave.
		for (int guard = 0; guard < 2; guard++) {
			if (tau <= minLag * 2)
				break;
			int half = tau / 2;
			if (half < minLag)
				break;
			float eh1 = ePrefix[len - half];
			float eh2 = ePrefix[len] - ePrefix[half];
			float acfh = pitchFftAcf_[half] * fftScale;
			float corrHalf = acfh / std::sqrt(eh1 * eh2 + 1e-12f);
			if (corrHalf > correlation + 0.08f && corrHalf >= SG_PITCH_MIN_CORRELATION) {
				tau = half;
				correlation = corrHalf;
			} else {
				break;
			}
		}

		// Parabolic interpolation around the integer period.
		float period = (float)tau;
		if (tau > 1 && tau < maxLag) {
			float y0 = dPrime[tau - 1];
			float y1 = dPrime[tau];
			float y2 = dPrime[tau + 1];
			float denom = y0 - 2.f * y1 + y2;
			if (fabsf(denom) > 1e-9f) {
				float delta = 0.5f * (y0 - y2) / denom;
				delta = clampF(delta, -0.5f, 0.5f);
				period += delta;
			}
		}
		if (period <= 0.f)
			return false;
		float freq = sampleRate / period;
		if (freq < SG_PITCH_MIN_HZ || freq > SG_PITCH_MAX_HZ)
			return false;
		voct = log2f(freq / 261.6256f);
		return true;
	}

	void pushPitchSample(float x, float sampleRate) {
		pitchRing_[pitchRingPos_] = x;
		pitchRingPos_ = (pitchRingPos_ + 1) % SG_PITCH_WINDOW;
		if (pitchRingCount_ < SG_PITCH_WINDOW)
			pitchRingCount_++;
		if (++pitchUpdateCounter_ < SG_PITCH_UPDATE)
			return;
		pitchUpdateCounter_ = 0;
		if (pitchRingCount_ < SG_PITCH_WINDOW)
			return;
		float buf[SG_PITCH_WINDOW];
		if (pitchRingCount_ < SG_PITCH_WINDOW) {
			for (int i = 0; i < pitchRingCount_; i++)
				buf[i] = pitchRing_[i];
		} else {
			for (int i = 0; i < SG_PITCH_WINDOW; i++)
				buf[i] = pitchRing_[(pitchRingPos_ + i) % SG_PITCH_WINDOW];
		}
		float v = 0.f;
		// Only valid, pitched frames enter the history. If a frame is
		// unpitched, the median keeps the last stable note instead of
		// injecting zeros that would drag the pitch toward C4.
		if (estimatePitch(buf, pitchRingCount_, sampleRate, v))
			pushPitch(v);
	}

	void process(const ProcessArgs& args) override {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		const float dt = args.sampleTime;
		clockSinceEdge_ += dt;
		if (clockPulse_ > 0.f)
			clockPulse_ = std::max(0.f, clockPulse_ - dt);
		// A patch saved while recording must never wipe its sample on load.
		if (firstProcess_) {
			firstProcess_ = false;
			if (paramOn(REC_PARAM))
				setParam(REC_PARAM, 0.f);
		}

		// Reverse is a playback direction, not a destructive edit. Changing it
		// while running restarts the loop from the new beginning so both the
		// direct paths and the stretcher start cleanly.
		bool reverseParam = paramOn(REVERSE_PARAM);
		if (reverseParam != reverse_) {
			reverse_ = reverseParam;
			stretchNeedsReset_ = true;
			sliceLastIndex_ = -1;
			slicePlayEvent_ = -1;
			if (playing_ && !samples_.empty()) {
				int rs = auditionActive_ ? auditionFrameStart() : startFrame();
				int re = auditionActive_ ? auditionFrameEnd() : endFrameClamped();
				pos_ = reverse_ ? (double)(re - 1) : (double)rs;
				resetTemplateNoteStates();
			}
		}

		// Normalize one-channel patches: a single connected input is copied to
		// both channels so stereo recordings and the analyzer stay centered.
		bool leftConnected = inputs[AUDIO_L_INPUT].isConnected();
		bool rightConnected = inputs[AUDIO_R_INPUT].isConnected();
		float inL = leftConnected ? inputs[AUDIO_L_INPUT].getVoltage() : 0.f;
		float inR = rightConnected ? inputs[AUDIO_R_INPUT].getVoltage() : 0.f;
		if (leftConnected && !rightConnected)
			inR = inL;
		else if (!leftConnected && rightConnected)
			inL = inR;

		bool rec = paramOn(REC_PARAM);
		bool play = paramOn(PLAY_PARAM);
		bool loopOn = paramOn(LOOP_PARAM);
		bool playInputTriggered = false;

		// Transport trigger inputs toggle the same state as the buttons.
		if (inputs[REC_TRIG_INPUT].isConnected() && recTrig_.process(rescale(inputs[REC_TRIG_INPUT].getVoltage(), 0.1f, 1.f, 0.f, 1.f))) {
			rec = !rec;
			setParam(REC_PARAM, rec ? 1.f : 0.f);
		}
		if (inputs[PLAY_TRIG_INPUT].isConnected() && playTrig_.process(rescale(inputs[PLAY_TRIG_INPUT].getVoltage(), 0.1f, 1.f, 0.f, 1.f))) {
			play = !play;
			playInputTriggered = true;
			setParam(PLAY_PARAM, play ? 1.f : 0.f);
		}
		if (inputs[LOOP_TRIG_INPUT].isConnected() && loopTrig_.process(rescale(inputs[LOOP_TRIG_INPUT].getVoltage(), 0.1f, 1.f, 0.f, 1.f))) {
			loopOn = !loopOn;
			setParam(LOOP_PARAM, loopOn ? 1.f : 0.f);
		}

		bool prevRec = wasRec_, prevPlay = wasPlay_;
		bool recChanged = rec != prevRec;
		bool playChanged = play != prevPlay;

		bool newRec = rec, newPlay = play, newLoop = loopOn;
		// REC and PLAY are transport states and remain mutually exclusive.
		// LOOP is only a playback mode: it never starts or stops playback.
		if (recChanged && newRec)
			newPlay = false;
		if (playChanged && newPlay)
			newRec = false;
		if (!recChanged && !playChanged && newRec) {
			// Quarantine a patch with both transport states restored on.
			newPlay = false;
		}

		if (newPlay && samples_.empty() && !recording_) {
			newPlay = false;
			setParam(PLAY_PARAM, 0.f);
		}
		if (newLoop && samples_.empty() && !recording_) {
			newLoop = false;
			setParam(LOOP_PARAM, 0.f);
		}

		if (newRec != rec) setParam(REC_PARAM, newRec ? 1.f : 0.f);
		if (newPlay != play) setParam(PLAY_PARAM, newPlay ? 1.f : 0.f);
		if (newLoop != loopOn) setParam(LOOP_PARAM, newLoop ? 1.f : 0.f);

		if (newRec != prevRec) {
			if (newRec) {
				if (quantizeRecord_ && inputs[CLOCK_INPUT].isConnected()) {
					// Arm only: the capture starts on the next bar time 1.
					// REC stays lit so the pending state is visible.
					recordWaitBar_ = true;
					recordQuantized_ = false;
				} else {
					startRecording(args.sampleRate);
				}
			} else {
				stopRecording();
			}
		}
		if (recordWaitBar_ && (!quantizeRecord_ || !inputs[CLOCK_INPUT].isConnected())) {
			// Quantizing needs a clock. If it is switched off or disconnected
			// while armed, record immediately instead of waiting forever.
			recordWaitBar_ = false;
			startRecording(args.sampleRate);
		}
		if (newPlay != prevPlay) {
			if (newPlay) startPlayback();
			else stopPlayback();
		}

		// Clock: measure the tempo. In tempo-sync mode the clock never
		// restarts playback; the transport buttons and RESET do that.
		bool clockConnected = inputs[CLOCK_INPUT].isConnected();
		// RESET is time 1. Handle it before the clock edge so a coincident
		// pulse is counted as the first pulse of the new bar, not the last
		// pulse of the previous one.
		bool resetClockHigh = false;
		if (inputs[RESET_INPUT].isConnected() && resetTrig_.process(rescale(inputs[RESET_INPUT].getVoltage(), 0.1f, 1.f, 0.f, 1.f))) {
			int e = endFrameClamped();
			pos_ = reverse_ ? (double)(e - 1) : (double)startFrame();
			syncRate_ = clockSyncRatio();
			// WSOLA and the phase vocoder keep their own timeline. Without
			// this, pos_ is overwritten by the stretcher's old position on the
			// next render and RESET appears to do nothing (or worse, restarts
			// only the CV template while the audio continues mid-loop).
			stretchNeedsReset_ = true;
			clockBarPulse_ = 0;
			// RESET is also the sequencer's time-1 input: return the template
			// to its first event so Groove realigns with the clock instead of
			// continuing wherever its free-running phase happened to be.
			templatePhase_ = 0.0;
			templatePrevGate_ = false;
			resetTemplateNoteStates();
			// Clocked and similar clocks hold the output high at time 1, so
			// the downbeat has no rising edge. When Q-REC is armed, start on
			// RESET itself; the next rising edge is beat 2.
			resetClockHigh = clockConnected && inputs[CLOCK_INPUT].getVoltage() > 1.f;
			if (recordWaitBar_ && resetClockHigh) {
				beginQuantizedRecording(args.sampleRate);
				recordSkipEdge_ = true;
			}
		}
		// Clocks that reset high (Impromptu Clocked and others) hold the
		// output high while stopped, so the first pulse has no rising edge.
		// When the PLAY input starts playback while the clock is already high,
		// count that moment as the missing downbeat edge. The next real pulse
		// then completes a full period and the tempo locks one beat earlier;
		// with a saved tempo it is already correct from the first sample.
		if (newPlay && !prevPlay && playInputTriggered && clockConnected &&
				clockMode_ == 0 && clockBpm_ <= 0.f && clockSinceEdge_ > 1.0 &&
				inputs[CLOCK_INPUT].getVoltage() > 1.f) {
			clockHaveEdge_ = true;
			clockSinceEdge_ = 0.0;
			clockPeriodCount_ = 0;
			clockPeriodPos_ = 0;
		}
		bool clockEdge = false;
		if (clockConnected && clockTrig_.process(rescale(inputs[CLOCK_INPUT].getVoltage(), 0.1f, 1.f, 0.f, 1.f))) {
			clockEdge = true;
			clockPulse_ = 0.08f;
			if (clockHaveEdge_) {
				double interval = clockSinceEdge_;
				if (interval > 0.003 && interval < 8.0) {
					double med = clockMedianPeriod();
					if (med > 0.0 && (interval > med * 1.5 || interval < med * 0.5)) {
						// Tempo jump or clock restart: drop the history and wait
						// one full interval before locking to the new tempo.
						clockPeriodCount_ = 0;
						clockPeriodPos_ = 0;
					} else {
						clockPeriods_[clockPeriodPos_] = interval;
						clockPeriodPos_ = (clockPeriodPos_ + 1) % 4;
						if (clockPeriodCount_ < 4)
							clockPeriodCount_++;
						double period = clockMedianPeriod();
						if (period > 0.0) {
							float bpm = (float)(60.0 / (period * (double)std::max(1, clockPpqn_)));
							if (bpm >= 5.f && bpm <= 400.f) {
								clockBpm_ = bpm;
								clockActive_ = true;
							}
						}
					}
				} else {
					clockPeriodCount_ = 0;
					clockPeriodPos_ = 0;
					clockActive_ = false;
				}
			}
			clockHaveEdge_ = true;
			clockSinceEdge_ = 0.0;
		}
		if (!clockConnected) {
			clockBpm_ = 0.f;
			clockActive_ = false;
			clockHaveEdge_ = false;
			clockSinceEdge_ = 0.0;
			clockPeriodCount_ = 0;
			clockPeriodPos_ = 0;
			clockBarPulse_ = 0;
		} else if (clockPeriodCount_ > 0) {
			double period = clockMedianPeriod();
			if (period > 0.0 && clockSinceEdge_ > period * 2.5 + 0.1)
				clockActive_ = false;
		}
		// Bar tracking and quantized recording. The edge that starts a capture
		// is the downbeat itself and is not counted; after clockSyncBeats_
		// beats the next clock edge closes the recording, so the sample is
		// exactly the selected length.
		int pulsesPerBar = std::max(1, clockPpqn_ * 4);
		if (clockEdge) {
			bool barStart = (clockBarPulse_ == 0);
			clockBarPulse_ = (clockBarPulse_ + 1) % pulsesPerBar;
			if (recordWaitBar_) {
				if (barStart)
					beginQuantizedRecording(args.sampleRate);
			} else if (recording_ && recordQuantized_) {
				if (recordSkipEdge_) {
					// Rising edge in the same sample as the RESET that started
					// the capture: it is the downbeat, not a counted pulse.
					recordSkipEdge_ = false;
				} else {
					recordPulseCount_++;
					if (recordPulseCount_ >= recordPulseTarget_) {
						setParam(REC_PARAM, 0.f);
						stopRecording();
					}
				}
			}
		}
		// A held-high clock has no edge at time 1; RESET supplied that pulse.
		if (resetClockHigh && !clockEdge)
			clockBarPulse_ = 1 % pulsesPerBar;
		// Only the reset sample may skip a pulse.
		recordSkipEdge_ = false;
		if (clockEdge && clockMode_ == 1) {
			retrigger();
		}
		if (inputs[GATE_TRIG_INPUT].isConnected() && gateTrig_.process(rescale(inputs[GATE_TRIG_INPUT].getVoltage(), 0.1f, 1.f, 0.f, 1.f))) {
			retrigger();
		}

		// Smooth tempo changes so the varispeed ratio does not jump.
		float syncTarget = clockSyncRatio();
		float syncCoeff = 1.f - expf(-dt / 0.020f);
		syncRate_ += (syncTarget - syncRate_) * syncCoeff;

		bool freeze = paramOn(FREEZE_PARAM);
		bool freezeJustOn = freeze && !freezeWasOn_;
		bool freezeJustOff = !freeze && freezeWasOn_;
		if (freezeJustOn) {
			// Arm the capture: discard any partial cycle and wait for the
			// next START, then record one full START->END cycle and freeze.
			clearTemplate();
			freezeArmed_ = true;
			templateFrozen_ = false;
			prevTemplatePhase_ = 0.0;
		}
		if (freezeJustOff) {
			// Back to live conversion: drop the frozen template so a new
			// capture never overlaps with the previous one.
			freezeArmed_ = false;
			templateFrozen_ = false;
			auditionActive_ = false;
			clearTemplate();
			if (playing_ && !samples_.empty())
				beginTemplateCycle();
			stretchNeedsReset_ = true;
		}
		freezeWasOn_ = freeze;
		// Restored patch or an inconsistent state: if FREEZE is on and a
		// template exists, play it; if there is none, arm a fresh capture.
		if (freeze && !templateFrozen_ && !freezeArmed_) {
			if (templateValid_)
				templateFrozen_ = true;
			else
				freezeArmed_ = true;
		}

		float outL = 0.f, outR = 0.f;
		// Audio-only fade envelope for the pass that produced this sample.
		// It is applied after the CV analysis so the converter still hears the
		// original recording at the region edges.
		float playbackFade = 1.f;
		bool sliceSequenceActive = false;
		bool audition = auditionActive_ && templateFrozen_ && !samples_.empty();
		if (recording_) {
			samples_.push_back(clampF(inL / 5.f, -1.f, 1.f));
			samples_.push_back(clampF(inR / 5.f, -1.f, 1.f));
			int f = (int)(samples_.size() / 2);
			sampleFrames_ = (float)f;
			outL = inL;
			outR = inR;
			if (f >= (int)(SG_MAX_RECORD_SECONDS * args.sampleRate)) {
				setParam(REC_PARAM, 0.f);
				stopRecording();
			}
		} else if (recordWaitBar_) {
			// While armed for the next bar, monitor the input like REC does.
			outL = inL;
			outR = inR;
		} else if ((playing_ || audition) && !samples_.empty()) {
			int f = frames();
			int s = audition ? auditionFrameStart() : startFrame();
			int e = audition ? auditionFrameEnd() : endFrameClamped();
			bool doLoop = audition || paramOn(LOOP_PARAM);
			sliceSequenceActive = renderSliceSequence(outL, outR, dt);
			if (sliceSequenceActive) {
				// The template has already driven both phase and audio position.
				// Its envelope follows the whole pattern, not each slice, so the
				// groove keeps its internal accents.
				if (!audition)
					playbackFade = fadeGain(templatePhase_, fadePassSeconds());
			} else if (stretchMode_ != SGStretcher::TAPE && stretchMode_ != SGStretcher::SLICE && f > 0) {
				// TRANX is a CV-only transpose: it never varispeeds the audio.
				float pitch = 1.f;
				float rateRatio = (float)(wavSampleRate_ / args.sampleRate);
				if (pos_ < (double)s || pos_ >= (double)e)
					pos_ = reverse_ ? (double)(e - 1) : (double)s;
				if (stretchNeedsReset_ || stretchLastMode_ != stretchMode_ || stretchLastS_ != s || stretchLastE_ != e || stretchLastLoop_ != doLoop || stretchLastR_ != rateRatio || stretchLastReverse_ != reverse_) {
					SGStretcher::Source src;
					src.data = samples_.data();
					src.frames = f;
					src.start = s;
					src.end = e;
					src.rateRatio = rateRatio;
					src.loop = doLoop;
					src.reverse = reverse_;
					// The stretcher always advances its internal timeline from
					// START to END. In reverse, the visible playhead starts at
					// END, so hand it the mirrored start coordinate.
					double timelineStart = reverse_ ? (double)(s + e - 1) - pos_ : pos_;
					stretcher_.reset((SGStretcher::Mode)stretchMode_, src, timelineStart);
					stretchLastMode_ = stretchMode_;
					stretchLastS_ = s;
					stretchLastE_ = e;
					stretchLastLoop_ = doLoop;
					stretchLastR_ = rateRatio;
					stretchLastReverse_ = reverse_;
					stretchNeedsReset_ = false;
				}
				float sl = 0.f, sr = 0.f;
				double prevPos = pos_;
				if (stretcher_.render(sl, sr, syncRate_, pitch)) {
					outL = sl * 5.f;
					outR = sr * 5.f;
					if (!audition)
						playbackFade = fadeGain(playbackProgress(prevPos, s, e), fadePassSeconds());
					pos_ = stretcher_.position();
					bool wrapped = reverse_ ? (pos_ > prevPos) : (pos_ < prevPos);
					if (wrapped)
						handleLoopWrap(true);
				} else {
					playing_ = false;
					pos_ = (double)s;
					setParam(PLAY_PARAM, 0.f);
					stretchNeedsReset_ = true;
				}
			} else if (f > 0) {
				if (pos_ < (double)s || pos_ >= (double)e)
					pos_ = reverse_ ? (double)(e - 1) : (double)s;
				int i0 = (int)pos_;
				if (i0 < 0) i0 = 0;
				if (i0 >= f) i0 = f - 1;
				int i1 = i0 + 1;
				if (i1 >= e)
					i1 = doLoop ? s : i0;
				if (i1 < 0) i1 = 0;
				if (i1 >= f) i1 = f - 1;
				float frac = (float)(pos_ - (double)i0);
				frac = clampF(frac, 0.f, 1.f);
				outL = (samples_[i0 * 2] * (1.f - frac) + samples_[i1 * 2] * frac) * 5.f;
				outR = (samples_[i0 * 2 + 1] * (1.f - frac) + samples_[i1 * 2 + 1] * frac) * 5.f;
				if (!audition)
					playbackFade = fadeGain(playbackProgress(pos_, s, e), fadePassSeconds());
				// TRANX is a CV-only transpose: playback rate follows clock
				// sync in Tape and Slice, never the transpose input.
				double rate = (double)wavSampleRate_ / args.sampleRate * (double)syncRate_;
				if (rate < 0.001) rate = 0.001;
				if (rate > 64.0) rate = 64.0;
				if (!reverse_) {
					pos_ += rate;
					if (pos_ >= (double)e) {
						handleLoopWrap(doLoop);
						if (doLoop) {
							double span = (double)(e - s);
							if (span < 1.0) span = 1.0;
							pos_ = (double)s + std::fmod(pos_ - (double)s, span);
						} else {
							playing_ = false;
							pos_ = (double)s;
							setParam(PLAY_PARAM, 0.f);
						}
					}
				} else {
					pos_ -= rate;
					if (pos_ < (double)s) {
						handleLoopWrap(doLoop);
						if (doLoop) {
							double span = (double)(e - s);
							if (span < 1.0) span = 1.0;
							// Wrapping backwards continues at END - overshoot.
							pos_ += span;
							while (pos_ < (double)s)
								pos_ += span;
						} else {
							playing_ = false;
							pos_ = (double)s;
							setParam(PLAY_PARAM, 0.f);
						}
					}
				}
			}
			// Normalize is non-destructive: scale the playback signal (and
			// therefore the converter's analysis) while leaving samples_
			// untouched, so unchecking restores the original audio level.
			if (normalizeGain_ != 1.f) {
				outL *= normalizeGain_;
				outR *= normalizeGain_;
			}
		} else if (playing_) {
			// The sample disappeared while PLAY/LOOP was on.
			playing_ = false;
			setParam(PLAY_PARAM, 0.f);
			setParam(LOOP_PARAM, 0.f);
		}

		bool gate = false;
		int mode = (int)std::lround(params[MODE_PARAM].getValue());
		if (mode < 0) mode = 0;
		if (mode > 2) mode = 2;
		if (mode != lastMode_) {
			lastMode_ = mode;
			resetConverter();
		}

		// TRANX follows the input continuously and returns to zero when it is
		// disconnected. S&H must also forget its held offset in that case, or
		// the sequence would remain transposed after removing the cable.
		float tranx = clampF(inputs[V_OCT_INPUT].isConnected() ? inputs[V_OCT_INPUT].getVoltage() : 0.f, -4.f, 4.f);
		if (!inputs[SH_INPUT].isConnected())
			shValue_ = 0.f;

		if (!templateFrozen_) {
		// The converter follows the sample playback while it is sounding,
		// otherwise it follows the live audio input. This keeps the top audio
		// input useful both for recording and for live conversion.
		float analysisMono = 0.f;
		float analysisLevel = 0.f;
		if (playing_ && !samples_.empty()) {
			analysisMono = 0.5f * (outL + outR) / 5.f;
			// Gate level must not cancel on out-of-phase stereo material.
			analysisLevel = std::max(fabsf(outL), fabsf(outR)) / 5.f;
		} else {
			analysisMono = 0.5f * (inL + inR) / 5.f;
			analysisLevel = std::max(fabsf(inL), fabsf(inR)) / 5.f;
		}
		pushPitchSample(analysisMono, args.sampleRate);
		float absMono = analysisLevel;

		// Envelope follower for the gate.
		float attackCoeff = 1.f - expf(-dt / 0.001f);
		float releaseCoeff = 1.f - expf(-dt / 0.035f);
		convEnv_ += (absMono - convEnv_) * (absMono > convEnv_ ? attackCoeff : releaseCoeff);

		// Fast/slow envelopes for transient detection in GROOVE mode.
		float fastCoeff = 1.f - expf(-dt / 0.0015f);
		float slowCoeff = 1.f - expf(-dt / 0.080f);
		fastEnv_ += (absMono - fastEnv_) * fastCoeff;
		slowEnv_ += (absMono - slowEnv_) * slowCoeff;
		if (grooveCooldown_ > 0.f)
			grooveCooldown_ = std::max(0.f, grooveCooldown_ - dt);
		if (harmonyLockout_ > 0.f)
			harmonyLockout_ = std::max(0.f, harmonyLockout_ - dt);
		if (harmonyChordRefresh_ > 0.f) {
			harmonyChordRefresh_ = std::max(0.f, harmonyChordRefresh_ - dt);
			if (harmonyChordRefresh_ == 0.f && chordCount_ > 0) {
				stableChordCount_ = chordCount_;
				for (int i = 0; i < chordCount_; i++)
					stableChordVoct_[i] = chordVoct_[i];
			}
		}
		// Re-arm only once the attack has settled. With just a timed cooldown
		// the same attack fires again ~30 ms later (fast envelope still well
		// above the slow one), splitting every note into two. The hysteresis is
		// deliberately strict so organic sustained notes with a noisy envelope
		// do not re-trigger either.
		if (fastEnv_ < slowEnv_ * 1.10f + 0.0015f)
			onsetArmed_ = true;
		bool onset = false;
		if (onsetArmed_ && grooveCooldown_ <= 0.f && fastEnv_ > 0.008f && fastEnv_ > slowEnv_ * 2.0f + 0.004f) {
			onset = true;
			onsetArmed_ = false;
			grooveCooldown_ = 0.030f;
		}
		if (stretchMode_ == SGStretcher::SLICE && playing_) {
			// In Slice, edited markers replace the realtime transient detector.
			// Pitch and Harmony voicing still come from the normal analyzer.
			onset = false;
			int slice = sliceIndexAtPosition(pos_);
			if (slice >= 0 && slice != sliceLastIndex_)
				onset = true;
			sliceLastIndex_ = slice;
		} else {
			sliceLastIndex_ = -1;
		}
		// Set by the converter whenever a new note is articulated. The template
		// recorder uses this instead of the raw onset so it captures exactly
		// what the live gate plays, including legato pitch changes in Envelope
		// mode and onsets that have no valid pitch estimate yet.
		bool noteStart = false;

		float prob = clampF(params[PROB_PARAM].getValue(), 0.f, 1.f);
		float gateDur = gateDuration_ > 0.f ? gateDuration_ : 0.012f;

		// Sample & hold: capture the SH input on accepted onsets. In Harmony
		// the lockout also blocks a new sample to avoid rolls/redobles.
		if (onset && random01() < prob && inputs[SH_INPUT].isConnected()) {
			if (mode != 1 || harmonyLockout_ <= 0.f || stretchMode_ == SGStretcher::SLICE)
				shValue_ = inputs[SH_INPUT].getVoltage();
		}

		float est = pitchEst();
		if (mode == 1)
			est = roundf(est * 12.f) / 12.f;

		if (mode == 2) {
			// GROOVE: hold the last detected pitch and emit gates on onsets.
			if (onset)
				noteStart = true;
			if (onset && pitchHistCount_ > 0) {
				pitchTarget_ = est;
				pitchTargetSet_ = true;
			}
			if (!pitchTargetSet_ && pitchHistCount_ > 0) {
				pitchTarget_ = est;
				pitchTargetSet_ = true;
			}
			if (onset && random01() < prob)
				grooveGateTimer_ = gateDur;
			if (grooveGateTimer_ > 0.f) {
				grooveGateTimer_ -= dt;
				gate = true;
			}
		} else if (mode == 1) {
			// HARMONY: global chord gate with polyphonic voicing. The gate fires
			// on detected chord onsets, with a lockout to avoid roll/redoble on
			// sustained attacks. Chord voicing is committed on onset to keep
			// pitches stable between attacks.
			if (onset && pitchHistCount_ > 0) {
				pitchTarget_ = est;
				pitchTargetSet_ = true;
			}
			if (!pitchTargetSet_ && pitchHistCount_ > 0) {
				pitchTarget_ = est;
				pitchTargetSet_ = true;
			}
			if (stableChordCount_ == 0 && chordCount_ > 0) {
				stableChordCount_ = chordCount_;
				for (int i = 0; i < chordCount_; i++)
					stableChordVoct_[i] = chordVoct_[i];
			}
			if (onset && (harmonyLockout_ <= 0.f || stretchMode_ == SGStretcher::SLICE)) {
				noteStart = true;
				if (chordCount_ > 0) {
					// Commit only the 2 most stable voices at onset to avoid
					// stale-window octave/harmonic artifacts; the refresh fills
					// the full voicing.
					int n = std::min(chordCount_, 2);
					stableChordCount_ = n;
					for (int i = 0; i < n; i++)
						stableChordVoct_[i] = chordVoct_[i];
				}
				// The 4096-sample window still contains old audio at onset;
				// refresh once it has filled with the new chord.
				harmonyChordRefresh_ = 0.10f;
				if (random01() < prob) {
					grooveGateTimer_ = gateDur;
					harmonyLockout_ = 0.12f;
				} else {
					harmonyLockout_ = 0.12f;
				}
			}
			if (grooveGateTimer_ > 0.f) {
				grooveGateTimer_ -= dt;
				gate = true;
			}
		} else {
			// MELODY: monophonic pitch. Pitch moves smaller than the deadband
			// are ignored so waveform oscillation is not read as a new note,
			// while real intervals jump immediately.
			float diff = est - pitchTarget_;
			bool pitchChanged = fabsf(diff) > SG_PITCH_DEADBAND;
			if (pitchChanged)
				pitchTarget_ = est;
			est = pitchTarget_;
			if (pitchHistCount_ > 0)
				pitchTargetSet_ = true;
			if (onset && pitchHistCount_ > 0) {
				pitchTarget_ = est;
			}
			if (gateDuration_ <= 0.f) {
				// Envelope-follow gate: stays open while the signal has level.
				// On a new onset or pitch change, briefly drop the gate so
				// ADSRs retrigger.
				bool wasOpen = gateOpen_;
				bool active = convEnv_ > (gateOpen_ ? 0.003f : 0.006f);
				if (gateOpen_) {
					if (active) {
						gateHold_ = 0.06f;
					} else if (convEnv_ < 0.0015f) {
						gateOpen_ = false;
						gateBlocked_ = false;
						gateHold_ = 0.f;
						recordEnvelopeGateEnd(pos_);
					} else {
						gateHold_ -= dt;
						if (gateHold_ <= 0.f) {
							gateOpen_ = false;
							gateBlocked_ = false;
							gateHold_ = 0.f;
							recordEnvelopeGateEnd(pos_);
						}
					}
				} else if (active && !gateBlocked_) {
					// A slow attack can open the gate without a transient; that
					// is still a note start and must be captured.
					noteStart = true;
					if (random01() < prob) {
						gateOpen_ = true;
						gateHold_ = 0.06f;
					} else {
						gateBlocked_ = true;
					}
				} else if (!active) {
					gateBlocked_ = false;
				}
				gate = gateOpen_;
				bool noteChange = onset || (pitchChanged && pitchHistCount_ > 0);
				if (noteChange && wasOpen && gateOpen_) {
					// Re-articulation while the gate is open (new onset or a
					// legato pitch change). The live gate re-triggers here.
					noteStart = true;
					recordEnvelopeRetrigger(pos_);
					retrigGap_ = 0.005f;
				}
				if (retrigGap_ > 0.f) {
					retrigGap_ -= dt;
					gate = false;
				}
			} else {
				if (onset)
					noteStart = true;
				if (onset && random01() < prob)
					grooveGateTimer_ = gateDur;
				if (grooveGateTimer_ > 0.f) {
					grooveGateTimer_ -= dt;
					gate = true;
				}
			}
		}

		// Capture onset strength once per articulation. A 0.5 full-scale
		// transient already reaches 10 V; quieter playing retains dynamics.
		if (noteStart)
			velocity_ = clampF(fastEnv_ * 2.f, 0.f, 1.f);

		// S&H: shValue_ is sampled on accepted onsets from the SH input.
		// It is summed with TRANX; the range is defined by the incoming signal.
		bool sounding = gate || playing_;
		float baseVoct = (sounding || pitchTargetSet_) ? pitchTarget_ : 0.f;
		pitchVoct_ = clampF(baseVoct + tranx + shValue_, -4.f, 4.f);

		// Record note events from the live conversion, one START->END cycle.
		// While FREEZE is armed the capture only starts on the next wrap, so
		// a partially played cycle is never recorded. noteStart mirrors the
		// live note articulation, so the template contains what was heard.
		if (playing_ && !samples_.empty() && !templateFrozen_) {
			if (!templateCycleActive_ && !paramOn(FREEZE_PARAM))
				beginTemplateCycle();
			if (templateCycleActive_ && noteStart)
				recordTemplateOnset(pos_, pitchTarget_);
			// The onset time is exact, but the pitch estimator still hears the
			// previous note at that moment. Keep updating the open note's pitch
			// for a short settle window so the template stores the new note and
			// not the transition.
			if (recordOpenNote_ >= 0) {
				recordNoteAge_ += dt;
				if (recordNoteAge_ < SG_RECORD_PITCH_SETTLE) {
					NoteEvent& ev = recordNotes_[recordOpenNote_];
					if (mode == 1) {
						// The 100 ms Harmony refresh replaces the provisional
						// two-voice onset chord with the full detected chord.
						if (stableChordCount_ > 0 || chordCount_ > 0)
							captureEventPitches(ev, pitchTarget_);
					} else if (pitchHistCount_ > 0) {
						// Store the pitch the live V/OCT output is actually
						// playing, including the Melody deadband. Reading the
						// raw estimator here could commit a pitch the module
						// never sent and make FREEZE differ from live.
						ev.voices = 1;
						ev.pitch[0] = pitchTarget_;
					}
				}
			}
		}
	} else {
		// Template playback: freeze replaces the live converter with the
		// recorded note events, synced to the loop speed.
		if (templateValid_ && templateNoteCount_ > 0 && (playing_ || audition)) {
			if (sliceSequenceActive) {
				// renderSliceSequence() already advanced the phase this sample.
			} else if (templateIndependent_) {
				// A manually resized template has its own musical duration. It
				// deliberately does not restart when the audio region wraps.
				double length = currentTemplateBarSeconds() * (double)std::max(1, templateBars_);
				if (length > 0.0) {
					templatePhase_ += dt / length;
					if (templatePhase_ >= 1.0)
						templatePhase_ = std::fmod(templatePhase_, 1.0);
				}
			} else {
				// Captured templates follow the sample position directly, so
				// CV and audio start and end at exactly the same point.
				templatePhase_ = loopPhase(pos_);
			}
			// On each loop wrap, re-arm the per-note PROB evaluation.
			if (templatePhase_ < prevTemplatePhase_) {
				for (int i = 0; i < SG_MAX_TEMPLATE_NOTES; i++)
					templateNoteState_[i] = 0;
				templatePrevNote_ = -1;
			}
			prevTemplatePhase_ = templatePhase_;
			float phase = (float)templatePhase_;
			float prob = clampF(params[PROB_PARAM].getValue(), 0.f, 1.f);
			// Find the note sounding at this phase. Pitch and gate are
			// independent: the pitch is held for the whole note, while the
			// gate only lasts until gateEnd.
			int currentNote = -1;
			float nextStart = 1.0f;
			for (int i = 0; i < templateNoteCount_; i++) {
				const NoteEvent& ev = template_[i];
				float ns = (i + 1 < templateNoteCount_) ? template_[i + 1].start : 1.0f;
				float noteEnd = std::min(ev.start + ev.duration, ns);
				if (phase >= ev.start && phase < noteEnd) {
					currentNote = i;
					nextStart = ns;
					break;
				}
			}
			bool gateNow = false;
			if (currentNote >= 0) {
				const NoteEvent& ev = template_[currentNote];
				templateVoiceCount_ = std::max(1, std::min(ev.voices, SG_MAX_CHORD_VOICES));
				templateVelocity_ = clampF(ev.velocity, 0.f, 1.f);
				for (int v = 0; v < templateVoiceCount_; v++)
					templatePitch_[v] = ev.pitch[v];
				if (templateNoteState_[currentNote] == 0)
					templateNoteState_[currentNote] = (random01() < prob) ? 1 : 2;
				bool accepted = templateNoteState_[currentNote] == 1;
				float gateEnd = std::min(ev.gateEnd, nextStart);
				gateNow = accepted && phase < gateEnd;
				// S&H is sampled on every accepted note onset, even when the
				// previous gate is still open.
				if (accepted && currentNote != templatePrevNote_ && inputs[SH_INPUT].isConnected())
					shValue_ = inputs[SH_INPUT].getVoltage();
				templatePrevNote_ = currentNote;
			} else {
				templatePrevNote_ = -1;
			}
			// Hold the last pitches and velocity in gaps too, like the live converter.
			velocity_ = templateVelocity_;
			pitchVoct_ = clampF(templatePitch_[0] + tranx + shValue_, -4.f, 4.f);
			gate = gateNow;
			templatePrevGate_ = gateNow;
		} else {
			pitchVoct_ = tranx;
			gate = false;
		}
	}

	// The fade is audio-only: the converter above already analyzed the
	// unfaded signal, so captured notes at the region edges stay intact.
	outL *= playbackFade;
	outR *= playbackFade;
	outputs[AUDIO_OUT_L].setVoltage(outL);
	outputs[AUDIO_OUT_R].setVoltage(outR);
	if (templateFrozen_ && mode == 1) {
		// A frozen Harmony event is one chord: shared gate/PROB/S&H, with an
		// independently editable pitch on each polyphonic V/Oct channel.
		int ch = std::max(1, std::min(templateVoiceCount_, SG_MAX_CHORD_VOICES));
		outputs[V_OCT_OUT].setChannels(ch);
		outputs[GATE_OUT].setChannels(ch);
		outputs[VELOCITY_OUT].setChannels(ch);
		for (int c = 0; c < ch; c++) {
			outputs[V_OCT_OUT].setVoltage(clampF(templatePitch_[c] + tranx + shValue_, -4.f, 4.f), c);
			outputs[GATE_OUT].setVoltage(gate ? 10.f : 0.f, c);
			outputs[VELOCITY_OUT].setVoltage(templateVelocity_ * 10.f, c);
		}
	} else if (!templateFrozen_ && mode == 1 && (stableChordCount_ > 0 || chordCount_ > 0)) {
		const float* src = stableChordCount_ > 0 ? stableChordVoct_ : chordVoct_;
		int srcCount = stableChordCount_ > 0 ? stableChordCount_ : chordCount_;
		int ch = std::max(1, std::min(srcCount, SG_MAX_CHORD_VOICES));
		outputs[V_OCT_OUT].setChannels(ch);
		outputs[GATE_OUT].setChannels(ch);
		outputs[VELOCITY_OUT].setChannels(ch);
		for (int c = 0; c < ch; c++) {
			outputs[V_OCT_OUT].setVoltage(clampF(src[c] + tranx + shValue_, -4.f, 4.f), c);
			outputs[GATE_OUT].setVoltage(gate ? 10.f : 0.f, c);
			outputs[VELOCITY_OUT].setVoltage(velocity_ * 10.f, c);
		}
	} else {
		outputs[V_OCT_OUT].setChannels(1);
		outputs[GATE_OUT].setChannels(1);
		outputs[VELOCITY_OUT].setChannels(1);
		outputs[V_OCT_OUT].setVoltage(pitchVoct_);
		outputs[GATE_OUT].setVoltage(gate ? 10.f : 0.f);
		outputs[VELOCITY_OUT].setVoltage(velocity_ * 10.f);
	}

	if (previewActive_) {
		// A short gate-low gap guarantees a rising edge even if the template
		// gate was already high. The pitch/velocity outputs follow the click.
		bool previewGate = false;
		if (previewDelay_ > 0.f) {
			previewDelay_ = std::max(0.f, previewDelay_ - dt);
		} else {
			previewRemaining_ -= dt;
			if (previewRemaining_ <= 0.f)
				previewActive_ = false;
			else
				previewGate = true;
		}
		if (previewActive_) {
			int ch = (templateFrozen_ && mode == 1) ? previewChordVoices_ : 1;
			ch = std::max(1, std::min(ch, (int)SG_MAX_CHORD_VOICES));
			outputs[V_OCT_OUT].setChannels(ch);
			outputs[GATE_OUT].setChannels(ch);
			outputs[VELOCITY_OUT].setChannels(ch);
			for (int c = 0; c < ch; c++) {
				float pitch = c == 0 ? previewPitch_ : previewChordPitch_[c];
				outputs[V_OCT_OUT].setVoltage(clampF(pitch + tranx + shValue_, -4.f, 4.f), c);
				// Only the clicked voice opens; the other chord pitches stay
				// available so a poly destination does not fold them onto
				// channel 0 and play a unison version of the chord.
				outputs[GATE_OUT].setVoltage(c == 0 && previewGate ? 10.f : 0.f, c);
				outputs[VELOCITY_OUT].setVoltage(previewVelocity_ * 10.f, c);
			}
		}
	}

		// Keep cached transport states in sync with params changed by triggers,
		// auto-stop, or the buttons.
		wasRec_ = paramOn(REC_PARAM);
		wasPlay_ = paramOn(PLAY_PARAM);
	}

	json_t* dataToJson() override {
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		json_t* rootJ = json_object();
		// Only the path is persisted. Loaded WAVs and REC captures exported
		// with "Save recording with patch" are restored from disk; recordings
		// without that option remain session-only instead of bloating patches.
		if (!samplePath_.empty())
			json_object_set_new(rootJ, "samplePath", json_string(samplePath_.c_str()));
		json_object_set_new(rootJ, "clockMode", json_integer(clockMode_));
		json_object_set_new(rootJ, "clockSyncBeats", json_integer(clockSyncBeats_));
		json_object_set_new(rootJ, "clockPpqn", json_integer(clockPpqn_));
		// Keep the last measured tempo as a start-up hint. Without it, a
		// freshly loaded patch plays at natural speed until two clock edges
		// have been measured, which is audible on loops that need varispeed.
		if (clockBpm_ > 0.f)
			json_object_set_new(rootJ, "clockBpm", json_real(clockBpm_));
		json_object_set_new(rootJ, "normalizeAudio", json_boolean(normalizeAudio_));
		json_object_set_new(rootJ, "fadeInMs", json_real(fadeInMs_));
		json_object_set_new(rootJ, "fadeOutMs", json_real(fadeOutMs_));
		json_object_set_new(rootJ, "quantizeRecord", json_boolean(quantizeRecord_));
		json_object_set_new(rootJ, "saveRecordingWithPatch", json_boolean(saveRecordingWithPatch_));
		json_object_set_new(rootJ, "stretchMode", json_integer(stretchMode_));
		json_object_set_new(rootJ, "gateDuration", json_real(gateDuration_));
		json_object_set_new(rootJ, "chordVoices", json_integer(chordVoices_));
		json_object_set_new(rootJ, "pitchSensitivity", json_real(pitchSensitivity_));
		json_object_set_new(rootJ, "templateSnapSemitones", json_boolean(templateSnapSemitones_));
		json_object_set_new(rootJ, "templateSnapBeats", json_real(templateSnapBeats_));
		json_object_set_new(rootJ, "sliceSensitivity", json_real(sliceSensitivity_));
		json_object_set_new(rootJ, "sliceEdited", json_boolean(sliceEdited_));
		if (!sliceStarts_.empty()) {
			json_t* slicesJ = json_array();
			for (float slice : sliceStarts_)
				json_array_append_new(slicesJ, json_real(slice));
			json_object_set_new(rootJ, "slices", slicesJ);
		}
		if (templateValid_ && templateNoteCount_ > 0) {
			json_t* obj = json_object();
			json_object_set_new(obj, "bars", json_integer(templateBars_));
			json_object_set_new(obj, "independent", json_boolean(templateIndependent_));
			json_object_set_new(obj, "barSeconds", json_real(templateBarSeconds_));
			json_object_set_new(obj, "sliceBase", json_integer(templateSliceBase_));
			json_t* arr = json_array();
			for (int i = 0; i < templateNoteCount_; i++) {
				json_t* noteJ = json_object();
				json_object_set_new(noteJ, "start", json_real(template_[i].start));
				json_object_set_new(noteJ, "duration", json_real(template_[i].duration));
				json_object_set_new(noteJ, "gateEnd", json_real(template_[i].gateEnd));
				int voices = std::max(1, std::min(template_[i].voices, SG_MAX_CHORD_VOICES));
				// Keep the original single-pitch field for older patches, and
				// add the complete chord alongside it when there is one.
				json_object_set_new(noteJ, "pitch", json_real(template_[i].pitch[0]));
				json_object_set_new(noteJ, "voices", json_integer(voices));
				json_object_set_new(noteJ, "velocity", json_real(clampF(template_[i].velocity, 0.f, 1.f)));
				if (voices > 1) {
					json_t* pitchesJ = json_array();
					for (int v = 0; v < voices; v++)
						json_array_append_new(pitchesJ, json_real(template_[i].pitch[v]));
					json_object_set_new(noteJ, "pitches", pitchesJ);
				}
				json_array_append_new(arr, noteJ);
			}
			json_object_set_new(obj, "notes", arr);
			json_object_set_new(rootJ, "template", obj);
		}
		return rootJ;
	}

	void dataFromJson(json_t* rootJ) override {
		json_t* clockModeJ = json_object_get(rootJ, "clockMode");
		if (clockModeJ) {
			int v = (int)json_integer_value(clockModeJ);
			clockMode_ = v < 0 ? 0 : (v > 2 ? 2 : v);
		}
		json_t* syncBeatsJ = json_object_get(rootJ, "clockSyncBeats");
		if (syncBeatsJ) {
			int v = (int)json_integer_value(syncBeatsJ);
			if (v == 1 || v == 2 || v == 4 || v == 8 || v == 16 || v == 32 || v == 64)
				clockSyncBeats_ = v;
		}
		json_t* ppqnJ = json_object_get(rootJ, "clockPpqn");
		if (ppqnJ) {
			int v = (int)json_integer_value(ppqnJ);
			if (v == 1 || v == 2 || v == 4 || v == 8 || v == 24)
				clockPpqn_ = v;
		}
		// Provisional tempo from the previous session. The next two clock
		// edges replace it with the measured value; until then it keeps the
		// first beats at the speed they had when the patch was saved.
		json_t* bpmJ = json_object_get(rootJ, "clockBpm");
		if (bpmJ) {
			float v = (float)json_number_value(bpmJ);
			if (v >= 5.f && v <= 400.f)
				clockBpm_ = v;
		}
		json_t* normalizeJ = json_object_get(rootJ, "normalizeAudio");
		if (normalizeJ)
			normalizeAudio_ = json_boolean_value(normalizeJ);
		json_t* fadeInJ = json_object_get(rootJ, "fadeInMs");
		if (fadeInJ) {
			float v = (float)json_number_value(fadeInJ);
			if (std::isfinite(v))
				fadeInMs_ = clampF(v, 0.f, SG_MAX_FADE_MS);
		}
		json_t* fadeOutJ = json_object_get(rootJ, "fadeOutMs");
		if (fadeOutJ) {
			float v = (float)json_number_value(fadeOutJ);
			if (std::isfinite(v))
				fadeOutMs_ = clampF(v, 0.f, SG_MAX_FADE_MS);
		}
		json_t* quantizeJ = json_object_get(rootJ, "quantizeRecord");
		if (quantizeJ)
			quantizeRecord_ = json_boolean_value(quantizeJ);
		json_t* saveRecJ = json_object_get(rootJ, "saveRecordingWithPatch");
		if (saveRecJ)
			saveRecordingWithPatch_ = json_boolean_value(saveRecJ);
		json_t* stretchModeJ = json_object_get(rootJ, "stretchMode");
		if (stretchModeJ) {
			int v = (int)json_integer_value(stretchModeJ);
			// The phase vocoder is not exposed while its output is still
			// unvalidated; never restore a patch into that engine.
			stretchMode_ = (v == SGStretcher::WSOLA || v == SGStretcher::SLICE) ? v : SGStretcher::TAPE;
		}
		json_t* gateDurationJ = json_object_get(rootJ, "gateDuration");
		if (gateDurationJ) {
			float v = (float)json_number_value(gateDurationJ);
			if (v <= 0.f)
				gateDuration_ = 0.f;
			else
				gateDuration_ = clampF(v, 0.001f, 10.f);
		}
		json_t* chordVoicesJ = json_object_get(rootJ, "chordVoices");
		if (chordVoicesJ) {
			int v = (int)json_integer_value(chordVoicesJ);
			chordVoices_ = std::max(1, std::min(v, SG_MAX_CHORD_VOICES));
		}
		json_t* pitchSensJ = json_object_get(rootJ, "pitchSensitivity");
		if (pitchSensJ) {
			pitchSensitivity_ = clampF((float)json_number_value(pitchSensJ), 0.f, 100.f);
		}
		else {
			// Migrate the old three-position Pitch response setting.
			json_t* pitchResponseJ = json_object_get(rootJ, "pitchResponse");
			if (pitchResponseJ) {
				int v = clamp((int)json_integer_value(pitchResponseJ), 0, 2);
				pitchSensitivity_ = v == 2 ? 100.f : (v == 1 ? 50.f : 0.f);
			}
		}
		json_t* snapJ = json_object_get(rootJ, "templateSnapSemitones");
		if (snapJ)
			templateSnapSemitones_ = json_boolean_value(snapJ);
		json_t* snapBeatsJ = json_object_get(rootJ, "templateSnapBeats");
		if (snapBeatsJ)
			templateSnapBeats_ = clampF((float)json_real_value(snapBeatsJ), 0.f, 4.f);
		json_t* sliceSensitivityJ = json_object_get(rootJ, "sliceSensitivity");
		if (sliceSensitivityJ)
			sliceSensitivity_ = clampF((float)json_number_value(sliceSensitivityJ), 0.f, 100.f);
		// Older patches have no independent transport fields.
		templateIndependent_ = false;
		templateBarSeconds_ = 2.f;
		templateSliceBase_ = 0;
		json_t* templateJ = json_object_get(rootJ, "template");
		if (templateJ && json_is_object(templateJ)) {
			json_t* barsJ = json_object_get(templateJ, "bars");
			if (barsJ)
				templateBars_ = clamp((int)json_integer_value(barsJ), 1, SG_MAX_TEMPLATE_BARS);
			json_t* independentJ = json_object_get(templateJ, "independent");
			if (independentJ)
				templateIndependent_ = json_boolean_value(independentJ);
			json_t* barSecondsJ = json_object_get(templateJ, "barSeconds");
			if (barSecondsJ)
				templateBarSeconds_ = clampF((float)json_number_value(barSecondsJ), 0.05f, 60.f);
			json_t* sliceBaseJ = json_object_get(templateJ, "sliceBase");
			if (sliceBaseJ)
				templateSliceBase_ = std::max(0, (int)json_integer_value(sliceBaseJ));
			json_t* notesJ = json_object_get(templateJ, "notes");
			int n = notesJ ? (int)json_array_size(notesJ) : 0;
			if (n > SG_MAX_TEMPLATE_NOTES) n = SG_MAX_TEMPLATE_NOTES;
			for (int i = 0; i < n; i++) {
				json_t* noteJ = json_array_get(notesJ, i);
				if (!noteJ) continue;
				template_[i] = NoteEvent();
				json_t* startJ = json_object_get(noteJ, "start");
				json_t* durationJ = json_object_get(noteJ, "duration");
				json_t* pitchJ = json_object_get(noteJ, "pitch");
				template_[i].start = startJ ? clampF((float)json_real_value(startJ), 0.f, 1.f) : 0.f;
				template_[i].duration = durationJ ? clampF((float)json_real_value(durationJ), 0.f, 1.f) : 0.f;
				json_t* gateEndJ = json_object_get(noteJ, "gateEnd");
				template_[i].gateEnd = gateEndJ ? clampF((float)json_real_value(gateEndJ), 0.f, 1.f)
				                               : template_[i].start + template_[i].duration;
				json_t* velocityJ = json_object_get(noteJ, "velocity");
				if (velocityJ)
					template_[i].velocity = clampF((float)json_number_value(velocityJ), 0.f, 1.f);
				json_t* pitchesJ = json_object_get(noteJ, "pitches");
				if (pitchesJ && json_is_array(pitchesJ) && json_array_size(pitchesJ) > 0) {
					int voices = std::min((int)json_array_size(pitchesJ), SG_MAX_CHORD_VOICES);
					template_[i].voices = voices;
					for (int v = 0; v < voices; v++) {
						json_t* pv = json_array_get(pitchesJ, v);
						template_[i].pitch[v] = pv ? clampF((float)json_number_value(pv), -4.f, 4.f) : 0.f;
					}
				} else {
					// Monophonic template from an older version.
					template_[i].voices = 1;
					template_[i].pitch[0] = pitchJ ? clampF((float)json_number_value(pitchJ), -4.f, 4.f) : 0.f;
				}
			}
			templateNoteCount_ = n;
			templateValid_ = n > 0;
			templatePhase_ = 0.0;
			templatePrevGate_ = false;
		} else if (templateJ && json_is_array(templateJ)) {
			// Migrate old step-based patches: turn each gated step into a note.
			int n = (int)json_array_size(templateJ);
			if (n > SG_MAX_TEMPLATE_NOTES) n = SG_MAX_TEMPLATE_NOTES;
			int count = 0;
			for (int i = 0; i < n; i++) {
				json_t* stepJ = json_array_get(templateJ, i);
				if (!stepJ) continue;
				json_t* gateJ = json_object_get(stepJ, "gate");
				if (!gateJ || !json_boolean_value(gateJ)) continue;
				json_t* pitchJ = json_object_get(stepJ, "pitch");
				template_[count] = NoteEvent();
				template_[count].start = (float)i / (float)n;
				template_[count].duration = 1.f / (float)n;
				template_[count].gateEnd = template_[count].start + template_[count].duration;
				template_[count].pitch[0] = pitchJ ? (float)json_real_value(pitchJ) : 0.f;
				count++;
			}
			templateNoteCount_ = count;
			templateBars_ = 1;
			templateValid_ = count > 0;
			templatePhase_ = 0.0;
			templatePrevGate_ = false;
		}
		json_t* pathJ = json_object_get(rootJ, "samplePath");
		if (pathJ) {
			const char* p = json_string_value(pathJ);
			if (p && *p)
				loadWav(p, false);
		}
		json_t* samplesJ = json_object_get(rootJ, "samples");
		if (samplesJ && json_array_size(samplesJ) > 0) {
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			size_t n = json_array_size(samplesJ);
			samples_.resize(n);
			for (size_t i = 0; i < n; i++) {
				json_t* v = json_array_get(samplesJ, i);
				samples_[i] = v ? json_real_value(v) : 0.f;
			}
			json_t* framesJ = json_object_get(rootJ, "frames");
			json_t* rateJ = json_object_get(rootJ, "sampleRate");
			json_t* nameJ = json_object_get(rootJ, "name");
			sampleFrames_ = framesJ ? json_real_value(framesJ) : n / 2.f;
			wavSampleRate_ = rateJ ? json_real_value(rateJ) : 48000.f;
			const char* name = nameJ ? json_string_value(nameJ) : NULL;
			sampleName_ = name ? name : "Embedded sample";
			samplePath_.clear();
			pos_ = 0.0;
			playing_ = false;
			recording_ = false;
			resetPitchTracking();
			resetConverter();
			if (normalizeAudio_)
				normalizeSample();
			else
				normalizeGain_ = 1.f;
		}
		// loadWav() resets slice state, so restore the manual-edit flag here,
		// after the sample and its markers have been loaded.
		json_t* sliceEditedJ = json_object_get(rootJ, "sliceEdited");
		if (sliceEditedJ)
			sliceEdited_ = json_boolean_value(sliceEditedJ);
		json_t* slicesJ = json_object_get(rootJ, "slices");
		if (slicesJ && json_is_array(slicesJ)) {
			sliceStarts_.clear();
			int n = std::min((int)json_array_size(slicesJ), SG_MAX_SLICES);
			for (int i = 0; i < n; i++) {
				json_t* v = json_array_get(slicesJ, i);
				if (v)
					sliceStarts_.push_back(clampF((float)json_number_value(v), 0.f, 1.f));
			}
			std::sort(sliceStarts_.begin(), sliceStarts_.end());
			sliceStarts_.erase(std::unique(sliceStarts_.begin(), sliceStarts_.end()), sliceStarts_.end());
			sliceLastIndex_ = -1;
		}
		// Restored markers are authoritative, including an intentionally empty
		// edited set; do not immediately overwrite them with auto-detection.
		if (sliceEdited_ || !sliceStarts_.empty())
			sliceAnalysisPending_ = false;
		// Rack restores params before calling dataFromJson(). Without syncing
		// this cache, the first process() call would see FREEZE as a fresh
		// press, clear the template we just loaded and arm a new capture.
		// Keeping the cache in sync lets the restored template freeze and play.
		freezeWasOn_ = paramOn(FREEZE_PARAM);
	}

};

// Round toggle button with a colored ring that lights up when active.
struct SampleGateButton : app::Switch {
	NVGcolor ringColor = nvgRGB(0xcc, 0x33, 0x33);

	SampleGateButton() {
		box.size = Vec(24.f, 24.f);
		momentary = false;
	}

	void draw(const DrawArgs& args) override {
		NVGcontext* vg = args.vg;
		bool on = getParamQuantity() && getParamQuantity()->getValue() > 0.5f;
		float cx = box.size.x * 0.5f;
		float cy = box.size.y * 0.5f;

		// Soft glow when active.
		if (on) {
			nvgBeginPath(vg);
			nvgCircle(vg, cx, cy, 13.5f);
			nvgFillColor(vg, nvgRGBAf(ringColor.r, ringColor.g, ringColor.b, 0.16f));
			nvgFill(vg);
		}

		// Colored ring (dim when off, bright when on).
		nvgBeginPath(vg);
		nvgCircle(vg, cx, cy, 11.2f);
		nvgFillColor(vg, nvgRGBAf(ringColor.r, ringColor.g, ringColor.b, on ? 1.f : 0.42f));
		nvgFill(vg);

		// Metal bezel.
		nvgBeginPath(vg);
		nvgCircle(vg, cx, cy, 8.6f);
		nvgFillColor(vg, nvgRGB(0x86, 0x86, 0x8e));
		nvgFill(vg);

		// Dark center.
		nvgBeginPath(vg);
		nvgCircle(vg, cx, cy, 6.6f);
		nvgFillColor(vg, nvgRGB(0x3a, 0x3a, 0x44));
		nvgFill(vg);

		// Small top highlight.
		nvgBeginPath(vg);
		nvgCircle(vg, cx, cy - 2.f, 2.4f);
		nvgFillColor(vg, nvgRGBA(255, 255, 255, on ? 40 : 22));
		nvgFill(vg);
	}
};

// Vertical three-position switch for Melody / Harmony / Groove.
struct SampleGateModeSwitch : app::Switch {
	SampleGateModeSwitch() {
		box.size = Vec(18.f, 34.f);
		momentary = false;
	}

	void onButton(const ButtonEvent& e) override {
		if (e.action == GLFW_PRESS && e.button == GLFW_MOUSE_BUTTON_LEFT) {
			// Cyclic mode switch: Melody -> Harmony -> Groove -> Melody.
			int mode = getParamQuantity() ? (int)std::lround(getParamQuantity()->getValue()) : 0;
			if (mode < 0) mode = 0;
			if (mode > 2) mode = 2;
			int next = (mode + 1) % 3;
			getParamQuantity()->setValue((float)next);
			e.consume(this);
		}
	}

	void draw(const DrawArgs& args) override {
		NVGcontext* vg = args.vg;
		int mode = getParamQuantity() ? (int)std::lround(getParamQuantity()->getValue()) : 0;
		if (mode < 0) mode = 0;
		if (mode > 2) mode = 2;

		// Track.
		nvgBeginPath(vg);
		nvgRoundedRect(vg, 4.f, 1.f, 10.f, 32.f, 4.f);
		nvgFillColor(vg, nvgRGB(0x20, 0x20, 0x2c));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGB(0x8a, 0x76, 0xc0));
		nvgStrokeWidth(vg, 1.2f);
		nvgStroke(vg);

		// Position ticks.
		nvgStrokeColor(vg, nvgRGBA(0x9a, 0x9a, 0xa8, 0x80));
		nvgStrokeWidth(vg, 1.f);
		for (int i = 0; i < 3; i++) {
			float y = 8.f + i * 12.f;
			nvgBeginPath(vg);
			nvgMoveTo(vg, 6.f, y);
			nvgLineTo(vg, 12.f, y);
			nvgStroke(vg);
		}

		// Handle.
		float hy = mode * 12.f;
		nvgBeginPath(vg);
		nvgRoundedRect(vg, 0.f, hy, 18.f, 10.f, 3.f);
		nvgFillColor(vg, nvgRGB(0x4a, 0x44, 0x5e));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGB(0xb6, 0xa6, 0xe0));
		nvgStrokeWidth(vg, 1.2f);
		nvgStroke(vg);
		nvgBeginPath(vg);
		nvgMoveTo(vg, 4.f, hy + 5.f);
		nvgLineTo(vg, 14.f, hy + 5.f);
		nvgStrokeColor(vg, nvgRGB(0xd8, 0xd0, 0xf0));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
	}
};

// CV template editor drawn inside the lower half of the display.
// Only visible/interactive when FREEZE is on.
// CV template corrector. Draws recorded note events and allows pitch,
// start position and duration edits. The grid is virtual, measured in beats.
struct SampleGateEditor : Widget {
	SampleGate* module_ = NULL;
	int zoomBars_ = 1;
	int scrollBar_ = 0;
	int dragNote_ = -1;
	int dragVoice_ = -1;
	int dragMode_ = 0; // 0 = undecided, 1 = pitch, 2 = duration, 3 = gateEnd, 4 = start
	int hoverNote_ = -1;
	int hoverVoice_ = -1;
	Vec dragPos_ = Vec(0.f, 0.f);
	Vec dragStartPos_ = Vec(0.f, 0.f);
	float dragStartValue_ = 0.f;
	std::function<void()> onEdit;

	// Grid snap for note starts is read from the module (see the context menu).

	explicit SampleGateEditor(SampleGate* m) : module_(m) {
		box.pos = Vec(11.f, 148.f);
		box.size = Vec(248.f, 100.f);
		hide();
	}

	static float clampF(float x, float lo, float hi) {
		return x < lo ? lo : (x > hi ? hi : x);
	}

	void step() override {
		if (!module_) return;
		bool frozen = module_->templateFrozen_;
		if (frozen && !visible)
			show();
		else if (!frozen && visible)
			hide();
		if (frozen) {
			zoomBars_ = std::min(SampleGate::SG_MAX_TEMPLATE_BARS, std::max(1, zoomBars_));
			clampScroll();
		}
	}

	int notes() { return module_ ? module_->templateNoteCount_ : 0; }
	int bars() { return module_ ? std::max(1, module_->templateBars_) : 1; }
	int barsVisible() { return std::min(zoomBars_, bars()); }

	void clampScroll() {
		scrollBar_ = clamp(scrollBar_, 0, std::max(0, bars() - barsVisible()));
	}

	float xToPhase(float x) {
		int vis = barsVisible();
		if (vis <= 0) return 0.f;
		return clampF((scrollBar_ + x / box.size.x * (float)vis) / (float)bars(), 0.f, 1.f);
	}

	float phaseToX(float phase) {
		int vis = barsVisible();
		int br = bars();
		if (vis <= 0 || br <= 0) return 0.f;
		float local = phase * (float)br - (float)scrollBar_;
		return local / (float)vis * box.size.x;
	}

	float pitchToY(float pitch) {
		return (1.f - (pitch + 4.f) / 8.f) * (box.size.y - 18.f);
	}

	float yToPitch(float y) {
		return (1.f - y / (box.size.y - 18.f)) * 8.f - 4.f;
	}

	float snapPhase(float phase) {
		float snap = module_ ? module_->templateSnapBeats_ : 0.f;
		if (snap <= 0.f) return phase;
		float beats = phase * (float)bars() * 4.f;
		beats = std::round(beats / snap) * snap;
		return clampF(beats / ((float)bars() * 4.f), 0.f, 1.f);
	}

	int noteAt(float x, float y, int* voiceOut = NULL) {
		if (voiceOut)
			*voiceOut = -1;
		int n = notes();
		// The gate strip belongs to the whole event, not to one voice.
		if (y > box.size.y - 18.f) {
			for (int i = 0; i < n; i++) {
				const SampleGate::NoteEvent& ev = module_->template_[i];
				float x0 = phaseToX(ev.start);
				float x1 = phaseToX(ev.start + ev.duration);
				if (x >= x0 - 4.f && x <= x1 + 4.f)
					return i;
			}
			return -1;
		}
		int best = -1;
		int bestVoice = -1;
		float bestDist = 1e9f;
		for (int i = 0; i < n; i++) {
			const SampleGate::NoteEvent& ev = module_->template_[i];
			float x0 = phaseToX(ev.start);
			float x1 = phaseToX(ev.start + ev.duration);
			if (x < x0 - 4.f || x > x1 + 4.f)
				continue;
			int voices = std::max(1, std::min(ev.voices, SampleGate::SG_MAX_CHORD_VOICES));
			for (int v = 0; v < voices; v++) {
				float dist = fabsf(y - pitchToY(ev.pitch[v]));
				if (dist < bestDist) {
					bestDist = dist;
					best = i;
					bestVoice = v;
				}
			}
		}
		// Accept the closest voice if it is reasonably near its pitch line.
		if (bestDist < 18.f) {
			if (voiceOut)
				*voiceOut = bestVoice;
			return best;
		}
		return -1;
	}

	// The parent draws us manually on top of the display.
	void draw(const DrawArgs& args) override {
		Widget::draw(args);
	}

	void render(NVGcontext* vg) {
		if (!module_) return;
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		nvgSave(vg);
		nvgTranslate(vg, box.pos.x, box.pos.y);
		nvgScissor(vg, 0.f, 0.f, box.size.x, box.size.y);

		nvgBeginPath(vg);
		nvgRect(vg, 0.f, 0.f, box.size.x, box.size.y);
		nvgFillColor(vg, nvgRGBA(0x0f, 0x11, 0x18, 0xff));
		nvgFill(vg);

		int vis = barsVisible();
		if (vis <= 0 || notes() <= 0) {
			nvgFillColor(vg, nvgRGB(0x9a, 0x9a, 0xa8));
			nvgFontSize(vg, 7.f);
			nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
			nvgText(vg, box.size.x * 0.5f, box.size.y * 0.4f, "No notes captured", NULL);
			nvgText(vg, box.size.x * 0.5f, box.size.y * 0.6f,
				module_->templateCycleActive_ ? "Recording..." : "Play, then FREEZE", NULL);
			nvgRestore(vg);
			return;
		}

		// Virtual grid: one vertical line per beat in the visible range.
		int beatsVisible = vis * 4;
		nvgStrokeColor(vg, nvgRGBA(0x4a, 0x4a, 0x5e, 0x50));
		nvgStrokeWidth(vg, 1.f);
		for (int i = 0; i <= beatsVisible; i++) {
			float x = (float)i / (float)beatsVisible * box.size.x;
			nvgBeginPath(vg);
			nvgMoveTo(vg, x, 0.f);
			nvgLineTo(vg, x, box.size.y);
			nvgStroke(vg);
		}
		// Horizontal pitch lines.
		for (int oct = -4; oct <= 4; oct += 2) {
			float y = pitchToY((float)oct);
			nvgBeginPath(vg);
			nvgMoveTo(vg, 0.f, y);
			nvgLineTo(vg, box.size.x, y);
			nvgStroke(vg);
		}

		// Events: one horizontal segment per voice, plus a shared gate bar.
		for (int i = 0; i < notes(); i++) {
			const SampleGate::NoteEvent& ev = module_->template_[i];
			float x0 = phaseToX(ev.start);
			float x1 = phaseToX(ev.start + ev.duration);
			if (x1 < 0.f || x0 > box.size.x)
				continue;
			int voices = std::max(1, std::min(ev.voices, SampleGate::SG_MAX_CHORD_VOICES));
			for (int v = 0; v < voices; v++) {
				float y = pitchToY(ev.pitch[v]);
				// Rounded pitch segment with a small gap at the end so
				// consecutive events do not visually merge.
				float xEnd = std::max(x0 + 1.f, x1 - 1.f);
				nvgBeginPath(vg);
				nvgRoundedRect(vg, x0, y - 1.5f, std::max(1.f, xEnd - x0), 3.f, 1.f);
				nvgFillColor(vg, nvgRGB(0xe8, 0xb3, 0x4a));
				nvgFill(vg);

				bool selected = (i == hoverNote_ && v == hoverVoice_) ||
				                (i == dragNote_ && v == dragVoice_);
				if (selected) {
					nvgBeginPath(vg);
					nvgRect(vg, x0 - 1.f, y - 5.f, std::max(2.f, x1 - x0 + 2.f), 10.f);
					nvgStrokeColor(vg, nvgRGBA(0xff, 0xff, 0xff, 0x60));
					nvgStrokeWidth(vg, 1.f);
					nvgStroke(vg);
				}
			}

			// Trigger line at the onset, plus a thin bar for the configured
			// gate duration. Both are shared by every voice in the chord.
			nvgBeginPath(vg);
			nvgMoveTo(vg, x0, box.size.y - 16.f);
			nvgLineTo(vg, x0, box.size.y - 2.f);
			nvgStrokeColor(vg, nvgRGB(0x46, 0xc8, 0xd9));
			nvgStrokeWidth(vg, 2.f);
			nvgStroke(vg);
			float gx = phaseToX(ev.gateEnd);
			if (gx - x0 > 2.f) {
				nvgBeginPath(vg);
				nvgRect(vg, x0 + 1.f, box.size.y - 10.f, gx - x0 - 1.f, 3.f);
				nvgFillColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0x50));
				nvgFill(vg);
			}
		}

		// Playhead.
		if (module_->playing_) {
			float px = phaseToX((float)module_->templatePhase_);
			nvgBeginPath(vg);
			nvgMoveTo(vg, px, 0.f);
			nvgLineTo(vg, px, box.size.y);
			nvgStrokeColor(vg, nvgRGBA(0xff, 0xff, 0xff, 0x55));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
		}

		nvgFillColor(vg, nvgRGB(0x9a, 0x9a, 0xa8));
		nvgFontSize(vg, 6.f);
		nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
		nvgText(vg, 4.f, 3.f, module_->templateSnapSemitones_ ? "SNAP" : "FREE", NULL);
		// EDIT opens the full piano-roll overlay. The small view itself is
		// read-only, so double-click remains available for add/delete there.
		nvgBeginPath(vg);
		nvgRoundedRect(vg, box.size.x - 34.f, 1.f, 32.f, 12.f, 2.f);
		nvgFillColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0x35));
		nvgFill(vg);
		nvgFillColor(vg, nvgRGB(0x46, 0xc8, 0xd9));
		nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
		nvgText(vg, box.size.x - 18.f, 3.f, "EDIT", NULL);
		// Status strip at the bottom so it is clearly visible.
		char status[48];
		snprintf(status, sizeof(status), "%d notes / %d bars%s", notes(), bars(),
			module_->templateCycleActive_ ? " REC" : "");
		nvgBeginPath(vg);
		nvgRect(vg, 0.f, box.size.y - 8.f, box.size.x, 8.f);
		nvgFillColor(vg, nvgRGBA(0x20, 0x24, 0x30, 0xc0));
		nvgFill(vg);
		nvgFillColor(vg, nvgRGB(0xdf, 0xdf, 0xe9));
		nvgFontSize(vg, 6.5f);
		nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
		nvgText(vg, 4.f, box.size.y - 4.f, status, NULL);
		nvgRestore(vg);
	}

	void onButton(const ButtonEvent& e) override {
		if (!module_ || !visible) return;
		// Position events are already local to this widget in Rack.
		Vec p = e.pos;
		if (e.button == GLFW_MOUSE_BUTTON_LEFT && e.action == GLFW_PRESS &&
				p.x >= box.size.x - 36.f && p.x <= box.size.x && p.y >= 0.f && p.y <= 15.f) {
			if (onEdit)
				onEdit();
			e.consume(this);
		}
	}

	void onDragMove(const DragMoveEvent& e) override {
		if (!module_ || dragNote_ < 0 || dragNote_ >= notes()) return;
		dragPos_ = dragPos_.plus(e.mouseDelta);
		Vec p = dragPos_;
		p.x = clampF(p.x, 0.f, box.size.x);
		p.y = clampF(p.y, 0.f, box.size.y);
		SampleGate::NoteEvent& ev = module_->template_[dragNote_];

		// On the first meaningful drag, decide whether this is a pitch
		// (vertical) or a start-position (horizontal) edit.
		if (dragMode_ == 0) {
			float dx = fabsf(p.x - dragStartPos_.x);
			float dy = fabsf(p.y - dragStartPos_.y);
			if (dx < 3.f && dy < 3.f) {
				e.consume(this);
				return;
			}
			dragMode_ = (dy > dx) ? 1 : 4;
		}

		if (dragMode_ == 1) {
			if (dragVoice_ < 0 || dragVoice_ >= ev.voices)
				return;
			float pitch = dragStartValue_ + (dragStartPos_.y - p.y) / (box.size.y - 18.f) * 8.f;
			if (module_->templateSnapSemitones_ && !(APP->window->getMods() & RACK_MOD_CTRL))
				pitch = std::round(pitch * 12.f) / 12.f;
			// Only this voice changes; start, duration and gate stay shared.
			ev.pitch[dragVoice_] = clampF(pitch, -4.f, 4.f);
		} else if (dragMode_ == 4) {
			float start = snapPhase(xToPhase(p.x));
			float end = ev.start + ev.duration;
			ev.start = std::min(start, end);
			ev.duration = std::max(0.001f, end - ev.start);
		} else if (dragMode_ == 2) {
			float end = xToPhase(p.x);
			ev.duration = std::max(0.001f, end - ev.start);
		} else if (dragMode_ == 3) {
			float nextStart = (dragNote_ + 1 < notes()) ? module_->template_[dragNote_ + 1].start : 1.f;
			float hi = std::max(ev.start + 0.001f, nextStart);
			ev.gateEnd = clampF(xToPhase(p.x), ev.start + 0.001f, hi);
		}
		e.consume(this);
	}

	void onDragEnd(const DragEndEvent& e) override {
		dragNote_ = -1;
		dragVoice_ = -1;
	}

	void deleteNote(int n, int voice = -1) {
		if (!module_ || n < 0 || n >= notes()) return;
		SampleGate::NoteEvent& ev = module_->template_[n];
		if (voice >= 0 && voice < ev.voices && ev.voices > 1) {
			// Remove just this voice; the rest of the chord keeps its timing.
			for (int v = voice; v < ev.voices - 1; v++)
				ev.pitch[v] = ev.pitch[v + 1];
			ev.voices--;
			ev.pitch[ev.voices] = 0.f;
			hoverVoice_ = -1;
			return;
		}
		// Deleting the last remaining voice (or clicking the gate strip)
		// removes the whole event.
		for (int i = n; i < notes() - 1; i++)
			module_->template_[i] = module_->template_[i + 1];
		module_->templateNoteCount_--;
		module_->templateValid_ = module_->templateNoteCount_ > 0;
		hoverNote_ = -1;
		hoverVoice_ = -1;
	}

	void onDoubleClick(const DoubleClickEvent& e) override {
		// Adding and deleting is intentionally left to the full overlay.
	}

	void onHoverKey(const HoverKeyEvent& e) override {
		// Read-only overview: no inline delete shortcuts.
	}

	void onHover(const HoverEvent& e) override {
		hoverNote_ = -1;
		hoverVoice_ = -1;
	}

	void onHoverScroll(const HoverScrollEvent& e) override {
		if (!module_) return;
		// Position events are already local to this widget in Rack.
		Vec p = e.pos;
		if (APP->window->getMods() & RACK_MOD_CTRL) {
			float phase = xToPhase(p.x);
			if (e.scrollDelta.y > 0)
				zoomBars_ = std::min(SampleGate::SG_MAX_TEMPLATE_BARS, zoomBars_ * 2);
			else
				zoomBars_ = std::max(1, zoomBars_ / 2);
			// Keep the phase under the cursor stable after zooming.
			float newScroll = phase * (float)bars() - p.x / box.size.x * (float)barsVisible();
			scrollBar_ = (int)std::round(newScroll);
			clampScroll();
		} else {
			scrollBar_ += (e.scrollDelta.y > 0) ? -1 : 1;
			clampScroll();
		}
		e.consume(this);
	}
};
static const float SG_GATE_MIN_T = 0.005f;
static const float SG_GATE_MAX_T = 2.f;
static const float SG_GATE_ENV_ZONE = 0.02f;

// Percentage quantity used by the Pitch sensitivity slider.
struct SGFloatQuantity : Quantity {
	float* value;
	float minV, maxV, defV;
	std::string label;
	SGFloatQuantity(float* v, float mn, float mx, float def, const std::string& l)
		: value(v), minV(mn), maxV(mx), defV(def), label(l) {}
	void setValue(float v) override { *value = clamp(v, minV, maxV); }
	float getValue() override { return *value; }
	float getMinValue() override { return minV; }
	float getMaxValue() override { return maxV; }
	float getDefaultValue() override { return defV; }
	std::string getLabel() override { return label; }
	std::string getUnit() override { return "%"; }
	std::string getDisplayValueString() override { return string::f("%.0f", *value); }
};

struct SGSliceSensitivityQuantity : SGFloatQuantity {
	SampleGate* module_;
	explicit SGSliceSensitivityQuantity(SampleGate* m)
		: SGFloatQuantity(&m->sliceSensitivity_, 0.f, 100.f, 50.f, "Slice sensitivity"), module_(m) {}
	void setValue(float v) override {
		SGFloatQuantity::setValue(v);
		// Automatic re-detection is debounced and never overwrites markers
		// that the user has edited manually.
		module_->requestSliceAnalysis(false, false);
	}
};

// Gate duration as a full-width slider. The far left is Envelope follow, then
// 5 ms..2 s mapped logarithmically so short gates keep useful resolution.
struct SGGateDurationQuantity : Quantity {
	float* value;
	explicit SGGateDurationQuantity(float* v) : value(v) {}
	void setValue(float v) override {
		v = clamp(v, 0.f, 1.f);
		if (v < SG_GATE_ENV_ZONE) {
			*value = 0.f;
			return;
		}
		float u = (v - SG_GATE_ENV_ZONE) / (1.f - SG_GATE_ENV_ZONE);
		*value = SG_GATE_MIN_T * powf(SG_GATE_MAX_T / SG_GATE_MIN_T, u);
	}
	float getValue() override {
		if (*value <= 0.f)
			return 0.f;
		float t = clamp(*value, SG_GATE_MIN_T, SG_GATE_MAX_T);
		float u = logf(t / SG_GATE_MIN_T) / logf(SG_GATE_MAX_T / SG_GATE_MIN_T);
		return SG_GATE_ENV_ZONE + (1.f - SG_GATE_ENV_ZONE) * u;
	}
	float getMinValue() override { return 0.f; }
	float getMaxValue() override { return 1.f; }
	float getDefaultValue() override {
		float u = logf(0.012f / SG_GATE_MIN_T) / logf(SG_GATE_MAX_T / SG_GATE_MIN_T);
		return SG_GATE_ENV_ZONE + (1.f - SG_GATE_ENV_ZONE) * u;
	}
	std::string getLabel() override { return "Gate duration"; }
	std::string getDisplayValueString() override {
		if (*value <= 0.f) return "Envelope";
		if (*value < 1.f) return string::f("%.0f ms", *value * 1000.f);
		return string::f("%.2f s", *value);
	}
};

struct SampleGateEditorOverlay;

// Invisible clickable area for the Normalize checkbox in the audio window.
// Handling the click in a child widget keeps Rack from treating it as the
// start of a module drag, which used to move the module on a simple click.
struct SampleGateNormalizeArea : widget::OpaqueWidget {
	SampleGate* module_ = NULL;
	explicit SampleGateNormalizeArea(SampleGate* module) : module_(module) {}

	void onButton(const ButtonEvent& e) override {
		if (e.button == GLFW_MOUSE_BUTTON_LEFT && e.action == GLFW_PRESS) {
			if (module_) {
				std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
				module_->normalizeAudio_ = !module_->normalizeAudio_;
				// Enabling the option normalizes the loaded sample; disabling
				// it restores the untouched source audio. During REC the gain
				// is applied once the full recording is available.
				if (module_->normalizeAudio_) {
					if (!module_->recording_)
						module_->normalizeSample();
				} else {
					module_->normalizeGain_ = 1.f;
				}
			}
			e.consume(this);
			return;
		}
		OpaqueWidget::onButton(e);
	}
};

// Invisible clickable area for the Reverse checkbox next to Normalize.
struct SampleGateReverseArea : widget::OpaqueWidget {
	SampleGate* module_ = NULL;
	explicit SampleGateReverseArea(SampleGate* module) : module_(module) {}

	void onButton(const ButtonEvent& e) override {
		if (e.button == GLFW_MOUSE_BUTTON_LEFT && e.action == GLFW_PRESS) {
			if (module_) {
				bool on = module_->paramOn(SampleGate::REVERSE_PARAM);
				module_->setParam(SampleGate::REVERSE_PARAM, on ? 0.f : 1.f);
			}
			e.consume(this);
			return;
		}
		OpaqueWidget::onButton(e);
	}
};

// Vertical-drag text control for the fade-in/fade-out times. The label and
// value are painted by SampleGateWidget; this widget only owns the hit area,
// the cursor and the drag gesture.
struct SampleGateFadeArea : widget::OpaqueWidget {
	SampleGate* module_ = NULL;
	bool fadeIn_ = true;
	bool dragging_ = false;
	float dragValue_ = 0.f;
	GLFWcursor* vCursor_ = NULL;

	SampleGateFadeArea(SampleGate* module, bool fadeIn) : module_(module), fadeIn_(fadeIn) {
		vCursor_ = glfwCreateStandardCursor(GLFW_VRESIZE_CURSOR);
	}
	~SampleGateFadeArea() {
		if (vCursor_)
			glfwDestroyCursor(vCursor_);
	}

	float value() const {
		if (!module_)
			return 0.f;
		return fadeIn_ ? module_->fadeInMs_ : module_->fadeOutMs_;
	}
	void setValue(float v) {
		if (!module_)
			return;
		v = std::max(0.f, std::min(SG_MAX_FADE_MS, v));
		v = std::round(v);
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		if (fadeIn_)
			module_->fadeInMs_ = v;
		else
			module_->fadeOutMs_ = v;
	}

	void onButton(const ButtonEvent& e) override {
		if (e.button != GLFW_MOUSE_BUTTON_LEFT) {
			OpaqueWidget::onButton(e);
			return;
		}
		if (e.action == GLFW_PRESS) {
			dragging_ = true;
			dragValue_ = value();
			e.consume(this);
		} else if (e.action == GLFW_RELEASE) {
			dragging_ = false;
			e.consume(this);
		}
	}
	void onDragMove(const DragMoveEvent& e) override {
		if (!dragging_)
			return;
		float sensitivity = 10.f;
		if (APP->window->getMods() & RACK_MOD_SHIFT)
			sensitivity = 1.f;
		else if (APP->window->getMods() & RACK_MOD_CTRL)
			sensitivity = 100.f;
		dragValue_ = std::max(0.f, std::min(SG_MAX_FADE_MS, dragValue_ - e.mouseDelta.y * sensitivity));
		setValue(dragValue_);
		e.consume(this);
	}
	void onDragEnd(const DragEndEvent& e) override {
		dragging_ = false;
		e.consume(this);
	}
	void onDoubleClick(const DoubleClickEvent& e) override {
		dragging_ = false;
		setValue(0.f);
		e.consume(this);
	}
	void onHover(const HoverEvent& e) override {
		if (APP && APP->window)
			glfwSetCursor(APP->window->win, vCursor_);
		e.consume(this);
	}
	void onLeave(const LeaveEvent& e) override {
		if (APP && APP->window)
			glfwSetCursor(APP->window->win, NULL);
	}
};

// Audio-window interaction for Slice markers and waveform zoom. This is a
// plain Widget (not OpaqueWidget) so clicks outside Slice still fall through
// to ModuleWidget and can move the module normally.
struct SampleGateAudioArea : widget::Widget {
	SampleGate* module_ = NULL;
	Vec dragPos_ = Vec(0.f, 0.f);
	Vec hoverPos_ = Vec(0.f, 0.f);
	bool panning_ = false;
	float panStartX_ = 0.f;
	float panStartScroll_ = 0.f;
	GLFWcursor* hCursor_ = NULL;

	explicit SampleGateAudioArea(SampleGate* m) : module_(m) {
		hCursor_ = glfwCreateStandardCursor(GLFW_HRESIZE_CURSOR);
	}
	~SampleGateAudioArea() {
		setHoverCursor(false);
		if (hCursor_)
			glfwDestroyCursor(hCursor_);
	}

	float viewSize() const {
		return module_ ? 1.f / clamp(module_->audioZoom_, 1.f, 64.f) : 1.f;
	}
	float xToSample(float x) const {
		return module_ ? module_->audioScroll_ + (x - 8.f) / 232.f * viewSize() : 0.f;
	}
	void clampView() {
		if (!module_)
			return;
		module_->audioZoom_ = clamp(module_->audioZoom_, 1.f, 64.f);
		module_->audioScroll_ = clamp(module_->audioScroll_, 0.f, 1.f - viewSize());
	}
	int sliceAt(float x) {
		if (!module_ || module_->stretchMode_ != SGStretcher::SLICE)
			return -1;
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		int best = -1;
		float bestDist = 5.f;
		float vs = viewSize();
		for (int i = 0; i < (int)module_->sliceStarts_.size(); i++) {
			float sx = 8.f + (module_->sliceStarts_[i] - module_->audioScroll_) / vs * 232.f;
			float dist = fabsf(sx - x);
			if (dist < bestDist) {
				bestDist = dist;
				best = i;
			}
		}
		return best;
	}
	void setHoverCursor(bool resize) {
		if (APP && APP->window)
			glfwSetCursor(APP->window->win, resize ? hCursor_ : NULL);
	}
	void markEdited() {
		module_->sliceEdited_ = true;
		module_->sliceAnalysisPending_ = false;
		module_->sliceLastIndex_ = -1;
		module_->slicePlayEvent_ = -1;
	}

	void onHover(const HoverEvent& e) override {
		hoverPos_ = e.pos;
		if (module_ && module_->stretchMode_ == SGStretcher::SLICE) {
			module_->sliceHover_ = sliceAt(e.pos.x);
			setHoverCursor(module_->sliceHover_ >= 0 || module_->audioZoom_ > 1.001f);
		} else {
			setHoverCursor(false);
		}
		// Rack only sends Leave to widgets that consume Hover. Without this,
		// the resize cursor could remain latched after leaving the waveform.
		if (module_ && module_->stretchMode_ == SGStretcher::SLICE)
			e.consume(this);
	}
	void onLeave(const LeaveEvent& e) override {
		if (module_)
			module_->sliceHover_ = -1;
		setHoverCursor(false);
	}
	void onHoverScroll(const HoverScrollEvent& e) override {
		if (!module_)
			return;
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		float oldSize = viewSize();
		float anchor = xToSample(e.pos.x);
		if (APP->window->getMods() & RACK_MOD_SHIFT) {
			module_->audioScroll_ += (e.scrollDelta.y > 0.f ? -0.15f : 0.15f) * oldSize;
		} else {
			module_->audioZoom_ *= e.scrollDelta.y > 0.f ? 2.f : 0.5f;
			clampView();
			float newSize = viewSize();
			module_->audioScroll_ = anchor - (e.pos.x - 8.f) / 232.f * newSize;
		}
		clampView();
		e.consume(this);
	}
	void onButton(const ButtonEvent& e) override {
		if (!module_ || module_->stretchMode_ != SGStretcher::SLICE)
			return;
		if (e.button != GLFW_MOUSE_BUTTON_LEFT)
			return;
		if (e.action == GLFW_PRESS) {
			hoverPos_ = e.pos;
			module_->sliceDrag_ = sliceAt(e.pos.x);
			panning_ = module_->sliceDrag_ < 0 && module_->audioZoom_ > 1.001f;
			panStartX_ = e.pos.x;
			panStartScroll_ = module_->audioScroll_;
			dragPos_ = e.pos;
			e.consume(this);
		} else if (e.action == GLFW_RELEASE) {
			module_->sliceDrag_ = -1;
			panning_ = false;
			e.consume(this);
		}
	}
	void onDoubleClick(const DoubleClickEvent& e) override {
		if (!module_ || module_->stretchMode_ != SGStretcher::SLICE)
			return;
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		int idx = sliceAt(hoverPos_.x);
		if (idx >= 0) {
			module_->sliceStarts_.erase(module_->sliceStarts_.begin() + idx);
			module_->sliceHover_ = module_->sliceDrag_ = -1;
			setHoverCursor(false);
		} else if (hoverPos_.y >= 24.f && hoverPos_.y <= 56.f && module_->frames() > 1) {
			float phase = clamp(xToSample(hoverPos_.x), 0.f, 1.f);
			auto it = std::upper_bound(module_->sliceStarts_.begin(), module_->sliceStarts_.end(), phase);
			module_->sliceStarts_.insert(it, phase);
		} else {
			return;
		}
		markEdited();
		e.consume(this);
	}
	void onDragMove(const DragMoveEvent& e) override {
		if (!module_ || (module_->sliceDrag_ < 0 && !panning_))
			return;
		dragPos_ = dragPos_.plus(e.mouseDelta);
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		if (panning_) {
			// Dragging empty zoomed waveform scrolls the loop itself.
			module_->audioScroll_ = panStartScroll_ - (dragPos_.x - panStartX_) / 232.f * viewSize();
			clampView();
			e.consume(this);
			return;
		}
		int idx = module_->sliceDrag_;
		if (idx >= (int)module_->sliceStarts_.size())
			return;
		float minPhase = module_->frames() > 1 ? 1.f / (float)(module_->frames() - 1) : 0.0001f;
		float lo = idx > 0 ? module_->sliceStarts_[idx - 1] + minPhase : 0.f;
		float hi = idx + 1 < (int)module_->sliceStarts_.size() ? module_->sliceStarts_[idx + 1] - minPhase : 1.f;
		float phase = clamp(xToSample(dragPos_.x), lo, hi);
		if (phase != module_->sliceStarts_[idx]) {
			module_->sliceStarts_[idx] = phase;
			markEdited();
		}
		e.consume(this);
	}
	void onDragEnd(const DragEndEvent& e) override {
		if (module_)
			module_->sliceDrag_ = -1;
		panning_ = false;
		setHoverCursor(false);
		e.consume(this);
	}
};

struct SampleGateWidget : ModuleWidget {
	SampleGate* module_ = NULL;
	SampleGateEditor* editor_ = NULL;
	SampleGateEditorOverlay* editorOverlay_ = NULL;

	explicit SampleGateWidget(SampleGate* module) : ModuleWidget() {
		module_ = module;
		setModule(module);
		setPanel(APP->window->loadSvg(asset::plugin(pluginInstance, "res/SampleGate.svg")));
		box.size = Vec(270.f, 380.f);

		// Top row: audio in L/R, clock, reset, audio out L/R.
		addInput(createInputCentered<PJ301MPort>(Vec(32, 42), module, SampleGate::AUDIO_L_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(70, 42), module, SampleGate::AUDIO_R_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(117, 42), module, SampleGate::CLOCK_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(155, 42), module, SampleGate::RESET_INPUT));
		addOutput(createOutputCentered<PJ301MPort>(Vec(201, 42), module, SampleGate::AUDIO_OUT_L));
		addOutput(createOutputCentered<PJ301MPort>(Vec(238, 42), module, SampleGate::AUDIO_OUT_R));

		auto addToggle = [&](Vec pos, int paramId, NVGcolor color) {
			SampleGateButton* b = createParamCentered<SampleGateButton>(pos, module, paramId);
			b->ringColor = color;
			addParam(b);
		};

		// Transport: REC / PLAY / LOOP / FREEZE, with trigger inputs under REC-LOOP.
		addToggle(Vec(33, 272), SampleGate::REC_PARAM, nvgRGB(0xd2, 0x3a, 0x3a));
		addToggle(Vec(69, 272), SampleGate::PLAY_PARAM, nvgRGB(0x4a, 0x90, 0xd9));
		addToggle(Vec(105, 272), SampleGate::LOOP_PARAM, nvgRGB(0xe0, 0xa6, 0x3a));
		addToggle(Vec(160, 272), SampleGate::FREEZE_PARAM, nvgRGB(0x46, 0xc8, 0xd9));
		addInput(createInputCentered<PJ301MPort>(Vec(33, 302), module, SampleGate::REC_TRIG_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(69, 302), module, SampleGate::PLAY_TRIG_INPUT));
		addInput(createInputCentered<PJ301MPort>(Vec(105, 302), module, SampleGate::LOOP_TRIG_INPUT));

		// Start/end line up in column above S&H and PROB.
		addParam(createParamCentered<RoundSmallBlackKnob>(Vec(198, 272), module, SampleGate::START_PARAM));
		addParam(createParamCentered<RoundSmallBlackKnob>(Vec(235, 272), module, SampleGate::END_PARAM));

		// Gate/CV converter: S&H input and probability knob on the right.
		addInput(createInputCentered<PJ301MPort>(Vec(198, 302), module, SampleGate::SH_INPUT));
		addParam(createParamCentered<RoundSmallBlackKnob>(Vec(235, 302), module, SampleGate::PROB_PARAM));

		// Bottom rows: TRANX sits beside S&H; the former TRANX position is now
		// the velocity output. Existing port ids are preserved for old patches.
		// GATE_TRIG_INPUT (id 7) is intentionally left as a hole so old patches
		// keep their port ids; the input itself is no longer on the panel.
		// Mode switch raised a few pixels so the "MODE" label fits underneath.
		addParam(createParamCentered<SampleGateModeSwitch>(Vec(30, 336), module, SampleGate::MODE_PARAM));
		addInput(createInputCentered<PJ301MPort>(Vec(160, 302), module, SampleGate::V_OCT_INPUT));
		addOutput(createOutputCentered<PJ301MPort>(Vec(160, 342), module, SampleGate::VELOCITY_OUT));
		addOutput(createOutputCentered<PJ301MPort>(Vec(198, 342), module, SampleGate::V_OCT_OUT));
		addOutput(createOutputCentered<PJ301MPort>(Vec(235, 342), module, SampleGate::GATE_OUT));

		// Waveform zoom and Slice marker editing area.
		SampleGateAudioArea* audioArea = new SampleGateAudioArea(module);
		audioArea->box = Rect(Vec(11.f, 72.f), Vec(248.f, 70.f));
		addChild(audioArea);

		// Normalize checkbox hit area in the audio window.
		SampleGateNormalizeArea* normalizeArea = new SampleGateNormalizeArea(module);
		normalizeArea->box = normalizeCheckHit();
		addChild(normalizeArea);

		// Reverse playback checkbox, immediately to the right of Normalize.
		SampleGateReverseArea* reverseArea = new SampleGateReverseArea(module);
		reverseArea->box = reverseCheckHit();
		addChild(reverseArea);

		// Text-only fade controls, to the right of Reverse.
		SampleGateFadeArea* fadeInArea = new SampleGateFadeArea(module, true);
		fadeInArea->box = fadeInHit();
		addChild(fadeInArea);
		SampleGateFadeArea* fadeOutArea = new SampleGateFadeArea(module, false);
		fadeOutArea->box = fadeOutHit();
		addChild(fadeOutArea);

		// CV template editor overlay (shown when FREEZE is on).
		editor_ = new SampleGateEditor(module);
		editor_->onEdit = [this]() { openPianoRoll(); };
		addChild(editor_);
	}

	~SampleGateWidget();
	void openPianoRoll();
	void closePianoRoll();

	// Clickable Normalize checkbox in the bottom strip of the audio window.
	// The hit area also covers its label, like the editor's buttons.
	Rect normalizeCheckBox() const {
		return Rect(Vec(19.f, 131.f), Vec(8.f, 8.f));
	}
	Rect normalizeCheckHit() const {
		return Rect(Vec(15.f, 126.f), Vec(69.f, 16.f));
	}
	// Reverse checkbox and its clickable label, directly after Normalize.
	// It sits slightly left of its original position so the two fade text
	// controls fit comfortably on the right side of the strip.
	Rect reverseCheckBox() const {
		return Rect(Vec(92.f, 131.f), Vec(8.f, 8.f));
	}
	Rect reverseCheckHit() const {
		return Rect(Vec(84.f, 126.f), Vec(48.f, 16.f));
	}
	// Text-only fade controls to the right of Reverse. The whole label/value
	// area is draggable.
	Rect fadeInHit() const {
		return Rect(Vec(136.f, 126.f), Vec(60.f, 16.f));
	}
	Rect fadeOutHit() const {
		return Rect(Vec(200.f, 126.f), Vec(59.f, 16.f));
	}

	void draw(const DrawArgs& args) override {
		ModuleWidget::draw(args);
		NVGcontext* vg = args.vg;

		auto text = [&](float x, float y, const char* s, NVGcolor color, float fs = 7.f) {
			if (!APP->window->uiFont) return;
			nvgFontFaceId(vg, APP->window->uiFont->handle);
			nvgFontSize(vg, fs);
			nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
			nvgFillColor(vg, color);
			nvgText(vg, x, y, s, NULL);
		};
		auto textLeft = [&](float x, float y, const char* s, NVGcolor color, float fs = 7.f) {
			if (!APP->window->uiFont) return;
			nvgFontFaceId(vg, APP->window->uiFont->handle);
			nvgFontSize(vg, fs);
			nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
			nvgFillColor(vg, color);
			nvgText(vg, x, y, s, NULL);
		};

		NVGcolor gold = nvgRGB(0xe8, 0xb3, 0x4a);
		NVGcolor light = nvgRGB(0xdf, 0xdf, 0xe9);
		NVGcolor dim = nvgRGB(0x9a, 0x9a, 0xa8);
		NVGcolor cyan = nvgRGB(0x46, 0xc8, 0xd9);

		// Title.
		text(135.f, 11.f, "SampleGate", gold, 10.f);
		nvgBeginPath(vg);
		nvgRect(vg, 108.f, 15.f, 54.f, 2.f);
		nvgFillColor(vg, gold);
		nvgFill(vg);

		// Top row labels.
		text(32, 62, "IN L", dim, 7.f);
		text(70, 62, "IN R", dim, 7.f);
		text(117, 62, "CLOCK", dim, 7.f);
		text(155, 62, "RESET", dim, 7.f);
		text(201, 62, "OUT L", dim, 7.f);
		text(238, 62, "OUT R", dim, 7.f);

		// Red rings around output jacks (drawn over the port edge).
		auto outRing = [&](float x, float y) {
			nvgBeginPath(vg);
			nvgCircle(vg, x, y, 13.2f);
			nvgStrokeColor(vg, nvgRGB(0xc8, 0x32, 0x32));
			nvgStrokeWidth(vg, 2.2f);
			nvgStroke(vg);
		};
		outRing(201, 42);
		outRing(238, 42);
		outRing(160, 342);
		outRing(198, 342);
		outRing(235, 342);

		// Display panel: waveform overview on top, CV template editor below.
		float dx = 11.f, dy = 72.f, dw = 248.f, dh = 178.f;
		float waveTop = dy, waveBottom = dy + 70.f;
		float editorTop = dy + 76.f, editorBottom = dy + dh - 2.f;
		nvgBeginPath(vg);
		nvgRoundedRect(vg, dx, dy, dw, dh, 3.f);
		nvgFillColor(vg, nvgRGBA(0x0f, 0x11, 0x18, 0xff));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGB(0x3a, 0x3a, 0x4a));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);

		auto fittedText = [&](float x, float y, const char* s, NVGcolor color, float fs, float maxWidth) {
			if (!APP->window->uiFont) return;
			nvgFontFaceId(vg, APP->window->uiFont->handle);
			nvgFontSize(vg, fs);
			nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
			float b[4];
			nvgTextBounds(vg, x, y, s, NULL, b);
			float tw = b[2] - b[0];
			if (tw > maxWidth && tw > 0.f) {
				fs *= maxWidth / tw;
				nvgFontSize(vg, fs);
			}
			nvgFillColor(vg, color);
			nvgText(vg, x, y, s, NULL);
		};
		auto textRight = [&](float x, float y, const char* s, NVGcolor color, float fs = 7.f) {
			if (!APP->window->uiFont) return;
			nvgFontFaceId(vg, APP->window->uiFont->handle);
			nvgFontSize(vg, fs);
			nvgTextAlign(vg, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
			nvgFillColor(vg, color);
			nvgText(vg, x, y, s, NULL);
		};
		SampleGate* m = module_;
		int nSamples = 0, frames = 0;
		bool sampleOk = false, recording = false, playing = false;
		bool clockConnected = false, clockActive = false;
		bool normalizeOn = false, qPending = false, qRecording = false;
		bool reverseOn = false;
		bool sliceMode = false, slicePending = false;
		float fadeInMs = 0.f, fadeOutMs = 0.f;
		float normalizeGain = 1.f;
		double fadePassSec = 0.0;
		std::vector<float> slices;
		int sliceHover = -1, sliceDrag = -1;
		float audioViewStart = 0.f, audioViewSize = 1.f;
		int qPulseCount = 0, qPpqn = 1;
		float clockBpm = 0.f, clockPulse = 0.f, clockSyncRatio = 1.f;
		int clockMode = 0, clockSyncBeats = 4;
		double playPos = 0.0;
		std::string sampleName;
		const int wavePoints = 232;
		float waveMin[232] = {};
		float waveMax[232] = {};
		float x0 = dx + 8.f, x1 = dx + dw - 8.f;
		// The bottom strip of the audio window holds the Normalize checkbox
		// and the Quantize Record status, so the waveform ends above it.
		float y0 = waveTop + 27.f, y1 = waveBottom - 16.f;
		float w = x1 - x0, h = y1 - y0, cy = (y0 + y1) * 0.5f;
		float markerTop = waveTop + 5.f, markerBottom = waveBottom - 16.f;
		auto audioX = [&](float phase) {
			return x0 + (phase - audioViewStart) / audioViewSize * w;
		};

		if (m) {
			std::lock_guard<std::recursive_mutex> lock(m->mutex_);
			nSamples = (int)m->samples_.size();
			frames = m->frames();
			if (frames * 2 > nSamples)
				frames = nSamples / 2;
			sampleOk = nSamples >= 2 && frames > 0;
			recording = m->recording_;
			playing = m->playing_;
			playPos = m->pos_;
			sampleName = m->sampleName_;
			clockConnected = m->inputs[SampleGate::CLOCK_INPUT].isConnected();
			clockActive = m->clockActive_;
			normalizeOn = m->normalizeAudio_;
			normalizeGain = m->normalizeGain_;
			reverseOn = m->paramOn(SampleGate::REVERSE_PARAM);
			fadeInMs = m->fadeInMs_;
			fadeOutMs = m->fadeOutMs_;
			fadePassSec = m->fadePassSeconds();
			qPending = m->recordWaitBar_;
			qRecording = recording && m->recordQuantized_;
			qPulseCount = m->recordPulseCount_;
			qPpqn = m->clockPpqn_;
			clockBpm = m->clockBpm_;
			clockPulse = m->clockPulse_;
			clockMode = m->clockMode_;
			clockSyncBeats = m->clockSyncBeats_;
			clockSyncRatio = m->clockSyncRatio();
			float audioZoom = clamp(m->audioZoom_, 1.f, 64.f);
			audioViewSize = 1.f / audioZoom;
			audioViewStart = clamp(m->audioScroll_, 0.f, 1.f - audioViewSize);
			sliceMode = m->stretchMode_ == SGStretcher::SLICE;
			slicePending = m->sliceAnalysisPending_;
			if (sliceMode) {
				slices = m->sliceStarts_;
				sliceHover = m->sliceHover_;
				sliceDrag = m->sliceDrag_;
			}
			if (sampleOk) {
				// Min/max envelope: sampling a few points per pixel column keeps
				// the overview stable for long or high-frequency samples without
				// scanning hundreds of thousands of frames every UI frame.
				const int pointsPerColumn = 16;
				int viewFirst = clamp((int)(audioViewStart * frames), 0, frames - 1);
				int viewLast = clamp((int)std::ceil((audioViewStart + audioViewSize) * frames), viewFirst + 1, frames);
				int viewFrames = viewLast - viewFirst;
				for (int i = 0; i < wavePoints; i++) {
					int a = viewFirst + (int)((int64_t)i * viewFrames / wavePoints);
					int b = viewFirst + (int)((int64_t)(i + 1) * viewFrames / wavePoints);
					if (a >= frames) a = frames - 1;
					if (b <= a) b = a + 1;
					if (b > frames) b = frames;
					float mn = 1.f, mx = -1.f;
					for (int k = 0; k < pointsPerColumn; k++) {
						int idx = a + (int)((int64_t)(b - a) * k / pointsPerColumn);
						if (idx < 0) idx = 0;
						if (idx >= frames) idx = frames - 1;
						int si = idx * 2;
						if (si + 1 >= nSamples)
							break;
						float v = 0.5f * (m->samples_[si] + m->samples_[si + 1]) * normalizeGain;
						v = clamp(v, -1.f, 1.f);
						if (v < mn) mn = v;
						if (v > mx) mx = v;
					}
					if (mn > mx)
						mn = mx = 0.f;
					waveMin[i] = mn;
					waveMax[i] = mx;
				}
			}
		}

		nvgSave(vg);
		nvgScissor(vg, dx, waveTop, dw, waveBottom - waveTop);
		if (!sampleOk) {
			text(135, (waveTop + waveBottom) * 0.5f - 6.f, "No sample loaded", dim, 8.f);
			text(135, (waveTop + waveBottom) * 0.5f + 10.f, "Drop a WAV file here", nvgRGB(0x70, 0x70, 0x80), 7.f);
		} else {
			// Center line.
			nvgBeginPath(vg);
			nvgMoveTo(vg, x0, cy);
			nvgLineTo(vg, x1, cy);
			nvgStrokeColor(vg, nvgRGBA(0x60, 0x70, 0x88, 0x55));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);

			// Waveform envelope from the snapshot taken under the module lock.
			float amp = (h * 0.5f) * 0.92f;
			nvgBeginPath(vg);
			for (int i = 0; i < wavePoints; i++) {
				float x = x0 + (float)i;
				float top = cy - waveMax[i] * amp;
				float bottom = cy - waveMin[i] * amp;
				if (top > bottom) {
					float t = top;
					top = bottom;
					bottom = t;
				}
				nvgMoveTo(vg, x, top);
				nvgLineTo(vg, x, bottom);
			}
			nvgStrokeColor(vg, nvgRGBA(0x7a, 0xb2, 0xd8, 0xe0));
			nvgStrokeWidth(vg, 1.1f);
			nvgStroke(vg);

			// Slice markers share the zoomed audio coordinate system.
			if (sliceMode) {
				float previousX = -1e9f;
				for (int i = 0; i < (int)slices.size(); i++) {
					float x = audioX(slices[i]);
					if (x < x0 - 2.f || x > x1 + 2.f)
						continue;
					bool active = i == sliceHover || i == sliceDrag;
					nvgBeginPath(vg);
					nvgMoveTo(vg, x, y0);
					nvgLineTo(vg, x, y1);
					nvgStrokeColor(vg, active ? nvgRGB(0xff, 0xe0, 0x80) : nvgRGBA(0x46, 0xc8, 0xd9, 0xb0));
					nvgStrokeWidth(vg, active ? 2.f : 1.f);
					nvgStroke(vg);
					if (audioViewSize < 0.25f && x - previousX > 24.f)
						textLeft(x + 2.f, y0 + 3.f, string::f("%d", i + 1).c_str(), dim, 6.f);
					previousX = x;
				}
			}

			// Start and end marker lines, spanning the display height.
			float sx = audioX(clamp(m->params[SampleGate::START_PARAM].getValue(), 0.f, 1.f));
			float ex = audioX(clamp(m->params[SampleGate::END_PARAM].getValue(), 0.f, 1.f));
			nvgBeginPath(vg);
			nvgMoveTo(vg, sx, markerTop);
			nvgLineTo(vg, sx, markerBottom);
			nvgStrokeColor(vg, gold);
			nvgStrokeWidth(vg, 1.4f);
			nvgStroke(vg);
			nvgBeginPath(vg);
			nvgMoveTo(vg, ex, markerTop);
			nvgLineTo(vg, ex, markerBottom);
			nvgStrokeColor(vg, nvgRGB(0xe0, 0x70, 0x40));
			nvgStrokeWidth(vg, 1.4f);
			nvgStroke(vg);

			// Fade envelope, anchored to the START/END markers. It uses the
			// same pass duration as the audio engine, so the curve matches what
			// is heard, including Reverse and Slice+Groove.
			if (fadeInMs > 0.f || fadeOutMs > 0.f) {
				float regionW = ex - sx;
				if (fadePassSec > 0.0 && regionW > 0.f) {
					float inPhase = (float)((double)fadeInMs / 1000.0 / fadePassSec);
					float outPhase = (float)((double)fadeOutMs / 1000.0 / fadePassSec);
					auto envelope = [&](float p) {
						float g = 1.f;
						if (inPhase > 0.f)
							g *= SampleGate::fadeCurve(p / inPhase);
						if (outPhase > 0.f)
							g *= SampleGate::fadeCurve((1.f - p) / outPhase);
						return g;
					};
					const int segments = 32;
					nvgBeginPath(vg);
					for (int i = 0; i <= segments; i++) {
						float p = (float)i / (float)segments;
						float x = reverseOn ? (ex - regionW * p) : (sx + regionW * p);
						float y = y1 - envelope(p) * (y1 - y0);
						if (i == 0)
							nvgMoveTo(vg, x, y);
						else
							nvgLineTo(vg, x, y);
					}
					nvgStrokeColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0x90));
					nvgStrokeWidth(vg, 1.1f);
					nvgStroke(vg);
				}
			}

			// Playhead.
			if (playing) {
				float pxpos = audioX((float)(playPos / (double)frames));
				if (pxpos < x0) pxpos = x0;
				if (pxpos > x1) pxpos = x1;
				nvgBeginPath(vg);
				nvgMoveTo(vg, pxpos, markerTop);
				nvgLineTo(vg, pxpos, markerBottom);
				nvgStrokeColor(vg, nvgRGB(0xff, 0xe0, 0x80));
				nvgStrokeWidth(vg, 1.f);
				nvgStroke(vg);
			}

			// Filename is painted last so the marker lines never hide it. It
			// always sits one line below the waveform header, which may hold
			// the clock mode, the Q-REC/Slice status and the tempo.
			fittedText(135, dy + 20.f, sampleName.c_str(), light, 7.f, dw - 18.f);
		}

		// Bottom strip of the audio window: Normalize checkbox on the left,
		// Quantize Record status on the right.
		Rect nc = normalizeCheckBox();
		nvgBeginPath(vg);
		nvgRoundedRect(vg, nc.pos.x, nc.pos.y, nc.size.x, nc.size.y, 1.5f);
		nvgFillColor(vg, normalizeOn ? nvgRGBA(0x46, 0xc8, 0xd9, 0x40) : nvgRGBA(0xff, 0xff, 0xff, 0x08));
		nvgFill(vg);
		nvgStrokeColor(vg, normalizeOn ? cyan : nvgRGB(0x5a, 0x5a, 0x6e));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
		if (normalizeOn) {
			nvgBeginPath(vg);
			nvgMoveTo(vg, nc.pos.x + 1.8f, nc.pos.y + 4.2f);
			nvgLineTo(vg, nc.pos.x + 3.6f, nc.pos.y + 6.2f);
			nvgLineTo(vg, nc.pos.x + 6.4f, nc.pos.y + 1.8f);
			nvgStrokeColor(vg, cyan);
			nvgStrokeWidth(vg, 1.4f);
			nvgStroke(vg);
		}
		textLeft(nc.pos.x + 12.f, nc.pos.y + nc.size.y * 0.5f, "Normalize audio", normalizeOn ? light : dim, 6.5f);

		// Reverse playback checkbox, to the right of Normalize.
		Rect rc = reverseCheckBox();
		nvgBeginPath(vg);
		nvgRoundedRect(vg, rc.pos.x, rc.pos.y, rc.size.x, rc.size.y, 1.5f);
		nvgFillColor(vg, reverseOn ? nvgRGBA(0x46, 0xc8, 0xd9, 0x40) : nvgRGBA(0xff, 0xff, 0xff, 0x08));
		nvgFill(vg);
		nvgStrokeColor(vg, reverseOn ? cyan : nvgRGB(0x5a, 0x5a, 0x6e));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
		if (reverseOn) {
			nvgBeginPath(vg);
			nvgMoveTo(vg, rc.pos.x + 1.8f, rc.pos.y + 4.2f);
			nvgLineTo(vg, rc.pos.x + 3.6f, rc.pos.y + 6.2f);
			nvgLineTo(vg, rc.pos.x + 6.4f, rc.pos.y + 1.8f);
			nvgStrokeColor(vg, cyan);
			nvgStrokeWidth(vg, 1.4f);
			nvgStroke(vg);
		}
		textLeft(rc.pos.x + 12.f, rc.pos.y + rc.size.y * 0.5f, "Reverse", reverseOn ? light : dim, 6.5f);

		// Text-only fade controls to the right of Reverse. The label/value
		// areas are draggable SampleGateFadeArea widgets.
		float fadeY = rc.pos.y + rc.size.y * 0.5f;
		textLeft(137.f, fadeY, "F. in", fadeInMs > 0.f ? light : dim, 6.5f);
		textRight(194.f, fadeY, string::f("%dms", (int)std::lround(fadeInMs)).c_str(),
			fadeInMs > 0.f ? cyan : dim, 6.5f);
		textLeft(201.f, fadeY, "F. out", fadeOutMs > 0.f ? light : dim, 6.5f);
		textRight(257.f, fadeY, string::f("%dms", (int)std::lround(fadeOutMs)).c_str(),
			fadeOutMs > 0.f ? cyan : dim, 6.5f);
		nvgBeginPath(vg);
		nvgMoveTo(vg, 198.f, rc.pos.y + 3.f);
		nvgLineTo(vg, 198.f, rc.pos.y + rc.size.y - 3.f);
		nvgStrokeColor(vg, nvgRGB(0x3a, 0x3a, 0x4a));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);

		// Q-REC and Slice status live in the waveform header, between the
		// clock mode and the tempo, so they stay clear of the strip controls
		// and of the fade envelope at the region edges.
		float statusY = dy + 9.f;
		if (qPending) {
			text(135.f, statusY, "Q-REC: next bar", gold, 6.5f);
		} else if (qRecording) {
			int totalBeats = std::max(1, clockSyncBeats);
			int beatsDone = qPulseCount / std::max(1, qPpqn);
			std::string q = totalBeats >= 4
				? string::f("Q-REC %d/%d bars", beatsDone / 4 + 1, totalBeats / 4)
				: string::f("Q-REC %d/%d beats", beatsDone + 1, totalBeats);
			text(135.f, statusY, q.c_str(), nvgRGB(0xff, 0x60, 0x60), 6.5f);
		} else if (sliceMode) {
			std::string s = slicePending ? "Analyzing slices..." : string::f("%d slices", (int)slices.size());
			text(135.f, statusY, s.c_str(), dim, 6.5f);
		}
		if (clockConnected) {
			std::string left;
			std::string length = sgSyncLengthName(clockSyncBeats);
			if (clockMode == 0) {
				// Slice plays at natural rate; the clock remains available for
				// bar lengths, Q-REC and independent templates, not varispeed.
				if (m->stretchMode_ == SGStretcher::SLICE)
					left = "SLICE " + length;
				else if (clockBpm > 0.f && !clockActive)
					left = "HOLD " + length;
				else
					left = "SYNC " + length;
			}
			else if (clockMode == 1)
				left = "RETRIG";
			else
				left = "IGNORE";
			std::string right = clockBpm > 0.f ? string::f("%.1f BPM", clockBpm) : "CLK --";
			if (clockMode == 0 && clockBpm > 0.f && fabsf(clockSyncRatio - 1.f) > 0.005f)
				right += string::f("  %.2fx", clockSyncRatio);
			if (clockMode == 0 && m->stretchMode_ != SGStretcher::TAPE && m->stretchMode_ != SGStretcher::SLICE)
				left += (m->stretchMode_ == SGStretcher::WSOLA) ? " [WSOLA]" : " [PV]";
			NVGcolor clockColor = clockPulse > 0.f ? gold : (clockActive ? light : dim);
			textLeft(dx + 8.f, dy + 9.f, left.c_str(), clockColor, 6.5f);
			textRight(dx + dw - 8.f, dy + 9.f, right.c_str(), clockColor, 6.5f);
		}
		nvgRestore(vg);

		bool frozen = module_ ? module_->templateFrozen_ : false;
		bool armed = module_ ? module_->freezeArmed_ : false;
		bool capturing = armed && module_->templateCycleActive_;

		// Divider between the waveform overview and the CV template editor.
		nvgBeginPath(vg);
		nvgMoveTo(vg, dx + 1.f, waveBottom + 3.f);
		nvgLineTo(vg, dx + dw - 1.f, waveBottom + 3.f);
		nvgStrokeColor(vg, nvgRGB(0x3a, 0x3a, 0x4a));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);

		if (!frozen) {
			// CV template editor placeholder shown while FREEZE is off or
			// while an armed capture waits for the next START.
			nvgSave(vg);
			nvgScissor(vg, dx + 1.f, editorTop, dw - 2.f, editorBottom - editorTop);
			float gx0 = dx + 8.f, gx1 = dx + dw - 8.f;
			float gy0 = editorTop + 16.f, gy1 = editorBottom - 6.f;
			nvgStrokeColor(vg, nvgRGBA(0x4a, 0x4a, 0x5e, 0x55));
			nvgStrokeWidth(vg, 1.f);
			for (int i = 0; i <= 4; i++) {
				float y = gy0 + (gy1 - gy0) * (float)i / 4.f;
				nvgBeginPath(vg);
				nvgMoveTo(vg, gx0, y);
				nvgLineTo(vg, gx1, y);
				nvgStroke(vg);
			}
			for (int i = 0; i <= 8; i++) {
				float x = gx0 + (gx1 - gx0) * (float)i / 8.f;
				nvgBeginPath(vg);
				nvgMoveTo(vg, x, gy0);
				nvgLineTo(vg, x, gy1);
				nvgStroke(vg);
			}
			textLeft(dx + 8.f, editorTop + 7.f, "CV TEMPLATE", gold, 6.5f);
			if (capturing)
				textRight(dx + dw - 8.f, editorTop + 7.f, "RECORDING", nvgRGB(0xff, 0x60, 0x60), 6.f);
			else if (armed)
				textRight(dx + dw - 8.f, editorTop + 7.f, "ARMED", gold, 6.f);
			else
				textRight(dx + dw - 8.f, editorTop + 7.f, "FREEZE TO EDIT", dim, 6.f);
			if (armed) {
				text(135.f, (gy0 + gy1) * 0.5f - 4.f, capturing ? "Recording this cycle" : "Waiting for START", gold, 7.5f);
				text(135.f, (gy0 + gy1) * 0.5f + 9.f, capturing ? "freezes at END" : "the next full cycle will be captured", nvgRGB(0x70, 0x70, 0x80), 6.5f);
			} else {
				text(135.f, (gy0 + gy1) * 0.5f - 4.f, "Freeze to capture", dim, 7.5f);
				text(135.f, (gy0 + gy1) * 0.5f + 9.f, "the last loop as a CV template", nvgRGB(0x70, 0x70, 0x80), 6.5f);
			}
			nvgRestore(vg);
		}

		if (recording || qPending) {
			// Red while capturing, gold while Q-REC waits for the next bar.
			NVGcolor recColor = recording ? nvgRGB(0xe0, 0x3a, 0x3a) : gold;
			nvgBeginPath(vg);
			nvgRoundedRect(vg, dx, dy, dw, dh, 3.f);
			nvgStrokeColor(vg, recColor);
			nvgStrokeWidth(vg, 2.f);
			nvgStroke(vg);
			nvgBeginPath(vg);
			nvgCircle(vg, dx + 10.f, dy + 10.f, 3.f);
			nvgFillColor(vg, recording ? nvgRGB(0xff, 0x40, 0x40) : gold);
			nvgFill(vg);
		}

		// Transport labels.
		text(33, 253, "REC", light, 7.f);
		text(69, 253, "PLAY", light, 7.f);
		text(105, 253, "LOOP", light, 7.f);
		text(160, 253, "FREEZE", light, 7.f);
		text(198, 253, "START", light, 7.f);
		text(235, 253, "END", light, 7.f);

		// Converter controls.
		text(160, 320, "TRANX", dim, 7.f);
		text(198, 320, "S&H", dim, 7.f);
		text(235, 320, "PROB", dim, 7.f);
		textLeft(46, 322, "MELODY", dim, 7.f);
		textLeft(46, 334, "HARMONY", dim, 7.f);
		textLeft(46, 346, "GROOVE", dim, 7.f);
		text(30, 362, "MODE", dim, 6.5f);

		// Bottom jack labels.
		text(160, 362, "VELOCITY", dim, 6.f);
		text(198, 362, "V/OCT", dim, 7.f);
		text(235, 362, "GATE", dim, 7.f);

		// Draw the CV template editor on top of the display once the armed
		// capture has frozen a full cycle.
		if (frozen && editor_) {
			if (!editor_->visible)
				editor_->show();
			editor_->render(vg);
		} else if (editor_ && editor_->visible) {
			editor_->hide();
		}
	}

	void onPathDrop(const PathDropEvent& e) override {
		SampleGate* m = module_;
		if (m && !e.paths.empty()) {
			for (const std::string& path : e.paths) {
				std::string ext = system::getExtension(path);
				std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
				if (ext == ".wav") {
					m->loadWav(path);
					break;
				}
			}
			e.consume(this);
		}
	}

	std::string clockModeText() {
		if (!module_) return "";
		if (module_->clockMode_ == 0) return "Tempo sync";
		if (module_->clockMode_ == 1) return "Retrigger";
		return "Ignore";
	}

	std::string syncLengthText() {
		if (!module_) return "";
		return sgSyncLengthName(module_->clockSyncBeats_);
	}

	double regionSeconds() {
		if (!module_) return 0.0;
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		if (module_->wavSampleRate_ <= 0.f) return 0.0;
		int f = module_->frames();
		if (f <= 0) return 0.0;
		int s = module_->startFrame();
		int e = module_->endFrameClamped();
		return (double)(e - s) / (double)module_->wavSampleRate_;
	}

	// Nearest musical length for the current region at the measured tempo.
	int fittedSyncBeats() {
		if (!module_) return 0;
		std::lock_guard<std::recursive_mutex> lock(module_->mutex_);
		double duration = regionSeconds();
		float bpm = module_->clockBpm_;
		if (duration <= 0.0 || bpm <= 0.f) return 0;
		double beats = duration * (double)bpm / 60.0;
		const int options[7] = {1, 2, 4, 8, 16, 32, 64};
		int best = 1;
		double bestError = 1e9;
		for (int i = 0; i < 7; i++) {
			double error = fabs(log(beats / (double)options[i]));
			if (error < bestError) {
				bestError = error;
				best = options[i];
			}
		}
		return best;
	}

	static std::string syncLengthMenuName(int beats) {
		if (beats == 1) return "1 beat";
		if (beats == 2) return "2 beats";
		if (beats == 4) return "1 bar (4)";
		if (beats == 8) return "2 bars (8)";
		if (beats == 16) return "4 bars (16)";
		if (beats == 32) return "8 bars (32)";
		return "16 bars (64)";
	}

	std::string clockPpqnText() {
		if (!module_) return "";
		return string::f("%d PPQN", module_->clockPpqn_);
	}

	std::string stretchModeText() {
		if (!module_) return "";
		switch (module_->stretchMode_) {
			case SGStretcher::TAPE: return "Tape";
			case SGStretcher::WSOLA: return "Drums";
			case SGStretcher::SLICE: return "Slice";
			default: return "Tonal";
		}
	}

	void applyStretchMode(int mode) {
		if (module_) {
			// PHASE_VOCODER is intentionally disabled in the menu.
			module_->stretchMode_ = (mode == SGStretcher::WSOLA || mode == SGStretcher::SLICE) ? mode : SGStretcher::TAPE;
			module_->stretchNeedsReset_ = true;
			module_->sliceLastIndex_ = -1;
			if (mode == SGStretcher::SLICE && module_->sliceStarts_.empty())
				module_->requestSliceAnalysis(false, true);
		}
	}

	void step() override {
		ModuleWidget::step();
		if (!module_)
			return;
		// Export finished REC captures from the UI thread, never from the
		// audio thread. An unavailable destination only produces a warning;
		// the recording itself remains available for the session.
		std::string error;
		if (module_->processPendingRecordingSave(error) && !error.empty())
			osdialog_message(OSDIALOG_WARNING, OSDIALOG_OK, error.c_str());
		module_->processPendingSliceAnalysis();
	}

	void chooseRecordingFolder() {
		std::string dir = sgRecordingBasePath();
		if (dir.empty())
			dir = asset::user("");
		char* pathC = osdialog_file(OSDIALOG_OPEN_DIR, dir.c_str(), NULL, NULL);
		if (!pathC)
			return;
		std::string path = pathC;
		free(pathC);
		if (!path.empty() && !sgSetRecordingBasePath(path))
			osdialog_message(OSDIALOG_WARNING, OSDIALOG_OK,
				"SampleGate: could not save the recordings folder preference.");
	}

	void toggleSaveRecordingWithPatch() {
		SampleGate* m = module_;
		if (!m)
			return;
		bool enable = false;
		{
			std::lock_guard<std::recursive_mutex> lock(m->mutex_);
			enable = !m->saveRecordingWithPatch_;
		}
		// The first enable asks where REC captures should be stored. Cancelling
		// that dialog leaves the option off instead of saving to a hidden path.
		if (enable && sgRecordingBasePath().empty()) {
			chooseRecordingFolder();
			if (sgRecordingBasePath().empty())
				return;
		}
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		m->saveRecordingWithPatch_ = enable;
	}

	void appendContextMenu(ui::Menu* menu) override {
		SampleGate* m = module_;
		menu->addChild(createMenuItem("Load WAV file", m && m->hasSample() ? "loaded" : "",
			[this]() { if (module_) module_->loadSampleDialog(); }));
		menu->addChild(createMenuItem("Clear sample", m && m->hasSample() ? "loaded" : "",
			[this]() { if (module_) module_->clearSample(); }));
		if (m) {
			menu->addChild(createCheckMenuItem("Save recording with patch", "",
				[=]() { return m->saveRecordingWithPatch_; },
				[this]() { toggleSaveRecordingWithPatch(); }));
			std::string recDir = sgRecordingBasePath();
			if (recDir.size() > 52)
				recDir = "..." + recDir.substr(recDir.size() - 49);
			menu->addChild(createMenuItem("Recordings folder...", recDir.empty() ? "not set" : recDir,
				[this]() { chooseRecordingFolder(); }));
		}

		menu->addChild(new ui::MenuSeparator);
		menu->addChild(createMenuLabel("Clock"));
		if (m) {
			float detectedBpm = 0.f;
			{
				std::lock_guard<std::recursive_mutex> lock(m->mutex_);
				detectedBpm = m->clockBpm_;
			}
			menu->addChild(createMenuLabel(string::f("Detected: %.1f BPM", detectedBpm)));
			double duration = regionSeconds();
			if (duration > 0.0)
				menu->addChild(createMenuLabel(string::f("Region: %.2f s", duration)));
			int fit = fittedSyncBeats();
			menu->addChild(createMenuItem("Fit region to clock",
				fit > 0 ? string::f("%d beats", fit) : "",
				[=]() { if (fit > 0) m->clockSyncBeats_ = fit; }, fit <= 0));
			menu->addChild(createSubmenuItem("Clock mode", clockModeText(), [=](ui::Menu* menu) {
				menu->addChild(createCheckMenuItem("Tempo sync (varispeed)", "",
					[=]() { return m->clockMode_ == 0; }, [=]() { m->clockMode_ = 0; }));
				menu->addChild(createCheckMenuItem("Retrigger", "",
					[=]() { return m->clockMode_ == 1; }, [=]() { m->clockMode_ = 1; }));
				menu->addChild(createCheckMenuItem("Ignore", "",
					[=]() { return m->clockMode_ == 2; }, [=]() { m->clockMode_ = 2; }));
			}));
			menu->addChild(createSubmenuItem("Sync length", syncLengthText(), [=](ui::Menu* menu) {
				const int beats[7] = {1, 2, 4, 8, 16, 32, 64};
				float bpm = detectedBpm;
				for (int i = 0; i < 7; i++) {
					int b = beats[i];
					std::string detail;
					if (bpm > 0.f && duration > 0.0) {
						double target = (60.0 / (double)bpm) * (double)b;
						detail = string::f("%.2f s  %.2fx", target, duration / target);
					}
					menu->addChild(createCheckMenuItem(syncLengthMenuName(b), detail,
						[=]() { return m->clockSyncBeats_ == b; }, [=]() { m->clockSyncBeats_ = b; }));
				}
			}));
			// Quantized audio recording: REC waits for the next bar time 1 and
			// stops after the Sync length selected above. No pre-roll count.
			menu->addChild(createCheckMenuItem("Quantize Record", sgSyncLengthName(m->clockSyncBeats_),
				[=]() { return m->quantizeRecord_; },
				[=]() { m->quantizeRecord_ = !m->quantizeRecord_; }));
			menu->addChild(createSubmenuItem("Clock PPQN", clockPpqnText(), [=](ui::Menu* menu) {
				const int ppqns[5] = {1, 2, 4, 8, 24};
				for (int i = 0; i < 5; i++) {
					int p = ppqns[i];
					menu->addChild(createCheckMenuItem(string::f("%d PPQN", p), "",
						[=]() { return m->clockPpqn_ == p; }, [=]() { m->clockPpqn_ = p; m->resetClockTracking(); }));
				}
			}));
			menu->addChild(createSubmenuItem("Time stretch", stretchModeText(), [=](ui::Menu* menu) {
				menu->addChild(createCheckMenuItem("Tape (varispeed)", "",
					[=]() { return m->stretchMode_ == SGStretcher::TAPE; }, [=]() { applyStretchMode(SGStretcher::TAPE); }));
				menu->addChild(createCheckMenuItem("Drums (WSOLA)", "",
					[=]() { return m->stretchMode_ == SGStretcher::WSOLA; }, [=]() { applyStretchMode(SGStretcher::WSOLA); }));
				menu->addChild(createCheckMenuItem("Slice", "",
					[=]() { return m->stretchMode_ == SGStretcher::SLICE; }, [=]() { applyStretchMode(SGStretcher::SLICE); }));
				menu->addChild(createCheckMenuItem("Tonal (phase vocoder)", "",
					[=]() { return m->stretchMode_ == SGStretcher::PHASE_VOCODER; }, [=]() { applyStretchMode(SGStretcher::PHASE_VOCODER); }, true, false));
			}));
			menu->addChild(createCheckMenuItem("Reverse playback", "END to START",
				[=]() { return m->paramOn(SampleGate::REVERSE_PARAM); },
				[=]() { m->setParam(SampleGate::REVERSE_PARAM, m->paramOn(SampleGate::REVERSE_PARAM) ? 0.f : 1.f); }));
			if (m->stretchMode_ == SGStretcher::SLICE) {
				ui::Slider* sSlices = new ui::Slider;
				sSlices->quantity = new SGSliceSensitivityQuantity(m);
				sSlices->box.size.x = 220.f;
				menu->addChild(sSlices);
				menu->addChild(createMenuItem("Recalculate slices", m->sliceEdited_ ? "discards edits" : "",
					[=]() { m->requestSliceAnalysis(true, true); }, m->frames() <= 0));
			}
			{
				ui::Slider* sGate = new ui::Slider;
				sGate->quantity = new SGGateDurationQuantity(&m->gateDuration_);
				sGate->box.size.x = 220.f;
				menu->addChild(sGate);
			}
			{
				ui::Slider* sPitch = new ui::Slider;
				sPitch->quantity = new SGFloatQuantity(&m->pitchSensitivity_, 0.f, 100.f, 0.f, "Pitch sensitivity");
				sPitch->box.size.x = 220.f;
				menu->addChild(sPitch);
			}
			menu->addChild(createSubmenuItem("Harmony voices", string::f("%d", m->chordVoices_), [=](ui::Menu* menu) {
				for (int v = 1; v <= SampleGate::SG_MAX_CHORD_VOICES; v++) {
					menu->addChild(createCheckMenuItem(string::f("%d voice%s", v, v == 1 ? "" : "s"), "",
						[=]() { return m->chordVoices_ == v; },
						[=]() { m->chordVoices_ = v; }));
				}
			}));

			menu->addChild(new ui::MenuSeparator);
			menu->addChild(createMenuLabel("CV Template"));
			menu->addChild(createMenuItem("Record one cycle", m->templateValid_ ? "captured" : "",
				[=]() {
					std::lock_guard<std::recursive_mutex> lock(m->mutex_);
					m->beginTemplateCycle();
				}));
			menu->addChild(createMenuItem("Clear template", "",
				[=]() {
					closePianoRoll();
					std::lock_guard<std::recursive_mutex> lock(m->mutex_);
					m->clearTemplate();
				}));
			menu->addChild(createCheckMenuItem("Snap pitch to semitones", "",
				[=]() { return m->templateSnapSemitones_; },
				[=]() { m->templateSnapSemitones_ = !m->templateSnapSemitones_; }));
			auto snapText = [](float v) -> std::string {
				if (v <= 0.f) return "Off";
				if (v >= 4.f) return "1 bar";
				if (v >= 2.f) return "1/2";
				if (v >= 1.f) return "1/4";
				if (v >= 0.5f) return "1/8";
				if (v >= 0.25f) return "1/16";
				return "1/32";
			};
			menu->addChild(createSubmenuItem("Snap note start", snapText(m->templateSnapBeats_), [=](ui::Menu* menu) {
				struct SnapOpt { const char* label; float value; };
				const SnapOpt opts[] = {
					{"Off", 0.f}, {"1/32", 0.125f}, {"1/16", 0.25f},
					{"1/8", 0.5f}, {"1/4", 1.f}, {"1/2", 2.f}, {"1 bar", 4.f}
				};
				for (const auto& opt : opts) {
					float v = opt.value;
					menu->addChild(createCheckMenuItem(opt.label, "",
						[=]() { return fabsf(m->templateSnapBeats_ - v) < 0.001f; },
						[=]() { m->templateSnapBeats_ = v; }));
				}
			}));
		}
	}
};

#include "SampleGateEditorOverlay.hpp"

Model* modelSampleGate = createModel<SampleGate, SampleGateWidget>("SampleGate");
