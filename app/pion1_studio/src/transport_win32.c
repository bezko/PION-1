/* PION/1 Studio -- Win32 serial link (Windows). */

#include "transport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

struct Pion1Link { HANDLE h; };

Pion1Link *pion1_link_open(const char *port, char *err, size_t errcap)
{
    Pion1Link *l = (Pion1Link *)calloc(1, sizeof(Pion1Link));
    char path[64];
    DCB dcb;

    if (!l) return NULL;
    /* COM10 and above need the \\.\ prefix. */
    snprintf(path, sizeof(path), "\\\\.\\%s", port);
    l->h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                       OPEN_EXISTING, 0, NULL);
    if (l->h == INVALID_HANDLE_VALUE) {
        snprintf(err, errcap, "%s: error %lu", port,
                 (unsigned long)GetLastError());
        free(l);
        return NULL;
    }
    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    if (GetCommState(l->h, &dcb)) {
        dcb.BaudRate = CBR_115200;
        dcb.ByteSize = 8;
        dcb.Parity = NOPARITY;
        dcb.StopBits = ONESTOPBIT;
        dcb.fDtrControl = DTR_CONTROL_ENABLE;
        dcb.fRtsControl = RTS_CONTROL_ENABLE;
        SetCommState(l->h, &dcb);
    }
    return l;
}

void pion1_link_close(Pion1Link *l)
{
    if (!l) return;
    if (l->h != INVALID_HANDLE_VALUE) CloseHandle(l->h);
    free(l);
}

int pion1_link_write(Pion1Link *l, const void *buf, int n)
{
    DWORD written = 0;
    if (!l || l->h == INVALID_HANDLE_VALUE) return -1;
    if (!WriteFile(l->h, buf, (DWORD)n, &written, NULL)) return -1;
    return (int)written;
}

int pion1_link_note(Pion1Link *l, int pitch, int on)
{
    uint8_t msg[3] = { (uint8_t)(on ? 0x90 : 0x80),
                       (uint8_t)(pitch & 0x7F), 127 };
    return pion1_link_write(l, msg, 3);
}
