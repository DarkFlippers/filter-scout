// Host test for Test tag's scores, no Flipper needed (see README for the build line). The runs
// are made up; the mask steps follow a Flipper's ST25R3916: two steps a slot.

#include "../scout_kb.h"
#include "../scout_tag.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                \
    do {                                                           \
        if(!(cond)) {                                              \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                            \
        }                                                          \
    } while(0)

static const ScoutTagFrame SILENT = {.reply = ScoutTagReplyNone};
static const ScoutTagFrame ACK = {.reply = ScoutTagReplyData, .bits = 4, .data = {0x0A}};
static const ScoutTagFrame NAK = {.reply = ScoutTagReplyData, .bits = 4, .data = {0x04}};
static const ScoutTagFrame SAK = {
    .reply = ScoutTagReplyData,
    .bits = 24,
    .data = {0x08, 0xB6, 0xDD}};

// Last heard this many mask steps past +0's first
static ScoutTagSweep sweep_at(int32_t steps) {
    return (ScoutTagSweep){
        .answered = true,
        .last = (uint8_t)((int32_t)SCOUT_TAG_PLUS0_STEP + steps),
        .probed = SCOUT_TAG_PROBE_RUNS};
}

// Passes every filter, nT 6 slots late like MF-3.2
static ScoutTagTest genuine(void) {
    ScoutTagTest test;
    memset(&test, 0, sizeof(test));
    for(size_t i = 0; i < SCOUT_TAG_RUNS; i++) {
        test.emu[i] = (ScoutTagShortRun){.selected = true, .reply = SILENT};
        test.gen1[i] = (ScoutTagShortRun){.selected = true, .reply = SILENT};
        test.otp1[i] = (ScoutTagPauseRun){
            .selected = true,
            .atqa = true,
            .sak = SILENT,
            .recover_atqa = true,
            .recover_sak = SAK};
        test.pause[i] = (ScoutTagPauseRun){.atqa = true, .sak = SILENT};
    }
    test.nt = sweep_at(12);
    test.sak = sweep_at(0);
    return test;
}

static size_t like_count(const ScoutTagTest* test, const char** first) {
    uint32_t passed = 0;
    uint32_t caught = 0;
    scout_tag_split(test, &passed, &caught);
    size_t count = 0;
    *first = NULL;
    for(size_t i = 0; i < scout_kb_blanks_count; i++) {
        if(!scout_kb_blank_behaves(&scout_kb_blanks[i], ScoutReaderIronLogic, passed, caught)) {
            continue;
        }
        if(!count) *first = scout_kb_blanks[i].name;
        count++;
    }
    CHECK(scout_kb_count_behaving(ScoutReaderIronLogic, passed, caught) == count);
    return count;
}

static void test_filters_are_iron_logic(void) {
    CHECK(
        scout_tag_filters() ==
        (SCOUT_FILTER_BIT(ScoutFilterIlEmu) | SCOUT_FILTER_BIT(ScoutFilterIlGen1) |
         SCOUT_FILTER_BIT(ScoutFilterIlOtp1) | SCOUT_FILTER_BIT(ScoutFilterIlOtp2)));
    const ScoutTagTest test = genuine();
    CHECK(scout_tag_score(&test, ScoutFilterGen1).outcome == ScoutTagUnknown);
    for(size_t i = 0; i < ScoutFilterCount; i++) {
        const bool tested = scout_tag_filters() & SCOUT_FILTER_BIT(i);
        CHECK(tested == (scout_kb_filters[i].test_text != NULL));
    }
}

static void test_genuine_passes_all(void) {
    const ScoutTagTest test = genuine();
    for(size_t i = ScoutFilterIlEmu; i <= ScoutFilterIlOtp2; i++) {
        const ScoutTagScore score = scout_tag_score(&test, i);
        CHECK(score.outcome == ScoutTagPass);
        CHECK(score.k == score.n);
    }
    CHECK(scout_tag_score(&test, ScoutFilterIlEmu).n == SCOUT_TAG_RUNS);
    CHECK(scout_tag_slot(&test.nt) == 6);
    CHECK(scout_tag_slot(&test.sak) == 0);
    CHECK(scout_tag_sees_pause(&test).outcome == ScoutTagPass);
    uint32_t passed = 0;
    uint32_t caught = 0;
    scout_tag_split(&test, &passed, &caught);
    CHECK(passed == scout_tag_filters());
    CHECK(caught == 0);
    const char* first = NULL;
    // MF-3, MF-3.2, MF-4 and Gen4
    CHECK(like_count(&test, &first) == 4);
    CHECK(first && !strcmp(first, "MF-3"));
}

static void test_gen1_ack_is_caught(void) {
    ScoutTagTest test = genuine();
    for(size_t i = 0; i < SCOUT_TAG_RUNS; i++) {
        test.gen1[i].reply = ACK;
    }
    const ScoutTagScore score = scout_tag_score(&test, ScoutFilterIlGen1);
    CHECK(score.outcome == ScoutTagCaught);
    CHECK(score.k == 0 && score.n == SCOUT_TAG_RUNS);
    CHECK(score.first_fail == 0);
    const char* first = NULL;
    CHECK(like_count(&test, &first) == 1);
    CHECK(first && !strcmp(first, "Zero"));
}

static void test_mixed_names_first_failure(void) {
    ScoutTagTest test = genuine();
    test.emu[1].reply = NAK;
    const ScoutTagScore score = scout_tag_score(&test, ScoutFilterIlEmu);
    CHECK(score.outcome == ScoutTagMixed);
    CHECK(score.k == 2 && score.n == 3);
    CHECK(score.first_fail == 1);
    // A mixed score is left out of the match, so EMU no longer rules any tag out
    uint32_t passed = 0;
    uint32_t caught = 0;
    scout_tag_split(&test, &passed, &caught);
    CHECK(!(passed & SCOUT_FILTER_BIT(ScoutFilterIlEmu)));
    CHECK(!(caught & SCOUT_FILTER_BIT(ScoutFilterIlEmu)));
}

static void test_error_reply_counts_as_an_answer(void) {
    ScoutTagTest test = genuine();
    test.emu[2].reply = (ScoutTagFrame){.reply = ScoutTagReplyError};
    CHECK(scout_tag_score(&test, ScoutFilterIlEmu).outcome == ScoutTagMixed);
    // A chip failure is no answer, and the run doesn't count, hal_fail or not
    test.emu[2].reply = (ScoutTagFrame){.reply = ScoutTagReplyFail};
    ScoutTagScore score = scout_tag_score(&test, ScoutFilterIlEmu);
    CHECK(score.outcome == ScoutTagPass && score.n == 2);
    test.emu[2].hal_fail = true;
    score = scout_tag_score(&test, ScoutFilterIlEmu);
    CHECK(score.outcome == ScoutTagPass && score.n == 2);
}

static void test_uncounted_runs(void) {
    ScoutTagTest test = genuine();
    test.gen1[0].selected = false;
    test.gen1[0].reply = ACK;
    test.gen1[1].hal_fail = true;
    test.gen1[1].reply = ACK;
    // One counted run proves little
    ScoutTagScore score = scout_tag_score(&test, ScoutFilterIlGen1);
    CHECK(score.outcome == ScoutTagUnknown);
    CHECK(score.k == 1 && score.n == 1);

    test.gen1[1].hal_fail = false;
    test.gen1[1].reply = SILENT;
    score = scout_tag_score(&test, ScoutFilterIlGen1);
    CHECK(score.outcome == ScoutTagPass);
    CHECK(score.k == 2 && score.n == 2);

    test.gen1[1].selected = false;
    test.gen1[2].selected = false;
    score = scout_tag_score(&test, ScoutFilterIlGen1);
    CHECK(score.outcome == ScoutTagUnknown);
    CHECK(score.n == 0);
}

static void test_otp1_needs_silence_and_recovery(void) {
    ScoutTagTest test = genuine();
    // MF-8: answers the SELECT after the pause
    test.otp1[0].sak = SAK;
    ScoutTagScore score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.outcome == ScoutTagMixed);
    CHECK(score.first_fail == 0);

    test = genuine();
    test.otp1[1].atqa = false;
    score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.k == 2 && score.first_fail == 1);

    test = genuine();
    test.otp1[2].recover_sak = SILENT;
    score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.k == 2 && score.first_fail == 2);

    test = genuine();
    test.otp1[2].recover_atqa = false;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp1).k == 2);

    test = genuine();
    for(size_t i = 0; i < SCOUT_TAG_RUNS; i++) {
        test.otp1[i].sak = SAK;
    }
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp1).outcome == ScoutTagCaught);
    const char* first = NULL;
    // OTP (FUID) and MF-8 (CUID)
    CHECK(like_count(&test, &first) == 2);
    CHECK(first && !strcmp(first, "OTP"));

    // An unselected run doesn't count
    test = genuine();
    test.otp1[0].selected = false;
    test.otp1[0].sak = SAK;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp1).outcome == ScoutTagPass);
}

static void test_sees_pause(void) {
    ScoutTagTest test = genuine();
    test.pause[0].sak = SAK;
    test.pause[2].sak = SAK;
    test.pause[1].atqa = false; // no REQA answered: not counted
    ScoutTagScore score = scout_tag_sees_pause(&test);
    CHECK(score.n == 2 && score.k == 0);
    CHECK(score.outcome == ScoutTagCaught);
    // Info only: OTP 1 still passes
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp1).outcome == ScoutTagPass);

    test.pause[2].hal_fail = true;
    score = scout_tag_sees_pause(&test);
    CHECK(score.n == 1 && score.outcome == ScoutTagUnknown);
}

static void test_otp1_chip_failure_not_counted(void) {
    ScoutTagTest test = genuine();
    test.otp1[0].hal_fail = true;
    test.otp1[0].sak = (ScoutTagFrame){.reply = ScoutTagReplyFail};
    ScoutTagScore score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.outcome == ScoutTagPass && score.n == 2);
    // Without hal_fail too: a Fail frame is the chip's
    test.otp1[0].hal_fail = false;
    score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.outcome == ScoutTagPass && score.n == 2);
    test = genuine();
    test.otp1[1].recover_sak = (ScoutTagFrame){.reply = ScoutTagReplyFail};
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp1).n == 2);
    // hal_fail alone drops the run, whatever its frames say
    test = genuine();
    test.otp1[2].hal_fail = true;
    test.otp1[2].sak = SAK;
    score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.outcome == ScoutTagPass && score.n == 2);
}

// The reader goes on only with a SAK it can read
static void test_otp1_recovery_needs_a_valid_sak(void) {
    ScoutTagTest test = genuine();
    test.otp1[0].recover_sak = (ScoutTagFrame){.reply = ScoutTagReplyError};
    ScoutTagScore score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.outcome == ScoutTagMixed && score.first_fail == 0);
    // A broken frame, even one of a SAK's length
    test = genuine();
    test.otp1[1].recover_sak = (ScoutTagFrame){.reply = ScoutTagReplyError, .bits = 24};
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp1).outcome == ScoutTagMixed);
    test = genuine();
    test.otp1[2].recover_sak = NAK;
    score = scout_tag_score(&test, ScoutFilterIlOtp1);
    CHECK(score.outcome == ScoutTagMixed && score.first_fail == 2);
}

#define IL_BIT(f) SCOUT_FILTER_BIT(ScoutFilterIl##f)

// A ? is in neither set, so it leaves the filter out of Looks like
static void test_unknown_left_out_of_split(void) {
    ScoutTagTest test = genuine();
    test.nt.lost = true;
    uint32_t passed = 0;
    uint32_t caught = 0;
    scout_tag_split(&test, &passed, &caught);
    CHECK(passed == (IL_BIT(Emu) | IL_BIT(Gen1) | IL_BIT(Otp1)));
    CHECK(caught == 0);
    const char* first = NULL;
    CHECK(like_count(&test, &first) == 5); // OTP 2.0, MF-3, MF-3.2, MF-4, Gen4

    // Nothing settled: every tag matches, which the screens replace with ?
    memset(&test, 0, sizeof(test));
    scout_tag_split(&test, &passed, &caught);
    CHECK(passed == 0 && caught == 0);
}

static void test_split_overwrites_outputs(void) {
    const ScoutTagTest test = genuine();
    uint32_t passed = 0xFFFFFFFFU;
    uint32_t caught = 0xFFFFFFFFU;
    scout_tag_split(&test, &passed, &caught);
    CHECK(passed == scout_tag_filters());
    CHECK(caught == 0);
}

// No known tag fails two filters
static void test_two_filters_caught_matches_none(void) {
    ScoutTagTest test = genuine();
    for(size_t i = 0; i < SCOUT_TAG_RUNS; i++) {
        test.gen1[i].reply = ACK;
        test.otp1[i].sak = SAK;
    }
    uint32_t passed = 0;
    uint32_t caught = 0;
    scout_tag_split(&test, &passed, &caught);
    CHECK(caught == (IL_BIT(Gen1) | IL_BIT(Otp1)));
    const char* first = NULL;
    CHECK(like_count(&test, &first) == 0);
}

static void test_otp2_slots(void) {
    ScoutTagTest test = genuine();
    test.nt = sweep_at(0);
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagCaught);
    CHECK(scout_tag_slot(&test.nt) == 0);
    const char* first = NULL;
    CHECK(like_count(&test, &first) == 1);
    CHECK(first && !strcmp(first, "OTP 2.0"));

    // OTP 2.0's nT, a little past +0 on the HW
    test.nt = sweep_at(1);
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagCaught);
    CHECK(scout_tag_slot(&test.nt) == 0);

    test.nt = sweep_at(2);
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagPass);
    CHECK(scout_tag_slot(&test.nt) == 1);

    test.nt = sweep_at(3);
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagPass);
    CHECK(scout_tag_slot(&test.nt) == 1);

    // OTP 2.0 on the HW: usually +1, but early in some runs
    test.nt = sweep_at(2);
    test.nt.probed = 7;
    test.nt.early = true;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagCaught);
    // Too few runs at +1 to call it a pass
    test.nt.early = false;
    test.nt.probed = SCOUT_TAG_PROBE_RUNS - 1U;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagUnknown);
    // Caught by the usual slot, no probe needed
    test.nt = sweep_at(1);
    test.nt.probed = 0;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagCaught);

    test.nt = sweep_at(-1);
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagCaught);
    CHECK(scout_tag_slot(&test.nt) == -1);

    test.nt = sweep_at(-2);
    CHECK(scout_tag_slot(&test.nt) == -1);

    test.nt = sweep_at(-3);
    CHECK(scout_tag_slot(&test.nt) == -2);
}

static void test_otp2_unknown_without_nt(void) {
    ScoutTagTest test = genuine();
    test.nt.answered = false;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagUnknown);
    test = genuine();
    test.nt.hal_fail = true;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagUnknown);
    test = genuine();
    test.nt = (ScoutTagSweep){0};
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).n == 0);
    // A tag that left mid-sweep would look cut, so early
    test = genuine();
    test.nt = sweep_at(-4);
    test.nt.lost = true;
    CHECK(scout_tag_score(&test, ScoutFilterIlOtp2).outcome == ScoutTagUnknown);
}

static void test_sweep_bounds(void) {
    ScoutTagSweep sweep = {.answered = true, .last = SCOUT_TAG_MASK_LAST};
    CHECK(scout_tag_sweep_open(&sweep));
    CHECK(scout_tag_slot(&sweep) == (int32_t)(SCOUT_TAG_MASK_LAST - SCOUT_TAG_PLUS0_STEP) / 2);
    sweep.last = SCOUT_TAG_MASK_LAST - 1U;
    CHECK(!scout_tag_sweep_open(&sweep));
    // Cut at the first step: 2.5 slots early or more, shown as -3
    sweep.last = SCOUT_TAG_MASK_FIRST - 1U;
    CHECK(scout_tag_slot(&sweep) == -3);
    CHECK(scout_tag_sweep_floor(&sweep));
    sweep.last = SCOUT_TAG_MASK_FIRST;
    CHECK(!scout_tag_sweep_floor(&sweep));
    CHECK(SCOUT_TAG_MASK_FIRST < SCOUT_TAG_PLUS0_STEP);
}

static void test_frame_format(void) {
    char out[16];
    scout_tag_frame_format(&SILENT, out, sizeof(out));
    CHECK(!strcmp(out, "--"));
    const ScoutTagFrame error = {.reply = ScoutTagReplyError};
    scout_tag_frame_format(&error, out, sizeof(out));
    CHECK(!strcmp(out, "err"));
    scout_tag_frame_format(&ACK, out, sizeof(out));
    CHECK(!strcmp(out, "A(4)"));
    scout_tag_frame_format(&SAK, out, sizeof(out));
    CHECK(!strcmp(out, "08 B6 DD"));
    const ScoutTagFrame atqa = {.reply = ScoutTagReplyData, .bits = 16, .data = {0x04, 0x00}};
    scout_tag_frame_format(&atqa, out, sizeof(out));
    CHECK(!strcmp(out, "04 00"));
    // Cut to the buffer, terminated
    char small[4];
    scout_tag_frame_format(&SAK, small, sizeof(small));
    CHECK(!strcmp(small, "08 "));
}

// The tester keeps 3 bytes whatever the length, and never writes past size
static void test_frame_format_bounds(void) {
    char out[16];
    const ScoutTagFrame nt = {.reply = ScoutTagReplyData, .bits = 32, .data = {0x12, 0x34, 0x56}};
    scout_tag_frame_format(&nt, out, sizeof(out));
    CHECK(!strcmp(out, "12 34 56"));
    const ScoutTagFrame big = {.reply = ScoutTagReplyData, .bits = 255, .data = {1, 2, 3}};
    scout_tag_frame_format(&big, out, sizeof(out));
    CHECK(!strcmp(out, "01 02 03"));
    const ScoutTagFrame one = {.reply = ScoutTagReplyData, .bits = 8, .data = {0x5A}};
    scout_tag_frame_format(&one, out, sizeof(out));
    CHECK(!strcmp(out, "5A"));
    const ScoutTagFrame fail = {.reply = ScoutTagReplyFail, .bits = 24, .data = {1, 2, 3}};
    scout_tag_frame_format(&fail, out, sizeof(out));
    CHECK(!strcmp(out, "err"));

    char buf[16];
    memset(buf, 'Z', sizeof(buf));
    scout_tag_frame_format(&SAK, buf, 4);
    CHECK(!strcmp(buf, "08 "));
    bool untouched = true;
    for(size_t i = 4; i < sizeof(buf); i++) {
        untouched &= buf[i] == 'Z';
    }
    CHECK(untouched);
}

static void test_like_skips_other_readers(void) {
    // Nothing known: every Iron Logic tag fits, no Vizit one
    for(size_t i = 0; i < scout_kb_blanks_count; i++) {
        if(scout_kb_blank_behaves(&scout_kb_blanks[i], ScoutReaderIronLogic, 0, 0)) {
            CHECK(scout_kb_blanks[i].reader == ScoutReaderIronLogic);
        }
    }
    CHECK(scout_kb_count_behaving(ScoutReaderIronLogic, 0, 0) == 8);
}

static void test_uid_format(void) {
    char out[SCOUT_TAG_UID_TEXT_MAX];
    ScoutTagCard card = {0};
    scout_tag_uid_format(&card, out, sizeof(out));
    CHECK(!strcmp(out, ""));
    card = (ScoutTagCard){.uid = {0x04, 0xA1, 0x0B, 0xFF}, .uid_len = 4};
    scout_tag_uid_format(&card, out, sizeof(out));
    CHECK(!strcmp(out, "04A10BFF"));
    card.uid_len = SCOUT_TAG_UID_MAX;
    scout_tag_uid_format(&card, out, sizeof(out));
    CHECK(strlen(out) == SCOUT_TAG_UID_MAX * 2);
    char small[5];
    scout_tag_uid_format(&card, small, sizeof(small));
    CHECK(!strcmp(small, "04A1"));
}

int main(void) {
    test_filters_are_iron_logic();
    test_genuine_passes_all();
    test_gen1_ack_is_caught();
    test_mixed_names_first_failure();
    test_error_reply_counts_as_an_answer();
    test_uncounted_runs();
    test_otp1_needs_silence_and_recovery();
    test_sees_pause();
    test_otp1_chip_failure_not_counted();
    test_otp1_recovery_needs_a_valid_sak();
    test_unknown_left_out_of_split();
    test_split_overwrites_outputs();
    test_two_filters_caught_matches_none();
    test_frame_format_bounds();
    test_otp2_slots();
    test_otp2_unknown_without_nt();
    test_sweep_bounds();
    test_frame_format();
    test_like_skips_other_readers();
    test_uid_format();
    if(failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all tag tests passed\n");
    return 0;
}
