#ifndef PION1_STUDIO_TRANSPORT_H
#define PION1_STUDIO_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>
#include "model.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Serial link to the board, over the existing USB CDC console port.
 *
 * There are two encodings, only the first of which the firmware accepts
 * today:
 *
 *  - Console keys: the editor sends the same keys the console already
 *    implements (m, +, -, o, r, e, i, d, j, k, y, x).  Notes go out as
 *    raw MIDI.  This needs zero new firmware.
 *  - MIDI SysEx (scaffold): one packet carrying the full model, for a
 *    future firmware with a SysEx handler.  Nothing sends it yet.
 */

/* Opaque per-OS handle. */
typedef struct Pion1Link Pion1Link;

/* Open a serial port ("/dev/ttyACM0", "COM3", ...).  Returns NULL on
 * failure and fills err (up to errcap) with a human-readable reason. */
Pion1Link *pion1_link_open(const char *port, char *err, size_t errcap);
void       pion1_link_close(Pion1Link *l);

/* Write raw bytes; returns the number written or -1 on error. */
int        pion1_link_write(Pion1Link *l, const void *buf, int n);

/* Note event as raw MIDI (0x90/0x80). */
int        pion1_link_note(Pion1Link *l, int pitch, int on);

/* Compute the console-key burst that takes the board from `oldm` to
 * `newm`.  Returns the number of bytes in out. */
size_t     pion1_keys_for_change(const Pion1Model *oldm,
                                 const Pion1Model *newm,
                                 char *out, size_t cap);

/* Scaffold: the future one-packet SysEx encoding. */
size_t     pion1_sysex_build(const Pion1Model *m, uint8_t *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
