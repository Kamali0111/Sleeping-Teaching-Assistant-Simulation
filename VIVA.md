# Viva Preparation Sheet — Sleeping Teaching Assistant

Companion to `README.md` (kept separate on purpose). Every line number below refers to
**`backend/simulation.c`** (498 lines) as it stands in this project. Check them with:

```bash
sed -n '36,41p;213p;238,239p;264p;296,297p' backend/simulation.c
```

---

## 1. Primitive → line map

| # | Primitive | Declared | Initialised | Used at | Why it exists |
|---|-----------|----------|-------------|---------|---------------|
| 1 | `sem_t chairs` (counting) | L36 | `sem_init(&chairs, 0, chairs_n)` L374 | `sem_trywait(&chairs)` L213 (student takes a chair); `sem_post(&chairs)` L296 (TA frees it) | Its **value is the number of free chairs**. `sem_trywait` decrements atomically, so two students can never both claim the last chair. Address space is per-thread because it is the "empty slots" counter of the classic producer/consumer problem. |
| 2 | `sem_t student_ready` (counting) | L37 | `sem_init(&student_ready, 0, 0)` L375 | `sem_post` L238 (student sat down); `sem_wait_interruptible` L264 (TA) | Its value is **how many students are waiting**. The TA blocks here while it is 0, i.e. this is what puts the TA to sleep. Posting once per seated student means every waiting student generates exactly one TA wake-up. |
| 3 | `sem_t student_done[SIM_MAX_STUDENTS]` (binary each) | L38 | `sem_init(&student_done[i], 0, 0)` L381 | `sem_wait_interruptible(&student_done[id])` L239 (student blocks); `sem_post(&student_done[id])` L297 (TA releases *that* student) | One private signal per student. The TA knows the id it dequeued (L269), so it can wake exactly one thread. A single shared "done" semaphore would be wrong: the TA's post could release student 3 while student 7 is the one it actually helped. |
| 4 | `pthread_mutex_t mtx` | L40 | `PTHREAD_MUTEX_INITIALIZER`, static → no `pthread_mutex_init` needed | lock/unlock at L92-94 (`speed_value`), L159/168 (`log_event`), L200/202 (student init), L225-231 (sit down), L256-259 (TA init), L268-275 (dequeue), L286-294 (session complete), L333-336 (`stop_locked`), L356-372 (`sim_start` reset), L437-445 (`sim_reset`), L456-458 (`sim_set_speed`), L470-… (`sim_snapshot`) | Protects **all shared bookkeeping**: `waiting`, the FIFO `queue[]`, `ta_state`, `s_state[]`, `sessions`, `turned_away`, the event ring, `speed`, `started_at`. Semaphores only say *when* a thread may proceed; the mutex makes the multi-variable update look atomic to the UI thread and to the other worker. |
| 5 | `pthread_mutex_t ctrl` | L41 | `PTHREAD_MUTEX_INITIALIZER` | L343 (`sim_start`), L427 (`sim_stop`), L434 (`sim_reset`), held across `stop_locked()` | Serialises **lifecycle** operations. Start/stop/reset each destroy and re-create semaphores and threads; without this, two HTTP threads (or a stop racing a start) could `sem_destroy` a semaphore another thread is blocked on. It is a separate, coarser lock than `mtx` so a slow join never blocks the UI snapshot. |
| 6 | `pthread_t` + `pthread_create` | L46-47 | `pthread_create(&ta_tid, …)` L395, `pthread_create(&student_tid[i], …)` L401 | — | One thread per simulated person plus one TA thread — the concurrency is real, not a JS animation. |
| 7 | `pthread_join` | L324-325 | — | TA joined first, then all students, inside `stop_locked()` | Guarantees no thread is still executing before its semaphores are destroyed (L327-329) and before `threads_alive = 0`. Joining the TA first is safe because the TA only exits after `running` goes 0. |
| 8 | `sem_destroy` | L327-329, also L383-384 / L412-414 on error paths | — | after joins only | A destroyed semaphore must have no waiters; join-first gives that. On the `pthread_create` failure path the code joins whatever was created before destroying (L409-414) — the same rule. |
| 9 | `atomic_int running` | L51 | `atomic_store(&running, 1)` L390, `0` at L322/L396/L403 | read at L110, L124, L205, L240, L262, L265, L471 | Stop flag readable from any thread without taking `mtx`. Being `atomic_int` avoids a data race (UB) on a plain `int`; it is *not* a substitute for the mutex because it guards nothing else. |
| 10 | `atomic_int generation` | L52 | bumped at L371 (`sim_start`) and L444 (`sim_reset`) | `sim_snapshot` L472 | Lets the browser detect a new run/reset and drop its stale event cursor, so the log doesn't mix two runs. |
| 11 | `sem_timedwait` (inside the helper) | helper `sem_wait_interruptible` L121 | — | L131, `errno` check L132 | The reason Stop never hangs: every 200 ms the wait times out and re-checks `running`. Plain `sem_wait` on `student_ready`/`student_done` would block forever once `running` became 0. `_GNU_SOURCE` (L23) is needed for `sem_timedwait` on glibc. |
| 12 | `rand_r(&seed)` + `nanosleep` in `sim_nap` | L100 | — | L110 checks `running` every 50 ms chunk | Per-thread seed → no shared RNG and no lock; 50 ms chunks → Stop latency is bounded instead of one long sleep. |

### Order inside one student cycle (memorise this)

```
L205  while (running)
L209  sim_nap(1500–4000 ms)                    program
L213  sem_trywait(chairs)   fail → L214-220 turned_away++, programme again
L225  lock mtx; queue_push(id); waiting++; state=WAITING; unlock   (L231)
L238  sem_post(student_ready)                  "I need help"
L239  sem_wait_interruptible(student_done[id]) "wake me when it's my turn"
```

### Order inside one TA cycle

```
L264  sem_wait_interruptible(student_ready)    sleep until someone sits
L268  lock mtx; id = queue_pop(); state=HELPING; s_state[id]=HELP; unlock
L283  sim_nap(1200–3000 ms)                    help
L286  lock mtx; sessions++; waiting--; s_state[id]=PROGRAMMING; unlock
L296  sem_post(chairs)                         chair is free again
L297  sem_post(student_done[id])               release that exact student
```

### Two invariants examiners like to probe

1. **`chairs` value + `waiting` == `n_chairs`** at every quiescent point. `chairs` is
   decremented *before* `waiting` is incremented (L213 then L225), so for a few
   microseconds `waiting` is behind; that is harmless because the UI only reads a
   snapshot and `free_chairs` is clamped at 0 in `sim_snapshot`. The authoritative
   admission decision is the semaphore, never the `waiting` variable.
2. **Every `student_ready` post has exactly one `queue_pop`** (L238 → L269), and every
   `queue_pop` has exactly one `student_done[id]` post (L297). That is why the FIFO
   never underflows and no student waits forever. `if (id < 0) continue;` at L277 is
   the defensive branch for a stale signal.

---

## 2. Likely examiner questions (short answers)

**Q: Why a semaphore for chairs and not a mutex?**
A mutex has no value — it cannot represent "3 chairs". A counting semaphore's value *is*
the resource count, and `trywait` gives "take one or leave" in a single atomic step.

**Q: Why `sem_trywait` instead of `sem_wait` for chairs?**
The problem says a student who finds no free chair **leaves and comes back later**. `sem_wait`
would queue the student and change the problem into an unbounded waiting room (and would
let more than `n_chairs` students be "seated"). `trywait` returns `EAGAIN` immediately;
L213-221 count the turn-away and loop back to programming.

**Q: Why doesn't the student post `chairs` when it leaves?**
The chair is only free once the TA has finished the session — freeing it earlier would
let another student sit while the first is still being helped, breaking the capacity
bound. Hence the TA does it at L296, after the session completes.

**Q: Why per-student semaphores instead of one "TA is done" semaphore?**
A single semaphore has no identity. The TA would post once and an arbitrary student would
wake. `student_done[id]` makes the hand-off targeted: the TA dequeues id (L269) and posts
exactly that index (L297).

**Q: Could you use condition variables instead?**
Yes: one `pthread_cond_t` per student (or one cond + a `done[]` flag array) with
`pthread_cond_wait/signal`. Semaphores are used because the original solution did and the
problem is a counting-resource problem; they also keep the "post before wait is not lost"
property that condvars need a predicate to emulate.

**Q: Does `sem_post` before the matching `sem_wait` lose the signal?**
No. Semaphores are counters: a post with no waiter just increments the value up to
`SEM_VALUE_MAX`, and the later wait consumes it. That is exactly what happens when the TA
is still helping student A while student B sits down.

**Q: `sem_init(&s, 0, 0)` — what do the arguments mean?**
`pshared = 0` → shared between threads of this process, not between processes (that would
be 1 and would require a shared mapping). The third argument is the initial value:
`chairs_n` for chairs, `0` for the two signalling semaphores (nothing has happened yet).

**Q: Why `sem_destroy` and when is it legal?**
It releases the semaphore's resources; POSIX allows it only when no thread is blocked on
it. The code joins all threads first (L324-325) and only then destroys (L327-329). Destroying
while a thread is in `sem_wait` is undefined behaviour.

**Q: What does `mtx` protect that the semaphores don't?**
Everything the dashboard reads: `waiting`, the queue ring, `ta_state`, `ta_current`,
`s_state[]`, `sessions`, `turned_away`, `speed`, the event ring. Semaphores give ordering;
the mutex gives **mutual exclusion over a multi-statement update**, e.g. L286-294 updates
five fields that must be seen together.

**Q: Why is `ctrl` separate from `mtx`?**
Different granularity. `ctrl` is held across `pthread_join`, which can take hundreds of
milliseconds; if `sim_snapshot` needed that lock the UI would freeze on Stop. `mtx` is only
held for a few instructions, so polling stays responsive. Lock order is always
`ctrl → mtx` (L343→356, L434→437); `mtx` is never held while acquiring `ctrl`, so there is
no lock-order inversion.

**Q: Is there a deadlock?**
No. The waits form a chain, not a cycle: students wait on `chairs` (non-blocking) and
`student_done[i]`; the TA waits on `student_ready`. Only the TA signals students and only
students signal the TA, so no two threads wait on each other. `mtx` and `ctrl` are never
held while blocking on a semaphore (they are released before L238/L239/L264), so a lock is
never held across a wait.

**Q: Can a student be starved?**
Not indefinitely: the queue is FIFO (`queue_pop` takes `q_head`, L182-188) and each
session is bounded by `sim_nap`, so the longest wait is `(#waiting) × max help time`.
Turn-aways, however, can repeat forever — that is faithful to the problem statement, not a
bug.

**Q: What is the critical section here?**
Several short ones: the sit-down block (L225-231), the dequeue block (L268-275), the
session-completion block (L286-294), and event logging (L159-168). The actual "helping" and
"programming" work happens **outside** every lock, which is the point — never hold a lock
while sleeping.

**Q: Why is `running` atomic instead of mutex-protected?**
It is read on every 50 ms nap chunk and every 200 ms semaphore timeout by every thread.
A lock there would add contention and, worse, `sim_nap` is called inside operations that
must not take `mtx`. `atomic_int` gives a race-free flag with no blocking.

**Q: Stop while a student is blocked in `sem_wait` — how does it exit?**
`sem_wait_interruptible` (L121-136) uses `sem_timedwait` with a 200 ms deadline; each
timeout re-checks `running` and returns `-1`, so the thread leaves its loop and returns.
`stop_locked` sets `running = 0` (L322) *before* joining, so the timeout path is already
armed.

**Q: Why does `stop_locked` join the TA before the students?**
Either order works because both only exit on `running == 0`. Joining the TA first means
no new `student_done` posts can appear while students are being reaped; it also keeps the
code readable. Joining is mandatory before `sem_destroy`.

**Q: How does the web page see the state without racing the threads?**
`sim_snapshot` (L466-498) takes `mtx` once and copies scalars, per-student states and the
event ring into a caller-owned `sim_view_t`; HTTP threads only read that copy. No pointer
into shared state ever escapes the module, so the UI can never observe a half-updated
struct or a torn event.

**Q: What happens if `sem_init` fails halfway?**
Each failure path unwinds what was already created: `chairs`/`student_ready` are destroyed
before returning (L383-384), and on `pthread_create` failure the already-created threads are
joined and all semaphores destroyed (L409-414). `threads_alive` stays 0 so a retry is
possible.

**Q: Difference between a mutex and a binary semaphore?**
Ownership. A mutex must be unlocked by the thread that locked it and supports priority
inheritance; a semaphore has no owner, so one thread can post another's wait — which is
precisely what the TA needs. That is why the student→TA hand-off is a semaphore, not a mutex.

**Q: POSIX vs System V semaphores?**
These are POSIX `sem_t` (`sem_init/wait/post/trywait/timedwait/destroy`) — unnamed,
in-process, simple API with a single integer. SysV uses `semget/semop` with semaphore sets
and kernel-persistent ids, which needs cleanup and is overkill here.

**Q: Where is the bounded-buffer analogy?**
`chairs` = empty slots, `student_ready` = full slots, the FIFO array = the buffer, the TA =
consumer, students = producers. The difference from the textbook version: producers do not
block when the buffer is full, they drop the item (turn-away) — that is `sem_trywait`.

**Q: What if `chairs` is configured as 0?**
`sim_start` clamps to `chairs_n >= 1` (L351-352) and the API validates too, because the
classic problem is degenerate with no waiting room and `free_chairs` would go negative.

**Q: How would you extend it to two TAs?**
`student_ready` already supports it — just create a second TA thread; both block on the
same semaphore and each `sem_wait` consumes one post. `queue_pop` under `mtx` already hands
out distinct students. Only `ta_state`/`ta_current` would need to become arrays, and a
`sem_t` for "TA available" would no longer be needed.

**Q: Why is `_GNU_SOURCE` at the top?**
`sem_timedwait` (and `strdup`-style helpers) are exposed only with `_GNU_SOURCE`/`_POSIX_C_SOURCE >= 200112L`
on glibc. Without it the prototype is hidden and the call is an implicit-declaration error.

**Q: Why `-pthread` and not just `-lpthread`?**
`-pthread` defines `_REENTRANT`, picks the right thread-safe libc paths and adds the link
flags; `-lpthread` alone is not guaranteed to do the compile-time half.

---

## 3. "What breaks if…" rapid-fire

| Change | Consequence |
|--------|-------------|
| `sem_trywait` → `sem_wait` on chairs | Waiting room becomes unbounded; no turn-aways; `waiting` > `n_chairs`. |
| One shared `done` semaphore | Wrong student wakes; two students can be "helped" at once. |
| Drop `mtx` around `queue_push`/`queue_pop` | Corrupted ring indices, duplicate/lost ids, dashboard shows impossible states. |
| Drop `mtx` around `log_event` | Interleaved `ev_head` updates → overwritten/lost log entries, torn text. |
| Plain `sem_wait` instead of the timed helper | Stop and Ctrl+C hang forever; `pthread_join` never returns. |
| `sem_destroy` before join | Undefined behaviour / crashed waiters. |
| Drop `ctrl` | Concurrent start/stop can destroy a semaphore in use → hang or crash. |
| Free the chair before the session ends | More than `n_chairs` students seated; capacity invariant lost. |
| Read shared state directly in `api.c` | Data race, torn snapshots, crashes on reset. |
| Non-atomic `running` | Formally a data race (UB); compiler may cache the value in a register and never see the stop. |

---

## 4. 60-second whiteboard answer

> The TA is a thread blocked on the counting semaphore `student_ready`, whose value is the
> number of seated students. Each student programs, then tries to take one of `n_chairs`
> with `sem_trywait`; on failure it counts a turn-away and keeps programming. On success it
> pushes its id into a mutex-protected FIFO, posts `student_ready`, and blocks on its own
> binary semaphore `student_done[id]`. The TA wakes, pops the oldest id under the mutex,
> helps for a random time, then frees the chair (`sem_post(chairs)`), updates the statistics
> under the mutex and posts `student_done[id]` so exactly that student resumes. `mtx` guards
> all shared bookkeeping, `ctrl` serialises start/stop/reset, and `running` is atomic so
> Stop and Ctrl+C break every wait through `sem_timedwait` timeouts before the threads are
> joined and the semaphores destroyed. The dashboard never touches this state: it polls
> `/api/status`, which returns a copy taken under `mtx` in `sim_snapshot`.
