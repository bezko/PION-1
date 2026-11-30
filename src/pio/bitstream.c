/* PION/1 -- PIO bitstream engine (see bitstream.h). */

#include "bitstream.h"

#include <stddef.h>
#include <string.h>

#include "hardware/pio.h"
#include "hardware/dma.h"
#include "hardware/structs/dma_debug.h"
#include "hardware/gpio.h"
#include "pico/platform.h"
#include "pico/stdlib.h"

/* Generated from src/pio/pion1.pio by pico_generate_pio_header(). */
#include "pion1.pio.h"

/*
 * The ring geometry is a compile-time contract: the DMA wrap covers
 * PION1_RING_BYTES, so both rings must be exactly that big, and their
 * alignment attribute must be that size too.
 */
_Static_assert(PION1_RING_BYTES == PION1_PLAYBACK_WORDS * 4u,
               "playback ring size does not match the DMA wrap size");
_Static_assert(PION1_RING_BYTES == PION1_CAPTURE_WORDS * 4u,
               "capture ring size does not match the DMA wrap size");

/*
 * The DMA rings.
 *
 * They live in RAM rather than flash: the DMA reads and writes them at
 * 500 kHz and the CPU writes them as well.
 *
 * ALIGNMENT IS NOT OPTIONAL.  The DMA's ring mode does not wrap at the
 * array that was passed to it; it wraps the *address* at the size boundary,
 * i.e. it masks the low PION1_RING_SIZE_BITS off the address it reads or
 * writes.  A 512-word ring is therefore assumed to start on a 2048-byte
 * boundary.  If the array is not aligned, the hardware silently reads the
 * bytes *before* it instead of the last words of the ring -- on this build
 * that was the 48-word RAM vector table, replayed once per revolution at
 * 512 words / 15.625 kHz = 30.5 Hz.  That was the "constant low pulse".
 *
 * `aligned` plus the boot-time check in pion1_bitstream_init() make the
 * assumption checkable instead of hopeful.
 */
#if defined(__not_in_flash)
__not_in_flash("pion1_buffers")
#endif
__attribute__((aligned(PION1_RING_BYTES)))
static uint32_t pion1_capture_ring[PION1_CAPTURE_WORDS];

#if defined(__not_in_flash)
__not_in_flash("pion1_buffers")
#endif
__attribute__((aligned(PION1_RING_BYTES)))
static uint32_t pion1_playback_ring[PION1_PLAYBACK_WORDS];

static int pion1_off_capture = -1;
static int pion1_off_playback = -1;
static int pion1_off_modclock = -1;

/* The word index the capture DMA is currently reading. */
static volatile uint32_t pion1_capture_read_word = 0;

/*
 * Playback ring bookkeeping.
 *
 * The DMA reads from the ring in circular mode, so the DMA's read address
 * is the next word it will fetch.  The write pointer belongs to the CPU and
 * the fill level is derived from the two, every time: a counter that the
 * CPU increments on push and never decrements reports "full" forever after
 * one ring's worth of audio.
 */
static volatile uint32_t pion1_playback_write_word = 0;

static uint32_t pion1_playback_read_word(void)
{
    uint32_t addr = (uint32_t)(uintptr_t)dma_hw->ch[PION1_DMA_PLAYBACK].read_addr;
    return ((addr - (uint32_t)(uintptr_t)pion1_playback_ring) >> 2) &
           (PION1_PLAYBACK_WORDS - 1u);
}

uint32_t pion1_playback_fill_words(void)
{
    return (pion1_playback_write_word - pion1_playback_read_word()) &
           (PION1_PLAYBACK_WORDS - 1u);
}

void pion1_bitstream_init(void)
{
    /*
     * The ring wrap is an address mask, so a misaligned ring reads foreign
     * memory instead of the audio.  Fail loudly here rather than ship the
     * noise: this is the one bug in the playback path that sounds like a
     * hardware fault but is pure bookkeeping.
     */
    if ((((uintptr_t)pion1_playback_ring) & (PION1_RING_BYTES - 1u)) != 0u ||
        (((uintptr_t)pion1_capture_ring) & (PION1_RING_BYTES - 1u)) != 0u) {
        panic("PION/1: DMA rings must be %u-byte aligned (playback %p, capture %p)",
              (unsigned)PION1_RING_BYTES,
              (void *)pion1_playback_ring, (void *)pion1_capture_ring);
    }

    pio_gpio_init(pio0, PION1_PIN_CAPTURE_IN);
    pio_gpio_init(pio0, PION1_PIN_CAPTURE_CLK);
    pio_gpio_init(pio0, PION1_PIN_PLAYBACK_OUT);

    pion1_off_capture = pio_add_program(pio0, &pion1_capture_program);
    pion1_off_playback = pio_add_program(pio0, &pion1_playback_program);
    pion1_off_modclock = pio_add_program(pio0, &pion1_modclock_program);

    /* ---------------- capture SM ---------------- */
    {
        pio_sm_config c = pion1_capture_program_get_default_config(pion1_off_capture);
        sm_config_set_in_pins(&c, PION1_PIN_CAPTURE_IN);
        sm_config_set_sideset_pins(&c, PION1_PIN_CAPTURE_CLK);
        sm_config_set_sideset(&c, 1, false, false);
        sm_config_set_in_shift(&c, true, true, 32);   /* shift right, autopush 32 */
        sm_config_set_clkdiv(&c, PION1_CLK_CAPTURE);
        pio_sm_init(pio0, PION1_SM_CAPTURE, pion1_off_capture, &c);

        /*
         * Same trap as the playback pin: pio_gpio_init() only selects the
         * PIO function.  The side-set clock on GP1 stays an input unless
         * the direction is set, so the flip-flop would never be clocked.
         * Nothing reads the capture ring today, which is exactly why this
         * would otherwise be found much later, on a scope.
         */
        pio_sm_set_consecutive_pindirs(pio0, PION1_SM_CAPTURE,
                                       PION1_PIN_CAPTURE_CLK, 1, true);
    }

    /* ---------------- playback SM ---------------- */
    {
        pio_sm_config c = pion1_playback_program_get_default_config(pion1_off_playback);
        sm_config_set_out_pins(&c, PION1_PIN_PLAYBACK_OUT, 1);
        sm_config_set_out_shift(&c, true, true, 32);  /* shift right, autopull 32 */
        sm_config_set_clkdiv(&c, PION1_CLK_PLAYBACK);
        pio_sm_init(pio0, PION1_SM_PLAYBACK, pion1_off_playback, &c);

        /*
         * `out pins` only drives the pin if the pin's direction is set to
         * output.  pio_gpio_init() selects the PIO function but leaves the
         * direction alone (it stays an input after reset), so the state
         * machine runs happily and nothing appears on the wire.
         */
        pio_sm_set_consecutive_pindirs(pio0, PION1_SM_PLAYBACK,
                                       PION1_PIN_PLAYBACK_OUT, 1, true);
    }

    /* ---------------- modulator clock SM (optional) ---------------- */
    {
        pio_sm_config c = pion1_modclock_program_get_default_config(pion1_off_modclock);
        sm_config_set_sideset_pins(&c, PION1_PIN_CAPTURE_CLK);
        sm_config_set_sideset(&c, 1, false, false);
        sm_config_set_clkdiv(&c, 125.0f);
        pio_sm_init(pio0, PION1_SM_MODCLOCK, pion1_off_modclock, &c);
    }

    /* ---------------- capture DMA ---------------- */
    {
        dma_channel_config cfg = dma_channel_get_default_config(PION1_DMA_CAPTURE);
        channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
        /*
         * The source is the PIO RX FIFO, which is a register: the read
         * pointer must NOT advance, or the DMA would walk off the FIFO
         * into the other PIO registers.  The destination is the ring, so
         * the write pointer DOES advance.
         */
        channel_config_set_read_increment(&cfg, false);
        channel_config_set_write_increment(&cfg, true);
        channel_config_set_dreq(&cfg, PIO_DREQ_NUM(pio0, PION1_SM_CAPTURE, false));
        /*
         * The ring wraps on the WRITE address: the DMA reads the PIO RX
         * FIFO and writes into the ring, and the write pointer is the one
         * that has to wrap back to the start of the ring.  The read
         * address (the FIFO) must NOT wrap -- it is a register, not a
         * buffer.
         *
         * The ring size is in BYTES: 512 words is 2048 bytes, which
         * needs n = 11, and the buffer has to be aligned to that for the
         * wrap to land on the right boundary.
         */
        channel_config_set_ring(&cfg, true, PION1_RING_SIZE_BITS);
        dma_channel_configure(PION1_DMA_CAPTURE, &cfg,
                              pion1_capture_ring,          /* write */
                              &pio0->rxf[PION1_SM_CAPTURE], /* read from the PIO RX FIFO */
                              PION1_DMA_TRANSFER_COUNT, false);
    }

    /* ---------------- playback DMA ---------------- */
    {
        dma_channel_config cfg = dma_channel_get_default_config(PION1_DMA_PLAYBACK);
        channel_config_set_transfer_data_size(&cfg, DMA_SIZE_32);
        channel_config_set_read_increment(&cfg, true);
        /*
         * The PIO TX FIFO is a register: writing to it must NOT advance
         * the write pointer, otherwise the DMA writes past the FIFO into
         * the neighbouring PIO registers -- including the PIO's
         * instruction memory.
         */
        channel_config_set_write_increment(&cfg, false);
        channel_config_set_dreq(&cfg, PIO_DREQ_NUM(pio0, PION1_SM_PLAYBACK, true));
        /* Circular on the read side so the ring wraps. */
        channel_config_set_ring(&cfg, false, PION1_RING_SIZE_BITS);

        /*
         * Prefill half the ring with the idle word before the DMA is
         * started.  The mixer's idle pattern is 0x55555555: in a 1-bit
         * density stream that reconstructs to zero, whereas all-zero words
         * sit at -1 and turn every envelope change into a DC step.
         */
        pion1_playback_write_word = PION1_PLAYBACK_PREFILL;
        for (uint32_t i = 0; i < PION1_PLAYBACK_WORDS; i++) {
            pion1_playback_ring[i] = 0x55555555u;
        }

        dma_channel_configure(PION1_DMA_PLAYBACK, &cfg,
                              &pio0->txf[PION1_SM_PLAYBACK], /* write to the FIFO */
                              pion1_playback_ring,           /* read from the ring */
                              PION1_DMA_TRANSFER_COUNT, false);
    }
}

void pion1_bitstream_start(void)
{
    /* Both SMs are enabled in the same cycle so they share one timebase. */
    pio_enable_sm_mask_in_sync(pio0,
                               (1u << PION1_SM_CAPTURE) |
                               (1u << PION1_SM_PLAYBACK));

    /* Start the DMA channels. */
    dma_channel_start(PION1_DMA_CAPTURE);
    dma_channel_start(PION1_DMA_PLAYBACK);
}

void pion1_bitstream_stop(void)
{
    dma_channel_abort(PION1_DMA_CAPTURE);
    dma_channel_abort(PION1_DMA_PLAYBACK);
    pio_sm_set_enabled(pio0, PION1_SM_CAPTURE, false);
    pio_sm_set_enabled(pio0, PION1_SM_PLAYBACK, false);
}

const uint32_t *pion1_capture_ring_ptr(void)
{
    return pion1_capture_ring;
}

int pion1_capture_loopback(uint32_t *dst, uint32_t words)
{
    if (dst == NULL || words == 0u || words > PION1_CAPTURE_WORDS) {
        return 0;
    }

    /*
     * Both SMs run from the same 500 kHz timebase: the playback SM changes
     * the pin on its cycle boundary, and the capture SM samples one
     * instruction (1 us) later, i.e. in the middle of the 2 us bit.  That
     * is the same timing the flip-flop front end is designed around, so the
     * snapshot is the stream as the pad really carries it.
     */
    pio_sm_set_in_pins(pio0, PION1_SM_CAPTURE, PION1_PIN_PLAYBACK_OUT);

    /* One ring is 512 words = 32.8 ms, so this rewrites every slot. */
    sleep_ms(40);

    memcpy(dst, (const void *)pion1_capture_ring, (size_t)words * sizeof(uint32_t));

    pio_sm_set_in_pins(pio0, PION1_SM_CAPTURE, PION1_PIN_CAPTURE_IN);
    return 1;
}

uint32_t pion1_playback_ring_sample(uint32_t *dst, uint32_t words)
{
    uint32_t write_word, i;

    if (dst == NULL || words == 0u) {
        return 0u;
    }
    if (words > PION1_PLAYBACK_WORDS) {
        words = PION1_PLAYBACK_WORDS;
    }

    write_word = pion1_playback_write_word;
    for (i = 0; i < words; i++) {
        dst[i] = pion1_playback_ring[(write_word + PION1_PLAYBACK_WORDS - words + i)
                                     & (PION1_PLAYBACK_WORDS - 1u)];
    }
    return words;
}

uint32_t pion1_capture_ring_bits(void)
{
    return PION1_CAPTURE_BITS;
}

uint32_t pion1_capture_bits_available(void)
{
    /*
     * In circular mode with RING_SEL = read, the DMA's read address wraps
     * back to the start of the ring when it reaches the end.  The address
     * that the DMA will read NEXT is therefore the oldest sample that has
     * not yet been consumed by the CPU.
     *
     * The number of words captured since the start is the distance from the
     * current read position back to the start of the ring... but only if we
     * know where the CPU last read up to.  We track that separately: the
     * DSP core records the read position it last consumed.
     */
    uint32_t read_addr = (uint32_t)(uintptr_t)dma_hw->ch[PION1_DMA_CAPTURE].read_addr;
    uint32_t read_word;

    /* The address is within the ring; convert it to a word index. */
    read_word = (read_addr - (uint32_t)(uintptr_t)pion1_capture_ring) >> 2;
    read_word &= (PION1_CAPTURE_WORDS - 1u);

    pion1_capture_read_word = read_word;

    /*
     * Words captured = (read_word - cpu_read_word) mod ring.
     * The CPU-side read position lives in the DSP core; the ring position
     * helper below returns the raw position and the DSP core does the
     * arithmetic.
     */
    return read_word;
}

uint32_t pion1_playback_words_pending(void)
{
    return pion1_playback_fill_words();
}

uintptr_t pion1_playback_ring_addr(void)
{
    return (uintptr_t)pion1_playback_ring;
}

int pion1_playback_ring_aligned(void)
{
    return ((pion1_playback_ring_addr() & (PION1_RING_BYTES - 1u)) == 0u) ? 1 : 0;
}

int pion1_playback_push(uint32_t word)
{
    uint32_t write_word = pion1_playback_write_word;

    /*
     * One slot is kept free so that "full" and "empty" cannot produce the
     * same pointer pair; the DMA can then always be distinguished from a
     * ring that has been lapped.
     */
    if (pion1_playback_fill_words() >= PION1_PLAYBACK_WORDS - 1u) {
        return 0;   /* full */
    }

    pion1_playback_ring[write_word] = word;
    pion1_playback_write_word = (write_word + 1u) & (PION1_PLAYBACK_WORDS - 1u);
    return 1;
}
