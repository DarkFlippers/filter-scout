#include "scout_tester.h"
#include "scout_poller.h"

#include <furi.h>
#include <furi_hal.h>
#include <nfc/helpers/iso14443_crc.h>
#include <nfc/protocols/mf_classic/mf_classic.h>

#define TAG "ScoutTester"

#define SCOUT_TESTER_CASCADE_MAX  (3U)
#define SCOUT_TESTER_CASCADE_TAG  (0x88U)
#define SCOUT_TESTER_SAK_CASCADE  (0x04U)
#define SCOUT_TESTER_SELECT_TRIES (2U) // a slow emulator may need a second field cycle
#define SCOUT_TESTER_READER_REQAS (2U) // the reader polls again when the ATQA is missing
#define SCOUT_TESTER_PAUSE_REQAS  (3U)
#define SCOUT_TESTER_OFF_MS       (50U)
#define SCOUT_TESTER_SWEEP_OFF_MS (10U)
#define SCOUT_TESTER_WAIT_MS      (200U)
#define SCOUT_TESTER_FAILS_MAX    (3U)
// A step goes by the majority: a reply near the mask's edge comes whole only some of the time
#define SCOUT_TESTER_SWEEP_VOTES  (3U)
// Runs a step may take: one that finds no tag to time is tried again
#define SCOUT_TESTER_SWEEP_TRIES  (8U)
// Steps in a row with the reply cut: the sweep is past it for good, not on a stray miss
#define SCOUT_TESTER_SWEEP_MISSES (2U)
// 5 ms, as the PM3 script this port comes from waits: 50(7), 40(7), the SELECTs after the pause
#define SCOUT_TESTER_FWT_LONG_FC  (5U * FURI_HAL_NFC_CARRIER_HZ / 1000U)

// 3 + 3 + 4 bytes: every cascade level but the last gives up a byte to the cascade tag
_Static_assert(
    SCOUT_TESTER_CASCADE_MAX * 3 + 1 <= SCOUT_TAG_UID_MAX,
    "uid[] too small for a triple UID");

typedef enum {
    ScoutTesterHeard,
    ScoutTesterCut, /**< The tag was there, but the masked reply didn't come whole. */
    ScoutTesterLost, /**< No tag to time, or NFC failed: the run doesn't count. */
} ScoutTesterTimed;

struct ScoutTester {
    FuriThread* thread;
    FuriMutex* mutex;
    BitBuffer* tx;
    BitBuffer* rx;
    ScoutTagTest* test;
    uint32_t pause_cycles;
    volatile bool stop;
    ScoutTesterState state;
    uint32_t tested;
};

static void scout_tester_set(ScoutTester* tester, ScoutTesterState state, uint32_t tested) {
    furi_mutex_acquire(tester->mutex, FuriWaitForever);
    tester->state = state;
    tester->tested = tested;
    furi_mutex_release(tester->mutex);
}

static void scout_tester_keep(ScoutTagFrame* frame, ScoutTagReply reply, const BitBuffer* rx) {
    frame->reply = reply;
    frame->bits = MIN(bit_buffer_get_size(rx), 255U);
    memset(frame->data, 0, sizeof(frame->data));
    // memcpy: bit_buffer_write_bytes() furi_checks that the whole reply fits
    const size_t bytes = MIN(bit_buffer_get_size_bytes(rx), sizeof(frame->data));
    memcpy(frame->data, bit_buffer_get_data(rx), bytes);
}

static bool scout_tester_reqa(ScoutTester* tester) {
    return scout_poller_reqa(tester->rx) == ScoutTagReplyData &&
           bit_buffer_get_size(tester->rx) == 16;
}

static ScoutTagReply
    scout_tester_select_cln(ScoutTester* tester, uint8_t sel, const uint8_t* cln, uint32_t fwt) {
    bit_buffer_reset(tester->tx);
    bit_buffer_append_byte(tester->tx, sel);
    bit_buffer_append_byte(tester->tx, 0x70);
    bit_buffer_append_bytes(tester->tx, cln, 5);
    iso14443_crc_append(Iso14443CrcTypeA, tester->tx);
    return scout_poller_trx(tester->tx, tester->rx, fwt);
}

// REQA, then anticollision + SELECT per cascade level. A mask, in steps, goes on the last SELECT;
// cut, if given, says the select failed there: the tag had just answered the anticollision
static bool scout_tester_select(ScoutTester* tester, ScoutTagCard* card, uint8_t mask, bool* cut) {
    memset(card, 0, sizeof(ScoutTagCard));
    const size_t mask_level =
        tester->test->card.uid_len > 4 ? (tester->test->card.uid_len - 4U) / 3U : 0;
    if(!scout_tester_reqa(tester)) return false;

    for(size_t level = 0; level < SCOUT_TESTER_CASCADE_MAX; level++) {
        const uint8_t sel = 0x93 + 2 * level;
        uint8_t cln[5];

        bit_buffer_reset(tester->tx);
        bit_buffer_append_byte(tester->tx, sel);
        bit_buffer_append_byte(tester->tx, 0x20);
        if(scout_poller_trx(tester->tx, tester->rx, SCOUT_POLLER_FWT_FC) != ScoutTagReplyData) {
            return false;
        }
        if(bit_buffer_get_size(tester->rx) != 40) return false;
        bit_buffer_write_bytes(tester->rx, cln, sizeof(cln));
        if((cln[0] ^ cln[1] ^ cln[2] ^ cln[3]) != cln[4]) return false;
        // Before the SELECT: a sweep that cuts the SAK still knows which tag it timed
        if(level == 0) memcpy(card->cl1, cln, sizeof(cln));

        // By the known UID's size: a single-size UID may start with 88 too
        const bool masked = mask && level == mask_level;
        if(masked) scout_poller_mask(mask);
        const ScoutTagReply reply = scout_tester_select_cln(tester, sel, cln, SCOUT_POLLER_FWT_FC);
        // REQA left no_crc_rx set, so the SAK arrives with its CRC
        if(reply != ScoutTagReplyData || bit_buffer_get_size(tester->rx) != 24 ||
           !iso14443_crc_check(Iso14443CrcTypeA, tester->rx)) {
            if(cut) {
                *cut = masked && (reply == ScoutTagReplyData || reply == ScoutTagReplyError);
            }
            return false;
        }

        const bool cascade = bit_buffer_get_byte(tester->rx, 0) & SCOUT_TESTER_SAK_CASCADE;
        if(cascade && cln[0] != SCOUT_TESTER_CASCADE_TAG) return false; // not ISO 14443-3
        const size_t skip = cascade ? 1 : 0;
        memcpy(&card->uid[card->uid_len], &cln[skip], 4 - skip);
        card->uid_len += 4 - skip;
        if(!cascade) return true;
    }
    return false;
}

// The tag found at the start, not another one moved in
static bool scout_tester_reselect(ScoutTester* tester) {
    ScoutTagCard now;
    return scout_tester_select(tester, &now, 0, NULL) &&
           !memcmp(now.cl1, tester->test->card.cl1, sizeof(now.cl1));
}

static void scout_tester_short_frame(ScoutTester* tester, uint8_t cmd, ScoutTagFrame* frame) {
    bit_buffer_set_size(tester->tx, 7);
    bit_buffer_set_byte(tester->tx, 0, cmd);
    scout_tester_keep(
        frame, scout_poller_trx(tester->tx, tester->rx, SCOUT_TESTER_FWT_LONG_FC), tester->rx);
}

// EMU and Gen1: select, then the one 7-bit frame, so each filter is scored on its own
static void scout_tester_short(ScoutTester* tester, uint8_t cmd, ScoutTagShortRun* run) {
    for(size_t i = 0; i < SCOUT_TESTER_SELECT_TRIES; i++) {
        memset(run, 0, sizeof(ScoutTagShortRun));
        if(scout_poller_field_on()) {
            run->selected = scout_tester_reselect(tester);
            if(run->selected) scout_tester_short_frame(tester, cmd, &run->reply);
            scout_poller_field_off(SCOUT_TESTER_OFF_MS);
        }
        run->hal_fail = scout_poller_failed();
        if(run->selected) break;
    }
}

// REQA until an ATQA, the lone pause, then SELECT CL1 with no anticollision
static void scout_tester_probe(ScoutTester* tester, size_t reqas, ScoutTagPauseRun* run) {
    for(size_t sent = 0; sent < reqas && !run->atqa; sent++) {
        run->atqa = scout_tester_reqa(tester);
    }
    scout_poller_pause(tester->pause_cycles);
    scout_tester_keep(
        &run->sak,
        scout_tester_select_cln(tester, 0x93, tester->test->card.cl1, SCOUT_TESTER_FWT_LONG_FC),
        tester->rx);
}

// The reader's flow: select, 50(7), 40(7), the probe, then its next poll
static void scout_tester_otp1(ScoutTester* tester, ScoutTagPauseRun* run) {
    for(size_t i = 0; i < SCOUT_TESTER_SELECT_TRIES; i++) {
        memset(run, 0, sizeof(ScoutTagPauseRun));
        if(scout_poller_field_on()) {
            run->selected = scout_tester_reselect(tester);
            if(run->selected) {
                ScoutTagFrame ignored;
                scout_tester_short_frame(tester, 0x50, &ignored);
                scout_tester_short_frame(tester, 0x40, &ignored);
                scout_tester_probe(tester, SCOUT_TESTER_READER_REQAS, run);
                run->recover_atqa = scout_tester_reqa(tester);
                scout_tester_keep(
                    &run->recover_sak,
                    scout_tester_select_cln(
                        tester, 0x93, tester->test->card.cl1, SCOUT_TESTER_FWT_LONG_FC),
                    tester->rx);
            }
            scout_poller_field_off(SCOUT_TESTER_OFF_MS);
        }
        run->hal_fail = scout_poller_failed();
        if(run->selected) break;
    }
}

// A fresh field and the probe alone: does the tag see the pause by itself?
static void scout_tester_pause_only(ScoutTester* tester, ScoutTagPauseRun* run) {
    memset(run, 0, sizeof(ScoutTagPauseRun));
    if(scout_poller_field_on()) {
        scout_tester_probe(tester, SCOUT_TESTER_PAUSE_REQAS, run);
        scout_poller_field_off(SCOUT_TESTER_OFF_MS);
    }
    run->hal_fail = scout_poller_failed();
}

// One field with the mask on the SAK, or on the nT that answers AUTH. A tag gone or swapped is
// Lost, not Cut: it would read as an early reply
static ScoutTesterTimed
    scout_tester_masked(ScoutTester* tester, bool sak, uint8_t steps, bool* hal_fail) {
    if(!scout_poller_field_on()) {
        *hal_fail = true;
        return ScoutTesterLost;
    }
    scout_poller_mask(0);
    ScoutTagCard now;
    ScoutTesterTimed timed = ScoutTesterLost;
    if(sak) {
        bool cut = false;
        if(scout_tester_select(tester, &now, steps, &cut)) {
            timed = ScoutTesterHeard;
        } else if(cut) {
            timed = ScoutTesterCut;
        }
    } else if(scout_tester_select(tester, &now, 0, NULL)) {
        if(steps) scout_poller_mask(steps);
        bit_buffer_reset(tester->tx);
        bit_buffer_append_byte(tester->tx, MF_CLASSIC_CMD_AUTH_KEY_A);
        bit_buffer_append_byte(tester->tx, 0x00);
        iso14443_crc_append(Iso14443CrcTypeA, tester->tx);
        const ScoutTagReply reply =
            scout_poller_trx(tester->tx, tester->rx, SCOUT_TESTER_FWT_LONG_FC);
        // Silence is a missed run: even the widest mask leaves most of the nT to hear
        if(reply == ScoutTagReplyData && bit_buffer_get_size(tester->rx) == 32) {
            timed = ScoutTesterHeard;
        } else if(reply == ScoutTagReplyData || reply == ScoutTagReplyError) {
            timed = ScoutTesterCut;
        }
    }
    if(timed != ScoutTesterLost && memcmp(now.cl1, tester->test->card.cl1, sizeof(now.cl1))) {
        timed = ScoutTesterLost;
    }
    scout_poller_field_off(SCOUT_TESTER_SWEEP_OFF_MS);
    if(scout_poller_failed()) {
        *hal_fail = true;
        timed = ScoutTesterLost;
    }
    return timed;
}

// Heard or cut in SCOUT_TESTER_SWEEP_VOTES runs; Lost if the tag kept missing
static ScoutTesterTimed
    scout_tester_step(ScoutTester* tester, bool sak, uint8_t steps, bool* hal_fail) {
    size_t heard = 0;
    size_t cuts = 0;
    for(size_t i = 0; i < SCOUT_TESTER_SWEEP_TRIES && heard < SCOUT_TESTER_SWEEP_VOTES &&
                      cuts < SCOUT_TESTER_SWEEP_VOTES && !tester->stop;
        i++) {
        const ScoutTesterTimed timed = scout_tester_masked(tester, sak, steps, hal_fail);
        if(timed == ScoutTesterHeard) heard++;
        if(timed == ScoutTesterCut) cuts++;
    }
    if(heard == SCOUT_TESTER_SWEEP_VOTES) return ScoutTesterHeard;
    return cuts == SCOUT_TESTER_SWEEP_VOTES ? ScoutTesterCut : ScoutTesterLost;
}

// Widen the mask a step at a time: the last step that still hears the reply dates it
static void scout_tester_sweep(ScoutTester* tester, bool sak, ScoutTagSweep* sweep) {
    memset(sweep, 0, sizeof(ScoutTagSweep));
    sweep->last = SCOUT_TAG_MASK_FIRST - 1U;
    bool hal_fail = false;
    const ScoutTesterTimed control = scout_tester_step(tester, sak, 0, &hal_fail);
    sweep->answered = control == ScoutTesterHeard;
    sweep->lost = control == ScoutTesterLost;

    size_t misses = 0;
    for(uint32_t step = SCOUT_TAG_MASK_FIRST;
        sweep->answered && !sweep->lost && step <= SCOUT_TAG_MASK_LAST &&
        misses < SCOUT_TESTER_SWEEP_MISSES && !tester->stop;
        step++) {
        const ScoutTesterTimed timed = scout_tester_step(tester, sak, step, &hal_fail);
        sweep->lost = timed == ScoutTesterLost;
        if(timed == ScoutTesterHeard) sweep->last = step;
        misses = timed == ScoutTesterHeard ? 0 : misses + 1;
    }
    sweep->hal_fail = hal_fail;
}

// The sweep dates the usual nT; this catches one that only sometimes comes before slot +1
static void scout_tester_probe_early(ScoutTester* tester, ScoutTagSweep* nt) {
    if(!nt->answered || nt->lost || nt->last < SCOUT_TAG_PLUS1_STEP) return;
    bool hal_fail = false;
    size_t tries = 0;
    while(nt->probed < SCOUT_TAG_PROBE_RUNS && !nt->early && !tester->stop &&
          tries++ < SCOUT_TAG_PROBE_RUNS * 2) {
        const ScoutTesterTimed timed =
            scout_tester_masked(tester, false, SCOUT_TAG_PLUS1_STEP, &hal_fail);
        if(timed == ScoutTesterLost) continue;
        nt->probed++;
        nt->early = timed == ScoutTesterCut;
    }
    nt->hal_fail |= hal_fail;
}

static void scout_tester_log(const ScoutTagTest* test) {
    const ScoutTagScore emu = scout_tag_score(test, ScoutFilterIlEmu);
    const ScoutTagScore gen1 = scout_tag_score(test, ScoutFilterIlGen1);
    const ScoutTagScore otp1 = scout_tag_score(test, ScoutFilterIlOtp1);
    const ScoutTagScore pause = scout_tag_sees_pause(test);
    FURI_LOG_I(
        TAG,
        "EMU %u/%u, Gen1 %u/%u, OTP1 %u/%u, sees pause %u/%u, nT last step %u (%s), early %u "
        "in %u, SAK %u (%s)",
        emu.k,
        emu.n,
        gen1.k,
        gen1.n,
        otp1.k,
        otp1.n,
        pause.k,
        pause.n,
        test->nt.last,
        test->nt.hal_fail  ? "NFC failed" :
        test->nt.lost      ? "lost" :
        !test->nt.answered ? "no nT" :
                             "ok",
        test->nt.early,
        test->nt.probed,
        test->sak.last,
        test->sak.answered ? "ok" : "no SAK");
}

// Filters in the reader's order, each marked tested once its runs are in
static void scout_tester_run(ScoutTester* tester) {
    ScoutTagTest* test = tester->test;
    uint32_t tested = 0;
    scout_tester_set(tester, ScoutTesterTesting, tested);

    for(size_t i = 0; i < SCOUT_TAG_RUNS && !tester->stop; i++) {
        scout_tester_short(tester, 0x50, &test->emu[i]);
    }
    tested |= SCOUT_FILTER_BIT(ScoutFilterIlEmu);
    scout_tester_set(tester, ScoutTesterTesting, tested);

    for(size_t i = 0; i < SCOUT_TAG_RUNS && !tester->stop; i++) {
        scout_tester_short(tester, 0x40, &test->gen1[i]);
    }
    tested |= SCOUT_FILTER_BIT(ScoutFilterIlGen1);
    scout_tester_set(tester, ScoutTesterTesting, tested);

    for(size_t i = 0; i < SCOUT_TAG_RUNS && !tester->stop; i++) {
        scout_tester_otp1(tester, &test->otp1[i]);
        scout_tester_pause_only(tester, &test->pause[i]);
    }
    tested |= SCOUT_FILTER_BIT(ScoutFilterIlOtp1);
    scout_tester_set(tester, ScoutTesterTesting, tested);

    scout_tester_sweep(tester, false, &test->nt);
    scout_tester_probe_early(tester, &test->nt);
    // Detail shows the SAK's slot only next to a valid nT
    if(test->nt.answered && !test->nt.lost && !test->nt.hal_fail) {
        scout_tester_sweep(tester, true, &test->sak);
    }
    tested |= SCOUT_FILTER_BIT(ScoutFilterIlOtp2);
    if(tester->stop) return;

    scout_tester_log(test);
    scout_tester_set(tester, ScoutTesterDone, tested);
}

static int32_t scout_tester_worker(void* context) {
    ScoutTester* tester = context;
    if(!scout_poller_acquire()) {
        scout_tester_set(tester, ScoutTesterBusy, 0);
        return 0;
    }

    bool found = false;
    bool field = true;
    size_t fails = 0;
    while(!found && !tester->stop) {
        field = scout_poller_field_on();
        if(!field) break;
        found = scout_tester_select(tester, &tester->test->card, 0, NULL);
        fails = scout_poller_failed() ? fails + 1 : 0;
        scout_poller_field_off(SCOUT_TESTER_OFF_MS);
        // A stuck chip would otherwise look like no tag forever
        if(fails >= SCOUT_TESTER_FAILS_MAX) {
            field = false;
            break;
        }
        if(!found) furi_delay_ms(SCOUT_TESTER_WAIT_MS);
    }
    if(found) {
        scout_tester_run(tester);
    } else if(!field) {
        scout_tester_set(tester, ScoutTesterError, 0);
    }

    scout_poller_release();
    return 0;
}

ScoutTester* scout_tester_alloc(void) {
    ScoutTester* tester = malloc(sizeof(ScoutTester));
    memset(tester, 0, sizeof(ScoutTester));
    tester->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    tester->tx = bit_buffer_alloc(16);
    tester->rx = bit_buffer_alloc(32);
    // 151 cycles at 64 MHz
    tester->pause_cycles =
        (uint64_t)SCOUT_POLLER_PAUSE_FC * SystemCoreClock / FURI_HAL_NFC_CARRIER_HZ;
    tester->thread = furi_thread_alloc_ex("ScoutTester", 4 * 1024, scout_tester_worker, tester);
    // Keeps the ATQA-to-SELECT gap around the pause short, as the reader keeps it
    furi_thread_set_priority(tester->thread, FuriThreadPriorityHighest);
    return tester;
}

void scout_tester_free(ScoutTester* tester) {
    furi_check(tester);
    scout_tester_stop(tester);
    furi_thread_free(tester->thread);
    bit_buffer_free(tester->tx);
    bit_buffer_free(tester->rx);
    furi_mutex_free(tester->mutex);
    free(tester);
}

void scout_tester_start(ScoutTester* tester, ScoutTagTest* test) {
    furi_check(tester);
    furi_check(test);
    scout_tester_stop(tester);
    memset(test, 0, sizeof(ScoutTagTest));
    tester->test = test;
    tester->stop = false;
    scout_tester_set(tester, ScoutTesterWaiting, 0);
    furi_thread_start(tester->thread);
}

void scout_tester_stop(ScoutTester* tester) {
    furi_check(tester);
    tester->stop = true;
    furi_thread_join(tester->thread);
}

ScoutTesterState scout_tester_state(ScoutTester* tester, uint32_t* tested) {
    furi_check(tester);
    furi_mutex_acquire(tester->mutex, FuriWaitForever);
    const ScoutTesterState state = tester->state;
    if(tested) *tested = tester->tested;
    furi_mutex_release(tester->mutex);
    return state;
}
