/*
 * PION/1 -- run the audio core's hot path from RAM.
 *
 * Firmware code and const data execute from flash through the XIP cache.
 * A cache miss costs tens of cycles, and the misses on core 1 depend on
 * what core 0 is doing (USB, printf), so the render time of a word would
 * jitter with the console.  The functions and table that run every bit
 * are therefore placed in RAM.
 *
 * `.time_critical.<name>` is the section the Pico SDK's own
 * __not_in_flash_func() uses: its linker script copies it to RAM at boot.
 * Spelling the attribute out here keeps src/dsp/ free of SDK headers.
 * PION1_FIRMWARE is defined by the firmware build only, so on the host
 * (tests, renderers, Studio) both macros leave the declaration untouched.
 */
#ifndef PION1_RAMFUNC_H
#define PION1_RAMFUNC_H

#if defined(PION1_FIRMWARE)
#define PION1_RAMFUNC(name) \
    __attribute__((section(".time_critical." #name))) name
#define PION1_RAMDATA(name) \
    __attribute__((section(".time_critical." #name))) name
#else
#define PION1_RAMFUNC(name) name
#define PION1_RAMDATA(name) name
#endif

#endif /* PION1_RAMFUNC_H */
