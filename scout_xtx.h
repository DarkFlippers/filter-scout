#pragma once

// The reader's first frame after a select, taken off the NFC chip's pins in transparent mode,
// and an AUTH in it answered with nT by hand at +0, the earliest slot ISO 14443-A allows: the
// chip's own path answers no sooner than +8, and Iron Logic's OTP 2 looks for +0

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ScoutXtx ScoutXtx;

typedef struct {
    uint8_t bits; /**< 7, 36, or watched frame bits (8*len); 0 if none came or it made no frame. */
    uint8_t data[4]; /**< 7 bits: data[0]. Byte frames: first bytes (up to 4). */
    bool crc_ok; /**< 36 bits: every parity bit and the CRC_A good. */
    bool sent; /**< An AUTH with good parity and CRC_A, answered at +0 with the prepared nT. */
    /** The field went off during the frame wait: the chip in transparent mode misses that. */
    bool field_lost;
    bool lost; /**< A frame came, with the field on, but decoded to none: noise, or a bad take. */
    bool rf_pause; /**< Isolated <5 us RF pause detected on MISO. */
    uint8_t rf_pause_us_x10; /**< Width of the <5 us pause in 0.1 us (e.g. 33 = 3.3 us). */
    uint16_t rf_pause_offset_us; /**< Delay from SAK/ATQA end to pause start, in us. */
    uint32_t frame_end; /**< DWT->CYCCNT when a watched frame ended (scout_xtx_watch_pause). */
} ScoutXtxResult;

/** nt as for scout_xtx_prepare. */
ScoutXtx* scout_xtx_alloc(const uint8_t* nt);

void scout_xtx_free(ScoutXtx* xtx);

/** Encode nt for the next run, unless it already is: ~100 us, too slow right after a select. */
void scout_xtx_prepare(ScoutXtx* xtx, const uint8_t* nt);

/** NFC worker, right after the select: waits up to 4 ms for the frame, under 5 ms in all with
 *  interrupts off. Also watches MISO for any isolated <5 us RF pause before the frame.
 *  The chip never sees the frame, so the caller hands it to whatever needs it.
 *  @return valid until the next run. */
const ScoutXtxResult* scout_xtx_run(ScoutXtx* xtx);

/** NFC worker, right after sending ATQA to a probe REQA: watches MISO in transparent mode for
 *  an isolated <5 us RF pause (returns as soon as one is caught so IDLE catches SELECT), or
 *  captures the following frame (e.g. blind SELECT) if no pause came first.
 *  @return valid until the next run. */
const ScoutXtxResult* scout_xtx_watch_pause(ScoutXtx* xtx, uint32_t atqa_end_cyc);

#ifdef __cplusplus
}
#endif
