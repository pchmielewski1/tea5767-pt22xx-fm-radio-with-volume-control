/**
 * @file app.c
 * @brief Flipper app entry, allocation, and teardown.
 */
#include "src/fred_fm/include/config.h"
#include "src/fred_fm/include/types.h"
#include "src/fred_fm/core/core.h"
#include "src/fred_fm/audio/audio.h"
#include "src/fred_fm/ui/ui.h"
#include "src/fred_fm/app/app.h"

#include <furi.h>
#include <gui/elements.h>
#include <notification/notification_messages.h>
#include "src/drivers/pam/PAM8406.h"
#ifdef ENABLE_RDS
#include "src/fred_fm/rds/rds.h"
#include "src/fred_fm/rds/capture.h"
#endif

/** Allocate GUI, views, timers; load SD state. */
FredFm* fred_fm_alloc() {
    FredFm* app = (FredFm*)malloc(sizeof(FredFm));
    if(!app) return NULL;
    memset(app, 0, sizeof(FredFm));

    fred_fm_app_exiting = false;
    rds_pipeline_stopping = false;

    pam8406_init();
    app->pam_initialized = true;

    app->gui = furi_record_open(RECORD_GUI);
    if(!app->gui) goto fail;

    state_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!state_mutex) goto fail;

#ifdef ENABLE_RDS
    rds_dsp_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    if(!rds_dsp_mutex) goto fail;
#endif

    fred_fm_presets_load();
    fred_fm_settings_load();

    app->view_dispatcher = view_dispatcher_alloc();
    if(!app->view_dispatcher) goto fail;
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    // Initialize submenu entries
    app->submenu = submenu_alloc();
    if(!app->submenu) goto fail;
    view_set_previous_callback(
        submenu_get_view(app->submenu), fred_fm_navigation_exit_callback);
    if(!fred_fm_submenu_rebuild(app)) goto fail;
    view_dispatcher_add_view(app->view_dispatcher, FredFmViewSubmenu, submenu_get_view(app->submenu));
    app->views_added_mask |= (uint8_t)(1U << FredFmViewSubmenu);

    // Initialize the variable item list for configuration
    app->variable_item_list_config = variable_item_list_alloc();
    if(!app->variable_item_list_config) goto fail;
    variable_item_list_reset(app->variable_item_list_config);

    // Add TEA5767 SNC toggle
    app->item_snc = variable_item_list_add(
        app->variable_item_list_config,
        "SNC",
        2,
        fred_fm_snc_change,
        app);
    if(!app->item_snc) goto fail;
    variable_item_set_current_value_index(app->item_snc, tea_snc_enabled ? 1 : 0);
    variable_item_set_current_value_text(app->item_snc, tea_snc_enabled ? "On" : "Off");

    // Add TEA5767 de-emphasis time constant
    app->item_deemph = variable_item_list_add(
        app->variable_item_list_config,
        "De-emph",
        2,
        fred_fm_deemph_change,
        app);
    if(!app->item_deemph) goto fail;
    variable_item_set_current_value_index(app->item_deemph, tea_deemph_75us ? 1 : 0);
    variable_item_set_current_value_text(app->item_deemph, tea_deemph_75us ? "75us" : "50us");

    // Add TEA5767 High Cut Control
    app->item_highcut = variable_item_list_add(
        app->variable_item_list_config,
        "HighCut",
        2,
        fred_fm_highcut_change,
        app);
    if(!app->item_highcut) goto fail;
    variable_item_set_current_value_index(app->item_highcut, tea_highcut_enabled ? 1 : 0);
    variable_item_set_current_value_text(app->item_highcut, tea_highcut_enabled ? "On" : "Off");

    // Add TEA5767 Force mono
    app->item_mono = variable_item_list_add(
        app->variable_item_list_config,
        "Mono",
        2,
        fred_fm_mono_change,
        app);
    if(!app->item_mono) goto fail;
    variable_item_set_current_value_index(app->item_mono, tea_force_mono_enabled ? 1 : 0);
    variable_item_set_current_value_text(app->item_mono, tea_force_mono_enabled ? "On" : "Off");

    // Keep backlight on while app runs
    app->item_backlight = variable_item_list_add(
        app->variable_item_list_config,
        "Backlight",
        2,
        fred_fm_backlight_change,
        app);
    if(!app->item_backlight) goto fail;
    variable_item_set_current_value_index(app->item_backlight, backlight_keep_on ? 1 : 0);
    variable_item_set_current_value_text(app->item_backlight, backlight_keep_on ? "On" : "Off");

#ifdef ENABLE_RDS
    app->item_rds = variable_item_list_add(
        app->variable_item_list_config,
        "RDS",
        2,
        fred_fm_rds_change,
        app);
    if(!app->item_rds) goto fail;
    variable_item_set_current_value_index(app->item_rds, rds_enabled ? 1 : 0);
    variable_item_set_current_value_text(app->item_rds, rds_enabled ? "On" : "Off");

    app->item_rds_debug = variable_item_list_add(
        app->variable_item_list_config,
        "RDS Debug",
        2,
        fred_fm_rds_debug_change,
        app);
    if(!app->item_rds_debug) goto fail;
    variable_item_set_current_value_index(app->item_rds_debug, rds_debug_enabled ? 1 : 0);
    variable_item_set_current_value_text(app->item_rds_debug, rds_debug_enabled ? "On" : "Off");
#endif

    // Add volume configuration
    app->item_volume = variable_item_list_add(app->variable_item_list_config,"Volume", COUNT_OF(volume_values),fred_fm_volume_change,app);
    if(!app->item_volume) goto fail;
    uint8_t volume_index = 0;
    variable_item_set_current_value_index(app->item_volume, volume_index);

    app->item_pt_chip = variable_item_list_add(
        app->variable_item_list_config,
        "PT Chip",
        COUNT_OF(pt_chip_values),
        fred_fm_pt_chip_change,
        app);
    if(!app->item_pt_chip) goto fail;
    uint8_t chip_index = 0;
    for(uint8_t i = 0; i < COUNT_OF(pt_chip_values); i++) {
        if(pt_chip_values[i] == pt_chip) {
            chip_index = i;
            break;
        }
    }
    variable_item_set_current_value_index(app->item_pt_chip, chip_index);
    variable_item_set_current_value_text(app->item_pt_chip, pt_chip_names[chip_index]);

    app->item_amp_power = variable_item_list_add(
        app->variable_item_list_config,
        "Amp Power",
        COUNT_OF(amp_power_names),
        fred_fm_amp_power_change,
        app);
    if(!app->item_amp_power) goto fail;
    variable_item_set_current_value_index(app->item_amp_power, amp_power_enabled ? 1 : 0);
    variable_item_set_current_value_text(app->item_amp_power, amp_power_enabled ? "On" : "Off");

    app->item_amp_mode = variable_item_list_add(
        app->variable_item_list_config,
        "Amp Mode",
        COUNT_OF(amp_mode_names),
        fred_fm_amp_mode_change,
        app);
    if(!app->item_amp_mode) goto fail;
    variable_item_set_current_value_index(app->item_amp_mode, amp_mode_class_d ? 1 : 0);
    variable_item_set_current_value_text(app->item_amp_mode, amp_mode_class_d ? "D" : "AB");

    view_set_previous_callback(variable_item_list_get_view(app->variable_item_list_config),fred_fm_navigation_submenu_callback);
    view_dispatcher_add_view(app->view_dispatcher,FredFmViewConfigure,variable_item_list_get_view(app->variable_item_list_config));
    app->views_added_mask |= (uint8_t)(1U << FredFmViewConfigure);

    // Initialize the Listen view
    app->listen_view = view_alloc();
    if(!app->listen_view) goto fail;
    view_set_draw_callback(app->listen_view, fred_fm_view_draw_callback);
    view_set_input_callback(app->listen_view, fred_fm_view_input_callback);
    view_set_previous_callback(app->listen_view, fred_fm_navigation_submenu_callback);
    view_set_context(app->listen_view, app);
    view_allocate_model(app->listen_view, ViewModelTypeLockFree, sizeof(FredFmViewModel));

    view_dispatcher_add_view(app->view_dispatcher, FredFmViewListen, app->listen_view);
    app->views_added_mask |= (uint8_t)(1U << FredFmViewListen);

#ifdef ENABLE_RDS
    app->constellation_view = view_alloc();
    if(!app->constellation_view) goto fail;
    view_set_draw_callback(app->constellation_view, fred_fm_constellation_view_draw_callback);
    view_set_input_callback(app->constellation_view, fred_fm_constellation_view_input_callback);
    view_set_previous_callback(
        app->constellation_view, fred_fm_navigation_submenu_callback);
    view_set_context(app->constellation_view, app);
    view_allocate_model(app->constellation_view, ViewModelTypeLockFree, sizeof(FredFmViewModel));
    view_dispatcher_add_view(app->view_dispatcher, FredFmViewConstellation, app->constellation_view);
    app->views_added_mask |= (uint8_t)(1U << FredFmViewConstellation);
#endif

    app->widget_about = widget_alloc();
    if(!app->widget_about) goto fail;
    widget_add_text_scroll_element(app->widget_about,0,0,128,64,
        "FReD FM\nVersion: " FRED_FM_UI_VERSION "\n---\nFlipper Radio Experimental Decoder\nFM + RDS Radio Board\nby pchmielewski1\n\n"
        "Left/Right (short) = Tune -/+ 0.1MHz\n"
        "Left/Right (hold) = Seek next/prev\n"
        "OK (short) = Mute audio\n"
        "OK (hold) = Save preset\n"
        "Up/Down (short) = Preset next/prev\n"
        "Up/Down (hold) = Volume\n\n"
        "Constellation view:\n"
        "Left/Right = Carrier offset -/+ 0.01Hz\n"
        "Up/Down = Preset next/prev\n"
        "OK = Save preset + offset\n"
        "OK (hold) = Dump RAW/meta\n\n"
        "Band: 76.0-108.0MHz\n\n"
#ifdef ENABLE_RDS
    "Config: SNC / De-emph / HighCut / Mono / Backlight / RDS / RDS Debug / Volume / PT / Amp\n"
#else
    "Config: SNC / De-emph / HighCut / Mono / Backlight / Volume / PT / Amp\n"
#endif
    "RDS offset is manual and saved per preset");
    view_set_previous_callback(widget_get_view(app->widget_about), fred_fm_navigation_submenu_callback);
    view_dispatcher_add_view(app->view_dispatcher, FredFmViewAbout, widget_get_view(app->widget_about));
    app->views_added_mask |= (uint8_t)(1U << FredFmViewAbout);

    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    if(!app->notifications) goto fail;

    if(!fred_fm_submenu_rebuild(app)) goto fail;

#ifdef ENABLE_RDS
    fred_fm_rds_pipeline_init();
#endif

    // Apply backlight policy after loading settings
    fred_fm_apply_backlight(app->notifications);

    // Refresh config UI based on loaded settings
    if(app->item_snc) {
        variable_item_set_current_value_index(app->item_snc, tea_snc_enabled ? 1 : 0);
        variable_item_set_current_value_text(app->item_snc, tea_snc_enabled ? "On" : "Off");
    }
    if(app->item_volume) {
        variable_item_set_current_value_index(app->item_volume, current_volume ? 1 : 0);
        variable_item_set_current_value_text(app->item_volume, current_volume ? "Muted" : "Un-Muted");
    }
    if(app->item_pt_chip) {
        uint8_t chip_index = 0;
        for(uint8_t i = 0; i < COUNT_OF(pt_chip_values); i++) {
            if(pt_chip_values[i] == pt_chip) {
                chip_index = i;
                break;
            }
        }
        variable_item_set_current_value_index(app->item_pt_chip, chip_index);
        variable_item_set_current_value_text(app->item_pt_chip, pt_chip_names[chip_index]);
    }
    if(app->item_amp_power) {
        variable_item_set_current_value_index(app->item_amp_power, amp_power_enabled ? 1 : 0);
        variable_item_set_current_value_text(app->item_amp_power, amp_power_enabled ? "On" : "Off");
    }
    if(app->item_amp_mode) {
        variable_item_set_current_value_index(app->item_amp_mode, amp_mode_class_d ? 1 : 0);
        variable_item_set_current_value_text(app->item_amp_mode, amp_mode_class_d ? "D" : "AB");
    }
    if(app->item_deemph) {
        variable_item_set_current_value_index(app->item_deemph, tea_deemph_75us ? 1 : 0);
        variable_item_set_current_value_text(app->item_deemph, tea_deemph_75us ? "75us" : "50us");
    }
    if(app->item_highcut) {
        variable_item_set_current_value_index(app->item_highcut, tea_highcut_enabled ? 1 : 0);
        variable_item_set_current_value_text(app->item_highcut, tea_highcut_enabled ? "On" : "Off");
    }
    if(app->item_mono) {
        variable_item_set_current_value_index(app->item_mono, tea_force_mono_enabled ? 1 : 0);
        variable_item_set_current_value_text(app->item_mono, tea_force_mono_enabled ? "On" : "Off");
    }
    if(app->item_backlight) {
        variable_item_set_current_value_index(app->item_backlight, backlight_keep_on ? 1 : 0);
        variable_item_set_current_value_text(app->item_backlight, backlight_keep_on ? "On" : "Off");
    }
#ifdef ENABLE_RDS
    if(app->item_rds) {
        variable_item_set_current_value_index(app->item_rds, rds_enabled ? 1 : 0);
        variable_item_set_current_value_text(app->item_rds, rds_enabled ? "On" : "Off");
    }
    if(app->item_rds_debug) {
        variable_item_set_current_value_index(app->item_rds_debug, rds_debug_enabled ? 1 : 0);
        variable_item_set_current_value_text(app->item_rds_debug, rds_debug_enabled ? "On" : "Off");
    }
#endif

    // Give PT controllers time to settle after power-on before touching I2C.
    furi_delay_ms(200);
    (void)fred_fm_pt_refresh_state(true);
    fred_fm_apply_audio_output_state();

    // Periodic tick bound to ViewDispatcher's event loop (runs on the main app
    // thread and stops synchronously when view_dispatcher_run() exits).
    app->tick_timer = furi_event_loop_timer_alloc(
        view_dispatcher_get_event_loop(app->view_dispatcher),
        fred_fm_tick_callback,
        FuriEventLoopTimerTypePeriodic,
        app);
    if(!app->tick_timer) goto fail;
    furi_event_loop_timer_start(app->tick_timer, furi_ms_to_ticks(100));

    view_dispatcher_switch_to_view(app->view_dispatcher, FredFmViewSubmenu);
    return app;

fail:
    fred_fm_free(app);
    return NULL;
}

/**
 * Single deterministic shutdown path for normal exit, FuriSignalExit, and
 * allocation failure.
 *
 * Order:
 *  1) Set exit flags and free the event-loop tick timer.
 *  2) Stop RDS hardware producer (TIM1 -> ADC1 -> DMA1_CH1 -> ISR).
 *  3) Stop and join RdsDspWorker thread.
 *  4) Stop and join RdsCaptureWrite thread, then release capture resources.
 *  5) Mute PT22xx and shut down PAM8406.
 *  6) Restore backlight and close NOTIFICATION record.
 *  7) Remove views, free ViewDispatcher (synchronizing with GuiSrv via
 *     gui_remove_view_port), then free View instances and close GUI record.
 *  8) Free mutexes and the FredFm struct.
 */
void fred_fm_free(FredFm* app) {
    if(!app) return;

    FURI_LOG_I(TAG, "free: enter");

    fred_fm_app_exiting = true;
    rds_pipeline_stopping = true;

    /* Phase 1: stop and free the event-loop tick timer before freeing
     * view_dispatcher. Because it runs on view_dispatcher's event loop,
     * fred_fm_tick_callback cannot be running once view_dispatcher_run()
     * has returned (or before it starts on alloc failure). */
    if(app->tick_timer) {
        furi_event_loop_timer_stop(app->tick_timer);
        furi_event_loop_timer_free(app->tick_timer);
        app->tick_timer = NULL;
    }

#ifdef ENABLE_RDS
    rds_constellation_view_active = false;
    fred_fm_rds_worker_set_active(false);

    /* Phase 2: stop hardware producer FIRST (TIM1 -> ADC1 -> DMA1_CH1 -> ISR). */
    fred_fm_rds_adc_stop();

    /* Phase 3: stop and join the DSP worker thread. */
    fred_fm_rds_dsp_worker_stop();

    /* Phase 4: stop and join the capture writer thread, then ensure any
     * remaining capture resources (file, storage record, ring) are freed. */
    fred_fm_rds_capture_writer_stop();
    fred_fm_rds_capture_abort_cleanup();
#endif

    /* Phase 5: mute PT22xx and power down PAM8406. */
    if(app->pam_initialized) {
        fred_fm_audio_shutdown();
        app->pam_initialized = false;
    }

    /* Phase 6: restore backlight and close NOTIFICATION record. */
    if(app->notifications) {
        notification_message(app->notifications, &sequence_display_backlight_enforce_auto);
        furi_record_close(RECORD_NOTIFICATION);
        app->notifications = NULL;
    }

    /* Phase 7: remove registered views, free ViewDispatcher BEFORE freeing
     * individual views (gui_remove_view_port waits for any in-flight GuiSrv
     * draw callback to return), then free views and close RECORD_GUI. */
    if(app->view_dispatcher) {
        if(app->views_added_mask & (uint8_t)(1U << FredFmViewAbout)) {
            view_dispatcher_remove_view(app->view_dispatcher, FredFmViewAbout);
        }
        if(app->views_added_mask & (uint8_t)(1U << FredFmViewListen)) {
            view_dispatcher_remove_view(app->view_dispatcher, FredFmViewListen);
        }
#ifdef ENABLE_RDS
        if(app->views_added_mask & (uint8_t)(1U << FredFmViewConstellation)) {
            view_dispatcher_remove_view(app->view_dispatcher, FredFmViewConstellation);
        }
#endif
        if(app->views_added_mask & (uint8_t)(1U << FredFmViewConfigure)) {
            view_dispatcher_remove_view(app->view_dispatcher, FredFmViewConfigure);
        }
        if(app->views_added_mask & (uint8_t)(1U << FredFmViewSubmenu)) {
            view_dispatcher_remove_view(app->view_dispatcher, FredFmViewSubmenu);
        }
        app->views_added_mask = 0;

        view_dispatcher_free(app->view_dispatcher);
        app->view_dispatcher = NULL;
    }

    if(app->widget_about) {
        widget_free(app->widget_about);
        app->widget_about = NULL;
    }
    if(app->listen_view) {
        view_free(app->listen_view);
        app->listen_view = NULL;
    }
#ifdef ENABLE_RDS
    if(app->constellation_view) {
        view_free(app->constellation_view);
        app->constellation_view = NULL;
    }
#endif
    if(app->variable_item_list_config) {
        variable_item_list_free(app->variable_item_list_config);
        app->variable_item_list_config = NULL;
    }
    if(app->submenu) {
        submenu_free(app->submenu);
        app->submenu = NULL;
    }

    if(app->gui) {
        furi_record_close(RECORD_GUI);
        app->gui = NULL;
    }

    /* Phase 8: free mutexes — every ISR, timer, worker, and GUI callback has
     * now completed and been detached. */
#ifdef ENABLE_RDS
    if(rds_dsp_mutex) {
        furi_mutex_free(rds_dsp_mutex);
        rds_dsp_mutex = NULL;
    }
#endif
    if(state_mutex) {
        furi_mutex_free(state_mutex);
        state_mutex = NULL;
    }

    /* Phase 9: free app struct. */
    free(app);
    FURI_LOG_I(TAG, "free: done");
}

/** Flipper app entry — runs view dispatcher then @ref fred_fm_free. */
int32_t fred_fm_app(void* p) {
    UNUSED(p);

    FredFm* app = fred_fm_alloc();
    if(!app) {
        FURI_LOG_E(TAG, "App allocation failed");
        return -1;
    }
    view_dispatcher_run(app->view_dispatcher);

    fred_fm_free(app);
    return 0;
}
