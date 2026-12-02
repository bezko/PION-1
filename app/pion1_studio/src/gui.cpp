// PION/1 Studio -- FLTK editor: model <-> widgets, keyboard, serial link.

#include "gui.h"

#include "analog.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Slider.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/fl_ask.H>
#include <FL/fl_draw.H>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

// ------------------------------------------------------------------ //
// Keyboard widget                                                      //
// ------------------------------------------------------------------ //

// One octave from middle C; two octaves shown, C4..B5.
static const int kWhite = 7;
static const int kKeys = 24;           // two octaves
static const int kBase = 60;           // middle C

struct KeyDef { bool black; int dx; };

// Positions inside one octave, in units of white keys.
static const KeyDef kShape[12] = {
    { false, 0 }, { true, 0 }, { false, 1 }, { true, 1 }, { false, 2 },
    { false, 3 }, { true, 3 }, { false, 4 }, { true, 4 }, { false, 5 },
    { true, 5 }, { false, 6 }
};

class Keyboard : public Fl_Widget {
public:
    using NoteFn = void (*)(int pitch, int on, void *ud);
    Keyboard(int X, int Y, int W, int H, NoteFn fn, void *ud)
        : Fl_Widget(X, Y, W, H), fn_(fn), ud_(ud) { down_ = -1; }

    void draw() override {
        int ww = w() / (kKeys / 12 * kWhite);  // white key width: 2 octaves of 7
        for (int oct = 0; oct < 2; oct++) {
            for (int i = 0; i < 12; i++) {
                if (kShape[i].black) continue;
                int x = this->x() + (oct * kWhite + kShape[i].dx) * ww;
                int pitch = kBase + oct * 12 + i;
                fl_color(pitch == down_ ? FL_YELLOW : FL_WHITE);
                fl_rectf(x, y(), ww - 1, h());
                fl_color(FL_BLACK);
                fl_rect(x, y(), ww - 1, h());
            }
        }
        int bw = ww * 2 / 3;
        for (int oct = 0; oct < 2; oct++) {
            for (int i = 0; i < 12; i++) {
                if (!kShape[i].black) continue;
                int x = this->x() + (oct * kWhite + kShape[i].dx + 1) * ww - bw / 2;
                int pitch = kBase + oct * 12 + i;
                fl_color(pitch == down_ ? FL_DARK_YELLOW : FL_BLACK);
                fl_rectf(x, y(), bw, h() * 2 / 3);
            }
        }
    }

    int handle(int ev) override {
        if (ev == FL_PUSH || ev == FL_DRAG) {
            int pitch = pitch_at(Fl::event_x(), Fl::event_y());
            if (pitch != down_) {
                if (down_ >= 0) fn_(down_, 0, ud_);
                down_ = pitch;
                if (down_ >= 0) fn_(down_, 1, ud_);
                redraw();
            }
            return 1;
        }
        if (ev == FL_RELEASE) {
            if (down_ >= 0) fn_(down_, 0, ud_);
            down_ = -1;
            redraw();
            return 1;
        }
        return 0;
    }

    void note(int pitch, int on) {  // for computer-key input
        if (on) { down_ = pitch; } else if (down_ == pitch) { down_ = -1; }
        redraw();
    }

private:
    int pitch_at(int mx, int my) const {
        int ww = w() / (kKeys / 12 * kWhite);
        int bw = ww * 2 / 3;
        for (int oct = 0; oct < 2; oct++) {
            for (int i = 0; i < 12; i++) {
                if (!kShape[i].black) continue;
                int x = this->x() + (oct * kWhite + kShape[i].dx + 1) * ww - bw / 2;
                if (mx >= x && mx < x + bw && my < y() + h() * 2 / 3)
                    return kBase + oct * 12 + i;
            }
        }
        for (int oct = 0; oct < 2; oct++) {
            for (int i = 0; i < 12; i++) {
                if (kShape[i].black) continue;
                int x = this->x() + (oct * kWhite + kShape[i].dx) * ww;
                if (mx >= x && mx < x + ww - 1)
                    return kBase + oct * 12 + i;
            }
        }
        return -1;
    }

    NoteFn fn_;
    void *ud_;
    int down_;
};

// ------------------------------------------------------------------ //
// The editor window                                                    //
// ------------------------------------------------------------------ //

// Display units -> parameter units.  Times are shown in ms and stored in
// output words (64 us), rates in Hz and stored as phase steps per word.
static const double kWordsPerMs = 15.625;
static const double kMaxMs = 2000.0;   // every envelope stage: 0..2 s
static const double kLfoIncPerHz = 4294967296.0 / 15625.0;

// What a widget edits.
enum BindKind { BIND_PARAM, BIND_RATIO, BIND_FLAG, BIND_MASTER, BIND_MUTE };

class Editor;

struct Bind {
    Editor *editor;
    Fl_Widget *w;
    BindKind kind;
    uint32_t id;      // PION1_PARAM_* for BIND_PARAM / BIND_RATIO / BIND_FLAG
    double scale;     // param = round(slider value * scale)
};

class Editor : public Fl_Double_Window {
public:
    Editor(int W, int H) : Fl_Double_Window(W, H, "PION/1 Studio") {
        pion1_model_defaults(&model_);
        sent_ = model_;
        build(W);
        resizable(this);
    }

    void set_audio(Pion1Audio *a) { audio_ = a; }
    void set_link(Pion1Link *l) {
        link_ = l;
        if (l) {
            // The board boots in the firmware's state; bring it to the
            // editor's (wet pinned, tap volumes) before the first edit.
            Pion1Model fw;
            pion1_model_firmware(&fw);
            if (pion1_link_send_changes(l, &fw, &model_) < 0) {
                status("Board write failed.");
                return;
            }
            sent_ = model_;
        }
        status(l ? "Board connected: changes are sent as you edit."
                 : "Local preview (no board)");
    }

    /* Computer-key playing: A W S E D F T G Y H U J K = C4..C5. */
    int handle(int ev) override {
        if (ev == FL_KEYDOWN || ev == FL_KEYUP) {
            static const char *map = "awsedftgyhujk";
            int k = Fl::event_key();
            const char *p = (k > 0 && k < 256) ? strchr(map, k) : nullptr;
            if (p) {
                int idx = (int)(p - map);
                int pitch = kBase + idx;
                // The OS repeats KEYDOWN while a key is held; each repeat
                // would be a fresh note on and restart every envelope, so
                // only the first press counts until the key comes up.
                // Auto-repeat can also arrive as KEYUP + KEYDOWN pairs, so a
                // KEYUP only schedules the release; a KEYDOWN that follows
                // within the delay cancels it, and the note carries on.
                if (ev == FL_KEYDOWN && !Fl::event_state(FL_SHIFT)) {
                    up_pending_[idx] = false;
                    if (!key_held_[idx]) {
                        key_held_[idx] = true;
                        note_cb(pitch, 1, this);
                        kb_->note(pitch, 1);
                    }
                } else if (ev == FL_KEYUP && key_held_[idx]) {
                    up_pending_[idx] = true;
                    Fl::remove_timeout(cb_key_up, this);
                    Fl::add_timeout(kKeyUpDelay, cb_key_up, this);
                }
                return 1;
            }
        }
        if (ev == FL_UNFOCUS || ev == FL_HIDE) {
            // A key released while another window has focus never sends
            // KEYUP here: release it now rather than leave it stuck.
            release_keys();
        }
        return Fl_Double_Window::handle(ev);
    }

private:
    void release_key(int i) {
        up_pending_[i] = false;
        if (key_held_[i]) {
            key_held_[i] = false;
            note_cb(kBase + i, 0, this);
            kb_->note(kBase + i, 0);
        }
    }

    void release_keys() {
        Fl::remove_timeout(cb_key_up, this);
        for (int i = 0; i < kComputerKeys; i++) release_key(i);
    }

    // The deferred KEYUP: release only keys that are really up now.  A
    // key the OS still reports as down was a repeat's KEYUP; keep it.
    static void cb_key_up(void *ud) {
        auto *e = (Editor *)ud;
        static const char *map = "awsedftgyhujk";
        for (int i = 0; i < kComputerKeys; i++) {
            if (!e->up_pending_[i]) continue;
            if (Fl::get_key(map[i])) {
                e->up_pending_[i] = false;
            } else {
                e->release_key(i);
            }
        }
    }

    static const int kComputerKeys = 13;   // "awsedftgyhujk"
    static constexpr double kKeyUpDelay = 0.04;   // > one repeat interval
    bool key_held_[kComputerKeys] = {};
    bool up_pending_[kComputerKeys] = {};

    // ---- layout helpers ---- //

    static const int kCol1 = 150, kCol2 = 590, kSliderW = 290;

    Fl_Box *header(int x, int y, const char *text) {
        auto *b = new Fl_Box(x, y, 600, 20, text);
        b->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        b->labelfont(FL_HELVETICA_BOLD);
        return b;
    }

    Fl_Value_Slider *slider(int x, int y, int w, const char *label,
                            double lo, double hi, double step,
                            BindKind kind, uint32_t id, double scale,
                            const char *tip = nullptr) {
        auto *s = new Fl_Value_Slider(x, y, w, 20, label);
        s->type(FL_HOR_NICE_SLIDER);
        s->align(FL_ALIGN_LEFT);
        s->range(lo, hi);
        s->step(step);
        if (tip) s->tooltip(tip);
        bind(s, kind, id, scale);
        return s;
    }

    Fl_Value_Slider *param_slider(int x, int y, const char *label,
                                  double lo, double hi, double step,
                                  uint32_t id, double scale,
                                  const char *tip = nullptr) {
        return slider(x, y, kSliderW, label, lo, hi, step, BIND_PARAM, id,
                      scale, tip);
    }

    void bind(Fl_Widget *w, BindKind kind, uint32_t id, double scale) {
        Bind *b = new Bind{ this, w, kind, id, scale };
        binds_.push_back(b);
        w->callback(cb_widget, b);
        show_value(b);
    }

    // ---- tabs ---- //

    void build_voice_tab(int X, int Y, int W, int H) {
        auto *g = new Fl_Group(X, Y, W, H, "Voice");
        int y = Y + 12;

        header(X + 10, y, "FM");
        y += 26;
        param_slider(kCol1, y, "FM index", 0.0, 4.0, 0.001,
                     PION1_PARAM_FM_INDEX, 256.0,
                     "Phase deviation in cycles (0 = FM off)");
        auto *ratio = new Fl_Choice(kCol2, y, 80, 20, "Ratio");
        ratio->add("1:1"); ratio->add("2:1"); ratio->add("3:1"); ratio->add("4:1");
        bind(ratio, BIND_RATIO, PION1_PARAM_FM_RATIO, 1.0);
        y += 26;
        param_slider(kCol1, y, "Transpose", -48, 48, 1,
                     PION1_PARAM_TRANSPOSE, 1.0, "Semitones, applied at note start");
        y += 36;

        header(X + 10, y, "Amplitude envelope (ADSR)");
        y += 26;
        param_slider(kCol1, y, "Attack (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_AMP_ATTACK, kWordsPerMs,
                     "Linear rise to full level (0 = instant)");
        param_slider(kCol2, y, "Decay (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_AMP_DECAY, kWordsPerMs,
                     "Fall from full to the sustain level, -60 dB of the way in this time");
        y += 26;
        param_slider(kCol1, y, "Sustain (%)", 0, 100, 0.1,
                     PION1_PARAM_AMP_SUSTAIN, 65536.0 / 100.0,
                     "Level held while the key is down");
        param_slider(kCol2, y, "Release (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_AMP_RELEASE, kWordsPerMs,
                     "Time to fall 60 dB after the key is released");
        y += 36;

        header(X + 10, y, "FM envelope (ADSR, shapes the FM index)");
        y += 26;
        param_slider(kCol1, y, "Attack (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_FM_ATTACK, kWordsPerMs,
                     "The index rises from (1 - amount) to full over this time");
        param_slider(kCol2, y, "Decay (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_FM_DECAY, kWordsPerMs,
                     "Fall from full to the sustain level, -60 dB of the way in this time");
        y += 26;
        param_slider(kCol1, y, "Sustain (%)", 0, 100, 0.1,
                     PION1_PARAM_FM_SUSTAIN, 65536.0 / 100.0,
                     "Envelope level held while the key is down");
        param_slider(kCol2, y, "Release (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_FM_RELEASE, kWordsPerMs,
                     "After key up, the index falls back by `amount`, -60 dB in this time");
        y += 26;
        param_slider(kCol1, y, "Amount (%)", 0, 100, 0.1,
                     PION1_PARAM_FM_ENV_AMOUNT, 65536.0 / 100.0,
                     "How much of the FM index the envelope controls (0 = constant index)");
        y += 36;

        header(X + 10, y, "Output");
        y += 26;
        slider(kCol1, y, kSliderW, "Master (%)", 0, 100, 0.1,
               BIND_MASTER, 0, 65535.0 / 100.0);
        auto *mute = new Fl_Check_Button(kCol2, y, 120, 20, "Mute");
        bind(mute, BIND_MUTE, 0, 1.0);
        g->end();
    }

    void build_filter_tab(int X, int Y, int W, int H) {
        auto *g = new Fl_Group(X, Y, W, H, "Filter");
        int y = Y + 12;

        header(X + 10, y, "Network");
        y += 26;
        param_slider(kCol1, y, "Coef. multiplier (%)", 0, 200, 0.1,
                     PION1_PARAM_FDN_COEF_SCALE, 65536.0 / 100.0,
                     "Multiplies every matrix coefficient (after the A/B morph). "
                     "Above 100 % rows can pass 1.0 and ring forever");
        param_slider(kCol2, y, "Morph (%)", 0, 100, 0.1,
                     PION1_PARAM_FDN_MORPH, 65535.0 / 100.0,
                     "0 = matrix A (independent resonators), 100 = matrix B (diffuse)");
        y += 26;
        param_slider(kCol1, y, "LFO rate (Hz)", 0, 10, 0.01,
                     PION1_PARAM_FDN_LFO_RATE, kLfoIncPerHz);
        param_slider(kCol2, y, "LFO depth (%)", 0, 100, 0.1,
                     PION1_PARAM_FDN_LFO_DEPTH, 32768.0 / 100.0,
                     "How far the LFO swings the morph position");
        y += 26;
        auto *fade = new Fl_Check_Button(kCol1, y, 260, 20,
                                         "Tap gains fade over 1 s per note");
        bind(fade, BIND_FLAG, PION1_PARAM_FDN_TAP_FADE, 1.0);
        y += 36;

        header(X + 10, y, "Morph envelope (ADSR: opens on a note, closes on the last key up)");
        y += 26;
        param_slider(kCol1, y, "Attack (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_MORPH_ATTACK, kWordsPerMs);
        param_slider(kCol2, y, "Decay (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_MORPH_DECAY, kWordsPerMs,
                     "Fall from full to the sustain level, -60 dB of the way in this time");
        y += 26;
        param_slider(kCol1, y, "Sustain (%)", 0, 100, 0.1,
                     PION1_PARAM_MORPH_SUSTAIN, 65536.0 / 100.0,
                     "Envelope level held while a key is down");
        param_slider(kCol2, y, "Release (ms)", 0, kMaxMs, 1,
                     PION1_PARAM_MORPH_RELEASE, kWordsPerMs);
        y += 26;
        param_slider(kCol1, y, "Amount (%)", -100, 100, 0.1,
                     PION1_PARAM_MORPH_ENV_AMOUNT, 65535.0 / 100.0,
                     "Added to the morph position: + towards B, - towards A");
        g->end();
    }

    void build_taps_tab(int X, int Y, int W, int H) {
        auto *g = new Fl_Group(X, Y, W, H, "Taps");
        int y = Y + 12;

        header(X + 10, y, "Delay (words of 64 us; N words rings at 15625/N Hz) and output volume per tap");
        y += 26;
        for (uint32_t i = 0; i < PION1_FDN_LINES; i++) {
            snprintf(tap_label_[i], sizeof(tap_label_[i]), "Line %u delay", (unsigned)i);
            param_slider(kCol1, y, tap_label_[i], 1.0, 32.0, 0.01,
                         PION1_PARAM_FDN_TAP + i, 256.0);
            snprintf(vol_label_[i], sizeof(vol_label_[i]), "Volume (%%)");
            param_slider(kCol2, y, vol_label_[i], -100.0, 100.0, 0.1,
                         PION1_PARAM_FDN_TAP_VOL + i, 65536.0 / 100.0,
                         "This tap's level in the filter output; negative inverts it");
            y += 28;
        }
        y += 8;
        param_slider(kCol1, y, "Key tracking (%)", 0.0, 100.0, 0.1,
                     PION1_PARAM_FDN_TRACK, 65536.0 / 100.0,
                     "Scales every delay per note around C4: at 100 % an octave "
                     "up halves the delays, so the resonances follow the note");
        y += 34;
        auto *n = new Fl_Box(X + 10, y, W - 20, 34,
            "Each voice has its own filter, after its oscillator and before its "
            "amp envelope.  Its output is the sum of the taps at these volumes; "
            "all at 0 (the default) is silent.");
        n->align(FL_ALIGN_LEFT | FL_ALIGN_TOP | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        n->labelsize(11);
        g->end();
    }

    void build_matrix_tab(int X, int Y, int W, int H, int which) {
        auto *g = new Fl_Group(X, Y, W, H, which ? "Matrix B" : "Matrix A");
        const uint32_t base = which ? PION1_PARAM_FDN_MAT_B : PION1_PARAM_FDN_MAT_A;
        const int x0 = X + 70, cw = 92, y0 = Y + 40, rh = 26;

        auto *t = new Fl_Box(X + 10, Y + 8, W - 20, 20,
            which ? "Endpoint B (morph 100 %): row = destination line, column = source line"
                  : "Endpoint A (morph 0 %): row = destination line, column = source line");
        t->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        for (int c = 0; c < 8; c++) {
            snprintf(col_label_[c], sizeof(col_label_[c]), "from %d", c);
            auto *b = new Fl_Box(x0 + c * cw, y0 - 14, cw - 6, 14, col_label_[c]);
            b->labelsize(11);
        }
        for (int r = 0; r < 8; r++) {
            snprintf(row_label_[r], sizeof(row_label_[r]), "to %d", r);
            auto *b = new Fl_Box(X + 10, y0 + r * rh, 55, 20, row_label_[r]);
            b->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
            b->labelsize(11);
            for (int c = 0; c < 8; c++) {
                auto *s = slider(x0 + c * cw, y0 + r * rh, cw - 6, nullptr,
                                 -1.0, 1.0, 0.001, BIND_PARAM,
                                 base + (uint32_t)(r * 8 + c), 65536.0);
                s->textsize(10);
            }
            row_sum_[which][r] = new Fl_Box(x0 + 8 * cw, y0 + r * rh, 80, 20);
            row_sum_[which][r]->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            row_sum_[which][r]->labelsize(11);
        }

        int by = y0 + 8 * rh + 14;
        struct Preset { const char *name; int kind; };
        static const Preset presets[] = {
            { "Diagonal 0.6", 0 }, { "Hadamard 0.7", 1 }, { "Zero", 2 },
            { "Copy other", 3 }, { "Randomize", 4 }, { "Mutate", 5 }
        };
        for (int i = 0; i < 6; i++) {
            auto *b = new Fl_Button(x0 + i * 120, by, 110, 24, presets[i].name);
            b->callback(cb_matrix_preset,
                        (void *)(intptr_t)(which * 16 + presets[i].kind));
            b->user_data((void *)(intptr_t)(which * 16 + presets[i].kind));
        }
        auto *n = new Fl_Box(X + 10, by + 32, W - 20, 34,
            "Sum |row| x the Filter tab's coefficient multiplier is shown per line; "
            "at 1.00 or more (red) that line can ring forever.  Randomize keeps every row at 0.50-0.90; "
            "Mutate nudges each entry by up to 0.10 and keeps rows under 0.95.");
        n->align(FL_ALIGN_LEFT | FL_ALIGN_TOP | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        n->labelsize(11);
        g->end();
    }

    void build(int W) {
        const int x = 10;
        auto *tabs = new Fl_Tabs(x, 10, W - 2 * x, 420);
        build_voice_tab(x, 35, W - 2 * x, 395);
        build_filter_tab(x, 35, W - 2 * x, 395);
        build_taps_tab(x, 35, W - 2 * x, 395);
        build_matrix_tab(x, 35, W - 2 * x, 395, 0);
        build_matrix_tab(x, 35, W - 2 * x, 395, 1);
        tabs->end();

        int y = 440;
        kb_ = new Keyboard(x, y, W - 2 * x, 110, note_cb, this);
        y += 118;

        auto *b = new Fl_Button(x, y, 110, 24, "All notes off");
        b->callback([](Fl_Widget *, void *ud) {
            auto *e = (Editor *)ud;
            if (e->audio_) pion1_audio_all_off(e->audio_);
            if (e->link_) pion1_link_write(e->link_, "\xB0\x78\x00", 3);
        }, this);

        b = new Fl_Button(x + 120, y, 110, 24, "Clear filter");
        b->callback([](Fl_Widget *, void *ud) {
            auto *e = (Editor *)ud;
            if (e->audio_) pion1_audio_clear_filter(e->audio_);
        }, this);

        b = new Fl_Button(x + 240, y, 110, 24, "Send to board");
        b->callback([](Fl_Widget *, void *ud) {
            auto *e = (Editor *)ud;
            if (e->link_) e->send_all();
        }, this);

        auto *outc = new Fl_Choice(x + 600, y, W - 2 * x - 600, 24, "Output");
        for (int p = 0; p < PION1_OUT_COUNT; p++) {
            outc->add(pion1_out_profile_name((pion1_out_profile_t)p));
        }
        outc->value(PION1_OUT_RC);
        outc->tooltip("The circuit after the 500 kHz pin, emulated for the preview");
        outc->callback([](Fl_Widget *w, void *ud) {
            auto *e = (Editor *)ud;
            if (e->audio_) {
                pion1_audio_set_output(e->audio_, ((Fl_Choice *)w)->value());
            }
        }, this);

        b = new Fl_Button(x + 360, y, 130, 24, "Reset to defaults");
        b->callback([](Fl_Widget *, void *ud) {
            auto *e = (Editor *)ud;
            uint32_t master = e->model_.master, on = e->model_.synth_on;
            pion1_model_defaults(&e->model_);
            e->model_.master = master;
            e->model_.synth_on = on;
            e->refresh();
            e->commit();
        }, this);
        y += 32;

        status_ = new Fl_Box(x, y, W - 2 * x, 20, "Local preview (no board)");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        y += 22;
        auto *hint = new Fl_Box(x, y, W - 2 * x, 20,
            "Click keys, or type A W S E D F T G Y H U J K for C4..C5.");
        hint->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        end();
        update_row_sums();
    }

    // ---- model <-> widgets ---- //

    void show_value(Bind *b) {
        switch (b->kind) {
        case BIND_PARAM:
            ((Fl_Valuator *)b->w)->value(model_.param[b->id] / b->scale);
            break;
        case BIND_RATIO:
            ((Fl_Choice *)b->w)->value(model_.param[b->id] - 1);
            break;
        case BIND_FLAG:
            ((Fl_Check_Button *)b->w)->value(model_.param[b->id] ? 1 : 0);
            break;
        case BIND_MASTER:
            ((Fl_Valuator *)b->w)->value(model_.master / b->scale);
            break;
        case BIND_MUTE:
            ((Fl_Check_Button *)b->w)->value(model_.synth_on ? 0 : 1);
            break;
        }
    }

    void pull(Bind *b) {
        switch (b->kind) {
        case BIND_PARAM: {
            double v = ((Fl_Valuator *)b->w)->value() * b->scale;
            model_.param[b->id] = (int32_t)(v < 0 ? v - 0.5 : v + 0.5);
            break;
        }
        case BIND_RATIO:
            model_.param[b->id] = ((Fl_Choice *)b->w)->value() + 1;
            break;
        case BIND_FLAG:
            model_.param[b->id] = ((Fl_Check_Button *)b->w)->value() ? 1 : 0;
            break;
        case BIND_MASTER:
            model_.master = (uint32_t)(((Fl_Valuator *)b->w)->value() * b->scale + 0.5);
            break;
        case BIND_MUTE:
            model_.synth_on = ((Fl_Check_Button *)b->w)->value() ? 0u : 1u;
            break;
        }
    }

    void refresh() {
        for (Bind *b : binds_) show_value(b);
        update_row_sums();
    }

    void commit() {
        if (audio_) {
            pion1_audio_lock(audio_);
            pion1_audio_apply_model(audio_, &model_);
            pion1_audio_unlock(audio_);
        }
        if (link_) {
            if (pion1_link_send_changes(link_, &sent_, &model_) < 0) {
                status("Board write failed.");
            }
        }
        sent_ = model_;
        update_row_sums();
    }

    void send_all() {
        if (pion1_link_send_changes(link_, nullptr, &model_) < 0) {
            status("Board write failed.");
            return;
        }
        sent_ = model_;
        status("Every parameter sent to the board.");
    }

    void update_row_sums() {
        for (int m = 0; m < 2; m++) {
            uint32_t base = m ? PION1_PARAM_FDN_MAT_B : PION1_PARAM_FDN_MAT_A;
            for (int r = 0; r < 8; r++) {
                if (!row_sum_[m][r]) continue;
                // What the network runs: each entry times the multiplier,
                // clamped like the firmware clamps it.
                double scale = model_.param[PION1_PARAM_FDN_COEF_SCALE] / 65536.0;
                double sum = 0.0;
                for (int c = 0; c < 8; c++) {
                    double v = std::abs((double)model_.param[base + r * 8 + c]) / 65536.0 * scale;
                    sum += (v > 1.0) ? 1.0 : v;
                }
                snprintf(row_sum_text_[m][r], sizeof(row_sum_text_[m][r]),
                         "%.2f", sum);
                row_sum_[m][r]->label(row_sum_text_[m][r]);
                row_sum_[m][r]->labelcolor(sum >= 1.0 ? FL_RED : FL_FOREGROUND_COLOR);
                row_sum_[m][r]->redraw_label();
            }
        }
    }

    // A fresh random matrix (kind 4) or a small step from the current one
    // (kind 5).  Rows are rescaled so sum |row| stays below 1: then no line
    // can gain energy round the loop, whatever the signs, and the result
    // is always stable.
    void matrix_random(uint32_t base, bool mutate) {
        std::uniform_real_distribution<double> unit(-1.0, 1.0);
        for (uint32_t r = 0; r < 8; r++) {
            double row[8];
            double sum = 0.0;
            for (uint32_t c = 0; c < 8; c++) {
                double v;
                if (mutate) {
                    v = model_.param[base + r * 8 + c] / 65536.0 + 0.1 * unit(rng_);
                } else {
                    // Mostly small entries with a few strong ones, so the
                    // lines keep some character instead of all blurring.
                    double u = unit(rng_);
                    v = u * u * u;
                }
                row[c] = v;
                sum += std::abs(v);
            }
            double target = sum;
            if (!mutate) {
                target = 0.5 + 0.4 * (unit(rng_) * 0.5 + 0.5);
            } else if (sum > 0.95) {
                target = 0.95;
            }
            double k = (sum > 0.0) ? target / sum : 0.0;
            for (uint32_t c = 0; c < 8; c++) {
                double v = row[c] * k * 65536.0;
                model_.param[base + r * 8 + c] = (int32_t)(v < 0 ? v - 0.5 : v + 0.5);
            }
        }
    }

    void matrix_preset(int which, int kind) {
        uint32_t base = which ? PION1_PARAM_FDN_MAT_B : PION1_PARAM_FDN_MAT_A;
        uint32_t other = which ? PION1_PARAM_FDN_MAT_A : PION1_PARAM_FDN_MAT_B;
        if (kind == 4 || kind == 5) {
            matrix_random(base, kind == 5);
            refresh();
            commit();
            return;
        }
        for (uint32_t r = 0; r < 8; r++) {
            for (uint32_t c = 0; c < 8; c++) {
                int32_t v = 0;
                if (kind == 0) {
                    v = (r == c) ? 39321 : 0;            // 0.6 in 16.16
                } else if (kind == 1) {
                    uint32_t x = r & c;
                    v = ((x ^ (x >> 1) ^ (x >> 2)) & 1u) ? -5734 : 5734;
                } else if (kind == 3) {
                    v = model_.param[other + r * 8 + c];
                }
                model_.param[base + r * 8 + c] = v;
            }
        }
        refresh();
        commit();
    }

    void status(const char *s) { if (status_) status_->copy_label(s); }

    // ---- callbacks ---- //

    static void cb_widget(Fl_Widget *, void *ud) {
        Bind *b = (Bind *)ud;
        b->editor->pull(b);
        b->editor->commit();
    }

    static void cb_matrix_preset(Fl_Widget *w, void *ud) {
        int code = (int)(intptr_t)ud;
        Editor *e = (Editor *)w->window();
        e->matrix_preset(code / 16, code % 16);
    }

    static void note_cb(int pitch, int on, void *ud) {
        auto *e = (Editor *)ud;
        if (e->audio_) pion1_audio_note(e->audio_, pitch, on);
        if (e->link_) pion1_link_note(e->link_, pitch, on);
    }

    Pion1Model model_{};
    Pion1Model sent_{};       // what the board was last sent
    Pion1Audio *audio_ = nullptr;
    Pion1Link *link_ = nullptr;
    Keyboard *kb_ = nullptr;
    Fl_Box *status_ = nullptr;
    std::vector<Bind *> binds_;
    Fl_Box *row_sum_[2][8] = {};
    char row_sum_text_[2][8][16] = {};
    char tap_label_[PION1_FDN_LINES][24] = {};
    char vol_label_[PION1_FDN_LINES][16] = {};
    std::mt19937 rng_{ std::random_device{}() };
    char col_label_[8][16] = {};
    char row_label_[8][16] = {};
};

Fl_Double_Window *pion1_gui_create(Pion1Audio *audio, Pion1Link *link)
{
    auto *e = new Editor(900, 640);
    e->set_audio(audio);
    e->set_link(link);
    return e;
}
