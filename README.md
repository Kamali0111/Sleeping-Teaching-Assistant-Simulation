# Sleeping Teaching Assistant — Linux Web Simulation

A real implementation of the classic **Sleeping Teaching Assistant** Operating
Systems problem, running on Linux (Ubuntu via WSL) as a C backend with real
POSIX threads and semaphores, plus a browser dashboard.

The simulation is **not** JavaScript: the browser only visualises state
produced by one TA thread and N student threads inside the C process.

---

## 1. Requirements

Ubuntu / WSL with GCC and make:

```bash
sudo apt update
sudo apt install -y build-essential
```

Check:

```bash
gcc --version
make --version
```

Only the standard C library and POSIX libraries are used; no third-party
packages, no Node.js, no Python.

---

## 2. Run it

```bash
cd ~/sleeping-ta-web
./run.sh
```

Then open **http://localhost:8081**.

If port 8081 is busy:

```bash
PORT=8082 ./run.sh
```

Build without running:

```bash
cd ~/sleeping-ta-web/backend
make            # produces ./sleeping-ta-server
make clean      # remove objects and the binary
```

Run the binary directly:

```bash
./backend/sleeping-ta-server 8081
```

Stop everything with `Ctrl+C`. The server ignores the signal long enough to
set the stop flag, wake every thread, `pthread_join` them, call `sem_destroy`
on the semaphores and close the socket.

---

## 3. Project structure

```text
sleeping-ta-web/
├── backend/
│   ├── server.c        Linux HTTP server: sockets, static files, threads
│   ├── simulation.c    pthreads + semaphores simulation engine
│   ├── simulation.h    engine interface (snapshot structs, states, events)
│   ├── api.c           JSON API: parse requests, build responses
│   ├── api.h
│   └── Makefile        gcc build (make / make run / make clean)
├── frontend/
│   ├── index.html      dashboard markup
│   ├── css/style.css   dark responsive theme
│   └── js/
│       ├── api.js      fetch() wrappers for the C API
│       └── app.js      polling, rendering, controls
├── run.sh              build + launch on port 8081
└── README.md
```

Your original programs in `~/project` (`sleeping.c`, `sleep.c`,
`sleeping_ta.c`, plus their compiled binaries) were **not modified**. The web
engine keeps the same design and extends it with state bookkeeping so the
dashboard can draw what the threads are doing.

---

## 4. How the simulation works (viva notes)

### The problem

A TA sits in an office with **N chairs** outside. Students program for a while,
then need help. If a chair is free the student sits and waits; if all chairs are
full the student leaves and keeps programming. The TA sleeps until a student
needs help, helps exactly one student at a time, then takes the next one.

### Synchronisation objects (`backend/simulation.c`)

| Object | Type | Meaning |
|---|---|---|
| `chairs` | `sem_t`, counting | number of free chairs; initialised with `sem_init(&chairs, 0, chair_count)` |
| `student_ready` | `sem_t`, counting | how many students are waiting for the TA (0 initially) |
| `student_done[i]` | `sem_t`, binary (one per student) | TA signals "student *i*, your turn" |
| `mtx` | `pthread_mutex_t` | protects the wait queue, states, statistics and event ring buffer |
| `ctrl` | `pthread_mutex_t` | serialises start / stop / reset so two HTTP requests cannot join threads at once |

### Student thread

1. `sim_nap()` — "programming" for a random duration.
2. `sem_trywait(&chairs)` — **non-blocking** acquire. Failure means every chair
   is taken, so the student logs "all chairs busy", increments
   `turned_away`, and goes back to programming. This is why a *try*-wait is
   used instead of `sem_wait`: a student must never block outside the office.
3. On success: push the student id into a FIFO under `mtx`, set state
   `WAITING`, then `sem_post(&student_ready)`.
4. `sem_wait(&student_done[id])` — sleeps until the TA calls this student.
   The wrapper `sem_wait_interruptible()` uses `sem_timedwait()` with a 200 ms
   deadline so Stop/shutdown is never blocked forever.
5. When the TA finishes, the chair is already released, so the student just
   resumes programming.

### TA thread

1. `sem_wait(&student_ready)` — sleeps while the counting semaphore is 0.
2. Pops the **longest-waiting** student from the FIFO (`queue_pop`), marks the
   TA `HELPING` and the student `HELP`.
3. `sem_post(&student_done[id])` — wakes that exact student (this is why each
   student has a private semaphore; one shared semaphore could wake the wrong
   thread and break the visualisation).
4. Helps for a random duration.
5. Under `mtx`: `sessions++`, `waiting--`, student back to `PROGRAMMING`,
   TA back to `SLEEPING` if the queue is empty.
6. `sem_post(&chairs)` and `sem_post(&student_done[id])`, then loops back to
   step 1.

### Why mutex *and* semaphores?

Semaphores handle **ordering and capacity** (how many chairs, who may proceed).
A mutex handles **mutual exclusion for shared variables** (`waiting`, the queue,
statistics, event buffer) that several threads read/write. Using a mutex around
the queue guarantees the TA and students never corrupt it, while semaphores
still do the actual blocking/signalling.

### Thread-safe snapshots

HTTP requests are handled on separate threads, so they never read the shared
state directly. `sim_snapshot()` copies everything the UI needs into a
`sim_view_t` while holding `mtx`. The HTTP thread
then formats that copy as JSON outside the lock. This avoids torn reads and
keeps the critical section short.

### Events and statistics

`log_event()` stores the last 256 events in a ring buffer with a monotonic
`seq`. The dashboard asks `GET /api/status?since=<seq>&gen=<generation>` and
only receives new events, so polling is cheap. `generation` increments on every
start/reset; the browser clears its log when it changes, and the server ignores
the old `since` cursor when the generation does not match.

### Start / stop / restart

`sim_start()` initialises the semaphores, resets counters and creates one TA
thread plus N student threads. `sim_stop()` clears the atomic `running` flag,
joins every thread (`pthread_join`), then destroys the semaphores and mutexes
(`sem_destroy`). `sim_reset()` stops and clears statistics. Because the
synchronisation objects are created and destroyed per run, the simulation can
be started again cleanly as many times as you like — no leaked threads or
stale semaphore values.

---

## 5. HTTP API (port 8081)

| Method | Path | Body | Purpose |
|---|---|---|---|
| GET | `/api/health` | – | liveness check |
| GET | `/api/status?since=N&gen=G` | – | full state, stats, student states, new events |
| POST | `/api/start` | `{"students":5,"chairs":3,"speed":1.0}` | start a run |
| POST | `/api/stop` | `{}` | stop and join threads |
| POST | `/api/reset` | `{}` | stop and clear stats/events |
| POST | `/api/speed` | `{"speed":2.0}` | change speed (0.25–4.0) |

The API listens on all interfaces, so it is also reachable from Windows via
`localhost:8081` thanks to WSL2 port forwarding.

### curl examples

```bash
# health
curl -s http://localhost:8081/api/health

# start: 6 students, 2 chairs, 2x speed
curl -s -X POST http://localhost:8081/api/start \
     -H 'Content-Type: application/json' \
     -d '{"students":6,"chairs":2,"speed":2.0}'

# watch the live state
curl -s http://localhost:8081/api/status | python3 -m json.tool

# speed up
curl -s -X POST http://localhost:8081/api/speed \
     -H 'Content-Type: application/json' -d '{"speed":3.0}'

# stop, then reset
curl -s -X POST http://localhost:8081/api/stop
curl -s -X POST http://localhost:8081/api/reset
```

Port 8081 also serves the dashboard itself (`GET /`), plus
`/css/style.css`, `/js/app.js` and `/js/api.js`.

---

## 6. Dashboard

- **Start / Stop / Reset** buttons.
- Student count (1–20), waiting chairs (1–10) and speed (0.25×–4×) sliders.
- TA card: sleeping (`z z z`) or helping a named student.
- Waiting chairs: one tile per chair, showing the seated student or `free`.
- Students: colour-coded by state — programming, waiting, with TA.
- Live statistics: completed sessions, students turned away, students waiting,
  free chairs, total events, uptime.
- Event log with timestamps, newest at the bottom, auto-scroll.
- Responsive: two columns on desktop, stacked on narrow screens.
- Polls every 400 ms via `fetch()`, pausing while the tab is hidden.

---

## 7. Verification performed

```bash
make -C backend                                  # clean gcc build, no warnings
./backend/sleeping-ta-server 8081                # server up
curl -s localhost:8081/api/health
curl -s -X POST localhost:8081/api/start -d '{"students":6,"chairs":2,"speed":4}'
curl -s localhost:8081/api/status                # states, stats, events
curl -s -X POST localhost:8081/api/stop
curl -s -X POST localhost:8081/api/start ...     # restart works
```

What was checked on Linux/WSL:

- `gcc` build with `-Wall -Wextra` — no warnings, no errors.
- Static routes `/`, `/css/style.css`, `/js/app.js`, `/js/api.js` return 200
  with the right content types.
- `POST /api/start` with 6 students / 2 chairs / 4× produced real thread
  activity: completed sessions, students in `programming` / `waiting` / `help`
  states, and students turned away when both chairs were full.
- `GET /api/status?since=N&gen=G` returns only new events; `lastSeq` advances.
- `POST /api/stop` joins every thread: `running=false`, `waiting=0`, TA back to
  `sleeping`; uptime is frozen. The process exits cleanly on Ctrl+C.
- Restart after stop works with new settings, and `POST /api/reset` zeroes the
  statistics and event log.
- Error paths: 405 for a wrong method, 404 for unknown API/static paths, 409 for
  starting twice, 400 for a missing `speed` value.
- The dashboard was opened in the browser: it showed `Running`, live student
  tiles, 3 chairs, the TA helping, growing statistics and 37 log rows with no
  console errors. The **Stop** and **Reset** buttons were clicked and the UI
  updated correctly (stopped, waiting 0, statistics and log cleared).

---

## 8. Sharing it (LAN or temporary public link)

This project **cannot be published to a static host or to Freebuff Sites**: the
backend is a native Linux binary that uses `pthread_create`, POSIX semaphores
and a raw TCP socket on port 8081. Hosts of that kind run JavaScript Workers and
static files only - there is no build step, no native runtime and no long-lived
socket. Uploading `frontend/` alone would serve a dashboard whose Start button
fails, and rewriting the engine in JavaScript would defeat the point of the
project. So the app is demonstrated by running the real server.

### Same Wi-Fi (another laptop / phone)

The server already binds `0.0.0.0:8081` (see `server.c`), so nothing in the code
needs changing.

1. Start it: `./run.sh`
2. On Windows, find the LAN address: `ipconfig` - use the IPv4 of the Wi-Fi or
   Ethernet adapter (ignore `vEthernet (WSL)`, VirtualBox and VPN adapters).
3. Open `http://<that-ip>:8081` on the other device.

On this machine WSL2 runs in the default **NAT** mode: Windows itself reaches the
server at the WSL address (`curl http://$(hostname -I | awk '{print $1}'):8081/api/health`
returns 200), but other devices on the Wi-Fi cannot, because nothing listens on
the Windows side. Two things are needed, both in an **Administrator** PowerShell.

1. Forward Windows port 8081 to the WSL address (`hostname -I` inside WSL). The
   WSL address changes when WSL restarts, so re-run this after a reboot:

```powershell
netsh interface portproxy add v4tov4 listenport=8081 listenaddress=0.0.0.0 `
  connectport=8081 connectaddress=<wsl-ip>
netsh interface portproxy show v4tov4
```

2. Allow the port through Windows Firewall:

```powershell
New-NetFirewallRule -DisplayName "Sleeping TA 8081" -Direction Inbound `
  -Protocol TCP -LocalPort 8081 -Action Allow
```

Then open `http://<windows-wifi-ip>:8081` from the other device. Undo the forward
with `netsh interface portproxy delete v4tov4 listenport=8081 listenaddress=0.0.0.0`
and the rule with `Remove-NetFirewallRule -DisplayName "Sleeping TA 8081"`.

If you prefer not to touch Windows networking, enable WSL **mirrored** mode in
`%UserProfile%\.wslconfig` (`[wsl2]` then `networkingMode=mirrored`), run
`wsl --shutdown`, and the service becomes reachable on the Windows LAN address
directly (the firewall rule is still required).

### Temporary public link (no install)

When the app must be reachable from outside the network, expose the local port
through an SSH reverse tunnel from WSL:

```bash
ssh -R 80:localhost:8081 nokey@localhost.run
```

It prints a public `https://...` URL that forwards to your running server; close
the SSH session (or press `Ctrl+C`) to take it down. Only do this while the
server is running, and tell your examiner the link is live.

> The API has **no authentication** - anyone who can reach the port can start,
> stop or reset the simulation. Use it on a trusted network and close the tunnel
> when the demo is over.

---

## 9. Troubleshooting

**`gcc: command not found`**
```bash
sudo apt update && sudo apt install -y build-essential
```

**`bind: Address already in use`** — something else owns 8081:
```bash
ss -ltnp | grep 8081
# or simply
PORT=8082 ./run.sh
```

**Dashboard does not load from Windows** — open `http://localhost:8081` in the
Windows browser (WSL2 forwards `localhost`). If forwarding is disabled, use the
WSL IP shown by `hostname -I` and open `http://<wsl-ip>:8081`.

**No students appear to move** — press **Start**; the simulation starts
stopped. Check the event log for `Simulation started`.
