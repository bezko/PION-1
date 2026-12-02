#ifndef PION1_STUDIO_GUI_H
#define PION1_STUDIO_GUI_H

#include <FL/Fl_Double_Window.H>

#include "audio.h"
#include "transport.h"

/* Build the editor window (does not show it). */
Fl_Double_Window *pion1_gui_create(Pion1Audio *audio, Pion1Link *link);

#endif
