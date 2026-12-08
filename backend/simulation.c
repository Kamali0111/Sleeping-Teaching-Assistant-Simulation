/* =====================================================================
 * simulation.c - Sleeping Teaching Assistant (POSIX pthreads + semaphores)
 *
 * Based on the original console / GTK implementation in ~/project,
 * extended with bookkeeping (states, statistics, event ring buffer) so a
 * web dashboard can visualise the real threads.
 *
 * Synchronisation objects:
 *   chairs          counting semaphore, value = number of free chairs
 *   student_ready   counting semaphore, value = students waiting for the TA
 *   student_done[i] binary semaphore, TA -> student i "your turn"
 *   mtx             mutex protecting every shared variable below
 *   ctrl            mutex serialising start / stop / reset
 *
 * Student: program -> sem_trywait(chairs) -> enqueue -> sem_post(student_ready)
 *          -> sem_wait(student_done[i]) -> leave chair -> program ...
 * TA:      sem_wait(student_ready) -> dequeue -> sem_post(student_done[id])
 *          -> help -> sem_post(chairs) -> repeat
 * ===================================================================== */
#define _GNU_SOURCE
#include "simulation.h"

#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------------------------------------------------------------
 * POSIX synchronisation primitives
 * --------------------------------------------------------------------- */
static sem_t chairs;                              /* free waiting chairs      */
static sem_t student_ready;                       /* students needing help    */
static sem_t student_done[SIM_MAX_STUDENTS];      /* TA -> one student        */

static pthread_mutex_t mtx  = PTHREAD_MUTEX_INITIALIZER;  /* shared state    */
static pthread_mutex_t ctrl = PTHREAD_MUTEX_INITIALIZER;  /* lifecycle       */

/* ---------------------------------------------------------------------
 * Threads and control flags
 * --------------------------------------------------------------------- */
static pthread_t ta_tid;
static pthread_t student_tid[SIM_MAX_STUDENTS];
static int       student_arg[SIM_MAX_STUDENTS];
static int       threads_alive = 0;       /* guarded by ctrl */

static atomic_int running    = 0;
static atomic_int generation = 1;

/* ---------------------------------------------------------------------
 * Shared state, guarded by mtx
 * --------------------------------------------------------------------- */
static int    n_students = 5;
static int    n_chairs   = 3;
static double speed      = 1.0;

static int waiting = 0;                   /* students on chairs           */
static int queue[SIM_MAX_STUDENTS];       /* FIFO of waiting student ids  */
static int q_head = 0, q_tail = 0, q_len = 0;

static int ta_state   = TA_SLEEPING;
static int ta_current = -1;
static int s_state[SIM_MAX_STUDENTS];

static long sessions    = 0;
static long turned_away = 0;
static long events_total = 0;
static long frozen_ms   = 0;              /* uptime kept after stop       */

static struct timespec started_at;

static sim_event_t events[SIM_MAX_EVENTS];
static int ev_head = 0, ev_count = 0;

/* =====================================================================
 * Small helpers
 * ===================================================================== */
static long elapsed_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long)(now.tv_sec - started_at.tv_sec) * 1000L
         + (now.tv_nsec - started_at.tv_nsec) / 1000000L;
}

static double speed_value(void)
{
    pthread_mutex_lock(&mtx);
    double s = speed;
    pthread_mutex_unlock(&mtx);
    return s;
}

/* random duration between min_ms and max_ms, divided by the speed factor,
 * in 50 ms chunks so that Stop is honoured quickly */
static int sim_nap(unsigned int *seed, int min_ms, int max_ms)
{
    int span = max_ms - min_ms;
    if (span <= 0) span = 1;
    double s = speed_value();
    if (s < 0.1) s = 0.1;
    int ms = (int)((min_ms + (int)(rand_r(seed) % (unsigned int)span)) / s);
    if (ms < 5) ms = 5;

    while (ms > 0) {
        if (!atomic_load(&running)) return -1;
        int chunk = ms < 50 ? ms : 50;
        struct timespec ts = { chunk / 1000, (chunk % 1000) * 1000000L };
        nanosleep(&ts, NULL);
        ms -= chunk;
    }
    return 0;
}

/* sem_wait that re-checks the running flag every 200 ms so Stop and
 * server shutdown never hang on a semaphore. */
static int sem_wait_interruptible(sem_t *sem)
{
    struct timespec ts;
    while (atomic_load(&running)) {
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec  += 1;
            ts.tv_nsec -= 1000000000L;
        }
        if (sem_timedwait(sem, &ts) == 0) return 0;
        if (errno != ETIMEDOUT && errno != EINTR) return -1;
    }
    return -1;
}

/* =====================================================================
 * Event log (ring buffer) - the only lock users of the UI ever see
 * ===================================================================== */
static void clock_string(char *buf, size_t n)
{
    struct timespec t;
    struct tm tm;
    clock_gettime(CLOCK_REALTIME, &t);
    localtime_r(&t.tv_sec, &tm);
    snprintf(buf, n, "%02d:%02d:%02d.%03d",
             tm.tm_hour, tm.tm_min, tm.tm_sec,
             (int)(t.tv_nsec / 1000000L));
}

static void log_event(int level, int student, const char *fmt, ...)
{
    char text[176];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&mtx);
    sim_event_t *e = &events[ev_head];
    e->seq     = (int)++events_total;
    e->level   = level;
    e->student = student;
    clock_string(e->time, sizeof(e->time));
    snprintf(e->msg, sizeof(e->msg), "%s", text);
    ev_head = (ev_head + 1) % SIM_MAX_EVENTS;
    if (ev_count < SIM_MAX_EVENTS) ev_count++;
    pthread_mutex_unlock(&mtx);
}

/* =====================================================================
 * Wait queue helpers - caller must hold mtx
 * ===================================================================== */
static void queue_push(int id)
{
    if (q_len >= SIM_MAX_STUDENTS) return;
    queue[q_tail] = id;
    q_tail = (q_tail + 1) % SIM_MAX_STUDENTS;
    q_len++;
}

static int queue_pop(void)
{
    if (q_len == 0) return -1;
    int id = queue[q_head];
    q_head = (q_head + 1) % SIM_MAX_STUDENTS;
    q_len--;
    return id;
}

/* =====================================================================
 * Student thread
 * ===================================================================== */
static void *student_thread(void *arg)
{
    int id = *(int *)arg;
    unsigned int seed = (unsigned int)time(NULL)
                      ^ ((unsigned int)id * 2654435761u);

    pthread_mutex_lock(&mtx);
    s_state[id] = ST_PROGRAMMING;
    pthread_mutex_unlock(&mtx);
    log_event(EV_INFO, id, "Student %d starts programming", id);

    while (atomic_load(&running)) {
        /* 1. Program for a random time */
        if (sim_nap(&seed, 1500, 4000) != 0) break;
        if (!atomic_load(&running)) break;

        /* 2. Try to take a chair without blocking. If none is free the
         *    student leaves and goes back to programming (the classic
         *    "chairs full" rule of the problem). */
        if (sem_trywait(&chairs) != 0) {
            pthread_mutex_lock(&mtx);
            turned_away++;
            int c = n_chairs;
            pthread_mutex_unlock(&mtx);
            log_event(EV_TURN, id,
                      "Student %d: all %d chairs busy - leaves and keeps programming",
                      id, c);
            continue;
        }

        /* 3. Sit down, join the FIFO queue, become visible in the UI */
        pthread_mutex_lock(&mtx);
        queue_push(id);
        waiting++;
        s_state[id] = ST_WAITING;
        int w = waiting;
        int free_chairs_now = n_chairs - waiting;
        pthread_mutex_unlock(&mtx);

        log_event(EV_SIT, id,
                  "Student %d sits in a chair (waiting=%d, free chairs=%d)",
                  id, w, free_chairs_now);

        /* 4. Wake the TA, then block until the TA calls this student */
        sem_post(&student_ready);
        if (sem_wait_interruptible(&student_done[id]) != 0) break;
        if (!atomic_load(&running)) break;

        /* 5. Help finished (TA freed the chair and bumped statistics) */
        log_event(EV_INFO, id, "Student %d leaves the desk and resumes programming", id);
    }
    return NULL;
}

/* =====================================================================
 * TA thread
 * ===================================================================== */
static void *ta_thread(void *arg)
{
    (void)arg;
    unsigned int seed = (unsigned int)time(NULL) ^ 0x9E3779B9u;

    pthread_mutex_lock(&mtx);
    ta_state   = TA_SLEEPING;
    ta_current = -1;
    pthread_mutex_unlock(&mtx);
    log_event(EV_TA, -1, "TA is sleeping at the desk");

    while (atomic_load(&running)) {
        /* 1. Block until at least one student needs help */
        if (sem_wait_interruptible(&student_ready) != 0) break;
        if (!atomic_load(&running)) break;

        /* 2. Take the student that has been waiting longest */
        pthread_mutex_lock(&mtx);
        int id = queue_pop();
        if (id >= 0) {
            ta_state   = TA_HELPING;
            ta_current = id;
            s_state[id] = ST_HELP;
        }
        pthread_mutex_unlock(&mtx);

        if (id < 0) continue;              /* stale signal, go back to sleep */

        log_event(EV_TA, -1, "TA wakes up and calls student %d", id);
        log_event(EV_HELP, id, "TA is helping student %d", id);

        /* 3. Help for a random time */
        if (sim_nap(&seed, 1200, 3000) != 0) break;

        /* 4. Session complete: free the chair, update statistics */
        pthread_mutex_lock(&mtx);
        sessions++;
        if (waiting > 0) waiting--;
        s_state[id]  = ST_PROGRAMMING;
        ta_current   = -1;
        int more     = q_len > 0;
        ta_state     = more ? TA_HELPING : TA_SLEEPING;
        long done    = sessions;
        pthread_mutex_unlock(&mtx);

        sem_post(&chairs);
        sem_post(&student_done[id]);

        log_event(EV_HELP, id, "TA finished with student %d (session #%ld)", id, done);
        if (!more) log_event(EV_TA, -1, "Queue empty - TA goes back to sleep");
    }
    return NULL;
}

/* =====================================================================
 * Lifecycle
 * ===================================================================== */
static void clear_state_locked(void)
{
    waiting    = 0;
    q_head = q_tail = q_len = 0;
    ta_state   = TA_SLEEPING;
    ta_current = -1;
    for (int i = 0; i < SIM_MAX_STUDENTS; i++) s_state[i] = ST_PROGRAMMING;
}

/* requires ctrl to be held */
static void stop_locked(void)
{
    if (!threads_alive) return;

    atomic_store(&running, 0);

    pthread_join(ta_tid, NULL);
    for (int i = 0; i < n_students; i++) pthread_join(student_tid[i], NULL);

    sem_destroy(&chairs);
    sem_destroy(&student_ready);
    for (int i = 0; i < n_students; i++) sem_destroy(&student_done[i]);

    threads_alive = 0;

    pthread_mutex_lock(&mtx);
    frozen_ms = elapsed_ms();
    clear_state_locked();
    pthread_mutex_unlock(&mtx);

    log_event(EV_SYSTEM, -1, "Simulation stopped, all threads joined");
}

int sim_start(int students, int chairs_n, double sp)
{
    pthread_mutex_lock(&ctrl);
    if (threads_alive) {
        pthread_mutex_unlock(&ctrl);
        return -1;
    }

    if (students < 1) students = 1;
    if (students > SIM_MAX_STUDENTS) students = SIM_MAX_STUDENTS;
    if (chairs_n < 1) chairs_n = 1;
    if (chairs_n > SIM_MAX_CHAIRS) chairs_n = SIM_MAX_CHAIRS;
    if (sp < 0.25) sp = 0.25;
    if (sp > 4.0)  sp = 4.0;

    pthread_mutex_lock(&mtx);
    n_students = students;
    n_chairs   = chairs_n;
    speed      = sp;
    waiting    = 0;
    q_head = q_tail = q_len = 0;
    ta_state   = TA_SLEEPING;
    ta_current = -1;
    sessions    = 0;
    turned_away = 0;
    events_total = 0;
    ev_head = ev_count = 0;
    frozen_ms = 0;
    for (int i = 0; i < SIM_MAX_STUDENTS; i++) s_state[i] = ST_PROGRAMMING;
    clock_gettime(CLOCK_MONOTONIC, &started_at);
    atomic_fetch_add(&generation, 1);
    pthread_mutex_unlock(&mtx);

    if (sem_init(&chairs, 0, (unsigned)chairs_n) != 0 ||
        sem_init(&student_ready, 0, 0) != 0) {
        log_event(EV_SYSTEM, -1, "sem_init failed: %s", strerror(errno));
        pthread_mutex_unlock(&ctrl);
        return -1;
    }
    for (int i = 0; i < students; i++) {
        if (sem_init(&student_done[i], 0, 0) != 0) {
            log_event(EV_SYSTEM, -1, "sem_init failed: %s", strerror(errno));
            sem_destroy(&chairs);
            sem_destroy(&student_ready);
            pthread_mutex_unlock(&ctrl);
            return -1;
        }
    }

    atomic_store(&running, 1);
    log_event(EV_SYSTEM, -1, "Simulation started: %d students, %d chairs, %.2fx speed",
              students, chairs_n, sp);

    int created = 0;
    if (pthread_create(&ta_tid, NULL, ta_thread, NULL) != 0) {
        atomic_store(&running, 0);
        goto fail;
    }
    for (int i = 0; i < students; i++) {
        student_arg[i] = i;
        if (pthread_create(&student_tid[i], NULL, student_thread,
                           &student_arg[i]) != 0) {
            atomic_store(&running, 0);
            break;
        }
        created++;
    }
    if (created < students) {
        pthread_join(ta_tid, NULL);
        for (int i = 0; i < created; i++) pthread_join(student_tid[i], NULL);
fail:
        sem_destroy(&chairs);
        sem_destroy(&student_ready);
        for (int i = 0; i < students; i++) sem_destroy(&student_done[i]);
        log_event(EV_SYSTEM, -1, "Failed to create threads");
        pthread_mutex_unlock(&ctrl);
        return -1;
    }

    threads_alive = 1;
    pthread_mutex_unlock(&ctrl);
    return 0;
}

void sim_stop(void)
{
    pthread_mutex_lock(&ctrl);
    stop_locked();
    pthread_mutex_unlock(&ctrl);
}

void sim_reset(void)
{
    pthread_mutex_lock(&ctrl);
    stop_locked();

    pthread_mutex_lock(&mtx);
    sessions     = 0;
    turned_away  = 0;
    events_total = 0;
    ev_head = ev_count = 0;
    frozen_ms = 0;
    clear_state_locked();
    atomic_fetch_add(&generation, 1);
    pthread_mutex_unlock(&mtx);

    log_event(EV_SYSTEM, -1, "Simulation reset");
    pthread_mutex_unlock(&ctrl);
}

void sim_set_speed(double sp)
{
    if (sp < 0.25) sp = 0.25;
    if (sp > 4.0)  sp = 4.0;

    pthread_mutex_lock(&mtx);
    speed = sp;
    pthread_mutex_unlock(&mtx);
}

int sim_is_running(void)
{
    return atomic_load(&running) && threads_alive;
}

void sim_snapshot(sim_view_t *out)
{
    memset(out, 0, sizeof(*out));

    pthread_mutex_lock(&mtx);
    out->running     = atomic_load(&running);
    out->generation  = atomic_load(&generation);
    out->students    = n_students;
    out->chairs      = n_chairs;
    out->speed       = speed;
    out->waiting     = waiting;
    out->free_chairs = n_chairs - waiting;
    if (out->free_chairs < 0) out->free_chairs = 0;
    out->ta_state    = ta_state;
    out->ta_student  = ta_current;
    for (int i = 0; i < n_students; i++) out->student_state[i] = s_state[i];
    out->sessions_completed = sessions;
    out->turned_away        = turned_away;
    out->events_total       = events_total;
    out->uptime_ms = out->running ? elapsed_ms() : frozen_ms;

    int start = (ev_head - ev_count + SIM_MAX_EVENTS) % SIM_MAX_EVENTS;
    for (int i = 0; i < ev_count; i++) {
        out->events[i] = events[(start + i) % SIM_MAX_EVENTS];
    }
    out->event_count = ev_count;
    pthread_mutex_unlock(&mtx);
}

void sim_shutdown(void)
{
    sim_stop();
}
