/*
 * test_reconcile_ptp_pins.c unit test
 *
 * Proves the autonomous, GM-gated, write-on-change pin maintenance:
 *   - desired_ptp_pin_state(): pure GM-presence -> SELECTABLE/DISCONNECTED.
 *   - reconcile_ptp_pins(): drives handle_ptp_port_up/down ONLY when the live
 *     pin state differs from desired (never set-to-same-state), and treats a
 *     live CONNECTED pin as already satisfying a SELECTABLE desire.
 *
 * These assertions encode the cases:
 *   failover  : GM present + REF0N disconnected -> SELECTABLE asserted (enables failover)
 *   decay     : GM present + REF0N decayed to disconnected -> re-asserted (self-heal)
 *   steady    : GM present + REF0N already selectable/connected -> NO write
 *   no-GM     : GM absent  + REF0N selectable -> DISCONNECTED asserted (false-lock guard)
 *   steady    : GM absent  + REF0N already disconnected -> NO write
 *
 * reconcile_ptp_pins lives in ptp_protocol.c; we include that TU and stub the
 * two actuators (handle_ptp_port_up/down) with call counters. No framework;
 * non-zero exit = failed assertion.
 *
 * Build/run:  make -f Makefile.test test
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define UNIT_TEST_BUILD 1

#include "../hdr/dpll_manager.h"

/* --- actuator call counters (the "did we write HW?" observable) ------------ */
static int g_up_calls;
static int g_down_calls;

/* Stub the actuators BEFORE including the TU, so reconcile_ptp_pins calls these.
 * The TU's own handle_ptp_port_up/down definitions are compiled out via the
 * UNIT_TEST_STUB_ACTUATORS guard added around them. */
#define UNIT_TEST_STUB_ACTUATORS 1
void handle_ptp_port_up(AppState *s)   { s->ptp_pin_state = DPLL_PIN_STATE_SELECTABLE; g_up_calls++; }
void handle_ptp_port_down(AppState *s) { (void)s; g_down_calls++; }

/* Pull in the unit under test. */
#include "../src/ptp_protocol.c"

/* --- daemon-symbol stubs that ptp_protocol.c references ------------------- */
GlobalConfig g_config;
/* Logging globals live in dpll_manager.c (not included here); define them so
 * ptp_protocol.c's pr_* macros link. */
FILE *g_log_file = NULL;
LogLevel g_log_level = DPLL_LOG_LEVEL_INFO;
/* ptp_protocol.c references this (dpll_manager.c, not included here). */
void process_dpll_master_state(AppState *s, struct ynl_sock *d) { (void)s; (void)d; }

/* helper: run one reconcile with a given gm_present + live REF0N state,
 * return via out-params how many up/down writes happened. port_down models the
 * ptp4l-liveness flag (true = ptp4l dead/wedged). */
static void run_live(bool gm_present, bool port_down, enum dpll_pin_state live,
                     int *ups, int *downs)
{
    AppState st;
    memset(&st, 0, sizeof(st));
    st.pps_dpll_device_id = 1;              /* non-zero so reconcile proceeds */
    st.is_ptp_connected_to_gm = gm_present;
    st.ptp_port_down = port_down;
    st.pin_states[SDP0_REF0N].pps_state = live;
    g_up_calls = 0;
    g_down_calls = 0;
    reconcile_ptp_pins(&st);
    *ups = g_up_calls;
    *downs = g_down_calls;
}

/* legacy helper: ptp4l alive (port_down=false). */
static void run(bool gm_present, enum dpll_pin_state live,
                int *ups, int *downs)
{
    run_live(gm_present, false, live, ups, downs);
}

/* helper: run restore_ptp_pins_on_exit with a given ptp_pin_state; returns the
 * number of handle_ptp_port_up writes. */
static int run_restore(enum dpll_pin_state pin_state, bool with_sock, __u32 pps_id)
{
    static int dummy;                       /* any non-NULL ynl_sock pointer */
    AppState st;
    memset(&st, 0, sizeof(st));
    st.pps_dpll_device_id = pps_id;
    st.dpll_sock = with_sock ? (struct ynl_sock *)&dummy : NULL;
    st.ptp_pin_state = pin_state;
    g_up_calls = 0;
    g_down_calls = 0;
    restore_ptp_pins_on_exit(&st);
    return g_up_calls;
}

#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL %s\n", msg); failures++; } \
    else         { printf("PASS %s\n", msg); } \
} while (0)

int main(void)
{
    int failures = 0;
    int ups, downs;

    /* --- pure function --------------------------------------------------- */
    CHECK(desired_ptp_pin_state(true)  == DPLL_PIN_STATE_SELECTABLE,
          "desired(gm=true)=SELECTABLE");
    CHECK(desired_ptp_pin_state(false) == DPLL_PIN_STATE_DISCONNECTED,
          "desired(gm=false)=DISCONNECTED");

    /* --- failover: GM present, pin disconnected -> assert SELECTABLE ----- */
    run(true, DPLL_PIN_STATE_DISCONNECTED, &ups, &downs);
    CHECK(ups == 1 && downs == 0,
          "failover: gm+disconnected -> one UP (SELECTABLE) write");

    /* --- decay self-heal: same as above (decay returns pin to disconnected) */
    run(true, DPLL_PIN_STATE_DISCONNECTED, &ups, &downs);
    CHECK(ups == 1 && downs == 0,
          "decay: gm+disconnected -> re-assert SELECTABLE");

    /* --- steady (already selectable): NO write --------------------------- */
    run(true, DPLL_PIN_STATE_SELECTABLE, &ups, &downs);
    CHECK(ups == 0 && downs == 0,
          "steady: gm+selectable -> no write");

    /* --- live CONNECTED satisfies SELECTABLE desire: NO write ------------ */
    run(true, DPLL_PIN_STATE_CONNECTED, &ups, &downs);
    CHECK(ups == 0 && downs == 0,
          "connected satisfies selectable -> no write (don't force down)");

    /* --- no-GM guard: GM absent, pin selectable -> assert DISCONNECTED --- */
    run(false, DPLL_PIN_STATE_SELECTABLE, &ups, &downs);
    CHECK(ups == 0 && downs == 1,
          "no-GM: selectable -> one DOWN (DISCONNECTED) write");

    /* --- no-GM guard: GM absent, pin connected -> assert DISCONNECTED ---- */
    run(false, DPLL_PIN_STATE_CONNECTED, &ups, &downs);
    CHECK(ups == 0 && downs == 1,
          "no-GM: connected -> one DOWN (DISCONNECTED) write");

    /* --- steady (already disconnected): NO write ------------------------- */
    run(false, DPLL_PIN_STATE_DISCONNECTED, &ups, &downs);
    CHECK(ups == 0 && downs == 0,
          "steady: no-gm+disconnected -> no write");

    /* --- liveness override (dead ptp4l) ---------------------------------- *
     * When ptp4l dies, gm_present latches stale-true (no reply to refresh it),
     * so is_ptp_connected_to_gm stays true. The liveness flag ptp_port_down is
     * the fresh truth and MUST override: reconcile must NOT re-assert SELECTABLE
     * (that re-locks the dead, drifting SDP0 backhaul), and must disconnect a
     * still-live pin. */

    /* dead ptp4l + stale gm=true + pin just disconnected by the liveness guard
     * -> stay disconnected, do NOT re-enable (the regression this fix closes) */
    run_live(true, true, DPLL_PIN_STATE_DISCONNECTED, &ups, &downs);
    CHECK(ups == 0 && downs == 0,
          "liveness: stale-gm + port_down + disconnected -> no re-enable");

    /* dead ptp4l + stale gm=true + pin still selectable -> force DISCONNECTED */
    run_live(true, true, DPLL_PIN_STATE_SELECTABLE, &ups, &downs);
    CHECK(ups == 0 && downs == 1,
          "liveness: stale-gm + port_down + selectable -> one DOWN write");

    /* dead ptp4l + stale gm=true + DPLL already locked (CONNECTED) to the dead
     * backhaul -> force DISCONNECTED (break the false lock) */
    run_live(true, true, DPLL_PIN_STATE_CONNECTED, &ups, &downs);
    CHECK(ups == 0 && downs == 1,
          "liveness: stale-gm + port_down + connected -> one DOWN write");

    /* genuine recovery: ptp4l alive again (port_down cleared by a real
     * PORT_DATA_SET SLAVE/UNCALIBRATED) + gm present + pin disconnected
     * -> re-assert SELECTABLE as normal (failover path still works) */
    run_live(true, false, DPLL_PIN_STATE_DISCONNECTED, &ups, &downs);
    CHECK(ups == 1 && downs == 0,
          "recovery: gm + !port_down + disconnected -> re-assert SELECTABLE");

    /* --- restore on exit ------------------------------------------------- *
     * puppet stops ptp4l before dpll-mgr; if the liveness guard fired in that
     * gap (or the no-GM guard had already disconnected the pins), REF0N is
     * disconnected at exit and the next configuration inherits it. */
    CHECK(run_restore(DPLL_PIN_STATE_DISCONNECTED, true, 1) == 1 && g_down_calls == 0,
          "exit: REF0N disconnected -> one UP (SELECTABLE) write, no DOWN");
    CHECK(run_restore(DPLL_PIN_STATE_SELECTABLE, true, 1) == 0,
          "exit: REF0N selectable -> no write");
    CHECK(run_restore(DPLL_PIN_STATE_CONNECTED, true, 1) == 0,
          "exit: REF0N connected -> no write");
    CHECK(run_restore((enum dpll_pin_state)0, true, 1) == 0,
          "exit: ptp_pin_state never set (REF0N not found) -> no write");
    CHECK(run_restore(DPLL_PIN_STATE_DISCONNECTED, true, 0) == 0,
          "exit: no PPS device id -> no write");
    CHECK(run_restore(DPLL_PIN_STATE_DISCONNECTED, false, 1) == 0,
          "exit: no dpll socket -> no write");
    restore_ptp_pins_on_exit(NULL);
    CHECK(1, "exit: NULL state does not crash");
    {
        /* idempotent: the (stubbed) port-up sets SELECTABLE, so a second call
         * writes nothing */
        static int dummy2;
        AppState st;
        memset(&st, 0, sizeof(st));
        st.pps_dpll_device_id = 1;
        st.dpll_sock = (struct ynl_sock *)&dummy2;
        st.ptp_pin_state = DPLL_PIN_STATE_DISCONNECTED;
        g_up_calls = 0;
        restore_ptp_pins_on_exit(&st);
        restore_ptp_pins_on_exit(&st);
        CHECK(g_up_calls == 1, "exit: called twice -> one write only");
    }

    if (failures) {
        printf("\n%d reconcile_ptp_pins assertion(s) FAILED\n", failures);
        return 1;
    }
    printf("\nAll reconcile_ptp_pins assertions PASSED\n");
    return 0;
}
