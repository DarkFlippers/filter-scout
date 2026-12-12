#pragma once

// Test tag: what a tag answered to each Iron Logic filter, and the scores. Pure C, like
// scout_rules: no Flipper headers, so the scores build and run on a PC (see test/).

#include "scout_rules.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Fewer counted runs leave a filter unknown: one run proves little. */
#define SCOUT_TAG_RUNS_MIN (2U)
/** Runs per filter, each on a fresh field. */
#define SCOUT_TAG_RUNS     (3U)

#define SCOUT_TAG_UID_MAX      (10U)
#define SCOUT_TAG_UID_TEXT_MAX (SCOUT_TAG_UID_MAX * 2U + 1U)

/** One mask step, in carrier cycles: half a slot. */
#define SCOUT_TAG_MASK_STEP_FC (64U)
/** The last mask step that hears a reply in slot +0 whole; a slot is 128 fc, two steps. On a
 *  Flipper, ATQA and SAK came whole at 15 every time and never at 16. */
#define SCOUT_TAG_PLUS0_STEP   (15U)
/** A reply in slot +1, like an OTP 2.0's UID, comes whole here every time, and never at the next
 *  step. That tag's nT comes whole here only about half the time: it jitters before +1. */
#define SCOUT_TAG_PLUS1_STEP   (SCOUT_TAG_PLUS0_STEP + 2U)
/** Runs at SCOUT_TAG_PLUS1_STEP that must all hear the nT whole for a pass: the reader rejects
 *  a tag the first time its nT comes early. */
#define SCOUT_TAG_PROBE_RUNS   (20U)
/** The sweep: from two slots early to slot +10. */
#define SCOUT_TAG_MASK_FIRST   (SCOUT_TAG_PLUS0_STEP - 4U)
#define SCOUT_TAG_MASK_LAST    (SCOUT_TAG_PLUS0_STEP + 21U)

typedef enum {
    ScoutTagReplyNone, /**< Silent until the frame wait ran out. */
    ScoutTagReplyData, /**< A frame, maybe a short one (ACK/NAK). */
    ScoutTagReplyError, /**< It started answering, but no data came out. */
    ScoutTagReplyFail, /**< The NFC chip never reported the end: the run doesn't count. */
} ScoutTagReply;

typedef struct {
    uint8_t reply; /**< ScoutTagReply. */
    uint8_t bits;
    uint8_t data[3]; /**< The first bytes. */
} ScoutTagFrame;

typedef struct {
    uint8_t uid[SCOUT_TAG_UID_MAX];
    uint8_t uid_len;
    uint8_t cl1[5]; /**< The answer to 93 20: UID0-3 + BCC, or 88 + UID0-2 + BCC. */
} ScoutTagCard;

/** A run counts when the tag was selected and the NFC chip never failed. */
typedef struct {
    bool selected;
    bool hal_fail;
    ScoutTagFrame reply; /**< To 50(7) for EMU, to 40(7) for Gen1. */
} ScoutTagShortRun;

/** REQA, the lone pause, then the blind SELECT; recovery = REQA and SELECT again. */
typedef struct {
    bool selected; /**< The reader's flow selected the tag, then 50(7), 40(7); not in pause[]. */
    bool hal_fail;
    bool atqa;
    ScoutTagFrame sak; /**< To the blind SELECT: a genuine card stays silent. */
    bool recover_atqa;
    ScoutTagFrame recover_sak;
} ScoutTagPauseRun;

/** Last mask step at which a reply was still heard whole, per sweep. */
typedef struct {
    bool hal_fail;
    bool lost; /**< No tag to time, or another one: the slot can't be trusted. */
    bool answered; /**< The reply came whole with no mask: the sweep is valid. */
    uint8_t last; /**< SCOUT_TAG_MASK_FIRST - 1 when the first step already cut it. */
    uint8_t probed; /**< Runs at SCOUT_TAG_PLUS1_STEP, up to the first early one. nT only. */
    bool early; /**< One of them cut the nT: it came before slot +1. */
} ScoutTagSweep;

typedef struct {
    ScoutTagCard card;
    ScoutTagShortRun emu[SCOUT_TAG_RUNS];
    ScoutTagShortRun gen1[SCOUT_TAG_RUNS];
    ScoutTagPauseRun otp1[SCOUT_TAG_RUNS];
    ScoutTagPauseRun pause[SCOUT_TAG_RUNS]; /**< A fresh field with no select: info only. */
    ScoutTagSweep nt; /**< nT, the answer to AUTH. */
    ScoutTagSweep sak; /**< The SAK, which ISO sets at +0 for every tag. */
} ScoutTagTest;

typedef enum {
    ScoutTagUnknown, /**< No run counted. */
    ScoutTagPass,
    ScoutTagCaught, /**< Failed every run that counted. */
    ScoutTagMixed, /**< Failed some runs: the reader may let it in only sometimes. */
} ScoutTagOutcome;

typedef struct {
    uint8_t outcome; /**< ScoutTagOutcome. */
    uint8_t k; /**< Runs passed. */
    uint8_t n; /**< Runs that counted. */
    uint8_t first_fail; /**< Run index, valid when k < n. */
} ScoutTagScore;

/** Iron Logic's filters, the ones Test tag runs. */
uint32_t scout_tag_filters(void);

ScoutTagScore scout_tag_score(const ScoutTagTest* test, ScoutFilter filter);

/** Pause on a fresh field: passed = silent to the SELECT, as a genuine card is. */
ScoutTagScore scout_tag_sees_pause(const ScoutTagTest* test);

/** The sweep's slot relative to +0: 1 = a slot late. Only for an answered sweep. */
int32_t scout_tag_slot(const ScoutTagSweep* sweep);

/** The first step already cut the reply: its slot or sooner. */
bool scout_tag_sweep_floor(const ScoutTagSweep* sweep);

/** The tag sent something, even a broken frame. */
bool scout_tag_frame_answered(const ScoutTagFrame* frame);

/** Heard at the sweep's last step: the slot is a lower bound. */
bool scout_tag_sweep_open(const ScoutTagSweep* sweep);

/** Filters the tag passed in every run, and filters that caught it in every run. */
void scout_tag_split(const ScoutTagTest* test, uint32_t* passed, uint32_t* caught);

/** "--", "err", "A(4)", "08 B6 DD". */
void scout_tag_frame_format(const ScoutTagFrame* frame, char* out, size_t size);

/** The tag's UID in hex, "" before one was found. */
void scout_tag_uid_format(const ScoutTagCard* card, char* out, size_t size);

#ifdef __cplusplus
}
#endif
