#pragma once
#include <widget/OpaqueWidget.hpp>
#include <weakptr.hpp>
#include <GLFW/glfw3.h>
#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

// Full-scene piano-roll editor for a frozen SampleGate template. The overlay
// is owned by the scene, but keeps only a weak reference to the module widget
// so deleting the module can never leave a dangling editor behind.
//
// Rack's Scene handles Ctrl+Z, Ctrl+A, Delete and the arrow keys in its
// HoverKey handler before any child sees them. SelectKey events are delivered
// to the selected widget first, so the editor claims keyboard selection when
// it opens and handles its shortcuts there. That keeps Rack's patch-wide
// actions out of the way without touching the window's input callbacks.
struct SampleGateEditorOverlay : widget::OpaqueWidget {
	WeakPtr<SampleGateWidget> owner_;
	bool closing_ = false;
	bool claimedSelection_ = false;

	Rect panel_, ruler_, roll_, gate_, close_, loopButton_, snapButton_, barsButton_, undoButton_, redoButton_;
	int zoomBars_ = 1;
	int scrollBar_ = 0;
	float pitchCenter_ = 0.f;
	float pitchSpan_ = 3.f;

	// Drag modes: 1 pitch, 2 note end, 3 gate end, 4 event start,
	// 5 velocity, 6 undecided pitch/start.
	int dragMode_ = 0;
	int dragNote_ = -1;
	int dragVoice_ = -1;
	Vec dragPos_ = Vec(0.f, 0.f);
	Vec dragStartPos_ = Vec(0.f, 0.f);
	float dragStartValue_ = 0.f;
	float dragStartEventStart_ = 0.f;
	float dragStartDuration_ = 0.f;
	float dragStartGateEnd_ = 0.f;
	float dragGrabPhase_ = 0.f;
	bool dragUndoPushed_ = false;
	bool dragMoved_ = false;
	// Original state for multi-note drags. Ctrl+drag builds ghost copies and
	// leaves the template untouched until a valid drop; normal drags edit the
	// selected voices/events together from this same stable snapshot.
	std::vector<SampleGate::NoteEvent> dragStartTemplate_;
	std::vector<std::pair<int, int> > dragSelection_;
	std::vector<SampleGate::NoteEvent> dragGhost_;
	std::vector<int> dragGhostSource_;
	bool dragCopy_ = false;
	bool dragGhostValid_ = true;
	// A plain click (press and release without dragging) auditions the note.
	// Pressing and dragging only edits, so moving or resizing a note is silent.
	int clickNote_ = -1;
	int clickVoice_ = -1;
	bool suppressClickPreview_ = false;

	int hoverNote_ = -1;
	int hoverVoice_ = -1;
	int hoverGate_ = -1;
	int hoverCursor_ = 0; // 1 horizontal, 2 vertical
	int selectedNote_ = -1;
	int selectedVoice_ = -1;
	Vec hoverPos_ = Vec(0.f, 0.f);

	// Multi-selection and clipboard. A selection entry is (event, voice);
	// selecting a whole event simply stores all of its voices.
	std::vector<std::pair<int, int> > selection_;
	struct ClipEvent {
		float offsetBeats = 0.f;
		float durationBeats = 0.f;
		float gateBeats = 0.f;
		int voices = 1;
		float pitch[SampleGate::SG_MAX_CHORD_VOICES] = {};
		float velocity = 1.f;
	};
	std::vector<ClipEvent> clipboard_;
	std::string message_;

	// Marquee selection.
	bool marqueeActive_ = false;
	bool marqueeAdd_ = false;
	Vec marqueeStart_ = Vec(0.f, 0.f);
	Vec marqueeEnd_ = Vec(0.f, 0.f);
	std::vector<std::pair<int, int> > marqueeBase_;

	// Editor-only audition loop. Fractions of the full START/END region;
	// never written to the patch.
	bool auditionOn_ = false;
	float loopStart_ = 0.f;
	float loopEnd_ = 1.f;
	int loopDrag_ = 0; // 1 left edge, 2 right edge, 3 new range
	float loopDragAnchor_ = 0.f;

	GLFWcursor* hCursor_ = NULL;
	GLFWcursor* vCursor_ = NULL;
	int cursorKind_ = 0;

	explicit SampleGateEditorOverlay(SampleGateWidget* owner) : owner_(owner) {
		hCursor_ = glfwCreateStandardCursor(GLFW_HRESIZE_CURSOR);
		vCursor_ = glfwCreateStandardCursor(GLFW_VRESIZE_CURSOR);
		SampleGate* m = module();
		if (m) {
			std::lock_guard<std::recursive_mutex> lock(m->mutex_);
			zoomBars_ = std::max(1, m->templateBars_);
			float sum = 0.f;
			int count = 0;
			for (int i = 0; i < m->templateNoteCount_; i++) {
				const SampleGate::NoteEvent& ev = m->template_[i];
				for (int v = 0; v < ev.voices; v++) {
					sum += ev.pitch[v];
					count++;
				}
			}
			if (count > 0)
				pitchCenter_ = clampF(sum / count, -2.5f, 2.5f);
		}
	}

	~SampleGateEditorOverlay() {
		clearAudition();
		setCursorKind(0);
		if (hCursor_)
			glfwDestroyCursor(hCursor_);
		if (vCursor_)
			glfwDestroyCursor(vCursor_);
	}

	SampleGate* module() {
		SampleGateWidget* w = owner_.get();
		return w ? w->module_ : NULL;
	}

	static float clampF(float x, float lo, float hi) {
		return x < lo ? lo : (x > hi ? hi : x);
	}

	void clearAudition() {
		SampleGate* m = module();
		if (m) {
			m->clearAuditionLoop();
			m->stopPreview();
		}
		auditionOn_ = false;
	}

	void applyAudition(bool restart) {
		SampleGate* m = module();
		if (!m)
			return;
		if (auditionOn_ && m->templateFrozen_)
			m->setAuditionLoop(loopStart_, loopEnd_, restart);
		else
			m->clearAuditionLoop();
	}

	void toggleAudition() {
		auditionOn_ = !auditionOn_;
		if (auditionOn_ && loopEnd_ <= loopStart_ + 0.001f) {
			loopStart_ = 0.f;
			loopEnd_ = 1.f;
		}
		applyAudition(auditionOn_);
		message_ = auditionOn_ ? "Audition loop on" : "Audition loop off";
	}

	void setLoopRange(float a, float b) {
		a = clampF(a, 0.f, 1.f);
		b = clampF(b, 0.f, 1.f);
		if (a > b)
			std::swap(a, b);
		float minSpan = 1.f / (float)std::max(1, bars()) / 32.f;
		if (b - a < minSpan) {
			if (b >= 1.f)
				a = std::max(0.f, 1.f - minSpan);
			else
				b = std::min(1.f, a + minSpan);
		}
		loopStart_ = a;
		loopEnd_ = b;
	}

	bool isSelected(int note, int voice) const {
		for (size_t i = 0; i < selection_.size(); i++) {
			if (selection_[i].first == note && selection_[i].second == voice)
				return true;
		}
		return false;
	}

	void clearSelection() {
		selection_.clear();
		selectedNote_ = -1;
		selectedVoice_ = -1;
	}

	void addSelection(int note, int voice) {
		if (note < 0 || voice < 0)
			return;
		if (!isSelected(note, voice))
			selection_.push_back(std::make_pair(note, voice));
		selectedNote_ = note;
		selectedVoice_ = voice;
	}

	void selectOnly(int note, int voice) {
		selection_.clear();
		if (note >= 0 && voice >= 0)
			selection_.push_back(std::make_pair(note, voice));
		selectedNote_ = note;
		selectedVoice_ = voice;
	}

	void toggleSelection(int note, int voice) {
		if (note < 0 || voice < 0)
			return;
		for (size_t i = 0; i < selection_.size(); i++) {
			if (selection_[i].first == note && selection_[i].second == voice) {
				selection_.erase(selection_.begin() + i);
				if (selectedNote_ == note && selectedVoice_ == voice) {
					if (selection_.empty()) {
						selectedNote_ = selectedVoice_ = -1;
					} else {
						selectedNote_ = selection_.back().first;
						selectedVoice_ = selection_.back().second;
					}
				}
				return;
			}
		}
		addSelection(note, voice);
	}

	bool eventAllSelected(int note) {
		SampleGate* m = module();
		if (!m || note < 0 || note >= m->templateNoteCount_)
			return false;
		const SampleGate::NoteEvent& ev = m->template_[note];
		if (ev.voices <= 0)
			return false;
		for (int v = 0; v < ev.voices; v++) {
			if (!isSelected(note, v))
				return false;
		}
		return true;
	}

	void selectWholeEvent(int note) {
		SampleGate* m = module();
		if (!m || note < 0 || note >= m->templateNoteCount_)
			return;
		const SampleGate::NoteEvent& ev = m->template_[note];
		for (int v = 0; v < ev.voices; v++)
			addSelection(note, v);
		selectedNote_ = note;
		selectedVoice_ = ev.voices > 0 ? 0 : -1;
	}

	void toggleWholeEvent(int note) {
		SampleGate* m = module();
		if (!m || note < 0 || note >= m->templateNoteCount_)
			return;
		if (eventAllSelected(note)) {
			for (int v = 0; v < m->template_[note].voices; v++) {
				for (size_t i = 0; i < selection_.size(); i++) {
					if (selection_[i].first == note && selection_[i].second == v) {
						selection_.erase(selection_.begin() + i);
						break;
					}
				}
			}
			selectedNote_ = selection_.empty() ? -1 : selection_.back().first;
			selectedVoice_ = selection_.empty() ? -1 : selection_.back().second;
		} else {
			selectWholeEvent(note);
		}
	}

	void updateMarqueeSelection() {
		SampleGate* m = module();
		if (!m)
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		selection_ = marqueeAdd_ ? marqueeBase_ : std::vector<std::pair<int, int> >();
		float x0 = std::min(marqueeStart_.x, marqueeEnd_.x);
		float x1 = std::max(marqueeStart_.x, marqueeEnd_.x);
		float y0 = std::min(marqueeStart_.y, marqueeEnd_.y);
		float y1 = std::max(marqueeStart_.y, marqueeEnd_.y);
		float rowH = roll_.size.y / (pitchSpan_ * 12.f);
		float h = clampF(rowH * 0.72f, 4.f, 10.f);
		for (int i = 0; i < m->templateNoteCount_; i++) {
			const SampleGate::NoteEvent& ev = m->template_[i];
			float nx0 = phaseToX(ev.start);
			float nx1 = phaseToX(ev.start + ev.duration);
			if (nx1 < x0 || nx0 > x1)
				continue;
			for (int v = 0; v < ev.voices; v++) {
				float y = pitchToY(ev.pitch[v]);
				if (y + h * 0.5f < y0 || y - h * 0.5f > y1)
					continue;
				if (!isSelected(i, v))
					selection_.push_back(std::make_pair(i, v));
			}
		}
		selectedNote_ = selection_.empty() ? -1 : selection_.back().first;
		selectedVoice_ = selection_.empty() ? -1 : selection_.back().second;
	}

	void close() {
		if (closing_)
			return;
		closing_ = true;
		clearAudition();
		setCursorKind(0);
		if (SampleGateWidget* w = owner_.get()) {
			if (w->editorOverlay_ == this)
				w->editorOverlay_ = NULL;
		}
		owner_.set(NULL);
		hide();
		if (parent)
			requestDelete();
	}

	void layout() {
		float w = std::min(1120.f, std::max(360.f, box.size.x - 60.f));
		float h = std::min(660.f, std::max(300.f, box.size.y - 60.f));
		panel_ = Rect(Vec((box.size.x - w) * 0.5f, (box.size.y - h) * 0.5f), Vec(w, h));
		close_ = Rect(Vec(panel_.pos.x + w - 88.f, panel_.pos.y + 8.f), Vec(78.f, 24.f));
		redoButton_ = Rect(Vec(close_.pos.x - 58.f, close_.pos.y), Vec(54.f, 24.f));
		undoButton_ = Rect(Vec(redoButton_.pos.x - 58.f, close_.pos.y), Vec(54.f, 24.f));
		float rx = panel_.pos.x + 66.f;
		float ry = panel_.pos.y + 44.f;
		float rw = w - 82.f;
		float rh = h - 44.f - 126.f - 22.f;
		float rulerH = 14.f;
		ruler_ = Rect(Vec(rx, ry), Vec(rw, rulerH));
		roll_ = Rect(Vec(rx, ry + rulerH), Vec(rw, std::max(80.f, rh - rulerH)));
		gate_ = Rect(Vec(rx, roll_.pos.y + roll_.size.y + 7.f), Vec(rw, 88.f));
		loopButton_ = Rect(Vec(panel_.pos.x + 10.f, ry + 1.f), Vec(52.f, rulerH - 2.f));
		snapButton_ = Rect(Vec(ruler_.pos.x + ruler_.size.x - 78.f, ry + 1.f), Vec(78.f, rulerH - 2.f));
		barsButton_ = Rect(Vec(snapButton_.pos.x - 72.f, ry + 1.f), Vec(66.f, rulerH - 2.f));
	}

	void step() override {
		if (closing_)
			return;
		if (parent)
			box = parent->box.zeroPos();
		SampleGate* m = module();
		if (!m || !m->templateFrozen_) {
			close();
			return;
		}
		layout();
		clampScroll();
		if (!claimedSelection_) {
			claimedSelection_ = true;
			// The click that opened the editor selects the small Edit button,
			// and EventState applies that selection after the click returns.
			// Claim it on the next UI step so SelectKey reaches this overlay.
			if (APP && APP->event && APP->event->getSelectedWidget() != this)
				APP->event->setSelectedWidget(this);
		}
		OpaqueWidget::step();
	}

	int bars() {
		SampleGate* m = module();
		return m ? std::max(1, m->templateBars_) : 1;
	}
	int barsVisible() { return std::min(zoomBars_, bars()); }
	int notes() {
		SampleGate* m = module();
		return m ? m->templateNoteCount_ : 0;
	}
	int mode() {
		SampleGate* m = module();
		return m ? clamp((int)std::lround(m->params[SampleGate::MODE_PARAM].getValue()), 0, 2) : 0;
	}

	void clampScroll() {
		scrollBar_ = clamp(scrollBar_, 0, std::max(0, bars() - barsVisible()));
		float span = std::min(pitchSpan_, 8.f);
		// The visible range is made of whole note rows. Half a semitone of
		// padding keeps the extreme C rows fully visible instead of clipping
		// the keyboard and its notes to half a row at either end.
		const float halfSemi = 0.5f / 12.f;
		pitchCenter_ = clampF(pitchCenter_, -4.f - halfSemi + span * 0.5f, 4.f + halfSemi - span * 0.5f);
	}

	float xToPhase(float x) {
		int vis = barsVisible();
		if (vis <= 0 || roll_.size.x <= 0.f)
			return 0.f;
		return clampF((scrollBar_ + (x - roll_.pos.x) / roll_.size.x * vis) / bars(), 0.f, 1.f);
	}
	float phaseToX(float phase) {
		int vis = barsVisible();
		if (vis <= 0)
			return roll_.pos.x;
		float local = phase * bars() - scrollBar_;
		return roll_.pos.x + local / vis * roll_.size.x;
	}
	float pitchToY(float pitch) {
		return roll_.pos.y + (pitchCenter_ + pitchSpan_ * 0.5f - pitch) / pitchSpan_ * roll_.size.y;
	}
	float yToPitch(float y) {
		return pitchCenter_ + pitchSpan_ * 0.5f - (y - roll_.pos.y) / roll_.size.y * pitchSpan_;
	}
	float snapPhase(float phase) {
		SampleGate* m = module();
		float snap = m ? m->templateSnapBeats_ : 0.f;
		if (snap <= 0.f)
			return phase;
		float beats = phase * bars() * 4.f;
		beats = std::round(beats / snap) * snap;
		return clampF(beats / (bars() * 4.f), 0.f, 1.f);
	}
	static std::string snapText(float v) {
		if (v <= 0.f) return "OFF";
		if (v >= 4.f) return "1 BAR";
		if (v >= 2.f) return "1/2";
		if (v >= 1.f) return "1/4";
		if (v >= 0.5f) return "1/8";
		if (v >= 0.25f) return "1/16";
		return "1/32";
	}

	void openSnapMenu() {
		ui::Menu* menu = createMenu();
		WeakPtr<SampleGateEditorOverlay> weakThis = this;
		struct SnapOpt { const char* label; float value; };
		const SnapOpt opts[] = {
			{"Off", 0.f}, {"1/32", 0.125f}, {"1/16", 0.25f},
			{"1/8", 0.5f}, {"1/4", 1.f}, {"1/2", 2.f}, {"1 bar", 4.f}
		};
		for (const auto& opt : opts) {
			float v = opt.value;
			menu->addChild(createCheckMenuItem(opt.label, "",
				[weakThis, v]() {
					SampleGateEditorOverlay* self = weakThis.get();
					SampleGate* m = self ? self->module() : NULL;
					return m && fabsf(m->templateSnapBeats_ - v) < 0.001f;
				},
				[weakThis, v]() {
					SampleGateEditorOverlay* self = weakThis.get();
					if (!self)
						return;
					SampleGate* m = self->module();
					if (!m)
						return;
					m->templateSnapBeats_ = v;
					self->message_ = "Snap " + (v <= 0.f ? std::string("off") : snapText(v));
					// Rack's menu can take the selected widget. Give keyboard
					// selection back to the modal editor for Ctrl+Z and friends.
					if (APP && APP->event)
						APP->event->setSelectedWidget(self);
				}));
		}
	}

	void openBarsMenu() {
		ui::Menu* menu = createMenu();
		WeakPtr<SampleGateEditorOverlay> weakThis = this;
		menu->addChild(createCheckMenuItem("Audio loop (synced)", "",
			[weakThis]() {
				SampleGateEditorOverlay* self = weakThis.get();
				SampleGate* m = self ? self->module() : NULL;
				return m && !m->templateIndependent_;
			},
			[weakThis]() {
				SampleGateEditorOverlay* self = weakThis.get();
				SampleGate* m = self ? self->module() : NULL;
				if (!m)
					return;
				m->linkTemplateToAudio();
				self->zoomBars_ = m->templateBars_;
				self->scrollBar_ = 0;
				self->clampScroll();
				self->message_ = "Template linked to the audio loop";
				if (APP && APP->event)
					APP->event->setSelectedWidget(self);
			}));
		menu->addChild(new ui::MenuSeparator);
		for (int b = 1; b <= SampleGate::SG_MAX_TEMPLATE_BARS; b++) {
			menu->addChild(createCheckMenuItem(string::f("%d bar%s", b, b == 1 ? "" : "s"), "",
				[weakThis, b]() {
					SampleGateEditorOverlay* self = weakThis.get();
					SampleGate* m = self ? self->module() : NULL;
					return m && m->templateIndependent_ && m->templateBars_ == b;
				},
				[weakThis, b]() {
					SampleGateEditorOverlay* self = weakThis.get();
					SampleGate* m = self ? self->module() : NULL;
					if (!m)
						return;
					m->setTemplateBars(b, true);
					self->zoomBars_ = m->templateBars_;
					self->scrollBar_ = 0;
					self->clampScroll();
					self->message_ = string::f("Independent template: %d bar%s", b, b == 1 ? "" : "s");
					if (APP && APP->event)
						APP->event->setSelectedWidget(self);
				}));
		}
	}

	float nextStart(int i) {
		SampleGate* m = module();
		return (m && i + 1 < m->templateNoteCount_) ? m->template_[i + 1].start : 1.f;
	}

	static std::string pitchName(float pitch) {
		static const char* names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
		int midi = (int)std::lround(60.f + pitch * 12.f);
		int pc = ((midi % 12) + 12) % 12;
		int octave = (int)std::floor(midi / 12.0) - 1;
		return string::f("%s%d", names[pc], octave);
	}

	void setCursorKind(int kind) {
		if (cursorKind_ == kind)
			return;
		cursorKind_ = kind;
		if (!APP || !APP->window)
			return;
		if (kind == 1 && hCursor_)
			glfwSetCursor(APP->window->win, hCursor_);
		else if (kind == 2 && vCursor_)
			glfwSetCursor(APP->window->win, vCursor_);
		else
			glfwSetCursor(APP->window->win, NULL);
	}

	void hitTest(Vec p) {
		hoverNote_ = hoverVoice_ = hoverGate_ = -1;
		hoverCursor_ = 0;
		SampleGate* m = module();
		if (!m)
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		if (gate_.contains(p)) {
			// Pick the closest gate edge, not merely the first one within the
			// tolerance. With short gates the 6 px handle can cover a
			// neighbouring event, and resizing the wrong gate looks like the
			// clicked one jumped to its minimum.
			int edgeGate = -1;
			float edgeDist = 6.f;
			for (int i = 0; i < m->templateNoteCount_; i++) {
				const SampleGate::NoteEvent& ev = m->template_[i];
				float dist = fabsf(p.x - phaseToX(ev.gateEnd));
				if (dist < edgeDist) {
					edgeDist = dist;
					edgeGate = i;
				}
			}
			if (edgeGate >= 0) {
				hoverGate_ = edgeGate;
				hoverCursor_ = 1;
				return;
			}
			for (int i = 0; i < m->templateNoteCount_; i++) {
				const SampleGate::NoteEvent& ev = m->template_[i];
				float x0 = phaseToX(ev.start);
				float gx = phaseToX(ev.gateEnd);
				float baseline = gate_.pos.y + gate_.size.y - 12.f;
				float height = clampF(ev.velocity, 0.f, 1.f) * (gate_.size.y - 25.f);
				float top = baseline - height;
				if (p.x >= x0 - 2.f && p.x <= gx + 2.f && p.y >= top - 4.f && p.y <= baseline + 4.f) {
					hoverGate_ = i;
					hoverCursor_ = 2;
					return;
				}
			}
		}
		if (!roll_.contains(p))
			return;
		float rowH = roll_.size.y / (pitchSpan_ * 12.f);
		float nearY = std::max(5.f, rowH * 0.55f);
		// Right edges take priority and use the horizontal resize cursor.
		int edgeNote = -1;
		int edgeVoice = -1;
		float edgeBest = 1e9f;
		for (int i = 0; i < m->templateNoteCount_; i++) {
			const SampleGate::NoteEvent& ev = m->template_[i];
			float x1 = phaseToX(ev.start + ev.duration);
			if (fabsf(p.x - x1) > 6.f)
				continue;
			for (int v = 0; v < ev.voices; v++) {
				float centerY = pitchToY(ev.pitch[v]);
				float dist = fabsf(p.y - centerY);
				// Only the upper half of the right edge resizes. The lower
				// half keeps the normal cursor for comfortable note moves.
				if (p.y <= centerY && dist <= nearY && dist < edgeBest) {
					edgeBest = dist;
					edgeNote = i;
					edgeVoice = v;
				}
			}
		}
		if (edgeNote >= 0) {
			hoverNote_ = edgeNote;
			hoverVoice_ = edgeVoice;
			hoverCursor_ = 1;
			return;
		}
		float bestDist = 1e9f;
		for (int i = 0; i < m->templateNoteCount_; i++) {
			const SampleGate::NoteEvent& ev = m->template_[i];
			float x0 = phaseToX(ev.start);
			float x1 = phaseToX(ev.start + ev.duration);
			if (p.x < x0 - 2.f || p.x > x1 + 2.f)
				continue;
			for (int v = 0; v < ev.voices; v++) {
				float dist = fabsf(p.y - pitchToY(ev.pitch[v]));
				if (dist <= nearY && dist < bestDist) {
					bestDist = dist;
					hoverNote_ = i;
					hoverVoice_ = v;
				}
			}
		}
	}

	void previewNote(int note, int voice) {
		SampleGate* m = module();
		if (!m)
			return;
		m->startPreview(note, voice);
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		if (note >= 0 && note < m->templateNoteCount_) {
			const SampleGate::NoteEvent& ev = m->template_[note];
			if (voice >= 0 && voice < ev.voices)
				message_ = string::f("Audition %s · v%d", pitchName(ev.pitch[voice]).c_str(), voice + 1);
		}
	}

	bool canUndoEdit() {
		SampleGate* m = module();
		if (!m)
			return false;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		m->syncUndoRevision();
		return !m->undoStack_.empty();
	}

	bool canRedoEdit() {
		SampleGate* m = module();
		if (!m)
			return false;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		m->syncUndoRevision();
		return !m->redoStack_.empty();
	}

	void undoEdit() {
		SampleGate* m = module();
		if (!m)
			return;
		if (m->undoTemplate()) {
			clearSelection();
			dragMode_ = 0;
			dragNote_ = dragVoice_ = -1;
			dragUndoPushed_ = false;
			hoverNote_ = hoverVoice_ = hoverGate_ = -1;
			message_ = "Undo";
		} else {
			message_ = "Nothing to undo";
		}
	}

	void redoEdit() {
		SampleGate* m = module();
		if (!m)
			return;
		if (m->redoTemplate()) {
			clearSelection();
			dragMode_ = 0;
			dragNote_ = dragVoice_ = -1;
			dragUndoPushed_ = false;
			hoverNote_ = hoverVoice_ = hoverGate_ = -1;
			message_ = "Redo";
		} else {
			message_ = "Nothing to redo";
		}
	}

	void beginDrag(Vec p) {
		dragPos_ = dragStartPos_ = p;
		dragUndoPushed_ = false;
		dragGhost_.clear();
		dragGhostValid_ = true;
		dragCopy_ = (APP->window->getMods() & RACK_MOD_CTRL) && hoverNote_ >= 0;
		SampleGate* m = module();
		if (!m)
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		dragStartTemplate_.assign(m->template_, m->template_ + m->templateNoteCount_);
		dragSelection_ = selection_;
		if (hoverNote_ >= 0) {
			dragNote_ = hoverNote_;
			dragVoice_ = hoverVoice_;
			dragMode_ = hoverCursor_ == 1 ? 2 : 6;
			const SampleGate::NoteEvent& ev = m->template_[dragNote_];
			dragStartValue_ = ev.pitch[dragVoice_];
			dragStartEventStart_ = ev.start;
			dragStartDuration_ = ev.duration;
			dragStartGateEnd_ = ev.gateEnd;
			float grabPhase = xToPhase(p.x);
			// Edge drags keep the offset between the pointer and the edge,
			// so clicking slightly inside a short note or gate does not
			// collapse it on the first mouse movement.
			dragGrabPhase_ = grabPhase - (hoverCursor_ == 1 ? ev.start + ev.duration : ev.start);
		} else if (hoverGate_ >= 0) {
			dragNote_ = hoverGate_;
			dragVoice_ = -1;
			dragMode_ = hoverCursor_ == 1 ? 3 : 5;
			const SampleGate::NoteEvent& ev = m->template_[dragNote_];
			dragStartValue_ = ev.velocity;
			dragStartEventStart_ = ev.start;
			dragStartDuration_ = ev.duration;
			dragStartGateEnd_ = ev.gateEnd;
			float grabPhase = xToPhase(p.x);
			dragGrabPhase_ = grabPhase - (hoverCursor_ == 1 ? ev.gateEnd : ev.start);
		}
	}

	bool dragEventMoving(int note) const {
		for (size_t i = 0; i < dragSelection_.size(); i++) {
			if (dragSelection_[i].first == note)
				return true;
		}
		return false;
	}

	// Shared horizontal delta for the whole dragged group. Normal moves are
	// clamped against unselected events, preserving order without overlaps.
	// Copy ghosts are only bounded by the template edges; their destination is
	// validated on drop so the source notes never interfere with the gesture.
	float groupTimeDelta(float desiredPrimaryStart) {
		if (dragNote_ < 0 || dragNote_ >= (int)dragStartTemplate_.size())
			return 0.f;
		float primaryStart = dragStartTemplate_[dragNote_].start;
		float delta = desiredPrimaryStart - primaryStart;
		float lo = -1e9f, hi = 1e9f;
		for (int i = 0; i < (int)dragStartTemplate_.size(); i++) {
			if (!dragEventMoving(i))
				continue;
			const SampleGate::NoteEvent& a = dragStartTemplate_[i];
			lo = std::max(lo, -a.start);
			hi = std::min(hi, 1.f - a.start - a.duration);
			if (dragCopy_)
				continue;
			for (int j = 0; j < (int)dragStartTemplate_.size(); j++) {
				if (dragEventMoving(j))
					continue;
				const SampleGate::NoteEvent& b = dragStartTemplate_[j];
				float aEnd = a.start + a.duration;
				float bEnd = b.start + b.duration;
				if (aEnd <= b.start + 1e-6f)
					hi = std::min(hi, b.start - aEnd);
				else if (a.start >= bEnd - 1e-6f)
					lo = std::max(lo, bEnd - a.start);
			}
		}
		if (lo > hi)
			return 0.f;
		return clampF(delta, lo, hi);
	}

	void applyGroupPitch(float delta) {
		SampleGate* m = module();
		if (!m)
			return;
		bool snap = m->templateSnapSemitones_ && !(APP->window->getMods() & GLFW_MOD_ALT);
		for (size_t s = 0; s < dragSelection_.size(); s++) {
			int n = dragSelection_[s].first;
			int v = dragSelection_[s].second;
			if (n < 0 || n >= m->templateNoteCount_ || n >= (int)dragStartTemplate_.size())
				continue;
			const SampleGate::NoteEvent& orig = dragStartTemplate_[n];
			if (v < 0 || v >= orig.voices)
				continue;
			float pitch = orig.pitch[v] + delta;
			if (snap)
				pitch = std::round(pitch * 12.f) / 12.f;
			m->template_[n].pitch[v] = clampF(pitch, -4.f, 4.f);
		}
	}

	void applyGroupTime(float delta) {
		SampleGate* m = module();
		if (!m)
			return;
		for (int n = 0; n < m->templateNoteCount_ && n < (int)dragStartTemplate_.size(); n++) {
			if (!dragEventMoving(n))
				continue;
			const SampleGate::NoteEvent& orig = dragStartTemplate_[n];
			SampleGate::NoteEvent& ev = m->template_[n];
			ev.start = orig.start + delta;
			ev.duration = orig.duration;
			ev.gateEnd = clampF(orig.gateEnd + delta, ev.start + 0.001f, ev.start + ev.duration);
		}
	}

	bool validateCopyGhost() {
		SampleGate* m = module();
		if (!m || dragGhost_.empty())
			return false;
		// A vertical copy adds voices to its source chord. It does not create
		// overlapping events, and is therefore specific to Harmony mode.
		if (dragMode_ == 1) {
			if (mode() != 1)
				return false;
			for (size_t i = 0; i < dragGhost_.size(); i++) {
				int n = dragGhostSource_[i];
				if (n < 0 || n >= m->templateNoteCount_)
					return false;
				if (m->template_[n].voices + dragGhost_[i].voices > SampleGate::SG_MAX_CHORD_VOICES)
					return false;
			}
			return true;
		}
		if (m->templateNoteCount_ + (int)dragGhost_.size() > SampleGate::SG_MAX_TEMPLATE_NOTES)
			return false;
		for (size_t i = 0; i < dragGhost_.size(); i++) {
			const SampleGate::NoteEvent& a = dragGhost_[i];
			float a0 = a.start, a1 = a.start + a.duration;
			if (a0 < -1e-5f || a1 > 1.0001f || a.duration <= 0.f)
				return false;
			for (int j = 0; j < m->templateNoteCount_; j++) {
				const SampleGate::NoteEvent& b = m->template_[j];
				if (a0 < b.start + b.duration - 1e-5f && a1 > b.start + 1e-5f)
					return false;
			}
			for (size_t j = 0; j < i; j++) {
				const SampleGate::NoteEvent& b = dragGhost_[j];
				if (a0 < b.start + b.duration - 1e-5f && a1 > b.start + 1e-5f)
					return false;
			}
		}
		return true;
	}

	void updateCopyGhost(float timeDelta, float pitchDelta) {
		dragGhost_.clear();
		dragGhostSource_.clear();
		SampleGate* m = module();
		if (!m)
			return;
		bool snap = m->templateSnapSemitones_ && !(APP->window->getMods() & GLFW_MOD_ALT);
		for (int n = 0; n < (int)dragStartTemplate_.size(); n++) {
			const SampleGate::NoteEvent& orig = dragStartTemplate_[n];
			SampleGate::NoteEvent ev = orig;
			ev.voices = 0;
			for (size_t s = 0; s < dragSelection_.size(); s++) {
				if (dragSelection_[s].first != n)
					continue;
				int v = dragSelection_[s].second;
				if (v < 0 || v >= orig.voices || ev.voices >= SampleGate::SG_MAX_CHORD_VOICES)
					continue;
				float pitch = orig.pitch[v] + (dragMode_ == 1 ? pitchDelta : 0.f);
				if (dragMode_ == 1 && snap)
					pitch = std::round(pitch * 12.f) / 12.f;
				ev.pitch[ev.voices++] = clampF(pitch, -4.f, 4.f);
			}
			if (ev.voices <= 0)
				continue;
			if (dragMode_ == 4) {
				ev.start = orig.start + timeDelta;
				ev.gateEnd = orig.gateEnd + timeDelta;
			}
			dragGhostSource_.push_back(n);
			dragGhost_.push_back(ev);
		}
		dragGhostValid_ = validateCopyGhost();
	}

	void commitCopyGhost() {
		SampleGate* m = module();
		if (!m || dragGhost_.empty())
			return;
		if (!dragGhostValid_) {
			message_ = dragMode_ == 1 ? "Copy vertically in Harmony, within 4 voices" : "Copy overlaps an existing event";
			return;
		}
		m->pushUndoSnapshot();
		std::vector<std::pair<int, int> > newSelection;
		std::vector<int> newEventIndices;
		int copied = 0;
		if (dragMode_ == 1) {
			for (size_t i = 0; i < dragGhost_.size(); i++) {
				int n = dragGhostSource_[i];
				SampleGate::NoteEvent& target = m->template_[n];
				int base = target.voices;
				for (int v = 0; v < dragGhost_[i].voices; v++) {
					target.pitch[base + v] = dragGhost_[i].pitch[v];
					newSelection.push_back(std::make_pair(n, base + v));
					copied++;
				}
				target.voices += dragGhost_[i].voices;
			}
		} else {
			std::vector<SampleGate::NoteEvent> old(m->template_, m->template_ + m->templateNoteCount_);
			std::vector<SampleGate::NoteEvent> added = dragGhost_;
			std::sort(added.begin(), added.end(), [](const SampleGate::NoteEvent& a, const SampleGate::NoteEvent& b) {
				return a.start < b.start;
			});
			int out = 0, oi = 0, ai = 0;
			while (oi < (int)old.size() || ai < (int)added.size()) {
				if (ai < (int)added.size() && (oi >= (int)old.size() || added[ai].start < old[oi].start)) {
					newEventIndices.push_back(out);
					m->template_[out++] = added[ai++];
				} else {
					m->template_[out++] = old[oi++];
				}
			}
			m->templateNoteCount_ = out;
			for (int i = 0; i < m->templateNoteCount_; i++) {
				SampleGate::NoteEvent& ev = m->template_[i];
				float next = (i + 1 < m->templateNoteCount_) ? m->template_[i + 1].start : 1.f;
				ev.duration = std::min(ev.duration, next - ev.start);
				ev.duration = std::max(0.0005f, ev.duration);
				ev.gateEnd = std::min(ev.gateEnd, ev.start + ev.duration);
				if (ev.gateEnd <= ev.start)
					ev.gateEnd = ev.start + ev.duration;
			}
			for (size_t i = 0; i < newEventIndices.size(); i++) {
				int n = newEventIndices[i];
				for (int v = 0; v < m->template_[n].voices; v++)
					newSelection.push_back(std::make_pair(n, v));
				copied += m->template_[n].voices;
			}
		}
		m->templateValid_ = m->templateNoteCount_ > 0;
		clearSelection();
		for (size_t i = 0; i < newSelection.size(); i++)
			addSelection(newSelection[i].first, newSelection[i].second);
		message_ = string::f("%d voices copied", copied);
	}

	void finishCopyDrag() {
		// Rack may deliver the mouse release before or after DragEnd. Commit
		// exactly once in either order, while the original drag mode is intact.
		if (dragCopy_ && dragMoved_ && (dragMode_ == 1 || dragMode_ == 4)) {
			SampleGate* m = module();
			if (m) {
				std::lock_guard<std::recursive_mutex> lock(m->mutex_);
				commitCopyGhost();
			}
		}
		dragGhost_.clear();
		dragGhostSource_.clear();
		dragStartTemplate_.clear();
		dragSelection_.clear();
		dragCopy_ = false;
	}

	void onButton(const ButtonEvent& e) override {
		if (closing_)
			return;
		hoverPos_ = e.pos;
		bool shift = (APP->window->getMods() & RACK_MOD_SHIFT) != 0;
		if (e.button == GLFW_MOUSE_BUTTON_LEFT && e.action == GLFW_PRESS) {
			suppressClickPreview_ = false;
			clickNote_ = -1;
			clickVoice_ = -1;
			dragMoved_ = false;
			if (close_.contains(e.pos) || !panel_.contains(e.pos)) {
				e.consume(this);
				close();
				return;
			}
			if (undoButton_.contains(e.pos)) {
				undoEdit();
				e.consume(this);
				return;
			}
			if (redoButton_.contains(e.pos)) {
				redoEdit();
				e.consume(this);
				return;
			}
			if (loopButton_.contains(e.pos)) {
				toggleAudition();
				e.consume(this);
				return;
			}
			if (snapButton_.contains(e.pos)) {
				openSnapMenu();
				e.consume(this);
				return;
			}
			if (barsButton_.contains(e.pos)) {
				openBarsMenu();
				e.consume(this);
				return;
			}
			if (ruler_.contains(e.pos)) {
				float phase = xToPhase(e.pos.x);
				float lx = phaseToX(loopStart_);
				float rx = phaseToX(loopEnd_);
				loopDrag_ = 3;
				loopDragAnchor_ = snapPhase(phase);
				if (fabsf(e.pos.x - lx) <= 6.f)
					loopDrag_ = 1;
				else if (fabsf(e.pos.x - rx) <= 6.f)
					loopDrag_ = 2;
				else {
					float oneBeat = 1.f / (float)std::max(1, bars()) / 4.f;
					loopDragAnchor_ = std::min(loopDragAnchor_, 1.f - oneBeat);
					loopStart_ = loopDragAnchor_;
					loopEnd_ = std::min(1.f, loopDragAnchor_ + oneBeat);
				}
				dragPos_ = e.pos;
				auditionOn_ = true;
				applyAudition(true);
				message_ = "Drag the loop edges";
				setCursorKind(1);
				e.consume(this);
				return;
			}
			hitTest(e.pos);
			// A plain click auditions the note; dragging edits silently. The
			// actual preview happens on release, once a drag is ruled out.
			if (hoverNote_ >= 0) {
				if (!shift) {
					clickNote_ = hoverNote_;
					clickVoice_ = hoverVoice_;
				}
				if (shift) {
					toggleSelection(hoverNote_, hoverVoice_);
				} else {
					if (!isSelected(hoverNote_, hoverVoice_))
						selectOnly(hoverNote_, hoverVoice_);
					else {
						selectedNote_ = hoverNote_;
						selectedVoice_ = hoverVoice_;
					}
					beginDrag(e.pos);
				}
				e.consume(this);
				return;
			}
			if (hoverGate_ >= 0) {
				if (!shift) {
					clickNote_ = hoverGate_;
					clickVoice_ = 0;
				}
				if (shift) {
					toggleWholeEvent(hoverGate_);
				} else {
					if (!eventAllSelected(hoverGate_)) {
						selection_.clear();
						selectWholeEvent(hoverGate_);
					} else {
						selectedNote_ = hoverGate_;
						selectedVoice_ = -1;
					}
					beginDrag(e.pos);
				}
				e.consume(this);
				return;
			}
			if (roll_.contains(e.pos)) {
				marqueeActive_ = true;
				marqueeAdd_ = shift;
				marqueeStart_ = marqueeEnd_ = e.pos;
				marqueeBase_ = selection_;
				dragPos_ = e.pos;
				if (!shift)
					clearSelection();
				e.consume(this);
				return;
			}
			if (!shift)
				clearSelection();
		} else if (e.button == GLFW_MOUSE_BUTTON_LEFT && e.action == GLFW_RELEASE) {
			if (loopDrag_ != 0) {
				loopDrag_ = 0;
				applyAudition(false);
			}
			if (marqueeActive_) {
				marqueeActive_ = false;
				marqueeEnd_ = e.pos;
				updateMarqueeSelection();
				if (!marqueeAdd_ && fabsf(marqueeEnd_.x - marqueeStart_.x) < 3.f &&
						fabsf(marqueeEnd_.y - marqueeStart_.y) < 3.f)
					clearSelection();
			}
			finishCopyDrag();
			if (clickNote_ >= 0 && !dragMoved_ && !suppressClickPreview_)
				previewNote(clickNote_, clickVoice_);
			clickNote_ = -1;
			clickVoice_ = -1;
			dragMode_ = 0;
			dragNote_ = dragVoice_ = -1;
			hitTest(e.pos);
			setCursorKind(hoverCursor_);
		}
		// The editor is modal: no unhandled click may reach the rack.
		e.consume(this);
	}

	void onDoubleClick(const DoubleClickEvent& e) override {
		if (closing_)
			return;
		// The second click of a double-click adds or deletes instead of
		// auditioning; addAt already previews a newly added note.
		suppressClickPreview_ = true;
		if (ruler_.contains(hoverPos_)) {
			loopStart_ = 0.f;
			loopEnd_ = 1.f;
			auditionOn_ = true;
			applyAudition(true);
			message_ = "Loop reset to the full region";
			e.consume(this);
			return;
		}
		hitTest(hoverPos_);
		if (hoverNote_ >= 0)
			deleteVoice(hoverNote_, hoverVoice_);
		else if (hoverGate_ >= 0)
			deleteVoice(hoverGate_, -1);
		else if (roll_.contains(hoverPos_))
			addAt(hoverPos_);
		e.consume(this);
	}

	void onDragMove(const DragMoveEvent& e) override {
		SampleGate* m = module();
		if (!m)
			return;
		dragPos_ = dragPos_.plus(e.mouseDelta);
		Vec p = dragPos_;
		if (loopDrag_ != 0) {
			float phase = snapPhase(xToPhase(p.x));
			float minSpan = 1.f / (float)std::max(1, bars()) / 32.f;
			if (loopDrag_ == 1) {
				loopStart_ = clampF(phase, 0.f, loopEnd_ - minSpan);
			} else if (loopDrag_ == 2) {
				loopEnd_ = clampF(phase, loopStart_ + minSpan, 1.f);
			} else {
				float a = std::min(loopDragAnchor_, phase);
				float b = std::max(loopDragAnchor_, phase);
				if (b - a < minSpan)
					b = a + minSpan;
				loopStart_ = clampF(a, 0.f, 1.f - minSpan);
				loopEnd_ = clampF(b, loopStart_ + minSpan, 1.f);
			}
			applyAudition(false);
			setCursorKind(1);
			e.consume(this);
			return;
		}
		if (marqueeActive_) {
			marqueeEnd_ = p;
			updateMarqueeSelection();
			e.consume(this);
			return;
		}
		if (dragNote_ < 0 || dragNote_ >= m->templateNoteCount_)
			return;
		float dx = fabsf(p.x - dragStartPos_.x);
		float dy = fabsf(p.y - dragStartPos_.y);
		if (dragMode_ == 6) {
			if (dx < 3.f && dy < 3.f) {
				e.consume(this);
				return;
			}
			dragMode_ = dy > dx ? 1 : 4;
		} else if (dx < 0.001f && dy < 0.001f) {
			// A stationary press on the gate lane or a note edge must not
			// create an empty undo step or change the template.
			e.consume(this);
			return;
		}
		dragMoved_ = true;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		if (dragCopy_ && (dragMode_ == 1 || dragMode_ == 4)) {
			float timeDelta = 0.f;
			float pitchDelta = 0.f;
			if (dragMode_ == 4) {
				float desired = snapPhase(xToPhase(p.x) - dragGrabPhase_);
				timeDelta = groupTimeDelta(desired);
			} else {
				pitchDelta = (dragStartPos_.y - p.y) / roll_.size.y * pitchSpan_;
			}
			updateCopyGhost(timeDelta, pitchDelta);
			setCursorKind(dragMode_ == 1 ? 2 : 1);
			e.consume(this);
			return;
		}
		SampleGate::NoteEvent& ev = m->template_[dragNote_];
		// Snapshot before the first movement actually changes the template.
		if (!dragUndoPushed_) {
			m->pushUndoSnapshot();
			dragUndoPushed_ = true;
		}
		if (dragMode_ == 1) {
			float delta = (dragStartPos_.y - p.y) / roll_.size.y * pitchSpan_;
			applyGroupPitch(delta);
		} else if (dragMode_ == 2) {
			float end = snapPhase(xToPhase(p.x) - dragGrabPhase_);
			if (dragNote_ >= 0 && dragNote_ < (int)dragStartTemplate_.size() && !dragSelection_.empty()) {
				// Resize every selected event by the primary edge's delta. Each
				// note stops at its own next onset, so group resize cannot overlap.
				const SampleGate::NoteEvent& primary = dragStartTemplate_[dragNote_];
				float delta = end - (primary.start + primary.duration);
				for (int n = 0; n < m->templateNoteCount_ && n < (int)dragStartTemplate_.size(); n++) {
					if (!dragEventMoving(n))
						continue;
					const SampleGate::NoteEvent& orig = dragStartTemplate_[n];
					SampleGate::NoteEvent& dst = m->template_[n];
					float next = n + 1 < (int)dragStartTemplate_.size() ? dragStartTemplate_[n + 1].start : 1.f;
					float duration = clampF(orig.duration + delta, 0.001f, std::max(0.001f, next - orig.start));
					dst.duration = duration;
					dst.gateEnd = clampF(orig.gateEnd, dst.start + 0.001f, dst.start + duration);
				}
			} else {
				end = clampF(end, ev.start + 0.001f, nextStart(dragNote_));
				ev.duration = std::max(0.001f, end - ev.start);
				ev.gateEnd = clampF(dragStartGateEnd_, ev.start + 0.001f, ev.start + ev.duration);
			}
		} else if (dragMode_ == 3) {
			float end = snapPhase(xToPhase(p.x) - dragGrabPhase_);
			if (dragNote_ >= 0 && dragNote_ < (int)dragStartTemplate_.size() && !dragSelection_.empty()) {
				// Group gate resize: apply the primary gate edge's delta to
				// every selected event, stopping each gate at its own note end.
				const SampleGate::NoteEvent& primary = dragStartTemplate_[dragNote_];
				float delta = end - primary.gateEnd;
				for (int n = 0; n < m->templateNoteCount_ && n < (int)dragStartTemplate_.size(); n++) {
					if (!dragEventMoving(n))
						continue;
					const SampleGate::NoteEvent& orig = dragStartTemplate_[n];
					m->template_[n].gateEnd = clampF(orig.gateEnd + delta,
						orig.start + 0.001f, orig.start + orig.duration);
				}
			} else {
				ev.gateEnd = clampF(end, ev.start + 0.001f, ev.start + ev.duration);
			}
		} else if (dragMode_ == 4) {
			float desired = snapPhase(xToPhase(p.x) - dragGrabPhase_);
			applyGroupTime(groupTimeDelta(desired));
		} else if (dragMode_ == 5) {
			float delta = (dragStartPos_.y - p.y) / (gate_.size.y - 25.f);
			if (!dragSelection_.empty() && dragNote_ >= 0 && dragNote_ < (int)dragStartTemplate_.size()) {
				for (int n = 0; n < m->templateNoteCount_ && n < (int)dragStartTemplate_.size(); n++) {
					if (!dragEventMoving(n))
						continue;
					m->template_[n].velocity = clampF(dragStartTemplate_[n].velocity + delta, 0.f, 1.f);
				}
			} else {
				ev.velocity = clampF(dragStartValue_ + delta, 0.f, 1.f);
			}
		}
		setCursorKind(dragMode_ == 1 || dragMode_ == 5 ? 2 : 1);
		e.consume(this);
	}

	void onDragEnd(const DragEndEvent& e) override {
		if (loopDrag_ != 0) {
			loopDrag_ = 0;
			applyAudition(false);
		}
		if (marqueeActive_) {
			marqueeActive_ = false;
			updateMarqueeSelection();
		}
		finishCopyDrag();
		dragMode_ = 0;
		dragNote_ = dragVoice_ = -1;
		setCursorKind(hoverCursor_);
		e.consume(this);
	}

	void deleteVoice(int n, int voice) {
		SampleGate* m = module();
		if (!m)
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		if (n < 0 || n >= m->templateNoteCount_)
			return;
		m->pushUndoSnapshot();
		SampleGate::NoteEvent& ev = m->template_[n];
		if (voice >= 0 && voice < ev.voices && ev.voices > 1) {
			for (int v = voice; v < ev.voices - 1; v++)
				ev.pitch[v] = ev.pitch[v + 1];
			ev.voices--;
			ev.pitch[ev.voices] = 0.f;
			selectedNote_ = n;
			selectedVoice_ = -1;
		} else {
			for (int i = n; i < m->templateNoteCount_ - 1; i++)
				m->template_[i] = m->template_[i + 1];
			m->templateNoteCount_--;
			selectedNote_ = selectedVoice_ = -1;
		}
		m->templateValid_ = m->templateNoteCount_ > 0;
		clearSelection();
		hoverNote_ = hoverVoice_ = hoverGate_ = -1;
		message_ = "Voice deleted";
	}

	void deleteSelection() {
		SampleGate* m = module();
		if (!m || selection_.empty())
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		m->pushUndoSnapshot();
		int removed = 0;
		// Walk backwards so erasing an event never shifts an index that is
		// still pending.
		for (int n = m->templateNoteCount_ - 1; n >= 0; n--) {
			SampleGate::NoteEvent& ev = m->template_[n];
			int selectedVoices = 0;
			for (int v = 0; v < ev.voices; v++) {
				if (isSelected(n, v))
					selectedVoices++;
			}
			if (selectedVoices <= 0)
				continue;
			if (selectedVoices >= ev.voices) {
				for (int i = n; i < m->templateNoteCount_ - 1; i++)
					m->template_[i] = m->template_[i + 1];
				m->templateNoteCount_--;
				removed += selectedVoices;
			} else {
				int w = 0;
				for (int v = 0; v < ev.voices; v++) {
					if (!isSelected(n, v))
						ev.pitch[w++] = ev.pitch[v];
				}
				ev.voices = w;
				for (int v = w; v < SampleGate::SG_MAX_CHORD_VOICES; v++)
					ev.pitch[v] = 0.f;
				removed += selectedVoices;
			}
		}
		if (removed > 0) {
			m->templateValid_ = m->templateNoteCount_ > 0;
			clearSelection();
			hoverNote_ = hoverVoice_ = hoverGate_ = -1;
			message_ = string::f("%d voices deleted", removed);
		}
	}

	void copySelection() {
		SampleGate* m = module();
		if (!m || selection_.empty())
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		float beatsPerLoop = (float)bars() * 4.f;
		float minStart = 1.f;
		for (size_t s = 0; s < selection_.size(); s++) {
			int n = selection_[s].first;
			if (n >= 0 && n < m->templateNoteCount_)
				minStart = std::min(minStart, m->template_[n].start);
		}
		if (minStart > 1.f)
			return;
		clipboard_.clear();
		int copied = 0;
		for (int n = 0; n < m->templateNoteCount_; n++) {
			const SampleGate::NoteEvent& ev = m->template_[n];
			ClipEvent c;
			int voices = 0;
			for (int v = 0; v < ev.voices; v++) {
				if (isSelected(n, v) && voices < SampleGate::SG_MAX_CHORD_VOICES) {
					c.pitch[voices++] = ev.pitch[v];
					copied++;
				}
			}
			if (voices <= 0)
				continue;
			c.voices = voices;
			c.offsetBeats = (ev.start - minStart) * beatsPerLoop;
			c.durationBeats = ev.duration * beatsPerLoop;
			c.gateBeats = (ev.gateEnd - ev.start) * beatsPerLoop;
			c.velocity = ev.velocity;
			clipboard_.push_back(c);
		}
		message_ = string::f("%d voices copied", copied);
	}

	void pasteClipboard() {
		SampleGate* m = module();
		if (!m)
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		if (clipboard_.empty()) {
			message_ = "Clipboard is empty";
			return;
		}
		int addCount = (int)clipboard_.size();
		if (m->templateNoteCount_ + addCount > SampleGate::SG_MAX_TEMPLATE_NOTES) {
			message_ = "Not enough template space";
			return;
		}
		float beatsPerLoop = (float)bars() * 4.f;
		float anchor = 0.f;
		if (roll_.contains(hoverPos_))
			anchor = xToPhase(hoverPos_.x);
		else if (m->playing_ || m->auditionActive_)
			anchor = (float)m->templatePhase_;
		anchor = snapPhase(anchor);

		SampleGate::NoteEvent added[SampleGate::SG_MAX_TEMPLATE_NOTES];
		for (int i = 0; i < addCount; i++) {
			const ClipEvent& c = clipboard_[i];
			float start = anchor + c.offsetBeats / beatsPerLoop;
			float duration = c.durationBeats / beatsPerLoop;
			float gate = c.gateBeats / beatsPerLoop;
			if (start < -1e-5f || start + duration > 1.0001f || duration <= 0.f) {
				message_ = "Paste does not fit in the loop";
				return;
			}
			SampleGate::NoteEvent ev;
			ev.start = clampF(start, 0.f, 1.f);
			ev.duration = std::max(0.001f, duration);
			ev.gateEnd = ev.start + clampF(gate, 0.001f, ev.duration);
			ev.voices = std::max(1, std::min(c.voices, SampleGate::SG_MAX_CHORD_VOICES));
			for (int v = 0; v < SampleGate::SG_MAX_CHORD_VOICES; v++)
				ev.pitch[v] = v < ev.voices ? c.pitch[v] : 0.f;
			ev.velocity = clampF(c.velocity, 0.f, 1.f);
			added[i] = ev;
		}
		// The template is a sequence of non-overlapping events. Refuse a paste
		// that would cross an existing onset or be crossed by one.
		for (int i = 0; i < addCount; i++) {
			float a0 = added[i].start;
			float a1 = a0 + added[i].duration;
			for (int j = 0; j < m->templateNoteCount_; j++) {
				const SampleGate::NoteEvent& ev = m->template_[j];
				float b0 = ev.start;
				float b1 = b0 + ev.duration;
				if (a0 < b1 - 1e-5f && a1 > b0 + 1e-5f) {
					message_ = "Paste overlaps an existing event";
					return;
				}
			}
			for (int j = 0; j < i; j++) {
				float b0 = added[j].start;
				float b1 = b0 + added[j].duration;
				if (a0 < b1 - 1e-5f && a1 > b0 + 1e-5f) {
					message_ = "Paste overlaps itself";
					return;
				}
			}
		}

		m->pushUndoSnapshot();
		SampleGate::NoteEvent old[SampleGate::SG_MAX_TEMPLATE_NOTES];
		int oldCount = m->templateNoteCount_;
		for (int i = 0; i < oldCount; i++)
			old[i] = m->template_[i];
		int out = 0;
		int oi = 0;
		int ai = 0;
		std::vector<int> pastedIndices;
		while (oi < oldCount || ai < addCount) {
			if (ai < addCount && (oi >= oldCount || added[ai].start < old[oi].start)) {
				pastedIndices.push_back(out);
				m->template_[out++] = added[ai++];
			} else {
				m->template_[out++] = old[oi++];
			}
		}
		m->templateNoteCount_ = out;
		// Inserting an event can shorten the preceding one's available space.
		for (int i = 0; i < m->templateNoteCount_; i++) {
			SampleGate::NoteEvent& ev = m->template_[i];
			float next = (i + 1 < m->templateNoteCount_) ? m->template_[i + 1].start : 1.f;
			if (next > ev.start)
				ev.duration = std::min(ev.duration, next - ev.start);
			ev.duration = std::max(0.0005f, ev.duration);
			ev.gateEnd = std::min(ev.gateEnd, ev.start + ev.duration);
			if (ev.gateEnd <= ev.start)
				ev.gateEnd = ev.start + ev.duration;
		}
		m->templateValid_ = m->templateNoteCount_ > 0;
		clearSelection();
		for (size_t i = 0; i < pastedIndices.size(); i++) {
			int n = pastedIndices[i];
			if (n >= 0 && n < m->templateNoteCount_) {
				for (int v = 0; v < m->template_[n].voices; v++)
					addSelection(n, v);
			}
		}
		int pastedVoices = 0;
		for (size_t i = 0; i < clipboard_.size(); i++)
			pastedVoices += clipboard_[i].voices;
		message_ = string::f("%d voices pasted", pastedVoices);
	}

	void addAt(Vec p) {
		SampleGate* m = module();
		if (!m)
			return;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		float rawPhase = xToPhase(p.x);
		float pitch = yToPitch(p.y);
		if (m->templateSnapSemitones_)
			pitch = std::round(pitch * 12.f) / 12.f;
		pitch = clampF(pitch, -4.f, 4.f);

		// In Harmony, double-clicking an empty pitch inside an existing event
		// adds another voice to that chord instead of overlapping a new event.
		if (mode() == 1) {
			for (int i = 0; i < m->templateNoteCount_; i++) {
				SampleGate::NoteEvent& ev = m->template_[i];
				if (rawPhase >= ev.start && rawPhase <= ev.start + ev.duration &&
						ev.voices < SampleGate::SG_MAX_CHORD_VOICES) {
					m->pushUndoSnapshot();
					ev.pitch[ev.voices++] = pitch;
					selectOnly(i, ev.voices - 1);
					m->templateValid_ = true;
					previewNote(selectedNote_, selectedVoice_);
					return;
				}
			}
		}
		if (m->templateNoteCount_ >= SampleGate::SG_MAX_TEMPLATE_NOTES)
			return;

		float start = snapPhase(rawPhase);
		int insert = 0;
		while (insert < m->templateNoteCount_ && m->template_[insert].start < start)
			insert++;
		if (insert > 0) {
			const SampleGate::NoteEvent& prev = m->template_[insert - 1];
			start = std::max(start, prev.start + prev.duration);
		}
		float ns = insert < m->templateNoteCount_ ? m->template_[insert].start : 1.f;
		float snap = m->templateSnapBeats_;
		float duration = (snap > 0.f ? snap : 1.f) / (bars() * 4.f);
		duration = std::min(duration, ns - start);
		if (duration < 0.001f)
			return;
		m->pushUndoSnapshot();
		for (int i = m->templateNoteCount_; i > insert; i--)
			m->template_[i] = m->template_[i - 1];
		SampleGate::NoteEvent ev;
		ev.start = start;
		ev.duration = duration;
		double loopSec = m->templateLengthSeconds();
		if (m->gateDuration_ > 0.f && loopSec > 0.0)
			ev.gateEnd = start + std::min(duration, (float)(m->gateDuration_ / loopSec));
		else
			ev.gateEnd = start + duration;
		ev.voices = 1;
		ev.pitch[0] = pitch;
		ev.velocity = 1.f;
		m->template_[insert] = ev;
		m->templateNoteCount_++;
		m->templateValid_ = true;
		selectOnly(insert, 0);
		previewNote(selectedNote_, selectedVoice_);
	}

	void onHover(const HoverEvent& e) override {
		hoverPos_ = e.pos;
		if (dragNote_ < 0 && !marqueeActive_ && loopDrag_ == 0) {
			if (ruler_.contains(e.pos)) {
				hoverNote_ = hoverVoice_ = hoverGate_ = -1;
				hoverCursor_ = 1;
				setCursorKind(1);
			} else {
				hitTest(e.pos);
				setCursorKind(hoverCursor_);
			}
		}
		e.consume(this);
	}

	void onLeave(const LeaveEvent& e) override {
		if (dragNote_ < 0 && !marqueeActive_ && loopDrag_ == 0) {
			hoverNote_ = hoverVoice_ = hoverGate_ = -1;
			hoverCursor_ = 0;
			setCursorKind(0);
		}
	}

	void onHoverScroll(const HoverScrollEvent& e) override {
		if (APP->window->getMods() & RACK_MOD_CTRL) {
			float phase = xToPhase(e.pos.x);
			if (e.scrollDelta.y > 0)
				zoomBars_ = std::min(SampleGate::SG_MAX_TEMPLATE_BARS, zoomBars_ * 2);
			else
				zoomBars_ = std::max(1, zoomBars_ / 2);
			float newScroll = phase * bars() - (e.pos.x - roll_.pos.x) / roll_.size.x * barsVisible();
			scrollBar_ = (int)std::round(newScroll);
			clampScroll();
		} else if (APP->window->getMods() & RACK_MOD_SHIFT) {
			scrollBar_ += e.scrollDelta.y > 0 ? -1 : 1;
			clampScroll();
		} else {
			pitchCenter_ += (e.scrollDelta.y > 0 ? 1.f : -1.f) * 3.f / 12.f;
			clampScroll();
		}
		e.consume(this);
	}

	template <typename TEvent>
	void handleKeyEvent(const TEvent& e) {
		if (e.action == GLFW_PRESS || e.action == GLFW_REPEAT) {
			if (e.key == GLFW_KEY_ESCAPE) {
				e.consume(this);
				close();
				return;
			}
			bool ctrl = (e.mods & RACK_MOD_CTRL) != 0;
			bool shift = (e.mods & RACK_MOD_SHIFT) != 0;
			if (e.action == GLFW_PRESS && ctrl && e.key == GLFW_KEY_Z) {
				if (shift)
					redoEdit();
				else
					undoEdit();
			} else if (e.action == GLFW_PRESS && ctrl && e.key == GLFW_KEY_Y) {
				redoEdit();
			} else if (ctrl && e.key == GLFW_KEY_A) {
				SampleGate* m = module();
				if (m) {
					std::lock_guard<std::recursive_mutex> lock(m->mutex_);
					clearSelection();
					for (int n = 0; n < m->templateNoteCount_; n++) {
						for (int v = 0; v < m->template_[n].voices; v++)
							addSelection(n, v);
					}
					message_ = string::f("%d voices selected", (int)selection_.size());
				}
			} else if (ctrl && e.key == GLFW_KEY_C) {
				copySelection();
			} else if (e.action == GLFW_PRESS && ctrl && e.key == GLFW_KEY_V) {
				pasteClipboard();
			} else if (e.action == GLFW_PRESS && ctrl && e.key == GLFW_KEY_X) {
				copySelection();
				deleteSelection();
				message_ = "Selection cut";
			} else if (e.action == GLFW_PRESS && (e.key == GLFW_KEY_DELETE || e.key == GLFW_KEY_BACKSPACE)) {
				deleteSelection();
			} else if (e.key == GLFW_KEY_UP || e.key == GLFW_KEY_DOWN) {
				SampleGate* m = module();
				if (m) {
					std::lock_guard<std::recursive_mutex> lock(m->mutex_);
					float delta = ctrl ? 1.f : 1.f / 12.f;
					if (e.key == GLFW_KEY_DOWN)
						delta = -delta;
					if (selection_.empty() && selectedNote_ >= 0 && selectedVoice_ >= 0)
						addSelection(selectedNote_, selectedVoice_);
					if (!selection_.empty() && e.action == GLFW_PRESS)
						m->pushUndoSnapshot();
					for (size_t s = 0; s < selection_.size(); s++) {
						int n = selection_[s].first;
						int v = selection_[s].second;
						if (n >= 0 && n < m->templateNoteCount_ && v >= 0 && v < m->template_[n].voices)
							m->template_[n].pitch[v] = clampF(m->template_[n].pitch[v] + delta, -4.f, 4.f);
					}
				}
			}
		}
		// Swallow all other Rack shortcuts while the editor is open.
		e.consume(this);
	}

	// SelectKey reaches the selected widget before the Scene's global
	// shortcuts, so it is the reliable path for CTRL+Z/A/Delete while the
	// editor is open. HoverKey stays as a fallback for the short window
	// before the overlay has claimed selection.
	void onSelectKey(const SelectKeyEvent& e) override {
		if (closing_)
			return;
		handleKeyEvent(e);
	}

	void onHoverKey(const HoverKeyEvent& e) override {
		if (closing_)
			return;
		handleKeyEvent(e);
	}

	void onPathDrop(const PathDropEvent& e) override {
		e.consume(this);
	}

	void drawText(NVGcontext* vg, float x, float y, const std::string& s, NVGcolor color, float size = 8.f, int align = NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE) {
		if (!APP->window->uiFont)
			return;
		nvgFontFaceId(vg, APP->window->uiFont->handle);
		nvgFontSize(vg, size);
		nvgTextAlign(vg, align);
		nvgFillColor(vg, color);
		nvgText(vg, x, y, s.c_str(), NULL);
	}

	void draw(const DrawArgs& args) override {
		if (closing_)
			return;
		SampleGate* m = module();
		if (!m)
			return;
		NVGcontext* vg = args.vg;
		std::lock_guard<std::recursive_mutex> lock(m->mutex_);
		NVGcolor gold = nvgRGB(0xe8, 0xb3, 0x4a);
		NVGcolor cyan = nvgRGB(0x46, 0xc8, 0xd9);
		NVGcolor light = nvgRGB(0xdf, 0xdf, 0xe9);
		NVGcolor dim = nvgRGB(0x9a, 0x9a, 0xa8);

		nvgBeginPath(vg);
		nvgRect(vg, 0.f, 0.f, box.size.x, box.size.y);
		nvgFillColor(vg, nvgRGBA(0x00, 0x00, 0x00, 0xb0));
		nvgFill(vg);
		nvgBeginPath(vg);
		nvgRoundedRect(vg, panel_.pos.x, panel_.pos.y, panel_.size.x, panel_.size.y, 6.f);
		nvgFillColor(vg, nvgRGB(0x12, 0x14, 0x1c));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0x90));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
		drawText(vg, panel_.pos.x + 14.f, panel_.pos.y + 20.f, "CV Template · Piano Roll", gold, 11.f);
		drawText(vg, panel_.pos.x + 14.f, panel_.pos.y + 34.f,
			"Shift+drag: select · Ctrl+drag: copy · Ctrl+C/V/X · Ctrl+Z/Y: undo/redo · double-click: add/delete · click: audition", dim, 7.f);

		bool undoReady = canUndoEdit();
		bool redoReady = canRedoEdit();
		nvgBeginPath(vg);
		nvgRoundedRect(vg, undoButton_.pos.x, undoButton_.pos.y, undoButton_.size.x, undoButton_.size.y, 3.f);
		nvgFillColor(vg, undoReady ? nvgRGBA(0x46, 0xc8, 0xd9, 0x25) : nvgRGBA(0xff, 0xff, 0xff, 0x08));
		nvgFill(vg);
		drawText(vg, undoButton_.pos.x + undoButton_.size.x * 0.5f, undoButton_.pos.y + 12.f, "UNDO",
			undoReady ? cyan : nvgRGBA(0x9a, 0x9a, 0xa8, 0x60), 8.f, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
		nvgBeginPath(vg);
		nvgRoundedRect(vg, redoButton_.pos.x, redoButton_.pos.y, redoButton_.size.x, redoButton_.size.y, 3.f);
		nvgFillColor(vg, redoReady ? nvgRGBA(0x46, 0xc8, 0xd9, 0x25) : nvgRGBA(0xff, 0xff, 0xff, 0x08));
		nvgFill(vg);
		drawText(vg, redoButton_.pos.x + redoButton_.size.x * 0.5f, redoButton_.pos.y + 12.f, "REDO",
			redoReady ? cyan : nvgRGBA(0x9a, 0x9a, 0xa8, 0x60), 8.f, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

		nvgBeginPath(vg);
		nvgRoundedRect(vg, close_.pos.x, close_.pos.y, close_.size.x, close_.size.y, 3.f);
		nvgFillColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0x25));
		nvgFill(vg);
		drawText(vg, close_.pos.x + close_.size.x * 0.5f, close_.pos.y + 12.f, "CLOSE  Esc", cyan, 8.f, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

		// Audition-loop ruler. Dragging its edges changes only the editor
		// preview; the sample START/END and the patch stay untouched.
		nvgBeginPath(vg);
		nvgRect(vg, ruler_.pos.x, ruler_.pos.y, ruler_.size.x, ruler_.size.y);
		nvgFillColor(vg, nvgRGB(0x0a, 0x0c, 0x13));
		nvgFill(vg);
		float loopX0 = phaseToX(loopStart_);
		float loopX1 = phaseToX(loopEnd_);
		nvgSave(vg);
		nvgScissor(vg, ruler_.pos.x, ruler_.pos.y, ruler_.size.x, ruler_.size.y);
		if (loopX1 > loopX0 + 0.5f) {
			nvgBeginPath(vg);
			nvgRect(vg, loopX0, ruler_.pos.y + 2.f, loopX1 - loopX0, ruler_.size.y - 4.f);
			nvgFillColor(vg, auditionOn_ ? nvgRGBA(0x46, 0xc8, 0xd9, 0x3c) : nvgRGBA(0xff, 0xff, 0xff, 0x0e));
			nvgFill(vg);
			nvgBeginPath(vg);
			nvgMoveTo(vg, loopX0, ruler_.pos.y + 2.f);
			nvgLineTo(vg, loopX1, ruler_.pos.y + 2.f);
			nvgMoveTo(vg, loopX0, ruler_.pos.y + ruler_.size.y - 2.f);
			nvgLineTo(vg, loopX1, ruler_.pos.y + ruler_.size.y - 2.f);
			nvgStrokeColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, auditionOn_ ? 0xc0 : 0x45));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
			nvgBeginPath(vg);
			nvgRect(vg, loopX0 - 1.5f, ruler_.pos.y + 1.f, 3.f, ruler_.size.y - 2.f);
			nvgRect(vg, loopX1 - 1.5f, ruler_.pos.y + 1.f, 3.f, ruler_.size.y - 2.f);
			nvgFillColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, auditionOn_ ? 0xe0 : 0x55));
			nvgFill(vg);
		}
		nvgRestore(vg);
		nvgBeginPath(vg);
		nvgMoveTo(vg, ruler_.pos.x, ruler_.pos.y + ruler_.size.y - 0.5f);
		nvgLineTo(vg, ruler_.pos.x + ruler_.size.x, ruler_.pos.y + ruler_.size.y - 0.5f);
		nvgStrokeColor(vg, nvgRGBA(0x5a, 0x5a, 0x6e, 0x70));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
		nvgBeginPath(vg);
		nvgRoundedRect(vg, loopButton_.pos.x, loopButton_.pos.y, loopButton_.size.x, loopButton_.size.y, 2.f);
		nvgFillColor(vg, auditionOn_ ? nvgRGBA(0x46, 0xc8, 0xd9, 0x50) : nvgRGBA(0x46, 0xc8, 0xd9, 0x16));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, auditionOn_ ? 0xd0 : 0x60));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
		drawText(vg, loopButton_.pos.x + loopButton_.size.x * 0.5f, loopButton_.pos.y + loopButton_.size.y * 0.5f,
			"LOOP", auditionOn_ ? cyan : dim, 7.f, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

		bool snapOn = m->templateSnapBeats_ > 0.f;
		nvgBeginPath(vg);
		nvgRoundedRect(vg, snapButton_.pos.x, snapButton_.pos.y, snapButton_.size.x, snapButton_.size.y, 2.f);
		nvgFillColor(vg, snapOn ? nvgRGBA(0x46, 0xc8, 0xd9, 0x50) : nvgRGBA(0xff, 0xff, 0xff, 0x08));
		nvgFill(vg);
		nvgStrokeColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, snapOn ? 0xd0 : 0x40));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
		drawText(vg, snapButton_.pos.x + snapButton_.size.x * 0.5f, snapButton_.pos.y + snapButton_.size.y * 0.5f,
			("SNAP " + snapText(m->templateSnapBeats_)).c_str(), snapOn ? cyan : dim, 6.5f, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

		nvgBeginPath(vg);
		nvgRoundedRect(vg, barsButton_.pos.x, barsButton_.pos.y, barsButton_.size.x, barsButton_.size.y, 2.f);
		nvgFillColor(vg, m->templateIndependent_ ? nvgRGBA(0xe8, 0xb3, 0x4a, 0x45) : nvgRGBA(0xff, 0xff, 0xff, 0x08));
		nvgFill(vg);
		nvgStrokeColor(vg, m->templateIndependent_ ? nvgRGBA(0xe8, 0xb3, 0x4a, 0xc0) : nvgRGBA(0x5a, 0x5a, 0x6e, 0x60));
		nvgStrokeWidth(vg, 1.f);
		nvgStroke(vg);
		drawText(vg, barsButton_.pos.x + barsButton_.size.x * 0.5f, barsButton_.pos.y + barsButton_.size.y * 0.5f,
			string::f("%d BARS", m->templateBars_).c_str(), m->templateIndependent_ ? gold : dim, 6.5f, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);

		// Piano roll and keyboard.
		nvgBeginPath(vg);
		nvgRect(vg, roll_.pos.x, roll_.pos.y, roll_.size.x, roll_.size.y);
		nvgFillColor(vg, nvgRGB(0x0c, 0x0e, 0x15));
		nvgFill(vg);
		float keyX = panel_.pos.x + 10.f;
		float keyW = roll_.pos.x - keyX - 5.f;
		// Keep the keyboard and grid inside the roll so the top key row
		// cannot paint over the ruler or the LOOP button.
		nvgSave(vg);
		nvgScissor(vg, keyX, roll_.pos.y, roll_.pos.x + roll_.size.x - keyX, roll_.size.y);
		int firstSemi = (int)std::floor((pitchCenter_ - pitchSpan_ * 0.5f) * 12.f);
		int lastSemi = (int)std::ceil((pitchCenter_ + pitchSpan_ * 0.5f) * 12.f);
		float rowH = roll_.size.y / (pitchSpan_ * 12.f);
		for (int semi = firstSemi; semi <= lastSemi; semi++) {
			int pc = ((semi % 12) + 12) % 12;
			bool black = pc == 1 || pc == 3 || pc == 6 || pc == 8 || pc == 10;
			float y = pitchToY(semi / 12.f);
			if (black) {
				nvgBeginPath(vg);
				nvgRect(vg, roll_.pos.x, y - rowH * 0.5f, roll_.size.x, rowH);
				nvgFillColor(vg, nvgRGBA(0xff, 0xff, 0xff, 0x08));
				nvgFill(vg);
			}
			nvgBeginPath(vg);
			nvgRect(vg, keyX, y - rowH * 0.5f, keyW, std::max(1.f, rowH - 1.f));
			nvgFillColor(vg, black ? nvgRGB(0x24, 0x26, 0x30) : nvgRGB(0xb8, 0xbc, 0xc8));
			nvgFill(vg);
			if (pc == 0)
				drawText(vg, keyX + 3.f, y, pitchName(semi / 12.f), nvgRGB(0x10, 0x10, 0x14), 7.f);
			// pitchToY() is the note center; the grid belongs on the lower
			// row boundary, not through the key and the note bar.
			nvgBeginPath(vg);
			nvgMoveTo(vg, roll_.pos.x, y + rowH * 0.5f);
			nvgLineTo(vg, roll_.pos.x + roll_.size.x, y + rowH * 0.5f);
			nvgStrokeColor(vg, nvgRGBA(0x5a, 0x5a, 0x6e, pc == 0 ? 0x60 : 0x25));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
		}

		int beatsVisible = barsVisible() * 4;
		for (int i = 0; i <= beatsVisible; i++) {
			float x = roll_.pos.x + (float)i / beatsVisible * roll_.size.x;
			bool bar = i % 4 == 0;
			nvgBeginPath(vg);
			nvgMoveTo(vg, x, roll_.pos.y);
			nvgLineTo(vg, x, roll_.pos.y + roll_.size.y);
			nvgStrokeColor(vg, nvgRGBA(0x6a, 0x6a, 0x80, bar ? 0x70 : 0x30));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
			if (bar && i < beatsVisible)
				drawText(vg, x + 3.f, roll_.pos.y + 7.f, string::f("%d", scrollBar_ + i / 4 + 1), dim, 7.f);
		}
		nvgRestore(vg);

		nvgSave(vg);
		nvgScissor(vg, roll_.pos.x, roll_.pos.y, roll_.size.x, roll_.size.y);
		for (int i = 0; i < m->templateNoteCount_; i++) {
			const SampleGate::NoteEvent& ev = m->template_[i];
			float x0 = phaseToX(ev.start);
			float x1 = phaseToX(ev.start + ev.duration);
			if (x1 < roll_.pos.x || x0 > roll_.pos.x + roll_.size.x)
				continue;
			for (int v = 0; v < ev.voices; v++) {
				float y = pitchToY(ev.pitch[v]);
				float h = clampF(rowH * 0.72f, 4.f, 10.f);
				bool selected = isSelected(i, v) || (i == dragNote_ && v == dragVoice_);
				bool primary = (i == selectedNote_ && v == selectedVoice_);
				nvgBeginPath(vg);
				nvgRoundedRect(vg, x0, y - h * 0.5f, std::max(2.f, x1 - x0 - 1.f), h, 2.f);
				nvgFillColor(vg, selected ? nvgRGB(0xff, 0xd8, 0x78) : gold);
				nvgFill(vg);
				if (selected) {
					nvgStrokeColor(vg, nvgRGBA(0xff, 0xff, 0xff, primary ? 0xff : 0xa0));
					nvgStrokeWidth(vg, primary ? 1.5f : 1.f);
					nvgStroke(vg);
				}
				if (x1 - x0 > 32.f && h >= 6.f)
					drawText(vg, x0 + 3.f, y, pitchName(ev.pitch[v]), nvgRGB(0x28, 0x20, 0x14), 7.f);
			}
		}
		// Ctrl+drag copies are previews only. Cyan means the drop is valid;
		// red means it would overlap an event or exceed the chord capacity.
		if (dragCopy_ && dragMoved_ && !dragGhost_.empty()) {
			NVGcolor ghost = dragGhostValid_ ? cyan : nvgRGB(0xff, 0x60, 0x60);
			float gh = clampF(rowH * 0.72f, 4.f, 10.f);
			for (size_t i = 0; i < dragGhost_.size(); i++) {
				const SampleGate::NoteEvent& ev = dragGhost_[i];
				float x0 = phaseToX(ev.start);
				float x1 = phaseToX(ev.start + ev.duration);
				for (int v = 0; v < ev.voices; v++) {
					float y = pitchToY(ev.pitch[v]);
					nvgBeginPath(vg);
					nvgRoundedRect(vg, x0, y - gh * 0.5f, std::max(2.f, x1 - x0 - 1.f), gh, 2.f);
					nvgFillColor(vg, nvgRGBAf(ghost.r, ghost.g, ghost.b, 0.35f));
					nvgFill(vg);
					nvgStrokeColor(vg, ghost);
					nvgStrokeWidth(vg, 1.f);
					nvgStroke(vg);
				}
			}
		}
		if (marqueeActive_) {
			float mx0 = std::min(marqueeStart_.x, marqueeEnd_.x);
			float mx1 = std::max(marqueeStart_.x, marqueeEnd_.x);
			float my0 = std::min(marqueeStart_.y, marqueeEnd_.y);
			float my1 = std::max(marqueeStart_.y, marqueeEnd_.y);
			nvgBeginPath(vg);
			nvgRect(vg, mx0, my0, mx1 - mx0, my1 - my0);
			nvgFillColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0x24));
			nvgFill(vg);
			nvgStrokeColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0xb0));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
		}
		if (m->playing_ || m->auditionActive_) {
			float px = phaseToX((float)m->templatePhase_);
			nvgBeginPath(vg);
			nvgMoveTo(vg, px, roll_.pos.y);
			nvgLineTo(vg, px, roll_.pos.y + roll_.size.y);
			nvgStrokeColor(vg, nvgRGBA(0xff, 0xff, 0xff, 0x75));
			nvgStrokeWidth(vg, 1.f);
			nvgStroke(vg);
		}
		nvgRestore(vg);

		// Gate duration (width) and velocity (height), one bar per event.
		nvgBeginPath(vg);
		nvgRect(vg, gate_.pos.x, gate_.pos.y, gate_.size.x, gate_.size.y);
		nvgFillColor(vg, nvgRGB(0x0c, 0x0e, 0x15));
		nvgFill(vg);
		drawText(vg, keyX, gate_.pos.y + 10.f, "GATE / VELOCITY", dim, 7.f);
		float baseline = gate_.pos.y + gate_.size.y - 12.f;
		nvgBeginPath(vg);
		nvgMoveTo(vg, gate_.pos.x, baseline);
		nvgLineTo(vg, gate_.pos.x + gate_.size.x, baseline);
		nvgStrokeColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, 0x35));
		nvgStroke(vg);
		for (int i = 0; i < m->templateNoteCount_; i++) {
			const SampleGate::NoteEvent& ev = m->template_[i];
			float x0 = phaseToX(ev.start);
			float gx = phaseToX(ev.gateEnd);
			float height = clampF(ev.velocity, 0.f, 1.f) * (gate_.size.y - 25.f);
			float top = baseline - height;
			bool gateSelected = eventAllSelected(i) || (i == dragNote_ && dragVoice_ < 0);
			nvgBeginPath(vg);
			nvgRect(vg, x0, top, std::max(2.f, gx - x0), std::max(1.f, height));
			nvgFillColor(vg, nvgRGBA(0x46, 0xc8, 0xd9, gateSelected ? 0xd0 : 0x60));
			nvgFill(vg);
			nvgBeginPath(vg);
			nvgMoveTo(vg, x0, gate_.pos.y + 14.f);
			nvgLineTo(vg, x0, baseline);
			nvgStrokeColor(vg, cyan);
			nvgStrokeWidth(vg, 2.f);
			nvgStroke(vg);
			if (gx - x0 > 34.f && height > 10.f)
				drawText(vg, x0 + 3.f, top + 7.f, string::f("%.1f V", ev.velocity * 10.f), light, 7.f);
		}

		int voices = 0;
		for (int i = 0; i < m->templateNoteCount_; i++)
			voices += m->template_[i].voices;
		std::string status = string::f("%d events · %d voices · %d bars", m->templateNoteCount_, voices, m->templateBars_);
		if (!selection_.empty())
			status += string::f("  |  %d selected", (int)selection_.size());
		if (selectedNote_ >= 0 && selectedNote_ < m->templateNoteCount_) {
			const SampleGate::NoteEvent& ev = m->template_[selectedNote_];
			status += "  |  ";
			if (selectedVoice_ >= 0 && selectedVoice_ < ev.voices)
				status += pitchName(ev.pitch[selectedVoice_]) + "  ";
			status += string::f("%.1f V", ev.velocity * 10.f);
		}
		if (auditionOn_)
			status += string::f("  |  LOOP %.2f–%.2f", loopStart_, loopEnd_);
		drawText(vg, panel_.pos.x + 14.f, panel_.pos.y + panel_.size.y - 11.f, status, light, 8.f);
		if (!message_.empty())
			drawText(vg, panel_.pos.x + panel_.size.x - 14.f, panel_.pos.y + panel_.size.y - 11.f,
				message_, cyan, 8.f, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
		OpaqueWidget::draw(args);
	}
};

inline SampleGateWidget::~SampleGateWidget() {
	closePianoRoll();
}

inline void SampleGateWidget::openPianoRoll() {
	if (!module_ || !module_->templateFrozen_ || editorOverlay_)
		return;
	editorOverlay_ = new SampleGateEditorOverlay(this);
	APP->scene->addChild(editorOverlay_);
}

inline void SampleGateWidget::closePianoRoll() {
	if (editorOverlay_)
		editorOverlay_->close();
}
