/*
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2026, Intel Corporation
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */


/**
 * @file dpll_manager.c
 * @brief Timing Manager Application
 * 
 * This application:
 * 1. Accepts local and remote ptp4l pid files as command line arguments
 * 2. Communicates directly with ptp4l using PMC interface
 * 3. Subscribes to receive GM state info, clock parameters, and phase offset
 * 4. Logs phase offset warnings when > 5 nsec
 * 5. Forwards clock parameters to all remote ptp4l processes
 * 6. Monitors DPLL state and selects clock parameter source based on connected pin:
 *    - REF4P/REF4N (GNSS) -> get_gnss_parameters()
 *    - REF0P/REF0N (SyncE) -> get_synce_parameters()
 *    - Holdover state -> get_holdover_parameters()
 */

#define _DEFAULT_SOURCE
#define MODULE "SM"
#include "../hdr/dpll_manager.h"
#include "../hdr/dpll_utils.h"
#include "../hdr/ptp_protocol.h"
#include "../hdr/gnss_utils.h"
#include "../hdr/config_parser.h"
#include "../hdr/phc_utils.h"
#include "../hdr/dpll_phase_adjust.h"
#include "../hdr/gearshift.h"
#include "../hdr/status_writer.h"
#include "../hdr/timing_delays.h"
#include <poll.h>
#include <ynl/ynl.h>

#ifndef DPLL_MGR_VERSION
#define DPLL_MGR_VERSION "unknown"
#endif

/* Global flag for signal handling - cleared by signal_handler(), read by loop files */
volatile sig_atomic_t running = 1;

/* Global log file pointer */
FILE *g_log_file = NULL;

/* Global log level - defaults to INFO */
LogLevel g_log_level = DPLL_LOG_LEVEL_INFO;

/* External YNL socket from dpll.c */
extern struct ynl_sock *ys;

/* Forward declarations */
static bool initialize_state(AppState *state, const char *fr_uds_path,
                             char **rx_uds_paths, int rx_count);
static void handle_gnss_source_down(AppState *state);


/**
 * Signal handler
 */
static void signal_handler(int signum)
{
    (void)signum;
    running = 0;
}

/**
 * Ensure runtime directory exists with secure permissions
 */
/**
 * Ensure runtime directory exists with secure permissions
 */
static int ensure_runtime_directory(void)
{
    const char *runtime_dir = "/var/run/dpll_mgr";
    struct stat st;

    /* Try to create directory first (atomic operation) */
    if (mkdir(runtime_dir, 0755) < 0) {
        if (errno == EEXIST) {
            /* Verify it's actually a directory */
            if (stat(runtime_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
                return 0;
            }
            pr_err("%s exists but is not a directory\n", runtime_dir);
            return -1;
        }
        pr_err("Failed to create runtime directory\n");
        return -1;
    }

    pr_dbg("Runtime directory created successfully\n");
    return 0;
}

/**
 * Setup signal handlers
 */
static int setup_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    
    if (sigaction(SIGINT, &sa, NULL) < 0) {
        pr_err("Failed to setup SIGINT handler\n");
        return -1;
    }
    if (sigaction(SIGTERM, &sa, NULL) < 0) {
        pr_err("Failed to setup SIGTERM handler\n");
        return -1;
    }
    return 0;
}

/**
 * Create and connect Unix domain socket
 */
static int create_uds_socket(const char *path, struct sockaddr_un *peer_addr)
{
    static int socket_counter = 0;  /* To make each socket unique */
    
    int sockfd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (sockfd < 0) {
        pr_err("socket() failed: %s\n", strerror(errno));
        return -1;
    }

    // Bind to a local address so we can receive replies
    // Use socket_counter to make each socket's bind path unique
    struct sockaddr_un local_addr;
    memset(&local_addr, 0, sizeof(local_addr));
    local_addr.sun_family = AF_UNIX;
    int ret = snprintf(local_addr.sun_path, sizeof(local_addr.sun_path), 
             "/var/run/dpll_mgr/timing_mgr.%d.%d", getpid(), socket_counter++);
    if (ret < 0 || ret >= (int)sizeof(local_addr.sun_path)) {
        pr_err("Socket path truncation detected\n");
        close(sockfd);
        return -1;
    }
    
    // Remove any existing socket file
    unlink(local_addr.sun_path);
    
    if (bind(sockfd, (struct sockaddr *)&local_addr, sizeof(local_addr)) < 0) {
        pr_err("bind() failed for %s: %s\n", local_addr.sun_path, strerror(errno));
        close(sockfd);
        return -1;
    }
    
    /* Set socket file permissions (0660 - owner+group, matching ptp4l) */
    if (chmod(local_addr.sun_path, 0660) < 0) {
        pr_err("chmod() failed for %s: %s\n", local_addr.sun_path, strerror(errno));
        close(sockfd);
        return -1;
    }

    pr_dbg("Socket bound successfully\n");

    // Set socket to non-blocking mode
    int flags = fcntl(sockfd, F_GETFL, 0);
    if (flags == -1) {
        pr_err("fcntl(F_GETFL) failed: %s\n", strerror(errno));
        close(sockfd);
        return -1;
    }
    if (fcntl(sockfd, F_SETFL, flags | O_NONBLOCK) == -1) {
        pr_err("fcntl(F_SETFL) failed: %s\n", strerror(errno));
        close(sockfd);
        return -1;
    }

    // Store peer address for sendto() - don't call connect()
    memset(peer_addr, 0, sizeof(*peer_addr));
    peer_addr->sun_family = AF_UNIX;
    strncpy(peer_addr->sun_path, path, sizeof(peer_addr->sun_path) - 1);

    return sockfd;
}

/**
 * Cleanup application state
 */
static void cleanup_state(AppState *state)
{
    if (state->local_socket_fd >= 0) {
        close(state->local_socket_fd);
        char temp_path[256];
        int ret = snprintf(temp_path, sizeof(temp_path), "/var/run/dpll_mgr/timing_mgr.%d.0", getpid());
        if (!(ret < 0 || ret >= (int)sizeof(temp_path))) {
            unlink(temp_path);
        }
    }
    
    for (int i = 0; i < state->rx_count; i++) {
        if (state->remotes[i].socket_fd >= 0) {
            close(state->remotes[i].socket_fd);
            char temp_path[256];
            int ret = snprintf(temp_path, sizeof(temp_path), "/var/run/dpll_mgr/timing_mgr.%d.%d", getpid(), i + 1);
            if (!(ret < 0 || ret >= (int)sizeof(temp_path))) {
                unlink(temp_path);
            }
        }
    }

    if (state->ts2phc_socket_fd >= 0) {
        close(state->ts2phc_socket_fd);
        char temp_path[256];
        int ret = snprintf(temp_path, sizeof(temp_path), "/var/run/dpll_mgr/timing_mgr.%d.ts2", getpid());
        if (ret > 0 && ret < (int)sizeof(temp_path))
            unlink(temp_path);
        state->ts2phc_socket_fd = -1;
    }

    if (state->ts2phc1_socket_fd >= 0) {
        close(state->ts2phc1_socket_fd);
        char temp_path[256];
        int ret = snprintf(temp_path, sizeof(temp_path), "/var/run/dpll_mgr/timing_mgr.%d.ts2_1", getpid());
        if (ret > 0 && ret < (int)sizeof(temp_path))
            unlink(temp_path);
        state->ts2phc1_socket_fd = -1;
    }
}

/**
 * get_gnss_parameters - Get parameters from GNSS
 * @state: Application state
 * @master_index: Master index (GNSS_REF4P or GNSS_REF4N)
 * 
 * Calls gnss_read_clock_params() to get live GNSS data and overrides
 * dynamically changeable parameters in ClockParameters structure.
 * time_source, ptp_timescale are static parameters, these are preserved from config.
 * gm_identity is copied from PTP index (local clock identity).
 */
static int get_gnss_parameters(AppState *state, enum pin_source master_index)
{
    if (!state) {
        pr_err("get_gnss_parameters: NULL state pointer\n");
        return -1;
    }
    
    ClockParameters *params = &state->clock_params[master_index];
    
    gnss_clock_params_t gnss_params;
    memset(&gnss_params, 0, sizeof(gnss_params));
    
#ifndef STATIC_PARAMS_FROM_CONFIG
    /* Read current GNSS parameters */
    int ret = gnss_read_clock_params(&gnss_params);
    if (ret != 0) {
        pr_err("Failed to read GNSS clock parameters: %d\n", ret);
        return -1;
    }
    
    if (!gnss_params.connected) {
        pr_err("GNSS not connected\n");
        return -1;
    }
    
    pr_dbg("Getting parameters from GNSS (connected, fix quality: %d)\n", gnss_params.clock_quality);
    
    /* Update ONLY dynamically changeable parameters with live GNSS data */
    /* Static parameters (time_source, ptp_timescale) are preserved from config */
    
    params->gm_clock_class = gnss_params.ptp_clock_class;
    params->gm_clock_accuracy = gnss_params.ptp_clock_accuracy;
    params->gm_offset_scaled_log_variance = gnss_params.ptp_offset_scaled_log_variance;

    
    /* UTC offset and leap second information - from GNSS satellites */
    params->current_utc_offset = gnss_params.current_utc_offset;
    params->current_utc_offset_valid = gnss_params.current_utc_offset_valid ? 1 : 0;
    params->leap61 = gnss_params.leap61 ? 1 : 0;
    params->leap59 = gnss_params.leap59 ? 1 : 0;
    
    /* Traceability - based on current fix status (dynamic) */
    params->time_traceable = gnss_params.time_traceable ? 1 : 0;
    params->frequency_traceable = gnss_params.frequency_traceable ? 1 : 0;
#endif
    /* NOTE: time_source and ptp_timescale are NOT updated here - they remain as 
     * configured in dpll_mgr.json since they're static for GNSS (GPS = 0x20) */
    
    /* Copy gm_identity from PTP index (local clock identity) */
    /* When acting as grandmaster (on GNSS), use our local clock identity */
    params->gm_identity = state->clock_params[SDP2_REF0P].gm_identity;
    
    /* Mark GM as present when we have valid GNSS data */
    params->gm_present = 1;
    
    /* Update timestamp */
    clock_gettime(CLOCK_REALTIME, &params->last_update);
    
    pr_dbg("GNSS parameters updated: clockClass=%u, clockAccuracy=0x%02X, UTC offset=%d, timeSource=0x%02X\n",
             params->gm_clock_class, params->gm_clock_accuracy, 
             params->current_utc_offset, params->time_source);
    
    return 0;
}

/**
 * get_synce_parameters - Dummy function to get parameters from SyncE
 * TODO: Implement SyncE parameter retrieval
 */
__attribute__((unused))
static int get_synce_parameters(ClockParameters *params)
{
    (void)params;  /* Unused parameter */
    pr_info("Getting parameters from SyncE (TODO: implement)\n");
    // TODO: Implement SyncE parameter extraction
    return -1;  // Not implemented yet
}

/**
 * pin_name_to_enum - Convert pin name string to pin_source enum
 * @pin_name: Pin name string (e.g., "SDP2_REF0P", "GNSS_REF4P")
 *
 * Returns: pin_source enum value, or PIN_SOURCE_UNKNOWN if not found
 */
static enum pin_source pin_name_to_enum(const char *pin_name)
{
    if (!pin_name || pin_name[0] == '\0') {
        return PIN_SOURCE_UNKNOWN;
    }
    
    /* Map pin name strings to enum values */
    if (strcmp(pin_name, "SDP2_REF0P") == 0) return SDP2_REF0P;
    if (strcmp(pin_name, "SDP0_REF0N") == 0) return SDP0_REF0N;
    if (strcmp(pin_name, "GNSS_REF4P") == 0) return GNSS_REF4P;
    if (strcmp(pin_name, "GNSS_REF4N") == 0) return GNSS_REF4N;
    if (strcmp(pin_name, "RCLKA_REF1P") == 0) return RCLKA_REF1P;
    if (strcmp(pin_name, "RCLKB_REF1N") == 0) return RCLKB_REF1N;
    if (strcmp(pin_name, "SMA1_REF3P") == 0) return SMA1_REF3P;
    if (strcmp(pin_name, "SMA3_REF3N") == 0) return SMA3_REF3N;
    if (strcasecmp(pin_name, "HOLDOVER_0") == 0 || strcasecmp(pin_name, "Holdover_0") == 0) return HOLDOVER_0;
    if (strcasecmp(pin_name, "HOLDOVER_1") == 0 || strcasecmp(pin_name, "Holdover_1") == 0) return HOLDOVER_1;
    if (strcasecmp(pin_name, "HOLDOVER_2") == 0 || strcasecmp(pin_name, "Holdover_2") == 0) return HOLDOVER_2;
    if (strcasecmp(pin_name, "HOLDOVER_3") == 0 || strcasecmp(pin_name, "Holdover_3") == 0) return HOLDOVER_3;
    if (strcmp(pin_name, "PIN_SOURCE_INT_OSC") == 0) return PIN_SOURCE_INT_OSC;
    
    pr_err("Unknown pin name: %s\n", pin_name);
    return PIN_SOURCE_UNKNOWN;
}

/**
 * pin_source_to_string - Convert pin_source enum to string name
 * @source: pin_source enum value
 *
 * Returns: String name of the pin source
 */
const char* pin_source_to_string(enum pin_source source)
{
    switch (source) {
        case SDP2_REF0P: return "SDP2_REF0P";
        case SDP0_REF0N: return "SDP0_REF0N";
        case GNSS_REF4P: return "GNSS_REF4P";
        case GNSS_REF4N: return "GNSS_REF4N";
        case RCLKA_REF1P: return "RCLKA_REF1P";
        case RCLKB_REF1N: return "RCLKB_REF1N";
        case SMA1_REF3P: return "SMA1_REF3P";
        case SMA3_REF3N: return "SMA3_REF3N";
        case HOLDOVER_0: return "HOLDOVER_0";
        case HOLDOVER_1: return "HOLDOVER_1";
        case HOLDOVER_2: return "HOLDOVER_2";
        case HOLDOVER_3: return "HOLDOVER_3";
        case PIN_SOURCE_INT_OSC: return "PIN_SOURCE_INT_OSC";
        case PIN_SOURCE_UNKNOWN: return "UNKNOWN";
        default: return "INVALID";
    }
}

/**
 * parse_clock_accuracy - Convert clock accuracy string to uint8_t value
 * @accuracy_str: Clock accuracy string (e.g., "0xFE", "254")
 *
 * Returns: Parsed uint8_t value, or 0xFE (unknown) on error
 */
static uint8_t parse_clock_accuracy(const char *accuracy_str)
{
    if (!accuracy_str || accuracy_str[0] == '\0') {
        return 0xFE;  /* Default: unknown */
    }
    
    /* Parse hex (0x prefix) or decimal */
    uint8_t value = 0xFE;
    if (strncmp(accuracy_str, "0x", 2) == 0 || strncmp(accuracy_str, "0X", 2) == 0) {
        /* Hexadecimal */
        value = (uint8_t)strtoul(accuracy_str, NULL, 16);
    } else {
        /* Decimal */
        value = (uint8_t)strtoul(accuracy_str, NULL, 10);
    }
    
    return value;
}

/**
 * parse_time_source - Convert time source string to uint8_t value
 * @time_source_str: Time source string (e.g., "0x20", "GNSS", "GPS")
 *
 * Returns: Parsed uint8_t value per IEEE 1588 spec
 */
static uint8_t parse_time_source(const char *time_source_str)
{
    if (!time_source_str || time_source_str[0] == '\0') {
        return 0xA0;  /* Default: INTERNAL_OSCILLATOR */
    }
    
    /* Check for hex format first */
    if (strncmp(time_source_str, "0x", 2) == 0 || strncmp(time_source_str, "0X", 2) == 0) {
        return (uint8_t)strtoul(time_source_str, NULL, 16);
    }
    
    /* Parse string names per IEEE 1588-2019 Table 7 */
    if (strcasecmp(time_source_str, "ATOMIC_CLOCK") == 0) return 0x10;
    if (strcasecmp(time_source_str, "GNSS") == 0) return 0x20;
    if (strcasecmp(time_source_str, "GPS") == 0) return 0x20;
    if (strcasecmp(time_source_str, "TERRESTRIAL_RADIO") == 0) return 0x30;
    if (strcasecmp(time_source_str, "SERIAL_TIME_CODE") == 0) return 0x39;
    if (strcasecmp(time_source_str, "PTP") == 0) return 0x40;
    if (strcasecmp(time_source_str, "NTP") == 0) return 0x50;
    if (strcasecmp(time_source_str, "HAND_SET") == 0) return 0x60;
    if (strcasecmp(time_source_str, "OTHER") == 0) return 0x90;
    if (strcasecmp(time_source_str, "INTERNAL_OSCILLATOR") == 0) return 0xA0;
    
    /* Try decimal parsing */
    return (uint8_t)strtoul(time_source_str, NULL, 10);
}

/**
 * parse_offset_scaled_log_variance - Convert variance string to uint16_t value
 * @variance_str: Variance string (e.g., "0x4E20", "20000")
 *
 * Returns: Parsed uint16_t value, or 0xFFFF (unknown) on error
 */
static uint16_t parse_offset_scaled_log_variance(const char *variance_str)
{
    if (!variance_str || variance_str[0] == '\0') {
        return 0xFFFF;  /* Default: unknown */
    }

    return (uint16_t)strtoul(variance_str, NULL, 0);
}

/**
 * populate_clock_parameters_from_config - Initialize clock parameters from config
 * @state: Application state containing clock_params array
 *
 * Populates state->clock_params[] array from g_config.ptp_primary_attrs.
 * For each entry in ptp_primary_attrs:
 * 1. Derives pin_source index from pin_name
 * 2. Populates clock parameters for that index
 */
static void populate_clock_parameters_from_config(AppState *state)
{
    if (!state) {
        pr_err("populate_clock_parameters_from_config: NULL state pointer\n");
        return;
    }
    
    pr_dbg("=== Populating Clock Parameters from Configuration ===\n");
    
    for (int i = 0; i < g_config.ptp_primary_attr_count; i++) {
        const PtpPrimaryAttributes *attrs = &g_config.ptp_primary_attrs[i];
        
        /* Convert pin name to enum index */
        enum pin_source pin_idx = pin_name_to_enum(attrs->pin_name);
        
        if (pin_idx == PIN_SOURCE_UNKNOWN) {
            pr_err("Skipping unknown pin name: %s\n", attrs->pin_name);
            continue;
        }
        
        pr_dbg("Configuring clock parameters for %s (index=%d):\n", attrs->pin_name, pin_idx);
        
        /* Populate clock parameters */
        ClockParameters *params = &state->clock_params[pin_idx];
        
        /* Initialize to zeros */
        memset(params, 0, sizeof(ClockParameters));
        
        /* Set clock class */
        params->gm_clock_class = (uint8_t)attrs->clockClass;
        pr_dbg("  clockClass: %u\n", params->gm_clock_class);
        
        /* Parse and set clock accuracy */
        params->gm_clock_accuracy = parse_clock_accuracy(attrs->clockAccuracy);
        pr_dbg("  clockAccuracy: 0x%02X\n", params->gm_clock_accuracy);
        
        /* Set time traceable */
        params->time_traceable = (uint8_t)attrs->timeTraceable;
        pr_dbg("  timeTraceable: %u\n", params->time_traceable);
        
        /* Set frequency traceable */
        params->frequency_traceable = (uint8_t)attrs->frequencyTraceable;
        pr_dbg("  frequencyTraceable: %u\n", params->frequency_traceable);
        
        /* Parse and set time source */
        params->time_source = parse_time_source(attrs->timeSource);
        pr_dbg("  timeSource: 0x%02X\n", params->time_source);
        
        /* Set values from secondary defaults / fallback defaults */
        params->gm_offset_scaled_log_variance = parse_offset_scaled_log_variance(
            g_config.ptp_secondary_defaults.offsetScaledLogVariance);
        params->gm_priority1 = 128;  /* Default priority */
        params->gm_priority2 = 128;  /* Default priority */
        params->steps_removed = 0;
        params->phase_offset = 0;
        pr_dbg("  offsetScaledLogVariance: 0x%04X\n", params->gm_offset_scaled_log_variance);
        
        /* For non-PTP sources (GNSS, SMA, holdover), mark GM as present since
         * parameters are pre-configured. For PTP sources, gm_present will be
         * updated dynamically when PARENT_DATA_SET is received. */
        if (pin_idx == GNSS_REF4P || pin_idx == GNSS_REF4N ||
            pin_idx == SMA1_REF3P || pin_idx == SMA3_REF3N ||
            pin_idx >= HOLDOVER_0) {
            params->gm_present = 1;  /* Static configuration available */
        } else {
            params->gm_present = 0;  /* Will be updated from PTP */
        }
        
        /* Set PTP secondary defaults from config */
        params->current_utc_offset = g_config.ptp_secondary_defaults.currentUtcOffset;
        params->leap61 = (uint8_t)g_config.ptp_secondary_defaults.leap61;
        params->leap59 = (uint8_t)g_config.ptp_secondary_defaults.leap59;
        params->current_utc_offset_valid = (uint8_t)g_config.ptp_secondary_defaults.currentUtcOffsetValid;
        params->ptp_timescale = (uint8_t)g_config.ptp_secondary_defaults.ptpTimescale;
        
        /* Set last update timestamp */
        clock_gettime(CLOCK_REALTIME, &params->last_update);
        
        pr_dbg("  Configuration complete for %s\n", attrs->pin_name);
    }
    
    pr_dbg("=== Clock Parameters Population Complete ===\n\n");
}

/**
 * get_holdover_parameters - Get parameters during holdover state
 * @state: Application state
 * @master_index: Master index (HOLDOVER_0, HOLDOVER_1, HOLDOVER_2, or HOLDOVER_3)
 *
 * When in holdover, use the last known good parameters or default values.
 * This allows the system to continue operating with stored clock parameters.
 * gm_identity is copied from PTP index (local clock identity).
 */
static int get_holdover_parameters(AppState *state, enum pin_source master_index)
{
    pr_dbg("Getting parameters from holdover state (using stored/default values)\n");
    
    if (!state) {
        pr_err("get_holdover_parameters: NULL state pointer\n");
        return -1;
    }
    
    ClockParameters *params = &state->clock_params[master_index];

    /* In holdover, we use the last known good parameters that are already
     * stored in params from initial JSON configuration.
     * We only update timestamp and runtime flags here.
     */
    
    /* Update timestamp to current time */
    clock_gettime(CLOCK_REALTIME, &params->last_update);
    
    /* Keep configured holdover time source from JSON profile */
    
    /* Copy gm_identity from PTP index (local clock identity) */
    /* When in holdover, we still advertise our local clock identity */
    params->gm_identity = state->clock_params[SDP2_REF0P].gm_identity;
    
    /* Mark GM as not present during holdover */
    params->gm_present = 0;
   
    pr_dbg("Holdover level %d parameters: Clock Class=%u, Time Source=0x%02x, GM Present=%d\n",
           master_index - HOLDOVER_0, params->gm_clock_class, params->time_source, params->gm_present);
    
    return 0;  /* Success */
}

/**
 * evaluate_ptp_gm_connection - Evaluate if PTP is connected to grandmaster
 * @state: Application state
 *
 * Checks multiple criteria to determine if PTP is properly locked to a GM:
 * 1. Port state must be SLAVE (9)
 * 2. Grandmaster must be present
 * 3. Steps removed must be > 0 (not the GM itself)
 *
 * Updates state->is_ptp_connected_to_gm with the result.
 */
static void evaluate_ptp_gm_connection(AppState *state)
{
    bool was_connected = state->is_ptp_connected_to_gm;
    
    /* Read current port status */
    get_and_wait_reply(state, MGMT_ID_PORT_DATA_SET, GM_GET_REPLY_DEADLINE_MS);

    /* Read current GM parameters */
    get_and_wait_reply(state, MGMT_ID_PARENT_DATA_SET, GM_GET_REPLY_DEADLINE_MS);

    /* refresh the authoritative GM-presence signal. gm_present is
     * now owned by the TIME_STATUS_NP handler (byte 38), which goes false on
     * backhaul port fault — PARENT_DATA_SET does not. Without this GET the gate
     * below would read a stale gm_present. */
    get_and_wait_reply(state, MGMT_ID_TIME_STATUS_NP, GM_GET_REPLY_DEADLINE_MS);
    
    /* Use canonical PTP index (SDP2_REF0P) for accessing PTP clock parameters */
    enum pin_source ptp_idx = SDP2_REF0P;
    
    /* Check GM presence only: port state is not a reliable indicator because
     * in SW mode ptp4l is in SLAVE (9) but in HW mode it is in UNCALIBRATED (8).
     */
    if (state->clock_params[ptp_idx].gm_present) {
        state->is_ptp_connected_to_gm = true;
    } else {
        state->is_ptp_connected_to_gm = false;
        pr_info("GM check failed: gm_present=false (port_state=%u)\n",
                 state->port_state);
    }
    
    /* Log status change */
    if (was_connected != state->is_ptp_connected_to_gm) {
        if (state->is_ptp_connected_to_gm) {
            pr_info("*** PTP CONNECTED TO GRANDMASTER ***\n");
            pr_info("  Port State: %u\n", state->port_state);
            pr_info("  GM Present: YES\n");
            pr_info("  Phase Offset: %" PRId64 " ns\n", state->clock_params[ptp_idx].phase_offset);
        } else {
            pr_info("*** PTP DISCONNECTED FROM GRANDMASTER ***\n");
            pr_info("  Port State: %u\n", state->port_state);
            pr_info("  GM Present: NO\n");
        }
    }
}

/**
 * backhaul_gm_present - Is the backhaul PTP instance currently tracking a GM?
 * @state: Application state
 *
 * Judged from the live backhaul port state (pushed by ptp4l via the PORT_STATE
 * subscription): UNCALIBRATED/SLAVE = GM present; anything else (LISTENING,
 * FAULTY/DISABLED, or an unpopulated state) = treat as no GM (fail-safe).
 *
 * Returns: true if a grandmaster is present, false otherwise.
 */
static bool backhaul_gm_present(const AppState *state)
{
    /* IEEE 1588 portState: 8 = UNCALIBRATED, 9 = SLAVE (tracking a GM). */
    return (state->port_state == 8 || state->port_state == 9);
}

/**
 * enter_holdover_no_source - Put the DPLL state into holdover with no source
 * @state: Application state
 *
 * Presents the same holdover state as the real DPLL-holdover branch of
 * determine_current_master(). On first entry it sets HOLDOVER_0 and starts the
 * holdover timer; the gearshift is driven to the holdover posture via the
 * normal master-transition handling in process_dpll_master_state(). If called
 * again while already in holdover it leaves current_master untouched, so a tier
 * the duration-based branch has already advanced (HOLDOVER_1/2/3) is not reset
 * back to HOLDOVER_0 -- tier progression does not depend on this gate firing
 * only once.
 */
static void enter_holdover_no_source(AppState *state)
{
    if (!state->in_holdover) {
        clock_gettime(CLOCK_MONOTONIC, &state->holdover_start_time);
        state->in_holdover = true;
        state->current_master = HOLDOVER_0;
    }
    state->lock_status = DPLL_LOCK_STATUS_HOLDOVER;
    state->connected_pin_id = 0;
}

/**
 * Determine current master source based on DPLL connected pin state
 * @state: Application state
 * @dpll_sock: DPLL netlink socket
 *
 * Checks which pin is connected in the DPLL device state and sets
 * state->current_master accordingly:
 * - When locked: current_master = connected_pin_source
 * - When in holdover: HOLDOVER_0/1/2/3 based on duration
 */
void determine_current_master(AppState *state, struct ynl_sock *dpll_sock)
{
    enum dpll_mode mode;
    __u32 connected_pin_id;
    enum pin_source connected_pin_source;
    
    pr_dbg("Determining current master from DPLL state...\n");
    
    if (dpll_sock == NULL) {
        state->current_master = PIN_SOURCE_UNKNOWN;
        state->lock_status = DPLL_LOCK_STATUS_UNLOCKED;
        pr_info("Warning: DPLL not available, current master is UNKNOWN\n");
        return;
    }
    
    int ret = dpll_get_device_state_and_connected_pin(dpll_sock, state->pps_dpll_device_id, 
                                                      &state->lock_status, &mode,
                                                      &connected_pin_id, &connected_pin_source,
                                                      &state->ptp_pin_id, &state->ptp_pin_state);
    
    /* Check lock status */
    if (state->lock_status == DPLL_LOCK_STATUS_HOLDOVER) {
        /* Enter or continue holdover state */
        if (!state->in_holdover) {
            /* Just entered holdover - mark start time */
            clock_gettime(CLOCK_MONOTONIC, &state->holdover_start_time);
            state->in_holdover = true;
            state->current_master = HOLDOVER_0;
            pr_info("Entered HOLDOVER state (HOLDOVER_0)\n");
        } else {
            /* Already in holdover - calculate duration and set appropriate level */
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            
            /* Calculate duration in minutes */
            int64_t duration_min = (now.tv_sec - state->holdover_start_time.tv_sec) / 60;
            
            /* Get holdover thresholds from configuration (in minutes) */
            int ho_0_min = g_config.holdover_config[0].ho_duration_min;
            int ho_1_min = g_config.holdover_config[1].ho_duration_min;
            int ho_2_min = g_config.holdover_config[2].ho_duration_min;
            
            if (duration_min < ho_0_min) {
                if (state->current_master != HOLDOVER_0) {
                    pr_info("Transitioned to HOLDOVER_0 (duration: %ld min < %d min)\n", duration_min, ho_0_min);
                }
                state->current_master = HOLDOVER_0;
            } else if (duration_min < ho_1_min) {
                if (state->current_master != HOLDOVER_1) {
                    pr_info("Transitioned to HOLDOVER_1 (duration: %ld min < %d min)\n", duration_min, ho_1_min);
                }
                state->current_master = HOLDOVER_1;
            } else if (duration_min < ho_2_min) {
                if (state->current_master != HOLDOVER_2) {
                    pr_info("Transitioned to HOLDOVER_2 (duration: %ld min < %d min)\n", duration_min, ho_2_min);
                }
                state->current_master = HOLDOVER_2;
            } else {
                if (state->current_master != HOLDOVER_3) {
                    pr_info("Transitioned to HOLDOVER_3 (duration: %ld min >= %d min)\n", duration_min, ho_2_min);
                }
                state->current_master = HOLDOVER_3;
            }
        }
    }
    /* If we have a connected pin (ret == 0), set master from pin source */
    else if (ret == 0) {
        /* Clear holdover state */
        if (state->in_holdover) {
            pr_info("Exited HOLDOVER state\n");
            state->in_holdover = false;
        }
        
        /* Only check connected pin source if lock status is LOCKED or LOCKED_HO_ACQ */
        if (state->lock_status == DPLL_LOCK_STATUS_LOCKED || 
            state->lock_status == DPLL_LOCK_STATUS_LOCKED_HO_ACQ) {
            /* An SDP (PTP backhaul) pin is a 1PPS looped back from the node's
             * own PHC, so the DPLL reports it locked whenever the PHC is driven,
             * regardless of whether the backhaul has a grandmaster. Accept an SDP
             * master only while the backhaul port still tracks a GM
             * (UNCALIBRATED/SLAVE); if it has gone LISTENING (no GM), the PHC is
             * free-running -- treat as holdover and release the SDP pins. */
            if (is_ptp_pin(connected_pin_source) && !backhaul_gm_present(state)) {
                pr_info("Rejecting SDP master %s: backhaul port has no grandmaster "
                        "(port_state=%u) -> holdover\n",
                        pin_source_to_string(connected_pin_source), state->port_state);
                /* Mark the port down so the recovery branch in
                 * process_port_data_set() re-enables the SDP pins when the GM
                 * returns. */
                state->ptp_port_down = true;
                enter_holdover_no_source(state);
                handle_ptp_port_down(state);
                return;
            }

            /* GNSS source liveness: ts2phc disciplines the GNSS 1PPS, but the
             * raw pulse into REF4P continues even when ts2phc is dead. If the
             * liveness probe has judged ts2phc down, do not accept a GNSS
             * master on pin-presence alone -> holdover. The REF4P disconnect
             * driven by ts2phc_liveness_tick() is the primary action; this
             * closes the re-lock race in the window between probes. */
            if (is_gnss_pin(connected_pin_source) && state->ts2phc_down) {
                pr_info("Rejecting GNSS master %s: ts2phc not alive -> holdover\n",
                        pin_source_to_string(connected_pin_source));
                enter_holdover_no_source(state);
                handle_gnss_source_down(state);
                return;
            }

            /* Assign connected pin source directly to current_master */
            state->current_master = connected_pin_source;
            state->connected_pin_id = connected_pin_id;  /* Store connected pin ID */
            pr_dbg("determine_current_master: LOCKED to pin_id %u -> source %d (%s)\n",
                   connected_pin_id, state->current_master,
                   pin_source_to_string(state->current_master));
        }
        else {
            /* Lock status is UNLOCKED or other - set to UNKNOWN */
            state->current_master = PIN_SOURCE_UNKNOWN;
            pr_info("Current master: UNKNOWN (lock status: UNLOCKED or other)\n");
        }
    } 
    else {
        /* Failed to get DPLL state or no pin found (but not holdover) */
        state->current_master = PIN_SOURCE_UNKNOWN;
        pr_info("Current master: UNKNOWN (no connected pin, lock status: %d)\n", state->lock_status);
    }
}

/**
 * dump_clock_parameters - Debug function to dump all clock parameters
 * @params: Pointer to ClockParameters structure
 * @pin_index: Pin source index for identification
 *
 * Prints all clock parameter fields for debugging purposes.
 */
static void dump_clock_parameters(const ClockParameters *params, enum pin_source pin_index)
{
    if (!params) {
        pr_err("dump_clock_parameters: NULL pointer\n");
        return;
    }
    
    pr_dbg("========== Clock Parameters Dump (Pin Source: %d) ==========\n", pin_index);
    pr_dbg("GM Identity: %02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\n",
           params->gm_identity.id[0], params->gm_identity.id[1], 
           params->gm_identity.id[2], params->gm_identity.id[3],
           params->gm_identity.id[4], params->gm_identity.id[5], 
           params->gm_identity.id[6], params->gm_identity.id[7]);
    pr_dbg("GM Clock Class: %u\n", params->gm_clock_class);
    pr_dbg("GM Clock Accuracy: 0x%02x\n", params->gm_clock_accuracy);
    pr_dbg("GM Offset Scaled Log Variance: %u\n", params->gm_offset_scaled_log_variance);
    pr_dbg("GM Priority1: %u\n", params->gm_priority1);
    pr_dbg("GM Priority2: %u\n", params->gm_priority2);
    pr_dbg("Steps Removed: %u\n", params->steps_removed);
    pr_dbg("Phase Offset: %" PRId64 " ns\n", params->phase_offset);
    pr_dbg("GM Present: %s\n", params->gm_present ? "YES" : "NO");
    pr_dbg("Current UTC Offset: %d\n", params->current_utc_offset);
    pr_dbg("Leap61: %u\n", params->leap61);
    pr_dbg("Leap59: %u\n", params->leap59);
    pr_dbg("Current UTC Offset Valid: %u\n", params->current_utc_offset_valid);
    pr_dbg("PTP Timescale: %u\n", params->ptp_timescale);
    pr_dbg("Time Traceable: %u\n", params->time_traceable);
    pr_dbg("Frequency Traceable: %u\n", params->frequency_traceable);
    pr_dbg("Time Source: 0x%02x\n", params->time_source);
    pr_dbg("Last Update: %ld.%09ld\n", 
           params->last_update.tv_sec, params->last_update.tv_nsec);
    pr_dbg("==========================================\n\n");
}

/**
 * read_clock_parameters_from_master - Determine current master and read clock parameters
 * @state: Application state
 * @dpll_sock: DPLL netlink socket
 *
 * This function:
 * 1. Determines who is the current master (PTP, GNSS, SyncE, etc.)
 * 2. Reads clock parameters based on the master type:
 *    - PTP: Uses send_get_request to query ptp4l with usleep and process_ptp_messages
 *    - GNSS: Uses GNSS utilities to read parameters
 *    - SyncE: Uses dummy function (to be implemented)
 *    - Unknown: No action taken
 *
 * Called periodically from main loop.
 */
void read_clock_parameters_from_master(AppState *state, struct ynl_sock *dpll_sock)
{
    /* Determine current master based on DPLL state */
    determine_current_master(state, dpll_sock);
#ifndef STATIC_PARAMS_FROM_CONFIG
    int req_ret = 0;
#endif

    enum pin_source master_index = state->current_master;
    
    /* Read clock parameters based on current master */
    /* Check if current master is a holdover state */
    if (master_index >= HOLDOVER_0 && master_index <= HOLDOVER_3) {
        pr_dbg("Reading clock parameters from holdover state (master_index: %d)\n", master_index);
        /* Update clock parameters for holdover state (uses existing parameters) */
        if (get_holdover_parameters(state, master_index) == 0) {
            pr_dbg("Successfully updated holdover clock parameters\n");
            dump_clock_parameters(&state->clock_params[master_index], master_index);
        } else {
            pr_err("Failed to update holdover clock parameters\n");
        }
    }
    /* Check if current master is GNSS */
    else if (master_index == GNSS_REF4P || master_index == GNSS_REF4N) {
        pr_info("Reading clock parameters from GNSS master (index %d)\n", master_index);
        if (get_gnss_parameters(state, master_index) == 0) {
            pr_info("Successfully read GNSS clock parameters\n");
            dump_clock_parameters(&state->clock_params[master_index], master_index);
        } else {
            pr_err("Failed to read GNSS clock parameters\n");
        }
    }
    /* Check if current master is PTP (SDP2_REF0P or SDP0_REF0N) */
    else if (master_index == SDP2_REF0P || master_index == SDP0_REF0N) {
        enum pin_source ptp_idx = master_index;
        pr_info("Reading clock parameters from PTP master (index: %s)\n",
                 pin_source_to_string(ptp_idx));
        /* Always query ptp4l for PTP sources — clockClass depends on upstream GM.
         * STATIC_PARAMS_FROM_CONFIG only applies to GNSS/holdover (truly static).
         * Without this, clock_params[ptp_idx].gm_clock_class stays 0 and
         * forward_clock_parameters() sends clockClass=0 to fronthaul ptp4l,
         * causing it to fall back to default 248 (free-running). */
        {
            /* Always query ptp4l for the current PTP master's datasets.
             * Bounded, seq-matched waits (was send+usleep(100ms)+process x3). */
            get_and_wait_reply(state, MGMT_ID_PARENT_DATA_SET, GM_GET_REPLY_DEADLINE_MS);
            get_and_wait_reply(state, MGMT_ID_TIME_STATUS_NP, GM_GET_REPLY_DEADLINE_MS);
            get_and_wait_reply(state, MGMT_ID_PORT_DATA_SET, GM_GET_REPLY_DEADLINE_MS);
        }
        dump_clock_parameters(&state->clock_params[ptp_idx], ptp_idx);
    }
    else if (master_index == PIN_SOURCE_UNKNOWN) {
        pr_dbg("Current master is UNKNOWN, skipping clock parameter read\n");
        goto last;
    }
    else {
        pr_info("Reading clock parameters from pin source %d\n", master_index);
        /* For other pin sources, could add specific handling here */
    }
    
    forward_clock_parameters(state);

last:
    return ;
}

/**
 * update_pin_states - Refresh per-pin DPLL state cache for status.json
 * @state: Application state
 * @dpll_sock: DPLL netlink socket
 *
 * Iterates configured pins in the EEC priority table and queries their
 * current state from the DPLL subsystem.  Results cached in state->pin_states[].
 */
/**
 * pps_priority_for_pin - Look up a pin's priority in the PPS (dpll1) table.
 * @state: Application state (holds pps_priority_table[])
 * @pin_name: Pin name to match (e.g. "SDP0_REF0N")
 *
 * The EEC (dpll0) and PPS (dpll1) priority tables are parsed independently from
 * the two config maps and a pin may carry a different priority on each engine
 * (e.g. SDP0 is DNU/15 on EEC but 0/12 on PPS). The EEC loop in
 * update_pin_states() drives the pin set; this resolves the matching PPS-table
 * entry by name so both engine priorities can be published.
 *
 * Returns: the PPS priority, or -1 if the pin is not present in the PPS table.
 */
static int pps_priority_for_pin(const AppState *state, const char *pin_name)
{
    for (int i = 0; i < 16; i++) {
        if (state->pps_priority_table[i].pin_name[0] == '\0')
            continue;
        if (strncmp(state->pps_priority_table[i].pin_name, pin_name,
                    sizeof(((PinPriorityEntry*)0)->pin_name)) == 0)
            return state->pps_priority_table[i].priority;
    }
    return -1;
}

static void update_pin_states(AppState *state, struct ynl_sock *dpll_sock)
{
    if (!dpll_sock)
        return;

    /* Clear all valid flags */
    for (int i = 0; i <= PIN_SOURCE_INT_OSC; i++)
        state->pin_states[i].valid = false;

    /* read each configured pin's state LIVE from the DPLL rather
     * than synthesizing it from the in-memory ptp_pin_state flag.
     *
     * The previous implementation derived PTP-pin state from state->ptp_pin_state
     * (a single per-process scalar mutated only in the port up/down handlers).
     * That flag is lost across a dpll-mgr restart and is only correct if THIS
     * process observed a port event, so a restarted/late-subscribed daemon
     * published a stale pin map (hardware "selectable" reported as
     * "disconnected") that never reconciled. Reading the hardware here makes the
     * published map stateless and idempotent: any process reconstructs truth
     * from the DPLL regardless of restart or missed events.
     *
     * One unfiltered pin dump per call (cheap, same socket the main loop already
     * uses). parent_device[] carries per-device state; a pin may be parented by
     * BOTH the EEC (DPLL0, frequency) and PPS (DPLL1, phase) engines of the same
     * chip, with independent state on each. We record both so the published map
     * reflects the two engines separately (an SDP backhaul pin is permanently
     * disconnected on EEC but selectable/connected on PPS — collapsing them into
     * one value is misleading). The PPS device drives SDP/REF failover and
     * current_master (matches dpll_phase_adjust.c). */
    struct dpll_pin_get_list *pin_list = dpll_pin_dump(dpll_sock, 0);

    /* Track whether any configured input pin's freshly-read state differs from
     * what was last published, so we can converge status.json after an event
     * that does not change the master/lock (e.g. the backhaul settling from a
     * transient "disconnected" to "selectable" after a ptp-instance-apply, or a
     * standby pin like GNSS or SyncE transitioning while another source stays
     * master). Writing only on an actual change keeps the live read as the
     * source of truth and does not perturb the per-tick reconcile. */
    bool pin_changed = false;

    /* Iterate EEC priority table — these are the configured input pins */
    for (int i = 0; i < 16; i++) {
        if (state->eec_priority_table[i].pin_name[0] == '\0')
            continue;

        enum pin_source src = pin_name_to_enum(state->eec_priority_table[i].pin_name);
        if (src == PIN_SOURCE_UNKNOWN || src > PIN_SOURCE_INT_OSC)
            continue;

        /* Per-engine priority: EEC from this (dpll0) table; PPS from the dpll1
         * table matched by pin name. A pin present only in the EEC map surfaces
         * pps_priority = -1 (unset). */
        state->pin_states[src].eec_priority = state->eec_priority_table[i].priority;
        state->pin_states[src].pps_priority =
            pps_priority_for_pin(state, state->eec_priority_table[i].pin_name);
        state->pin_states[src].valid = true;

        /* Snapshot the previously published per-engine states so we can detect a
         * change (on either engine) once the live read (or fallback) sets the
         * new values below. */
        enum dpll_pin_state prev_eec = state->pin_states[src].eec_state;
        enum dpll_pin_state prev_pps = state->pin_states[src].pps_state;

        /* Find this configured pin in the live dump by its package label and
         * take the hardware pin state directly, per engine. */
        const char *plabel = state->eec_priority_table[i].package_label;
        bool found_live = false;
        /* A YNL dump ends with the YNL_LIST_END sentinel (not NULL), and an empty
         * dump is the sentinel itself, so stop on ynl_dump_empty() or a pin that
         * is not in the dump would walk onto the sentinel. */
        if (pin_list && !ynl_dump_empty(pin_list) && plabel[0] != '\0') {
            for (struct dpll_pin_get_list *p = pin_list; p && !ynl_dump_empty(p); p = p->next) {
                if (!p->obj.package_label ||
                    strncmp(p->obj.package_label, plabel, sizeof(((PinPriorityEntry*)0)->package_label)) != 0)
                    continue;
                /* A pin can be parented by both DPLL engines (e.g. SDP0_REF0N
                 * hangs off both the EEC and the PPS device) with different
                 * state on each. Record each engine's state by device identity:
                 * parent_id == eec_dpll_device_id -> EEC, == pps_dpll_device_id
                 * -> PPS. Each engine field is populated ONLY from its own
                 * device: an engine with no matching parent keeps its previous
                 * value rather than borrowing the other engine's state, which
                 * would reintroduce the single-object ambiguity this split
                 * removes (e.g. a PPS-only pin must not publish its PPS state as
                 * the EEC state, nor vice-versa). A non-EEC parent whose id is
                 * neither the EEC nor the PPS device id is treated as the PPS
                 * engine by elimination (on a 2-engine chip the phase/PPS DPLL
                 * is the only other parent of an input pin). */
                if (p->obj.parent_device && p->obj.n_parent_device >= 1) {
                    struct dpll_pin_parent_device *eec = NULL;
                    struct dpll_pin_parent_device *pps = NULL;
                    struct dpll_pin_parent_device *non_eec = NULL;
                    for (unsigned j = 0; j < p->obj.n_parent_device; j++) {
                        struct dpll_pin_parent_device *pd = &p->obj.parent_device[j];
                        if (!pd->_present.state)
                            continue;
                        if (pd->parent_id == state->pps_dpll_device_id)
                            pps = pd;
                        else if (pd->parent_id == state->eec_dpll_device_id)
                            eec = pd;
                        else if (!non_eec)
                            non_eec = pd;
                    }
                    /* PPS: the PPS device, else a non-EEC parent (PPS by
                     * elimination). No EEC fallback. */
                    struct dpll_pin_parent_device *pps_choice =
                        pps ? pps : non_eec;
                    /* EEC: the EEC device only. No cross-engine fallback. */
                    struct dpll_pin_parent_device *eec_choice = eec;
                    if (pps_choice) {
                        state->pin_states[src].pps_state =
                            (enum dpll_pin_state)pps_choice->state;
                        found_live = true;
                    }
                    if (eec_choice) {
                        state->pin_states[src].eec_state =
                            (enum dpll_pin_state)eec_choice->state;
                        found_live = true;
                    }
                }
                break;
            }
        }

        if (found_live)
            goto detect_change;

        /* Defensive fallback (dump failed or pin not in dump): retain the prior
         * best-effort derivation so a transient dump failure does not blank the
         * map. Apply the same derived value to both engines (this path is NOT
         * the normal case and has no per-engine information). */
        {
            enum dpll_pin_state derived;
            if (state->lock_status == DPLL_LOCK_STATUS_LOCKED ||
                state->lock_status == DPLL_LOCK_STATUS_LOCKED_HO_ACQ) {
                if (state->current_master == src)
                    derived = DPLL_PIN_STATE_CONNECTED;
                else if (is_ptp_pin(src))
                    derived = state->ptp_pin_state;
                else
                    derived = DPLL_PIN_STATE_SELECTABLE;
            } else {
                derived = DPLL_PIN_STATE_DISCONNECTED;
            }
            state->pin_states[src].eec_state = derived;
            state->pin_states[src].pps_state = derived;
        }

detect_change:
        /* status.json otherwise only gets rewritten on a master/lock change. A
         * configured input pin can settle (e.g. a backhaul pin going transient
         * DISCONNECTED -> SELECTABLE after a ptp-instance-apply, or a standby
         * GNSS/SyncE pin transitioning while another source stays master) with
         * no such transition, which would leave the file latched at the stale
         * value. Flag the change so we write once below. Fires on a change to
         * EITHER engine of ANY configured input pin the map publishes (not just
         * the SDP/PTP pins) — a standby pin changing without a master transition
         * must still converge the file. Runs on BOTH the live-read and fallback
         * paths — the live-read path is the one this guards. (Same mechanism as
         * the port up/down handlers' use of refresh_pin_states_and_write().) */
        if (state->pin_states[src].eec_state != prev_eec ||
            state->pin_states[src].pps_state != prev_pps)
            pin_changed = true;
    }

    if (pin_list)
        dpll_pin_get_list_free(pin_list);

    /* Converge the published map when a configured input pin changed without a
     * master/lock transition. Only writes on an actual change. */
    if (pin_changed)
        write_status_json(state);
}

/**
 * refresh_pin_states_and_write - Refresh the pin-state cache and rewrite
 * status.json as a unit.
 * @state: Application state
 *
 * The port up/down handlers (ptp_protocol.c) change a PTP pin without changing
 * the active master, which does not otherwise trigger a status.json write.
 * They call this so the published pin map tracks the real pin state. Kept as a
 * narrow wrapper here so the pin-cache derivation (update_pin_states) stays
 * private to this file. No-op if the DPLL socket is not up yet (e.g. a startup
 * call before the socket is opened).
 */
void refresh_pin_states_and_write(AppState *state)
{
    if (!state || !state->dpll_sock)
        return;
    update_pin_states(state, state->dpll_sock);
    write_status_json(state);
}

/**
 * handle_gnss_source_down - ts2phc judged dead: stop trusting the GNSS 1PPS.
 * @state: Application state
 *
 * The raw GNSS 1PPS into REF4P keeps pulsing when ts2phc is dead, so the DPLL
 * would otherwise hold a stale lock on an undisciplined reference. Disconnect
 * REF4P on BOTH DPLL devices — the PPS/phase device (which decides the selected
 * master) AND the EEC/frequency device (which, in the PTP-backhaul-primary
 * config, rides GNSS for frequency: GNSS_REF4P is priority 0 on the EEC). The
 * 1PPS is undisciplined on both planes once ts2phc dies, so both must drop it,
 * else the frequency DPLL keeps a stale GNSS lock. This is the same path as a
 * physical GNSS disconnect (which clears both engines). Refresh status.json now
 * (a pin change that leaves the active master unchanged does not otherwise
 * trigger a write). dpll_pin_set_state short-circuits a set-to-same-state, so
 * each call is a no-op write if that device's REF4P is already disconnected.
 */
static void handle_gnss_source_down(AppState *state)
{
    if (!state->dpll_sock)
        return;
    pr_info("Disabling GNSS pin REF4P (both DPLL devices): ts2phc not alive "
            "(undisciplined 1PPS)\n");
    /* Both device IDs are resolved at startup (init aborts if either is not
     * found), so they are always valid here — do NOT guard on `if (device_id)`:
     * the EEC device id is legitimately 0, which that guard would wrongly skip. */
    dpll_pin_set_state(state->dpll_sock, state->pps_dpll_device_id,
                       "REF4P", DPLL_PIN_STATE_DISCONNECTED);
    dpll_pin_set_state(state->dpll_sock, state->eec_dpll_device_id,
                       "REF4P", DPLL_PIN_STATE_DISCONNECTED);
    refresh_pin_states_and_write(state);
}

/**
 * handle_gnss_source_up - ts2phc is alive: make sure REF4P is a selectable input.
 * @state: Application state
 *
 * Re-enable REF4P to SELECTABLE on BOTH DPLL devices (PPS + EEC — the mirror of
 * the both-device disconnect in handle_gnss_source_down) so the DPLL can rank
 * it and lock to the (now disciplined) GNSS reference per the configured
 * priority. SELECTABLE (not CONNECTED): the DPLL's own selection promotes it to
 * CONNECTED when it picks REF4P, matching handle_ptp_port_up().
 *
 * SELECTABLE is only a *candidate* state, not a lock: if GNSS is in fact absent
 * (no 1PPS on the pin — e.g. ts2phc came back but the antenna/receiver is still
 * gone), the DPLL simply never selects REF4P and stays on the backhaul / in
 * holdover. So re-enabling a pin with no signal is harmless — the hardware
 * (presence of a real 1PPS) is the final gate, not this flag. There is no
 * independent GNSS-presence signal to consult here: gpsd is compiled out under
 * STATIC_PARAMS_FROM_CONFIG in the shipped SW_BASED build, and the DPLL pin
 * state only echoes what we last wrote.
 *
 * Called on the ts2phc down->up edge, and once per process on the first alive
 * probe (the pin state lives in the DPLL and survives a dpll-mgr restart, so a
 * new process may find REF4P left DISCONNECTED by an earlier one). Each device
 * is written only if its live REF4P state is neither SELECTABLE nor CONNECTED:
 * CONNECTED means the DPLL has already selected it (strictly "more enabled"; must
 * not be demoted), and dpll_pin_set_state() only short-circuits a set to the
 * exact same state, so the guard must be explicit. pin_states[GNSS_REF4P] holds
 * the per-engine live state (refreshed by update_pin_states() below). A healthy
 * start therefore writes nothing.
 */
static void handle_gnss_source_up(AppState *state)
{
    if (!state->dpll_sock)
        return;

    update_pin_states(state, state->dpll_sock);
    enum dpll_pin_state pps_live = state->pin_states[GNSS_REF4P].pps_state;
    enum dpll_pin_state eec_live = state->pin_states[GNSS_REF4P].eec_state;
    bool pps_off = pps_live != DPLL_PIN_STATE_SELECTABLE &&
                   pps_live != DPLL_PIN_STATE_CONNECTED;
    bool eec_off = eec_live != DPLL_PIN_STATE_SELECTABLE &&
                   eec_live != DPLL_PIN_STATE_CONNECTED;

    if (!pps_off && !eec_off)
        return;     /* already a valid candidate / active reference on both */

    pr_info("Enabling GNSS pin REF4P (%s%s%s): ts2phc alive\n",
            pps_off ? "PPS" : "", (pps_off && eec_off) ? " + " : "",
            eec_off ? "EEC" : "");
    /* Both device IDs are always valid here (resolved at startup); do NOT guard
     * on `if (device_id)` — the EEC device id is legitimately 0. */
    if (pps_off)
        dpll_pin_set_state(state->dpll_sock, state->pps_dpll_device_id,
                           "REF4P", DPLL_PIN_STATE_SELECTABLE);
    if (eec_off)
        dpll_pin_set_state(state->dpll_sock, state->eec_dpll_device_id,
                           "REF4P", DPLL_PIN_STATE_SELECTABLE);
    refresh_pin_states_and_write(state);
}

/**
 * ts2phc_liveness_tick - GNSS/ts2phc liveness on the event-loop timeout.
 * @state: Application state
 *
 * Symmetric to the ptp4l/SDP0 liveness: probe ts2phc on its own cadence and
 * toggle REF4P selectable<->disconnected on a confirmed liveness edge. Runs
 * regardless of the current master so the GNSS pin is kept honest whether GNSS
 * is primary (active) or a standby (PTP-backhaul-primary config). The sticky
 * ts2phc_down flag makes it idempotent and keeps REF4P disconnected while
 * ts2phc stays dead — so GNSS cannot be re-selected on pin presence alone until
 * ts2phc recovers. SW_BASED only; no-op if ts2_0 is not configured.
 *
 * The edge logic above only knows what THIS process saw. A new process starts
 * with ts2phc_down false while the pin state persists in the DPLL, so REF4P can
 * be left DISCONNECTED by an earlier process (for example one that ran for a few
 * seconds before ts2phc was started, then was restarted). The first alive probe
 * of each process therefore reconciles REF4P once (ts2phc_synced), also when the
 * first probe failed once before succeeding. It does not repeat: while dpll-mgr
 * runs, REF4P is also changed by the hardware on a real signal loss and by an
 * operator on purpose, and neither must be overwritten.
 */
void ts2phc_liveness_tick(AppState *state)
{
    if (g_config.manager.operation_mode != OPERATION_MODE_SW_BASED)
        return;
    if (!state || state->ts2phc_socket_fd < 0 || !state->dpll_sock)
        return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((now.tv_sec - state->last_ts2phc_probe.tv_sec) < TS2PHC_PROBE_INTERVAL_SEC)
        return;
    state->last_ts2phc_probe = now;

    if (ts2phc_probe_alive(state)) {
        state->ts2phc_probe_fail_count = 0;
        if (state->ts2phc_down) {
            pr_info("ts2phc probe recovered - restoring GNSS source\n");
            state->ts2phc_down = false;
            handle_gnss_source_up(state);
        } else if (!state->ts2phc_synced) {
            pr_info("ts2phc alive at first probe - verifying GNSS pin REF4P\n");
            handle_gnss_source_up(state);
        }
        state->ts2phc_synced = true;
        return;
    }

    if (state->ts2phc_probe_fail_count < TS2PHC_PROBE_FAIL_STRIKES)
        state->ts2phc_probe_fail_count++;
    if (state->ts2phc_probe_fail_count >= TS2PHC_PROBE_FAIL_STRIKES &&
        !state->ts2phc_down) {
        pr_info("ts2phc probe failed x%d - treating GNSS source as down\n",
                state->ts2phc_probe_fail_count);
        state->ts2phc_down = true;
        handle_gnss_source_down(state);
    }
}

/**
 * reconcile_tick - Steady-state pin reconciliation on the event-loop timeout.
 *
 * The event loop only calls process_dpll_master_state() on a DPLL
 * notification or during holdover, so in steady GNSS-locked state the per-cycle
 * reconcile_ptp_pins() inside it never runs — a REF0N decay would then persist
 * until the next event (i.e. until the GNSS loss we need REF0N ready for).
 * This narrow wrapper refreshes the live pin cache and reconciles once per 1 s
 * poll timeout, independent of holdover, so REF0N selectability is maintained
 * continuously while the backhaul is GM-present. Keeps update_pin_states()
 * private to this file. No-op before the DPLL socket is up.
 */
void reconcile_tick(AppState *state)
{
    if (!state || !state->dpll_sock)
        return;
    /* Refresh the GM-presence gate from live ptp4l state FIRST: the reconcile
     * decision is only correct if is_ptp_connected_to_gm reflects current
     * truth. evaluate_ptp_gm_connection() otherwise runs only once at startup,
     * which would leave the Issue-17 guard (disconnect REF0N when the backhaul
     * loses its GM) acting on a stale value. */
    evaluate_ptp_gm_connection(state);
    update_pin_states(state, state->dpll_sock);
    reconcile_ptp_pins(state);
}

/**
 * process_dpll_master_state - Determine current master and handle failover
 * @state: Application state
 * @dpll_sock: DPLL netlink socket
 *
 * Shared helper called from both the polling loop and the event-based loop.
 * Calls determine_current_master(), detects a master transition, triggers
 * gearshift / clock parameter refresh on transition, and saves prev_master.
 */
void process_dpll_master_state(AppState *state, struct ynl_sock *dpll_sock)
{
    determine_current_master(state, dpll_sock);
    update_pin_states(state, dpll_sock);

    /* reconcile the PPS SDP input pins to backhaul GM presence
     * every cycle, using the live pin_states[] just refreshed above. Makes
     * REF0N selectability autonomous (no longer dependent on a port bounce)
     * and self-heals decay — the enabler for GNSS->backhaul failover without
     * an operator action. Write-on-change only; GM-gated, so a GM-less
     * backhaul is never selectable. */
    reconcile_ptp_pins(state);

    /* Detect lock status change (independent of master change) */
    if (state->lock_status != state->prev_lock_status) {
        pr_info("Lock status changed: %s -> %s\n",
                 lock_status_to_string(state->prev_lock_status),
                 lock_status_to_string(state->lock_status));
        state->prev_lock_status = state->lock_status;
        /* Track first lock for boot grace period */
        if (!state->ever_locked &&
            (state->lock_status == DPLL_LOCK_STATUS_LOCKED ||
             state->lock_status == DPLL_LOCK_STATUS_LOCKED_HO_ACQ)) {
            state->ever_locked = true;
            pr_info("First lock achieved — alarm suppression lifted\n");
        }
        write_status_json(state);
    }

    if (state->prev_master != state->current_master) {
        pr_info("FAILOVER DETECTED: %s -> %s\n",
                 pin_source_to_string(state->prev_master),
                 pin_source_to_string(state->current_master));
        if (g_config.manager.operation_mode == OPERATION_MODE_SW_BASED)
            handle_sw_based_failover(state, state->current_master);
        read_clock_parameters_from_master(state, dpll_sock);
        /* Note: on holdover entry, both lock_status and master change —
         * this results in two writes (harmless on tmpfs, idempotent). */
        write_status_json(state);
    }
    state->prev_master = state->current_master;
}

/**
 * Print usage information
 */
static void print_usage(const char *prog_name) 
{
    printf("Usage: %s [-c <config_file>] [-o <log_file>] [-h] [-v]\n", prog_name);
    printf("\nOptions:\n");
    printf("  -c, --config <file>    Configuration file path (default: config/dpll_mgr.json)\n");
    printf("  -o, --output <file>    Log output file (default: stdout)\n");
    printf("  -h, --help             Show this help message\n");
    printf("  -v, --version          Show application version\n");
    printf("\nExamples:\n");
    printf("  %s\n", prog_name);
    printf("      (Uses default config: config/dpll_mgr.json, logs to stdout)\n\n");
    printf("  %s -c /etc/dpll_mgr.json -o /var/log/dpll_mgr.log\n", prog_name);
    printf("      (Uses specified configuration file and log file)\n");
}

/**
 * Initialize logging subsystem
 * @log_file_path: Path to log file (NULL for stdout only)
 * @fr_uds_path: Free-running UDS path for logging
 * @rx_count: Number of receiver instances for logging
 * 
 * Opens log file if specified and prints initial banner messages.
 */
/**
 * initialize_logging_early - Open log file before config is loaded
 * @log_file_path: Path to log file (from command line)
 *
 * Opens the log file early so all subsequent logs go to file.
 * Call this before config_init() to capture all logs.
 */
static void initialize_logging_early(const char *log_file_path)
{
    /* Open log file if specified */
    if (log_file_path) {
        /* Create log file with restrictive permissions (0600 - owner only) */
        int log_fd = open(log_file_path, O_CREAT | O_WRONLY | O_TRUNC, 0600);
        if (log_fd < 0) {
            fprintf(stderr, "Error: Failed to open log file '%s': %s\n", log_file_path, strerror(errno));
            fprintf(stderr, "Continuing with stdout...\n");
        } else {
            g_log_file = fdopen(log_fd, "w");
            if (!g_log_file) {
                fprintf(stderr, "Error: Failed to create FILE stream: %s\n", strerror(errno));
                fprintf(stderr, "Continuing with stdout...\n");
                close(log_fd);
            } else {
                /* Log successfully opened file */
                pr_info("Log file opened successfully\n");
            }
        }
    } else {
        /* No file specified — use syslog (LOG_USER -> /var/log/user.log) */
        openlog("dpll-mgr", LOG_NDELAY | LOG_PID, LOG_USER);
    }
    
    /* Print application banner */
    pr_info("DPLL Manager Version: %s\n", DPLL_MGR_VERSION);
    pr_info("Timing Manager Starting...\n");
}

/**
 * apply_pin_priorities - Set DPLL pin priorities from priority table
 * @dpll_sock: DPLL netlink socket
 * @device_id: DPLL device ID
 * @priority_table: Array of PinPriorityEntry structures indexed by pin_source enum
 * @table_size: Size of priority_table array
 *
 * Iterates through the priority table and sets each pin's priority
 * using dpll_pin_set_priority. Uses package_label from the structure.
 */
static void apply_pin_priorities(struct ynl_sock *dpll_sock, 
                                 __u32 device_id,
                                 PinPriorityEntry *priority_table, 
                                 size_t table_size)
{
    if (!dpll_sock || !priority_table) {
        pr_err("apply_pin_priorities: Invalid parameters\n");
        return;
    }
    
    pr_info("=== Applying Pin Priorities ===\n");
    
    /* Iterate through priority table */
    for (size_t i = 0; i < table_size; i++) {
        /* Skip entries with no priority set (-1), no pin name, or unknown pins */
        if (priority_table[i].priority == -1 || 
            priority_table[i].pin_name[0] == '\0' || 
            i == PIN_SOURCE_UNKNOWN) {
            continue;
        }
        
        const char *pin_name = priority_table[i].pin_name;
        const char *package_label = priority_table[i].package_label;
        int priority = priority_table[i].priority;
        
        pr_dbg("Setting priority for %s (package_label: %s) to %d\n", 
               pin_name, package_label, priority);
        
        /* Set the priority using DPLL API */
        int old_priority = dpll_pin_set_priority(dpll_sock, device_id, (char*)package_label, priority);
        if (old_priority >= 0) {
            int readback_priority = dpll_pin_get_priority(dpll_sock, device_id, (char*)package_label);
            if (readback_priority == priority) {
                pr_info("  Success: old_priority=%d, new_priority=%d\n",
                       old_priority, priority);
            } else {
                pr_err("  Priority mismatch for %s (package_label: %s): requested=%d, readback=%d\n",
                         pin_name, package_label, priority, readback_priority);
            }
        } else {
            pr_err("  Failed to set priority for %s (package_label: %s)\n", 
                     pin_name, package_label);
        }
    }
    
    pr_info("=== Pin Priorities Applied ===\n\n");
}

/**
 * Initialize all interfaces (PTP, GNSS, DPLL)
 * @state: Application state for PTP checking and storing DPLL socket
 * 
 * Returns: DPLL socket pointer on success, NULL if DPLL initialization failed
 *          (but continues execution). Exits program if PTP check fails.
 */
static struct ynl_sock* initialize_interfaces(AppState *state)
{
    /* Check if ptp4l is in free running mode (SW_BASED only) */
    if (g_config.manager.operation_mode == OPERATION_MODE_HW_BASED) {
        if (!check_free_running_mode(state->local_socket_fd, &state->local_peer_addr, &state->local_sequence_id)) {
            pr_err("ERROR: ptp4l is NOT running in free running mode!\n");
            pr_err("Please restart ptp4l with free running mode enabled.\n");
            pr_err("Example: ptp4l -i <interface> -m --free_running\n");
            exit(EXIT_FAILURE);
        } else {
            pr_info("GNRD ptp4l running in free running mode - Proceeding \n");
        }
    }

    /* Evaluate initial PTP GM connection status (reads port status and GM parameters).
     * Retry a few times since ptp4l responses may be delayed at startup.
     */
    pr_info("Evaluating initial PTP-GM connection status...\n");
    for (int _try = 0; _try < 5 && !state->is_ptp_connected_to_gm; _try++) {
        if (_try > 0) {
            pr_dbg("Retrying PTP-GM check (%d/5)...\n", _try + 1);
            usleep(500000);  /* 500ms between retries */
        }
        evaluate_ptp_gm_connection(state);
    }
    pr_info("Initial PTP-GM connection status: %s\n",
           state->is_ptp_connected_to_gm ? "CONNECTED" : "NOT CONNECTED");

    if (!state->is_ptp_connected_to_gm) {
        pr_info("Grandmaster not connected at startup. "
                "Will retry in main loop via UDS reconnect.\n");
    }

#if 0
    /* Verify that the TSPLL is configured in TIME_REF mode.
     * Both "SW conf" and "TSPLL" lines in tspll_cfg must contain "TIME_REF".
     */
    char tspll_path[256];
    snprintf(tspll_path, sizeof(tspll_path),
             "/sys/class/net/%s/device/tspll_cfg",
             g_config.manager.phc_interface);

    FILE *fp = fopen(tspll_path, "r");
    if (!fp) {
        pr_err("Cannot open %s: %s\n", tspll_path, strerror(errno));
        return NULL;
    }

    bool sw_conf_ok = false;
    bool tspll_ok = false;
    char tspll_line[256];

    while (fgets(tspll_line, sizeof(tspll_line), fp)) {
        if (strstr(tspll_line, "SW conf") && strstr(tspll_line, "TIME_REF"))
            sw_conf_ok = true;
        if (strstr(tspll_line, "TSPLL") && strstr(tspll_line, "TIME_REF"))
            tspll_ok = true;
    }
    fclose(fp);

    if (!sw_conf_ok || !tspll_ok) {
        pr_err("TSPLL is NOT in TIME_REF mode (sw_conf_ok=%d, tspll_ok=%d). "
                  "Cannot proceed.\n", sw_conf_ok, tspll_ok);
        return NULL;
    }
    pr_info("TSPLL TIME_REF mode verified for %s\n", g_config.manager.phc_interface);
#endif

    /* Explicitly enable PTP DPLL pins at startup if GM is already connected.
     * handle_ptp_port_up() in process_port_data_set() fires only on port
     * recovery (FAULTY/DISABLED -> UNCALIBRATED/SLAVE), so it never fires at
     * startup when the port is already UP.  Call it directly here instead.
     */
    if (state->is_ptp_connected_to_gm)
        handle_ptp_port_up(state);

    /* Initialize GNSS module */
    if (gnss_init(NULL) == 0) {
        pr_info("GNSS initialized successfully\n");
    } else {
        pr_err("Warning: GNSS initialization failed, continuing without GNSS support\n");
    }

    /* Initialize DPLL netlink socket */
    struct ynl_sock *dpll_sock = NULL;
    pr_info("Initializing DPLL netlink socket...\n");
    if (init_dpll() == 0) {
        dpll_sock = ys;
        state->dpll_sock = dpll_sock;  /* Store in AppState */
        pr_info("DPLL netlink initialized successfully (socket=%p)\n", (void*)dpll_sock);
        
        /* Discover PPS device dynamically */
        pr_dbg("Discovering DPLL PPS device...\n");
        int pps_device_id = dpll_find_device_id_by_type(dpll_sock, DPLL_TYPE_PPS);
        if (pps_device_id >= 0) {
            state->pps_dpll_device_id = (__u32)pps_device_id;
            pr_dbg("Using DPLL PPS device ID: %u\n", state->pps_dpll_device_id);
        } else {
            pr_err("Failed to find PPS device\n");
            return NULL;
        }

        /* Discover EEC device dynamically (used for pre-loop priority application) */
        pr_dbg("Discovering DPLL EEC device...\n");
        int eec_device_id = dpll_find_device_id_by_type(dpll_sock, DPLL_TYPE_EEC);
        if (eec_device_id >= 0) {
            state->eec_dpll_device_id = (__u32)eec_device_id;
            pr_dbg("Using DPLL EEC device ID: %u\n", state->eec_dpll_device_id);
        } else {
            pr_err("Failed to find EEC device\n");
            return NULL;
        }
    } else {
        state->dpll_sock = NULL;
        pr_err("Warning: DPLL initialization failed, continuing without DPLL support\n");
        pr_err("DPLL features will not be available. Check if DPLL kernel module is loaded.\n");
        return NULL;
    }

    /* Signal systemd that core initialization is complete.
     * DPLL netlink is connected and device IDs discovered — the daemon is
     * functional.  GM connectivity is checked next but is not required for
     * the service to be considered "ready". */
    sd_notifyf(0, "READY=1\nSTATUS=Monitoring DPLL device %u",
               state->eec_dpll_device_id);
    pr_info("Service ready (sd_notify READY=1 sent)\n");
    
    return dpll_sock;
}

/**
 * Parse and validate command line arguments
 * @argc: Argument count
 * @argv: Argument vector
 * @config_file_path: Output pointer for config file path
 * @log_file_path: Output pointer for log file path
 * 
 * Returns: 0 on success, -1 on error, 1 if help was shown
 */
static int parse_and_validate_arguments(int argc, char *argv[],
                                       char **config_file_path,
                                       char **log_file_path)
{
    /* Parse command line arguments */
    static struct option long_options[] = {
        {"config",    required_argument, 0, 'c'},
        {"output",    required_argument, 0, 'o'},
        {"help",      no_argument,       0, 'h'},
        {"version",   no_argument,       0, 'v'},
        {0, 0, 0, 0}
    };
    
    int opt;
    *config_file_path = NULL;
    *log_file_path = NULL;
    
    while ((opt = getopt_long(argc, argv, "c:o:hv", long_options, NULL)) != -1) {
        switch (opt) {
            case 'c': {
                /* Validate config file path */
                if (strstr(optarg, "..")) {
                    fprintf(stderr, "Error: Config path contains '..' (path traversal not allowed)\n");
                    return -1;
                }
                /* Verify .json extension */
                const char *ext = strrchr(optarg, '.');
                if (!ext || strcmp(ext, ".json") != 0) {
                    fprintf(stderr, "Error: Config file must have .json extension\n");
                    return -1;
                }
                *config_file_path = optarg;
                break;
            }
            case 'o': {
                /* Validate log file path */
                if (strstr(optarg, "..")) {
                    fprintf(stderr, "Error: Log path contains '..' (path traversal not allowed)\n");
                    return -1;
                }
                *log_file_path = optarg;
                break;
            }
            case 'h':
                print_usage(argv[0]);
                return 1;  /* Help shown, exit gracefully */
            case 'v':
                printf("%s\n", DPLL_MGR_VERSION);
                return 1;  /* Version shown, exit gracefully */
            default:
                print_usage(argv[0]);
                return -1;
        }
    }
    
    /* Set default config path if not provided */
    if (*config_file_path == NULL) {
        *config_file_path = "config/dpll_mgr.json";
    }
    
    return 0;  /* Success */
}

/**
 * parse_log_level - Convert log level string to LogLevel enum
 * @level_str: Log level string ("ERROR", "INFO", "DEBUG", "RAW")
 *
 * Returns: LogLevel enum value, defaults to DPLL_LOG_LEVEL_INFO if invalid
 */
static LogLevel parse_log_level(const char *level_str)
{
    if (!level_str || level_str[0] == '\0') {
        return DPLL_LOG_LEVEL_INFO;  /* Default */
    }
    
    if (strcasecmp(level_str, "ERROR") == 0) return DPLL_LOG_LEVEL_ERROR;
    if (strcasecmp(level_str, "INFO") == 0) return DPLL_LOG_LEVEL_INFO;
    if (strcasecmp(level_str, "DEBUG") == 0) return DPLL_LOG_LEVEL_DEBUG;
    if (strcasecmp(level_str, "RAW") == 0) return DPLL_LOG_LEVEL_RAW;
    
    fprintf(stderr, "Warning: Unknown log level '%s', defaulting to INFO\n", level_str);
    return DPLL_LOG_LEVEL_INFO;
}

/**
 * load_uds_paths_from_config - Load FR/RX UDS paths from configuration
 * @fr_uds_path_out: Output pointer to resolved FR UDS path
 * @fr_uds_buf: Storage buffer for FR UDS path
 * @fr_uds_buf_size: Size of FR UDS buffer
 * @rx_uds_bufs: Storage buffers for RX UDS paths
 * @rx_uds_paths: Output array of RX UDS path pointers
 * @rx_count_out: Output count of RX UDS paths
 *
 * Returns: true on success, false on error
 */
static bool load_uds_paths_from_config(char **fr_uds_path_out,
                                       char *fr_uds_buf,
                                       size_t fr_uds_buf_size,
                                       char rx_uds_bufs[MAX_REMOTE_INSTANCES][MAX_PATH_LEN],
                                       char *rx_uds_paths[MAX_REMOTE_INSTANCES],
                                       int *rx_count_out)
{
    if (!fr_uds_path_out || !fr_uds_buf || !rx_uds_bufs || !rx_uds_paths || !rx_count_out) {
        pr_err("load_uds_paths_from_config: Invalid parameter(s)\n");
        return false;
    }

    /* Get local UDS path from config (ptp_bh channel) */
    const ChannelConfig *ch = config_get_channel("ptp_bh");
    if (!ch || ch->call_channel[0] == '\0') {
        pr_err("Error: ptp_bh not found in config\n");
        return false;
    }

    /* Extract UDS path from "uds:/path" format */
    const char *fr_path = ch->call_channel;
    if (strncmp(fr_path, "uds:", 4) == 0) {
        fr_path += 4;  /* Skip "uds:" prefix */
    }
    snprintf(fr_uds_buf, fr_uds_buf_size, "%s", fr_path);
    *fr_uds_path_out = fr_uds_buf;
    pr_dbg("Using local UDS path from config: %s\n", *fr_uds_path_out);

    /* Get remote UDS paths from config (ptp_0, ptp_1, ptp_2, etc.) */
    int rx_count = 0;
    for (int i = 0; i < MAX_REMOTE_INSTANCES; i++) {
        char channel_name[32];
        snprintf(channel_name, sizeof(channel_name), "ptp_%d", i);
        const ChannelConfig *ch_remote = config_get_channel(channel_name);
        if (ch_remote && ch_remote->call_channel[0] != '\0') {
            const char *rx_path = ch_remote->call_channel;
            if (strncmp(rx_path, "uds:", 4) == 0) {
                rx_path += 4;  /* Skip "uds:" prefix */
            }
            snprintf(rx_uds_bufs[rx_count], sizeof(rx_uds_bufs[rx_count]), "%s", rx_path);
            rx_uds_paths[rx_count] = rx_uds_bufs[rx_count];
            pr_dbg("Using receiver UDS path from config [%d]: %s\n", rx_count, rx_uds_paths[rx_count]);
            rx_count++;
        }
    }

    *rx_count_out = rx_count;
    if (*rx_count_out == 0) {
        pr_info("No remote instances configured\n");
    }

    return true;
}

/**
 * Initialize application state
 */
static bool initialize_state(AppState *state, const char *fr_uds_path,
                            char **rx_uds_paths, int rx_count)
{
    memset(state, 0, sizeof(AppState));
    
    /* Setup local ptp4l connection - direct UDS path */
    int ret = snprintf(state->fr_uds_path, sizeof(state->fr_uds_path), "%s", fr_uds_path);
    if (ret < 0 || ret >= (int)sizeof(state->fr_uds_path)) {
        pr_err("Path truncation detected\n");
        return false;
    }

    state->local_socket_fd = create_uds_socket(state->fr_uds_path, &state->local_peer_addr);
    if (state->local_socket_fd < 0) {
        pr_err("Failed to create socket for local ptp4l\n");
        return false;
    }

    pr_dbg("Connected to local ptp4l at %s\n", state->fr_uds_path);

    /* Liveness (Signal 1): seed last_ptp_rx_time to "now" so the
     * RX-silence backstop does not false-trip before the first message arrives
     * (the first subscription-ack can be up to ~SUBSCRIPTION_DURATION-10s away).
     * memset(0) above would otherwise make now - 0 exceed the timeout at boot. */
    clock_gettime(CLOCK_MONOTONIC, &state->last_ptp_rx_time);

    /* GNSS/ts2phc liveness fields (ts2phc_down, ts2phc_probe_fail_count,
     * last_ts2phc_probe) are left at the memset(0) default: last_ts2phc_probe=0
     * lets the first probe run promptly on the first tick, and a single early
     * fail is below the 2-strike threshold, so there is no boot false-trip. */

    /* Setup remote ptp4l connections - only store valid remotes */
    int valid_index = 0;
    int invalid_remotes = 0;
    
    for (int i = 0; i < rx_count && valid_index < MAX_REMOTE_INSTANCES; i++) {
        int temp_socket_fd = create_uds_socket(rx_uds_paths[i], &state->remotes[valid_index].peer_addr);
        if (temp_socket_fd < 0) {
            pr_err("Warning: Failed to connect to remote %d (%s)\n", i, rx_uds_paths[i]);
            invalid_remotes++;
            continue;
        }

        /* Store valid remote */
        int ret = snprintf(state->remotes[valid_index].uds_path, 
                          sizeof(state->remotes[valid_index].uds_path),
                          "%s", rx_uds_paths[i]);
        if (ret < 0 || ret >= (int)sizeof(state->remotes[valid_index].uds_path)) {
            pr_err("Path truncation detected\n");
            close(temp_socket_fd);
            invalid_remotes++;
            continue;
        }
        state->remotes[valid_index].socket_fd = temp_socket_fd;
        state->remotes[valid_index].active = true;
        pr_dbg("Connected to remote ptp4l %d at %s\n", valid_index, state->remotes[valid_index].uds_path);
        valid_index++;
    }
    
    /* Update receiver count to reflect only valid remotes */
    state->rx_count = valid_index;
    
    /* Print UDS validation summary */
    pr_dbg("========== Remote UDS Validation Summary ==========\n");
    pr_dbg("Total remotes attempted: %d\n", rx_count);
    pr_dbg("Valid remotes: %d\n", valid_index);
    pr_dbg("Invalid remotes: %d\n", invalid_remotes);
    pr_dbg("===================================================\n\n");
    
    pr_dbg("Initialization done successfully\n");

    /* Setup ts2phc socket for gearshift (SW_BASED mode) */
    state->ts2phc_socket_fd = -1;
    const ChannelConfig *ts2_ch = config_get_channel("ts2_0");
    if (ts2_ch && ts2_ch->call_channel[0] != '\0') {
        const char *ts2_path = ts2_ch->call_channel;
        if (strncmp(ts2_path, "uds:", 4) == 0)
            ts2_path += 4;

        char ts2_local[108];
        int lret = snprintf(ts2_local, sizeof(ts2_local),
                            "/var/run/dpll_mgr/timing_mgr.%d.ts2", getpid());
        if (lret > 0 && lret < (int)sizeof(ts2_local)) {
            unlink(ts2_local);
            int ts2_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
            if (ts2_fd >= 0) {
                struct sockaddr_un la;
                memset(&la, 0, sizeof(la));
                la.sun_family = AF_UNIX;
                snprintf(la.sun_path, sizeof(la.sun_path), "%s", ts2_local);
                if (bind(ts2_fd, (struct sockaddr *)&la, sizeof(la)) == 0 &&
                    chmod(ts2_local, 0660) == 0) {
                    int flags = fcntl(ts2_fd, F_GETFL, 0);
                    if (flags >= 0) {
                        if (fcntl(ts2_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
                            pr_err("Failed to set O_NONBLOCK on ts2phc socket: %s\n",
                                      strerror(errno));
                            close(ts2_fd);
                            unlink(ts2_local);
                            return -1;
                        }
                    }
                    size_t ts2_path_len = strlen(ts2_path);
                    if (ts2_path_len >= sizeof(state->ts2phc_peer_addr.sun_path)) {
                        pr_err("ts2phc peer path too long: %s\n", ts2_path);
                        close(ts2_fd);
                        unlink(ts2_local);
                    } else {
                        state->ts2phc_socket_fd = ts2_fd;
                        memset(&state->ts2phc_peer_addr, 0, sizeof(state->ts2phc_peer_addr));
                        state->ts2phc_peer_addr.sun_family = AF_UNIX;
                        memcpy(state->ts2phc_peer_addr.sun_path, ts2_path, ts2_path_len + 1);
                        pr_dbg("ts2phc socket bound: local=%s peer=%s\n", ts2_local, ts2_path);
                    }
                } else {
                    pr_err("Failed to bind ts2phc socket: %s\n", strerror(errno));
                    close(ts2_fd);
                    unlink(ts2_local);
                }
            } else {
                pr_err("Failed to create ts2phc socket: %s\n", strerror(errno));
            }
        }
    } else {
        pr_info("ts2_0 channel not configured, ts2phc gearshift unavailable\n");
    }

    /* Setup second ts2phc socket (ts2_1) for gearshift — the E830 fronthaul
     * path on a two-ts2phc GNR-D config. Mirror of the ts2_0 block above with
     * a distinct local socket name. Graceful when ts2_1 is absent: leave
     * ts2phc1_socket_fd = -1 and continue (one-instance deployments). */
    state->ts2phc1_socket_fd = -1;
    const ChannelConfig *ts2_1_ch = config_get_channel("ts2_1");
    if (ts2_1_ch && ts2_1_ch->call_channel[0] != '\0') {
        const char *ts2_1_path = ts2_1_ch->call_channel;
        if (strncmp(ts2_1_path, "uds:", 4) == 0)
            ts2_1_path += 4;

        char ts2_1_local[108];
        int lret = snprintf(ts2_1_local, sizeof(ts2_1_local),
                            "/var/run/dpll_mgr/timing_mgr.%d.ts2_1", getpid());
        if (lret > 0 && lret < (int)sizeof(ts2_1_local)) {
            unlink(ts2_1_local);
            int ts2_1_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
            if (ts2_1_fd >= 0) {
                struct sockaddr_un la;
                memset(&la, 0, sizeof(la));
                la.sun_family = AF_UNIX;
                snprintf(la.sun_path, sizeof(la.sun_path), "%s", ts2_1_local);
                if (bind(ts2_1_fd, (struct sockaddr *)&la, sizeof(la)) == 0 &&
                    chmod(ts2_1_local, 0660) == 0) {
                    int flags = fcntl(ts2_1_fd, F_GETFL, 0);
                    if (flags >= 0) {
                        if (fcntl(ts2_1_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
                            pr_err("Failed to set O_NONBLOCK on ts2_1 socket: %s\n",
                                      strerror(errno));
                            close(ts2_1_fd);
                            unlink(ts2_1_local);
                            return -1;
                        }
                    }
                    size_t ts2_1_path_len = strlen(ts2_1_path);
                    if (ts2_1_path_len >= sizeof(state->ts2phc1_peer_addr.sun_path)) {
                        pr_err("ts2_1 peer path too long: %s\n", ts2_1_path);
                        close(ts2_1_fd);
                        unlink(ts2_1_local);
                    } else {
                        state->ts2phc1_socket_fd = ts2_1_fd;
                        memset(&state->ts2phc1_peer_addr, 0, sizeof(state->ts2phc1_peer_addr));
                        state->ts2phc1_peer_addr.sun_family = AF_UNIX;
                        memcpy(state->ts2phc1_peer_addr.sun_path, ts2_1_path, ts2_1_path_len + 1);
                        pr_dbg("ts2_1 socket bound: local=%s peer=%s\n", ts2_1_local, ts2_1_path);
                    }
                } else {
                    pr_err("Failed to bind ts2_1 socket: %s\n", strerror(errno));
                    close(ts2_1_fd);
                    unlink(ts2_1_local);
                }
            } else {
                pr_err("Failed to create ts2_1 socket: %s\n", strerror(errno));
            }
        }
    } else {
        pr_info("ts2_1 channel not configured, second ts2phc gearshift unavailable\n");
    }

    /* Initialize status tracking fields */
    state->gear_ptp_bh = GEAR_IDLE;
    state->gear_ts2_0 = GEAR_DRIVE;
    /* ts2_1 (E830) holds DRIVE custody at all times (never parked) — D5. */
    state->gear_ts2_1 = GEAR_DRIVE;
    state->prev_lock_status = DPLL_LOCK_STATUS_UNLOCKED;
    state->ever_locked = false;

    return true;
}

/**
 * Main function
 */
#ifndef UNIT_TEST_BUILD
int main(int argc, char *argv[]) 
{
    char *config_path = NULL;
    char *log_file_path = NULL;
    
    /* Parse and validate command line arguments */
    int parse_result = parse_and_validate_arguments(argc, argv, &config_path, &log_file_path);
    if (parse_result != 0) {
        return (parse_result > 0) ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    
    /* Initialize logging early (before config) so all logs go to file */
    initialize_logging_early(log_file_path);
    
    /* Initialize configuration from JSON file */
    if (config_init(config_path) != 0) {
        pr_err("Failed to load configuration from %s\n", config_path);
        return EXIT_FAILURE;
    }

    /* Validate semantic correctness of parsed config */
    if (config_validate() != 0) {
        sd_notifyf(0, "STATUS=Config validation failed");
        return EXIT_FAILURE;
    }

    /* Load timing delay table from timing_delays.json */
#ifdef DPLL_ZL3073X_TIMING_DELAYS
    timing_delays_init("config/timing_delays.json");
#endif
    
    /* Load UDS paths from config */
    static char fr_uds_buf[MAX_PATH_LEN];
    char *fr_uds_path = NULL;
    static char remote_uds_bufs[MAX_REMOTE_INSTANCES][MAX_PATH_LEN];
    char *rx_uds_paths[MAX_REMOTE_INSTANCES];
    int rx_count = 0;
    if (!load_uds_paths_from_config(&fr_uds_path,
                                    fr_uds_buf,
                                    sizeof(fr_uds_buf),
                                    remote_uds_bufs,
                                    rx_uds_paths,
                                    &rx_count)) {
        return EXIT_FAILURE;
    }
    
    /* Set log level from config */
    if (g_config.manager.log_level[0] != '\0') {
        /* Use config file setting */
        g_log_level = parse_log_level(g_config.manager.log_level);
        pr_info("Log level set from config: %s\n", g_config.manager.log_level);
    } else {
        /* Default to INFO */
        g_log_level = DPLL_LOG_LEVEL_INFO;
        pr_info("Log level defaulting to: INFO\n");
    }
    
    /* Print loaded configuration - only if DEBUG is enabled */
    if (g_log_level >= DPLL_LOG_LEVEL_DEBUG) {
        config_print();
    }

    /* Setup signal handlers */
    if (setup_signals() < 0) {
        pr_err("Failed to setup signal handlers\n");
        return EXIT_FAILURE;
    }

    /* Ensure runtime directory exists */
    if (ensure_runtime_directory() < 0) {
        pr_err("Failed to setup runtime directory\n");
        return EXIT_FAILURE;
    }

    /* Create status file directory for external consumers */
    if (mkdir(STATUS_FILE_DIR, 0755) < 0 && errno != EEXIST) {
        pr_err("Failed to create status directory %s: %s\n",
                  STATUS_FILE_DIR, strerror(errno));
    }

    /* Initialize application state */
    AppState state;
    if (!initialize_state(&state, fr_uds_path, rx_uds_paths, rx_count)) {
        pr_err("Failed to initialize application\n");
        return EXIT_FAILURE;
    }

    /* Parse and populate priority table for EEC (DPLL0_FREQ) */
    pr_dbg("Parsing EEC pin priority map from dpll0 configuration...\n");
    if (config_parse_priority_map(g_config.dpll0.pin_priority_map,
                                   state.eec_priority_table,
                                   sizeof(state.eec_priority_table) / sizeof(state.eec_priority_table[0])) == 0) {
        pr_dbg("EEC priority table populated successfully\n");
    } else {
        pr_err("Failed to parse EEC priority map from dpll0.pin_priority_map\n");
    }

    /* Parse and populate priority table for PPS (DPLL1_PHASE) */
    pr_dbg("Parsing PPS pin priority map from dpll1 configuration...\n");
    if (config_parse_priority_map(g_config.dpll1.pin_priority_map,
                                   state.pps_priority_table,
                                   sizeof(state.pps_priority_table) / sizeof(state.pps_priority_table[0])) == 0) {
        pr_dbg("PPS priority table populated successfully\n");
    } else {
        pr_err("Failed to parse PPS priority map from dpll1.pin_priority_map\n");
    }
    
    /* Populate clock parameters from configuration */
    populate_clock_parameters_from_config(&state);
    
    /* Initialize all interfaces (PTP, GNSS, DPLL) */
    struct ynl_sock *dpll_sock = initialize_interfaces(&state);
    if (!dpll_sock) {
        pr_err("Interface initialization failed (no GM or DPLL unavailable). Exiting.\n");
        cleanup_state(&state);
        config_cleanup();
        if (g_log_file) {
            fclose(g_log_file);
            g_log_file = NULL;
        }
        return EXIT_FAILURE;
    }

    /* Apply pin priorities to DPLL after interface initialization */
    /* Apply dpll0 map to EEC device */
    pr_info("Applying pin priorities to EEC device (device %u)...\n", state.eec_dpll_device_id);
    apply_pin_priorities(dpll_sock, state.eec_dpll_device_id, state.eec_priority_table,
                        sizeof(state.eec_priority_table) / sizeof(state.eec_priority_table[0]));

    /* Apply dpll1 map to PPS device */
    pr_info("Applying pin priorities to PPS device (device %u)...\n", state.pps_dpll_device_id);
    apply_pin_priorities(dpll_sock, state.pps_dpll_device_id, state.pps_priority_table,
                        sizeof(state.pps_priority_table) / sizeof(state.pps_priority_table[0]));

    /* Apply timing-delay phase compensation from timing_delays.json */
#ifdef DPLL_ZL3073X_TIMING_DELAYS
    pr_info("Applying timing-delay phase compensation from timing_delays.json\n");
    if (apply_timing_delays_phase_adjust(dpll_sock) != 0)
        pr_err("Some timing-delay phase adjustments failed; continuing\n");
#endif

    /* Initialize local context by reading clock parameters from current master */
    pr_dbg("Initializing local context with current clock data\n");
    read_clock_parameters_from_master(&state, dpll_sock);
    pr_info("Local context initialized.\n");
    
    /* Initialize previous master for transition detection */
    state.prev_master = state.current_master;
    
    /* Print initial master before entering main loop */
    pr_info("=== Initial Master Status ===\n");
    pr_info("Current Master: %s (index=%d)\n", 
             pin_source_to_string(state.current_master), state.current_master);
    pr_info("Lock Status: %s\n", 
             state.lock_status == DPLL_LOCK_STATUS_LOCKED ?
              "LOCKED" :
             state.lock_status == DPLL_LOCK_STATUS_LOCKED_HO_ACQ ? "LOCKED_HO_ACQ" :
             state.lock_status == DPLL_LOCK_STATUS_UNLOCKED ? "UNLOCKED" :
             state.lock_status == DPLL_LOCK_STATUS_HOLDOVER ? "HOLDOVER" : "UNKNOWN");
    
    /* Align gear to initial master before entering main loop (SW_BASED only) */
    if (g_config.manager.operation_mode == OPERATION_MODE_SW_BASED) {
        pr_info("Applying initial gearshift for current master: %s\n",
                 pin_source_to_string(state.current_master));
        handle_sw_based_failover(&state, state.current_master);
    }

    /* Perform initial clock adjustment before entering main loop */
    if (g_config.manager.operation_mode != OPERATION_MODE_SW_BASED) {
       pr_dbg("Initial Clock Adjustment\n");
       if (perform_clock_phase_adjust(&state, -state.master_offset) != 0) {
           pr_err("Initial clock phase adjustment failed. Exiting application.\n");
           cleanup_state(&state);
           config_cleanup();
           if (g_log_file) {
              fclose(g_log_file);
              g_log_file = NULL;
           }
           return EXIT_FAILURE;
       }
    }
    
    /* Main loop - dispatches to the event-based or poll-based implementation
     * selected at build time (BUILD_MODE=event or BUILD_MODE=poll). */
    /* Set ever_locked if DPLL is already locked at startup */
    if (state.lock_status == DPLL_LOCK_STATUS_LOCKED ||
        state.lock_status == DPLL_LOCK_STATUS_LOCKED_HO_ACQ) {
        state.ever_locked = true;
    }
    state.prev_lock_status = state.lock_status;

    update_pin_states(&state, dpll_sock);
    write_status_json(&state);
    pr_info("Initial status.json written to %s\n", STATUS_FILE_PATH);
    run_main_loop(&state, dpll_sock);

    /* Signal systemd that we are shutting down */
    sd_notify(0, "STOPPING=1");
    pr_info("Shutting down...\n");
    restore_ptp_pins_on_exit(&state);
    cleanup_state(&state);
    
    /* Cleanup configuration */
    config_cleanup();
    
    /* Close log file or syslog */
    if (g_log_file) {
        fclose(g_log_file);
        g_log_file = NULL;
    } else {
        closelog();
    }
    
    return EXIT_SUCCESS;
}
#endif /* UNIT_TEST_BUILD */
