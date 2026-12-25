/**
 * @file rds.c
 * @brief RDS decode pipeline, DSP worker, and runtime toggles.
 */
#include "src/fred_fm/include/config.h"
#include "src/fred_fm/include/types.h"
#include "src/fred_fm/core/core.h"
#include "src/fred_fm/rds/rds.h"
#include "src/fred_fm/rds/capture.h"
#include "src/fred_fm/ui/ui.h"

#include <furi.h>
#include <string.h>
#include "src/drivers/rds/RDSCore.h"
#include "src/drivers/rds/RDSDsp.h"
#include "src/drivers/rds/RDSAcquisition.h"


#ifdef ENABLE_RDS

FuriMutex* rds_ctrl_mutex = NULL;

/* Lock-free control plane: UI/tick post requests; RdsDspWorker applies them
 * between ADC blocks. The DSP hot path never takes a mutex. */
static volatile uint32_t rds_dsp_req_flags = 0U;
static volatile int16_t rds_dsp_pending_offset_centihz = 0;
static volatile bool rds_dsp_refresh_rate_force = false;
static volatile bool rds_dsp_pause_requested = false;
static volatile bool rds_dsp_paused = false;
static volatile RdsSyncState rds_sync_published = RdsSyncStateSearch;

void fred_fm_rds_refresh_runtime_sample_rate(bool force_reset);

static void fred_fm_rds_ctrl_lock(void) {
    if(rds_ctrl_mutex) {
        (void)furi_mutex_acquire(rds_ctrl_mutex, FuriWaitForever);
    }
}

static void fred_fm_rds_ctrl_unlock(void) {
    if(rds_ctrl_mutex) {
        (void)furi_mutex_release(rds_ctrl_mutex);
    }
}

static void fred_fm_rds_dsp_wake(void) {
    FuriThreadId id = rds_dsp_worker_thread_id;
    if(id) {
        furi_thread_flags_set(id, RDS_DSP_WORKER_FLAG_TICK);
    }
}

static void fred_fm_rds_bind_worker_notify(void) {
    rds_acquisition_set_worker_notify(
        &rds_acquisition, rds_dsp_worker_thread_id, RDS_DSP_WORKER_FLAG_TICK);
}

static void fred_fm_rds_dsp_post(uint32_t flags) {
    FURI_CRITICAL_ENTER();
    rds_dsp_req_flags |= flags;
    FURI_CRITICAL_EXIT();
    fred_fm_rds_dsp_wake();
}

static void fred_fm_rds_dsp_pause(void) {
    if(!rds_dsp_worker_thread) {
        rds_dsp_paused = true;
        return;
    }

    rds_dsp_pause_requested = true;
    __DMB();
    fred_fm_rds_dsp_wake();
    while(rds_dsp_worker_thread && !rds_dsp_paused) {
        furi_delay_tick(1);
    }
}

static void fred_fm_rds_dsp_resume(void) {
    rds_dsp_paused = false;
    rds_dsp_pause_requested = false;
    __DMB();
    fred_fm_rds_dsp_wake();
}

/** Apply UI/tick requests on the DSP worker between blocks. */
static void fred_fm_rds_dsp_apply_requests(void) {
    uint32_t req;
    int16_t offset_centihz;
    bool force_rate;

    FURI_CRITICAL_ENTER();
    req = rds_dsp_req_flags;
    rds_dsp_req_flags = 0U;
    offset_centihz = rds_dsp_pending_offset_centihz;
    force_rate = rds_dsp_refresh_rate_force;
    rds_dsp_refresh_rate_force = false;
    FURI_CRITICAL_EXIT();

    if(req == 0U) {
        return;
    }

    if(req & RDS_DSP_REQ_OFFSET) {
        rds_dsp_set_manual_carrier_offset_centihz(&rds_dsp, offset_centihz);
    }
    if(req & RDS_DSP_REQ_REFRESH_RATE) {
        fred_fm_rds_refresh_runtime_sample_rate(force_rate);
        rds_dsp_set_symbol_callback(&rds_dsp, fred_fm_rds_symbol_callback, NULL);
        rds_dsp_set_manual_carrier_offset_centihz(&rds_dsp, rds_carrier_offset_centihz);
    }
    if(req & RDS_DSP_REQ_RESET) {
        rds_core_set_tick_ms(&rds_core, furi_get_tick());
        rds_core_reset(&rds_core);
        rds_dsp_reset(&rds_dsp);
        rds_dsp_set_symbol_callback(&rds_dsp, fred_fm_rds_symbol_callback, NULL);
        rds_dsp_set_manual_carrier_offset_centihz(&rds_dsp, rds_carrier_offset_centihz);
    }
    if(req & RDS_DSP_REQ_RESTART_SYNC) {
        rds_core_set_tick_ms(&rds_core, furi_get_tick());
        rds_core_restart_sync(&rds_core);
    }
    if(req & RDS_DSP_REQ_ACQ_RESET) {
        rds_acquisition_reset(&rds_acquisition);
    }
}

static void fred_fm_rds_init_decoder_state(void) {
    rds_core_set_tick_ms(&rds_core, furi_get_tick());
    rds_core_reset(&rds_core);
    rds_dsp_init(&rds_dsp, RDS_ACQ_TARGET_SAMPLE_RATE_HZ);
    rds_dsp_set_symbol_callback(&rds_dsp, fred_fm_rds_symbol_callback, NULL);
    rds_dsp_set_manual_carrier_offset_centihz(&rds_dsp, rds_carrier_offset_centihz);
    rds_runtime_sample_rate_hz = RDS_ACQ_TARGET_SAMPLE_RATE_HZ;

    rds_acquisition_init(
        &rds_acquisition,
        rds_adc_pin,
        rds_adc_channel,
        RDS_ADC_FIXED_MIDPOINT,
        fred_fm_rds_acquisition_block_callback,
        NULL);
    rds_acquisition_set_realtime_block_callback(
        &rds_acquisition,
        fred_fm_rds_acquisition_realtime_block_callback,
        NULL);
    fred_fm_rds_bind_worker_notify();
}

/** Reset acquisition stats after tune or pipeline restart. */
void fred_fm_rds_runtime_reset(void) {
    fred_fm_rds_dsp_post(RDS_DSP_REQ_ACQ_RESET);
}

/** Initialize RDS decoder/DSP/acquisition structures and spawn idle worker threads. */
void fred_fm_rds_pipeline_init(void) {
    if(!rds_ctrl_mutex) {
        rds_ctrl_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    }

    rds_dsp_req_flags = 0U;
    rds_dsp_pause_requested = false;
    rds_dsp_paused = false;
    fred_fm_rds_init_decoder_state();

    if(!fred_fm_rds_capture_writer_start()) {
        FURI_LOG_E(TAG, "Failed to start RDS capture writer");
    }
    fred_fm_rds_dsp_worker_start();

    fred_fm_rds_clear_station_name();
    fred_fm_rds_constellation_clear_history();
}

/** Init decoder, ADC/DMA, and capture writer (control thread only). */
void fred_fm_rds_pipeline_start(void) {
    fred_fm_rds_dsp_pause();
    rds_acquisition_stop(&rds_acquisition);
    fred_fm_rds_init_decoder_state();

    if(!rds_acquisition_start(&rds_acquisition)) {
        FURI_LOG_E(TAG, "Failed to start RDS acquisition");
    }
    fred_fm_rds_bind_worker_notify();

    if(!fred_fm_rds_capture_writer_start()) {
        FURI_LOG_E(TAG, "Failed to start RDS capture writer");
    }
    fred_fm_rds_dsp_worker_start();

    fred_fm_rds_clear_station_name();
    fred_fm_rds_constellation_clear_history();
    fred_fm_rds_dsp_resume();
}

/** True when RDS decode or RDS Debug is enabled. */
bool fred_fm_rds_pipeline_enabled(void) {
    return rds_enabled || rds_debug_enabled;
}

/** Enable or idle the DSP worker; DMA ISR wakes it while acquisition runs. */
void fred_fm_rds_worker_set_active(bool active) {
    rds_dsp_worker_active = active;
    if(active) {
        fred_fm_rds_dsp_wake();
    }
}

/** Start/stop RDS pipeline when user toggles RDS or RDS Debug (control thread). */
void fred_fm_rds_apply_runtime_state(bool reset_decoder) {
    if(fred_fm_app_exiting) return;

    fred_fm_rds_ctrl_lock();
    if(fred_fm_app_exiting) {
        fred_fm_rds_ctrl_unlock();
        return;
    }

    RdsAcquisitionStats stats;
    rds_acquisition_get_stats(&rds_acquisition, &stats);

    if(fred_fm_rds_pipeline_enabled() && tea_i2c_ready) {
        if(!stats.running) {
            fred_fm_rds_pipeline_start();
        } else if(reset_decoder) {
            fred_fm_rds_clear_station_name();
            fred_fm_rds_dsp_post(RDS_DSP_REQ_RESET);
        }
        fred_fm_rds_worker_set_active(true);
    } else {
        /* Halt the hardware producer first, then wait until the DSP worker is
         * between blocks. No per-block mutex is required. */
        rds_pipeline_stopping = true;
        fred_fm_rds_worker_set_active(false);
        fred_fm_rds_adc_stop();
        fred_fm_rds_dsp_pause();
        fred_fm_rds_capture_stop();
        if(reset_decoder) {
            fred_fm_rds_clear_station_name();
        }
        fred_fm_rds_dsp_resume();
        rds_pipeline_stopping = false;
    }

    fred_fm_rds_ctrl_unlock();
}


/** Clear displayed PS name and reset sync indicator. */
void fred_fm_rds_clear_station_name(void) {
    fred_fm_state_lock();
    memset(rds_ps_display, 0, sizeof(rds_ps_display));
    rds_sync_display = RdsSyncStateSearch;
    fred_fm_state_unlock();
    rds_sync_published = RdsSyncStateSearch;
}

void fred_fm_rds_constellation_clear_history_locked(void) {
    rds_constellation_history_count = 0U;
    rds_constellation_history_write_index = 0U;
}

void fred_fm_rds_constellation_clear_history(void) {
    FURI_CRITICAL_ENTER();
    fred_fm_rds_constellation_clear_history_locked();
    FURI_CRITICAL_EXIT();
}

/** RDS symbol hook — records I/Q samples for constellation view. */
void fred_fm_rds_symbol_callback(
    void* context,
    int32_t symbol_i,
    int32_t symbol_q,
    uint32_t confidence_q16) {
    UNUSED(context);
    UNUSED(confidence_q16);

    if(!rds_debug_enabled || !rds_constellation_view_active) {
        return;
    }

    FURI_CRITICAL_ENTER();
    const uint8_t wr = rds_constellation_history_write_index;
    rds_constellation_i_history[wr] = symbol_i;
    rds_constellation_q_history[wr] = symbol_q;
    rds_constellation_history_write_index = (uint8_t)((wr + 1U) % RDS_CONSTELLATION_HISTORY_LEN);
    if(rds_constellation_history_count < RDS_CONSTELLATION_HISTORY_LEN) {
        rds_constellation_history_count++;
    }
    FURI_CRITICAL_EXIT();
}

/** Manual carrier offset in centihertz (constellation view). */
int16_t fred_fm_rds_get_manual_offset_centihz(void) {
    int16_t offset_centihz;
    fred_fm_state_lock();
    offset_centihz = rds_carrier_offset_centihz;
    fred_fm_state_unlock();
    return offset_centihz;
}

/** Set manual carrier offset; DSP worker applies it between blocks. */
void fred_fm_rds_set_manual_offset_centihz(int16_t offset_centihz) {
    offset_centihz = fred_fm_clamp_manual_offset_centihz(offset_centihz);

    fred_fm_state_lock();
    rds_carrier_offset_centihz = offset_centihz;
    fred_fm_state_unlock();

    FURI_CRITICAL_ENTER();
    rds_dsp_pending_offset_centihz = offset_centihz;
    FURI_CRITICAL_EXIT();
    fred_fm_rds_dsp_post(RDS_DSP_REQ_OFFSET);
}

/** Load offset from matching preset, or zero if not preset. */
void fred_fm_rds_sync_offset_from_current_frequency(void) {
    uint32_t freq_10khz = fred_fm_normalize_preset_freq_10khz(fred_fm_get_current_freq_10khz());
    int16_t offset_centihz = 0;
    bool preset_found = false;

    fred_fm_state_lock();
    for(uint8_t i = 0; i < preset_count; i++) {
        if(preset_freq_10khz[i] == freq_10khz) {
            preset_index = i;
            offset_centihz = preset_carrier_offset_centihz[i];
            preset_found = true;
            break;
        }
    }
    fred_fm_state_unlock();

    fred_fm_rds_set_manual_offset_centihz(preset_found ? offset_centihz : 0);
}

/** Copy decoder sync state into UI-safe snapshot. Worker thread only. */
void fred_fm_rds_update_ui_snapshot(void) {
    RdsSyncState sync_state = rds_core.sync_state;
    if(sync_state == rds_sync_published) {
        return;
    }

    fred_fm_state_lock();
    rds_sync_display = sync_state;
    fred_fm_state_unlock();
    rds_sync_published = sync_state;
}

/** Pick DSP sample rate from acquisition stats or default. */
uint32_t fred_fm_rds_select_runtime_sample_rate(const RdsAcquisitionStats* stats) {
    if(!stats) {
        return 0U;
    }

    if(stats->configured_sample_rate_hz != 0U) {
        return stats->configured_sample_rate_hz;
    }

    return RDS_DECODE_SAMPLE_RATE_HZ;
}

/** Re-init DSP when observed ADC rate changes. Worker thread only. */
void fred_fm_rds_refresh_runtime_sample_rate(bool force_reset) {
    RdsAcquisitionStats stats;
    rds_acquisition_get_stats(&rds_acquisition, &stats);

    uint32_t next_rate_hz = fred_fm_rds_select_runtime_sample_rate(&stats);
    if(next_rate_hz == 0U) {
        return;
    }

    if(!force_reset && rds_runtime_sample_rate_hz == next_rate_hz) {
        return;
    }

    rds_runtime_sample_rate_hz = next_rate_hz;
    rds_dsp_init(&rds_dsp, next_rate_hz);
    rds_dsp_set_symbol_callback(&rds_dsp, fred_fm_rds_symbol_callback, NULL);
    rds_dsp_set_manual_carrier_offset_centihz(&rds_dsp, rds_carrier_offset_centihz);
}

/** Short sync-state label for the Listen screen. */
const char* fred_fm_rds_sync_short_text(RdsSyncState state) {
    switch(state) {
    case RdsSyncStateSearch:
        return "srch";
    case RdsSyncStatePreSync:
        return "pre";
    case RdsSyncStateSync:
        return "syn";
    case RdsSyncStateLost:
        return "lost";
    default:
        return "?";
    }
}

/** After tune/seek: post decoder reset requests for the DSP worker. */
void fred_fm_rds_on_tuned_frequency_changed(void) {
    fred_fm_rds_clear_station_name();
    fred_fm_rds_constellation_clear_history();
    if(fred_fm_rds_pipeline_enabled()) {
        fred_fm_rds_sync_offset_from_current_frequency();
        FURI_CRITICAL_ENTER();
        rds_dsp_refresh_rate_force = true;
        FURI_CRITICAL_EXIT();
        fred_fm_rds_dsp_post(
            RDS_DSP_REQ_RESTART_SYNC | RDS_DSP_REQ_REFRESH_RATE | RDS_DSP_REQ_ACQ_RESET);
    }
    fred_fm_settings_mark_dirty();
}

/** Drain decoder events (PS updates). DSP worker thread only. */
void fred_fm_rds_process_events(void) {
    RdsEvent event;
    bool ps_updated = false;
    char ps_local[RDS_PS_LEN + 1U];
    RdsSyncState sync_state;

    rds_core_set_tick_ms(&rds_core, furi_get_tick());

    while(rds_core_pop_event(&rds_core, &event)) {
        if(event.type == RdsEventTypePsUpdated) {
            memcpy(ps_local, event.ps, RDS_PS_LEN);
            ps_local[RDS_PS_LEN] = '\0';
            ps_updated = true;
        }
    }

    sync_state = rds_core.sync_state;
    if(!ps_updated && sync_state == rds_sync_published) {
        return;
    }

    fred_fm_state_lock();
    if(ps_updated) {
        memcpy(rds_ps_display, ps_local, sizeof(ps_local));
    }
    rds_sync_display = sync_state;
    fred_fm_state_unlock();
    rds_sync_published = sync_state;
}

/** Per-block ADC handler: optional capture, else RDS DSP. No mutex on this path. */
void fred_fm_rds_process_adc_block(const uint16_t* samples, size_t count, uint16_t adc_midpoint) {
    if(fred_fm_app_exiting || rds_pipeline_stopping || !rds_dsp_worker_active) return;

#if ENABLE_ADC_CAPTURE
    if(rds_capture_requested && !rds_capture_active) {
        rds_capture_requested = false;
        fred_fm_rds_capture_start();
    }

    if(rds_capture_active) {
        fred_fm_rds_capture_write_block(samples, count);
        return;
    }
#endif

    if(fred_fm_rds_pipeline_enabled()) {
        rds_core_set_tick_ms(&rds_core, furi_get_tick());
        rds_dsp_process_u16_samples(&rds_dsp, &rds_core, samples, count, adc_midpoint);
    }
}

/** Deferred acquisition callback (same path as realtime ISR). */
void fred_fm_rds_acquisition_block_callback(
    const uint16_t* samples,
    size_t count,
    uint16_t adc_midpoint,
    void* context) {
    UNUSED(context);
    if(fred_fm_app_exiting || rds_pipeline_stopping) return;
    fred_fm_rds_process_adc_block(samples, count, adc_midpoint);
}


/** Stop ADC/DMA acquisition. */
void fred_fm_rds_adc_stop(void) {
    rds_acquisition_stop(&rds_acquisition);
}

/** Background thread: SD capture drain and periodic acquisition block drain. */
int32_t fred_fm_rds_dsp_worker(void* context) {
    UNUSED(context);
    for(;;) {
        if(fred_fm_app_exiting) {
            break;
        }

        if(rds_dsp_pause_requested) {
            rds_dsp_paused = true;
            __DMB();
            while(rds_dsp_pause_requested && !fred_fm_app_exiting) {
                uint32_t pause_flags = furi_thread_flags_wait(
                    RDS_DSP_WORKER_FLAG_TICK | RDS_DSP_WORKER_FLAG_STOP,
                    FuriFlagWaitAny,
                    FuriWaitForever);
                if((pause_flags & FuriFlagError) == 0U &&
                   (pause_flags & RDS_DSP_WORKER_FLAG_STOP) != 0U) {
                    rds_dsp_paused = false;
                    return 0;
                }
            }
            rds_dsp_paused = false;
            continue;
        }

        uint32_t flags = furi_thread_flags_wait(
            RDS_DSP_WORKER_FLAG_TICK | RDS_DSP_WORKER_FLAG_STOP,
            FuriFlagWaitAny,
            FuriWaitForever);
        if((flags & FuriFlagError) != 0U) {
            continue;
        } else if((flags & RDS_DSP_WORKER_FLAG_STOP) != 0U) {
            break;
        }

        if(fred_fm_app_exiting) {
            break;
        }

        fred_fm_rds_dsp_apply_requests();

        if(rds_pipeline_stopping || !rds_dsp_worker_active) {
            continue;
        }

#if ENABLE_ADC_CAPTURE
        fred_fm_rds_capture_flush_to_sd();

        if(rds_capture_active) {
            continue;
        }
        if(!fred_fm_rds_pipeline_enabled() && !rds_capture_active && !rds_capture_requested) {
            continue;
        }
#else
        if(!fred_fm_rds_pipeline_enabled()) {
            continue;
        }
#endif

        /* Coalesce backlog ticks so RDS keeps up off the hot path. */
        if(fred_fm_app_exiting || rds_pipeline_stopping) {
            continue;
        }
        rds_acquisition_on_timer_tick(&rds_acquisition, true);
        fred_fm_rds_process_events();
    }
    rds_dsp_paused = true;
    return 0;
}

/** Spawn the RDS DSP / capture worker thread. */
void fred_fm_rds_dsp_worker_start(void) {
    if(rds_dsp_worker_thread) {
        fred_fm_rds_bind_worker_notify();
        return;
    }
    rds_dsp_worker_thread =
        furi_thread_alloc_ex("RdsDspWorker", RDS_DSP_WORKER_STACK_SIZE, fred_fm_rds_dsp_worker, NULL);
    if(!rds_dsp_worker_thread) return;
    furi_thread_set_priority(rds_dsp_worker_thread, FuriThreadPriorityLow);
    furi_thread_start(rds_dsp_worker_thread);
    rds_dsp_worker_thread_id = furi_thread_get_id(rds_dsp_worker_thread);
    fred_fm_rds_bind_worker_notify();
}

/** Stop, join, and free the RDS DSP worker thread. */
void fred_fm_rds_dsp_worker_stop(void) {
    if(!rds_dsp_worker_thread) return;

    rds_dsp_worker_active = false;
    rds_dsp_pause_requested = false;
    rds_acquisition_set_worker_notify(&rds_acquisition, NULL, 0U);
    FuriThreadId dsp_wid = rds_dsp_worker_thread_id;
    if(!dsp_wid) {
        dsp_wid = furi_thread_get_id(rds_dsp_worker_thread);
    }
    rds_dsp_worker_thread_id = NULL;
    if(dsp_wid) {
        furi_thread_flags_set(dsp_wid, RDS_DSP_WORKER_FLAG_STOP);
    }
    furi_thread_join(rds_dsp_worker_thread);
    furi_thread_free(rds_dsp_worker_thread);
    rds_dsp_worker_thread = NULL;
    rds_dsp_paused = false;
}

/** Config: RDS decode on/off. */
void fred_fm_rds_change(VariableItem* item) {
    UNUSED(variable_item_get_context(item));
    uint8_t index = variable_item_get_current_value_index(item);
    rds_enabled = (index != 0);
    variable_item_set_current_value_text(item, rds_enabled ? "On" : "Off");

    fred_fm_rds_apply_runtime_state(true);
    fred_fm_settings_mark_dirty();
    fred_fm_settings_save();
}

/** Config: RDS Debug (constellation + capture menu). */
void fred_fm_rds_debug_change(VariableItem* item) {
    FredFm* app = variable_item_get_context(item);
    uint8_t index = variable_item_get_current_value_index(item);
    rds_debug_enabled = (index != 0);
    variable_item_set_current_value_text(item, rds_debug_enabled ? "On" : "Off");

    fred_fm_rds_apply_runtime_state(false);
    if(app && !fred_fm_submenu_rebuild(app)) {
        FURI_LOG_W(TAG, "Failed to rebuild submenu after RDS Debug change");
    }

    fred_fm_settings_mark_dirty();
    fred_fm_settings_save();
}

#endif
