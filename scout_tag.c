#include "scout_tag.h"

#include <stdio.h>

uint32_t scout_tag_filters(void) {
    return scout_rules_reader_filters(ScoutReaderIronLogic);
}

bool scout_tag_frame_answered(const ScoutTagFrame* frame) {
    return frame->reply == ScoutTagReplyData || frame->reply == ScoutTagReplyError;
}

// The chip, not the tag: never silence. The poller also sets hal_fail, this doesn't rely on it
static bool scout_tag_frame_failed(const ScoutTagFrame* frame) {
    return frame->reply == ScoutTagReplyFail;
}

static void scout_tag_add(ScoutTagScore* score, uint8_t run, bool pass) {
    if(!pass && score->k == score->n) score->first_fail = run;
    score->n++;
    if(pass) score->k++;
}

static ScoutTagScore scout_tag_settle(ScoutTagScore score, uint8_t runs_min) {
    if(score.n < runs_min) {
        score.outcome = ScoutTagUnknown;
    } else if(score.k == score.n) {
        score.outcome = ScoutTagPass;
    } else {
        score.outcome = score.k ? ScoutTagMixed : ScoutTagCaught;
    }
    return score;
}

// A genuine card ignores a 7-bit frame to the selected card: any answer gives a clone away
static ScoutTagScore scout_tag_short(const ScoutTagShortRun* runs) {
    ScoutTagScore score = {0};
    for(uint8_t i = 0; i < SCOUT_TAG_RUNS; i++) {
        if(!runs[i].selected || runs[i].hal_fail || scout_tag_frame_failed(&runs[i].reply)) {
            continue;
        }
        scout_tag_add(&score, i, !scout_tag_frame_answered(&runs[i].reply));
    }
    return scout_tag_settle(score, SCOUT_TAG_RUNS_MIN);
}

static bool scout_tag_silent(const ScoutTagPauseRun* run) {
    return run->atqa && !scout_tag_frame_answered(&run->sak);
}

// The pause must put the tag back to idle, and the reader's next poll must find it again
static ScoutTagScore scout_tag_otp1(const ScoutTagPauseRun* runs) {
    ScoutTagScore score = {0};
    for(uint8_t i = 0; i < SCOUT_TAG_RUNS; i++) {
        const ScoutTagPauseRun* run = &runs[i];
        if(!run->selected || run->hal_fail || scout_tag_frame_failed(&run->sak) ||
           scout_tag_frame_failed(&run->recover_sak)) {
            continue;
        }
        // The reader goes on only with a SAK it can read
        const bool recovered = run->recover_atqa && run->recover_sak.reply == ScoutTagReplyData &&
                               run->recover_sak.bits == 24;
        scout_tag_add(&score, i, scout_tag_silent(run) && recovered);
    }
    return scout_tag_settle(score, SCOUT_TAG_RUNS_MIN);
}

// One "run": caught if the nT came before slot +1 even once, as the reader marks the tag then
static ScoutTagScore scout_tag_otp2(const ScoutTagSweep* nt) {
    ScoutTagScore score = {0};
    if(nt->hal_fail || nt->lost || !nt->answered) return scout_tag_settle(score, 1);
    if(scout_tag_slot(nt) < 1 || nt->early) {
        scout_tag_add(&score, 0, false);
    } else if(nt->probed >= SCOUT_TAG_PROBE_RUNS) {
        scout_tag_add(&score, 0, true);
    }
    return scout_tag_settle(score, 1);
}

ScoutTagScore scout_tag_score(const ScoutTagTest* test, ScoutFilter filter) {
    switch(filter) {
    case ScoutFilterIlEmu:
        return scout_tag_short(test->emu);
    case ScoutFilterIlGen1:
        return scout_tag_short(test->gen1);
    case ScoutFilterIlOtp1:
        return scout_tag_otp1(test->otp1);
    case ScoutFilterIlOtp2:
        return scout_tag_otp2(&test->nt);
    default:
        return scout_tag_settle((ScoutTagScore){0}, 1);
    }
}

ScoutTagScore scout_tag_sees_pause(const ScoutTagTest* test) {
    ScoutTagScore score = {0};
    for(uint8_t i = 0; i < SCOUT_TAG_RUNS; i++) {
        const ScoutTagPauseRun* run = &test->pause[i];
        if(run->hal_fail || !run->atqa || scout_tag_frame_failed(&run->sak)) continue;
        scout_tag_add(&score, i, scout_tag_silent(run));
    }
    return scout_tag_settle(score, SCOUT_TAG_RUNS_MIN);
}

int32_t scout_tag_slot(const ScoutTagSweep* sweep) {
    // Rounded down, so a step before +0's two is -1
    const int32_t steps = (int32_t)sweep->last - (int32_t)SCOUT_TAG_PLUS0_STEP;
    return steps >= 0 ? steps / 2 : (steps - 1) / 2;
}

bool scout_tag_sweep_open(const ScoutTagSweep* sweep) {
    return sweep->last >= SCOUT_TAG_MASK_LAST;
}

bool scout_tag_sweep_floor(const ScoutTagSweep* sweep) {
    return sweep->last < SCOUT_TAG_MASK_FIRST;
}

void scout_tag_split(const ScoutTagTest* test, uint32_t* passed, uint32_t* caught) {
    *passed = 0;
    *caught = 0;
    const uint32_t filters = scout_tag_filters();
    for(size_t i = 0; i < ScoutFilterCount; i++) {
        if(!(filters & SCOUT_FILTER_BIT(i))) continue;
        const ScoutTagScore score = scout_tag_score(test, i);
        if(score.outcome == ScoutTagPass) *passed |= SCOUT_FILTER_BIT(i);
        if(score.outcome == ScoutTagCaught) *caught |= SCOUT_FILTER_BIT(i);
    }
}

// Cut to size, always terminated
static void scout_tag_hex(
    const uint8_t* data,
    size_t count,
    size_t max,
    bool spaced,
    char* out,
    size_t size) {
    if(!size) return;
    out[0] = '\0';
    size_t len = 0;
    for(size_t i = 0; i < count && i < max && len < size; i++) {
        len += (size_t)snprintf(out + len, size - len, spaced && i ? " %02X" : "%02X", data[i]);
    }
}

void scout_tag_frame_format(const ScoutTagFrame* frame, char* out, size_t size) {
    if(frame->reply == ScoutTagReplyNone) {
        snprintf(out, size, "--");
    } else if(frame->reply != ScoutTagReplyData) {
        snprintf(out, size, "err");
    } else if(frame->bits < 8) {
        snprintf(out, size, "%X(%u)", frame->data[0], frame->bits);
    } else {
        scout_tag_hex(frame->data, frame->bits / 8U, sizeof(frame->data), true, out, size);
    }
}

void scout_tag_uid_format(const ScoutTagCard* card, char* out, size_t size) {
    scout_tag_hex(card->uid, card->uid_len, sizeof(card->uid), false, out, size);
}
