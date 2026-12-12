#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>

// Streaming time-stretcher for SampleGate.
//
// The engine reads a stereo region from memory at its natural pitch and
// produces output at the Rack sample rate. Tempo is changed with WSOLA
// (waveform-similarity overlap-add); a small resampler after the stretcher
// applies V/OCT pitch without changing the loop duration.
class SGStretcher {
public:
	enum Mode {
		TAPE = 0,
		WSOLA = 1,
		PHASE_VOCODER = 2,
		// Module-level slice engine. SGStretcher never renders this mode;
		// SampleGate keeps the audio continuous while slices drive the CV.
		SLICE = 3,
	};

	struct Source {
		const float* data = nullptr; // interleaved L,R
		int frames = 0;
		int start = 0;
		int end = 0;
		float rateRatio = 1.f; // source frames per output sample
		bool loop = false;
		// The timeline still advances from start to end; every source read is
		// mirrored inside the region, so the same WSOLA machinery plays the
		// region backwards without allocating a reversed copy of the sample.
		bool reverse = false;
	};

	void reset(Mode mode, const Source& src, double startFrame) {
		mode_ = mode;
		src_ = src;
		ta_ = (double)startFrame;
		nominalPos_ = (double)startFrame;
		started_ = false;
		sourceDone_ = false;
		finished_ = false;
		tailBlocks_ = 0;
		outPos_ = 0;
		std::memset(accL_, 0, sizeof(accL_));
		std::memset(accR_, 0, sizeof(accR_));
		std::memset(tailL_, 0, sizeof(tailL_));
		std::memset(tailR_, 0, sizeof(tailR_));
		rsWrite_ = 0;
		rsBase_ = 0;
		rsAvail_ = 0;
		rsFrac_ = 0.0;
	}

	// tempo: final playback speed (1 = natural), pitch: final pitch multiplier.
	// Returns false when a one-shot region has been fully consumed.
	bool render(float& outL, float& outR, float tempo, float pitch) {
		outL = 0.f;
		outR = 0.f;
		if (mode_ == TAPE || mode_ == SLICE || finished_)
			return false;

		pitch = clampF(pitch, 0.0625f, 16.f);
		// The stretcher runs at natural pitch; the post-resampler applies the
		// pitch shift. Compensate its duration change so the final tempo is
		// exactly `tempo`.
		float stretchTempo = clampF(tempo / pitch, 0.02f, 50.f);

		if (mode_ == PHASE_VOCODER) {
			if (!renderPv(outL, outR, stretchTempo))
				return false;
			return true;
		}

		if (std::fabs(pitch - 1.f) < 1e-6f) {
			if (!renderStretched(outL, outR, stretchTempo))
				return false;
			return true;
		}

		int need = (int)std::ceil(pitch) + 2;
		if (need > RS_BUF - 2)
			need = RS_BUF - 2;
		while (rsAvail_ < need) {
			float l = 0.f, r = 0.f;
			if (!renderStretched(l, r, stretchTempo))
				break;
			if (!push(l, r))
				break;
		}

		if (rsAvail_ < 2) {
			if (rsAvail_ == 1) {
				outL = rsL_[rsBase_];
				outR = rsR_[rsBase_];
				rsBase_ = (rsBase_ + 1) % RS_BUF;
				rsAvail_--;
			}
			return rsAvail_ > 0;
		}

		int i0 = rsBase_;
		int i1 = (rsBase_ + 1) % RS_BUF;
		float frac = (float)rsFrac_;
		outL = rsL_[i0] * (1.f - frac) + rsL_[i1] * frac;
		outR = rsR_[i0] * (1.f - frac) + rsR_[i1] * frac;

		rsFrac_ += (double)pitch;
		int consume = (int)std::floor(rsFrac_);
		if (consume > rsAvail_)
			consume = rsAvail_;
		if (consume > 0) {
			rsBase_ = (rsBase_ + consume) % RS_BUF;
			rsAvail_ -= consume;
			rsFrac_ -= (double)consume;
		}
		return true;
	}

	double position() const {
		if (src_.end <= src_.start)
			return (double)src_.start;
		double p = wrapPos(ta_);
		if (src_.reverse) {
			p = (double)(src_.start + src_.end - 1) - p;
			if (p < (double)src_.start) p = (double)src_.start;
			if (p >= (double)src_.end) p = (double)(src_.end - 1);
		}
		return p;
	}

	bool finished() const { return finished_; }
	Mode mode() const { return mode_; }

private:
	static constexpr int WS_N = 1024;
	static constexpr int WS_HS = 512;
	static constexpr int WS_SEARCH = 128;
	static constexpr int RS_BUF = 128;

	Mode mode_ = TAPE;
	Source src_;
	double ta_ = 0.0;
	// Ideal source position, advanced by exactly one hop per grain. WSOLA's
	// similarity search may move ta_ a few samples for phase alignment, but
	// using that aligned position as the next nominal would accumulate tempo
	// drift on periodic material.
	double nominalPos_ = 0.0;
	bool started_ = false;
	bool sourceDone_ = false;
	bool finished_ = false;
	int tailBlocks_ = 0;
	int outPos_ = 0;

	// Phase vocoder state.
	float pvFrameL_[WS_N] = {};
	float pvFrameR_[WS_N] = {};
	float pvReL_[WS_N] = {};
	float pvImL_[WS_N] = {};
	float pvReR_[WS_N] = {};
	float pvImR_[WS_N] = {};
	float pvMagL_[WS_N / 2 + 1] = {};
	float pvMagR_[WS_N / 2 + 1] = {};
	float pvPhaseL_[WS_N / 2 + 1] = {};
	float pvPhaseR_[WS_N / 2 + 1] = {};
	float pvSumL_[WS_N / 2 + 1] = {};
	float pvSumR_[WS_N / 2 + 1] = {};
	float pvLastL_[WS_N / 2 + 1] = {};
	float pvLastR_[WS_N / 2 + 1] = {};

	float accL_[WS_N] = {};
	float accR_[WS_N] = {};
	float tailL_[WS_N] = {};
	float tailR_[WS_N] = {};
	// Mono correlation data for the WSOLA similarity search. Precomputing the
	// tail and, at the common rateRatio == 1, the whole search window avoids
	// repeating two interpolated stereo reads for every candidate and point.
	float tailMono_[WS_N - WS_HS] = {};
	float searchMono_[2 * WS_SEARCH + (WS_N - WS_HS)] = {};
	// Same idea for non-integer source rates, at one-source-frame resolution
	// and with cheap interpolation inside the search. Fixed storage covers
	// rate ratios up to 8 without allocating in the audio thread.
	float searchWindow_[2 * WS_SEARCH + (WS_N - WS_HS) * 8 + 2] = {};

	float rsL_[RS_BUF] = {};
	float rsR_[RS_BUF] = {};
	int rsWrite_ = 0;
	int rsBase_ = 0;
	int rsAvail_ = 0;
	double rsFrac_ = 0.0;

	float pvCRe_[WS_N] = {};
	float pvCIm_[WS_N] = {};

	static void fftForward(float* re, float* im, int n) {
		int j = 0;
		for (int i = 1; i < n; i++) {
			int bit = n >> 1;
			for (; j & bit; bit >>= 1) j ^= bit;
			j ^= bit;
			if (i < j) {
				float tr = re[i]; re[i] = re[j]; re[j] = tr;
				float ti = im[i]; im[i] = im[j]; im[j] = ti;
			}
		}
		for (int len = 2; len <= n; len <<= 1) {
			float ang = -2.0f * (float)M_PI / (float)len;
			for (int i = 0; i < n; i += len) {
				for (int k = 0; k < len / 2; k++) {
					int a = i + k;
					int b = i + k + len / 2;
					float wr = std::cos(ang * (float)k);
					float wi = std::sin(ang * (float)k);
					float xa = re[a], ai = im[a];
					float xb = re[b], bi = im[b];
					float dx = xb - xa;
					float dy = bi - ai;
					float diffR = wr * dx - wi * dy;
					float diffI = wr * dy + wi * dx;
					re[a] = xa + diffR;
					im[a] = ai + diffI;
					re[b] = xa - diffR;
					im[b] = ai - diffI;
				}
			}
		}
	}

	static void fftInverse(float* re, float* im, int n) {
		float cre[WS_N];
		float cim[WS_N];
		for (int i = 0; i < n; i++) {
			cre[i] = re[i];
			cim[i] = im[i];
		}
		for (int i = 0; i < n; i++) {
			re[i] = cre[i];
			im[i] = cim[i];
		}
		for (int i = 0; i < n; i++) {
			float tr = re[i];
			float ti = im[i];
			re[i] = tr;
			im[i] = -ti;
		}
		fftForward(re, im, n);
		for (int i = 0; i < n; i++) {
			float tr = re[i];
			float ti = im[i];
			re[i] = tr;
			im[i] = -ti;
		}
		for (int i = 0; i < n; i++) {
			re[i] = re[i] / (float)n;
			im[i] = im[i] / (float)n;
		}
	}

	static float clampF(float x, float lo, float hi) {
		return x < lo ? lo : (x > hi ? hi : x);
	}

	double wrapPos(double p) const {
		if (src_.loop) {
			double span = (double)(src_.end - src_.start);
			if (span <= 0.0)
				return (double)src_.start;
			while (p >= (double)src_.end)
				p -= span;
			while (p < (double)src_.start)
				p += span;
			return p;
		}
		if (p < (double)src_.start) return (double)src_.start;
		if (p > (double)src_.end) return (double)src_.end;
		return p;
	}

	float readSrcMono(double p) const {
		return readSrc(p, 0) + readSrc(p, 1);
	}

	float readSrc(double p, int ch) const {
		if (!src_.data || src_.frames <= 0 || src_.end <= src_.start)
			return 0.f;
		if (src_.reverse) {
			p = (double)(src_.start + src_.end - 1) - p;
			if (src_.loop) {
				p = wrapPos(p);
			} else if (p < (double)src_.start || p >= (double)src_.end) {
				return 0.f;
			}
		} else if (src_.loop) {
			p = wrapPos(p);
		} else if (p < (double)src_.start || p >= (double)src_.end) {
			return 0.f;
		}
		int i0 = (int)std::floor(p);
		int i1 = i0 + 1;
		if (src_.loop && i1 >= src_.end)
			i1 = src_.start;
		if (i0 < 0) i0 = 0;
		if (i0 >= src_.frames) i0 = src_.frames - 1;
		if (i1 < 0) i1 = 0;
		if (i1 >= src_.frames) i1 = src_.frames - 1;
		float frac = (float)(p - std::floor(p));
		return src_.data[i0 * 2 + ch] * (1.f - frac) + src_.data[i1 * 2 + ch] * frac;
	}

	static float hann(int i) {
		return 0.5f * (1.f - std::cos(2.f * (float)M_PI * (float)i / (float)WS_N));
	}

	void addGrain(double pos, bool first, float tempo) {
		if (mode_ == PHASE_VOCODER) {
			addPvFrame(pos, first, tempo);
			return;
		}
		// WSOLA preserves pitch by reading every grain at the source's natural
		// rate. Only the hop between grains follows the tempo. Scaling this
		// read by `tempo` would turn the stretcher into varispeed and would
		// also skew the overlap-add windows.
		(void)tempo;
		const double step = (double)src_.rateRatio;
		for (int j = 0; j < WS_N; j++) {
			double srcPos = pos + (double)j * step;
			float valL = readSrc(srcPos, 0);
			float valR = readSrc(srcPos, 1);
			float w = first ? (j < WS_HS ? 1.f : 1.f - hann(j - WS_HS)) : hann(j);
			accL_[j] += valL * w;
			accR_[j] += valR * w;
			if (j >= WS_HS) {
				tailL_[j - WS_HS] = valL;
				tailR_[j - WS_HS] = valR;
				tailMono_[j - WS_HS] = valL + valR;
			}
		}
	}

	void shiftAccum() {
		std::memmove(accL_, accL_ + WS_HS, (WS_N - WS_HS) * sizeof(float));
		std::memmove(accR_, accR_ + WS_HS, (WS_N - WS_HS) * sizeof(float));
		std::memset(accL_ + (WS_N - WS_HS), 0, WS_HS * sizeof(float));
		std::memset(accR_ + (WS_N - WS_HS), 0, WS_HS * sizeof(float));
	}

	double search(double nominal) {
		double minPos = (double)src_.start;
		double maxPos = (double)src_.end;
		if (!src_.loop) {
			maxPos = (double)src_.end - (double)WS_N * (double)src_.rateRatio;
			if (maxPos < minPos)
				maxPos = minPos;
		}
		double bestPos = nominal;
		float bestScore = -1e30f;

		// At equal source/engine rates every candidate and correlation point
		// is one source frame apart. Read that window once, then run the whole
		// search on a small contiguous mono array instead of calling the
		// interpolating stereo reader tens of thousands of times per grain.
		const bool unitRate = std::fabs(src_.rateRatio - 1.f) < 1e-6f;
		const bool windowedRate = !unitRate && src_.rateRatio > 0.f && src_.rateRatio <= 8.f;
		if (unitRate) {
			const int count = 2 * WS_SEARCH + (WS_N - WS_HS);
			double base = nominal - (double)WS_SEARCH;
			for (int i = 0; i < count; i++)
				searchMono_[i] = readSrcMono(base + (double)i);
		} else if (windowedRate) {
			double maxX = (double)(2 * WS_SEARCH) + (double)(WS_N - WS_HS - 2) * (double)src_.rateRatio;
			int count = (int)std::ceil(maxX) + 2;
			double base = nominal - (double)WS_SEARCH;
			for (int i = 0; i < count; i++)
				searchWindow_[i] = readSrcMono(base + (double)i);
		}

		for (int d = -WS_SEARCH; d <= WS_SEARCH; d++) {
			double cand = nominal + (double)d;
			if (src_.loop)
				cand = wrapPos(cand);
			else if (cand < minPos || cand > maxPos)
				continue;
			float corr = 0.f;
			float energy = 1e-6f;
			if (unitRate) {
				const float* window = searchMono_ + (d + WS_SEARCH);
				for (int i = 0; i < WS_N - WS_HS; i += 2) {
					float a = window[i];
					corr += a * tailMono_[i];
					energy += a * a;
				}
			} else if (windowedRate) {
				const float* window = searchWindow_;
				const double step = 2.0 * (double)src_.rateRatio;
				double x = (double)(d + WS_SEARCH);
				for (int i = 0; i < WS_N - WS_HS; i += 2, x += step) {
					int j = (int)x;
					float frac = (float)(x - (double)j);
					float a = window[j] + (window[j + 1] - window[j]) * frac;
					corr += a * tailMono_[i];
					energy += a * a;
				}
			} else {
				for (int i = 0; i < WS_N - WS_HS; i += 2) {
					double p = cand + (double)i * (double)src_.rateRatio;
					float a = readSrcMono(p);
					corr += a * tailMono_[i];
					energy += a * a;
				}
			}
			float score = corr / std::sqrt(energy);
			if (score > bestScore) {
				bestScore = score;
				bestPos = cand;
			}
		}
		return bestPos;
	}

	void addPvFrame(double pos, bool first, float tempo) {
		double freq = tempo * src_.rateRatio;
		for (int i = 0; i < WS_N; i++) {
			double srcPos = pos + (double)i * freq;
			float valL = readSrc(srcPos, 0);
			float valR = readSrc(srcPos, 1);
			double widx = (double)i * freq;
			int idx = (int)(widx < 0.0 ? 0.0 : (widx > (double)(WS_N - 1) ? (double)(WS_N - 1) : widx));
			float w = first ? (i < WS_HS ? 1.f : 1.f - hann(idx - WS_HS)) : hann((int)idx);
			pvFrameL_[i] = valL * w;
			pvFrameR_[i] = valR * w;
			for (int b = 0; b < WS_N; b++) {
				pvReL_[b] = pvFrameL_[b];
				pvImL_[b] = 0.0f;
				pvReR_[b] = pvFrameR_[b];
				pvImR_[b] = 0.0f;
			}
			fftForward(pvReL_, pvImL_, WS_N);
			fftForward(pvReR_, pvImR_, WS_N);
			for (int k = 0; k <= WS_N / 2; k++) {
				float magL = std::hypot(pvReL_[k], pvImL_[k]);
				float phaseL = std::atan2(pvImL_[k], pvReL_[k]);
				float magR = std::hypot(pvReR_[k], pvImR_[k]);
				float phaseR = std::atan2(pvImR_[k], pvReR_[k]);
				float expected = 2.0f * (float)M_PI * (float)k * (float)WS_HS * tempo / (float)WS_N;
				if (first) {
					pvSumL_[k] = phaseL;
					pvLastL_[k] = phaseL;
					pvSumR_[k] = phaseR;
					pvLastR_[k] = phaseR;
				} else {
					float deltaL = phaseL - pvLastL_[k] - expected;
					deltaL = std::fmod(deltaL + (float)M_PI, 2.0f * (float)M_PI);
					if (deltaL > (float)M_PI) deltaL -= 2.0f * (float)M_PI;
					if (deltaL < -(float)M_PI) deltaL += 2.0f * (float)M_PI;
					pvSumL_[k] = pvLastL_[k] + expected + deltaL;
					pvLastL_[k] = phaseL;
					float dr = phaseR - phaseL;
					float drw = std::fmod(dr + (float)M_PI, 2.0f * (float)M_PI);
					if (drw > (float)M_PI) drw -= 2.0f * (float)M_PI;
					if (drw < -(float)M_PI) drw += 2.0f * (float)M_PI;
					pvSumR_[k] = pvSumL_[k] + drw;
					pvLastR_[k] = phaseR;
				}
				float orL = magL * std::cos(pvSumL_[k]);
				float oiL = magL * std::sin(pvSumL_[k]);
				float orR = magR * std::cos(pvSumR_[k]);
				float oiR = magR * std::sin(pvSumR_[k]);
				pvReL_[k] = orL;
				pvImL_[k] = oiL;
				if (k > 0) {
					pvReL_[WS_N - k] = orL;
					pvImL_[WS_N - k] = -oiL;
				}
				pvReR_[k] = orR;
				pvImR_[k] = oiR;
				if (k > 0) {
					pvReR_[WS_N - k] = orR;
					pvImR_[WS_N - k] = -oiR;
				}
			}
			fftInverse(pvReL_, pvImL_, WS_N);
			fftInverse(pvReR_, pvImR_, WS_N);
			for (int i = 0; i < WS_N; i++) {
				accL_[i] += pvReL_[i];
				accR_[i] += pvReR_[i];
			}
		}
	}

	bool renderPv(float& outL, float& outR, float tempo) {
		if (finished_)
			return false;
		double hop = (double)WS_HS * (double)src_.rateRatio * (double)tempo;
		if (!started_) {
			addPvFrame(ta_, true, tempo);
			started_ = true;
			outPos_ = 0;
		}
		if (outPos_ >= WS_HS) {
			shiftAccum();
			outPos_ = 0;
			if (sourceDone_) {
				if (tailBlocks_ > 0)
					tailBlocks_--;
				if (tailBlocks_ <= 0) {
					finished_ = true;
					return false;
				}
			} else {
				double nominal = ta_ + hop;
				if (!src_.loop && nominal >= (double)src_.end) {
					sourceDone_ = true;
					tailBlocks_ = 1;
				} else {
					ta_ = nominal;
					addPvFrame(ta_, false, tempo);
				}
			}
		}
		outL = accL_[outPos_];
		outR = accR_[outPos_];
		outPos_++;
		return true;
	}

	bool renderStretched(float& outL, float& outR, float tempo) {
		if (finished_)
			return false;

		double hop = (double)WS_HS * (double)src_.rateRatio * (double)tempo;

		if (!started_) {
			addGrain(ta_, true, tempo);
			started_ = true;
			outPos_ = 0;
		}

		if (outPos_ >= WS_HS) {
			shiftAccum();
			outPos_ = 0;
			if (sourceDone_) {
				if (tailBlocks_ > 0)
					tailBlocks_--;
				if (tailBlocks_ <= 0) {
					finished_ = true;
					return false;
				}
			} else {
				double nominal = nominalPos_ + hop;
				nominalPos_ = src_.loop ? wrapPos(nominal) : nominal;
				if (!src_.loop && nominal >= (double)src_.end) {
					sourceDone_ = true;
					tailBlocks_ = 1;
				} else {
					double chosen = search(nominal);
					ta_ = chosen;
					addGrain(chosen, false, tempo);
				}
			}
		}

		outL = accL_[outPos_];
		outR = accR_[outPos_];
		outPos_++;
		return true;
	}

	bool push(float l, float r) {
		if (rsAvail_ >= RS_BUF)
			return false;
		rsL_[rsWrite_] = l;
		rsR_[rsWrite_] = r;
		rsWrite_ = (rsWrite_ + 1) % RS_BUF;
		rsAvail_++;
		return true;
	}
};
