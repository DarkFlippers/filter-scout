#include "../filter_scout_i.h"

#define FILTER_SCOUT_INCOMPLETE "but the scan was incomplete"

// From the results, what this scan found comes first and the article follows it
static void filter_scout_scene_detail_filter_scan(FilterScoutApp* app, ScoutFilter filter) {
    const ScoutRules* rules = &app->rules;
    if(rules->hits[filter]) {
        furi_string_printf(
            app->text, "This reader: x%u in %u polls.\n", rules->hits[filter], rules->polls);
    } else if(scout_rules_unseeable(rules) & SCOUT_FILTER_BIT(filter)) {
        furi_string_set_str(
            app->text, "This reader: unknown. Your firmware can't see this check: update it.\n");
    } else if(!(scout_rules_watched(rules) & SCOUT_FILTER_BIT(filter))) {
        const char* why = "The frame that settles it was not seen: scan again.";
        // Only a pass the reader finished on the dump's keys settles it
        if(filter == ScoutFilterIlOtp2) {
            why = rules->pass_unsure ? "An AUTH did not go through at +0, or a frame was lost: "
                                       "scan again with your card's dump." :
                                       "The reader's pass did not finish: scan again.";
        }
        furi_string_printf(app->text, "This reader: unknown. %s\n", why);
    } else if(scout_rules_verdict(rules) == ScoutVerdictOk) {
        furi_string_printf(app->text, "This reader: not seen in %u polls.\n", rules->polls);
    } else {
        furi_string_set_str(app->text, "This reader: not seen, " FILTER_SCOUT_INCOMPLETE ".\n");
    }

    if(filter == ScoutFilterVersion) {
        const ScoutDump* dump = scout_engine_get_dump(app->engine);
        if(!dump->has_version) {
            furi_string_cat_str(app->text, "Your dump: no version, so it fails.\n");
        } else {
            furi_string_cat_printf(
                app->text,
                "Your dump: answers %02X, UID starts with %02X, so it %s.\n",
                dump->version_vendor,
                dump->uid0,
                scout_dump_version_ok(dump) ? "passes" : "fails");
        }
    }
    furi_string_cat_printf(app->text, "\n%s", scout_kb_filters[filter].text);
}

static void filter_scout_scene_detail_other(FilterScoutApp* app) {
    const ScoutRules* rules = &app->rules;
    furi_string_reset(app->text);
    if(!rules->other_count) {
        const bool conclusive = scout_rules_verdict(rules) == ScoutVerdictOk;
        furi_string_set_str(
            app->text,
            conclusive ? "None seen in this scan.\n" :
                         "None seen, " FILTER_SCOUT_INCOMPLETE ".\n");
    }
    for(size_t i = 0; i < rules->other_count; i++) {
        const ScoutOther* other = &rules->other[i];
        const char* name =
            other->short_frame ? NULL : scout_rules_command_name(rules->reader, other->cmd);
        furi_string_cat_printf(
            app->text,
            "%02X%s%s  x%u\n",
            other->cmd,
            other->short_frame ? "(7)" : (name ? " " : ""),
            name ? name : "",
            other->count);
    }
    if(rules->other_dropped) {
        furi_string_cat_printf(app->text, "+%u more\n", rules->other_dropped);
    }
    if(rules->garbled) {
        furi_string_cat_printf(app->text, "Broken frames: %u\n", rules->garbled);
    }
    furi_string_cat_printf(app->text, "\n%s", scout_kb_other_text);
}

// "\nPasses: EMU, Gen1": chip names keep it to one line. Nothing when there are none
static void
    filter_scout_scene_detail_names(FuriString* text, const char* label, uint32_t filters) {
    if(!filters) return;
    furi_string_cat_str(text, label);
    const char* separator = "";
    for(size_t i = 0; i < ScoutFilterCount; i++) {
        if(!(filters & SCOUT_FILTER_BIT(i))) continue;
        furi_string_cat_printf(text, "%s%s", separator, scout_kb_filters[i].chip);
        separator = ", ";
    }
}

// A tag's page: its full name, what its "*" means, then the filters of its reader family it
// passes and fails. The "*" is why the page was opened, so its reason comes before the fold
static void filter_scout_scene_detail_blank(FilterScoutApp* app, const ScoutBlank* blank) {
    const char* bracket = blank->alias ? blank->alias : blank->origin;
    furi_string_set_str(app->text, blank->name);
    if(bracket[0]) furi_string_cat_printf(app->text, " (%s)", bracket);
    if(blank->unsure) {
        furi_string_cat_printf(app->text, "*\n* %s", scout_kb_readers[blank->reader].unsure_text);
    }
    const uint32_t filters = scout_rules_reader_filters(blank->reader);
    filter_scout_scene_detail_names(app->text, "\nPasses: ", filters & blank->passes);
    const uint32_t fails = filters & ~blank->passes;
    filter_scout_scene_detail_names(app->text, "\nFails: ", fails);
    // Tags lists a tag only when the scan saw the reader skip every filter it fails
    if(fails) furi_string_cat_str(app->text, " (not run here)");
}

static void filter_scout_scene_detail_too_few(FilterScoutApp* app, const ScoutTagScore* score) {
    furi_string_printf(
        app->text,
        "This tag: unknown, %u of %u runs counted. Hold it still and test again.\n",
        score->n,
        SCOUT_TAG_RUNS);
}

// "an ACK (A)", "a NAK (4)", "a broken frame", or the bytes
static void filter_scout_scene_detail_frame(const ScoutTagFrame* frame, char* out, size_t size) {
    if(frame->reply == ScoutTagReplyData && frame->bits == 4) {
        const bool ack = frame->data[0] == 0x0A;
        snprintf(out, size, "%s (%X)", ack ? "an ACK" : "a NAK", frame->data[0]);
    } else if(frame->reply == ScoutTagReplyError) {
        strlcpy(out, "a broken frame", size);
    } else {
        scout_tag_frame_format(frame, out, size);
    }
}

static void filter_scout_scene_detail_tag_short(
    FilterScoutApp* app,
    const ScoutTagShortRun* runs,
    const ScoutTagScore* score) {
    if(score->outcome == ScoutTagUnknown) {
        filter_scout_scene_detail_too_few(app, score);
    } else if(score->k == score->n) {
        furi_string_printf(app->text, "This tag: silent in all %u runs.\n", score->n);
    } else {
        char frame[16];
        filter_scout_scene_detail_frame(&runs[score->first_fail].reply, frame, sizeof(frame));
        furi_string_printf(
            app->text,
            "This tag: answered in %u of %u runs, first with %s.\n",
            score->n - score->k,
            score->n,
            frame);
    }
}

static void filter_scout_scene_detail_tag_otp1(FilterScoutApp* app, const ScoutTagScore* score) {
    const ScoutTagTest* test = &app->tag;
    if(score->outcome == ScoutTagUnknown) {
        filter_scout_scene_detail_too_few(app, score);
    } else if(score->k == score->n) {
        furi_string_printf(
            app->text,
            "This tag: ignored the SELECT after the pause and answered the next poll, in all %u "
            "runs.\n",
            score->n);
    } else {
        const ScoutTagPauseRun* run = &test->otp1[score->first_fail];
        char why[40];
        if(!run->atqa) {
            strlcpy(why, "no ATQA to the REQA", sizeof(why));
        } else if(run->sak.reply == ScoutTagReplyError) {
            strlcpy(why, "a broken frame after the pause", sizeof(why));
        } else if(scout_tag_frame_answered(&run->sak)) {
            char frame[16];
            scout_tag_frame_format(&run->sak, frame, sizeof(frame));
            snprintf(why, sizeof(why), "SAK %s after the pause", frame);
        } else {
            strlcpy(
                why,
                run->recover_atqa ? "no valid SAK to the next poll" : "no ATQA to the next poll",
                sizeof(why));
        }
        furi_string_printf(
            app->text,
            "This tag: caught in %u of %u runs, first: %s.\n",
            score->n - score->k,
            score->n,
            why);
    }

    const ScoutTagScore alone = scout_tag_sees_pause(test);
    if(alone.n) {
        furi_string_cat_printf(
            app->text, "Pause alone: silent in %u of %u runs.\n", alone.k, alone.n);
    }
    if(score->outcome == ScoutTagPass && alone.k < alone.n) {
        furi_string_cat_str(app->text, "It keys on what comes before the pause.\n");
    }
}

static void filter_scout_scene_detail_tag_otp2(FilterScoutApp* app, const ScoutTagScore* score) {
    const ScoutTagTest* test = &app->tag;
    const ScoutTagSweep* nt = &test->nt;
    if(nt->hal_fail) {
        furi_string_set_str(app->text, "This tag: unknown, NFC failed. Test again.\n");
        return;
    }
    if(nt->lost) {
        furi_string_set_str(app->text, "This tag: unknown, it left mid-test. Test again.\n");
        return;
    }
    if(!nt->answered) {
        furi_string_set_str(
            app->text, "This tag: unknown. It sent no nT to AUTH: is it a MIFARE Classic?\n");
        return;
    }
    const int32_t slot = scout_tag_slot(nt);
    if(score->outcome == ScoutTagUnknown) {
        furi_string_printf(
            app->text,
            "This tag: unknown. nT in slot %+ld, but only %u of %u runs at +1 found it.\n",
            (long)slot,
            nt->probed,
            SCOUT_TAG_PROBE_RUNS);
    } else if(nt->early) {
        furi_string_printf(
            app->text,
            "This tag: nT in slot %+ld%s, but in run %u at +1 it came sooner, so it is caught.\n",
            (long)slot,
            scout_tag_sweep_open(nt) ? " or later" : "",
            nt->probed);
    } else if(slot >= 1) {
        furi_string_printf(
            app->text,
            "This tag: nT in slot %+ld%s, never sooner than +1 in %u runs, so it passes.\n",
            (long)slot,
            scout_tag_sweep_open(nt) ? " or later" : "",
            nt->probed);
    } else {
        furi_string_printf(
            app->text,
            "This tag: nT in slot %+ld%s, so it is caught.\n",
            (long)slot,
            scout_tag_sweep_floor(nt) ? " or sooner" : "");
    }
    furi_string_cat_printf(app->text, "Last mask step heard: nT %u", nt->last);
    const ScoutTagSweep* sak = &test->sak;
    if(sak->answered && !sak->hal_fail && !sak->lost) {
        const int32_t sak_slot = scout_tag_slot(sak);
        furi_string_cat_printf(
            app->text,
            ", SAK %u.\nIts SAK: slot %+ld, %s.\n",
            sak->last,
            (long)sak_slot,
            sak_slot ? "off ISO's +0" : "as ISO sets it");
    } else {
        furi_string_cat_str(app->text, ".\n");
    }
}

static void filter_scout_scene_detail_tag_filter(FilterScoutApp* app, ScoutFilter filter) {
    const ScoutTagScore score = scout_tag_score(&app->tag, filter);
    switch(filter) {
    case ScoutFilterIlEmu:
        filter_scout_scene_detail_tag_short(app, app->tag.emu, &score);
        break;
    case ScoutFilterIlGen1:
        filter_scout_scene_detail_tag_short(app, app->tag.gen1, &score);
        break;
    case ScoutFilterIlOtp1:
        filter_scout_scene_detail_tag_otp1(app, &score);
        break;
    case ScoutFilterIlOtp2:
        filter_scout_scene_detail_tag_otp2(app, &score);
        break;
    default:
        furi_crash("Not a Test tag filter");
    }
    furi_string_cat_printf(app->text, "\n%s", scout_kb_filters[filter].test_text);
}

// The tags that pass and fail what this one did, "*" on those the MF3 filter may stop
static void filter_scout_scene_detail_tag_like(FilterScoutApp* app) {
    uint32_t passed = 0;
    uint32_t caught = 0;
    scout_tag_split(&app->tag, &passed, &caught);
    furi_string_reset(app->text);
    if(!(passed | caught)) {
        furi_string_printf(
            app->text,
            "No filter settled, so any tag would do. Test again.\n\n%s",
            scout_kb_like_text);
        return;
    }
    bool unsure = false;
    for(size_t i = 0; i < scout_kb_blanks_count; i++) {
        const ScoutBlank* blank = &scout_kb_blanks[i];
        if(!scout_kb_blank_behaves(blank, ScoutReaderIronLogic, passed, caught)) continue;
        furi_string_cat_str(app->text, blank->name);
        if(blank->alias) furi_string_cat_printf(app->text, " (%s)", blank->alias);
        furi_string_cat_str(app->text, blank->unsure ? "*\n" : "\n");
        unsure |= blank->unsure;
    }
    if(furi_string_empty(app->text)) {
        furi_string_set_str(app->text, "None of the tags this app knows.\n");
    }
    if(unsure) {
        furi_string_cat_printf(
            app->text, "* %s\n", scout_kb_readers[ScoutReaderIronLogic].unsure_text);
    }
    furi_string_cat_printf(app->text, "\n%s", scout_kb_like_text);
}

void filter_scout_scene_detail_on_enter(void* context) {
    FilterScoutApp* app = context;
    const uint32_t state =
        scene_manager_get_scene_state(app->scene_manager, FilterScoutSceneDetail);
    const uint32_t page = state & ~FILTER_SCOUT_PAGE_WITH_SCAN;
    const bool with_scan = state & FILTER_SCOUT_PAGE_WITH_SCAN;

    const char* title = "About";
    if(state & FILTER_SCOUT_PAGE_TAG) {
        const uint32_t tag_page = state & ~FILTER_SCOUT_PAGE_TAG;
        if(tag_page < ScoutFilterCount) {
            title = scout_kb_filters[tag_page].name;
            filter_scout_scene_detail_tag_filter(app, tag_page);
        } else {
            furi_check(tag_page == FilterScoutPageOther);
            title = "Looks like";
            filter_scout_scene_detail_tag_like(app);
        }
    } else if(state & FILTER_SCOUT_PAGE_BLANK) {
        const size_t index = state & ~FILTER_SCOUT_PAGE_BLANK;
        furi_check(index < scout_kb_blanks_count);
        title = scout_kb_blanks[index].name;
        filter_scout_scene_detail_blank(app, &scout_kb_blanks[index]);
    } else if(page < ScoutFilterCount) {
        title = scout_kb_filters[page].name;
        if(with_scan) {
            filter_scout_scene_detail_filter_scan(app, page);
        } else {
            furi_string_set_str(app->text, scout_kb_filters[page].text);
        }
    } else if(page == FilterScoutPageOther) {
        title = "Other commands";
        filter_scout_scene_detail_other(app);
    } else if(page < FilterScoutPageAbout) {
        title = "Which tag?";
        furi_string_set_str(app->text, scout_kb_readers[page - FilterScoutPageTags].tags_text);
    } else {
        furi_check(page == FilterScoutPageAbout);
        furi_string_printf(app->text, "Filter Scout %s\n\n%s", FAP_VERSION, scout_kb_about_text);
    }

    scout_text_set(app->text_view, title, furi_string_get_cstr(app->text));
    view_dispatcher_switch_to_view(app->view_dispatcher, FilterScoutViewText);
}

bool filter_scout_scene_detail_on_event(void* context, SceneManagerEvent event) {
    UNUSED(context);
    UNUSED(event);
    return false;
}

void filter_scout_scene_detail_on_exit(void* context) {
    UNUSED(context);
}
