/* =====================================================================
   app.js - dashboard logic
   Polls /api/status every 400 ms and paints the real pthread simulation.
   ===================================================================== */
(function () {
  "use strict";

  const POLL_MS = 400;
  const MAX_LOG_ROWS = 200;

  const el = {
    studentsInput: document.getElementById("studentsInput"),
    studentsOut: document.getElementById("studentsOut"),
    chairsInput: document.getElementById("chairsInput"),
    chairsOut: document.getElementById("chairsOut"),
    speedInput: document.getElementById("speedInput"),
    speedOut: document.getElementById("speedOut"),
    speedHint: document.getElementById("speedHint"),
    startBtn: document.getElementById("startBtn"),
    stopBtn: document.getElementById("stopBtn"),
    resetBtn: document.getElementById("resetBtn"),
    notice: document.getElementById("notice"),
    connection: document.getElementById("connection"),
    statusPill: document.getElementById("statusPill"),
    taCard: document.getElementById("taCard"),
    taIcon: document.getElementById("taIcon"),
    taState: document.getElementById("taState"),
    taDetail: document.getElementById("taDetail"),
    chairs: document.getElementById("chairs"),
    chairSummary: document.getElementById("chairSummary"),
    studentsGrid: document.getElementById("studentsGrid"),
    studentSummary: document.getElementById("studentSummary"),
    statSessions: document.getElementById("statSessions"),
    statTurnedAway: document.getElementById("statTurnedAway"),
    statWaiting: document.getElementById("statWaiting"),
    statFreeChairs: document.getElementById("statFreeChairs"),
    statEvents: document.getElementById("statEvents"),
    statUptime: document.getElementById("statUptime"),
    eventLog: document.getElementById("eventLog"),
    logCount: document.getElementById("logCount")
  };

  const state = {
    generation: null,
    lastSeq: 0,
    running: false,
    students: 0,
    chairs: 0,
    snapshot: null,
    chairNodes: [],
    studentNodes: [],
    polling: false,
    noticeTimer: null,
    busy: false,
    configDirty: false
  };

  /* ------------------------------------------------------------------ */
  /* helpers                                                             */
  /* ------------------------------------------------------------------ */
  function clamp(value, min, max) {
    return Math.min(max, Math.max(min, value));
  }

  function formatUptime(ms) {
    const total = Math.max(0, Math.floor(ms / 1000));
    const m = String(Math.floor(total / 60)).padStart(2, "0");
    const s = String(total % 60).padStart(2, "0");
    return m + ":" + s;
  }

  function showNotice(text, kind) {
    el.notice.textContent = text || "";
    el.notice.className = "notice" + (kind ? " notice--" + kind : "");
    if (state.noticeTimer) clearTimeout(state.noticeTimer);
    if (text) {
      state.noticeTimer = setTimeout(function () {
        el.notice.textContent = "";
      }, 4000);
    }
  }

  function selectedConfig() {
    return {
      students: clamp(parseInt(el.studentsInput.value, 10) || 5, 1, 20),
      chairs: clamp(parseInt(el.chairsInput.value, 10) || 3, 1, 10),
      speed: clamp(parseFloat(el.speedInput.value) || 1, 0.25, 4)
    };
  }

  /* ------------------------------------------------------------------ */
  /* building the visual elements                                        */
  /* ------------------------------------------------------------------ */
  function buildChairs(count) {
    el.chairs.innerHTML = "";
    state.chairNodes = [];
    for (let i = 0; i < count; i++) {
      const seat = document.createElement("div");
      seat.className = "chair";
      seat.innerHTML =
        '<span class="chair-id">#' + (i + 1) + '</span>' +
        '<span class="chair-occupant">free</span>';
      el.chairs.appendChild(seat);
      state.chairNodes.push({
        root: seat,
        occupant: seat.querySelector(".chair-occupant")
      });
    }
  }

  function buildStudents(count) {
    el.studentsGrid.innerHTML = "";
    state.studentNodes = [];
    for (let i = 0; i < count; i++) {
      const tile = document.createElement("div");
      tile.className = "student";
      tile.innerHTML =
        '<span class="student-id">S' + i + '</span>' +
        '<span class="student-state">programming</span>';
      el.studentsGrid.appendChild(tile);
      state.studentNodes.push({
        root: tile,
        label: tile.querySelector(".student-state")
      });
    }
  }

  /* ------------------------------------------------------------------ */
  /* painting                                                            */
  /* ------------------------------------------------------------------ */
  function paintChairs(snap) {
    const waitingIds = snap.studentsState
      .filter(function (s) { return s.state === "waiting"; })
      .map(function (s) { return s.id; });

    for (let i = 0; i < state.chairNodes.length; i++) {
      const node = state.chairNodes[i];
      const id = waitingIds[i];
      const occupied = typeof id === "number";
      node.root.classList.toggle("chair--occupied", occupied);
      node.occupant.textContent = occupied ? "S" + id : "free";
    }
    el.chairSummary.textContent =
      waitingIds.length + " / " + snap.chairs + " occupied";
  }

  function paintStudents(snap) {
    for (let i = 0; i < state.studentNodes.length; i++) {
      const node = state.studentNodes[i];
      const info = snap.studentsState[i] || { state: "programming" };
      node.root.className = "student student--" + info.state;
      node.label.textContent =
        info.state === "help" ? "with TA" : info.state;
    }
    el.studentSummary.textContent = snap.students + " total";
  }

  function paintTA(snap) {
    const helping = snap.ta && snap.ta.state === "helping";
    el.taCard.classList.toggle("ta-card--helping", helping);

    if (helping) {
      el.taIcon.innerHTML = "&#128104;&#8205;&#127979;";
      el.taState.textContent = "Helping";
      el.taDetail.textContent =
        snap.ta.student >= 0
          ? "Student " + snap.ta.student + " is at the desk"
          : "Calling the next student";
    } else {
      el.taIcon.innerHTML = "&#128164;";
      el.taState.textContent = "Sleeping";
      el.taDetail.textContent = "No student at the desk";
    }
  }

  function paintStatus(snap) {
    state.running = !!snap.running;
    state.students = snap.students;
    state.chairs = snap.chairs;

    el.statusPill.textContent = snap.running ? "Running" : "Stopped";
    el.statusPill.className =
      "pill " + (snap.running ? "pill--running" : "pill--stopped");

    el.startBtn.disabled = snap.running || state.busy;
    el.stopBtn.disabled = !snap.running || state.busy;
    el.studentsInput.disabled = snap.running;
    el.chairsInput.disabled = snap.running;

    const editing = document.activeElement;
    /* Never overwrite a configuration the user picked while stopped: the
     * snapshot only carries the values of the last start (or the defaults),
     * so syncing them every poll would undo the change. */
    if (!snap.running && !state.configDirty && editing !== el.studentsInput) {
      el.studentsInput.value = snap.students;
      el.studentsOut.textContent = snap.students;
    }
    if (!snap.running && !state.configDirty && editing !== el.chairsInput) {
      el.chairsInput.value = snap.chairs;
      el.chairsOut.textContent = snap.chairs;
    }
    if (editing !== el.speedInput) {
      el.speedInput.value = snap.speed;
      el.speedOut.textContent = Number(snap.speed).toFixed(2) + "\u00d7";
      el.speedHint.textContent = Number(snap.speed).toFixed(2) + "\u00d7";
    }
  }

  function paintStats(snap) {
    el.statSessions.textContent = snap.stats.sessions;
    el.statTurnedAway.textContent = snap.stats.turnedAway;
    el.statWaiting.textContent = snap.waiting;
    el.statFreeChairs.textContent = snap.freeChairs;
    el.statEvents.textContent = snap.stats.events;
    el.statUptime.textContent = formatUptime(snap.stats.uptimeMs);
    el.logCount.textContent = snap.stats.events + " events";
  }

  /* ------------------------------------------------------------------ */
  /* event log                                                           */
  /* ------------------------------------------------------------------ */
  function appendEvent(evt) {
    const li = document.createElement("li");
    li.className = "log-item log-item--lvl" + evt.level;

    const time = document.createElement("span");
    time.className = "log-time";
    time.textContent = evt.time;

    const dot = document.createElement("span");
    dot.className = "log-dot";

    const msg = document.createElement("span");
    msg.className = "log-msg";
    msg.textContent = evt.msg;

    li.appendChild(time);
    li.appendChild(dot);
    li.appendChild(msg);
    el.eventLog.appendChild(li);

    while (el.eventLog.children.length > MAX_LOG_ROWS) {
      el.eventLog.removeChild(el.eventLog.firstChild);
    }

    el.eventLog.scrollTop = el.eventLog.scrollHeight;
  }

  function clearLog() {
    el.eventLog.innerHTML = "";
    state.lastSeq = 0;
  }

  function handleEvents(snap) {
    if (state.generation === null || snap.generation !== state.generation) {
      state.generation = snap.generation;
      clearLog();
    }

    if (Array.isArray(snap.events)) {
      snap.events.forEach(function (evt) {
        if (evt.seq > state.lastSeq) {
          state.lastSeq = evt.seq;
          appendEvent(evt);
        }
      });
    }
    if (typeof snap.lastSeq === "number" && snap.lastSeq > state.lastSeq) {
      state.lastSeq = snap.lastSeq;
    }
  }

  /* ------------------------------------------------------------------ */
  /* rendering                                                           */
  /* ------------------------------------------------------------------ */
  function render(snap) {
    if (state.studentNodes.length !== snap.students) buildStudents(snap.students);
    if (state.chairNodes.length !== snap.chairs) buildChairs(snap.chairs);

    paintStatus(snap);
    paintTA(snap);
    paintChairs(snap);
    paintStudents(snap);
    paintStats(snap);
    handleEvents(snap);
    state.snapshot = snap;
  }

  /* ------------------------------------------------------------------ */
  /* polling                                                             */
  /* ------------------------------------------------------------------ */
  async function poll() {
    if (state.polling) return;
    state.polling = true;
    try {
      const snap = await window.TA_API.status(state.lastSeq, state.generation);
      el.connection.textContent = "\u25cf live";
      el.connection.className = "conn conn--on";
      render(snap);
    } catch (err) {
      el.connection.textContent = "\u25cf offline";
      el.connection.className = "conn conn--off";
    } finally {
      state.polling = false;
    }
  }

  /* ------------------------------------------------------------------ */
  /* actions                                                             */
  /* ------------------------------------------------------------------ */
  async function withBusy(action) {
    state.busy = true;
    try {
      await action();
    } catch (err) {
      showNotice(err.message, "error");
    } finally {
      state.busy = false;
      await poll();
    }
  }

  el.startBtn.addEventListener("click", function () {
    withBusy(async function () {
      await window.TA_API.start(selectedConfig());
      state.configDirty = false;
      showNotice("Simulation started", "ok");
    });
  });

  el.stopBtn.addEventListener("click", function () {
    withBusy(async function () {
      await window.TA_API.stop();
      showNotice("Simulation stopped", "ok");
    });
  });

  el.resetBtn.addEventListener("click", function () {
    withBusy(async function () {
      await window.TA_API.reset();
      clearLog();
      el.statSessions.textContent = "0";
      el.statTurnedAway.textContent = "0";
      el.statEvents.textContent = "0";
      el.statUptime.textContent = "00:00";
      showNotice("Simulation reset", "ok");
    });
  });

  el.speedInput.addEventListener("input", function () {
    const value = Number(el.speedInput.value);
    el.speedOut.textContent = value.toFixed(2) + "\u00d7";
    el.speedHint.textContent = value.toFixed(2) + "\u00d7";
  });

  el.speedInput.addEventListener("change", function () {
    const value = Number(el.speedInput.value);
    window.TA_API.setSpeed(value).catch(function (err) {
      showNotice(err.message, "error");
    });
  });

  el.studentsInput.addEventListener("input", function () {
    state.configDirty = true;
    el.studentsOut.textContent = el.studentsInput.value;
  });

  el.chairsInput.addEventListener("input", function () {
    state.configDirty = true;
    el.chairsOut.textContent = el.chairsInput.value;
  });

  /* keep the dashboard poll rate low when the tab is hidden */
  function loop() {
    if (!document.hidden) poll();
    setTimeout(loop, POLL_MS);
  }

  buildStudents(5);
  buildChairs(3);
  poll();
  loop();
})();
