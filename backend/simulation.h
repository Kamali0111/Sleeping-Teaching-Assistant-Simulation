/* =====================================================================
 * simulation.h - Sleeping Teaching Assistant simulation engine
 *
 * Public interface of the POSIX pthreads + semaphores engine.
 * The engine owns one TA thread and N student threads.  HTTP threads
 * never touch the shared state directly: they call sim_start/sim_stop
 * and take thread-safe snapshots with sim_snapshot().
 * ===================================================================== */
#ifndef SIMULATION_H
#define SIMULATION_H

#define SIM_MAX_STUDENTS 20
#define SIM_MAX_CHAIRS   10
#define SIM_MAX_EVENTS   256

/* Student states (exported to the dashboard) */
enum {
    ST_PROGRAMMING = 0,   /* working on their own assignment  */
    ST_WAITING     = 1,   /* sitting on a waiting chair       */
    ST_HELP        = 2    /* at the TA desk, being helped     */
};

/* TA states */
enum {
    TA_SLEEPING = 0,
    TA_HELPING  = 1
};

/* Event levels, used by the UI for colours */
enum {
    EV_INFO   = 0,
    EV_SIT    = 1,
    EV_HELP   = 2,
    EV_TURN   = 3,
    EV_TA     = 4,
    EV_SYSTEM = 5
};

typedef struct {
    int  seq;             /* monotonically increasing event id        */
    int  level;           /* EV_*                                     */
    int  student;         /* student id, or -1 for the TA / system    */
    char time[24];        /* wall clock HH:MM:SS.mmm                  */
    char msg[176];
} sim_event_t;

typedef struct {
    int    running;
    int    generation;        /* bumped by start/reset, lets the UI
                                 detect a new run and clear its log     */
    int    students;
    int    chairs;
    double speed;
    int    waiting;
    int    free_chairs;
    int    ta_state;
    int    ta_student;        /* -1 when nobody is at the desk         */
    int    student_state[SIM_MAX_STUDENTS];
    long   sessions_completed;
    long   turned_away;
    long   events_total;
    long   uptime_ms;
    int    event_count;
    sim_event_t events[SIM_MAX_EVENTS];
} sim_view_t;

/* Start a fresh run. Config is clamped to the legal ranges.
 * Returns 0 on success, -1 when a run is already active. */
int  sim_start(int students, int chairs, double speed);

/* Stop the run: signals the workers, joins every thread, destroys the
 * semaphores and mutexes. Safe to call when already stopped. */
void sim_stop(void);

/* Stop (if needed) and clear statistics / events / student states. */
void sim_reset(void);

/* Runtime speed multiplier, 0.25x .. 4.00x. Applied to every delay. */
void sim_set_speed(double speed);

int  sim_is_running(void);

/* Copy a consistent picture of the shared state into *out.
 * Thread safe: takes the state mutex for the whole copy. */
void sim_snapshot(sim_view_t *out);

/* Stop and release everything (used on server shutdown). */
void sim_shutdown(void);

#endif /* SIMULATION_H */
