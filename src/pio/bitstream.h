/*
 * PION/1 -- PIO bitstream engine.
 *
 * Two PIO state machines move 1-bit data:
 *
 *   SM0 (capture)  samples the comparator/flip-flop output and pushes 32-bit
 *                  words into a DMA ring.
 *   SM1 (playback) pops 32-bit words from a DMA ring and drives them out
 *                  one bit per cycle.
 *
 * Both run at exactly 500 kHz (one bit every 2 us) and are started in the
 * same cycle, so the two paths share one timebase.
 *
 * Timing
 * ------
 * The system clock is 125 MHz, so clkdiv = 250 gives a 500 kHz instruction
 * rate -- exactly one instruction per bit.
 *
 * The capture SM runs TWO instructions per bit with clkdiv = 125 (1 MHz
 * instruction rate):
 *
 *   instruction 0:  side-set 1  -> CLK high   (rising edge latches D)
 *   instruction 1:  side-set 0  -> CLK low, and sample the settled Q
 *
 * The sample happens one instruction (1 us) after the clock edge, which is
 * far longer than a 74HC74's t_co (~40 ns) and than the PIO's 2-stage input
 * synchroniser delay (~24 ns at 125 MHz).  See docs/HARDWARE.md for the
 * full timing budget.
 *
 * The playback SM runs ONE instruction per bit with clkdiv = 250.
 */
#ifndef PION1_BITSTREAM_H
#define PION1_BITSTREAM_H

#include <stdint.h>
#include "pico/types.h"
#include "hardware/pio.h"
#include "hardware/dma.h"
#include "hardware/structs/dma_debug.h"

/* Pin map.  PION1_PIN_PLAYBACK_OUT comes from here; see src/pinout.h. */
#include "pinout.h"
/* Bit rate of the 1-bit stream: exactly 500 kHz. */
#define PION1_FS_HZ 500000u

/* Words per second at the bit rate (32 bits per word). */
#define PION1_WORDS_PER_SEC (PION1_FS_HZ / 32u)

/* Capture ring size: 512 words = 16 kbit = 32 ms of buffer. */
#define PION1_CAPTURE_WORDS 512u
#define PION1_CAPTURE_BITS (PION1_CAPTURE_WORDS * 32u)

/* Playback ring size: 512 words. */
#define PION1_PLAYBACK_WORDS 512u

/*
 * The DMA ring wraps on a 2^n BYTE boundary, so a 512-word (2048 byte) ring
 * needs n = 11.  The ring arrays are aligned to that byte size (see
 * bitstream.c): the wrap is an address mask, not a pointer to the array.
 */
#define PION1_RING_SIZE_BITS 11u
#define PION1_RING_BYTES     (1u << PION1_RING_SIZE_BITS)

/*
 * Circular DMA transfer count.
 *
 * A ring-mode channel wraps its ADDRESS on the ring boundary but still
 * decrements TRANS_COUNT, and disables itself when the count reaches zero.
 * So the count cannot be "one ring": that stops the channel after 512 words
 * (32.8 ms).  It has to be effectively endless; 2^32 words is 76 hours at
 * 15 625 words/s.
 */
#define PION1_DMA_TRANSFER_COUNT 0xFFFFFFFFu

/*
 * Playback prefill: half the ring is filled with the idle word before the
 * DMA starts, and the write cursor starts half a ring ahead.  That gives
 * the audio core a 16 ms cushion, so a late timer wake-up does not make the
 * DMA read a word that has not been written yet.
 */
#define PION1_PLAYBACK_PREFILL (PION1_PLAYBACK_WORDS / 2u)

/* PIO state machine assignment. */
#define PION1_SM_CAPTURE 0u
#define PION1_SM_PLAYBACK 1u
#define PION1_SM_MODCLOCK 2u

/*
 * Default pin assignment: see src/pinout.h.  The capture pins are fixed;
 * the playback output defaults to GP15 (the piezo pin) so the synth is
 * audible without the analog output stage, and falls back to GP2 when
 * configured with -DPION1_PLAYBACK_PIN=2.
 */

/* Clocks. */
#define PION1_CLK_CAPTURE 125.0f  /* 1 MHz instruction rate, 2 instr/bit */
#define PION1_CLK_PLAYBACK 250.0f /* 500 kHz instruction rate, 1 instr/bit */

/* The capture ring and the playback ring live in bitstream.c, next to the
 * code that owns them.  They are placed in RAM rather than flash because
 * the DMA reads and writes them at 500 kHz and the CPU writes them too. */

/* DMA channels. */
#define PION1_DMA_CAPTURE 0u
#define PION1_DMA_PLAYBACK 1u

/* Set up the PIO programs, the state machines and the DMA channels. */
void pion1_bitstream_init(void);

/* Start (or restart) both state machines in the same cycle. */
void pion1_bitstream_start(void);

/* Stop both state machines. */
void pion1_bitstream_stop(void);

/*
 * Point the capture state machine at the playback pin instead of the
 * comparator, and return a snapshot of the capture ring.
 *
 * Both SMs share one 500 kHz timebase and the pad's input path still
 * reflects what the PIO is driving, so this is a bit-exact loopback of the
 * real output stream through the real silicon -- with no jumper, no scope
 * and no analog stage.  It is the only in-firmware proof that the playback
 * pin carries audio rather than a constant level.
 *
 * The capture SM is left back on PION1_PIN_CAPTURE_IN before returning.
 */
int pion1_capture_loopback(uint32_t *dst, uint32_t words);

/* Copy the newest `words` words of the playback ring (what the DSP has just
 * rendered and queued for the DMA).  Returns the number copied. */
uint32_t pion1_playback_ring_sample(uint32_t *dst, uint32_t words);

/*
 * The capture ring's write position, in bits.
 *
 * The DMA runs in circular mode over the whole ring, so the amount of data
 * captured is the difference between the current and the initial read
 * position.  Reading the DMA's current read address gives the position
 * directly.
 */
uint32_t pion1_capture_bits_available(void);

/* Pointer to the capture ring and its length in bits. */
const uint32_t *pion1_capture_ring_ptr(void);
uint32_t pion1_capture_ring_bits(void);

/* Words queued in the playback ring and not yet fetched by the DMA. */
uint32_t pion1_playback_words_pending(void);

/* Same value, named for what it is used for in reporting. */
uint32_t pion1_playback_fill_words(void);

/* Write one word into the playback ring.  Returns false if the ring is full. */
int pion1_playback_push(uint32_t word);

/* Address of the playback ring, and whether it satisfies the DMA's wrap
 * alignment.  Reported by the console banner; the firmware panics at boot
 * if the answer is ever "no". */
uintptr_t pion1_playback_ring_addr(void);
int pion1_playback_ring_aligned(void);

#endif /* PION1_BITSTREAM_H */
