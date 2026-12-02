// PION/1 Studio -- entry point.

#include <FL/Fl.H>
#include <FL/Fl_Double_Window.H>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "audio.h"
#include "gui.h"
#include "transport.h"

static void usage(const char *argv0)
{
    std::fprintf(stderr,
        "usage: %s [--port /dev/ttyACM0] [--no-audio] [--hz 44100]\n"
        "  --port P    also drive the board over its USB CDC console port\n"
        "  --no-audio  no local preview (GUI only)\n"
        "  --hz N      preview sample rate (default 44100)\n",
        argv0);
}

int main(int argc, char **argv)
{
    const char *port = nullptr;
    uint32_t hz = 44100;
    bool want_audio = true;
    Pion1Link *link = nullptr;
    Pion1Audio *audio = nullptr;

    for (int i = 1; i < argc; i++) {
        if (!std::strcmp(argv[i], "--port") && i + 1 < argc) {
            port = argv[++i];
        } else if (!std::strcmp(argv[i], "--hz") && i + 1 < argc) {
            hz = (uint32_t)std::strtoul(argv[++i], nullptr, 0);
        } else if (!std::strcmp(argv[i], "--no-audio")) {
            want_audio = false;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    if (want_audio) {
        /* SDL_MAIN_HANDLED (CMakeLists.txt): our main() is a plain one,
         * entered through FLTK's WinMain on Windows, so tell SDL it need
         * not have run its own entry point first. */
        SDL_SetMainReady();
        if (SDL_Init(SDL_INIT_AUDIO) != 0) {
            std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
            return 1;
        }
        audio = pion1_audio_create(hz);
        if (!audio) {
            std::fprintf(stderr, "SDL_OpenAudioDevice: %s\n", SDL_GetError());
            SDL_Quit();
            return 1;
        }
        pion1_audio_start(audio);
    }

    if (port) {
        char err[128];
        link = pion1_link_open(port, err, sizeof(err));
        if (!link) {
            std::fprintf(stderr, "cannot open board: %s\n", err);
            std::fprintf(stderr, "continuing with local preview only\n");
        }
    }

    Fl_Double_Window *win = pion1_gui_create(audio, link);
    win->show(argc, argv);
    int rc = Fl::run();
    win->hide();

    if (audio) {
        pion1_audio_stop(audio);
        pion1_audio_destroy(audio);
        SDL_Quit();
    }
    if (link) pion1_link_close(link);
    return rc;
}
