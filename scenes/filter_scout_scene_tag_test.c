#include "../filter_scout_i.h"

// Test tag's live screen: waits for a tag, runs the filters on it, then waits for OK.
// Scene state: the tester's state at the last tick, to notify once per change

// The chips: filled when the filter caught the tag, "?" until it is tested and settled
static void filter_scout_scene_tag_test_refresh(
    FilterScoutApp* app,
    ScoutTesterState state,
    uint32_t tested) {
    ScoutScanStatus status = {.state = ScoutScanStateWaiting};
    if(state == ScoutTesterTesting) status.state = ScoutScanStateTalking;
    if(state == ScoutTesterDone) status.state = ScoutScanStateDone;
    for(size_t i = 0; i < ScoutFilterCount; i++) {
        if(!(tested & SCOUT_FILTER_BIT(i))) continue;
        const ScoutTagScore score = scout_tag_score(&app->tag, i);
        if(score.outcome == ScoutTagUnknown) continue;
        status.watched |= SCOUT_FILTER_BIT(i);
        status.hits[i] = score.outcome != ScoutTagPass;
    }
    scout_scan_update(app->scan, &status, app->phase);
}

static void filter_scout_scene_tag_test_start(FilterScoutApp* app) {
    scout_scan_set_tag(app->scan, "");
    scene_manager_set_scene_state(app->scene_manager, FilterScoutSceneTagTest, ScoutTesterWaiting);
    app->phase = 0;
    scout_tester_start(app->tester, &app->tag);
    notification_message(app->notifications, &sequence_blink_start_cyan);
    filter_scout_scene_tag_test_refresh(app, ScoutTesterWaiting, 0);
}

// What changed since the last tick: the tag found, the test done, or the chip refused. False
// once it left the scene
static bool filter_scout_scene_tag_test_changed(FilterScoutApp* app, ScoutTesterState state) {
    const uint32_t last =
        scene_manager_get_scene_state(app->scene_manager, FilterScoutSceneTagTest);
    if(state == last) return true;
    scene_manager_set_scene_state(app->scene_manager, FilterScoutSceneTagTest, state);

    if(state == ScoutTesterBusy || state == ScoutTesterError) {
        notification_message(app->notifications, &sequence_blink_stop);
        filter_scout_error_dialog(
            app,
            "Can't test",
            state == ScoutTesterBusy ? FILTER_SCOUT_NFC_BUSY : "NFC error.\nTry again.");
        scene_manager_previous_scene(app->scene_manager);
        return false;
    }
    if(state == ScoutTesterTesting) {
        char uid[SCOUT_TAG_UID_TEXT_MAX];
        scout_tag_uid_format(&app->tag.card, uid, sizeof(uid));
        scout_scan_set_tag(app->scan, uid);
        notification_message(app->notifications, &sequence_single_vibro);
    } else if(state == ScoutTesterDone) {
        notification_message(app->notifications, &sequence_blink_stop);
        notification_message(app->notifications, &sequence_double_vibro);
    }
    return true;
}

static void filter_scout_scene_tag_test_tick(FilterScoutApp* app) {
    uint32_t tested = 0;
    const ScoutTesterState state = scout_tester_state(app->tester, &tested);
    if(!filter_scout_scene_tag_test_changed(app, state)) return;
    app->phase++;
    filter_scout_scene_tag_test_refresh(app, state, tested);
}

static bool filter_scout_scene_tag_test_done(FilterScoutApp* app) {
    return scout_tester_state(app->tester, NULL) == ScoutTesterDone;
}

void filter_scout_scene_tag_test_on_enter(void* context) {
    FilterScoutApp* app = context;
    app->tester = scout_tester_alloc();
    filter_scout_scene_tag_test_start(app);
    view_dispatcher_switch_to_view(app->view_dispatcher, FilterScoutViewScan);
}

bool filter_scout_scene_tag_test_on_event(void* context, SceneManagerEvent event) {
    FilterScoutApp* app = context;
    if(event.type == SceneManagerEventTypeTick) {
        filter_scout_scene_tag_test_tick(app);
        return true;
    }
    if(event.type != SceneManagerEventTypeCustom) return false;
    // OK and Left do nothing until the test ends; Back cuts it short
    if(!filter_scout_scene_tag_test_done(app)) return true;
    if(event.event == SCOUT_SCAN_EVENT_DONE) {
        // Results open on the first row; the switch drops the test, so Back goes home
        scene_manager_set_scene_state(app->scene_manager, FilterScoutSceneTagResults, 0);
        scene_manager_search_and_switch_to_another_scene(
            app->scene_manager, FilterScoutSceneTagResults);
        return true;
    }
    if(event.event == SCOUT_SCAN_EVENT_AGAIN) {
        filter_scout_scene_tag_test_start(app);
        return true;
    }
    return false;
}

void filter_scout_scene_tag_test_on_exit(void* context) {
    FilterScoutApp* app = context;
    scout_tester_free(app->tester);
    app->tester = NULL;
    notification_message(app->notifications, &sequence_blink_stop);
}
