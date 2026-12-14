#include "scout_xtx.h"
#include "scout_iso14443a.h"

#include <furi.h>
#include <furi_hal_nfc.h>
#include <furi_hal_resources.h>
#include <furi_hal_spi.h>
#include <drivers/st25r3916.h>
#include <nfc/protocols/mf_classic/mf_classic.h>

#define SCOUT_XTX_CYCLES_PER_US   (64U)
// Iron Logic's first AUTH of a pass comes 3.3 ms after its select, the others ~0.3 ms
#define SCOUT_XTX_WAIT_CYCLES     (4000U * SCOUT_XTX_CYCLES_PER_US)
// Post-ATQA watch: Iron Logic's blind SELECT arrives ~310-370 us after ATQA (allow 1.2 ms)
#define SCOUT_XTX_WATCH_CYCLES    (1200U * SCOUT_XTX_CYCLES_PER_US)
// Transparent-mode entry produces a brief glitch on MISO: wait for 15 us steady HIGH to clear it
#define SCOUT_XTX_SETTLE_HIGH     (15U * SCOUT_XTX_CYCLES_PER_US)
#define SCOUT_XTX_SETTLE_MAX      (150U * SCOUT_XTX_CYCLES_PER_US)
// Isolated RF pause tracking threshold: 0.5 us .. < 5.0 us
#define SCOUT_XTX_RF_PAUSE_MIN    (32U)
#define SCOUT_XTX_RF_PAUSE_MAX    (5U * SCOUT_XTX_CYCLES_PER_US)
// Up to 9-byte SELECT (81 bits -> <= 83 pauses, 164 half-bits)
#define SCOUT_XTX_PAUSES_MAX      (96U)
#define SCOUT_XTX_PAUSED_BYTES    (24U)
// 64 fc, half a bit, in 64 MHz cycles x100
#define SCOUT_XTX_HALF_BIT_X100   (30206U)
// A reader's pauses all sit on one grid, give or take a few fc: a quarter half-bit off is noise
#define SCOUT_XTX_GRID_SLACK_X100 ((int32_t)SCOUT_XTX_HALF_BIT_X100 / 4)
// Frame over: no pause for 2.5 bits after one ended (a frame's longest gap is 2 bits)
#define SCOUT_XTX_QUIET_CYCLES    (1510U)
// A pause on MISO is ~2 us: longer, and the pin is not showing pauses
#define SCOUT_XTX_STUCK_CYCLES    (20U * SCOUT_XTX_CYCLES_PER_US)
// A 36-bit frame's last pause: the X in bit 36 (half-bit 73) or the EOF's Z (74)
#define SCOUT_XTX_LAST_HALF_BIT   (73U)
// From the end of the first pause, +0 is 1236 fc after an X in bit 36 or 1172 fc after the EOF's
// Z: 36 x 128 + 1300 = 5908 fc either way. MISO shows a pause's end 80 fc late, measured on a PM3
#define SCOUT_XTX_PLUS0_FC        (5828U)
#define SCOUT_XTX_BITS            (37U) // SOF + 4 bytes, each with its parity
#define SCOUT_XTX_EDGES           (SCOUT_XTX_BITS * 8U)

struct ScoutXtx {
    uint8_t nt[4]; // the nonce edges holds
    ScoutXtxResult result;
    uint16_t edges[SCOUT_XTX_EDGES]; // MOSI up, down, ..., cycles from nT's start
};

static inline uint32_t scout_xtx_fc_to_cycles(uint32_t fc) {
    return (fc * 47198U + 5000U) / 10000U;
}

static inline uint32_t scout_xtx_half_bits(uint32_t cycles) {
    return (cycles * 100U + SCOUT_XTX_HALF_BIT_X100 / 2U) / SCOUT_XTX_HALF_BIT_X100;
}

// Inlined, as are the bit readers: decode runs between an AUTH and +0, and FAP calls are long
static inline __attribute__((always_inline)) uint8_t scout_xtx_odd_parity(uint8_t byte) {
    byte ^= byte >> 4;
    byte ^= byte >> 2;
    byte ^= byte >> 1;
    return !(byte & 1U);
}

// Card to reader: Manchester on an fc/16 subcarrier; a 1 is modulated in the first half bit
static void scout_xtx_encode(ScoutXtx* xtx) {
    uint8_t bits[SCOUT_XTX_BITS];
    size_t n = 0;
    bits[n++] = 1; // SOF
    for(size_t i = 0; i < sizeof(xtx->nt); i++) {
        for(size_t b = 0; b < 8U; b++) {
            bits[n++] = (xtx->nt[i] >> b) & 1U;
        }
        bits[n++] = scout_xtx_odd_parity(xtx->nt[i]);
    }
    for(size_t k = 0; k < SCOUT_XTX_BITS; k++) {
        const uint32_t base = k * 128U + (bits[k] ? 0U : 64U);
        for(size_t j = 0; j < 8U; j++) {
            xtx->edges[k * 8U + j] = (uint16_t)scout_xtx_fc_to_cycles(base + j * 8U);
        }
    }
}

// Miller: bit k (from 1, after the SOF) is a 1 when a pause ends half-bit 2k + 1
static inline __attribute__((always_inline)) uint8_t
    scout_xtx_bit(const uint8_t* paused, size_t k) {
    const size_t half_bit = 2U * k + 1U;
    return (paused[half_bit >> 3] >> (half_bit & 7U)) & 1U;
}

// nbits bits from bit first, the lowest first
static inline __attribute__((always_inline)) uint8_t
    scout_xtx_byte(const uint8_t* paused, size_t first, size_t nbits) {
    uint8_t byte = 0;
    for(size_t b = 0; b < nbits; b++) {
        byte |= scout_xtx_bit(paused, first + b) << b;
    }
    return byte;
}

// Every pause where Miller puts it, and no other: X for a 1; for a 0, Z after a 0 (the SOF is
// one), none after a 1. The EOF is a 0
static bool scout_xtx_miller_ok(const uint8_t* paused, size_t bits) {
    uint8_t want[SCOUT_XTX_PAUSED_BYTES] = {1}; // the SOF's Z
    bool prev_one = false;
    for(size_t k = 1; k <= bits + 1U; k++) {
        const bool one = k <= bits && scout_xtx_bit(paused, k);
        if(one || !prev_one) {
            const size_t half_bit = one ? 2U * k + 1U : 2U * k;
            if(half_bit >= SCOUT_XTX_PAUSED_BYTES * 8U) return false;
            want[half_bit / 8U] |= 1U << (half_bit % 8U);
        }
        prev_one = one;
    }
    return memcmp(want, paused, sizeof(want)) == 0;
}

static void scout_xtx_record_pause(
    ScoutXtxResult* res,
    uint32_t fall,
    uint32_t rise,
    uint32_t ref_start) {
    const uint32_t width = rise - fall;
    if(res->rf_pause || width < SCOUT_XTX_RF_PAUSE_MIN || width >= SCOUT_XTX_RF_PAUSE_MAX) return;
    res->rf_pause = true;
    res->rf_pause_us_x10 = (uint8_t)((width * 10U + SCOUT_XTX_CYCLES_PER_US / 2U) /
                                     SCOUT_XTX_CYCLES_PER_US);
    const uint32_t off_us = (fall - ref_start) / SCOUT_XTX_CYCLES_PER_US;
    res->rf_pause_offset_us = (uint16_t)(off_us > UINT16_MAX ? UINT16_MAX : off_us);
}

// Wait for MISO to stay continuously HIGH for min_high cycles (clears transparent-mode entry glitch)
static bool scout_xtx_settle_high(uint32_t min_high, uint32_t timeout) {
    GPIO_TypeDef* port = gpio_spi_r_miso.port;
    const uint32_t pin = gpio_spi_r_miso.pin;
    const uint32_t t0 = DWT->CYCCNT;
    uint32_t high_start = t0;
    bool high = (port->IDR & pin) != 0U;
    while(DWT->CYCCNT - t0 < timeout) {
        if(port->IDR & pin) {
            if(!high) {
                high = true;
                high_start = DWT->CYCCNT;
            } else if(DWT->CYCCNT - high_start >= min_high) {
                return true;
            }
        } else {
            high = false;
        }
    }
    return false;
}

// Pause ends -> bits -> bytes, into res.
// allow_any_bytes: false for scout_xtx_run (7- or 36-bit only), true for watch_pause (also 9B SEL)
// @return the first pause's end, fitted to all of them
static uint32_t scout_xtx_decode(
    ScoutXtxResult* res,
    const uint32_t* rise,
    size_t n,
    bool allow_any_bytes) {
    uint8_t paused[SCOUT_XTX_PAUSED_BYTES] = {0}; // a bit per half-bit
    // Off the half-bit grid from the first pause, in cycles x100
    int32_t residual_sum = 0, residual_min = INT32_MAX, residual_max = INT32_MIN;
    uint32_t last = 0;
    for(size_t i = 0; i < n; i++) {
        const uint32_t since_first = rise[i] - rise[0];
        const uint32_t half_bit = scout_xtx_half_bits(since_first);
        if(half_bit >= SCOUT_XTX_PAUSED_BYTES * 8U) return rise[0];
        paused[half_bit >> 3] |= 1U << (half_bit & 7U);
        const int32_t residual =
            (int32_t)(since_first * 100U) - (int32_t)(half_bit * SCOUT_XTX_HALF_BIT_X100);
        residual_sum += residual;
        if(residual < residual_min) residual_min = residual;
        if(residual > residual_max) residual_max = residual;
        last = half_bit;
    }
    const int32_t mean = residual_sum / (int32_t)n;
    if(residual_max - mean > SCOUT_XTX_GRID_SLACK_X100 ||
       mean - residual_min > SCOUT_XTX_GRID_SLACK_X100) {
        return rise[0];
    }

    // A last pause in a first half is the EOF's Z, not data
    const size_t bits = last / 2U - (last % 2U == 0U);
    if(bits == 36U) {
        bool parity_ok = true;
        for(size_t i = 0; i < 4U; i++) {
            const uint8_t byte = scout_xtx_byte(paused, i * 9U + 1U, 8U);
            parity_ok &= scout_xtx_bit(paused, i * 9U + 9U) == scout_xtx_odd_parity(byte);
            res->data[i] = byte;
        }
        const uint16_t crc = scout_crc_a(res->data, 2);
        res->crc_ok = parity_ok && res->data[2] == (uint8_t)crc &&
                      res->data[3] == (uint8_t)(crc >> 8);
        res->bits = 36U;
    } else if(bits == 7U) {
        // No parity or CRC to catch noise that happens to span 7 bits
        if(!scout_xtx_miller_ok(paused, bits)) return rise[0];
        res->data[0] = scout_xtx_byte(paused, 1U, 7U);
        res->bits = 7U;
    } else if(allow_any_bytes && bits >= 18U && (bits % 9U) == 0U && bits <= 90U) {
        if(!scout_xtx_miller_ok(paused, bits)) return rise[0];
        const size_t bytes = bits / 9U;
        const size_t keep = bytes < sizeof(res->data) ? bytes : sizeof(res->data);
        for(size_t i = 0; i < keep; i++) {
            res->data[i] = scout_xtx_byte(paused, i * 9U + 1U, 8U);
        }
        res->bits = (uint8_t)(bytes * 8U);
    } else {
        return rise[0];
    }
    // Averaged over every pause: the poll loop's own jitter mostly cancels
    return rise[0] + (uint32_t)(mean / 100);
}

// MISO idles high and each reader pause pulls it low.
// Records any isolated <5 us lone pause (n == 1) in res.
// stop_on_pause: true for post-ATQA watch (return immediately once <5 us pause caught).
static size_t scout_xtx_listen(
    uint32_t* rise,
    uint32_t* first_fall,
    uint32_t start,
    uint32_t ref_start,
    uint32_t wait_cycles,
    bool early_36_cut,
    bool stop_on_pause,
    ScoutXtxResult* res,
    bool* broken) {
    GPIO_TypeDef* port = gpio_spi_r_miso.port;
    const uint32_t pin = gpio_spi_r_miso.pin;
    size_t n = 0;
    while(n < 2U) {
        while(port->IDR & pin) {
            if(DWT->CYCCNT - start > wait_cycles) return 0;
        }
        n = 0;
        uint32_t fall0 = 0;
        bool quiet = false;
        while(!quiet) {
            const uint32_t fall = DWT->CYCCNT;
            if(!n) fall0 = fall;
            while(!(port->IDR & pin)) {
                if(DWT->CYCCNT - fall > SCOUT_XTX_STUCK_CYCLES) {
                    *broken = true;
                    return 0;
                }
            }
            const uint32_t end = DWT->CYCCNT;
            if(n == SCOUT_XTX_PAUSES_MAX) {
                *broken = true;
                return 0;
            }
            rise[n++] = end;
            // A 36-bit frame's last pause ends it: waiting for quiet would spend an AUTH's slack
            if(early_36_cut && n > 1U &&
               scout_xtx_half_bits(end - rise[0]) >= SCOUT_XTX_LAST_HALF_BIT) {
                if(first_fall) *first_fall = fall0;
                return n;
            }
            while(!quiet && (port->IDR & pin)) {
                quiet = DWT->CYCCNT - end > SCOUT_XTX_QUIET_CYCLES;
            }
        }
        if(n == 1U) {
            scout_xtx_record_pause(res, fall0, rise[0], ref_start);
            if(stop_on_pause && res->rf_pause) return 0;
        } else if(first_fall) {
            *first_fall = fall0;
        }
    }
    return n;
}

ScoutXtx* scout_xtx_alloc(const uint8_t* nt) {
    furi_check(nt);
    ScoutXtx* xtx = malloc(sizeof(ScoutXtx));
    memset(xtx, 0, sizeof(ScoutXtx));
    memcpy(xtx->nt, nt, sizeof(xtx->nt));
    scout_xtx_encode(xtx);
    return xtx;
}

void scout_xtx_free(ScoutXtx* xtx) {
    furi_check(xtx);
    free(xtx);
}

void scout_xtx_prepare(ScoutXtx* xtx, const uint8_t* nt) {
    furi_check(xtx);
    furi_check(nt);
    if(memcmp(xtx->nt, nt, sizeof(xtx->nt)) == 0) return;
    memcpy(xtx->nt, nt, sizeof(xtx->nt));
    scout_xtx_encode(xtx);
}

const ScoutXtxResult* scout_xtx_run(ScoutXtx* xtx) {
    furi_check(xtx);
    ScoutXtxResult* res = &xtx->result;
    memset(res, 0, sizeof(*res));

    const FuriHalSpiBusHandle* handle = &furi_hal_spi_bus_handle_nfc;
    volatile uint32_t* bsrr = &gpio_spi_r_mosi.port->BSRR;
    const uint32_t mosi_set = gpio_spi_r_mosi.pin;
    const uint32_t mosi_reset = gpio_spi_r_mosi.pin << 16U;

    const uint32_t entry_t = DWT->CYCCNT;
    st25r3916_direct_cmd(handle, ST25R3916_CMD_TRANSPARENT_MODE);
    furi_hal_spi_bus_handle_deinit(handle);
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();

    uint32_t rise[SCOUT_XTX_PAUSES_MAX];
    uint32_t fall0 = 0;
    bool broken = false;
    size_t n = 0;
    if(scout_xtx_settle_high(SCOUT_XTX_SETTLE_HIGH, SCOUT_XTX_SETTLE_MAX)) {
        n = scout_xtx_listen(
            rise, &fall0, DWT->CYCCNT, entry_t, SCOUT_XTX_WAIT_CYCLES, true, false, res, &broken);
    }
    do {
        if(!n) break;
        uint32_t sof_end = scout_xtx_decode(res, rise, n, false);
        if(!res->bits && n >= 5U) {
            // Check if a <5 us lone pause preceded the frame by < 23.6 us
            sof_end = scout_xtx_decode(res, &rise[1], n - 1U, false);
            if(res->bits) scout_xtx_record_pause(res, fall0, rise[0], entry_t);
        }
        broken = !res->bits;
        if(res->bits != 36U || !res->crc_ok ||
           (res->data[0] != MF_CLASSIC_CMD_AUTH_KEY_A &&
            res->data[0] != MF_CLASSIC_CMD_AUTH_KEY_B)) {
            break;
        }
        const uint32_t target = sof_end + scout_xtx_fc_to_cycles(SCOUT_XTX_PLUS0_FC);
        // Too late for +0: silence, as from a card that missed the AUTH
        if((int32_t)(target - DWT->CYCCNT) < 0) break;
        for(size_t i = 0; i < SCOUT_XTX_EDGES; i += 2U) {
            uint32_t t = target + xtx->edges[i];
            while((int32_t)(DWT->CYCCNT - t) < 0) {
            }
            *bsrr = mosi_set;
            t = target + xtx->edges[i + 1U];
            while((int32_t)(DWT->CYCCNT - t) < 0) {
            }
            *bsrr = mosi_reset;
        }
        res->sent = true;
    } while(false);

    *bsrr = mosi_reset;
    __set_PRIMASK(primask);
    furi_hal_spi_bus_handle_init(handle);
    st25r3916_direct_cmd(handle, ST25R3916_CMD_UNMASK_RECEIVE_DATA);
    res->field_lost = !furi_hal_nfc_field_is_present();
    res->lost = broken && !res->field_lost;
    return res;
}

const ScoutXtxResult* scout_xtx_watch_pause(ScoutXtx* xtx, uint32_t atqa_end_cyc) {
    furi_check(xtx);
    ScoutXtxResult* res = &xtx->result;
    memset(res, 0, sizeof(*res));

    const FuriHalSpiBusHandle* handle = &furi_hal_spi_bus_handle_nfc;
    volatile uint32_t* bsrr = &gpio_spi_r_mosi.port->BSRR;
    const uint32_t mosi_reset = gpio_spi_r_mosi.pin << 16U;

    st25r3916_direct_cmd(handle, ST25R3916_CMD_TRANSPARENT_MODE);
    furi_hal_spi_bus_handle_deinit(handle);
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();

    uint32_t rise[SCOUT_XTX_PAUSES_MAX];
    uint32_t fall0 = 0;
    bool broken = false;
    size_t n = 0;
    if(scout_xtx_settle_high(SCOUT_XTX_SETTLE_HIGH, SCOUT_XTX_SETTLE_MAX)) {
        n = scout_xtx_listen(
            rise,
            &fall0,
            DWT->CYCCNT,
            atqa_end_cyc,
            SCOUT_XTX_WATCH_CYCLES,
            false,
            true,
            res,
            &broken);
    }
    if(n) {
        scout_xtx_decode(res, rise, n, true);
        if(!res->bits && n >= 5U) {
            scout_xtx_decode(res, &rise[1], n - 1U, true);
            if(res->bits) scout_xtx_record_pause(res, fall0, rise[0], atqa_end_cyc);
        }
        if(res->bits) res->frame_end = rise[n - 1U];
    }

    *bsrr = mosi_reset;
    __set_PRIMASK(primask);
    furi_hal_spi_bus_handle_init(handle);
    st25r3916_direct_cmd(handle, ST25R3916_CMD_UNMASK_RECEIVE_DATA);
    res->field_lost = !furi_hal_nfc_field_is_present();
    return res;
}
