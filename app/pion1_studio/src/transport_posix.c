/* PION/1 Studio -- POSIX serial link (Linux, macOS). */

#include "transport.h"

#include <errno.h>
#include <stdlib.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

struct Pion1Link { int fd; };

Pion1Link *pion1_link_open(const char *port, char *err, size_t errcap)
{
    Pion1Link *l = (Pion1Link *)calloc(1, sizeof(Pion1Link));
    struct termios t;

    if (!l) return NULL;
    l->fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (l->fd < 0) {
        snprintf(err, errcap, "%s: %s", port, strerror(errno));
        free(l);
        return NULL;
    }
    if (tcgetattr(l->fd, &t) == 0) {
        cfmakeraw(&t);
        cfsetspeed(&t, B115200);
        /* DTR up: the firmware treats it as "a host is attached". */
        tcsetattr(l->fd, TCSANOW, &t);
    }
    return l;
}

void pion1_link_close(Pion1Link *l)
{
    if (!l) return;
    if (l->fd >= 0) close(l->fd);
    free(l);
}

int pion1_link_write(Pion1Link *l, const void *buf, int n)
{
    if (!l || l->fd < 0) return -1;
    return (int)write(l->fd, buf, (size_t)n);
}

int pion1_link_note(Pion1Link *l, int pitch, int on)
{
    uint8_t msg[3] = { (uint8_t)(on ? 0x90 : 0x80),
                       (uint8_t)(pitch & 0x7F), 127 };
    return pion1_link_write(l, msg, 3);
}
