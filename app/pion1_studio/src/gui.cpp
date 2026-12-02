// PION/1 Studio -- FLTK editor: model <-> widgets, keyboard, serial link.

#include "gui.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Slider.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/fl_ask.H>
#include <FL/fl_draw.H>

#include <cstdio>
#include <cstdlib>
#include <cstring>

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
        int ww = w() / (kKeys / 2 * kWhite / 2);  // white key width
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
        int ww = w() / (kKeys / 2 * kWhite / 2);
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

struct Widgets {
    Fl_Value_Slider *master, *fm_index, *fdn_wet, *fdn_morph, *fdn_lfo;
    Fl_Choice *fm_ratio, *env;
    Fl_Check_Button *mute, *fdn_fade;
    Fl_Value_Slider *transpose;
};

class Editor : public Fl_Double_Window {
public:
    Editor(int W, int H) : Fl_Double_Window(W, H, "PION/1 Studio") {
        audio_ = nullptr;
        link_ = nullptr;
        kb_ = nullptr;
        pion1_model_defaults(&model_);
        prev_model_ = model_;
        build(W);
        resizable(this);
    }

    void set_audio(Pion1Audio *a) { audio_ = a; }
    void set_link(Pion1Link *l) { link_ = l; }

    Pion1Model *model() { return &model_; }

    /* Computer-key playing: A W S E D F T G Y H U J K = C4..C5. */
    int handle(int ev) override {
        if (ev == FL_KEYDOWN || ev == FL_KEYUP) {
            static const char *map = "awsedftgyhujk";
            int k = Fl::event_key();
            const char *p = (k < 256) ? strchr(map, k) : nullptr;
            if (p) {
                int pitch = kBase + (int)(p - map);
                if (ev == FL_KEYDOWN && !Fl::event_state(FL_SHIFT)) {
                    note_cb(pitch, 1, this);
                    kb_->note(pitch, 1);
                } else if (ev == FL_KEYUP) {
                    note_cb(pitch, 0, this);
                    kb_->note(pitch, 0);
                }
                return 1;
            }
        }
        return Fl_Double_Window::handle(ev);
    }

private:
    void build(int W) {
        int x = 12, y = 12;
        int lw = 120;  // label width
        int sw = 220;  // slider width

        new Fl_Box(x, y, 240, 22, "Voice (FM + envelope)");
        y += 26;

        w_.fm_index = new Fl_Value_Slider(x + lw, y, sw, 20, "FM index");
        w_.fm_index->type(FL_HOR_NICE_SLIDER);
        w_.fm_index->range(0.0, 4.0);
        w_.fm_index->step(1.0 / 256.0);
        w_.fm_index->value(model_.fm_index_q8 / 256.0);
        w_.fm_index->callback(cb_slider, this);
        w_.fm_index->tooltip("Phase deviation in cycles (0 = off)");

        w_.fm_ratio = new Fl_Choice(x + lw + sw + 40, y, 70, 20, "ratio");
        w_.fm_ratio->add("1:1"); w_.fm_ratio->add("2:1");
        w_.fm_ratio->add("3:1"); w_.fm_ratio->add("4:1");
        w_.fm_ratio->value(0);
        w_.fm_ratio->callback(cb_choice, this);
        y += 28;

        w_.env = new Fl_Choice(x + lw, y, 100, 20, "Envelope");
        w_.env->add("slow"); w_.env->add("pluck"); w_.env->add("pad");
        w_.env->value(0);
        w_.env->callback(cb_choice, this);

        w_.transpose = new Fl_Value_Slider(x + lw + 150, y, 150, 20, "Transpose");
        w_.transpose->type(FL_HOR_NICE_SLIDER);
        w_.transpose->range(-12, 48);
        w_.transpose->step(1);
        w_.transpose->value(0);
        w_.transpose->callback(cb_slider, this);
        y += 34;

        new Fl_Box(x, y, 240, 22, "Morphing filter (FDN)");
        y += 26;

        w_.fdn_wet = new Fl_Value_Slider(x + lw, y, sw, 20, "Wet");
        w_.fdn_wet->type(FL_HOR_NICE_SLIDER);
        w_.fdn_wet->range(0.0, 100.0);
        w_.fdn_wet->value(0.0);
        w_.fdn_wet->callback(cb_slider, this);

        w_.fdn_morph = new Fl_Value_Slider(x + lw + sw + 40, y, sw, 20, "Morph");
        w_.fdn_morph->type(FL_HOR_NICE_SLIDER);
        w_.fdn_morph->range(0.0, 100.0);
        w_.fdn_morph->value(0.0);
        w_.fdn_morph->callback(cb_slider, this);
        w_.fdn_morph->tooltip("0 = independent resonators, 100 = diffuse mass");
        y += 28;

        w_.fdn_lfo = new Fl_Value_Slider(x + lw, y, sw, 20, "LFO depth");
        w_.fdn_lfo->type(FL_HOR_NICE_SLIDER);
        w_.fdn_lfo->range(0.0, 100.0);
        w_.fdn_lfo->value(0.0);
        w_.fdn_lfo->callback(cb_slider, this);

        w_.fdn_fade = new Fl_Check_Button(x + lw + sw + 60, y, 200, 20,
                                          "Envelopes fade on note");
        w_.fdn_fade->callback(cb_toggle, this);
        y += 34;

        w_.master = new Fl_Value_Slider(x + lw, y, sw, 20, "Master");
        w_.master->type(FL_HOR_NICE_SLIDER);
        w_.master->range(0.0, 100.0);
        w_.master->value(100.0);
        w_.master->callback(cb_slider, this);

        w_.mute = new Fl_Check_Button(x + lw + sw + 60, y, 120, 20, "Mute");
        w_.mute->callback(cb_toggle, this);
        y += 40;

        kb_ = new Keyboard(x, y, W - 2 * x, 110, note_cb, this);
        y += 118;

        // Row of action buttons.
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
            if (e->link_) e->send_model();
        }, this);
        y += 34;

        status_ = new Fl_Box(x, y, W - 2 * x, 22, "Local preview (no board)");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        y += 26;

        hint_ = new Fl_Box(x, y, W - 2 * x, 22,
            "Click keys, or type A W S E D F T G Y H U J K for C4..C5.");
        hint_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        end();
    }

    // ---- model <-> widgets ---- //

    void pull() {
        model_.fm_index_q8 = (uint32_t)(w_.fm_index->value() * 256.0 + 0.5);
        model_.fm_ratio = (uint32_t)w_.fm_ratio->value() + 1;
        model_.env_preset = (uint32_t)w_.env->value();
        model_.transpose = (int32_t)w_.transpose->value();
        model_.fdn_wet = (uint32_t)(w_.fdn_wet->value() * 65536.0 / 100.0 + 0.5);
        model_.fdn_morph = (uint32_t)(w_.fdn_morph->value() * 65535.0 / 100.0 + 0.5);
        model_.fdn_lfo_depth = (uint32_t)(w_.fdn_lfo->value() * 32768.0 / 100.0 + 0.5);
        model_.master = (uint32_t)(w_.master->value() * 65535.0 / 100.0 + 0.5);
        model_.synth_on = w_.mute->value() ? 0u : 1u;
        model_.fdn_env_fade = w_.fdn_fade->value() ? 1u : 0u;
    }

    void changed() {
        pull();
        if (audio_) {
            pion1_audio_lock(audio_);
            pion1_audio_apply_model(audio_, &model_);
            pion1_audio_unlock(audio_);
        }
        if (link_) send_delta();
    }

    void send_delta() {
        char keys[128];
        size_t n = pion1_keys_for_change(&prev_model_, &model_, keys, sizeof(keys));
        if (n > 0) pion1_link_write(link_, keys, (int)n);
        prev_model_ = model_;
    }

    void send_model() {
        Pion1Model zero = model_;
        // Force a full re-send by diffing against a deliberately different
        // previous model: the diff encoder walks the board to our state.
        pion1_model_defaults(&zero);
        zero.fm_index_q8 = (model_.fm_index_q8 == 90u) ? 0u : 90u;
        zero.fdn_wet = (model_.fdn_wet == 0u) ? 65536u : 0u;
        char keys[128];
        size_t n = pion1_keys_for_change(&zero, &model_, keys, sizeof(keys));
        if (n > 0) pion1_link_write(link_, keys, (int)n);
        prev_model_ = model_;
        status("Model sent to board.");
    }

    void status(const char *s) { status_->copy_label(s); }

    static void cb_slider(Fl_Widget *, void *ud) { ((Editor *)ud)->changed(); }
    static void cb_choice(Fl_Widget *, void *ud) { ((Editor *)ud)->changed(); }
    static void cb_toggle(Fl_Widget *, void *ud) { ((Editor *)ud)->changed(); }

    static void note_cb(int pitch, int on, void *ud) {
        auto *e = (Editor *)ud;
        if (e->audio_) pion1_audio_note(e->audio_, pitch, on);
        if (e->link_) pion1_link_note(e->link_, pitch, on);
    }

    Pion1Model model_{}, prev_model_{};
    Pion1Audio *audio_;
    Pion1Link *link_;
    Keyboard *kb_;
    Widgets w_{};
    Fl_Box *status_ = nullptr;
    Fl_Box *hint_ = nullptr;
};

Fl_Double_Window *pion1_gui_create(Pion1Audio *audio, Pion1Link *link)
{
    auto *e = new Editor(820, 400);
    e->set_audio(audio);
    if (link) e->set_link(link);
    return e;
}
