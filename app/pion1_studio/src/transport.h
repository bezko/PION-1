#ifndef PION1_STUDIO_TRANSPORT_H
#define PION1_STUDIO_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>
#include "model.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Serial link to the board, over the USB CDC console port.
 *
 * Three kinds of traffic share the port, as the firmware expects:
 *
 *  - Notes as raw MIDI (0x90/0x80).
 *  - Synth parameters as PION/1 SysEx, one message per parameter
 *    (F0 7D 01 02 ..., see midi.h), carrying the exact value.  The board
 *    applies it with the same pion1_synth_param_set() the preview uses.
 *  - Master and mute as console keys ('+', '-', 'm'): on the board they
 *    are console-bank settings, not synth parameters.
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

/*
 * Send what changed between `oldm` and `newm`: a SysEx message per
 * changed parameter, console keys for master and mute.  oldm NULL sends
 * every parameter (but not master/mute, which have no absolute key).
 * Returns the number of bytes written, or -1 on a write error.
 */
int        pion1_link_send_changes(Pion1Link *l, const Pion1Model *oldm,
                                   const Pion1Model *newm);

/* The console-key burst for master and mute alone.  Returns its length. */
size_t     pion1_keys_for_change(const Pion1Model *oldm,
                                 const Pion1Model *newm,
                                 char *out, size_t cap);

#ifdef __cplusplus
}
#endif

#endif
